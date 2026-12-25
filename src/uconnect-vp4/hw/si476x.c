/*
 * Silicon Labs Si476x AM/FM tuner (I2C) and the "air" it receives.
 *
 * Commands, answers and property numbers: the GPL driver of the Linux kernel (drivers/mfd/si476x-*.c,
 * drivers/media/radio/radio-si476x.c) and the public guide AN332 of the older Si47xx parts. What only the radio's
 * own dev-tuner shows is marked [driver]; what nobody documents is marked [assumed] and collected here:
 *   - part revision A30 with ROM id 5: the newest one for which dev-tuner has patches. The revision that the
 *     real board carries is not known.
 *   - time of a tune (60 ms, AN332's typical value for the Si47xx) and of a power-up (110 ms, Linux)
 *   - channel filter: how much of a station is left at 50, 100 and 200 kHz (AM: 5, 10, 20 kHz) from its carrier
 *   - ultrasonic noise figure and multipath of a station, if the air file does not give them
 *   - patches are taken as they come. They are encrypted, so the model can neither check nor number them:
 *     FUNC_INFO says patch 0.
 *
 * The air is a text file (see air-us.ini), read again when it changes. Nothing here receives real radio.
 *
 * The chip's sound leaves on its I2S pins, as a slave to the clock of the audio DSP. dev-tuner uses one of two sets:
 *   - DCLK, DFS, DOUT = output (European chips);
 *   - ICON and INTB as clocks, ICOP = 14 as data, while DOUT and XOUT are the digital sound of the HD Radio processor
 *     and its switch, which the chip combines (US main chip). Linux documents all of these but the 14 for ICOP;
 *     that it is the data output follows from the other pins. The HD Radio processor has no model, so its
 *     switch stays on the analogue station.
 * The property i2s-dump writes what the pins carry to PREFIX-62.wav, for measurements.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/i2c/i2c.h"
#include "hw/qdev-properties.h"
#include "omap3.h"
#include <math.h>

enum {
    POWER_UP = 0x01, PART_INFO = 0x02, POWER_DOWN = 0x11, FUNC_INFO = 0x12, SET_PROPERTY = 0x13,
    GET_PROPERTY = 0x14, GET_INT_STATUS = 0x15, AGC_STATUS = 0x17, DIG_AUDIO_PIN_CFG = 0x18, ZIF_PIN_CFG = 0x19,
    IC_LINK_PIN_CFG = 0x1a, ANA_AUDIO_PIN_CFG = 0x1b, INTB_PIN_CFG = 0x1c, CHIP_STATS = 0x1e,
    FM_TUNE_FREQ = 0x30, FM_RSQ_STATUS = 0x32, FM_ACF_STATUS = 0x35, FM_RDS_STATUS = 0x36,
    FM_RDS_BLOCKCOUNT = 0x37, FM_PHASE_DIVERSITY = 0x38, FM_PHASE_DIV_STATUS = 0x39,
    AM_TUNE_FREQ = 0x40, AM_RSQ_STATUS = 0x42, AM_ACF_STATUS = 0x45, AM_AGC_STATUS = 0x47, DSP_SET = 0xf1,
};

enum { ST_CTS = 0x80, ST_ERR = 0x40, ST_STC = 0x01 };
enum { ERR_COMMAND = 0x10, ERR_ARG1 = 0x11, ERR_ARG2 = 0x12, ERR_BUSY = 0x18 };
enum { P_REF_CLK = 0x0100, P_I2S_RATE = 0x0202, P_DEEMPHASIS = 0x0302, P_MAX_TUNE_ERROR = 0x2000, P_SNR = 0x2003, P_RSSI = 0x2004,
       P_RDS_CONFIG = 0x4002 };

/* What the chip runs; the first four are the FUNC argument of POWER_UP */
typedef enum { F_BOOT, F_FM, F_AM, F_WB, F_OFF, F_RESET } Func;
static const char *const func_name[] = { "bootloader", "FM", "AM", "WB", "off", "reset" };

#define CMD_NS          (300 * SCALE_US)        /* clear to send, AN332 */
#define POWER_UP_NS     (110 * SCALE_MS)
#define TUNE_NS         (60 * SCALE_MS)
#define FAST_TUNE_NS    (10 * SCALE_MS)         /* [assumed] */
#define GROUP_NS        87578947                /* an RDS group: 104 bits at 1187.5 bit/s */
#define FIFO_GROUPS     20
#define SYNC_GROUPS     2                       /* groups heard before the decoder is in step [assumed] */
#define PCM_RATE        48000

