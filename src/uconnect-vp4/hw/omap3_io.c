/*
 * OMAP3730 data movers: SDMA, HSMMC, I2C and McSPI.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "hw/i2c/i2c.h"
#include "hw/qdev-properties.h"
#include "hw/sd/sd.h"
#include "hw/ssi/ssi.h"
#include "omap3.h"

/* ------------------------------------------------------------------ SDMA */

#define SDMA_CHANNELS 32
/*
 * Work that all channels together do before the guest runs again. An endless ring on a request line that stays
 * high would otherwise hang the machine. One element that is moved alone costs 1, as does each 16 of a plain copy;
 * the whole is some ten milliseconds. Far above any storage or audio transfer, which therefore still finish
 * inside the register access that starts them.
 */
#define SDMA_BUDGET   (64 * KiB)
#define SDMA_PAUSE_MS 1         /* for the guest and the monitor, before the rest. Of virtual time: none passes in a stopped machine */

typedef struct SdmaChan {
    uint32_t ccr, clnk, cicr, csr, csdp, cen, cfn, cssa, cdsa;
    int32_t csei, csfi, cdei, cdfi;
    uint32_t color, cdp, cndp, ccdn;
    /* running transfer */
    uint32_t src, dst, elem, frame;
    uint32_t todo;              /* elements left of the accepted request */
} SdmaChan;

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Sdma, OMAP3_SDMA)
struct Omap3Sdma {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq[4];
    MemoryRegion *memory;       /* property: what the DMA reaches */
    AddressSpace as;
    QEMUTimer *resume;          /* the rest of a pass that ran out of budget */
    uint32_t irqstatus[4], irqenable[4], sysconfig, gcr;
    SdmaChan ch[SDMA_CHANNELS];
    bool drq[OMAP3_NUM_DREQ];
    bool running, rescan;
    uint32_t budget, first;     /* first: the channel to begin with, after the one that used the budget up */
    uint64_t continued;         /* passes that ran out of budget */
};

static void sdma_kick(Omap3Sdma *s);

static void sdma_irq(Omap3Sdma *s)
{
    for (int i = 0; i < 4; i++) {
        qemu_set_irq(s->irq[i], !!(s->irqstatus[i] & s->irqenable[i]));
    }
}

static void sdma_event(Omap3Sdma *s, int n, uint32_t ev)
{
    SdmaChan *c = &s->ch[n];
    c->csr |= ev;
    if (ev & c->cicr) {
        for (int i = 0; i < 4; i++) {
            s->irqstatus[i] |= 1u << n;
        }
        sdma_irq(s);
    }
}

static int sdma_sync(const SdmaChan *c)
{
    return (c->ccr & 0x1f) | ((c->ccr >> 14) & 0x60);
}

/* Step an address after one element; mode: 0 const, 1 post-inc, 2 single, 3 double index */
static uint32_t sdma_step(uint32_t a, int mode, int es, int32_t ei, int32_t fi, bool eof)
{
    switch (mode) {
    case 1: return a + es;
    case 2: return a + es + ei - 1;
    case 3: return a + es + (eof ? fi : ei) - 1;
    }
    return a;
}

/* False: a transaction error, which ends the transfer */
static bool sdma_rw(Omap3Sdma *s, int n, hwaddr a, void *buf, uint32_t len, bool write)
{
    if (address_space_rw(&s->as, a, MEMTXATTRS_UNSPECIFIED, buf, len, write) == MEMTX_OK) {
        return true;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "omap3-sdma: channel %d: no access to %08x\n", n, (unsigned)a);
    s->ch[n].ccr &= ~((1 << 7) | (1 << 9) | (1 << 10));
    sdma_event(s, n, 1 << 8);
    return false;
}

/*
 * Linked list mode (TRM 11.4.19). The words of a descriptor of type 1: next, element count with the type and the
 * address modes of the one after it, source, destination, CICR:CFN, CSEI:CDEI, CDFI, CSFI, COLOR, CSDP, CLNK_CTRL,
 * CCR. Type 2 ends with CSFI, type 3 with the addresses, and both leave out an address that is not loaded.
 */
static void sdma_descriptor(Omap3Sdma *s, int n)
{
    SdmaChan *c = &s->ch[n];
    int type = extract32(c->cdp, 4, 3), sv = extract32(c->cdp, 2, 2), dv = extract32(c->cdp, 0, 2);
    bool src = type == 1 || sv == 1, dst = type == 1 || dv == 1;
    int words = 2 + src + dst + (type == 3 ? 0 : type == 2 ? 4 : 8);
    uint32_t d[12], *w = d + 2;

    if (type < 1 || type > 3) {
        qemu_log_mask(LOG_GUEST_ERROR, "omap3-sdma: channel %d: descriptor of type %d\n", n, type);
        c->ccr &= ~(1 << 7);
        return;
    }
    if (!sdma_rw(s, n, c->cndp & ~3u, d, words * 4, false)) {
        return;
    }
    for (int i = 0; i < words; i++) {
        d[i] = le32_to_cpu(d[i]);
    }
    c->cndp = d[0] & ~3u;
    c->cen = d[1] & 0xffffff;
    /* this register describes the next one; bit 0 of the pointer suspends the list here */
    c->cdp = (c->cdp & 0x700) | (d[0] & 1) << 7 | extract32(d[1], 29, 3) << 4 | extract32(d[1], 24, 2) << 2 |
             extract32(d[1], 26, 2);
    c->ccdn = (c->ccdn + 1) & 0xffff;
    if (src) {
        c->cssa = *w++;
    }
    if (dst) {
        c->cdsa = *w++;
    }
    if (type == 3) {
        c->cicr = deposit32(c->cicr, 5, 1, d[1] >> 28);
    } else {
        c->cicr = w[0] >> 16;
        c->cfn = w[0] & 0xffff;
        c->csei = (int16_t)(w[1] >> 16);
        c->cdei = (int16_t)w[1];
        c->cdfi = w[2];
        c->csfi = w[3];
    }
    if (type == 1) {
        c->color = w[4] & 0xffffff;
        c->csdp = w[5];
        c->clnk = w[6];
        c->ccr = (w[7] & ~((1 << 9) | (1 << 10))) | 1 << 7;
    }
    if (src || sv == 2) {
        c->src = c->cssa;               /* else on from where the last block ended */
    }
    if (dst || dv == 2) {
        c->dst = c->cdsa;
    }
    c->elem = c->frame = 0;
    if (sdma_sync(c)) {
        c->todo = 0;                    /* the next block waits for its own request */
    }
}

