/*
 * OMAP3730 McBSP serial ports: registers, FIFOs, DMA requests and interrupt as the QNX drivers
 * deva-ctrl-omap35xx-dsp/-bt use them. Words leave the transmit FIFO at the programmed frame
 * rate; a port with an audiodev plays them as stereo. The receiver delivers silence.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "qapi/error.h"
#include "audio/audio.h"
#include "hw/qdev-properties.h"
#include "omap3.h"

/* McBSP_CLKS on the board: the driver divides 0xbb8000 Hz, and bt_wicome_start.sh names it */
#define MCBSP_CLKS      12288000
#define MCBSP_MAX_FIFO  1280                    /* McBSP2; the others have 128 words */
#define MCBSP_PERIOD_NS (2 * SCALE_MS)
/*
 * Periods made up after a stall of the host. The guest stood still too, perhaps with a DMA interrupt not yet
 * served. If the sound ran on to the next one, both would become one, and io-audio, which counts them,
 * would write behind the reader for the rest of the track. Its fragments last 8 periods.
 */
#define MCBSP_MAX_LAG   2
#define RING_FRAMES     16384
#define PREFILL_MS      40                      /* absorbs the jitter of a busy host */

enum {
    DRR = 0x00, DXR = 0x08, SPCR2 = 0x10, SPCR1 = 0x14, RCR2 = 0x18, RCR1 = 0x1c,
    XCR2 = 0x20, XCR1 = 0x24, SRGR2 = 0x28, SRGR1 = 0x2c, MCR2 = 0x30, MCR1 = 0x34,
    RCERA = 0x38, RCERB = 0x3c, XCERA = 0x40, XCERB = 0x44, SYSCONFIG = 0x8c,
    THRSH2 = 0x90, THRSH1 = 0x94, IRQSTATUS = 0xa0, IRQENABLE = 0xa4, XCCR = 0xac,
    RCCR = 0xb0, XBUFFSTAT = 0xb4, RBUFFSTAT = 0xb8, REGS_END = 0x100,
};

/* Bits the model acts on; any other one that the guest sets is reported once. Registers that are
 * not here are not modelled at all, among them the pin control (0x48) and the sidetone. */
static const uint32_t modelled[REGS_END / 4] = {
    [DXR / 4] = ~0u,
    [SPCR2 / 4] = 0x0081,               /* frame sync generator, transmitter on */
    [SPCR1 / 4] = 0x0001,
    [RCR2 / 4] = 0xff00, [RCR1 / 4] = 0x7f00,   /* phases, words per frame */
    [XCR2 / 4] = 0xff00, [XCR1 / 4] = 0x7fe0,   /* and the word length of the transmitter */
    [SRGR2 / 4] = 0x0fff, [SRGR1 / 4] = 0x00ff, /* frame period, clock divider */
    [MCR2 / 4] = 0x0003, [MCR1 / 4] = 0x0001,
    [RCERA / 4] = 0xffff, [RCERB / 4] = 0xffff, [XCERA / 4] = 0xffff, [XCERB / 4] = 0xffff,
    [SYSCONFIG / 4] = 0x0002, [THRSH2 / 4] = 0x07ff, [THRSH1 / 4] = 0x07ff,
    [IRQSTATUS / 4] = ~0u, [IRQENABLE / 4] = 0x0d2a,
    [XCCR / 4] = 0x0001, [RCCR / 4] = 0x0001,
};

#define IRQ_RSYNC       (1 << 1)
#define IRQ_RRDY        (1 << 3)
#define IRQ_ROVFL       (1 << 5)
#define IRQ_XSYNC       (1 << 8)
#define IRQ_XRDY        (1 << 10)
#define IRQ_XUNDFL      (1 << 11)

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Mcbsp, OMAP3_MCBSP)
struct Omap3Mcbsp {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq, drq_tx, drq_rx;
    uint32_t fifo_words;                        /* property */
    uint32_t regs[REGS_END / 4];
    uint32_t reported[REGS_END / 4];            /* unmodelled bits already in the log */
    DECLARE_BITMAP(read_reported, REGS_END / 4);

    uint32_t tx[MCBSP_MAX_FIFO], tx_rd, tx_n, rx_n;
    bool tx_drq, rx_drq, tx_on, rx_on, busy;
    QEMUTimer *timer;
    int64_t tx_t, rx_t;                         /* time up to which frames were moved */
    uint64_t frames, underruns, late;

    QEMUSoundCard card;
    SWVoiceOut *voice;
    int voice_rate;
    bool playing, primed;
    int16_t ring[RING_FRAMES][2];
    uint32_t head, tail;                        /* free running */
};

#define R(s, off) ((s)->regs[(off) / 4])

