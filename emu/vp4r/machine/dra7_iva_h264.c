/*
 * The way of a macroblock through IVA-HD's accelerators, in one piece: what
 * ECD3, CALC3, MC3 and iLF3 do together for H.264, and the vDMA transfers between
 * them and SDRAM. The decoder itself is h264_mb.c.
 *
 * This is a shortcut. The real blocks pass residuals, motion data and pixels
 * through SL2 in formats that no public document describes. Here the input is
 * taken where the firmware's program puts it for them, which is known from that
 * program: the slice record, the arithmetic decoder's contexts, the tables of
 * references and weights, and the scaling matrices, all in SL2. Two things the
 * real blocks learn only from vDMA descriptors come from the program's own
 * structures instead: the addresses of the output and of the references.
 *
 * Not handled, because nothing in the radio was seen to use it: interlaced
 * pictures and codecs other than H.264. Such a slice ends as a damaged one does.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "exec/address-spaces.h"
#include "exec/memory.h"
#include "migration/qemu-file-types.h"
#include "migration/vmstate.h"
#include "dra7_iva_h264.h"

/* Offsets in SL2 */
#define SL2_MASK       0x3ffff
#define PICTURES       0xe34
#define OWN_MOTION     (PICTURES + 0x1f4) /* of the picture being decoded */
#define DPB            (PICTURES + 0xae0) /* 16 pictures of 0x80 bytes */
#define DPB_LUMA       0x00
#define DPB_CHROMA     0x04
#define DPB_STATE      0x1e             /* 2: a long-term reference */
#define DPB_POC        0x24
#define DPB_MOTION     0x3c
#define REF_LIST0      0x47e0           /* 4 sets of 32 bytes: number << 2 */
#define REF_LIST1      0x4ca0
#define CABAC_CONTEXTS 0x4d20
#define SLICE_RECORDS  0xe4b0           /* a ring of 20, 0x30 bytes each */
#define CALC3_COMMANDS 0x2b910          /* with the addresses of the matrices */
#define CALC3_SCALING4 (CALC3_COMMANDS + 0x18 + 3)
#define CALC3_SCALING8 (CALC3_COMMANDS + 0x28 + 3)
/* ICONT2 makes these for the vDMA that writes the picture: line, address */
#define OUTPUT_LUMA    0x366c0
#define OUTPUT_CHROMA  0x366e0
#define WEIGHTS        0x388f0          /* 15 tables of 0x308 bytes */

#define MB_INFORMATION 0xd0             /* bytes for each macroblock in SDRAM */
#define MB_MOTION      0x30             /* where its motion data is */

#define HALF 0x400                      /* of the bitstream buffer */

/*
 * A picture lies in its buffer with a border, 32 pixels at each side and 24 lines
 * above and below, as in the public user's guide of TI's H.264 decoder. It is
 * filled with copies of the edge. Prediction here does not need that, but the
 * radio's start animation shows a part of the border.
 */
#define BORDER_X 32
#define BORDER_Y 24                     /* half of it for chroma */
#define LUMA_PLACE(stride)   (BORDER_Y * (stride) + BORDER_X)
#define CHROMA_PLACE(stride) (BORDER_Y / 2 * (stride) + BORDER_X)

static const MemTxAttrs dma = { .memory = 1 };

typedef struct Reference {
    uint32_t luma, chroma, motion;
} Reference;

struct IvaH264 {
    H264Decoder d;
    uint32_t luma, chroma, motion;      /* output */
    uint32_t stride, stride_uv;
    Reference reference[H264_REFS];
    uint32_t buffer, start;             /* the bitstream's ring, first byte */
    uint32_t taken;                     /* bytes given to the decoder */
    uint32_t reported;                  /* the last place told, in bytes */
    uint32_t flushed;                   /* macroblocks before it are written */
    bool said_interlaced;
};

static bool read_plane(uint32_t address, uint32_t stride, uint8_t *to,
                       uint32_t width, uint32_t lines)
{
    MemTxResult result = MEMTX_OK;

    for (uint32_t i = 0; i < lines && result == MEMTX_OK; i++) {
        result = address_space_read(&address_space_memory, address + i * stride,
                                    dma, to + i * width, width);
    }
    return result == MEMTX_OK;
}