static bool sdma_listed(const SdmaChan *c)
{
    return ((c->cdp >> 8) & 3) == 1;
}

static void sdma_enable(Omap3Sdma *s, int n)
{
    SdmaChan *c = &s->ch[n];
    c->src = c->cssa;
    c->dst = c->cdsa;
    c->elem = c->frame = 0;
    c->todo = 0;
    c->ccr |= 1 << 7;
    if (sdma_listed(c) && (c->cdp & (1 << 10))) {       /* fast start: nothing but a pointer was set up */
        sdma_descriptor(s, n);
    }
}

static void sdma_finish(Omap3Sdma *s, int n)
{
    SdmaChan *c = &s->ch[n];

    sdma_event(s, n, 1 << 5);           /* end of block */
    if (sdma_listed(c)) {
        if ((c->cndp & ~3u) != 0xfffffffc) {
            sdma_descriptor(s, n);
            return;
        }
        sdma_event(s, n, 1 << 14);      /* end of super block */
    }
    c->ccr &= ~((1 << 7) | (1 << 9) | (1 << 10));
    if (c->clnk & (1 << 15)) {
        sdma_enable(s, c->clnk & 0x1f);
        s->rescan = true;
    }
}

/* Move up to count elements, but not beyond the end of the block. Returns how many. */
static uint32_t sdma_move(Omap3Sdma *s, int n, uint32_t count)
{
    SdmaChan *c = &s->ch[n];
    uint32_t left = count;
    int es = 1 << MIN(c->csdp & 3, 2);
    int sm = (c->ccr >> 12) & 3, dm = (c->ccr >> 14) & 3;
    bool fill = c->ccr & (1 << 16), key = c->ccr & (1 << 17);
    uint8_t buf[4096];

    if (!c->cen || !c->cfn) {
        sdma_finish(s, n);
        return 0;
    }
    while (left && s->budget) {
        uint32_t run = MIN(left, c->cen - c->elem), cost;

        if (sm == 1 && dm == 1 && !fill && !key) {              /* plain memory copy */
            run = MIN(run, sizeof(buf) / es);
            if (!sdma_rw(s, n, c->src, buf, run * es, false) || !sdma_rw(s, n, c->dst, buf, run * es, true)) {
                break;
            }
            c->src += run * es;
            c->dst += run * es;
            c->elem += run;
            cost = DIV_ROUND_UP(run, 16);
        } else if (sm == 0 && dm == 1 && !fill && !key) {       /* FIFO to memory */
            bool ok = true;
            run = MIN(MIN(run, s->budget), sizeof(buf) / es);
            for (uint32_t i = 0; i < run && ok; i++) {
                ok = sdma_rw(s, n, c->src, buf + i * es, es, false);
            }
            if (!ok || !sdma_rw(s, n, c->dst, buf, run * es, true)) {
                break;
            }
            c->dst += run * es;
            c->elem += run;
            cost = run;
        } else {
            uint32_t i;
            run = MIN(run, s->budget);
            for (i = 0; i < run; i++) {
                bool eof = c->elem + 1 == c->cen;
                uint32_t v = cpu_to_le32(c->color), mask = es == 4 ? 0xffffff : (1u << 8 * es) - 1;
                if (!fill) {
                    v = 0;
                    if (!sdma_rw(s, n, c->src, &v, es, false)) {
                        break;
                    }
                }
                /* transparent copy: elements of the key colour are left out */
                if ((fill || !key || (le32_to_cpu(v) & mask) != (c->color & mask)) &&
                    !sdma_rw(s, n, c->dst, &v, es, true)) {
                    break;
                }
                c->src = sdma_step(c->src, sm, es, c->csei, c->csfi, eof);
                c->dst = sdma_step(c->dst, dm, es, c->cdei, c->cdfi, eof);
                c->elem++;
            }
            if (i < run) {
                break;
            }
            cost = run;
        }
        s->budget -= MIN(s->budget, cost);
        left -= run;
        if (c->elem == c->cen) {
            c->elem = 0;
            c->frame++;
            sdma_event(s, n, 1 << 3);           /* end of frame */
            if (c->frame == c->cfn) {
                sdma_finish(s, n);
                break;
            }
        }
    }
    return count - left;
}

static bool sdma_requested(const Omap3Sdma *s, const SdmaChan *c)
{
    int sync = sdma_sync(c);
    return c->todo || !sync || (sync < OMAP3_NUM_DREQ && s->drq[sync]);
}

/* Elements that one request moves */
static uint32_t sdma_unit(const SdmaChan *c)
{
    int fs = extract32(c->ccr, 5, 1), bs = extract32(c->ccr, 18, 1);
    uint32_t unit = 1;

    if (!sdma_sync(c)) {
        unit = UINT32_MAX;
    } else if (fs && bs) {      /* packet: size held by the frame index of the peripheral side */
        unit = (extract32(c->ccr, 24, 1) ? c->csfi : c->cdfi) & 0xffff;
    } else if (fs) {
        unit = c->cen;
    } else if (bs) {
        unit = c->cen * c->cfn;
    }
    return MAX(unit, 1);
}

static void sdma_channel(Omap3Sdma *s, int n)
{
    SdmaChan *c = &s->ch[n];

    /* The peripheral drops its request once it has no data (or room) left. */
    while ((c->ccr & (1 << 7)) && !(c->cdp & (1 << 7)) && sdma_requested(s, c)) {
        uint32_t moved;

        if (!s->budget) {
            return;
        }
        if (!c->todo) {
            c->todo = sdma_unit(c);     /* which a descriptor may have changed */
        }
        moved = sdma_move(s, n, c->todo);
        c->todo -= MIN(c->todo, moved);
        s->budget -= MIN(s->budget, 1);         /* blocks without elements are work too */
    }
}

/*
 * Transfers run inside the register access that starts them, not in the main loop: drivers wait
 * for every NAND page, and a busy host wakes the main loop late.
 */
