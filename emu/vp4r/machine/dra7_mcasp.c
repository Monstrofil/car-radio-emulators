/*
 * TI DRA74x multichannel audio serial port (McASP) with its FIFO: TDM and I2S,
 * both directions, data by EDMA. What the port sends goes into a WAV file, bit
 * for bit as it would be on the line. What it receives is zero, or a sound from a
 * WAV file: that begins when software starts the receiver, or at once if it runs.
 *
 * Bit clock and frame sync come from outside: the port runs as soon as software
 * lets it, at the rate that the board gives. If the emulator falls behind, the
 * clock waits for it instead of losing samples, so the files are complete but
 * their length is no measure of time. It also waits, up to HOLD_NS, for the CPU
 * to handle the end of a block before the next block ends: a real CPU has many
 * milliseconds for that, the emulated one can stand still for longer.
 * Not modelled: DIT (S/PDIF) mode, transfers without the FIFO, clock failures,
 * the pins as GPIOs, the least significant bit first.
 *
 * Register layout from the public AM572x manual and Linux' davinci-mcasp.h.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/host-utils.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "system/system.h"
#include "dra7_edma.h"
#include "dra7_mcasp.h"
#include "wav_file.h"
#include "wav_sound.h"

#define R_GBLCTL    0x044
#define R_RGBLCTL   0x060       /* the receiver's part of GBLCTL */
#define R_XGBLCTL   0x0a0       /* the transmitter's */
#define R_SRCTL     0x180       /* one for each of 16 serializers */
#define SERIALIZERS 16
#define R_FIFOCTL   0x1000      /* receiver: + 8 */
#define R_FIFOSTS   0x1004
#define REGS_SIZE   0x1010

/* In both halves of the block, from RGBLCTL and from XGBLCTL */
#define R_MASK      0x04
#define R_FORMAT    0x08
#define R_FRAMESYNC 0x0c
#define R_TDM       0x18
#define R_INTERRUPT 0x1c
#define R_STATUS    0x20

/* GBLCTL, transmitter: 8 bits higher */
#define SERIALIZERS_ON   (1u << 2)
#define STATE_MACHINE_ON (1u << 3)
#define GBLCTL_BITS      0x1f

#define STATUS_ERROR  (1u << 0) /* underrun, overrun */
#define STATUS_DATA   (1u << 5)
#define STATUS_STICKY 0x15f     /* cleared by writing 1 */

#define FIFO_WORDS    64
#define FIFO_ENABLE   (1u << 16)

/* What one turn of the main loop catches up with: 20 ms, or so many words */
#define TURN_WORDS    16384
/* Shortest time between turns; the FIFO is refilled within one, if need be */
#define TURN_NS       100000

#define HOLD_NS       (250 * SCALE_MS)

/*
 * After a shorter break, as a driver makes one when it has lost data, the sound goes
 * on where it would be by now. After a longer one it begins again.
 */
#define BREAK_NS      NANOSECONDS_PER_SECOND

OBJECT_DECLARE_SIMPLE_TYPE(Dra7McaspState, DRA7_MCASP)

typedef struct Stream {
    bool sends;
    uint32_t fifo[FIFO_WORDS], first, level;
    bool requested;             /* a DMA event is out... */
    uint32_t moved;             /* ... and has moved so many words */
    int64_t since;              /* start of the clock... */
    uint64_t words;             /* ... and the words since then */
    int64_t held;               /* it waits for the CPU since then, or 0 */
    qemu_irq irq;
} Stream;

struct Dra7McaspState {
    SysBusDevice parent_obj;
    MemoryRegion iomem, data;
    DeviceState *edma;
    QEMUTimer *timer;
    uint32_t number, frame_rate;
    char *directory;
    Stream tx, rx;
    uint32_t regs[REGS_SIZE / 4];

    WavFile file;
    int files;
    uint64_t holds;             /* how often the clock waited for the CPU */
    McaspListener *listener;
    void *listener_opaque;
    uint32_t sent;              /* words of this frame */
    bool advancing, disturbed;  /* ... and a register was written meanwhile */

