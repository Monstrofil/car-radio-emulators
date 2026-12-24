/*
 * OMAP multichannel buffered serial port (McBSP, Linux "ti,omap4-mcbsp"): the
 * digital sound links of the SoC, with a capture of what they send.
 *
 * Words move between the FIFOs and memory through DMA requests; a timer takes
 * them out of the transmit FIFO at the pace of the frame clock. What leaves
 * the transmitter goes, word by word and unchanged, to a WAV file for each
 * port. The receiver gets zeros, because no sound source is connected.
 *
 * Register layout: Linux sound/soc/ti/omap-mcbsp-priv.h. FIFO size: 128 words
 * (the QNX driver waits for 128 free places to see the FIFO empty).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "system/system.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(Omap5McbspState, OMAP5_MCBSP)

#define FIFO_WORDS 128
#define TICK_WORDS 64                   /* moved for each timer tick */
#define LATE_LIMIT (100 * SCALE_MS)     /* sound time that is made up for */
/* What one port may put on the disk while the machine runs */
#define WAV_FILES  100
#define WAV_BYTES  (2 * GiB)            /* three hours of 48 kHz stereo */

enum {
    R_DRR = 0x00, R_DXR = 0x08, R_SPCR2 = 0x10, R_SPCR1 = 0x14, R_RCR2 = 0x18,
    R_RCR1 = 0x1c, R_XCR2 = 0x20, R_XCR1 = 0x24, R_SRGR2 = 0x28,
    R_SRGR1 = 0x2c, R_PCR = 0x48, R_SYSCON = 0x8c, R_THRSH2 = 0x90,
    R_THRSH1 = 0x94, R_IRQST = 0xa0, R_IRQEN = 0xa4, R_XCCR = 0xac,
    R_RCCR = 0xb0, R_XBUFFSTAT = 0xb4, R_RBUFFSTAT = 0xb8, R_SIZE = 0x100,
};

#define SPCR2_XRST   (1u << 0)
#define SPCR2_XRDY   (1u << 1)
#define SPCR2_XEMPTY (1u << 2)          /* 0: empty */
#define SPCR2_GRST   (1u << 6)
#define SPCR2_FRST   (1u << 7)
#define SPCR1_RRST   (1u << 0)
#define SPCR1_RRDY   (1u << 1)
#define PCR_FSXM     (1u << 11)
#define PCR_SCLKME   (1u << 7)
#define SRGR2_CLKSM  (1u << 13)
#define XCR2_PHASE   (1u << 15)
#define XCCR_DISABLE (1u << 0)
#define XCCR_DMAEN   (1u << 3)
#define XCCR_DLB     (1u << 5)
#define IRQ_RFSR     (1u << 1)
#define IRQ_RRDY     (1u << 3)
#define IRQ_ROVFL    (1u << 5)
#define IRQ_XFSX     (1u << 8)
#define IRQ_XRDY     (1u << 10)
#define IRQ_XUNDFL   (1u << 11)
#define IRQ_XOVFL    (1u << 12)

typedef struct McbspFifo {
    uint32_t word[FIFO_WORDS];
    uint32_t first, count;
} McbspFifo;

/* One direction of the link. */
typedef struct McbspSide {
    McbspFifo fifo;
    uint64_t frames;                    /* since "epoch" */
    bool running, starved;
} McbspSide;

struct Omap5McbspState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq, dma_tx, dma_rx;
    QEMUTimer *timer;
    Omap5McbspState *clock;             /* who drives this port's clock pins */
    Omap5McbspState *slave;             /* whose clock pins this port drives */
    uint32_t clks;                      /* Hz on the CLKS input */
    char *name, *capture;

    uint32_t regs[R_SIZE / 4];
    McbspSide tx, rx;
    int64_t epoch;
    uint32_t rate;                      /* frames per second; 0: no clock */

    FILE *wav;
    uint32_t wav_rate, wav_channels, wav_bits, wav_number, wav_files;
    uint64_t wav_bytes, wav_total;      /* of this file, of all files */
    uint64_t sent;                      /* frames since power on */
    Notifier exit;
};

