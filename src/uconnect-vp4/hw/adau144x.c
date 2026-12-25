/*
 * Analog Devices ADAU1442/1445/1446 audio DSP on SPI: control port, memories, registers, serial ports, and the core
 * (adau144x_core.h), which executes the program that the radio's own software loads.
 *
 * The three parts differ in their sample rate converters and package. The radio's software uses no converter, so
 * it does not show which one is fitted. Registers, serial ports and routing follow the public data sheet (Rev. D).
 *
 * The core runs in a thread of its own, or the emulated ARM would wait for it. Samples enter and leave through queues.
 *
 *   audiodev=ID     play serial output 0, slots 0 and 1 (the first of the two speaker pairs)
 *   tdm-dump=FILE   all of serial outputs 0 and 1 as a WAV file with 16 channels of 24 bits, for measurements
 *   trace=on        every access by SPI in the QEMU log
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/lockable.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "audio/audio.h"
#include "hw/ssi/ssi.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "omap3.h"
#include "adau144x_core.h"

#define RATE            48000
#define PERIOD_NS       (2 * SCALE_MS)
#define MAX_LAG         2                       /* periods made up after a stall of the host, see omap3_mcbsp.c */
#define QUEUE           4096                    /* frames, a power of two */
#define PREFILL         (RATE * 40 / 1000)      /* absorbs the jitter of a busy host */
#define BATCH           48
#define SEND_AHEAD      (RATE * 20 / 1000)      /* what the core is ahead of serial output 1, against the same jitter */
#define PORTS           9
#define DUMP_CH         16

enum { R_IN = 0x000, R_OUT = 0x040, R_SEL = 0x090, R_MP = 0x204, R_NONMODULO = 0x21f, R_RATE = 0x220, R_RUN = 0x228,
       R_PEAK = 0x229, R_CLOCKS = 0x280, N_REGS = 0x300 };

typedef struct Port {
    Adau144xSource *source;
    void *opaque;
    bool drives_clock;
    int slots;                                  /* what the source has */
} Port;

OBJECT_DECLARE_SIMPLE_TYPE(Adau144x, ADAU144X)
struct Adau144x {
    SSIPeripheral parent_obj;
    qemu_irq mp[12];
    bool trace, in_reset;
    char *dump_name;
    FILE *dump;
    uint32_t dump_frames;

    /* control port */
    bool read;
    int pos;
    uint16_t addr;
    uint64_t word;

    /* the chip; under core_lock */
    QemuMutex core_lock;
    AdauCore core;
    uint16_t reg[N_REGS];
    bool dirty;
    uint32_t bad_pc;
    uint8_t in_first[PORTS + 1];                /* first input channel of each port */

    /* between the threads; under q_lock */
    QemuMutex q_lock;
    QemuCond q_cond;
    int32_t in[QUEUE][24];
    uint32_t in_head, in_tail;
    int16_t play[QUEUE][2];
    uint32_t play_head, play_tail;
    int32_t send[QUEUE][8];                     /* serial output 1 */
    uint32_t send_head, send_tail;
    struct { uint8_t pin; bool level; } mp_event[64];
    uint32_t mp_head, mp_tail;
    QemuThread thread;
    QEMUBH *mp_bh;

    Port port[PORTS];
    Adau144xSink *sink;
    void *sink_opaque;
    bool sending;
    QEMUTimer *timer;
    int64_t t;
    uint64_t late, dropped, starved, overrun, busy_ns;

    QEMUSoundCard card;
    SWVoiceOut *voice;
    bool primed;
};

static int width(uint16_t a)
{
    return a < 0x1000 ? 4 : a >= 0x2000 && a < 0x3000 ? 6 : (a >= 0x4000 && a < 0x6000) || (a >= 0x1240 && a < 0x124c) ? 4 : 2;
}

static bool running(const Adau144x *s)
{
    return !s->in_reset && (s->reg[R_RUN] & 1) && (s->reg[R_RATE] & 0x1f) < 0x1c && (s->reg[R_CLOCKS] & 0x20);
}