typedef struct Station {
    char *name, *audio;
    bool am, stereo, tp;
    double khz;
    int level, snr, multipath, usn, pty, pi;    /* pi -1: no RDS */
    char ps[9], rt[65];
    uint8_t af[7];
    int n_af;
    double pre_us;                              /* transmitter pre-emphasis */
    int16_t *pcm;                               /* stereo */
    uint32_t frames, rate;
} Station;

OBJECT_DECLARE_SIMPLE_TYPE(Si476x, SI476X)
struct Si476x {
    I2CSlave parent_obj;
    /* properties */
    uint8_t part;
    char *air, *dump;
    bool trace;

    Func func;
    uint8_t cmd[16], resp[32];
    unsigned n_cmd, n_read;
    uint8_t err;
    bool reading, tuning, stc, tuned;
    int64_t ready, tune_end;                    /* virtual time of clear to send, of the end of a tune */
    uint32_t patch_lines;
    uint8_t pins[5][4], diversity;
    uint16_t prop[0x10000];
    DECLARE_BITMAP(prop_set, 0x10000);
    DECLARE_BITMAP(reported, 0x100);

    unsigned freq, new_freq;                    /* 10 kHz (FM) or kHz */
    int64_t rds_start;
    uint64_t rds_read, rds_count_from;          /* groups: taken from the FIFO, start of the block count */
    bool rds_lost;

    GPtrArray *stations;
    int noise;
    time_t air_mtime;
    int64_t air_checked;

    FILE *dump_file;
    uint32_t dump_frames;
    uint64_t i2s_frame;
    uint32_t i2s_noise;
    double x1[2], y1[2];
};

static int64_t now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void G_GNUC_PRINTF(2, 3) trace(Si476x *s, const char *fmt, ...)
{
    if (s->trace) {
        g_autofree char *t = NULL;
        va_list ap;
        va_start(ap, fmt);
        t = g_strdup_vprintf(fmt, ap);
        va_end(ap);
        qemu_log("si476x %02x %.3f %s\n", s->parent_obj.address, now_ns() / 1e9, t);
    }
}

/* ------------------------------------------------------------------ air */

static void station_free(void *p)
{
    Station *t = p;
    g_free(t->name);
    g_free(t->audio);
    g_free(t->pcm);
    g_free(t);
}

int16_t *cmc_wav_read(const char *file, uint32_t *frames, uint32_t *rate, Error **errp)
{
    g_autofree char *b = NULL;
    gsize len, at = 12;
    int channels = 0;

    if (!g_file_get_contents(file, &b, &len, NULL) || len < 44 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) {
        error_setg(errp, "cannot read %s as WAV", file);
        return NULL;
    }
    while (at + 8 <= len) {
        gsize n = ldl_le_p(b + at + 4);
        const char *d = b + at + 8;
        n = MIN(n, len - at - 8);
        if (!memcmp(b + at, "fmt ", 4) && n >= 16) {
            channels = lduw_le_p(d + 2);
            *rate = ldl_le_p(d + 4);
            if (lduw_le_p(d) != 1 || lduw_le_p(d + 14) != 16 || channels < 1 || channels > 2 || !*rate) {
                break;
            }
        } else if (!memcmp(b + at, "data", 4) && channels) {
            int16_t *pcm;
            *frames = n / 2 / channels;
            pcm = g_new(int16_t, *frames * 2 + 2);
            for (uint32_t i = 0; i < *frames; i++) {
                pcm[2 * i] = lduw_le_p(d + 2 * channels * i);
                pcm[2 * i + 1] = lduw_le_p(d + 2 * channels * i + 2 * (channels - 1));
            }
            return pcm;
        }
        at += 8 + n + (n & 1);
    }
    error_setg(errp, "%s is not 16 bit PCM", file);
    return NULL;
}

static void station_audio(Station *t, const char *air)
{
    g_autofree char *dir = g_path_get_dirname(air);
    g_autofree char *fn = g_canonicalize_filename(t->audio, dir);
    g_autoptr(Error) e = NULL;

    t->pcm = cmc_wav_read(fn, &t->frames, &t->rate, &e);
    if (!t->pcm) {
        t->frames = 0;
        warn_report("air: [%s] %s", t->name, error_get_pretty(e));
    }
}

static int key_int(GKeyFile *k, const char *g, const char *name, int def)
{
    g_autofree char *v = g_key_file_get_string(k, g, name, NULL);
    return v ? strtol(v, NULL, 0) : def;
}