    WavSound *sound;            /* what the port hears, or NULL */
    uint64_t heard;             /* frames of it */
    int64_t stopped;            /* when the receiver was */
    uint32_t received;          /* words of this frame */
    Notifier exit;
};

/* Reads and writes beside the FIFO, by EDMA event: receiver, transmitter */
static const uint8_t mcasp_event[DRA7_MCASPS][2] = {
    { 128, 129 }, { 130, 131 }, { 132, 133 }, { 134, 135 },
    { 136, 137 }, { 138, 139 }, { 140, 141 }, { 142, 143 },
};
static const uint8_t mcasp_irq[DRA7_MCASPS][2] = {
    { 103, 104 }, { 148, 149 }, { 150, 151 }, { 152, 153 },
    { 154, 155 }, { 156, 157 }, { 158, 159 }, { 160, 161 },
};
static const uint32_t mcasp_data[DRA7_MCASPS] = {
    0x45800000, 0x45c00000, 0x46000000, 0x48436000,
    0x4843a000, 0x4844c000, 0x48450000, 0x48454000,
};
#define MCASP_BASE(number) (0x48460000 + (number) * 0x4000)

static void file_exit(Notifier *notifier, void *data)
{
    Dra7McaspState *s = container_of(notifier, Dra7McaspState, exit);

    wav_file_close(&s->file);
    if (s->holds) {
        info_report("mcasp%u: its clock waited %" PRIu64 " times for the guest",
                    s->number + 1, s->holds);
    }
}

/*
 * The port starts, always with the first slot of a frame: a new file for each new
 * format, or else the rest of a frame in which it was stopped is silence. The time
 * between a stop and a start is not in the file.
 */
static void start_file(Dra7McaspState *s, int bits, int channels)
{
    g_autofree char *name = NULL;

    if (!s->directory || s->file.full) {
        return;
    }
    if (s->file.f && s->file.bits == bits && s->file.channels == channels) {
        while (s->file.f && s->file.size % (bits / 8 * channels)) {
            wav_file_write(&s->file, 0);
        }
        return;
    }
    name = g_strdup_printf("%s/mcasp%d-%d.wav", s->directory, s->number + 1,
                           ++s->files);
    wav_file_open(&s->file, name, bits, channels, s->frame_rate);
}

static uint32_t *half(Dra7McaspState *s, Stream *t, int offset)
{
    return &s->regs[((t->sends ? R_XGBLCTL : R_RGBLCTL) + offset) / 4];
}

static uint32_t fifo_control(Dra7McaspState *s, Stream *t)
{
    return s->regs[(R_FIFOCTL + (t->sends ? 0 : 8)) / 4];
}

static bool control(Dra7McaspState *s, Stream *t, uint32_t bits)
{
    uint32_t value = s->regs[R_GBLCTL / 4] >> (t->sends ? 8 : 0);

    return (value & bits) == bits;
}

static bool running(Dra7McaspState *s, Stream *t)
{
    return control(s, t, SERIALIZERS_ON | STATE_MACHINE_ON) &&
           (fifo_control(s, t) & FIFO_ENABLE);
}

static uint32_t active_slots(Dra7McaspState *s, Stream *t)
{
    int slots = MIN((*half(s, t, R_FRAMESYNC) >> 7) & 0x1ff, 32);

    return *half(s, t, R_TDM) & ((1ull << slots) - 1);
}

static int active_serializers(Dra7McaspState *s, Stream *t)
{
    int serializers = 0;

    for (int i = 0; i < SERIALIZERS; i++) {
        serializers += (s->regs[R_SRCTL / 4 + i] & 3) == (t->sends ? 1 : 2);
    }
    return serializers;
}

static int frame_words(Dra7McaspState *s, Stream *t)
{
    return active_serializers(s, t) * ctpop32(active_slots(s, t));
}