/* ------------------------------------------------------------- registers */

/* Input channels are handed out in the order of the ports, each as many as its mode has */
static void assign_inputs(Adau144x *s)
{
    static const uint8_t slots[8] = { 2, 4, 8, 16, 4, 2, 2, 2 };
    unsigned n = 0;
    for (int i = 0; i <= PORTS; i++) {
        s->in_first[i] = MIN(n, 24);
        n += i < PORTS ? slots[s->reg[R_IN + i] & 7] : 0;
    }
}

static void write_reg(Adau144x *s, unsigned r, uint16_t v)
{
    static const struct { uint16_t from, to; } known[] = {
        { R_IN, 0x008 }, { R_OUT, 0x048 }, { R_SEL, 0x09b }, { R_NONMODULO, R_RATE }, { R_RUN, R_RUN },
        { R_CLOCKS, R_CLOCKS }, { R_MP, R_MP + 11 },
    };
    bool was = running(s), ok = false;

    s->reg[r] = v;
    for (int i = 0; i < ARRAY_SIZE(known); i++) {
        ok |= r >= known[i].from && r <= known[i].to;
    }
    /* converters: 0x3f and 0 leave them unused */
    ok |= (r >= 0x080 && r <= 0x08f && v == 0x3f) || v == 0;
    if (!ok) {
        qemu_log_mask(LOG_UNIMP, "adau144x: register %04x = %04x has no effect\n", 0xe000 + r, v);
    }
    if (r <= R_IN + 8) {
        assign_inputs(s);
    } else if (r >= R_SEL && r < R_SEL + 12 && v != 0x3f && (v < 0x10 || v > 0x1b)) {
        qemu_log_mask(LOG_UNIMP, "adau144x: output pair %u takes source %02x: no model, silent\n", r - R_SEL, v);
    } else if (r == R_NONMODULO) {
        s->core.modulo = CLAMP(v, 1, 0x2000);
        s->dirty = true;
    }
    if (running(s) != was) {
        if (!was) {
            adau_core_reset(&s->core);
        }
        qemu_log_mask(LOG_TRACE, "adau144x: core %s\n", was ? "halted" : "runs");
    }
}

/* ---------------------------------------------------------- control port */

static void put(Adau144x *s, uint16_t a, uint64_t v)
{
    if (s->trace) {
        qemu_log("adau %.6f W %04x %0*" PRIx64 "\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, a,
                 width(a) * 2, v);
    }
    QEMU_LOCK_GUARD(&s->core_lock);
    if (a < 0x1000) {
        s->core.coef[a] = adau_sext28(v);
    } else if (a >= 0x2000 && a < 0x3000) {
        s->core.prog[a - 0x2000] = v & 0x7ffffffffffULL;
        s->dirty = true;
    } else if (a >= 0x4000 && a < 0x6000) {
        s->core.data[a - 0x4000] = adau_sext28(v);
    } else if (a >= 0xe000 && a < 0xe000 + N_REGS) {
        write_reg(s, a - 0xe000, v);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "adau144x: write %04x\n", a);
    }
}

static uint64_t get(Adau144x *s, uint16_t a)
{
    uint64_t v = 0;

    QEMU_LOCK_GUARD(&s->core_lock);
    if (a < 0x1000) {
        v = s->core.coef[a] & 0xfffffff;
    } else if (a >= 0x2000 && a < 0x3000) {
        v = s->core.prog[a - 0x2000];
    } else if (a >= 0x4000 && a < 0x6000) {
        v = s->core.data[a - 0x4000] & 0xfffffff;
    } else if (a >= 0x1240 && a < 0x124c) {     /* levels of the MP pins, as 1.0 and 0 */
        v = s->core.mp >> (a - 0x1240) & 1 ? ADAU_ONE : 0;
    } else if (a == 0xe000 + R_PEAK) {
        v = s->core.peak;
    } else if (a >= 0xe000 && a < 0xe000 + N_REGS) {
        v = s->reg[a - 0xe000];
    }
    if (s->trace) {
        qemu_log("adau %.6f R %04x %0*" PRIx64 "\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, a,
                 width(a) * 2, v);
    }
    return v;
}