static void sdma_kick(Omap3Sdma *s)
{
    s->rescan = true;
    if (s->running) {
        return;
    }
    s->running = true;
    s->budget = SDMA_BUDGET;
    while (s->rescan && s->budget) {
        uint32_t first = s->first;
        s->rescan = false;
        for (int i = 0; i < SDMA_CHANNELS; i++) {
            int n = (first + i) % SDMA_CHANNELS;
            sdma_channel(s, n);
            if (!s->budget) {
                s->first = (n + 1) % SDMA_CHANNELS;
                break;
            }
        }
    }
    if (!s->budget) {
        s->continued++;
        timer_mod(s->resume, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SDMA_PAUSE_MS);
    }
    s->running = false;
}

static void sdma_resume(void *opaque)
{
    sdma_kick(opaque);
}

static void sdma_request(void *opaque, int n, int level)
{
    Omap3Sdma *s = opaque;
    bool rise = level && !s->drq[n];
    s->drq[n] = level;
    if (rise) {
        sdma_kick(s);
    }
}

static uint64_t sdma_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Sdma *s = opaque;
    SdmaChan *c;

    if (a >= 0x80 && a < 0x80 + 0x60 * SDMA_CHANNELS) {
        c = &s->ch[(a - 0x80) / 0x60];
        switch ((a - 0x80) % 0x60) {
        case 0x00: return c->ccr;
        case 0x04: return c->clnk;
        case 0x08: return c->cicr;
        case 0x0c: return c->csr;
        case 0x10: return c->csdp;
        case 0x14: return c->cen;
        case 0x18: return c->cfn;
        case 0x1c: return c->cssa;
        case 0x20: return c->cdsa;
        case 0x24: return c->csei;
        case 0x28: return c->csfi;
        case 0x2c: return c->cdei;
        case 0x30: return c->cdfi;
        case 0x34: return c->src;
        case 0x38: return c->dst;
        case 0x3c: return c->elem;
        case 0x40: return c->frame;
        case 0x44: return c->color;
        case 0x50: return c->cdp;
        case 0x54: return c->cndp;
        case 0x58: return c->ccdn;
        }
        return 0;
    }
    switch (a) {
    case 0x00: return 0x50;
    case 0x08 ... 0x14: return s->irqstatus[(a - 8) / 4];
    case 0x18 ... 0x24: return s->irqenable[(a - 0x18) / 4];
    case 0x28: return 1;
    case 0x2c: return s->sysconfig;
    case 0x64: return 0x001c0000;               /* with linked list descriptors */
    case 0x6c: return 0x1ff;
    case 0x70: return 0xf3;
    case 0x74: return 0x5fff;
    case 0x78: return s->gcr;
    }
    return 0;
}

static void sdma_reset(DeviceState *dev)
{
    Omap3Sdma *s = OMAP3_SDMA(dev);
    memset(s->ch, 0, sizeof(s->ch));
    memset(s->irqstatus, 0, sizeof(s->irqstatus));
    memset(s->irqenable, 0, sizeof(s->irqenable));
    s->sysconfig = 0;
    s->gcr = 0x10010;
    s->first = 0;
    timer_del(s->resume);
    sdma_irq(s);
}

static void sdma_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Sdma *s = opaque;
    SdmaChan *c;
    int n;

    if (a >= 0x80 && a < 0x80 + 0x60 * SDMA_CHANNELS) {
        n = (a - 0x80) / 0x60;
        c = &s->ch[n];
        switch ((a - 0x80) % 0x60) {
        case 0x00: {
            bool was = c->ccr & (1 << 7);
            c->ccr = v & ~((1 << 9) | (1 << 10));
            if ((v & (1 << 7)) && !was) {
                sdma_enable(s, n);
                sdma_kick(s);
            }
            break;
        }
        case 0x04: c->clnk = v; break;
        case 0x08: c->cicr = v; break;
        case 0x0c: c->csr &= ~v; break;
        case 0x10: c->csdp = v; break;
        case 0x14: c->cen = v & 0xffffff; break;
        case 0x18: c->cfn = v & 0xffff; break;
        case 0x1c: c->cssa = v; break;
        case 0x20: c->cdsa = v; break;
        case 0x24: c->csei = (int16_t)v; break;
        case 0x28: c->csfi = v; break;
        case 0x2c: c->cdei = (int16_t)v; break;
        case 0x30: c->cdfi = v; break;
        case 0x44: c->color = v & 0xffffff; break;
        case 0x50:
            c->cdp = v & 0x7ff;
            sdma_kick(s);                       /* goes on if it was suspended */
            break;
        case 0x54: c->cndp = v & ~3u; break;
        case 0x58: c->ccdn = v & 0xffff; break;
        }
        return;
    }
    switch (a) {
    case 0x08 ... 0x14: s->irqstatus[(a - 8) / 4] &= ~v; break;
    case 0x18 ... 0x24: s->irqenable[(a - 0x18) / 4] = v; break;
    case 0x2c:
        if (v & 2) {
            sdma_reset(DEVICE(s));
        }
        s->sysconfig = v & ~2;
        break;
    case 0x78: s->gcr = v; break;
    }
    sdma_irq(s);
}

static Omap3RegKind sdma_kind(hwaddr a)
{
    if (a >= 0x80) {
        return (a - 0x80) % 0x60 == 0x0c ? OMAP3_REG_ONES : OMAP3_REG_WORD;     /* CSR */
    }
    return a >= 0x08 && a <= 0x14 ? OMAP3_REG_ONES : OMAP3_REG_WORD;
}

OMAP3_REG_OPS(sdma);