static void air_load(Si476x *s)
{
    g_autoptr(GKeyFile) k = g_key_file_new();
    g_autoptr(GError) e = NULL;
    g_auto(GStrv) groups = NULL;
    struct stat st;

    if (!s->air || (s->air_checked && now_ns() - s->air_checked < NANOSECONDS_PER_SECOND)) {
        return;
    }
    s->air_checked = MAX(now_ns(), 1);
    if (stat(s->air, &st) || st.st_mtime == s->air_mtime) {
        return;
    }
    s->air_mtime = st.st_mtime;
    if (!g_key_file_load_from_file(k, s->air, 0, &e)) {
        warn_report("air: %s", e->message);
        return;
    }
    g_ptr_array_set_size(s->stations, 0);
    s->noise = key_int(k, "air", "noise", 3);
    groups = g_key_file_get_groups(k, NULL);
    for (char **g = groups; *g; g++) {
        g_autofree char *band = NULL, *ps = NULL, *rt = NULL, *pi = NULL;
        g_autofree double *af = NULL;
        gsize n = 0;
        Station *t;

        if (!strcmp(*g, "air")) {
            continue;
        }
        t = g_new0(Station, 1);
        g_ptr_array_add(s->stations, t);
        t->name = g_strdup(*g);
        band = g_key_file_get_string(k, *g, "band", NULL);
        t->am = band && !g_ascii_strcasecmp(band, "am");
        t->khz = g_key_file_get_double(k, *g, "freq", NULL) * (t->am ? 1 : 1000);
        t->level = key_int(k, *g, "level", 50);
        t->snr = key_int(k, *g, "snr", CLAMP(t->level - s->noise - 5, 0, 60));
        t->multipath = key_int(k, *g, "multipath", 0);
        t->usn = key_int(k, *g, "usn", CLAMP(2 * t->snr, 0, 100));
        t->stereo = !t->am && key_int(k, *g, "stereo", 1);
        t->pre_us = t->am ? 0 : key_int(k, *g, "preemphasis", 75);
        pi = g_key_file_get_string(k, *g, "pi", NULL);
        t->pi = pi && !t->am ? strtol(pi, NULL, 16) : -1;
        t->pty = key_int(k, *g, "pty", 0);
        t->tp = key_int(k, *g, "tp", 0);
        ps = g_key_file_get_string(k, *g, "ps", NULL);
        snprintf(t->ps, sizeof(t->ps), "%-8.8s", ps ? ps : "");
        rt = g_key_file_get_string(k, *g, "rt", NULL);
        snprintf(t->rt, sizeof(t->rt), "%s", rt ? rt : "");
        af = g_key_file_get_double_list(k, *g, "af", &n, NULL);
        for (gsize i = 0; i < MIN(n, ARRAY_SIZE(t->af)); i++) {
            t->af[t->n_af++] = lrint((af[i] - 87.5) * 10);
        }
        t->audio = g_key_file_get_string(k, *g, "audio", NULL);
        if (t->audio) {
            station_audio(t, s->air);
        }
    }
    trace(s, "air: %u stations from %s", s->stations->len, s->air);
}

/* Attenuation of the channel filter, linear between the points [assumed] */
static double off_channel(bool am, double khz)
{
    static const double d[] = { 0, 50, 100, 200, 400 }, a[] = { 0, 3, 25, 60, 100 };
    khz *= am ? 10 : 1;
    for (unsigned i = 1; i < ARRAY_SIZE(d); i++) {
        if (khz <= d[i]) {
            return a[i - 1] + (a[i] - a[i - 1]) * (khz - d[i - 1]) / (d[i] - d[i - 1]);
        }
    }
    return 100;
}

static double tuned_khz(const Si476x *s)
{
    return s->func == F_AM ? s->freq : s->freq * 10.0;
}

/* The strongest signal at a distance from the tuned frequency; NULL if only noise is left */
static const Station *heard(Si476x *s, double offset, double *level)
{
    const Station *best = NULL;

    *level = s->noise;
    for (unsigned i = 0; i < s->stations->len; i++) {
        const Station *t = g_ptr_array_index(s->stations, i);
        double l;
        if (t->am != (s->func == F_AM)) {
            continue;
        }
        l = t->level - off_channel(t->am, fabs(t->khz - tuned_khz(s) - offset));
        if (l > *level) {
            *level = l;
            best = t;
        }
    }
    return s->tuned ? best : NULL;
}