/* The next word from the line, the same on every serializer */
static uint32_t receive(Dra7McaspState *s)
{
    uint32_t slots = active_slots(s, &s->rx), word = 0;
    int slot = s->received / active_serializers(s, &s->rx);
    int bits = (extract32(*half(s, &s->rx, R_FORMAT), 4, 4) + 1) * 2;

    if (s->sound) {
        while (slot-- > 0) {
            slots &= slots - 1;
        }
        /* a slot's last bit arrives in bit 0 */
        word = (uint32_t)wav_sound_sample(s->sound, s->heard, ctz32(slots)) >>
               (32 - bits);
    }
    if (++s->received >= frame_words(s, &s->rx)) {
        s->received = 0;
        s->heard += s->sound != NULL;
    }
    return word;
}

static uint32_t status(Dra7McaspState *s, Stream *t)
{
    bool data = control(s, t, SERIALIZERS_ON) &&
                (t->sends ? !t->level : t->level);

    return (*half(s, t, R_STATUS) & STATUS_STICKY) | (data ? STATUS_DATA : 0);
}

static void update_irq(Dra7McaspState *s, Stream *t)
{
    qemu_set_irq(t->irq, (status(s, t) & *half(s, t, R_INTERRUPT)) != 0);
}

/* As much as the FIFO asks for with one event, or 0 */
static uint32_t event_words(Dra7McaspState *s, Stream *t)
{
    uint32_t words = extract32(fifo_control(s, t), 8, 8);

    return words <= FIFO_WORDS && (fifo_control(s, t) & FIFO_ENABLE) ? words : 0;
}

/* The clock has to wait: the CPU is late with the block before */
static bool held(Dra7McaspState *s, Stream *t)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool ends = false;

    if (!dra7_edma_unserved(s->edma, mcasp_event[s->number][t->sends], &ends)) {
        t->held = 0;
    }
    if (!ends || !(s->directory || (!t->sends && s->sound))) {
        return false;                   /* neither records nor plays: a real clock */
    }
    if (!t->held) {
        t->held = now;
        s->holds++;
    }
    return now - t->held < HOLD_NS;     /* only once if nobody handles them */
}

/* The transfer is done on return, unless the EDMA is busy or not ready */
static void request(Dra7McaspState *s, Stream *t)
{
    uint32_t words = event_words(s, t);
    uint32_t ready = t->sends ? FIFO_WORDS - t->level : t->level;

    if (words && ready >= words && !t->requested &&
        control(s, t, SERIALIZERS_ON) && !held(s, t)) {
        t->requested = true;
        t->moved = 0;
        dra7_edma_request(s->edma, mcasp_event[s->number][t->sends]);
    }
}

static void moved_word(Dra7McaspState *s, Stream *t)
{
    if (t->requested && ++t->moved >= event_words(s, t)) {
        t->requested = false;
        request(s, t);
    }
}

static uint32_t pop(Stream *t)
{
    uint32_t word = t->fifo[t->first];

    t->first = (t->first + 1) % FIFO_WORDS;
    t->level--;
    return word;
}

static void push(Stream *t, uint32_t word)
{
    t->fifo[(t->first + t->level++) % FIFO_WORDS] = word;
}

/*
 * One slot of one serializer. False: the EDMA has to catch up first, or what it
 * has moved went into the port's registers instead of the FIFO.
 */
static bool clock_word(Dra7McaspState *s, Stream *t)
{
    uint32_t word = 0, limit = t->sends ? 0 : FIFO_WORDS;
    bool lost = false;

    if (t->level == limit) {
        request(s, t);
        if (s->disturbed) {
            return false;
        }
    }
    if (t->level == limit) {
        if (dra7_edma_busy(s->edma) || (!t->requested && held(s, t))) {
            return false;
        }
        *half(s, t, R_STATUS) |= STATUS_ERROR;
        lost = true;
    } else if (t->sends) {
        word = pop(t);
    }
    if (!t->sends) {
        word = receive(s);
        if (!lost) {
            push(t, word);
        }
    }
    if (t->sends) {
        word = ror32(word & *half(s, t, R_MASK), (*half(s, t, R_FORMAT) & 7) * 4);
        wav_file_write(&s->file, word);
        if (s->listener) {
            s->listener(s->listener_opaque, s->sent, word);
        }
        s->sent = (s->sent + 1) % frame_words(s, t);
    }
    request(s, t);
    return !s->disturbed;
}

static void start_clock(Stream *t)
{
    t->since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    t->words = 0;
}