static bool get_reference(void *opaque, int number, uint8_t *y, uint8_t *uv)
{
    IvaH264 *h = opaque;
    const Reference *r = &h->reference[number];
    uint32_t width = h->d.width * 16, height = h->d.height * 16;

    if (!r->luma ||
        !read_plane(r->luma + LUMA_PLACE(h->stride), h->stride, y, width,
                    height) ||
        !read_plane(r->chroma + CHROMA_PLACE(h->stride_uv), h->stride_uv, uv,
                    width, height / 2)) {
        qemu_log_mask(LOG_GUEST_ERROR, "dra7.iva: no reference picture at "
                      "0x%x\n", r->luma);
        return false;
    }
    return true;
}

/* The place is that of the real blocks' motion data, the format is not */
static void store_motion(void *opaque, uint32_t mb, const uint8_t *data)
{
    IvaH264 *h = opaque;

    if (h->motion) {
        address_space_write(&address_space_memory, h->motion +
                            mb * MB_INFORMATION + MB_MOTION, dma, data,
                            H264_MOTION);
    }
}

static void load_motion(void *opaque, int number, uint32_t mb, uint8_t *data)
{
    IvaH264 *h = opaque;

    memset(data, 0xff, H264_MOTION);
    if (h->reference[number].motion) {
        address_space_read(&address_space_memory, h->reference[number].motion +
                           mb * MB_INFORMATION + MB_MOTION, dma, data,
                           H264_MOTION);
    }
}

bool iva_h264_owns(const IvaH264 *h, uint32_t address)
{
    return h->motion && address - h->motion <
           h->d.width * h->d.height * MB_INFORMATION;
}

/*
 * A macroblock never needs as much as the half that is there for sure: the one
 * after that of the place which was last reported. With the start of CABAC the
 * decoder may be ahead of that place.
 */
static void feed(IvaH264 *h, const uint8_t *sl2)
{
    uint32_t limit = ((h->start + h->reported) / HALF + 2) * HALF - h->start;

    while (h->taken < limit) {
        uint32_t place = (h->start + h->taken) % (2 * HALF);
        uint32_t offset = (h->buffer + place) & SL2_MASK;
        uint32_t count = MIN(limit - h->taken, 2 * HALF - place), taken;

        count = MIN(count, SL2_MASK + 1 - offset);
        taken = h264_feed(&h->d, sl2 + offset, count);
        h->taken += taken;
        if (taken < count) {
            break;
        }
    }
}

static uint32_t command_address(const uint8_t *sl2, uint32_t place)
{
    return (lduw_le_p(sl2 + place) | sl2[place + 2] << 16) & SL2_MASK;
}

static void get_scaling(H264Slice *slice, const uint8_t *sl2)
{
    uint32_t matrices4 = command_address(sl2, CALC3_SCALING4);
    uint32_t matrices8 = command_address(sl2, CALC3_SCALING8);

    /* 16 bits for each entry */
    for (int i = 0; i < 6 * 16; i++) {
        slice->scaling4[i / 16][i % 16] = sl2[(matrices4 + i * 2) & SL2_MASK];
    }
    for (int i = 0; i < 2 * 64; i++) {
        slice->scaling8[i / 64][i % 64] = sl2[(matrices8 + i * 2) & SL2_MASK];
    }
}

static void get_weights(H264Slice *slice, const uint8_t *table)
{
    slice->weight_shift[0] = (table[0] >> 4) & 7;
    slice->weight_shift[1] = table[0] & 7;
    for (int list = 0; list < 2; list++) {
        for (int i = 0; i < 32; i++) {
            for (int plane = 0; plane < 3; plane++) {
                const uint8_t *entry = table + 8 + list * 0x180 + plane * 0x80 +
                                       i * 4;

                slice->weight[list][i].weight[plane] = ldsw_le_p(entry);
                slice->weight[list][i].offset[plane] = (int8_t)entry[2];
            }
        }
    }
}