/* Chip address with the read bit, 16 bits of address, then data; the address counts on by itself */
static uint32_t dsp_transfer(SSIPeripheral *p, uint32_t v)
{
    Adau144x *s = ADAU144X(p);
    int w, n = s->pos++;

    if (n == 0) { s->read = v & 1; return 0; }
    if (n == 1) { s->addr = v << 8; return 0; }
    if (n == 2) { s->addr |= v & 0xff; return 0; }
    w = width(s->addr);
    n -= 3;
    if (s->read) {
        uint32_t r;
        if (n == 0) { s->word = get(s, s->addr); }
        r = (s->word >> (8 * (w - 1 - n))) & 0xff;
        if (n == w - 1) { s->addr++; s->pos = 3; }
        return r;
    }
    s->word = (n ? s->word << 8 : 0) | (v & 0xff);
    if (n == w - 1) {
        put(s, s->addr++, s->word);
        s->pos = 3;
    }
    return 0;
}

static int dsp_cs(SSIPeripheral *p, bool off)
{
    ADAU144X(p)->pos = 0;
    return 0;
}

static void defaults(Adau144x *s)
{
    memset(s->reg, 0, sizeof(s->reg));
    for (int i = 0; i < 9; i++) {
        s->reg[R_IN + i] = 0x3c00;
        s->reg[R_OUT + i] = 0x3c00;
    }
    for (int i = 0; i < 12; i++) {
        s->reg[R_SEL + i] = 0x3f;
    }
    s->reg[R_NONMODULO] = s->core.modulo = 0x1f00;
    s->dirty = true;
    assign_inputs(s);
    adau_core_reset(&s->core);
}

