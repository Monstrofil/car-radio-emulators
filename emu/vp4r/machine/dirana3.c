/*
 * NXP Dirana3 (SAF775x): two AM/FM tuners and the audio DSP, as an I2C slave.
 *
 * There is no public manual. Every register here is one that the stock radio
 * and audio services use, with the meaning that their code gives it
 * (docs/tuner.md). Values marked [assumed] do not come from there.
 *
 * What the model does: tuning, signal quality, stereo, RDS, from the stations
 * of a text file (radio_air.c). The DSP programs are not executed; writes to
 * their memory are kept and read back, and an approximation of ours makes sound
 * of a few of them. Stations have no sound. A register
 * or memory cell that nobody wrote and the model does not know is reported and
 * reads as zero.
 *
 * Wire format: a first byte below 0xf0 is an API register, from 0xf0 on it is
 * the first of the three bytes of a DSP memory address. Data follows, or a read
 * from there on.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "dirana3.h"
#include "radio_air.h"
#include "system/system.h"
#include "wav_file.h"
#include <math.h>

OBJECT_DECLARE_SIMPLE_TYPE(Dirana3State, DIRANA3)

/* API registers; those of the second tuner are 0x60 higher */
#define R_TUNE          0x00    /* write: mode, frequency, ...; read: status */
#define R_LEVEL         0x01
#define R_ADJACENT      0x02
#define R_MULTIPATH     0x03    /* FM; AM has the offset here ... */
#define R_OFFSET        0x04    /* ... and the bandwidth here */
#define R_BANDWIDTH     0x05
#define R_MODULATION    0x06
#define R_RDS_STATUS    0x07
#define R_RDS_DATA      0x08    /* four blocks and their error counts */
#define R_RDS_CONTROL   0x09    /* write */
#define R_AGC           0x12
#define R_INPUT         0x20    /* write: of the main channel */
#define INPUT_TDM1      0x0d
#define TUNER2          0x60
#define R_HW_ID         0x13
#define R_DIV_LEVEL     0x74    /* phase diversity: both levels */
#define R_READ_BACK     0xe0
#define R_FW_VERSION    0xe2
#define R_PATCH_VERSION 0xe6
#define API_END         0xf0

#define MODE_AF_UPDATE  3       /* measure elsewhere, stay here */
#define MODE_END        7

#define RDS_NEW         0x80
#define RDS_LOST        0x40
#define RDS_SYNC        0x02
#define GROUP_NS        87578947        /* 104 bits at 1187.5 bit/s */
#define SYNC_GROUPS     2       /* heard before the decoder is in step [assumed] */
#define TUNE_NS         (5 * SCALE_MS)          /* [assumed] */
#define STEREO_DBUV     30                      /* [assumed] */

#define DSP_BASE        0xf00000
#define DSP_WORDS       0x50000
#define DSP_KNOWN       0x80000000      /* written, or already reported */
#define VERSION_ADDRESS 0xf40003

typedef struct Tuner {
    Dirana3State *chip;
    uint8_t index;
    bool tuned, am;
    uint32_t khz, update_khz;           /* update_khz: AF measurement, or 0 */
    int64_t tune_end;
    bool quality_event;
    bool rds_on;
    int64_t rds_start;
    uint8_t rds_status, rds_data[9];
    QEMUTimer *rds_timer, *tune_timer;
} Tuner;

struct Dirana3State {
    I2CSlave parent_obj;
    RadioAir air;
    bool trace;
    uint16_t hw_id;
    uint32_t chip_version, fw_build;
    qemu_irq line[DIRANA3_NUM_LINES];

    uint8_t in[8];                      /* the bytes that start a write */
    uint32_t n_in;
    uint32_t address;                   /* register or DSP address */
    uint8_t n_byte;                     /* of the DSP word at address */
    uint32_t word;
    uint8_t api[256];                   /* as written */
    bool reported[256];
    uint32_t dsp[DSP_WORDS];            /* as written, with DSP_KNOWN */
    Tuner tuner[2];
    GString *log;

    char *directory;
    WavFile speakers;
    int32_t left;                       /* slot 0 of this frame */
    Notifier exit;
};

/* ---------------------------------------------------------------- signals */

/* What a tuner measures; the units are those of the stock driver */
typedef struct Quality {
    const RadioStation *station;
    int level;                          /* dBuV */
    int adjacent, multipath;            /* percent [adjacent: assumed] */
    int offset;                         /* kHz (FM), 100 Hz (AM) */
    int modulation;                     /* percent */
    int stereo;                         /* percent */
} Quality;