#define REG(s, r) ((s)->regs[(r) / 4])

static void fifo_push(McbspFifo *f, uint32_t word)
{
    f->word[(f->first + f->count++) % FIFO_WORDS] = word;
}

static uint32_t fifo_pop(McbspFifo *f)
{
    uint32_t word = f->word[f->first];

    f->first = (f->first + 1) % FIFO_WORDS;
    f->count--;
    return word;
}

/* Words in a frame: phase 1, and phase 2 of a dual-phase frame. */
static uint32_t mcbsp_words(uint32_t cr2, uint32_t cr1)
{
    uint32_t words = ((cr1 >> 8) & 0x7f) + 1;

    return cr2 & XCR2_PHASE ? words + ((cr2 >> 8) & 0x7f) + 1 : words;
}

static unsigned mcbsp_bits(uint32_t cr1)
{
    static const uint8_t bits[8] = { 8, 12, 16, 20, 24, 32, 32, 32 };

    return bits[(cr1 >> 5) & 7];
}

/* ---- capture: the words of the transmitter in a WAV file ---- */

static void wav_header(Omap5McbspState *s)
{
    uint32_t bytes = s->wav_bits > 16 ? 4 : s->wav_bits > 8 ? 2 : 1;
    uint8_t h[44] = "RIFF....WAVEfmt ";
    uint32_t data = MIN(s->wav_bytes, UINT32_MAX - 44);

    stl_le_p(h + 4, data + 36);
    stl_le_p(h + 16, 16);
    stw_le_p(h + 20, 1);                /* PCM */
    stw_le_p(h + 22, s->wav_channels);
    stl_le_p(h + 24, s->wav_rate);
    stl_le_p(h + 28, s->wav_rate * s->wav_channels * bytes);
    stw_le_p(h + 32, s->wav_channels * bytes);
    stw_le_p(h + 34, bytes * 8);
    memcpy(h + 36, "data", 4);
    stl_le_p(h + 40, data);
    if (fseek(s->wav, 0, SEEK_SET) || fwrite(h, sizeof(h), 1, s->wav) != 1 ||
        fseek(s->wav, 0, SEEK_END) || fflush(s->wav)) {
        warn_report("%s: cannot write the sound capture", s->name);
    }
}

static void wav_close(Omap5McbspState *s)
{
    if (s->wav) {
        wav_header(s);
        fclose(s->wav);
        s->wav = NULL;
    }
}

/*
 * A file for each format that the port is set to. It gets the first number that
 * is free: captures of an earlier run stay.
 */
static void wav_open(Omap5McbspState *s, uint32_t channels, uint32_t bits)
{
    if (!s->capture || !*s->capture || s->wav_total >= WAV_BYTES) {
        return;
    }
    if (s->wav && s->wav_rate == s->rate && s->wav_channels == channels &&
        s->wav_bits == bits) {
        return;
    }
    wav_close(s);
    if (s->wav_files == WAV_FILES) {
        warn_report("%s: %d capture files, there will be no more", s->name,
                    WAV_FILES);
        s->wav_total = WAV_BYTES;
        return;
    }
    while (!s->wav) {
        g_autofree char *path = g_strdup_printf("%s-%s-%u.wav", s->capture,
                                                s->name, s->wav_number++);

        s->wav = fopen(path, "wbx");
        if (!s->wav && errno != EEXIST) {
            warn_report("%s: cannot create %s: %s; there is no capture",
                        s->name, path, strerror(errno));
            s->wav_total = WAV_BYTES;           /* do not try again */
            return;
        }
    }
    s->wav_files++;
    s->wav_rate = s->rate;
    s->wav_channels = channels;
    s->wav_bits = bits;
    s->wav_bytes = 0;
    wav_header(s);
}