static void dsp_reset_pin(void *opaque, int n, int level)
{
    Adau144x *s = opaque;

    if (s->trace) {
        qemu_log("adau %.6f reset pin %d\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, level);
    }
    QEMU_LOCK_GUARD(&s->core_lock);
    if (s->in_reset != !level) {
        s->in_reset = !level;
        defaults(s);
    }
}

/* Power on. The level of the reset line is up to who drives it, before or after this */
static void dsp_reset(DeviceState *dev)
{
    Adau144x *s = ADAU144X(dev);

    s->read = false;
    s->pos = s->addr = s->word = 0;
    WITH_QEMU_LOCK_GUARD(&s->core_lock) {
        memset(s->core.coef, 0, 0x1000 * sizeof(s->core.coef[0]));
        memset(s->core.prog, 0, 0x1000 * sizeof(s->core.prog[0]));
        memset(s->core.data, 0, 0x2000 * sizeof(s->core.data[0]));
        defaults(s);
        s->bad_pc = 0;
    }
    QEMU_LOCK_GUARD(&s->q_lock);
    s->in_tail = s->in_head;
    s->play_tail = s->play_head;
    s->send_tail = s->send_head;
    s->sending = false;
    s->mp_tail = s->mp_head;
    s->primed = false;
}

/* -------------------------------------------------------------- MP pins */

/* Pulses are shorter than a turn of the main loop: every edge is handed over */
static void mp_write(void *opaque, int pin, bool level)
{
    Adau144x *s = opaque;

    WITH_QEMU_LOCK_GUARD(&s->q_lock) {
        if (s->mp_head - s->mp_tail < ARRAY_SIZE(s->mp_event)) {
            uint32_t i = s->mp_head++ % ARRAY_SIZE(s->mp_event);
            s->mp_event[i].pin = pin;
            s->mp_event[i].level = level;
        }
    }
    qemu_bh_schedule(s->mp_bh);
}

static void mp_bh(void *opaque)
{
    Adau144x *s = opaque;

    for (;;) {
        int pin;
        bool level;
        WITH_QEMU_LOCK_GUARD(&s->q_lock) {
            uint32_t i = s->mp_tail % ARRAY_SIZE(s->mp_event);
            if (s->mp_head == s->mp_tail) {
                return;
            }
            pin = s->mp_event[i].pin;
            level = s->mp_event[i].level;
            s->mp_tail++;
        }
        /* modes "output driven by core", with and without pull-up */
        if ((s->reg[R_MP + pin] & 0xf) == 0xb || (s->reg[R_MP + pin] & 0xf) == 0xc) {
            qemu_set_irq(s->mp[pin], level);
        }
    }
}

/* ------------------------------------------------------------- the core */

static void dump_header(Adau144x *s)
{
    uint8_t h[44] = "RIFF....WAVEfmt ";
    uint32_t bytes = s->dump_frames * DUMP_CH * 3;

    stl_le_p(h + 4, 36 + bytes);
    stl_le_p(h + 16, 16);
    stw_le_p(h + 20, 1);
    stw_le_p(h + 22, DUMP_CH);
    stl_le_p(h + 24, RATE);
    stl_le_p(h + 28, RATE * DUMP_CH * 3);
    stw_le_p(h + 32, DUMP_CH * 3);
    stw_le_p(h + 34, 24);
    memcpy(h + 36, "data", 4);
    stl_le_p(h + 40, bytes);
    fseek(s->dump, 0, SEEK_SET);
    fwrite(h, sizeof(h), 1, s->dump);
    fseek(s->dump, 0, SEEK_END);
}

/* An output channel of the chip: channels are handed out to ports 0 and 1 in order, and each pair has a selector */
static int32_t out_channel(const Adau144x *s, unsigned ch)
{
    unsigned sel = s->reg[R_SEL + ch / 2];
    return sel >= 0x10 && sel <= 0x1b ? s->core.data[ADAU_OUT + (sel - 0x10) * 2 + (ch & 1)] : 0;
}

static void run_batch(Adau144x *s, int32_t (*in)[24], int n)
{
    int16_t play[BATCH][2];
    int32_t send[BATCH][8];
    uint8_t dump[BATCH][DUMP_CH][3];
    int64_t t0 = get_clock();

    WITH_QEMU_LOCK_GUARD(&s->core_lock) {
        bool run = running(s);
        if (s->dirty) {
            adau_decode_all(&s->core);
            s->dirty = false;
        }
        for (int f = 0; f < n; f++) {
            if (run) {
                memcpy(&s->core.data[ADAU_IN], in[f], sizeof(in[f]));
                adau_frame(&s->core);
            }
            for (int c = 0; c < DUMP_CH; c++) {
                int32_t v = run ? out_channel(s, c) : 0;    /* a halted core gives 0, data sheet */
                dump[f][c][0] = v;
                dump[f][c][1] = v >> 8;
                dump[f][c][2] = v >> 16;
                if (c < 2) {
                    play[f][c] = v >> 8;
                } else if (c >= 8) {
                    send[f][c - 8] = v;
                }
            }
        }
        if (s->core.bad_pc && s->core.bad_pc != s->bad_pc) {
            s->bad_pc = s->core.bad_pc;
            qemu_log("adau144x: instruction %011" PRIx64 " at %04x is not understood, skipped\n",
                     s->core.prog[s->bad_pc - 1], 0x2000 + s->bad_pc - 1);
        }
        s->core.bad_pc = 0;
    }
    s->busy_ns += get_clock() - t0;
    if (s->dump) {
        fwrite(dump, sizeof(dump[0]), n, s->dump);
        s->dump_frames += n;
        if (s->dump_frames % (RATE / 4) < n) {
            dump_header(s);
            fflush(s->dump);
        }
    }
    QEMU_LOCK_GUARD(&s->q_lock);
    for (int f = 0; f < n; f++) {
        memcpy(s->play[s->play_head++ % QUEUE], play[f], sizeof(play[f]));
        if (s->play_head - s->play_tail > QUEUE) {
            s->play_tail++;                     /* host clock slower than the guest's */
            s->overrun++;
        }
        memcpy(s->send[s->send_head++ % QUEUE], send[f], sizeof(send[f]));
        if (s->send_head - s->send_tail > QUEUE) {
            s->send_tail++;
        }
    }
}

static void *core_thread(void *opaque)
{
    Adau144x *s = opaque;
    int32_t in[BATCH][24];

    for (;;) {
        int n;
        WITH_QEMU_LOCK_GUARD(&s->q_lock) {
            while (s->in_head == s->in_tail) {
                qemu_cond_wait(&s->q_cond, &s->q_lock);
            }
            n = MIN(s->in_head - s->in_tail, BATCH);
            for (int f = 0; f < n; f++) {
                memcpy(in[f], s->in[s->in_tail++ % QUEUE], sizeof(in[f]));
            }
        }
        run_batch(s, in, n);
    }
    return NULL;
}

/* --------------------------------------------------------- serial ports */

void adau144x_set_source(DeviceState *d, int port, Adau144xSource *fn, void *opaque, bool drives_clock)
{
    Port *p = &ADAU144X(d)->port[port];
    p->source = fn;
    p->opaque = opaque;
    p->drives_clock = drives_clock;
    p->slots = port < 2 ? 8 : 2;                /* 0 and 1 are the ones that can be so wide with this firmware */
}

void adau144x_set_sink(DeviceState *d, Adau144xSink *fn, void *opaque)
{
    ADAU144X(d)->sink = fn;
    ADAU144X(d)->sink_opaque = opaque;
}

/* Serial output 1: as many frames as went in, a little later */
static void dsp_send(Adau144x *s, uint32_t n)
{
    g_autofree int32_t (*out)[8] = g_malloc0_n(n, sizeof(out[0]));

    if (!s->sink) {
        return;
    }
    WITH_QEMU_LOCK_GUARD(&s->q_lock) {
        uint32_t have = s->send_head - s->send_tail;
        s->sending = s->sending ? have >= n : have >= SEND_AHEAD;
        if (s->sending) {
            for (uint32_t f = 0; f < n; f++) {
                memcpy(out[f], s->send[s->send_tail++ % QUEUE], sizeof(out[f]));
            }
        } else {
            s->starved += n;
        }
    }
    s->sink(s->sink_opaque, (const int32_t (*)[8])out, n);
}

/* Samples of one period, by the clock of the emulated machine */
static void dsp_timer(void *opaque)
{
    Adau144x *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t n = muldiv64(now - s->t, RATE, NANOSECONDS_PER_SECOND);
    uint32_t max = MAX_LAG * (RATE / (NANOSECONDS_PER_SECOND / PERIOD_NS));
    g_autofree int32_t (*in)[24] = NULL;

    if (n > max) {
        s->late += n - max;
        n = max;
        s->t = now;
    } else {
        s->t += muldiv64(n, NANOSECONDS_PER_SECOND, RATE);
    }
    timer_mod(s->timer, now + PERIOD_NS);
    if (!n) {
        return;
    }
    in = g_malloc0_n(n, sizeof(in[0]));
    for (int i = 0; i < PORTS; i++) {
        Port *p = &s->port[i];
        int first = s->in_first[i], slots = s->in_first[i + 1] - first;
        uint16_t mode = s->reg[R_IN + i];
        if (!p->source) {
            continue;
        }
        /* the DSP drives the clock with bit 15 set; bits [13:10] = 1001 are 48 kHz */
        if (running(s) && (p->drives_clock ? !(mode & 0x8000) && slots == 8
                                           : (mode & 0xbc00) == 0xa400 && slots == p->slots)) {
            p->source(p->opaque, in, first, n);
        } else if (p->drives_clock) {               /* goes on without a listener */
            g_autofree int32_t (*lost)[24] = g_malloc0_n(n, sizeof(in[0]));
            p->source(p->opaque, lost, 0, n);
        }
    }
    dsp_send(s, n);
    QEMU_LOCK_GUARD(&s->q_lock);
    for (uint32_t f = 0; f < n; f++) {
        if (s->in_head - s->in_tail == QUEUE) {
            s->dropped += n - f;
            break;
        }
        memcpy(s->in[s->in_head++ % QUEUE], in[f], sizeof(in[f]));
    }
    qemu_cond_signal(&s->q_cond);
}

static void dsp_audio(void *opaque, int avail)
{
    Adau144x *s = opaque;

    QEMU_LOCK_GUARD(&s->q_lock);
    s->primed |= s->play_head - s->play_tail >= PREFILL;
    while (s->primed && avail >= 4) {
        uint32_t i = s->play_tail % QUEUE, n = MIN(MIN(s->play_head - s->play_tail, QUEUE - i), avail / 4);
        size_t done = n ? AUD_write(s->voice, s->play[i], n * 4) : 0;
        if (!n) {
            s->primed = false;
        }
        if (!done) {
            break;
        }
        s->play_tail += done / 4;
        avail -= done;
    }
}

/* -------------------------------------------------------------- device */

static void dsp_realize(SSIPeripheral *p, Error **errp)
{
    Adau144x *s = ADAU144X(p);

    if (s->dump_name && *s->dump_name) {
        s->dump = fopen(s->dump_name, "wb");
        if (!s->dump) {
            error_setg_errno(errp, errno, "%s", s->dump_name);
            return;
        }
        dump_header(s);
    }
    /* without audiodev= no sound card: never fall back to the host's default output */
    if (s->card.state) {
        struct audsettings as = { .freq = RATE, .nchannels = 2, .fmt = AUDIO_FORMAT_S16 };
        if (!AUD_register_card("cmc.dsp", &s->card, errp)) {
            return;
        }
        s->voice = AUD_open_out(&s->card, NULL, "cmc.dsp", s, dsp_audio, &as);
        if (s->voice) {
            AUD_set_active_out(s->voice, 1);
        }
    }
    s->core.mp_write = mp_write;
    s->core.opaque = s;
    s->mp_bh = qemu_bh_new(mp_bh, s);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_timer, s);
    timer_mod(s->timer, PERIOD_NS);
    qemu_thread_create(&s->thread, "audio-dsp", core_thread, s, QEMU_THREAD_DETACHED);
}