static void get_references(IvaH264 *h, const uint8_t *sl2, uint32_t set)
{
    H264Slice *slice = &h->d.slice;

    for (int i = 0; i < H264_REFS; i++) {
        const uint8_t *entry = sl2 + DPB + i * 0x80;
        Reference *r = &h->reference[i];
        Reference now = { ldl_le_p(entry + DPB_LUMA),
                          ldl_le_p(entry + DPB_CHROMA),
                          ldl_le_p(entry + DPB_MOTION) };

        if (memcmp(r, &now, sizeof(now))) {
            *r = now;
            h->d.ref_loaded[i] = false;
        }
        slice->tag[i] = now.luma & ~15;
        slice->poc[i] = ldl_le_p(entry + DPB_POC);
        slice->long_term[i] = entry[DPB_STATE] == 2;
    }
    for (int i = 0; i < 32; i++) {
        slice->ref[0][i] = sl2[REF_LIST0 + set * 32 + i] >> 2;
        slice->ref[1][i] = sl2[REF_LIST1 + set * 32 + i] >> 2;
    }
}

static bool new_picture(IvaH264 *h, const uint8_t *sl2,
                        const IvaH264Setup *setup)
{
    h->luma = ldl_le_p(sl2 + OUTPUT_LUMA + 4);
    h->chroma = ldl_le_p(sl2 + OUTPUT_CHROMA + 4);
    h->stride = lduw_le_p(sl2 + OUTPUT_LUMA);
    h->stride_uv = lduw_le_p(sl2 + OUTPUT_CHROMA);
    h->motion = ldl_le_p(sl2 + OWN_MOTION);
    if (!h264_picture(&h->d, setup->width, setup->height)) {
        qemu_log_mask(LOG_GUEST_ERROR, "dra7.iva: a picture of %u x %u "
                      "macroblocks\n", setup->width, setup->height);
        return false;
    }
    return true;
}

bool iva_h264_start(IvaH264 *h, const uint8_t *sl2, const IvaH264Setup *setup)
{
    const uint8_t *record = sl2 + SLICE_RECORDS + setup->first % 20 * 0x30;
    uint32_t word0 = ldl_le_p(record), word1 = ldl_le_p(record + 4);
    H264Decoder *d = &h->d;
    H264Slice *slice = &d->slice;

    if (word0 >> 20 & 1 || (word1 >> 26) & 3) {
        if (!h->said_interlaced) {
            h->said_interlaced = true;
            qemu_log_mask(LOG_UNIMP, "dra7.iva: interlaced pictures are not "
                          "decoded\n");
        }
        return false;
    }
    iva_h264_flush(h);
    if (!setup->first || !d->mbs || d->width != setup->width ||
        d->height != setup->height ||
        h->luma != ldl_le_p(sl2 + OUTPUT_LUMA + 4)) {
        if (!new_picture(h, sl2, setup)) {
            return false;
        }
    }
    memset(slice, 0, sizeof(*slice));
    slice->first = h->flushed = setup->first;
    slice->refs[0] = (word0 & 31) + 1;
    slice->refs[1] = ((word0 >> 8) & 31) + 1;
    slice->direct_8x8_inference = (word0 >> 16) & 1;
    slice->transform_8x8 = (word0 >> 17) & 1;
    slice->constrained_intra = (word0 >> 19) & 1;
    slice->direct_spatial = (word0 >> 21) & 1;
    slice->no_deblocking = (word0 >> 22) & 3;
    slice->chroma_offset[0] = word0 >> 24;
    slice->chroma_offset[1] = word1;
    slice->qp = word1 >> 8;
    slice->beta_offset = sextract32(word1, 16, 4) * 2;
    slice->alpha_offset = sextract32(word1, 20, 4) * 2;
    slice->type = (word1 >> 28) & 3;
    slice->cabac = (word1 >> 30) & 1;
    slice->current_poc = ldl_le_p(record + 16);
    get_references(h, sl2, setup->first & 3);
    get_scaling(slice, sl2);
    for (int i = 0; i < H264_CONTEXTS; i++) {       /* bit 7: which is probable */
        uint8_t state = sl2[CABAC_CONTEXTS + i];

        slice->context[i] = (state & 0x3f) << 1 | state >> 7;
    }
    if (slice->type == H264_P && (setup->weights >> 9) & 1) {
        slice->weighting = 1;
    } else if (slice->type == H264_B) {
        slice->weighting = (setup->weights >> 10) & 3;
    }
    if (slice->weighting == 1) {
        get_weights(slice, sl2 + WEIGHTS + setup->first % 15 * 0x308);
    }

    h->buffer = setup->buffer;
    h->start = (setup->position >> 8) & (2 * HALF - 1);
    h->taken = h->reported = 0;
    d->length = d->raw_length = d->raw[0] = 0;  /* nothing left of the last */
    d->zeros = (setup->position >> 24) & 3;
    d->window_end = false;
    d->bit = 0;
    feed(h, sl2);
    d->bit = setup->position & 7;
    return h264_slice(d);
}