static void wav_word(Omap5McbspState *s, uint32_t word)
{
    uint8_t buf[4];
    size_t bytes = s->wav_bits > 16 ? 4 : s->wav_bits > 8 ? 2 : 1;

    if (s->wav) {
        stl_le_p(buf, word);
        s->wav_bytes += bytes;
        s->wav_total += bytes;
        if (fwrite(buf, 1, bytes, s->wav) != bytes ||
            s->wav_total >= WAV_BYTES) {
            warn_report("%s: the disk or the limit of the sound capture is "
                        "full, it ends", s->name);
            s->wav_total = WAV_BYTES;
            wav_close(s);
        }
    }
}

static void mcbsp_exit(Notifier *n, void *data)
{
    wav_close(container_of(n, Omap5McbspState, exit));
}

/* ---- the link ---- */

static bool mcbsp_generates(Omap5McbspState *s)
{
    return (REG(s, R_PCR) & PCR_FSXM) &&
           (REG(s, R_SPCR2) & (SPCR2_GRST | SPCR2_FRST)) ==
           (SPCR2_GRST | SPCR2_FRST);
}

/* Frame rate from this port's own sample rate generator, or 0. */
static uint32_t mcbsp_generated_rate(Omap5McbspState *s)
{
    uint32_t divider = (REG(s, R_SRGR1) & 0xff) + 1;
    uint32_t period = (REG(s, R_SRGR2) & 0xfff) + 1;

    if (!mcbsp_generates(s)) {
        return 0;
    }
    if ((REG(s, R_SRGR2) & SRGR2_CLKSM) || (REG(s, R_PCR) & PCR_SCLKME)) {
        qemu_log_mask(LOG_UNIMP, "%s: clock source other than CLKS\n", s->name);
    }
    return s->clks / divider / period;
}

static uint32_t mcbsp_rate(Omap5McbspState *s)
{
    if (REG(s, R_PCR) & PCR_FSXM) {
        return mcbsp_generated_rate(s);
    }
    return s->clock ? mcbsp_generated_rate(s->clock) : 0;
}

static void mcbsp_lines(Omap5McbspState *s)
{
    uint32_t xthreshold = (REG(s, R_THRSH2) & (FIFO_WORDS - 1)) + 1;
    uint32_t rthreshold = (REG(s, R_THRSH1) & (FIFO_WORDS - 1)) + 1;
    bool xready = s->tx.running &&
                  FIFO_WORDS - s->tx.fifo.count >= xthreshold;
    bool rready = s->rx.running && s->rx.fifo.count >= rthreshold;

    if (xready) {
        REG(s, R_IRQST) |= IRQ_XRDY;
    }
    if (rready) {
        REG(s, R_IRQST) |= IRQ_RRDY;
    }
    qemu_set_irq(s->dma_tx, xready && (REG(s, R_XCCR) & XCCR_DMAEN));
    qemu_set_irq(s->dma_rx, rready && (REG(s, R_RCCR) & XCCR_DMAEN));
    qemu_set_irq(s->irq, (REG(s, R_IRQST) & REG(s, R_IRQEN)) != 0);
}

/* Send frames until "due". Returns false when the FIFO ran empty first. */
static bool mcbsp_send(Omap5McbspState *s, uint64_t due)
{
    uint32_t words = mcbsp_words(REG(s, R_XCR2), REG(s, R_XCR1));

    while (s->tx.frames < due) {
        if (s->tx.fifo.count < words) {
            return false;
        }
        for (uint32_t i = 0; i < words; i++) {
            uint32_t word = fifo_pop(&s->tx.fifo);

            wav_word(s, word);
            if ((REG(s, R_XCCR) & XCCR_DLB) && s->rx.running &&
                s->rx.fifo.count < FIFO_WORDS) {
                fifo_push(&s->rx.fifo, word);
            }
        }
        s->tx.frames++;
        s->sent++;
    }
    return true;
}

static bool mcbsp_receive(Omap5McbspState *s, uint64_t due)
{
    uint32_t words = mcbsp_words(REG(s, R_RCR2), REG(s, R_RCR1));

    while (s->rx.frames < due) {
        if (FIFO_WORDS - s->rx.fifo.count < words) {
            return false;
        }
        for (uint32_t i = 0; i < words && !(REG(s, R_XCCR) & XCCR_DLB); i++) {
            fifo_push(&s->rx.fifo, 0);      /* silence: no source connected */
        }
        s->rx.frames++;
    }
    return true;
}

