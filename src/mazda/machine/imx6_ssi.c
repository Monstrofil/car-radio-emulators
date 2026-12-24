/*
 * i.MX6 audio ports: AUDMUX and the three SSIs, transmission only.
 *
 * Modelled is an SSI as clock slave: the codec at the other end of the AUDMUX
 * asks for one frame after the other (imx6_audio_frame), which takes the
 * words from the FIFOs; a FIFO at its watermark raises the DMA request and
 * the interrupt. Reception, AC97, time slot masks and an SSI that makes its
 * own clock are not modelled and logged. Register layout: i.MX6 reference
 * manual, and Linux, sound/soc/fsl/fsl_ssi.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/arm/fsl-imx6.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "imx6_ssi.h"

enum {
    STX0 = 0x00 / 4, STX1 = 0x04 / 4, SRX0 = 0x08 / 4, SRX1 = 0x0c / 4,
    SCR = 0x10 / 4, SISR = 0x14 / 4, SIER = 0x18 / 4, STCR = 0x1c / 4,
    SRCR = 0x20 / 4, STCCR = 0x24 / 4, SRCCR = 0x28 / 4, SFCSR = 0x2c / 4,
    SSI_REGS = 0x5c / 4,
};

#define SCR_SSIEN       (1u << 0)
#define SCR_TE          (1u << 1)
#define SCR_RE          (1u << 2)
#define SCR_TCH_EN      (1u << 8)
#define SISR_TFE0       (1u << 0)
#define SISR_TUE0       (1u << 8)
#define SISR_TDE0       (1u << 12)
#define SISR_ERRORS     0x00070f00u     /* write 1 to clear */
#define SIER_TIE        (1u << 19)
#define SIER_TDMAE      (1u << 20)
#define STCR_TFEN0      (1u << 7)
#define STCR_TXBIT0     (1u << 9)
#define SFCSR_COUNTS    0xff00ff00u

#define FIFO_WORDS      15
#define AUDMUX_PORTS    7

typedef struct Ssi {
    MemoryRegion io;
    qemu_irq irq, request;              /* interrupt, DMA request of TX 0 */
    uint32_t regs[SSI_REGS];
    uint32_t fifo[2][FIFO_WORDS];
    unsigned head[2], count[2];
    bool told;
} Ssi;

struct Imx6AudioState {
    SysBusDevice parent_obj;
    Ssi ssi[3];
    MemoryRegion mux_io;
    uint32_t mux[2 * AUDMUX_PORTS];     /* PTCR1, PDCR1, PTCR2, ... */
};

static const uint8_t ssi_port[3] = { 1, 2, 7 };

/* Words a transmitter can still take before it does without its FIFO */
static unsigned ssi_depth(const Ssi *p, int f)
{
    return p->regs[STCR] & (STCR_TFEN0 << f) ? FIFO_WORDS : 1;
}

static uint32_t ssi_status(const Ssi *p)
{
    uint32_t v = p->regs[SISR];

    for (int f = 0; f < 2; f++) {
        unsigned mark = extract32(p->regs[SFCSR], f * 16, 4);

        if (p->count[f] == 0) {
            v |= SISR_TDE0 << f;
        }
        if (FIFO_WORDS - p->count[f] >= mark) {
            v |= SISR_TFE0 << f;
        }
    }
    return v;
}

/*
 * Does transmitter 0 ask for data? The enable bits of the interrupts have no
 * part in it: the stock driver sets TDMAE alone. The request line is raised
 * only by the frame clock, never by a register write of the guest.
 */
static bool ssi_wants_dma(const Ssi *p)
{
    uint32_t on = SCR_SSIEN | SCR_TE;
    uint32_t flags = p->regs[STCR] & STCR_TFEN0 ? SISR_TFE0 : SISR_TDE0;

    return (p->regs[SCR] & on) == on && (p->regs[SIER] & SIER_TDMAE) &&
           (ssi_status(p) & flags);
}

static void ssi_update(Ssi *p)
{
    uint32_t events = p->regs[SIER] & ssi_status(p) & 0x7ffff;

    qemu_set_irq(p->irq, (p->regs[SCR] & SCR_SSIEN) &&
                         (p->regs[SIER] & SIER_TIE) && events);
    if (!ssi_wants_dma(p)) {
        qemu_irq_lower(p->request);
    }
}