static void sdma_init(Object *obj)
{
    Omap3Sdma *s = OMAP3_SDMA(obj);
    memory_region_init_io(&s->mmio, obj, &sdma_ops, s, TYPE_OMAP3_SDMA, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    for (int i = 0; i < 4; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    qdev_init_gpio_in(DEVICE(obj), sdma_request, OMAP3_NUM_DREQ);
    object_property_add_uint64_ptr(obj, "continued", &s->continued, OBJ_PROP_FLAG_READ);
    s->resume = timer_new_ms(QEMU_CLOCK_VIRTUAL, sdma_resume, s);
}

static void sdma_realize(DeviceState *dev, Error **errp)
{
    Omap3Sdma *s = OMAP3_SDMA(dev);

    if (!s->memory) {
        error_setg(errp, "omap3-sdma: the memory property is not set");
        return;
    }
    address_space_init(&s->as, s->memory, "omap3-sdma");
}

static const Property sdma_props[] = {
    DEFINE_PROP_LINK("memory", Omap3Sdma, memory, TYPE_MEMORY_REGION, MemoryRegion *),
};

static void sdma_class_init(ObjectClass *oc, void *data)
{
    DEVICE_CLASS(oc)->realize = sdma_realize;
    device_class_set_props(DEVICE_CLASS(oc), sdma_props);
    device_class_set_legacy_reset(DEVICE_CLASS(oc), sdma_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

/* ----------------------------------------------------------------- HSMMC */

#define MMC_CC   (1 << 0)
#define MMC_TC   (1 << 1)
#define MMC_BWR  (1 << 4)
#define MMC_BRR  (1 << 5)
#define MMC_ERRI (1 << 15)
#define MMC_CTO  (1 << 16)
#define MMC_DTO  (1 << 20)

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Hsmmc, OMAP3_HSMMC)
struct Omap3Hsmmc {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    SDBus bus;
    qemu_irq irq, dma_tx, dma_rx;
    QEMUTimer *cmd_timer, *data_timer;
    uint32_t sysconfig, csre, con, pwcnt, blk, arg, cmd, rsp[4], hctl, sysctl;
    uint32_t stat, ie, ise, ac12, capa;
    uint8_t buf[2048];
    uint32_t pos, len, blocks;
    bool reading, writing, waiting;     /* waiting: for the next block to read */
};

static void mmc_update(Omap3Hsmmc *s)
{
    /* A request can run the whole transfer before it returns, so the interrupt comes last. */
    qemu_set_irq(s->dma_rx, s->reading && !s->waiting && (s->cmd & 1));
    qemu_set_irq(s->dma_tx, s->writing && (s->cmd & 1));
    qemu_set_irq(s->irq, !!(s->stat & s->ise));
}

static void mmc_set(Omap3Hsmmc *s, uint32_t bits)
{
    s->stat |= bits & s->ie;
}

static void mmc_auto_stop(Omap3Hsmmc *s)
{
    if (s->cmd & 4) {                           /* automatic CMD12 */
        SDRequest rq = { .cmd = 12 };
        uint8_t r[16];
        sdbus_do_command(&s->bus, &rq, r, sizeof(r));
        s->rsp[3] = ldl_be_p(r);
    }
}

static void mmc_fill(Omap3Hsmmc *s)
{
    if (!sdbus_data_ready(&s->bus)) {           /* the card sends nothing: 2^(13 + DTO) clocks of the bus, then an error */
        int div = MAX(extract32(s->sysctl, 6, 10), 1);
        s->waiting = true;
        timer_mod(s->data_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  muldiv64((uint64_t)div << (13 + extract32(s->sysctl, 16, 4)), NANOSECONDS_PER_SECOND, 96000000));
        return;
    }
    s->waiting = false;
    sdbus_read_data(&s->bus, s->buf, s->len);
    s->pos = 0;
    mmc_set(s, MMC_BRR);
}

static void mmc_data_timeout(void *opaque)
{
    Omap3Hsmmc *s = opaque;
    if (s->reading && s->waiting) {
        s->reading = s->waiting = false;
        mmc_set(s, MMC_DTO);
        mmc_update(s);
    }
}

static void mmc_block_done(Omap3Hsmmc *s)
{
    bool more = (s->cmd & (1 << 5)) && (!(s->cmd & 2) || --s->blocks);

    s->pos = 0;
    if (more) {
        if (s->reading) {
            mmc_fill(s);
        } else {
            mmc_set(s, MMC_BWR);
        }
        return;
    }
    s->reading = s->writing = false;
    mmc_auto_stop(s);
    mmc_set(s, MMC_TC);
}

static void mmc_command(Omap3Hsmmc *s)
{
    SDRequest rq = { .cmd = extract32(s->cmd, 24, 6), .arg = s->arg };
    uint8_t r[16] = { 0 };
    int type = extract32(s->cmd, 16, 2);
    size_t n;

    if (s->con & 2) {                           /* INIT stream: 80 clocks, no command */
        mmc_set(s, MMC_CC);
        return;
    }
    if (rq.cmd == 1 && (rq.arg & 0x80)) {
        /* Not hardware: QEMU's card knows no 1.8 V supply, so it is asked for 3 V, and the bit is put into its answer */
        rq.arg |= 0x00ff8000;
    }
    n = sdbus_do_command(&s->bus, &rq, r, sizeof(r));
    if (rq.cmd == 1 && n) {
        r[3] |= 0x80;
    }
    qemu_log_mask(LOG_UNIMP, "hsmmc: CMD%d arg %08x cmd %08x -> %zu %08x blk %08x\n",
                  rq.cmd, rq.arg, s->cmd, n, ldl_be_p(r), s->blk);
    if (type && !n) {
        s->stat |= MMC_CTO & s->ie;
        return;
    }
    if (n == 16) {
        for (int i = 0; i < 4; i++) {
            s->rsp[3 - i] = ldl_be_p(r + 4 * i);
        }
    } else if (n) {
        s->rsp[0] = ldl_be_p(r);
    }
    mmc_set(s, MMC_CC);
    if (s->cmd & (1 << 21)) {                   /* data present */
        s->len = MIN(s->blk & 0x7ff, sizeof(s->buf));
        s->blocks = s->blk >> 16;
        s->pos = 0;
        s->reading = s->cmd & 0x10;
        s->writing = !s->reading;
        if (s->reading) {
            mmc_fill(s);
        } else {
            mmc_set(s, MMC_BWR);
        }
    } else if (type == 3) {
        mmc_set(s, MMC_TC);                     /* busy finished */
    }
}

/*
 * Commands take their time on the bus. The QNX driver records that it is waiting only after it has
 * written CMD, and drops an interrupt that arrives earlier.
 */
static void mmc_start(Omap3Hsmmc *s)
{
    int div = MAX(extract32(s->sysctl, 6, 10), 1);
    int clocks = 48 + 8 + (extract32(s->cmd, 16, 2) == 1 ? 136 : 48);

    timer_mod(s->cmd_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              muldiv64(clocks * div, NANOSECONDS_PER_SECOND, 96000000));
}

static void mmc_timer(void *opaque)
{
    Omap3Hsmmc *s = opaque;
    mmc_command(s);
    mmc_update(s);
}

static uint64_t mmc_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Hsmmc *s = opaque;
    uint32_t v = 0;

    switch (a) {
    case 0x10: return s->sysconfig;
    case 0x14: return 1;
    case 0x24: return s->csre;
    case 0x2c: return s->con;
    case 0x30: return s->pwcnt;
    case 0x104: return s->blk;
    case 0x108: return s->arg;
    case 0x10c: return s->cmd;
    case 0x110 ... 0x11c: return s->rsp[(a - 0x110) / 4];
    case 0x120:
        if (s->reading && !s->waiting) {
            memcpy(&v, s->buf + s->pos, MIN(4, s->len - s->pos));
            s->pos += 4;
            if (s->pos >= s->len) {
                mmc_block_done(s);
            }
            mmc_update(s);
        }
        return le32_to_cpu(v);
    case 0x124:
        return (s->reading ? 0x200 | (s->waiting ? 0 : 1 << 11) | 4 : 0) |
               (s->writing ? 0x100 | (1 << 10) | 4 : 0) |
               (timer_pending(s->cmd_timer) ? 1 : 0) | 0x01f70000;
    case 0x128: return s->hctl;
    case 0x12c: return s->sysctl | ((s->sysctl & 1) << 1);
    case 0x130: return s->stat | (s->stat >> 16 ? MMC_ERRI : 0);
    case 0x134: return s->ie;
    case 0x138: return s->ise;
    case 0x13c: return s->ac12;
    case 0x140: return s->capa;
    case 0x1fc: return 0x26010000;
    }
    return 0;
}

static void mmc_reset(DeviceState *dev)
{
    Omap3Hsmmc *s = OMAP3_HSMMC(dev);
    s->sysconfig = s->csre = s->con = s->pwcnt = s->blk = s->arg = s->cmd = 0;
    s->hctl = s->sysctl = s->stat = s->ie = s->ise = s->ac12 = 0;
    s->capa = 0x06e10080;
    timer_del(s->cmd_timer);
    timer_del(s->data_timer);
    s->reading = s->writing = s->waiting = false;
    mmc_update(s);
}

static void mmc_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Hsmmc *s = opaque;
    uint32_t w = cpu_to_le32(v);

    switch (a) {
    case 0x10:
        if (v & 2) {
            mmc_reset(DEVICE(s));
        }
        s->sysconfig = v & ~2;
        break;
    case 0x24: s->csre = v; break;
    case 0x2c: s->con = v; break;
    case 0x30: s->pwcnt = v; break;
    case 0x104: s->blk = v; break;
    case 0x108: s->arg = v; break;
    case 0x10c: s->cmd = v; mmc_start(s); break;
    case 0x120:
        if (s->writing) {
            memcpy(s->buf + s->pos, &w, MIN(4, s->len - s->pos));
            s->pos += 4;
            if (s->pos >= s->len) {
                sdbus_write_data(&s->bus, s->buf, s->len);
                mmc_block_done(s);
            }
        }
        break;
    case 0x128: s->hctl = v; break;
    case 0x12c:
        if (v & (7 << 24)) {
            s->reading = s->writing = s->waiting = false;
            timer_del(s->cmd_timer);
            timer_del(s->data_timer);
            if (v & (1 << 24)) {
                s->stat = 0;
            }
        }
        s->sysctl = v & ~(7 << 24);
        break;
    case 0x130: s->stat &= ~v; break;
    case 0x134: s->ie = v; break;
    case 0x138: s->ise = v; break;
    case 0x140: s->capa |= v & (7 << 24); break;
    }
    mmc_update(s);
}

static Omap3RegKind mmc_kind(hwaddr a)
{
    return a == 0x120 ? OMAP3_REG_DATA : a == 0x130 ? OMAP3_REG_ONES : OMAP3_REG_WORD;
}

OMAP3_REG_OPS(mmc);

static void mmc_init(Object *obj)
{
    Omap3Hsmmc *s = OMAP3_HSMMC(obj);
    s->cmd_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mmc_timer, s);
    s->data_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mmc_data_timeout, s);
    memory_region_init_io(&s->mmio, obj, &mmc_ops, s, TYPE_OMAP3_HSMMC, 0x1000);
    s->mmio.disable_reentrancy_guard = true;    /* SDMA reads the data register back */
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->dma_tx, "dma-tx", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->dma_rx, "dma-rx", 1);
    qbus_init(&s->bus, sizeof(s->bus), TYPE_SD_BUS, DEVICE(obj), "sd-bus");
}