/*
 * The host may run this late. The sound is then sent a little faster, and not
 * dropped: a stream without a gap in the guest has none in the capture.
 */
static void mcbsp_tick(void *opaque)
{
    Omap5McbspState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t due, limit;
    uint32_t words, step;
    bool behind = false;

    if (!s->rate || !(s->tx.running || s->rx.running)) {
        return;
    }
    words = MAX(mcbsp_words(REG(s, R_XCR2), REG(s, R_XCR1)),
                mcbsp_words(REG(s, R_RCR2), REG(s, R_RCR1)));
    step = MAX(TICK_WORDS / words, 1);
    due = muldiv64(now - s->epoch, s->rate, NANOSECONDS_PER_SECOND);
    limit = muldiv64(LATE_LIMIT, s->rate, NANOSECONDS_PER_SECOND);

    if (s->tx.running) {
        uint64_t before = s->tx.frames;

        REG(s, R_IRQST) |= IRQ_XFSX;
        if (due > before + limit) {
            qemu_log("%s: host late, %" PRIu64 " frame times skipped after "
                     "frame %" PRIu64 "\n", s->name, due - limit - before,
                     s->sent);
            s->tx.frames = before = due - limit;
        }
        if (mcbsp_send(s, MIN(due, before + step))) {
            s->tx.starved = false;
            behind |= s->tx.frames < due;
        } else if (s->tx.frames != before) {
            behind = true;                  /* the DMA controller comes next */
        } else {
            if (!s->tx.starved) {
                qemu_log("%s: transmitter ran empty after frame %" PRIu64
                         " (%" PRId64 " ms)\n", s->name, s->sent,
                         now / SCALE_MS);
            }
            s->tx.starved = true;
            s->tx.frames = due;
            REG(s, R_IRQST) |= IRQ_XUNDFL;
        }
    }
    if (s->rx.running) {
        uint64_t before = s->rx.frames;

        REG(s, R_IRQST) |= IRQ_RFSR;
        if (due > before + limit) {
            s->rx.frames = before = due - limit;
        }
        if (mcbsp_receive(s, MIN(due, before + step))) {
            behind |= s->rx.frames < due;
        } else if (s->rx.frames != before) {
            behind = true;
        } else {
            s->rx.frames = due;
            REG(s, R_IRQST) |= IRQ_ROVFL;
        }
    }
    mcbsp_lines(s);
    timer_mod(s->timer,
              now + MAX(muldiv64(step, NANOSECONDS_PER_SECOND, s->rate) /
                        (behind ? 4 : 1), OMAP5_TIMER_MIN_NS));
}

static void mcbsp_side(Omap5McbspState *s, McbspSide *side, bool out_of_reset,
                       bool run)
{
    if (!out_of_reset) {
        side->fifo.first = side->fifo.count = 0;
    }
    if (run != side->running) {
        side->running = run;
        side->starved = false;
        side->frames = !s->rate ? 0 :
            muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->epoch, s->rate,
                     NANOSECONDS_PER_SECOND);
    }
}