static void dsp_init(Object *obj)
{
    Adau144x *s = ADAU144X(obj);

    qemu_mutex_init(&s->core_lock);
    qemu_mutex_init(&s->q_lock);
    qemu_cond_init(&s->q_cond);
    adau_core_init(&s->core);
    defaults(s);
    qdev_init_gpio_in_named(DEVICE(obj), dsp_reset_pin, "reset", 1);
    qdev_init_gpio_out_named(DEVICE(obj), s->mp, "mp", 12);
    object_property_add_uint64_ptr(obj, "frames", &s->core.frames, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "instructions", &s->core.instructions, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "overflows", &s->core.overflows, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "overruns", &s->core.overruns, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "late", &s->late, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "dropped", &s->dropped, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "starved", &s->starved, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "overrun", &s->overrun, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "busy-ns", &s->busy_ns, OBJ_PROP_FLAG_READ);
}

static const Property dsp_props[] = {
    DEFINE_AUDIO_PROPERTIES(Adau144x, card),
    DEFINE_PROP_STRING("tdm-dump", Adau144x, dump_name),
    DEFINE_PROP_BOOL("trace", Adau144x, trace, false),
};

static void dsp_class_init(ObjectClass *oc, void *data)
{
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(oc);

    k->realize = dsp_realize;
    k->transfer = dsp_transfer;
    k->set_cs = dsp_cs;
    k->cs_polarity = SSI_CS_LOW;
    device_class_set_legacy_reset(DEVICE_CLASS(oc), dsp_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
    device_class_set_props(DEVICE_CLASS(oc), dsp_props);
}

static const TypeInfo dsp_types[] = {
    { .name = TYPE_ADAU144X, .parent = TYPE_SSI_PERIPHERAL, .instance_size = sizeof(Adau144x),
      .instance_init = dsp_init, .class_init = dsp_class_init },
};
DEFINE_TYPES(dsp_types)