static void mmc_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), mmc_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

/* ------------------------------------------------------------------- I2C */

#define I2C_AL   (1 << 0)
#define I2C_NACK (1 << 1)
#define I2C_ARDY (1 << 2)
#define I2C_RRDY (1 << 3)
#define I2C_XRDY (1 << 4)
#define I2C_BF   (1 << 8)
#define I2C_BB   (1 << 12)
#define I2C_RDR  (1 << 13)
#define I2C_XDR  (1 << 14)

OBJECT_DECLARE_SIMPLE_TYPE(Omap3I2c, OMAP3_I2C)
struct Omap3I2c {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    I2CBus *bus;
    qemu_irq irq;
    uint16_t ie, stat, we, buf, cnt, sysc, con, oa, sa, psc, scll, sclh, systest;
    uint32_t left;
    bool active, recv;
    DECLARE_BITMAP(absent, 128);                /* addresses already reported */
};

static void i2c_irq(Omap3I2c *s)
{
    qemu_set_irq(s->irq, !!(s->stat & s->ie));
}

static void i2c_ready(Omap3I2c *s)
{
    uint32_t thr = (s->recv ? (s->buf >> 8) & 0x3f : s->buf & 0x3f) + 1;

    if (!s->active) {
        return;
    }
    if (s->left) {
        /* Tail smaller than the threshold: signalled through the "draining" bits. */
        bool tail = thr > 1 && s->left < thr;
        s->stat |= s->recv ? (tail ? I2C_RDR : I2C_RRDY) : (tail ? I2C_XDR : I2C_XRDY);
        return;
    }
    s->stat |= I2C_ARDY;
    if (s->con & 2) {                           /* STP */
        i2c_end_transfer(s->bus);
        s->active = false;
        s->stat |= I2C_BF;
        s->stat &= ~I2C_BB;
        s->con &= ~(0x403);                     /* back to slave mode, as the hardware does */
    }
}