/* After each change of the control registers. */
static void mcbsp_update(Omap5McbspState *s)
{
    uint32_t rate = mcbsp_rate(s);
    bool xrst = REG(s, R_SPCR2) & SPCR2_XRST;
    bool rrst = REG(s, R_SPCR1) & SPCR1_RRST;
    bool was = s->tx.running;

    if (rate != s->rate) {
        s->rate = rate;
        s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->tx.frames = s->rx.frames = 0;
    }
    mcbsp_side(s, &s->tx, xrst,
               xrst && rate && !(REG(s, R_XCCR) & XCCR_DISABLE));
    mcbsp_side(s, &s->rx, rrst,
               rrst && rate && !(REG(s, R_RCCR) & XCCR_DISABLE));
    if (was != s->tx.running) {
        uint32_t words = mcbsp_words(REG(s, R_XCR2), REG(s, R_XCR1));
        uint32_t bits = mcbsp_bits(REG(s, R_XCR1));

        qemu_log("%s: transmitter %s at frame %" PRIu64 " (%" PRId64 " ms): "
                 "%u Hz, %u x %u bits\n", s->name,
                 s->tx.running ? "starts" : "stops", s->sent,
                 qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), rate, words, bits);
        if (s->tx.running) {
            wav_open(s, words, bits);
        } else if (s->wav) {
            wav_header(s);
        }
    }
    mcbsp_lines(s);
    if (s->tx.running || s->rx.running) {
        if (rate > TICK_WORDS * (NANOSECONDS_PER_SECOND / OMAP5_TIMER_MIN_NS)) {
            OMAP5_LIMIT("a sound link with %u frames in a second is too fast",
                        rate);
        }
        if (!timer_pending(s->timer)) {
            timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                MAX(NANOSECONDS_PER_SECOND / rate,
                                    OMAP5_TIMER_MIN_NS));
        }
    } else {
        timer_del(s->timer);
    }
    if (s->slave) {
        mcbsp_update(s->slave);
    }
}

static void mcbsp_reset(DeviceState *dev)
{
    Omap5McbspState *s = OMAP5_MCBSP(dev);

    memset(s->regs, 0, sizeof(s->regs));
    /* OMAP TRM: DMA on, output delay 1; receiver on full cycle */
    REG(s, R_XCCR) = 0x1008;
    REG(s, R_RCCR) = 0x0808;
    memset(&s->tx, 0, sizeof(s->tx));
    memset(&s->rx, 0, sizeof(s->rx));
    s->rate = 0;
    timer_del(s->timer);
    if (s->wav) {
        wav_header(s);
    }
    mcbsp_lines(s);
    if (s->slave) {
        mcbsp_update(s->slave);
    }
}

static uint32_t mcbsp_register(Omap5McbspState *s, hwaddr offset)
{
    uint32_t value;

    switch (offset) {
    case R_DRR:
        value = s->rx.fifo.count ? fifo_pop(&s->rx.fifo) : 0;
        mcbsp_lines(s);
        return value;
    case R_DXR:
        return 0;
    case R_SPCR2:
        value = REG(s, R_SPCR2) & ~(SPCR2_XRDY | SPCR2_XEMPTY);
        if (s->tx.running && s->tx.fifo.count < FIFO_WORDS) {
            value |= SPCR2_XRDY;
        }
        return s->tx.fifo.count ? value | SPCR2_XEMPTY : value;
    case R_SPCR1:
        value = REG(s, R_SPCR1) & ~SPCR1_RRDY;
        return s->rx.fifo.count ? value | SPCR1_RRDY : value;
    case R_XBUFFSTAT:
        return FIFO_WORDS - s->tx.fifo.count;
    case R_RBUFFSTAT:
        return s->rx.fifo.count;
    default:
        return REG(s, offset);
    }
}

/* A part of the data register stands for a whole word of the FIFO. */
static uint64_t mcbsp_read(void *opaque, hwaddr offset, unsigned size)
{
    if ((offset & 3) && offset < R_SPCR2) {
        return 0;
    }
    return omap5_part(mcbsp_register(opaque, offset & ~3), offset, size);
}

static void mcbsp_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Omap5McbspState *s = opaque;

    if ((offset & 3) && offset < R_SPCR2) {
        return;
    }
    value = omap5_merge((offset & ~3) == R_IRQST ? 0 : REG(s, offset & ~3),
                        offset, value, size);
    offset &= ~3;
    switch (offset) {
    case R_DRR:
        return;
    case R_DXR:
        if (s->tx.fifo.count < FIFO_WORDS) {
            fifo_push(&s->tx.fifo, value);
        } else {
            REG(s, R_IRQST) |= IRQ_XOVFL;
        }
        mcbsp_lines(s);
        return;
    case R_IRQST:
        REG(s, R_IRQST) &= ~value;
        mcbsp_lines(s);
        return;
    case R_XBUFFSTAT: case R_RBUFFSTAT:
        return;
    case R_SYSCON:
        if (value & 2) {
            mcbsp_reset(DEVICE(s));
        }
        REG(s, R_SYSCON) = value & ~2;
        return;
    default:
        REG(s, offset) = value;
        mcbsp_update(s);
        return;
    }
}