static uint32_t mcbsp_rate(const Omap3Mcbsp *s)
{
    uint32_t div = (R(s, SRGR1) & 0xff) + 1, period = (R(s, SRGR2) & 0xfff) + 1;
    return MAX(MCBSP_CLKS / (div * period), 1);
}

/* Words the DMA supplies per frame: enabled TDM channels, else the words of one or two phases */
static uint32_t mcbsp_words(uint32_t mcm, uint32_t cera, uint32_t cerb, uint32_t cr1, uint32_t cr2)
{
    uint32_t n;
    if (mcm) {
        n = ctpop32((cera & 0xffff) | cerb << 16);
    } else {
        n = extract32(cr1, 8, 7) + 1 + (cr2 & 0x8000 ? extract32(cr2, 8, 7) + 1 : 0);
    }
    return MAX(n, 1);
}

static uint32_t mcbsp_tx_words(const Omap3Mcbsp *s)
{
    return mcbsp_words(R(s, MCR2) & 3, R(s, XCERA), R(s, XCERB), R(s, XCR1), R(s, XCR2));
}

/* --------------------------------------------------------------- host side */

static void mcbsp_audio_cb(void *opaque, int avail)
{
    Omap3Mcbsp *s = opaque;

    if (!s->primed) {
        if (s->tx_on && s->head - s->tail < s->voice_rate * PREFILL_MS / 1000) {
            return;
        }
        s->primed = true;
    }
    while (avail >= 4 && s->head != s->tail) {
        uint32_t i = s->tail % RING_FRAMES;
        uint32_t n = MIN(MIN(s->head - s->tail, RING_FRAMES - i), avail / 4);
        size_t done = AUD_write(s->voice, s->ring[i], n * 4);
        if (!done) {
            return;
        }
        s->tail += done / 4;
        avail -= done;
    }
    if (s->head == s->tail) {
        s->primed = false;
        if (!s->tx_on) {
            s->playing = false;
            AUD_set_active_out(s->voice, 0);
        }
    }
}

static void mcbsp_voice_start(Omap3Mcbsp *s)
{
    int rate = mcbsp_rate(s);

    if (!s->card.name) {
        return;
    }
    if (!s->voice || rate != s->voice_rate) {
        struct audsettings as = { .freq = rate, .nchannels = 2, .fmt = AUDIO_FORMAT_S16 };
        s->voice_rate = rate;
        s->head = s->tail = 0;
        s->playing = false;                     /* a reopened voice starts switched off */
        s->voice = AUD_open_out(&s->card, s->voice, "cmc.mcbsp", s, mcbsp_audio_cb, &as);
    }
    if (s->voice && !s->playing) {
        s->playing = true;
        s->primed = false;
        AUD_set_active_out(s->voice, 1);
    }
}

/*
 * One frame to the stereo ring. Voices 0 and 1 are the media pair (that is all the media engine
 * fills). Voice 3 is the mono prompt channel (wavePrompter's "monoMatrix": [8]), voice 2 is not
 * identified; the DSP behind the port mixes them in, so both go to both sides. io-audio copies
 * the pair to voices 2 and 3 for clients that choose no voices: such copies are left out.
 */
static void mcbsp_output(Omap3Mcbsp *s, const uint32_t *w, uint32_t words)
{
    static const uint8_t bits_of[8] = { 8, 12, 16, 20, 24, 32, 16, 16 };
    int bits = bits_of[extract32(R(s, XCR1), 5, 3)];
    int32_t v[4] = { 0 }, l, r, aux = 0;

    for (uint32_t i = 0; i < MIN(words, 4); i++) {
        int32_t x = sextract32(w[i], 0, bits);
        v[i] = bits > 16 ? x >> (bits - 16) : x * (1 << (16 - bits));
    }
    if (words == 1) {
        v[1] = v[0];
    }
    if (v[2] != v[0] || v[3] != v[1]) {
        aux = v[2] + v[3];
    }
    l = v[0] + aux;
    r = v[1] + aux;
    if (s->head - s->tail == RING_FRAMES) {
        s->tail++;                              /* host clock slower than the guest's */
    }
    s->ring[s->head % RING_FRAMES][0] = CLAMP(l, INT16_MIN, INT16_MAX);
    s->ring[s->head % RING_FRAMES][1] = CLAMP(r, INT16_MIN, INT16_MAX);
    s->head++;
}

/* -------------------------------------------------------------- guest side */

static void mcbsp_irq(Omap3Mcbsp *s)
{
    qemu_set_irq(s->irq, !!(R(s, IRQSTATUS) & R(s, IRQENABLE)));
}