/* Signal to noise ratio of a station as tuned; none if its carrier is outside the channel [assumed] */
static int heard_snr(const Si476x *s, const Station *t)
{
    double off = t ? fabs(t->khz - tuned_khz(s)) : 0;
    return t && off < (t->am ? 5 : 50) ? MAX(t->snr - lrint(off_channel(t->am, off)), 0) : 0;
}

/* ------------------------------------------------------------------ RDS */

/* Groups of a station: 0A (name) in every second place, 2A (text) between. No errors. */
static void rds_group(const Station *t, uint64_t n, uint16_t b[4])
{
    unsigned rt_len = strlen(t->rt), rt_segments = MIN(rt_len / 4 + 1, 16);
    uint16_t common = t->tp << 10 | (t->pty & 31) << 5;

    b[0] = t->pi;
    if (rt_len && (n & 1)) {
        unsigned seg = n / 2 % rt_segments;
        char c[4];
        for (int i = 0; i < 4; i++) {
            unsigned at = seg * 4 + i;
            c[i] = at < rt_len ? t->rt[at] : at == rt_len ? '\r' : ' ';
        }
        b[1] = 0x2000 | common | seg;
        b[2] = lduw_be_p(c);
        b[3] = lduw_be_p(c + 2);
    } else {
        unsigned seg = (rt_len ? n / 2 : n) % 4;
        /* flags, one bit per segment: 3 = bit 0 = stereo; music is on */
        bool di = seg == 3 && t->stereo;
        unsigned pair = t->n_af ? (n / (rt_len ? 2 : 1)) % (t->n_af / 2 + 1) : 0;
        uint8_t a = t->n_af ? 224 + t->n_af : 224, f = t->n_af ? t->af[0] : 205;
        if (pair) {
            a = t->af[2 * pair - 1];
            f = 2 * pair < t->n_af ? t->af[2 * pair] : 205;     /* filler */
        }
        b[1] = common | 1 << 3 | di << 2 | seg;
        b[2] = a << 8 | f;
        b[3] = lduw_be_p(t->ps + 2 * seg);
    }
}

/* The station whose RDS is received, and how many of its groups were since the tune */
static const Station *rds_station(Si476x *s, uint64_t *groups)
{
    double level;
    const Station *t = heard(s, 0, &level);

    *groups = 0;
    if (s->func != F_FM || !(s->prop[P_RDS_CONFIG] & 1) || !t || t->pi < 0 || heard_snr(s, t) < 10) {
        /* limit [assumed] */
        return NULL;
    }
    *groups = (now_ns() - s->rds_start) / GROUP_NS;
    if (*groups < SYNC_GROUPS) {
        *groups = 0;
        return NULL;
    }
    *groups -= SYNC_GROUPS;
    if (*groups > s->rds_read + FIFO_GROUPS) {
        s->rds_read = *groups - FIFO_GROUPS;
        s->rds_lost = true;
    }
    return t;
}

/* --------------------------------------------------------------- answers */

static void rsq(Si476x *s, bool am)
{
    uint8_t *r = s->resp;
    double level, side[2];
    const Station *t = heard(s, 0, &level);
    double off = t ? t->khz - tuned_khz(s) : 0;
    int snr = heard_snr(s, t);
    int raw;

    /* The units follow from the calibration block of the radio's tuner configuration [driver]: FM offset
     * 2.23 ppm a step in A30 (2 ppm in Linux); AM offset/kHz*100 = 7.391 - 2.007 * raw */
    raw = am ? lrint((7.391 - off * 100) / 2.007) : lrint(off * 1e6 / 2.23 / MAX(tuned_khz(s), 1));
    r[2] = 0x20 | 0x10 | 0x08;                  /* SNR ready, RSSI ready (bit 4 [driver], bit 3 Linux) */
    r[2] |= abs(raw) > s->prop[P_MAX_TUNE_ERROR] ? 2 : 0;
    r[2] |= t && snr >= (int16_t)s->prop[P_SNR] && level >= (int16_t)s->prop[P_RSSI] && !(r[2] & 2);
    stw_be_p(r + 3, s->freq);
    r[5] = CLAMP(raw, -128, 127);
    r[6] = CLAMP(lrint(level), -128, 127);
    r[7] = snr;
    heard(s, am ? -10 : -100, &side[0]);
    heard(s, am ? 10 : 100, &side[1]);
    r[9] = CLAMP(lrint(side[0] - level), -128, 127);
    r[10] = CLAMP(lrint(side[1] - level), -128, 127);
    if (!am) {
        r[8] = MAX((int8_t)r[9], (int8_t)r[10]);
        r[11] = t ? t->multipath : 0;
        r[12] = t ? 40 : 0;                     /* deviation: no measure of the sound [assumed] */
        heard(s, -200, &side[0]);
        heard(s, 200, &side[1]);
        r[15] = CLAMP(lrint(MAX(side[0], side[1]) - level), -128, 127);
        r[16] = snr ? MIN(t->usn, 127) : 0;
        if (t && t->pi >= 0) {
            stw_be_p(r + 21, t->pi);
        }
    }
}