static void ssi_push(Ssi *p, int f, uint32_t word)
{
    unsigned depth = ssi_depth(p, f);

    if (p->count[f] >= depth) {
        qemu_log_mask(LOG_GUEST_ERROR, "ssi: transmit FIFO %d is full\n", f);
        return;
    }
    p->fifo[f][(p->head[f] + p->count[f]) % FIFO_WORDS] = word;
    p->count[f]++;
}

/* The next word of a transmitter, aligned to bit 31 */
static int32_t ssi_pop(Ssi *p, int f)
{
    unsigned bits = (extract32(p->regs[STCCR], 13, 4) + 1) * 2;
    uint32_t word;

    if (p->count[f] == 0) {
        p->regs[SISR] |= SISR_TUE0 << f;
        word = 0;
    } else {
        word = p->fifo[f][p->head[f]];
        p->head[f] = (p->head[f] + 1) % FIFO_WORDS;
        p->count[f]--;
    }
    if (p->regs[STCR] & STCR_TXBIT0) {
        return word << (32 - bits);
    }
    /* from bit 15, words of more than 16 bits from bit 31 */
    return (bits <= 16 ? word << 16 : word) & ~(uint32_t)((1ull << (32 - bits)) - 1);
}

static void ssi_reset(Ssi *p)
{
    memset(p->regs, 0, sizeof(p->regs));
    p->regs[STCR] = p->regs[SRCR] = STCR_TXBIT0;
    p->regs[STCCR] = p->regs[SRCCR] = 0x40000;
    p->regs[SFCSR] = 0x00810081;
    p->regs[SIER] = 0x3003;
    memset(p->head, 0, sizeof(p->head));
    memset(p->count, 0, sizeof(p->count));
    p->told = false;
    ssi_update(p);
}

static uint32_t ssi_word(Ssi *p, hwaddr offset)
{
    unsigned r = offset / 4;

    switch (r) {
    case SCR:
    case SIER ... SRCCR:
        return p->regs[r];
    case SISR:
        return ssi_status(p);
    case SFCSR:
        return p->regs[r] | p->count[0] << 8 | p->count[1] << 24;
    default:
        qemu_log_mask(LOG_UNIMP, "ssi: read 0x%02" HWADDR_PRIx "\n", offset);
        return r < SSI_REGS ? p->regs[r] : 0;
    }
}

static uint64_t ssi_read(void *opaque, hwaddr offset, unsigned size)
{
    unsigned lane = offset % 4 * 8;

    return extract32(ssi_word(opaque, offset - offset % 4), lane, size * 8);
}

/*
 * A narrow write changes its own bytes only. To the bits that a one clears, and
 * to a FIFO, the others are zero.
 */
static void ssi_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Ssi *p = opaque;
    unsigned r = offset / 4, lane = offset % 4 * 8;

    value <<= lane;
    if (size < 4 && r < SSI_REGS && r != STX0 && r != STX1 && r != SISR) {
        value |= p->regs[r] & ~(((1u << size * 8) - 1) << lane);
    }
    switch (r) {
    case STX0:
    case STX1:
        ssi_push(p, r - STX0, value);
        break;
    case SCR:
        if (!(value & SCR_SSIEN)) {     /* off: the FIFOs are empty */
            memset(p->count, 0, sizeof(p->count));
        }
        if ((value & ~p->regs[r]) & SCR_RE) {
            qemu_log_mask(LOG_UNIMP, "ssi: reception is not modelled\n");
        }
        p->regs[r] = value & 0x1fff;
        break;
    case SISR:
        p->regs[r] &= ~(value & SISR_ERRORS);
        break;
    case SIER ... SRCCR:
        p->regs[r] = value;
        break;
    case SFCSR:
        p->regs[r] = value & ~SFCSR_COUNTS;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ssi: write 0x%02" HWADDR_PRIx " = 0x%08x\n",
                      offset, (uint32_t)value);
        if (r < SSI_REGS) {
            p->regs[r] = value;
        }
    }
    ssi_update(p);
}