/* Request lines follow the FIFO levels; a rise makes the DMA run at once */
static void mcbsp_drq(Omap3Mcbsp *s)
{
    bool tx = (R(s, SPCR2) & 1) && s->fifo_words - s->tx_n > (R(s, THRSH2) & 0x7ff);
    bool rx = (R(s, SPCR1) & 1) && s->rx_n > (R(s, THRSH1) & 0x7ff);

    if (tx != s->tx_drq) {
        s->tx_drq = tx;
        R(s, IRQSTATUS) |= tx ? IRQ_XRDY : 0;
        qemu_set_irq(s->drq_tx, tx);
    }
    if (rx != s->rx_drq) {
        s->rx_drq = rx;
        R(s, IRQSTATUS) |= rx ? IRQ_RRDY : 0;
        qemu_set_irq(s->drq_rx, rx);
    }
}

/* Frames due since *t; a long stall is skipped, or the cyclic DMA buffer would be replayed */
static uint32_t mcbsp_due(Omap3Mcbsp *s, int64_t *t, int64_t now)
{
    uint32_t rate = mcbsp_rate(s);
    uint64_t n = muldiv64(now - *t, rate, NANOSECONDS_PER_SECOND);
    uint64_t max = muldiv64(MCBSP_MAX_LAG * MCBSP_PERIOD_NS, rate, NANOSECONDS_PER_SECOND);

    if (n > max) {
        s->late += n - max;
        *t = now;
        return max;
    }
    *t += muldiv64(n, NANOSECONDS_PER_SECOND, rate);
    return n;
}

static void mcbsp_run(Omap3Mcbsp *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->tx_on) {
        uint32_t words = MIN(mcbsp_tx_words(s), 32);
        for (uint32_t n = mcbsp_due(s, &s->tx_t, now); n; n--) {
            uint32_t w[32] = { 0 };
            if (s->tx_n >= words) {
                for (uint32_t i = 0; i < words; i++) {
                    w[i] = s->tx[s->tx_rd];
                    s->tx_rd = (s->tx_rd + 1) % MCBSP_MAX_FIFO;
                }
                s->tx_n -= words;
                s->frames++;
                mcbsp_drq(s);
            } else {
                s->underruns++;
                R(s, IRQSTATUS) |= IRQ_XUNDFL;
            }
            if (s->card.name) {
                mcbsp_output(s, w, words);
            }
        }
    }
    if (s->rx_on) {
        uint32_t words = mcbsp_words(R(s, MCR1) & 1, R(s, RCERA), R(s, RCERB),
                                     R(s, RCR1), R(s, RCR2));
        for (uint32_t n = mcbsp_due(s, &s->rx_t, now); n; n--) {
            if (s->rx_n + words <= s->fifo_words) {
                s->rx_n += words;
                mcbsp_drq(s);
            } else {
                R(s, IRQSTATUS) |= IRQ_ROVFL;
            }
        }
    }
    mcbsp_irq(s);
}

static void mcbsp_timer(void *opaque)
{
    Omap3Mcbsp *s = opaque;

    s->busy = true;
    mcbsp_run(s);
    s->busy = false;
    if (s->tx_on || s->rx_on) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MCBSP_PERIOD_NS);
    }
}

/* After a control register write: reset FIFOs, start or stop the two directions */
static void mcbsp_update(Omap3Mcbsp *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool tx = (R(s, SPCR2) & 1) && !(R(s, XCCR) & 1);
    bool rx = (R(s, SPCR1) & 1) && !(R(s, RCCR) & 1);

    if (!(R(s, SPCR2) & 1)) {
        s->tx_rd = s->tx_n = 0;
    }
    if (!(R(s, SPCR1) & 1)) {
        s->rx_n = 0;
    }
    if (tx != s->tx_on) {
        s->tx_on = tx;
        s->tx_t = now;
        if (tx) {
            mcbsp_voice_start(s);
        }
    } else if (tx && s->voice && mcbsp_rate(s) != s->voice_rate) {
        mcbsp_voice_start(s);
    }
    if (rx != s->rx_on) {
        s->rx_on = rx;
        s->rx_t = now;
    }
    if ((tx || rx) && !timer_pending(s->timer)) {
        timer_mod(s->timer, now + MCBSP_PERIOD_NS);
    }
    mcbsp_drq(s);
}

static void mcbsp_reset(DeviceState *dev)
{
    Omap3Mcbsp *s = OMAP3_MCBSP(dev);

    memset(s->regs, 0, sizeof(s->regs));
    R(s, XCCR) = 0x1000;
    R(s, RCCR) = 0x0800;
    timer_del(s->timer);
    mcbsp_update(s);
    mcbsp_irq(s);
}