static void acf(Si476x *s, bool am)
{
    double level;
    const Station *t = heard(s, 0, &level);
    /* No soft mute and full stereo for any station: the weak signal functions are not modelled */
    if (am) {
        s->resp[4] = 30;                        /* channel bandwidth in 100 Hz [assumed] */
        return;
    }
    s->resp[4] = 100;
    s->resp[5] = s->resp[6] = 150;              /* high cut and high blend in 100 Hz [assumed] */
    s->resp[7] = t && t->stereo && heard_snr(s, t) >= 15 ? 0x80 | 100 : 0;
}

static void rds_status(Si476x *s, uint8_t arg)
{
    uint8_t *r = s->resp;
    uint64_t groups;
    const Station *t = rds_station(s, &groups);
    uint16_t b[4];

    if (arg & 2) {
        s->rds_read = groups;                   /* empty the FIFO */
        s->rds_lost = false;
    }
    if (!t) {
        return;
    }
    r[2] = 0x10 | 0x08 | 0x02 | s->rds_lost;
    r[3] = t->tp << 5 | (t->pty & 31);
    stw_be_p(r + 4, t->pi);
    r[6] = MIN(groups - s->rds_read, FIFO_GROUPS);
    if (r[6]) {
        rds_group(t, s->rds_read, b);
        for (int i = 0; i < 4; i++) {
            stw_be_p(r + 8 + 2 * i, b[i]);
        }
        if (!(arg & 4)) {
            s->rds_read++;
            s->rds_lost = false;
        }
    }
}

/* -------------------------------------------------------------- commands */

static void unknown(Si476x *s, const char *what)
{
    if (!test_and_set_bit(s->cmd[0], s->reported)) {
        g_autofree char *hex = g_malloc0(s->n_cmd * 3 + 1);
        for (unsigned i = 0; i < s->n_cmd; i++) {
            snprintf(hex + 3 * i, 4, "%02x ", s->cmd[i]);
        }
        qemu_log_mask(LOG_UNIMP, "si476x %02x: %s: %s\n", s->parent_obj.address, what, hex);
    }
}

static void silence(Si476x *s)
{
    s->tuned = s->tuning = s->stc = false;
    s->rds_read = s->rds_count_from = 0;
    s->rds_lost = false;
}

static void power_up(Si476x *s)
{
    static const uint16_t clock_khz[] = { 4000, 37209, 36400, 37800 };
    Func f = s->cmd[4] >> 4;

    if (s->n_cmd != 6 || f > F_WB) {
        s->err = ERR_ARG1;
        return;
    }
    if (s->func != F_OFF && s->func != F_BOOT) {
        s->err = ERR_COMMAND;                   /* runs already; the radio sends POWER_DOWN first */
        return;
    }
    s->ready = now_ns() + (s->func == F_OFF ? POWER_UP_NS : CMD_NS);
    if (s->patch_lines) {
        trace(s, "patch of %u lines taken", s->patch_lines);
    }
    if (s->func == F_OFF) {
        bitmap_zero(s->prop_set, 0x10000);
        memset(s->prop, 0, sizeof(s->prop));
    }
    s->func = f;
    s->patch_lines = 0;
    s->prop[P_REF_CLK] = clock_khz[s->cmd[4] & 3];
    set_bit(P_REF_CLK, s->prop_set);
    silence(s);
    trace(s, "power up: %s", func_name[f]);
}