static const MemoryRegionOps ssi_ops = {
    .read = ssi_read,
    .write = ssi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* Does the port of an SSI take bit clock and frame sync from this port? */
static bool mux_clocked_by(Imx6AudioState *s, unsigned ssi, unsigned port)
{
    uint32_t v = s->mux[(ssi - 1) * 2];

    return (v >> 31) && extract32(v, 27, 3) == port - 1 &&
           (v >> 26 & 1) && extract32(v, 22, 3) == port - 1;
}

bool imx6_audio_frame(Imx6AudioState *s, unsigned port, int32_t sample[2])
{
    unsigned source = extract32(s->mux[(port - 1) * 2 + 1], 13, 3) + 1;
    uint32_t on = SCR_SSIEN | SCR_TE;

    for (int i = 0; i < 3; i++) {
        Ssi *p = &s->ssi[i];

        if (ssi_port[i] != source || (p->regs[SCR] & on) != on) {
            continue;
        }
        if (!mux_clocked_by(s, source, port)) {
            if (!p->told) {
                p->told = true;
                qemu_log_mask(LOG_UNIMP, "ssi%d: not clocked by port %u, "
                              "not modelled\n", i + 1, port);
            }
            return false;
        }
        if (ssi_wants_dma(p)) {
            qemu_irq_raise(p->request);
        }
        sample[0] = ssi_pop(p, 0);
        sample[1] = ssi_pop(p, p->regs[SCR] & SCR_TCH_EN ? 1 : 0);
        ssi_update(p);
        return true;
    }
    return false;
}

static uint64_t mux_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6AudioState *s = opaque;

    if (offset / 4 < ARRAY_SIZE(s->mux)) {
        return s->mux[offset / 4];
    }
    qemu_log_mask(LOG_UNIMP, "audmux: read 0x%02" HWADDR_PRIx "\n", offset);
    return 0;
}

static void mux_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Imx6AudioState *s = opaque;

    if (offset / 4 < ARRAY_SIZE(s->mux)) {
        s->mux[offset / 4] = value;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "audmux: write 0x%02" HWADDR_PRIx " = 0x%08x\n",
                  offset, (uint32_t)value);
}

static const MemoryRegionOps mux_ops = {
    .read = mux_read,
    .write = mux_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void audio_reset(DeviceState *dev)
{
    Imx6AudioState *s = IMX6_AUDIO(dev);

    memset(s->mux, 0, sizeof(s->mux));
    for (int i = 0; i < 3; i++) {
        ssi_reset(&s->ssi[i]);
    }
}

/* Regions and interrupts: SSI1, SSI2, SSI3, AUDMUX; outputs: DMA requests */
static void audio_init(Object *obj)
{
    Imx6AudioState *s = IMX6_AUDIO(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    for (int i = 0; i < 3; i++) {
        g_autofree char *name = g_strdup_printf("ssi%d", i + 1);
        g_autofree char *dma = g_strdup_printf("tx-dma%d", i + 1);
        Ssi *p = &s->ssi[i];

        memory_region_init_io(&p->io, obj, &ssi_ops, p, name,
                              FSL_IMX6_SSI1_SIZE);
        sysbus_init_mmio(sbd, &p->io);
        sysbus_init_irq(sbd, &p->irq);
        qdev_init_gpio_out_named(DEVICE(obj), &p->request, dma, 1);
    }
    memory_region_init_io(&s->mux_io, obj, &mux_ops, s, "audmux",
                          FSL_IMX6_AUDMUX_SIZE);
    sysbus_init_mmio(sbd, &s->mux_io);
}

static void audio_class_init(ObjectClass *oc, void *data)
{
    DEVICE_CLASS(oc)->desc = "i.MX6 AUDMUX and SSI, transmission only";
    device_class_set_legacy_reset(DEVICE_CLASS(oc), audio_reset);
}

static const TypeInfo audio_info = {
    .name = TYPE_IMX6_AUDIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Imx6AudioState),
    .instance_init = audio_init,
    .class_init = audio_class_init,
};

static void audio_register(void)
{
    type_register_static(&audio_info);
}
type_init(audio_register)