static Quality tuner_quality(Tuner *t)
{
    double khz = t->update_khz ? t->update_khz : t->khz, level, side;
    double step = t->am ? 10 : 100;
    Quality q = { 0 };

    if (!t->tuned) {
        return q;
    }
    q.station = radio_air_heard(&t->chip->air, t->am, khz, &level);
    q.level = level;
    for (int i = -2; i <= 2; i++) {
        if (i) {
            radio_air_heard(&t->chip->air, t->am, khz + i * step, &side);
            q.adjacent = MAX(q.adjacent, MIN(side - level, 100));
        }
    }
    if (q.station) {
        q.offset = (q.station->khz - khz) * (t->am ? 10 : 1);
        q.multipath = q.station->multipath;
        q.modulation = 50;                      /* [assumed] */
        q.stereo = q.station->stereo && level >= STEREO_DBUV ? 100 : 0;
    }
    return q;
}

static uint8_t sign_magnitude(int v)
{
    return MIN(abs(v), 127) | (v < 0 ? 0x80 : 0);
}

/* Signed 24-bit fraction of a full scale */
static uint32_t fraction24(double v, double full_scale)
{
    return (int)CLAMP(v / full_scale * 0x800000, -0x800000, 0x7fffff) & 0xffffff;
}

static bool dsp_measured(Dirana3State *s, uint32_t address, uint32_t *value)
{
    static const struct { uint32_t address; uint8_t tuner, reg; } cells[] = {
        { 0xf0056e, 0, R_LEVEL }, { 0xf208af, 1, R_LEVEL },
        { 0xf00562, 0, R_ADJACENT }, { 0xf20892, 1, R_ADJACENT },
        { 0xf0056f, 0, R_MULTIPATH }, { 0xf208b0, 1, R_MULTIPATH },
        { 0xf004d1, 0, R_BANDWIDTH }, { 0xf100be, 0, R_OFFSET },
        { 0xf100bd, 0, R_MODULATION },
    };
    Quality q;

    for (int i = 0; i < ARRAY_SIZE(cells); i++) {
        if (cells[i].address != address) {
            continue;
        }
        q = tuner_quality(&s->tuner[cells[i].tuner]);
        switch (cells[i].reg) {
        case R_LEVEL:
            *value = fraction24(q.level, 100);
            break;
        case R_ADJACENT:
            *value = fraction24(q.adjacent, 100);
            break;
        case R_MULTIPATH:
            *value = fraction24(q.multipath, 100);
            break;
        case R_BANDWIDTH:
            *value = 15;                /* index of the widest filter [assumed] */
            break;
        case R_OFFSET:
            *value = fraction24(q.offset, 162.5);
            break;
        case R_MODULATION:
            *value = fraction24(q.modulation, 200);
            break;
        }
        return true;
    }
    switch (address) {
    case 0xf1447e: case 0xf14482:       /* FM treble and volume left, of 0x7ff */
    case 0xf14076: case 0xf1407c:       /* AM */
        *value = 0x7ff;                 /* never reduced [assumed] */
        return true;
    case 0xf14483: case 0xf14484:       /* stereo left, 0x7ff is all */
    case 0xf1488a:
        q = tuner_quality(&s->tuner[address == 0xf1488a]);
        *value = 0x7ff * q.stereo / 100;
        return true;
    case VERSION_ADDRESS:
        *value = s->chip_version;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ events */

static void tuner_lines(Tuner *t)
{
    Dirana3State *s = t->chip;

    qemu_set_irq(s->line[DIRANA3_RDS1 + t->index], !(t->rds_status & RDS_NEW));
    qemu_set_irq(s->line[DIRANA3_QUALITY],
                 !(s->tuner[0].quality_event || s->tuner[1].quality_event));
}

static void rds_restart(Tuner *t)
{
    t->rds_status = 0;
    if (t->rds_on && t->tuned && !t->am) {
        t->rds_start = t->tune_end;
        timer_mod(t->rds_timer, t->tune_end + GROUP_NS);
    } else {
        timer_del(t->rds_timer);
    }
    tuner_lines(t);
}

static void rds_group(void *opaque)
{
    Tuner *t = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t n = (now - t->rds_start) / GROUP_NS;
    double level;
    const RadioStation *station = radio_air_heard(&t->chip->air, false, t->khz,
                                                  &level);

    timer_mod(t->rds_timer, t->rds_start + (n + 1) * GROUP_NS);
    if (!station || station->pi < 0 || fabs(station->khz - t->khz) >= 50 ||
        level - t->chip->air.noise < 15 /* [assumed] */) {
        t->rds_status &= ~RDS_SYNC;
    } else if (n > SYNC_GROUPS) {
        uint16_t blocks[4];

        radio_air_rds_group(station, n, blocks);
        for (int i = 0; i < 4; i++) {
            stw_be_p(t->rds_data + 2 * i, blocks[i]);
        }
        t->rds_data[8] = 0;                     /* no errors */
        if (t->rds_status & RDS_NEW) {
            t->rds_status |= RDS_LOST;
        }
        t->rds_status |= RDS_NEW | RDS_SYNC;
    }
    tuner_lines(t);
}

static void tune_done(void *opaque)
{
    Tuner *t = opaque;

    t->quality_event = true;
    tuner_lines(t);
}

/* ---------------------------------------------------------------- commands */

static void tune(Tuner *t, const uint8_t *arg, unsigned length)
{
    unsigned mode = arg[0] >> 4, band = arg[0] & 15;
    uint32_t frequency;

    if (mode == 0 || mode == MODE_END || length < 3) {
        t->update_khz = 0;
        return;
    }
    if (band != 0 && band != 2) {
        qemu_log_mask(LOG_UNIMP, "saf775x: tune to unknown band %u\n", band);
        return;
    }
    frequency = (arg[1] & 0x7f) << 8 | arg[2];
    t->tune_end = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TUNE_NS;
    timer_mod(t->tune_timer, t->tune_end);
    if (mode == MODE_AF_UPDATE) {
        t->update_khz = frequency * 10;
        return;
    }
    t->update_khz = 0;
    t->tuned = true;
    t->am = band == 2;
    t->khz = frequency * (t->am ? 1 : 10);
    rds_restart(t);
}

/* An API write is complete: register s->in[0], arguments behind it */
static void api_command(Dirana3State *s)
{
    uint8_t reg = s->in[0];
    unsigned length = s->n_in - 1;
    Tuner *t = &s->tuner[reg >= TUNER2 && reg < 2 * TUNER2];

    switch (reg < 2 * TUNER2 ? reg % TUNER2 : reg) {
    case R_TUNE:
        tune(t, s->in + 1, length);
        break;
    case R_RDS_CONTROL:
        t->rds_on = s->in[1] != 0;
        rds_restart(t);
        break;
    default:
        if (!s->reported[reg]) {
            s->reported[reg] = true;
            qemu_log_mask(LOG_UNIMP, "saf775x: register 0x%02x is written "
                          "(%u bytes), no effect in the model\n", reg, length);
        }
    }
}

static uint8_t tuner_read(Tuner *t, unsigned reg)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool done = t->tuned && now >= t->tune_end;
    Quality q;

    switch (reg) {
    case R_TUNE:
        t->quality_event = false;
        tuner_lines(t);
        /* age of the measurement: 0 not ready, 7 the oldest; steps [assumed] */
        return !done ? 0 : MIN(1 + (now - t->tune_end) / (50 * SCALE_MS), 7) << 5;
    case R_RDS_STATUS: {
        uint8_t status = t->rds_status;

        t->rds_status &= RDS_SYNC;
        tuner_lines(t);
        return status;
    }
    case R_RDS_DATA ... R_RDS_DATA + 8:
        return t->rds_data[reg - R_RDS_DATA];
    case R_AGC:
        return 0;                               /* no attenuation [assumed] */
    }
    q = tuner_quality(t);
    switch (reg) {
    case R_LEVEL:
        return CLAMP((q.level + 8) * 2, 0, 255);
    case R_ADJACENT:
        return t->am ? sign_magnitude(q.adjacent * 127 / 100)
                     : MIN(q.adjacent * 1024 / 77, 255);
    case R_MULTIPATH:
        return t->am ? sign_magnitude(q.offset)
                     : MIN(q.multipath * 1024 / 359, 255);
    case R_OFFSET:
        return t->am ? 7 << 4 /* 18 kHz wide [assumed] */
                     : sign_magnitude(q.offset);
    case R_BANDWIDTH:
        return t->am ? q.modulation : 15 << 4;
    default: /* R_MODULATION */
        return MIN(q.modulation * 4 / 3, 255);
    }
}

static uint8_t api_read(Dirana3State *s, uint32_t reg)
{
    unsigned tuner = reg >= TUNER2, local = reg - tuner * TUNER2;

    switch (reg) {
    case R_HW_ID: case R_HW_ID + 1:
        return s->hw_id >> (reg == R_HW_ID ? 8 : 0);
    case R_DIV_LEVEL: case R_DIV_LEVEL + 1:
        return tuner_read(&s->tuner[reg - R_DIV_LEVEL], R_LEVEL);
    case R_FW_VERSION:
        return 6;                       /* the only one that rs_radio accepts */
    case R_FW_VERSION + 1:
        return 0;
    case R_FW_VERSION + 2: case R_FW_VERSION + 3:
        return s->fw_build >> (reg == R_FW_VERSION + 2 ? 8 : 0);
    }
    if (local <= R_RDS_DATA + 8 || local == R_AGC) {
        return tuner_read(&s->tuner[tuner], local);
    }
    if (!s->reported[reg]) {
        s->reported[reg] = true;
        qemu_log_mask(LOG_UNIMP, "saf775x: unknown register 0x%02x is read, "
                      "returns 0\n", reg);
    }
    return 0;
}

/* -------------------------------------------------------------- DSP memory */

/*
 * X memory has 24-bit words, Y memory (bit 14 of the address) 12-bit ones that
 * take two bytes on the wire. The rule is taken from the accesses of the stock
 * services; none breaks it.
 */
static unsigned dsp_word_size(uint32_t address)
{
    return address & 0x4000 ? 2 : 3;
}

static void dsp_write_byte(Dirana3State *s, uint8_t data)
{
    uint32_t i = s->address - DSP_BASE;

    s->word = s->word << 8 | data;
    if (++s->n_byte < dsp_word_size(s->address)) {
        return;
    }
    if (i < DSP_WORDS) {
        s->dsp[i] = (s->word & (dsp_word_size(s->address) == 2 ? 0xfff
                                                            : 0xffffff)) |
                    DSP_KNOWN;
    } else {
        qemu_log_mask(LOG_UNIMP, "saf775x: write to unknown memory %06x\n",
                      s->address);
    }
    s->word = s->n_byte = 0;
    s->address++;
}

static uint8_t dsp_read_byte(Dirana3State *s)
{
    unsigned size = dsp_word_size(s->address);
    uint32_t i = s->address - DSP_BASE;
    uint8_t data;

    if (!s->n_byte) {
        if (!dsp_measured(s, s->address, &s->word)) {
            s->word = i < DSP_WORDS ? s->dsp[i] : 0;
            if (!(s->word & DSP_KNOWN)) {
                qemu_log_mask(LOG_UNIMP, "saf775x: unknown memory %06x is "
                              "read, returns 0\n", s->address);
                if (i < DSP_WORDS) {
                    s->dsp[i] = DSP_KNOWN;
                }
            }
        }
    }
    data = s->word >> 8 * (size - 1 - s->n_byte);
    if (++s->n_byte == size) {
        s->word = s->n_byte = 0;
        s->address++;
    }
    return data;
}

/* --------------------------------------------------------------------- I2C */

static void trace_start(Dirana3State *s, char direction)
{
    if (s->trace && s->log->len < 300) {
        g_string_append_printf(s->log, "%s%c", s->log->len ? " " : "", direction);
    }
}

static void trace_byte(Dirana3State *s, uint8_t data)
{
    if (s->trace && s->log->len < 300) {
        g_string_append_printf(s->log, " %02x", data);
    }
}

static void write_end(Dirana3State *s)
{
    if (s->n_in > 1 && s->in[0] < API_END && s->in[0] != R_READ_BACK) {
        api_command(s);
    }
    s->n_in = 0;
}

static int dirana3_event(I2CSlave *i2c, enum i2c_event event)
{
    Dirana3State *s = DIRANA3(i2c);

    switch (event) {
    case I2C_START_SEND:
        s->n_in = 0;
        trace_start(s, 'W');
        break;
    case I2C_START_RECV:
        write_end(s);
        s->n_byte = 0;
        trace_start(s, 'R');
        break;
    case I2C_FINISH:
        write_end(s);
        if (s->trace && s->log->len) {
            qemu_log("saf775x %.6f %s\n",
                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, s->log->str);
            g_string_truncate(s->log, 0);
        }
        break;
    default:
        break;
    }
    return 0;
}

static int dirana3_send(I2CSlave *i2c, uint8_t data)
{
    Dirana3State *s = DIRANA3(i2c);
    unsigned n = s->n_in++;

    trace_byte(s, data);
    if (n < sizeof(s->in)) {
        s->in[n] = data;
    }
    if (n == 0) {
        s->address = data;
        s->word = s->n_byte = 0;
    } else if (s->in[0] >= API_END) {
        if (n < 3) {
            s->address = s->address << 8 | data;
        } else {
            dsp_write_byte(s, data);
        }
    } else {
        s->api[(s->in[0] + n - 1) & 0xff] = data;
    }
    return 0;
}

static uint8_t dirana3_recv(I2CSlave *i2c)
{
    Dirana3State *s = DIRANA3(i2c);
    uint8_t data;

    if (s->address >= DSP_BASE) {
        data = dsp_read_byte(s);
    } else if (s->address == R_READ_BACK) {
        data = s->api[s->in[1]++];
    } else {
        data = api_read(s, s->address & 0xff);
        s->address++;
    }
    trace_byte(s, data);
    return data;
}

/* ------------------------------------------------------ way of the sound */

/*
 * An approximation. The filter program is in the chip's ROM and was not
 * available. Read from as_audio_service: the names and addresses of the cells, their
 * number format (0x800 is -1) and the number of the input; seen from the knob: that the
 * two volume cells are multiplied. Ours: that the others are too, and nothing else
 * scales the sound. The loudness, tone, equalizer, limiter and delay
 * blocks are left out. So is the mute, which the service leaves to the ROM (its
 * cell MUTE_P is 0 even while music plays). The level is therefore right in
 * its steps at best, not in its height. What other inputs would play is silence.
 */
#define VOL_FADER_FRONT 0xf44065
#define VOL_FADER_REAR  0xf44066
#define VOL_BALANCE     0xf44067        /* left, right */
#define VOL_SOURCE      0xf4406d
#define VOL_MAIN        0xf44084        /* two factors */

static double dsp_factor(Dirana3State *s, uint32_t address)
{
    return sextract32(s->dsp[address - DSP_BASE], 0, 12) / 2048.0;
}

void dirana3_tdm1(void *opaque, unsigned slot, uint32_t sample)
{
    Dirana3State *s = opaque;
    double volume = 0;

    if (slot == 0) {
        s->left = sample;
    }
    if (slot != 1 || !s->speakers.f) {
        return;
    }
    if (s->api[R_INPUT] == INPUT_TDM1) {
        volume = dsp_factor(s, VOL_SOURCE) * dsp_factor(s, VOL_MAIN) *
                 dsp_factor(s, VOL_MAIN + 1);
    }
    for (int i = 0; i < 4; i++) {       /* front left and right, rear */
        double side = dsp_factor(s, VOL_BALANCE + i % 2) *
                      dsp_factor(s, i < 2 ? VOL_FADER_FRONT : VOL_FADER_REAR);
        double value = (i % 2 ? (int32_t)sample : s->left) * volume * side;

        /* each factor is within -1 and 1, so this fits */
        wav_file_write(&s->speakers, (uint32_t)(int32_t)MIN(value, INT32_MAX));
    }
}

static void speakers_exit(Notifier *notifier, void *data)
{
    wav_file_close(&container_of(notifier, Dirana3State, exit)->speakers);
}

/* ------------------------------------------------------------------ device */

static void dirana3_reset(DeviceState *dev)
{
    Dirana3State *s = DIRANA3(dev);

    s->n_in = s->address = s->word = s->n_byte = 0;
    memset(s->api, 0, sizeof(s->api));
    memset(s->dsp, 0, sizeof(s->dsp));
    memset(s->reported, 0, sizeof(s->reported));
    for (int i = 0; i < 2; i++) {
        Tuner *t = &s->tuner[i];

        t->tuned = t->am = t->quality_event = t->rds_on = false;
        t->khz = t->update_khz = 0;
        t->tune_end = t->rds_start = 0;
        t->rds_status = 0;
        memset(t->rds_data, 0, sizeof(t->rds_data));
        timer_del(t->rds_timer);
        timer_del(t->tune_timer);
    }
    for (int i = 0; i < DIRANA3_NUM_LINES; i++) {
        qemu_set_irq(s->line[i], 1);
    }
}

static void dirana3_realize(DeviceState *dev, Error **errp)
{
    Dirana3State *s = DIRANA3(dev);

    s->log = g_string_new(NULL);
    for (int i = 0; i < 2; i++) {
        Tuner *t = &s->tuner[i];

        t->chip = s;
        t->index = i;
        t->rds_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rds_group, t);
        t->tune_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tune_done, t);
    }
    radio_air_refresh(&s->air);
    if (s->directory) {
        g_autofree char *name = g_strdup_printf("%s/speakers-approximation.wav",
                                                s->directory);

        wav_file_open(&s->speakers, name, 32, 4, 48000);
        s->exit.notify = speakers_exit;
        qemu_add_exit_notifier(&s->exit);
    }
}