/* Bring a direction up to now; return the time of its next event */
static int64_t advance(Dra7McaspState *s, Stream *t)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t rate = frame_words(s, t) * s->frame_rate, until;
    uint32_t most = MIN(rate / 50, TURN_WORDS);
    uint64_t due;

    if (!running(s, t) || !rate) {
        return INT64_MAX;
    }
    due = muldiv64(now - t->since, rate, NANOSECONDS_PER_SECOND);
    if (due > t->words + most) {        /* the emulator was late: skip that */
        t->since = now - muldiv64(most, NANOSECONDS_PER_SECOND, rate);
        t->words = 0;
        due = most;
    }
    while (t->words < due) {
        if (!clock_word(s, t)) {
            start_clock(t);
            break;
        }
        t->words++;
    }
    update_irq(s, t);
    until = t->sends ? t->level : FIFO_WORDS - t->level;
    if (!t->requested) {
        until -= MIN(until, FIFO_WORDS - event_words(s, t));
    }
    return t->since + muldiv64(t->words + MAX(until, 1), NANOSECONDS_PER_SECOND,
                               rate) + 1;
}

static void advance_both(void *opaque)
{
    Dra7McaspState *s = opaque;
    int64_t next;

    if (s->advancing) {                 /* its own event led to this access */
        return;
    }
    s->advancing = true;
    s->disturbed = false;
    next = MIN(advance(s, &s->tx), advance(s, &s->rx));
    s->advancing = false;
    if (s->disturbed) {
        next = 0;                       /* look again, soon */
    }
    if (next == INT64_MAX) {
        timer_del(s->timer);
    } else {
        timer_mod(s->timer, MAX(next, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                      TURN_NS));
    }
}

/* Software has changed what decides whether the directions run */
static void changed(Dra7McaspState *s, bool sent, bool received)
{
    if (running(s, &s->tx) && !sent) {
        uint32_t line = ror32(*half(s, &s->tx, R_MASK),
                              (*half(s, &s->tx, R_FORMAT) & 7) * 4);

        start_clock(&s->tx);
        if (frame_words(s, &s->tx)) {
            s->sent = 0;
            start_file(s, line & 0xffff ? 32 : 16, frame_words(s, &s->tx));
        } else {
            qemu_log_mask(LOG_UNIMP, "mcasp%d: sends in a mode without slots\n",
                          s->number + 1);
        }
    }
    if (running(s, &s->rx) && !received) {
        int64_t pause = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->stopped;

        start_clock(&s->rx);
        s->received = 0;
        if (pause < 0 || pause >= BREAK_NS) {
            s->heard = 0;
        } else if (s->heard) {
            s->heard += muldiv64(pause, s->frame_rate, NANOSECONDS_PER_SECOND);
        }
    } else if (received && !running(s, &s->rx)) {
        s->stopped = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    request(s, &s->tx);
    request(s, &s->rx);
    advance_both(s);
}

static void empty_fifo(Stream *t)
{
    t->first = t->level = t->moved = t->held = 0;
    t->requested = false;
}

static uint64_t mcasp_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7McaspState *s = opaque;

    advance_both(s);
    switch (offset) {
    case R_RGBLCTL:
    case R_XGBLCTL:
        return s->regs[R_GBLCTL / 4];
    case R_RGBLCTL + R_STATUS:
        return status(s, &s->rx);
    case R_XGBLCTL + R_STATUS:
        return status(s, &s->tx);
    case R_FIFOSTS:
        return s->tx.level;
    case R_FIFOSTS + 8:
        return s->rx.level;
    }
    return s->regs[offset / 4];
}