static void tune(Si476x *s)
{
    bool am = s->func == F_AM, fast = (s->cmd[1] >> 4 & 3) == 1;

    s->new_freq = lduw_be_p(s->cmd + 2);
    /* what the parts cover; wider than any band plan of the radio */
    if (am ? s->new_freq < 144 || s->new_freq > 30000 : s->new_freq < 6400 || s->new_freq > 10800) {
        s->err = ERR_ARG2;
        return;
    }
    silence(s);
    s->tuning = true;
    s->tune_end = now_ns() + (fast ? FAST_TUNE_NS : TUNE_NS);
    if (am) {
        trace(s, "tune AM %u kHz arg %02x", s->new_freq, s->cmd[1]);
    } else {
        trace(s, "tune FM %u.%02u MHz arg %02x", s->new_freq / 100, s->new_freq % 100, s->cmd[1]);
    }
}

static void settle(Si476x *s)
{
    air_load(s);        /* only here, at the start of an access: it frees the stations that others point to */
    if (s->tuning && now_ns() >= s->tune_end) {
        s->tuning = false;
        s->tuned = s->stc = true;
        s->freq = s->new_freq;
        s->rds_start = s->tune_end;
        s->x1[0] = s->x1[1] = s->y1[0] = s->y1[1] = 0;
    }
}

static bool command_fits(Si476x *s)
{
    uint8_t c = s->cmd[0];

    if (c == POWER_UP) {
        return true;
    }
    if (s->func == F_OFF) {
        return false;
    }
    if (c >= 0x30 && c < 0x40) {
        return s->func == F_FM;
    }
    return !(c >= 0x40 && c < 0x50) || s->func == F_AM;
}

static void execute(Si476x *s)
{
    uint8_t *r = s->resp;
    uint64_t groups;
    unsigned id;

    settle(s);
    s->err = 0;
    if (now_ns() < s->ready) {
        qemu_log_mask(LOG_GUEST_ERROR, "si476x %02x: command %02x while busy\n", s->parent_obj.address, s->cmd[0]);
        return;
    }
    memset(r, 0, sizeof(s->resp));
    s->ready = now_ns() + CMD_NS;
    if (s->func == F_BOOT && s->n_cmd == 8) {
        s->patch_lines++;
        return;
    }
    if (!command_fits(s)) {
        unknown(s, "command does not fit the state");
        s->err = ERR_COMMAND;
        return;
    }
    switch (s->cmd[0]) {
    case POWER_UP:
        power_up(s);
        break;
    case POWER_DOWN:
        trace(s, "power down");
        silence(s);
        s->func = F_OFF;
        break;
    case PART_INFO:
        r[1] = 1;
        r[2] = s->part;                         /* 61 is Si4761 */
        r[3] = '3';                             /* A30 */
        r[4] = '0';
        r[8] = 5;                               /* ROM id */
        break;
    case FUNC_INFO:
        /* the versions that the patch files of the radio name for A30 */
        r[1] = s->func == F_AM ? 9 : 10;
        r[3] = s->func == F_AM ? 6 : 8;
        r[6] = s->func;
        break;
    case SET_PROPERTY:
        id = lduw_be_p(s->cmd + 2);
        s->prop[id] = lduw_be_p(s->cmd + 4);
        set_bit(id, s->prop_set);
        trace(s, "property %04x = %u", id, s->prop[id]);
        break;
    case GET_PROPERTY:
        id = lduw_be_p(s->cmd + 2);
        stw_be_p(r + 2, s->prop[id]);
        if (!test_bit(id, s->prop_set)) {
            qemu_log_mask(LOG_UNIMP, "si476x %02x: property %04x read before it was set (real default unknown)\n",
                          s->parent_obj.address, id);
        }
        break;
    case DIG_AUDIO_PIN_CFG: case ZIF_PIN_CFG: case IC_LINK_PIN_CFG: case ANA_AUDIO_PIN_CFG: case INTB_PIN_CFG:
        for (int i = 0; i < 4 && i + 1 < s->n_cmd; i++) {
            uint8_t *p = &s->pins[s->cmd[0] - DIG_AUDIO_PIN_CFG][i];
            *p = s->cmd[i + 1] & 0x7f ? s->cmd[i + 1] : *p;     /* 0: leave the pin as it is */
            r[i + 1] = *p;
        }
        trace(s, "pins %02x: %u %u %u %u", s->cmd[0], r[1], r[2], r[3], r[4]);
        break;
    case FM_TUNE_FREQ: case AM_TUNE_FREQ:
        tune(s);
        break;
    case FM_RSQ_STATUS: case AM_RSQ_STATUS:
        rsq(s, s->func == F_AM);
        s->stc &= !(s->cmd[1] & 1);
        break;
    case FM_ACF_STATUS: case AM_ACF_STATUS:
        acf(s, s->func == F_AM);
        break;
    case FM_RDS_STATUS:
        rds_status(s, s->cmd[1]);
        break;
    case FM_RDS_BLOCKCOUNT:
        if (rds_station(s, &groups)) {
            uint64_t n = MIN((groups - MIN(groups, s->rds_count_from)) * 4, 0xffff);
            stw_be_p(r + 2, n);
            stw_be_p(r + 4, n);
        }
        if (s->cmd[1] & 1) {
            s->rds_count_from = groups;
        }
        break;
    case FM_PHASE_DIVERSITY:
        s->diversity = s->cmd[1] & 7;
        trace(s, "phase diversity mode %u", s->diversity);
        break;
    case FM_PHASE_DIV_STATUS:
        r[1] = s->diversity;
        break;
    case GET_INT_STATUS:
    case CHIP_STATS:                            /* [driver]: two numbers, above 1 the chip is started anew */
    case AGC_STATUS: case AM_AGC_STATUS:        /* no overload */
        break;
    case DSP_SET:
        unknown(s, "DSP memory write, no effect in the model");
        break;
    default:
        unknown(s, "unknown command");
        s->err = ERR_COMMAND;
    }
}