static void i2c_start_xfer(Omap3I2c *s)
{
    s->recv = !(s->con & 0x200);
    s->left = s->cnt;
    s->con &= ~1;
    if (i2c_start_transfer(s->bus, s->sa & 0x7f, s->recv)) {
        /* once each: dev-tuner asks for its missing chip hundreds of times a second */
        if (qemu_loglevel_mask(LOG_UNIMP) && !test_and_set_bit(s->sa & 0x7f, s->absent)) {
            qemu_log("omap3-i2c %08x: no device at %02x\n", (unsigned)s->mmio.addr, s->sa & 0x7f);
        }
        s->active = false;
        s->stat |= I2C_NACK;
        if (s->con & 2) {
            s->con &= ~0x402;
        }
        return;
    }
    s->active = true;
    s->stat |= I2C_BB;
    i2c_ready(s);
}

static uint64_t i2c_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3I2c *s = opaque;
    uint16_t v;

    switch (a) {
    case 0x00: return 0x40;
    case 0x04: return s->ie;
    case 0x08: return s->stat;
    case 0x0c: return s->we;
    case 0x10: return 1;
    case 0x14: return s->buf;
    case 0x18: return s->active ? s->left : s->cnt;
    case 0x1c:
        if (!s->active || !s->recv || !s->left) {
            return 0;
        }
        v = i2c_recv(s->bus);
        s->left--;
        if (!s->left) {
            i2c_nack(s->bus);
            s->stat &= ~(I2C_RRDY | I2C_RDR);
            i2c_ready(s);
            i2c_irq(s);
        }
        return v;
    case 0x20: return s->sysc;
    case 0x24: return s->con;
    case 0x28: return s->oa;
    case 0x2c: return s->sa;
    case 0x30: return s->psc;
    case 0x34: return s->scll;
    case 0x38: return s->sclh;
    case 0x3c: return s->systest;
    case 0x40: {                                /* BUFSTAT */
        uint32_t n = MIN(s->left, 8);
        return s->active ? (s->recv ? n << 8 : n) | 0x0 : 0;
    }
    }
    return 0;
}

static void i2c_reset(DeviceState *dev)
{
    Omap3I2c *s = OMAP3_I2C(dev);
    if (s->active) {
        i2c_end_transfer(s->bus);
    }
    s->ie = s->stat = s->we = s->buf = s->cnt = s->sysc = s->con = 0;
    s->oa = s->sa = s->psc = s->scll = s->sclh = s->systest = 0;
    s->active = false;
    i2c_irq(s);
}

static void i2c_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3I2c *s = opaque;

    switch (a) {
    case 0x04: s->ie = v; break;
    case 0x08:
        s->stat &= ~(v & ~I2C_BB);
        if (s->left && (v & (I2C_RRDY | I2C_XRDY | I2C_RDR | I2C_XDR))) {
            i2c_ready(s);
        }
        break;
    case 0x0c: s->we = v; break;
    case 0x14: s->buf = v; break;
    case 0x18: s->cnt = v; break;
    case 0x1c:
        if (s->active && !s->recv && s->left) {
            s->left--;
            if (i2c_send(s->bus, v)) {
                s->stat |= I2C_NACK;
            }
            if (!s->left) {
                s->stat &= ~(I2C_XRDY | I2C_XDR);
                i2c_ready(s);
            }
        }
        break;
    case 0x20:
        if (v & 2) {
            i2c_reset(DEVICE(s));
        }
        s->sysc = v & ~2;
        break;
    case 0x24:
        if (!(v & 0x8000)) {                    /* off: FIFO and status are cleared, the settings stay */
            if (s->active) {
                i2c_end_transfer(s->bus);
            }
            s->active = false;
            s->left = s->stat = 0;
            s->con = v;
            break;
        }
        s->con = v;
        if ((v & 0x401) == 0x401) {
            i2c_start_xfer(s);
        } else if ((v & 0x402) == 0x402 && s->active) {
            i2c_ready(s);
        }
        break;
    case 0x28: s->oa = v; break;
    case 0x2c: s->sa = v; break;
    case 0x30: s->psc = v; break;
    case 0x34: s->scll = v; break;
    case 0x38: s->sclh = v; break;
    case 0x3c: s->systest = v; break;
    }
    i2c_irq(s);
}

static const MemoryRegionOps i2c_ops = {
    .read = i2c_read, .write = i2c_write, .endianness = DEVICE_LITTLE_ENDIAN,
};

static void i2c_init(Object *obj)
{
    Omap3I2c *s = OMAP3_I2C(obj);
    memory_region_init_io(&s->mmio, obj, &i2c_ops, s, TYPE_OMAP3_I2C, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
}

static void i2c_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), i2c_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

/* ------------------------------------------- I2C chip with plain registers */

OBJECT_DECLARE_SIMPLE_TYPE(CmcI2cRegs, CMC_I2C_REGS)
struct CmcI2cRegs {
    I2CSlave parent_obj;
    uint8_t regs[256], ptr;
    bool have_ptr;
};

static int regs_event(I2CSlave *i, enum i2c_event ev)
{
    CmcI2cRegs *s = CMC_I2C_REGS(i);
    if (ev == I2C_START_SEND) {
        s->have_ptr = false;
    }
    return 0;
}

static int regs_send(I2CSlave *i, uint8_t v)
{
    CmcI2cRegs *s = CMC_I2C_REGS(i);
    if (!s->have_ptr) {
        s->ptr = v;
        s->have_ptr = true;
    } else {
        s->regs[s->ptr++] = v;
    }
    return 0;
}

static uint8_t regs_recv(I2CSlave *i)
{
    CmcI2cRegs *s = CMC_I2C_REGS(i);
    return s->regs[s->ptr++];
}