static void mcasp_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Dra7McaspState *s = opaque;
    bool sent, received;
    uint32_t bits = 0;

    s->disturbed = true;
    advance_both(s);
    sent = running(s, &s->tx);
    received = running(s, &s->rx);
    switch (offset) {
    case R_GBLCTL:
        bits = GBLCTL_BITS | GBLCTL_BITS << 8;
        break;
    case R_RGBLCTL:
        bits = GBLCTL_BITS;
        break;
    case R_XGBLCTL:
        bits = GBLCTL_BITS << 8;
        break;
    case R_RGBLCTL + R_STATUS:
    case R_XGBLCTL + R_STATUS:
        s->regs[offset / 4] &= ~value;
        break;
    case R_FIFOCTL:
    case R_FIFOCTL + 8:
        if (value & ~s->regs[offset / 4] & FIFO_ENABLE) {
            empty_fifo(offset == R_FIFOCTL ? &s->tx : &s->rx);
        }
        s->regs[offset / 4] = value;
        break;
    case R_FIFOSTS:
    case R_FIFOSTS + 8:
        break;
    case R_SRCTL ... R_SRCTL + SERIALIZERS * 4 - 1:
        s->regs[offset / 4] = value & 0xf;
        break;
    default:
        s->regs[offset / 4] = value;
    }
    if (bits) {
        s->regs[R_GBLCTL / 4] = (s->regs[R_GBLCTL / 4] & ~bits) | (value & bits);
    }
    changed(s, sent, received);
    update_irq(s, &s->tx);
    update_irq(s, &s->rx);
}

static const MemoryRegionOps mcasp_ops = {
    .read = mcasp_read,
    .write = mcasp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* The data port: every access is one word of the FIFO, whatever its size */
static uint64_t data_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7McaspState *s = opaque;
    uint32_t word = 0;

    if (s->rx.level) {
        word = pop(&s->rx);
        word = ror32(word, (*half(s, &s->rx, R_FORMAT) & 7) * 4) &
               *half(s, &s->rx, R_MASK);
        moved_word(s, &s->rx);
    }
    return word;
}

static void data_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Dra7McaspState *s = opaque;

    if (s->tx.level < FIFO_WORDS) {
        push(&s->tx, value);
        moved_word(s, &s->tx);
    }
}

static const MemoryRegionOps data_ops = {
    .read = data_read,
    .write = data_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void mcasp_reset(DeviceState *dev)
{
    Dra7McaspState *s = DRA7_MCASP(dev);

    memset(s->regs, 0, sizeof(s->regs));
    empty_fifo(&s->tx);
    empty_fifo(&s->rx);
    s->heard = s->received = 0;
    timer_del(s->timer);
    update_irq(s, &s->tx);
    update_irq(s, &s->rx);
}

static int mcasp_post_load(void *opaque, int version_id)
{
    Dra7McaspState *s = opaque;

    if (s->tx.first >= FIFO_WORDS || s->tx.level > FIFO_WORDS ||
        s->rx.first >= FIFO_WORDS || s->rx.level > FIFO_WORDS ||
        s->received >= SERIALIZERS * 32) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription stream_vmstate = {
    .name = TYPE_DRA7_MCASP "-stream",
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(fifo, Stream, FIFO_WORDS),
        VMSTATE_UINT32(first, Stream),
        VMSTATE_UINT32(level, Stream),
        VMSTATE_BOOL(requested, Stream),
        VMSTATE_UINT32(moved, Stream),
        VMSTATE_INT64(since, Stream),
        VMSTATE_UINT64(words, Stream),
        VMSTATE_INT64(held, Stream),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription mcasp_vmstate = {
    .name = TYPE_DRA7_MCASP,
    .version_id = 3,
    .minimum_version_id = 2,
    .post_load = mcasp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Dra7McaspState, REGS_SIZE / 4),
        VMSTATE_UINT32(sent, Dra7McaspState),
        VMSTATE_STRUCT(tx, Dra7McaspState, 1, stream_vmstate, Stream),
        VMSTATE_STRUCT(rx, Dra7McaspState, 1, stream_vmstate, Stream),
        VMSTATE_TIMER_PTR(timer, Dra7McaspState),
        VMSTATE_UINT64_V(heard, Dra7McaspState, 3),
        VMSTATE_INT64_V(stopped, Dra7McaspState, 3),
        VMSTATE_UINT32_V(received, Dra7McaspState, 3),
        VMSTATE_END_OF_LIST()
    }
};

static void mcasp_init(Object *obj)
{
    Dra7McaspState *s = DRA7_MCASP(obj);

    s->tx.sends = true;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, advance_both, s);
    memory_region_init_io(&s->iomem, obj, &mcasp_ops, s, TYPE_DRA7_MCASP,
                          REGS_SIZE);
    memory_region_init_io(&s->data, obj, &data_ops, s, TYPE_DRA7_MCASP "-data",
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    /*
     * The driver's access to a register can raise an event, and the EDMA, a bus
     * master of its own, then writes here before that access has ended. Events
     * from within a transfer wait in the EDMA, so this goes no deeper.
     */
    s->data.disable_reentrancy_guard = true;
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->data);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->rx.irq);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->tx.irq);
}