static void mcbsp_unmodelled(Omap3Mcbsp *s, hwaddr a, uint32_t v)
{
    uint32_t bits = v & ~modelled[a / 4] & ~s->reported[a / 4];

    if (bits && qemu_loglevel_mask(LOG_UNIMP)) {
        s->reported[a / 4] |= bits;
        qemu_log("omap3-mcbsp %08x: register %02x = %08x, no effect of bits %08x\n",
                 (unsigned)s->mmio.addr, (unsigned)a, v, bits);
    }
}

static uint64_t mcbsp_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Mcbsp *s = opaque;
    uint32_t v;

    if (a >= REGS_END) {
        qemu_log_mask(LOG_UNIMP, "omap3-mcbsp: read %03x\n", (unsigned)a);
        return 0;
    }
    switch (a) {
    case DRR:
        if (s->rx_n) {
            s->rx_n--;
            mcbsp_drq(s);
        }
        return 0;
    case IRQSTATUS:
        /* Frame syncs keep coming while clocked: the drivers clear the bit and wait for it */
        v = R(s, IRQSTATUS);
        if (R(s, SPCR2) & 0x81) {
            v |= IRQ_XSYNC;
        }
        if ((R(s, SPCR1) & 1) || (R(s, SPCR2) & 0x80)) {
            v |= IRQ_RSYNC;
        }
        return v;
    case XBUFFSTAT: return s->fifo_words - s->tx_n;
    case RBUFFSTAT: return s->rx_n;
    }
    if (!modelled[a / 4] && qemu_loglevel_mask(LOG_UNIMP) &&
        !test_and_set_bit(a / 4, s->read_reported)) {
        qemu_log("omap3-mcbsp %08x: read of register %02x, gives the last value written\n",
                 (unsigned)s->mmio.addr, (unsigned)a);
    }
    return R(s, a);
}

static void mcbsp_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Mcbsp *s = opaque;

    if (a >= REGS_END) {
        qemu_log_mask(LOG_UNIMP, "omap3-mcbsp: write %03x\n", (unsigned)a);
        return;
    }
    mcbsp_unmodelled(s, a, v);
    switch (a) {
    case DXR:
        if (s->tx_n < s->fifo_words) {
            s->tx[(s->tx_rd + s->tx_n++) % MCBSP_MAX_FIFO] = v;
        }
        mcbsp_drq(s);
        return;
    case IRQSTATUS:
        R(s, IRQSTATUS) &= ~v;
        break;
    case SYSCONFIG:
        if (v & 2) {
            mcbsp_reset(DEVICE(s));
        }
        R(s, a) = v & ~2;
        return;
    default:
        R(s, a) = v;
        /* a DMA request raised here may write DXR before this returns */
        if (!s->busy) {
            mcbsp_update(s);
        }
        break;
    }
    mcbsp_irq(s);
}

static const MemoryRegionOps mcbsp_ops = {
    .read = mcbsp_read, .write = mcbsp_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void mcbsp_init(Object *obj)
{
    Omap3Mcbsp *s = OMAP3_MCBSP(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &mcbsp_ops, s, TYPE_OMAP3_MCBSP, 0x1000);
    s->mmio.disable_reentrancy_guard = true;    /* SDMA writes DXR from within a write */
    sysbus_init_mmio(sbd, &s->mmio);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->drq_tx, "dma-tx", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->drq_rx, "dma-rx", 1);
    object_property_add_uint64_ptr(obj, "frames", &s->frames, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "underruns", &s->underruns, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "late", &s->late, OBJ_PROP_FLAG_READ);
}

static void mcbsp_realize(DeviceState *dev, Error **errp)
{
    Omap3Mcbsp *s = OMAP3_MCBSP(dev);

    s->fifo_words = CLAMP(s->fifo_words, 1, MCBSP_MAX_FIFO);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mcbsp_timer, s);
    /* without audiodev= no sound card: never fall back to the host's default output */
    if (s->card.state && !AUD_register_card("cmc.mcbsp", &s->card, errp)) {
        return;
    }
}

static const Property mcbsp_props[] = {
    DEFINE_AUDIO_PROPERTIES(Omap3Mcbsp, card),
    DEFINE_PROP_UINT32("fifo-words", Omap3Mcbsp, fifo_words, 128),
};

static void mcbsp_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = mcbsp_realize;
    device_class_set_legacy_reset(dc, mcbsp_reset);
    device_class_set_props(dc, mcbsp_props);
}

static const TypeInfo mcbsp_types[] = {
    { .name = TYPE_OMAP3_MCBSP, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Mcbsp), .instance_init = mcbsp_init,
      .class_init = mcbsp_class_init },
};

DEFINE_TYPES(mcbsp_types)