int iva_h264_macroblock(IvaH264 *h, const uint8_t *sl2, uint32_t *position,
                        uint32_t *next)
{
    uint32_t bit, byte;
    int result;

    feed(h, sl2);
    result = h264_macroblock(&h->d);
    byte = h264_position(&h->d, &bit);
    h->reported = byte;
    *position = ((h->start + byte) & (2 * HALF - 1)) << 8 | bit;
    *next = h->d.mb;
    return result;
}

/*
 * A line of a plane, or a part of it, with the border beside it if it reaches the
 * edge. "unit" bytes make a pixel.
 */
static void write_line(const uint8_t *from, uint32_t line, uint32_t to,
                       uint32_t stride, uint32_t x, uint32_t width, uint32_t unit)
{
    uint8_t border[BORDER_X];

    address_space_write(&address_space_memory, to + x, dma, from + x, width);
    if (stride < line + 2 * BORDER_X) {
        return;                         /* there is no room for one */
    }
    if (!x) {
        for (uint32_t i = 0; i < BORDER_X; i++) {
            border[i] = from[i % unit];
        }
        address_space_write(&address_space_memory, to - BORDER_X, dma, border,
                            BORDER_X);
    }
    if (x + width == line) {
        for (uint32_t i = 0; i < BORDER_X; i++) {
            border[i] = from[line - unit + i % unit];
        }
        address_space_write(&address_space_memory, to + line, dma, border,
                            BORDER_X);
    }
}

static void write_plane(const uint8_t *from, uint32_t line, uint32_t height,
                        uint32_t to, uint32_t stride, uint32_t x, uint32_t y,
                        uint32_t width, uint32_t lines, uint32_t unit)
{
    uint32_t border = BORDER_Y / unit;

    for (uint32_t i = y; i < y + lines; i++) {
        const uint8_t *pixels = from + (size_t)i * line;

        write_line(pixels, line, to + i * stride, stride, x, width, unit);
        for (uint32_t n = 1; !i && n <= border; n++) {
            write_line(pixels, line, to - n * stride, stride, x, width, unit);
        }
        for (uint32_t n = 1; i == height - 1 && n <= border; n++) {
            write_line(pixels, line, to + (i + n) * stride, stride, x, width,
                       unit);
        }
    }
}

static void write_part(IvaH264 *h, uint32_t x, uint32_t y, uint32_t width,
                       uint32_t lines)
{
    uint32_t line = h->d.width * 16, height = h->d.height * 16;

    write_plane(h->d.y, line, height, h->luma + LUMA_PLACE(h->stride), h->stride,
                x, y, width, lines, 1);
    write_plane(h->d.uv, line, height / 2, h->chroma + CHROMA_PLACE(h->stride_uv),
                h->stride_uv, x, y / 2, width, lines / 2, 2);
}

/*
 * Deblocking changes up to 3 pixels of the macroblocks at the left and above.
 * Nothing else is written: the program may have put a substitute for a damaged
 * macroblock beside them.
 */
void iva_h264_flush(IvaH264 *h)
{
    const H264Decoder *d = &h->d;

    if (!d->mbs) {
        return;
    }
    while (h->flushed < d->mb) {
        uint32_t x = h->flushed % d->width, y = h->flushed / d->width;
        uint32_t count = MIN(d->width - x, d->mb - h->flushed);

        write_part(h, x * 16, y * 16, count * 16, 16);
        if (x && d->mbs[h->flushed - 1].slice) {
            write_part(h, x * 16 - 4, y * 16, 4, 16);
        }
        for (uint32_t i = x; y && i < x + count; i++) {
            if (d->mbs[(y - 1) * d->width + i].slice) {
                write_part(h, i * 16, y * 16 - 4, 16, 4);
            }
        }
        h->flushed += count;
    }
}

IvaH264 *iva_h264_new(void)
{
    IvaH264 *h = g_new0(IvaH264, 1);
    H264Io io = {
        .opaque = h,
        .reference = get_reference,
        .store_motion = store_motion,
        .load_motion = load_motion,
    };

    h264_init(&h->d, &io);
    return h;
}