static void regs_class_init(ObjectClass *oc, void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(oc);
    k->event = regs_event;
    k->send = regs_send;
    k->recv = regs_recv;
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

/* ------------------------------------------------ HD Radio processor (I2C1, 0x17) */
/* Enough of the iBiquity HD Radio baseband of a US unit for the update: its step HD_FIRMWARE runs hdupdate, which
 * asks the chip for its firmware version (an "LM" message, opcode 0x80). Without a chip the question is refused, the
 * script of the step fails and the update never completes. This one answers with the version in the name of the
 * hdcurrent.bin of 18.45.01, so hdupdate finds it installed, prints "100" and "DONE" and writes nothing. The version
 * is taken from that name; no real chip was asked. Programming (opcode 0x84) has no model: if an update brings
 * another version, or hdupdate is given -f, it waits for an answer that does not come.
 *
 * A message, both ways: A5 A5, count, instance, length (16 bits, little-endian, the whole message), opcode, status,
 * number of segments and current segment (16 bits each), data, and the sum of all bytes before it (mod 256).
 * hdupdate writes one and then reads 65 bytes: the length of the answer, the answer and zeros.
 * With CMC_LOG=unimp each exchange is in qemu.log. */

#define HD_VERSION "STA680-51001569-0D000003-C0004.101"

OBJECT_DECLARE_SIMPLE_TYPE(CmcHdChip, CMC_HD_CHIP)
struct CmcHdChip {
    I2CSlave parent_obj;
    uint8_t req[128];           /* the message written */
    unsigned req_len;
    uint8_t reply[65];          /* what is read: length, message, zeros */
    unsigned reply_len, reply_pos;
    bool sending;
};

static void hd_build_reply(CmcHdChip *s)
{
    const uint8_t *q = s->req;
    uint8_t *r = s->reply + 1;
    unsigned p = 12, n, i;
    uint8_t sum = 0;

    memset(s->reply, 0, sizeof s->reply);
    r[0] = r[1] = 0xA5;
    for (i = 2; i < 12; i++) {          /* count, instance, opcode and segments as asked */
        if (i != 4 && i != 5 && i != 7 && i < s->req_len) {
            r[i] = q[i];
        }
    }
    r[7] = 0x01;                        /* status: received */
    if (s->req_len > 6 && q[6] == 0x80) {
        r[p++] = 0x01;                  /* a byte hdupdate skips */
        memcpy(r + p, HD_VERSION, strlen(HD_VERSION) + 1);
        p += strlen(HD_VERSION) + 2;
    }
    n = p + 1;
    r[4] = n;
    r[5] = n >> 8;
    for (i = 0; i < n - 1; i++) {
        sum += r[i];
    }
    r[n - 1] = sum;
    s->reply[0] = n;
    s->reply_len = n + 1;
    s->reply_pos = 0;
    qemu_log_mask(LOG_UNIMP, "cmc-hd-chip: opcode %02x, answer of %u bytes\n", s->req_len > 6 ? q[6] : 0, n);
}

static int hd_event(I2CSlave *i, enum i2c_event ev)
{
    CmcHdChip *s = CMC_HD_CHIP(i);
    if (ev == I2C_START_SEND) {
        s->req_len = 0;
        s->sending = true;
    } else if (ev == I2C_START_RECV) {
        s->sending = false;
        hd_build_reply(s);
    }
    return 0;
}

static int hd_send(I2CSlave *i, uint8_t v)
{
    CmcHdChip *s = CMC_HD_CHIP(i);
    if (s->req_len < sizeof s->req) {
        s->req[s->req_len++] = v;
    }
    return 0;
}

static uint8_t hd_recv(I2CSlave *i)
{
    CmcHdChip *s = CMC_HD_CHIP(i);
    return s->reply_pos < s->reply_len ? s->reply[s->reply_pos++] : 0;
}

static void hd_class_init(ObjectClass *oc, void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(oc);
    k->event = hd_event;
    k->send = hd_send;
    k->recv = hd_recv;
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

/* ----------------------------------------------------------------- McSPI */

typedef struct SpiChan {
    uint32_t conf, ctrl;
    uint32_t rx[64], rd, n;     /* receive FIFO; one word deep unless FFER is set */
    uint32_t moved;             /* words since enable, for the FIFO word count */
} SpiChan;

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Mcspi, OMAP3_MCSPI)
struct Omap3Mcspi {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    SSIBus *bus;
    qemu_irq irq, drq_tx[4], drq_rx[4], cs[4];
    uint32_t sysconfig, irqstatus, irqenable, wken, syst, modul, xfer;
    SpiChan ch[4];
    uint32_t devices;           /* property: chip selects with a device on the bus, one bit each */
    uint32_t reported;
};

static uint32_t spi_depth(const SpiChan *c)
{
    return (c->conf & (1 << 28)) ? 64 : 1;
}

static bool spi_tx_ready(const SpiChan *c)
{
    int trm = extract32(c->conf, 12, 2);
    return (c->ctrl & 1) && trm != 1 && (c->n < spi_depth(c) || trm == 2);
}

static bool spi_rx_ready(const Omap3Mcspi *s, const SpiChan *c)
{
    uint32_t level = (c->conf & (1 << 28)) ? ((s->xfer >> 8) & 0x3f) + 1 : 1;
    return (c->ctrl & 1) && extract32(c->conf, 12, 2) != 2 && c->n >= level;
}

static void spi_update(Omap3Mcspi *s)
{
    for (int i = 0; i < 4; i++) {
        SpiChan *c = &s->ch[i];
        s->irqstatus |= (spi_tx_ready(c) ? 1u : 0) << (4 * i);
        s->irqstatus |= (spi_rx_ready(s, c) ? 4u : 0) << (4 * i);
        /* each request may move data, so evaluate them one after the other */
        qemu_set_irq(s->drq_rx[i], spi_rx_ready(s, c) && (c->conf & (1 << 15)));
        qemu_set_irq(s->drq_tx[i], spi_tx_ready(c) && (c->conf & (1 << 14)));
        qemu_set_irq(s->drq_rx[i], spi_rx_ready(s, c) && (c->conf & (1 << 15)));
    }
    qemu_set_irq(s->irq, !!(s->irqstatus & s->irqenable));
}

static void spi_shift(Omap3Mcspi *s, int n, uint32_t v)
{
    SpiChan *c = &s->ch[n];
    int bits = extract32(c->conf, 7, 5) + 1;
    bool present = s->devices & (1u << n);
    uint32_t r = 0;

    if (!present && qemu_loglevel_mask(LOG_UNIMP) && !(s->reported & (1u << n))) {
        s->reported |= 1u << n;
        qemu_log("omap3-mcspi %08x: no model of the device on chip select %d, writes are dropped "
                 "and reads give 0 (real values unknown)\n", (unsigned)s->mmio.addr, n);
    }
    if (!(c->conf & (1 << 20))) {               /* chip select by the controller, for each word */
        qemu_set_irq(s->cs[n], 0);
    }
    for (int left = QEMU_ALIGN_UP(bits, 8); left > 0; left -= 8) {
        r = (r << 8) | (present ? ssi_transfer(s->bus, (v >> (left - 8)) & 0xff) & 0xff : 0);
    }
    if (!(c->conf & (1 << 20))) {
        qemu_set_irq(s->cs[n], 1);
    }
    if (extract32(c->conf, 12, 2) != 2) {
        if (c->n < 64) {
            c->rx[(c->rd + c->n++) % 64] = r;
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "omap3-mcspi: receive overflow\n");
        }
    }
    c->moved++;
    if ((s->xfer >> 16) && c->moved == (s->xfer >> 16)) {
        s->irqstatus |= 1 << 17;                /* EOW */
    }
}