/* ------------------------------------------------------------------- I2C */

static int si_event(I2CSlave *i, enum i2c_event ev)
{
    Si476x *s = SI476X(i);

    switch (ev) {
    case I2C_START_SEND:
        if (s->func == F_RESET) {
            return -1;
        }
        s->n_cmd = 0;
        s->reading = false;
        break;
    case I2C_START_RECV:
        if (s->func == F_RESET) {
            return -1;
        }
        s->n_read = 0;
        s->reading = true;
        break;
    case I2C_FINISH:
        if (!s->reading && s->n_cmd) {
            execute(s);
            s->n_cmd = 0;
        }
        break;
    default:
        break;
    }
    return 0;
}

static int si_send(I2CSlave *i, uint8_t v)
{
    Si476x *s = SI476X(i);
    if (s->n_cmd < sizeof(s->cmd)) {
        s->cmd[s->n_cmd++] = v;
    }
    return 0;
}

static uint8_t si_recv(I2CSlave *i)
{
    Si476x *s = SI476X(i);
    unsigned n = s->n_read++;

    if (now_ns() < s->ready) {
        return 0;
    }
    settle(s);
    if (n == 0) {
        return ST_CTS | (s->err ? ST_ERR : 0) | (s->stc ? ST_STC : 0);
    }
    if (s->err) {
        return n == 1 ? s->err : 0;
    }
    return n < sizeof(s->resp) ? s->resp[n] : 0;
}

static void si_reset_pin(void *opaque, int n, int level)
{
    Si476x *s = opaque;

    if (!level && s->func != F_RESET) {
        trace(s, "reset");
        s->func = F_RESET;
        silence(s);
        memset(s->pins, 0, sizeof(s->pins));
        s->diversity = s->err = 0;
        s->n_cmd = 0;
        s->patch_lines = 0;
    } else if (level && s->func == F_RESET) {
        s->func = F_OFF;
        s->ready = now_ns();
    }
}

/* ----------------------------------------------------------- I2S output */

static void dump_header(Si476x *s)
{
    uint8_t h[44] = "RIFF....WAVEfmt ";
    uint32_t bytes = s->dump_frames * 4;

    stl_le_p(h + 4, 36 + bytes);
    stl_le_p(h + 16, 16);
    stw_le_p(h + 20, 1);
    stw_le_p(h + 22, 2);
    stl_le_p(h + 24, PCM_RATE);
    stl_le_p(h + 28, PCM_RATE * 4);
    stw_le_p(h + 32, 4);
    stw_le_p(h + 34, 16);
    memcpy(h + 36, "data", 4);
    stl_le_p(h + 40, bytes);
    fseek(s->dump_file, 0, SEEK_SET);
    fwrite(h, sizeof(h), 1, s->dump_file);
    fseek(s->dump_file, 0, SEEK_END);
}

static bool i2s_on(const Si476x *s)
{
    const uint8_t *dig = s->pins[0], *link = s->pins[IC_LINK_PIN_CFG - DIG_AUDIO_PIN_CFG];
    const uint8_t *intb = s->pins[INTB_PIN_CFG - DIG_AUDIO_PIN_CFG];

    return s->prop[P_I2S_RATE] == PCM_RATE &&
           ((dig[0] == 10 && dig[1] == 10 && dig[2] == 12) || (link[2] == 10 && link[3] == 14 && intb[0] == 10));
}