static void mcasp_realize(DeviceState *dev, Error **errp)
{
    Dra7McaspState *s = DRA7_MCASP(dev);

    if (s->number >= DRA7_MCASPS || !s->frame_rate || s->frame_rate > 192000 ||
        !s->edma) {
        error_setg(errp, "mcasp: wrong number, frame rate or EDMA");
        return;
    }
    s->exit.notify = file_exit;
    qemu_add_exit_notifier(&s->exit);
}

static const Property mcasp_properties[] = {
    DEFINE_PROP_UINT32("number", Dra7McaspState, number, 0),
    DEFINE_PROP_UINT32("frame-rate", Dra7McaspState, frame_rate, 48000),
    DEFINE_PROP_STRING("directory", Dra7McaspState, directory),
    DEFINE_PROP_LINK("edma", Dra7McaspState, edma, TYPE_DRA7_EDMA,
                     DeviceState *),
};

static void mcasp_class_init(ObjectClass *klass, void *data)
{
    DEVICE_CLASS(klass)->realize = mcasp_realize;
    DEVICE_CLASS(klass)->vmsd = &mcasp_vmstate;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), mcasp_reset);
    device_class_set_props(DEVICE_CLASS(klass), mcasp_properties);
}

DeviceState *dra7_mcasp_create(int number, DeviceState *edma, DeviceState *xbar,
                               uint32_t frame_rate, const char *directory)
{
    DeviceState *dev = qdev_new(TYPE_DRA7_MCASP);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);

    qdev_prop_set_uint32(dev, "number", number);
    qdev_prop_set_uint32(dev, "frame-rate", frame_rate);
    if (directory) {
        qdev_prop_set_string(dev, "directory", directory);
    }
    object_property_set_link(OBJECT(dev), "edma", OBJECT(edma), &error_abort);
    sysbus_realize_and_unref(bus, &error_fatal);
    sysbus_mmio_map(bus, 0, MCASP_BASE(number));
    sysbus_mmio_map(bus, 1, mcasp_data[number]);
    for (int i = 0; i < 2; i++) {
        sysbus_connect_irq(bus, i, qdev_get_gpio_in(xbar, mcasp_irq[number][i]));
    }
    return dev;
}

void dra7_mcasp_listen(DeviceState *mcasp, McaspListener *listener, void *opaque)
{
    Dra7McaspState *s = DRA7_MCASP(mcasp);

    s->listener = listener;
    s->listener_opaque = opaque;
}

bool dra7_mcasp_hear(DeviceState *mcasp, const char *name, Error **errp)
{
    Dra7McaspState *s = DRA7_MCASP(mcasp);
    WavSound *sound = NULL;

    if (*name) {
        sound = wav_sound_load(name, s->frame_rate, errp);
        if (!sound) {
            return false;
        }
    }
    advance_both(s);                    /* so far with the one before */
    wav_sound_free(s->sound);
    s->sound = sound;
    /* within a frame: silence for the rest of it, frame 0 is the next one */
    s->heard = running(s, &s->rx) && sound && s->received ? UINT64_MAX : 0;
    return true;
}

bool dra7_mcasp_listens(DeviceState *mcasp)
{
    Dra7McaspState *s = DRA7_MCASP(mcasp);

    return running(s, &s->rx);
}

static const TypeInfo mcasp_types[] = {
    {
        .name = TYPE_DRA7_MCASP,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7McaspState),
        .instance_init = mcasp_init,
        .class_init = mcasp_class_init,
    },
};

DEFINE_TYPES(mcasp_types)