static uint64_t spi_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Mcspi *s = opaque;

    if (a >= 0x2c && a < 0x2c + 0x14 * 4) {
        int n = (a - 0x2c) / 0x14;
        SpiChan *c = &s->ch[n];
        uint32_t v;
        switch ((a - 0x2c) % 0x14) {
        case 0x00: return c->conf;
        case 0x04: return (c->n ? 1 : 0) | 2 | 4 | 8;
        case 0x08: return c->ctrl;
        case 0x10:
            v = c->rx[c->rd % 64];
            if (c->n) {
                c->rd++;
                c->n--;
            }
            if ((c->ctrl & 1) && extract32(c->conf, 12, 2) == 1) {
                spi_shift(s, n, 0);             /* receive only: next word */
            }
            spi_update(s);
            return v;
        }
        return 0;
    }
    switch (a) {
    case 0x00: return 0x21;
    case 0x10: return s->sysconfig;
    case 0x14: return 1;
    case 0x18: return s->irqstatus;
    case 0x1c: return s->irqenable;
    case 0x20: return s->wken;
    case 0x24: return s->syst;
    case 0x28: return s->modul;
    case 0x7c: return s->xfer;
    }
    return 0;
}

static void spi_reset(DeviceState *dev)
{
    Omap3Mcspi *s = OMAP3_MCSPI(dev);
    s->irqstatus = s->irqenable = s->wken = s->syst = s->xfer = 0;
    s->sysconfig = 0x15;
    s->modul = 4;
    memset(s->ch, 0, sizeof(s->ch));
    for (int i = 0; i < 4; i++) {
        s->ch[i].conf = 0x00060000;
        qemu_set_irq(s->cs[i], 1);
    }
    spi_update(s);
}

static void spi_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Mcspi *s = opaque;

    if (a >= 0x2c && a < 0x2c + 0x14 * 4) {
        int n = (a - 0x2c) / 0x14;
        SpiChan *c = &s->ch[n];
        switch ((a - 0x2c) % 0x14) {
        case 0x00:
            if ((c->conf ^ v) & (1 << 20)) {    /* FORCE drives the chip select */
                qemu_set_irq(s->cs[n], !(v & (1 << 20)));
            }
            c->conf = v;
            break;
        case 0x08:
            if ((v & 1) && !(c->ctrl & 1)) {
                c->moved = 0;
                c->n = 0;
                c->ctrl = v;
                if (extract32(c->conf, 12, 2) == 1) {
                    spi_shift(s, n, 0);
                }
            }
            c->ctrl = v;
            break;
        case 0x0c:
            if (c->ctrl & 1) {
                spi_shift(s, n, v);
            }
            break;
        }
    } else {
        switch (a) {
        case 0x10:
            if (v & 2) {
                spi_reset(DEVICE(s));
            }
            s->sysconfig = v & ~2;
            break;
        case 0x18: s->irqstatus &= ~v; break;
        case 0x1c: s->irqenable = v; break;
        case 0x20: s->wken = v; break;
        case 0x24: s->syst = v; break;
        case 0x28: s->modul = v; break;
        case 0x7c: s->xfer = v; break;
        }
    }
    spi_update(s);
}

static Omap3RegKind spi_kind(hwaddr a)
{
    if (a >= 0x2c && a < 0x2c + 0x14 * 4 && (a - 0x2c) % 0x14 >= 0x0c) {
        return OMAP3_REG_DATA;                  /* TX, RX */
    }
    return a == 0x18 ? OMAP3_REG_ONES : OMAP3_REG_WORD;
}

OMAP3_REG_OPS(spi);

static void spi_init(Object *obj)
{
    Omap3Mcspi *s = OMAP3_MCSPI(obj);
    memory_region_init_io(&s->mmio, obj, &spi_ops, s, TYPE_OMAP3_MCSPI, 0x1000);
    s->mmio.disable_reentrancy_guard = true;    /* SDMA reads the data register back */
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), s->drq_tx, "dma-tx", 4);
    qdev_init_gpio_out_named(DEVICE(obj), s->drq_rx, "dma-rx", 4);
    qdev_init_gpio_out_named(DEVICE(obj), s->cs, "cs", 4);
    s->bus = ssi_create_bus(DEVICE(obj), "spi");
}

static const Property spi_props[] = {
    DEFINE_PROP_UINT32("devices", Omap3Mcspi, devices, 0),
};

static void spi_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), spi_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
    device_class_set_props(DEVICE_CLASS(oc), spi_props);
}

static const TypeInfo omap3_io_types[] = {
    { .name = TYPE_CMC_I2C_REGS, .parent = TYPE_I2C_SLAVE,
      .instance_size = sizeof(CmcI2cRegs), .class_init = regs_class_init },
    { .name = TYPE_CMC_HD_CHIP, .parent = TYPE_I2C_SLAVE,
      .instance_size = sizeof(CmcHdChip), .class_init = hd_class_init },
    { .name = TYPE_OMAP3_SDMA, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Sdma), .instance_init = sdma_init,
      .class_init = sdma_class_init },
    { .name = TYPE_OMAP3_HSMMC, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Hsmmc), .instance_init = mmc_init,
      .class_init = mmc_class_init },
    { .name = TYPE_OMAP3_I2C, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3I2c), .instance_init = i2c_init,
      .class_init = i2c_class_init },
    { .name = TYPE_OMAP3_MCSPI, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Mcspi), .instance_init = spi_init,
      .class_init = spi_class_init },
};
DEFINE_TYPES(omap3_io_types)