static const MemoryRegionOps mcbsp_ops = {
    .read = mcbsp_read,
    .write = mcbsp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* "s" takes its bit and frame clock from the pins that "clock" drives. */
void omap5_mcbsp_set_clock(DeviceState *s, DeviceState *clock)
{
    OMAP5_MCBSP(s)->clock = OMAP5_MCBSP(clock);
    OMAP5_MCBSP(clock)->slave = OMAP5_MCBSP(s);
}

static int mcbsp_post_load(void *opaque, int version_id)
{
    Omap5McbspState *s = opaque;

    if (s->tx.running) {
        wav_open(s, mcbsp_words(REG(s, R_XCR2), REG(s, R_XCR1)),
                 mcbsp_bits(REG(s, R_XCR1)));
    }
    return 0;
}

static const VMStateDescription mcbsp_side_vmstate = {
    .name = "omap5-mcbsp-side",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(fifo.word, McbspSide, FIFO_WORDS),
        VMSTATE_UINT32(fifo.first, McbspSide),
        VMSTATE_UINT32(fifo.count, McbspSide),
        VMSTATE_UINT64(frames, McbspSide),
        VMSTATE_BOOL(running, McbspSide),
        VMSTATE_BOOL(starved, McbspSide),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription mcbsp_vmstate = {
    .name = TYPE_OMAP5_MCBSP,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mcbsp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Omap5McbspState, R_SIZE / 4),
        VMSTATE_STRUCT(tx, Omap5McbspState, 1, mcbsp_side_vmstate, McbspSide),
        VMSTATE_STRUCT(rx, Omap5McbspState, 1, mcbsp_side_vmstate, McbspSide),
        VMSTATE_INT64(epoch, Omap5McbspState),
        VMSTATE_UINT32(rate, Omap5McbspState),
        VMSTATE_UINT64(sent, Omap5McbspState),
        VMSTATE_TIMER_PTR(timer, Omap5McbspState),
        VMSTATE_END_OF_LIST()
    }
};

static void mcbsp_realize(DeviceState *dev, Error **errp)
{
    Omap5McbspState *s = OMAP5_MCBSP(dev);

    s->exit.notify = mcbsp_exit;
    qemu_add_exit_notifier(&s->exit);
}

static void mcbsp_init(Object *obj)
{
    Omap5McbspState *s = OMAP5_MCBSP(obj);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mcbsp_tick, s);
    memory_region_init_io(&s->iomem, obj, &mcbsp_ops, s, TYPE_OMAP5_MCBSP,
                          R_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->dma_tx, "dma-tx", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->dma_rx, "dma-rx", 1);
}

static const Property mcbsp_properties[] = {
    DEFINE_PROP_STRING("name", Omap5McbspState, name),
    DEFINE_PROP_STRING("capture", Omap5McbspState, capture),
    DEFINE_PROP_UINT32("clks-frequency", Omap5McbspState, clks, 12288000),
};

static void mcbsp_class_init(ObjectClass *klass, void *data)
{
    DEVICE_CLASS(klass)->realize = mcbsp_realize;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), mcbsp_reset);
    DEVICE_CLASS(klass)->vmsd = &mcbsp_vmstate;
    device_class_set_props(DEVICE_CLASS(klass), mcbsp_properties);
}

static const TypeInfo omap5_mcbsp_types[] = {
    {
        .name = TYPE_OMAP5_MCBSP,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5McbspState),
        .instance_init = mcbsp_init,
        .class_init = mcbsp_class_init,
    },
};

DEFINE_TYPES(omap5_mcbsp_types)