static void dirana3_init(Object *obj)
{
    qdev_init_gpio_out_named(DEVICE(obj), DIRANA3(obj)->line, DIRANA3_LINES,
                             DIRANA3_NUM_LINES);
}

static const VMStateDescription tuner_vmstate = {
    .name = "saf775x-tuner",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(tuned, Tuner),
        VMSTATE_BOOL(am, Tuner),
        VMSTATE_UINT32(khz, Tuner),
        VMSTATE_UINT32(update_khz, Tuner),
        VMSTATE_INT64(tune_end, Tuner),
        VMSTATE_BOOL(quality_event, Tuner),
        VMSTATE_BOOL(rds_on, Tuner),
        VMSTATE_INT64(rds_start, Tuner),
        VMSTATE_UINT8(rds_status, Tuner),
        VMSTATE_UINT8_ARRAY(rds_data, Tuner, 9),
        VMSTATE_TIMER_PTR(rds_timer, Tuner),
        VMSTATE_TIMER_PTR(tune_timer, Tuner),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription dirana3_vmstate = {
    .name = TYPE_DIRANA3,
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Dirana3State),
        VMSTATE_UINT8_ARRAY(in, Dirana3State, 8),
        VMSTATE_UINT32(n_in, Dirana3State),
        VMSTATE_UINT32(address, Dirana3State),
        VMSTATE_UINT8(n_byte, Dirana3State),
        VMSTATE_UINT32(word, Dirana3State),
        VMSTATE_UINT8_ARRAY(api, Dirana3State, 256),
        VMSTATE_BOOL_ARRAY(reported, Dirana3State, 256),
        VMSTATE_UINT32_ARRAY(dsp, Dirana3State, DSP_WORDS),
        VMSTATE_INT32_V(left, Dirana3State, 2),
        VMSTATE_STRUCT_ARRAY(tuner, Dirana3State, 2, 1, tuner_vmstate, Tuner),
        VMSTATE_END_OF_LIST()
    }
};