void iva_h264_free(IvaH264 *h)
{
    h264_free(&h->d);
    g_free(h);
}

void iva_h264_reset(IvaH264 *h)
{
    h264_free(&h->d);
    h->luma = h->chroma = h->motion = 0;
    memset(h->reference, 0, sizeof(h->reference));
    h->d.mb = h->flushed = 0;
}

/*
 * A snapshot has the decoder's structures as the host lays them out. References
 * are read again from the guest's memory.
 */
#define STATE_SIZE (offsetof(H264Decoder, mbs) - offsetof(H264Decoder, slice))

static int put_decoder(QEMUFile *f, void *pv, size_t size,
                       const VMStateField *field, JSONWriter *vmdesc)
{
    H264Decoder *d = pv;
    size_t mbs = d->mbs ? (size_t)d->width * d->height : 0;

    qemu_put_be32(f, sizeof(H264Mb));
    qemu_put_be32(f, STATE_SIZE);
    qemu_put_be32(f, mbs ? d->width : 0);
    qemu_put_be32(f, mbs ? d->height : 0);
    if (mbs) {
        qemu_put_buffer(f, (uint8_t *)&d->slice, STATE_SIZE);
        qemu_put_buffer(f, d->left[0], sizeof(d->left));
        qemu_put_buffer(f, d->corner, sizeof(d->corner));
        qemu_put_buffer(f, (uint8_t *)d->mbs, mbs * sizeof(H264Mb));
        qemu_put_buffer(f, d->y, mbs * 256);
        qemu_put_buffer(f, d->uv, mbs * 128);
        qemu_put_buffer(f, d->top, d->width * 32);
    }
    return 0;
}

static int get_decoder(QEMUFile *f, void *pv, size_t size,
                       const VMStateField *field)
{
    H264Decoder *d = pv;
    uint32_t width, height;
    size_t mbs;

    if (qemu_get_be32(f) != sizeof(H264Mb) || qemu_get_be32(f) != STATE_SIZE) {
        return -EINVAL;
    }
    width = qemu_get_be32(f);
    height = qemu_get_be32(f);
    if (!width && !height) {
        h264_free(d);
        d->mb = 0;
        return 0;
    }
    if (!h264_picture(d, width, height)) {
        return -EINVAL;
    }
    mbs = (size_t)width * height;
    qemu_get_buffer(f, (uint8_t *)&d->slice, STATE_SIZE);
    qemu_get_buffer(f, d->left[0], sizeof(d->left));
    qemu_get_buffer(f, d->corner, sizeof(d->corner));
    qemu_get_buffer(f, (uint8_t *)d->mbs, mbs * sizeof(H264Mb));
    qemu_get_buffer(f, d->y, mbs * 256);
    qemu_get_buffer(f, d->uv, mbs * 128);
    qemu_get_buffer(f, d->top, width * 32);
    if (d->mb > mbs || d->length > H264_WINDOW) {
        return -EINVAL;
    }
    h264_restore(d);
    return 0;
}

static const VMStateInfo decoder_info = {
    .name = "h264-decoder",
    .get = get_decoder,
    .put = put_decoder,
};

static const VMStateDescription reference_vmstate = {
    .name = "dra7.iva-h264-reference",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(luma, Reference),
        VMSTATE_UINT32(chroma, Reference),
        VMSTATE_UINT32(motion, Reference),
        VMSTATE_END_OF_LIST()
    }
};

const VMStateDescription iva_h264_vmstate = {
    .name = "dra7.iva-h264",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_SINGLE(d, IvaH264, 0, decoder_info, H264Decoder),
        VMSTATE_UINT32(luma, IvaH264),
        VMSTATE_UINT32(chroma, IvaH264),
        VMSTATE_UINT32(motion, IvaH264),
        VMSTATE_UINT32(stride, IvaH264),
        VMSTATE_UINT32(stride_uv, IvaH264),
        VMSTATE_STRUCT_ARRAY(reference, IvaH264, H264_REFS, 1,
                             reference_vmstate, Reference),
        VMSTATE_UINT32(buffer, IvaH264),
        VMSTATE_UINT32(start, IvaH264),
        VMSTATE_UINT32(taken, IvaH264),
        VMSTATE_UINT32(reported, IvaH264),
        VMSTATE_UINT32(flushed, IvaH264),
        VMSTATE_END_OF_LIST()
    }
};