/*
 * Pre-emphasis of the station and de-emphasis of the chip in one first order section,
 * (1 + s*tx) / (1 + s*rx), by the bilinear transform: exact unity if both agree, and 0.1 dB from the
 * analogue curve at 10 kHz if not.
 */
void si476x_i2s(void *opaque, int32_t (*out)[24], int first, int frames)
{
    Si476x *s = opaque;
    double level, tx, rx, k = 2.0 * PCM_RATE;
    const Station *t;

    if (!i2s_on(s)) {
        return;
    }
    settle(s);
    t = s->func == F_FM || s->func == F_AM ? heard(s, 0, &level) : NULL;
    t = heard_snr(s, t) ? t : NULL;
    tx = t ? t->pre_us * 1e-6 * k : 0;
    rx = s->func == F_FM ? (s->prop[P_DEEMPHASIS] & 1 ? 50e-6 : 75e-6) * k : 0;
    for (int n = 0; n < frames; n++, s->i2s_frame++) {
        int16_t cut[2];
        for (int c = 0; c < 2; c++) {
            double x = 0, y;
            if (t && t->pcm && t->frames) {
                double at = (double)s->i2s_frame * t->rate / PCM_RATE;
                uint64_t i = at;
                double a = t->pcm[2 * (i % t->frames) + c], b = t->pcm[2 * ((i + 1) % t->frames) + c];
                x = a + (b - a) * (at - i);
            } else if (s->tuned && !t) {
                s->i2s_noise = s->i2s_noise * 1664525u + 1013904223u;
                x = (int16_t)(s->i2s_noise >> 16) / 16;
            }
            y = ((1 + tx) * x + (1 - tx) * s->x1[c] - (1 - rx) * s->y1[c]) / (1 + rx);
            s->x1[c] = x;
            s->y1[c] = y;
            out[n][first + c] = CLAMP(lrint(y * 256), -0x800000, 0x7fffff);
            cut[c] = cpu_to_le16(out[n][first + c] >> 8);
        }
        if (s->dump_file) {
            fwrite(cut, 4, 1, s->dump_file);
        }
    }
    if (s->dump_file) {
        s->dump_frames += frames;
        dump_header(s);
        fflush(s->dump_file);
    }
}

/* ---------------------------------------------------------------- device */

static void si_realize(DeviceState *dev, Error **errp)
{
    Si476x *s = SI476X(dev);

    if (s->air && access(s->air, R_OK)) {
        error_setg_errno(errp, errno, "air file %s", s->air);
        return;
    }
    s->func = F_OFF;
    s->noise = 3;
    s->stations = g_ptr_array_new_with_free_func(station_free);
    if (s->dump && *s->dump) {
        g_autofree char *fn = g_strdup_printf("%s-%02x.wav", s->dump, s->parent_obj.address);
        s->dump_file = fopen(fn, "wb");
        if (!s->dump_file) {
            error_setg_errno(errp, errno, "%s", fn);
            return;
        }
        dump_header(s);
    }
}

/* Power on. The level of the reset line is up to who drives it, before or after this */
static void si_reset(DeviceState *dev)
{
    Si476x *s = SI476X(dev);
    bool held = s->func == F_RESET;

    si_reset_pin(s, 0, 0);
    if (!held) {
        si_reset_pin(s, 0, 1);
    }
}

static void si_init(Object *obj)
{
    qdev_init_gpio_in_named(DEVICE(obj), si_reset_pin, "reset", 1);
}

static const Property si_props[] = {
    DEFINE_PROP_UINT8("part", Si476x, part, 61),
    DEFINE_PROP_STRING("air", Si476x, air),
    DEFINE_PROP_STRING("i2s-dump", Si476x, dump),
    DEFINE_PROP_BOOL("trace", Si476x, trace, false),
};

static void si_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(oc);

    dc->realize = si_realize;
    device_class_set_legacy_reset(dc, si_reset);
    dc->vmsd = &cmc_no_vmstate;
    device_class_set_props(dc, si_props);
    k->event = si_event;
    k->send = si_send;
    k->recv = si_recv;
}

static const TypeInfo si_types[] = {
    { .name = TYPE_SI476X, .parent = TYPE_I2C_SLAVE, .instance_size = sizeof(Si476x), .instance_init = si_init,
      .class_init = si_class_init },
};
DEFINE_TYPES(si_types)
