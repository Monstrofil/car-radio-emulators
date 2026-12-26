/*
 * A decoder for the macroblocks of H.264 slices (ITU-T H.264, 8 bit, 4:2:0,
 * pictures that are whole frames). Slice headers, parameter sets, reference lists
 * and the order of pictures are the caller's work: in IVA-HD, whose accelerators
 * this file stands for, that is what the firmware's program does.
 *
 * It uses nothing of QEMU, so that it can be compared with other decoders on its
 * own. All input may be damaged on purpose.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef H264_MB_H
#define H264_MB_H

#include <stdbool.h>
#include <stdint.h>

#define H264_CONTEXTS  460              /* of CABAC: all for 4:2:0 frames */
#define H264_MAX_SIDE  128              /* in macroblocks: 2048 pixels */
#define H264_REFS      16
#define H264_WINDOW    4096
#define H264_MOTION    160              /* bytes for each macroblock */

enum { H264_I, H264_P, H264_B };
enum { H264_MORE, H264_END, H264_ERROR };

typedef struct H264Weight {
    int16_t weight[3], offset[3];       /* Y, Cb, Cr */
} H264Weight;

typedef struct H264Slice {
    uint32_t first;                     /* number of the first macroblock */
    uint8_t type;
    bool cabac, direct_spatial, direct_8x8_inference, transform_8x8;
    bool constrained_intra;
    uint8_t no_deblocking;              /* disable_deblocking_filter_idc */
    int8_t alpha_offset, beta_offset;   /* FilterOffsetA and B */
    int8_t chroma_offset[2];            /* chroma_qp_index_offset, second_.. */
    uint8_t qp;
    uint8_t refs[2];                    /* entries in each list, 0 to 32 */
    uint8_t ref[2][32];                 /* number of a reference, below 16 */
    /* of the references by number */
    uint32_t tag[H264_REFS];            /* what tells it from others, x & 15 = 0 */
    int32_t poc[H264_REFS];
    bool long_term[H264_REFS];
    int32_t current_poc;
    uint8_t weighting;                  /* 0 none, 1 explicit, 2 implicit */
    uint8_t weight_shift[2];            /* log2 of luma's and chroma's denominator */
    H264Weight weight[2][32];
    uint8_t scaling4[6][16], scaling8[2][64];   /* line by line, not zigzag */
    uint8_t context[H264_CONTEXTS];     /* pStateIdx << 1 | valMPS */
} H264Slice;

/* What is remembered of a macroblock. Blocks of 4x4 count line by line */
typedef struct H264Mb {
    uint32_t slice;                     /* 0: not decoded in this picture */
    uint8_t kind, qp, cbp, chroma_mode;
    bool skip, direct, transform_8x8;
    uint8_t dc;                         /* coded_block_flag of Y, Cb, Cr DC */
    uint16_t coded;                     /* blocks with coefficients */
    uint8_t ref_above0[2];              /* 8x8 blocks with an index above 0 */
    uint8_t count[24];                  /* coefficients: 16 Y, 4 Cb, 4 Cr */
    int8_t mode[16];                    /* of intra 4x4 and 8x8 */
    int8_t ref[2][4];                   /* index in the list, -1 none */
    uint32_t tag[2][4];
    int16_t mv[2][16][2];
    uint8_t mvd[2][16][2];
} H264Mb;

typedef struct H264Io {
    void *opaque;
    /* A whole reference as NV12, lines without gaps */
    bool (*reference)(void *opaque, int number, uint8_t *y, uint8_t *uv);
    /* Motion data of a macroblock, kept beside its picture for direct mode */
    void (*store_motion)(void *opaque, uint32_t mb, const uint8_t *data);
    void (*load_motion)(void *opaque, int number, uint32_t mb, uint8_t *data);
} H264Io;

typedef struct H264Decoder {
    H264Io io;
    uint32_t width, height;             /* in macroblocks */

    /* From here to "mbs" a snapshot has it as it is */
    H264Slice slice;
    uint32_t slice_number, mb;          /* the next macroblock */
    int32_t qp, skip_run;
    bool last_delta;                    /* the last mb_qp_delta was not 0 */

    /* Bitstream, without the emulation prevention bytes */
    uint8_t window[H264_WINDOW + 8];
    uint32_t raw[H264_WINDOW + 8];      /* bytes of the raw stream before each */
    uint32_t length, bit;
    uint32_t zeros;                     /* in the raw stream at its end */
    uint32_t raw_length;
    bool window_end;                    /* the NAL unit ends in the window */
    uint32_t range, offset;             /* arithmetic decoder */

    /* For the picture. Sizes follow width and height */
    H264Mb *mbs;
    uint8_t *y, *uv;                    /* deblocked, as NV12 */
    uint8_t *top;                       /* line above, not deblocked: Y, Cb, Cr */
    uint8_t left[3][16], corner[3];
    uint8_t *ref_y[H264_REFS], *ref_uv[H264_REFS];
    bool ref_loaded[H264_REFS], ref_bad[H264_REFS];

    /* Made from the slice */
    int32_t scale4[6][6][16], scale8[2][6][64];
    int16_t implicit[32][32];           /* weight of the second reference */
    uint16_t token[3][256];             /* short codes of coeff_token */
} H264Decoder;

void h264_init(H264Decoder *d, const H264Io *io);
void h264_free(H264Decoder *d);
/* A new picture; false if the size is not possible */
bool h264_picture(H264Decoder *d, uint32_t width, uint32_t height);
/* A new slice; d->slice is filled in. False if it makes no sense */
bool h264_slice(H264Decoder *d);
/* After d->slice came back with a snapshot */
void h264_restore(H264Decoder *d);
/* Gives raw bytes of the slice; says how many were taken */
uint32_t h264_feed(H264Decoder *d, const uint8_t *data, uint32_t size);
/* Raw bytes that are used up, and the bit in the next one */
uint32_t h264_position(const H264Decoder *d, uint32_t *bit);
/* The next macroblock: H264_x */
int h264_macroblock(H264Decoder *d);

#endif