static const Property dirana3_properties[] = {
    DEFINE_PROP_STRING("air", Dirana3State, air.path),
    /* for speakers-approximation.wav, if there is to be one */
    DEFINE_PROP_STRING("directory", Dirana3State, directory),
    DEFINE_PROP_BOOL("trace", Dirana3State, trace, false),
    /* family 4, revision 0; SAF7755 in a QFP package [assumed, only logged] */
    DEFINE_PROP_UINT16("hw-id", Dirana3State, hw_id, 0x20a0),
    /* one of the two replies that as_audio_service names */
    DEFINE_PROP_UINT32("chip-version", Dirana3State, chip_version, 0x000720),
    /* the firmware package calls its DSP software 06.00.05 */
    DEFINE_PROP_UINT32("fw-build", Dirana3State, fw_build, 5),
};

static void dirana3_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    dc->desc = "NXP Dirana3 AM/FM tuner and audio DSP";
    dc->realize = dirana3_realize;
    dc->vmsd = &dirana3_vmstate;
    device_class_set_legacy_reset(dc, dirana3_reset);
    device_class_set_props(dc, dirana3_properties);
    sc->event = dirana3_event;
    sc->send = dirana3_send;
    sc->recv = dirana3_recv;
}

static const TypeInfo dirana3_types[] = {
    {
        .name = TYPE_DIRANA3,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Dirana3State),
        .instance_init = dirana3_init,
        .class_init = dirana3_class_init,
    },
};

DEFINE_TYPES(dirana3_types)
