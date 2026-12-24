/*
 * Mazda CMU: tuner and amplifier unit (TAU)
 *
 * The TAU is a unit of its own in the car, on the vehicle bus behind the
 * vehicle interface processor (VIP). It has the tuner, the volume and tone
 * controls and the amplifier: FM audio never passes through the CMU. There is
 * no firmware of a TAU in the CMU's update package. This is its far end of the
 * protocol, written from the CMU's side of it (libjcimod_radio.so,
 * libjcimod_am.so and libjcimod_can.so in /jci/vbs/modules) and from what the
 * VIP's firmware does with its data.
 *
 * To the TAU: {0xa0, function, values}, in the message numbers below.
 * From it: flags, then the fields whose flag is set, in the order of the
 * flags. Bit 7 of a flag byte: one more flag byte follows.
 *
 * The CMU and the TAU never exchange a frequency, only the number of a step in
 * a band, counted from 1. Each side has a table of its own that says which
 * frequency that is: the CMU by its setting com/jci/maz/cmu/Region
 * (VBS_RADIO_FreqConversion), the TAU by a table that the CMU neither sends nor
 * asks for. No request of the CMU sets band limits, spacing, de-emphasis or
 * RDS/RBDS. So here those are properties of the unit (raster[], rds). Where a
 * real TAU has them from (fixed, coded, or from the car's bus) is not known.
 *
 * [GUESSED], as only a real TAU could show it: the time it takes to tune and
 * to seek, the level at which seek stops, which level RDS needs, and that a
 * seek wraps around at the ends of the band.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "cmu_tau.h"
#include <math.h>

/* requests of the host */
#define REQ_CONTROL     0x182   /* auto store, field strength */
#define REQ_RDS         0x183
#define REQ_AUDIO       0x187
#define REQ_LIST        0x18b   /* find the receivable stations */
#define REQ_LIST_ENTRY  0x190
#define REQ_TUNE        0x192
#define REQ_DIRECT      0x1a1
#define REQ_SOURCE      0x1b4
#define REQ_TEXT        0x1bb
#define PREFIX          0xa0

/* reports of the TAU */
#define REP_UNIT        0x195   /* type, destination, XM, connected, ... */
#define REP_LIST        0x18c
#define REP_LIST_ENTRY  0x191
#define REP_STORED      0x194   /* the stations of an auto store */
#define REP_RDS         0x197
#define REP_TUNER       0x198   /* mode and band, step, station name */
#define REP_AUDIO       0x19b   /* mutes, volume */
#define REP_SOURCE_NOW  0x19d
#define REP_SOURCE      0x1b3   /* the answer to REQ_SOURCE */
#define REP_TEXT        0x1bc

/* sources, VBS_AM_GetSourceIndex() */
#define SOURCE_AM       2
#define SOURCE_FM       3

/* what is muted */
#define MUTE_SOFT       1
#define MUTE_EVENT      2
#define MUTE_SYSTEM     3

#define VOLUME_MAX      63
#define GROUP_NS        87579618        /* 104 bits at 1187.5 bit/s */
#define TUNE_MS         50              /* [GUESSED] */
#define RDS_LEVEL       18              /* dBuV [GUESSED] */

/* svcjciradio.so, post_radio_vbs_Control_Response_cb(); 0 is dropped there */
#define MODE_RECEIVING  1
#define MODE_SEEK_UP    6
#define MODE_SEEK_DOWN  7
#define MODE_STORING    10

#define STORED_MAX      10      /* VBS_RADIO_SendSignal_PresetInfo() */

static const uint8_t band_code[TAU_BANDS] = { 0, 16, 17 };

static unsigned band_steps(const TauBand *b)
{
    return b->step > 0 ? lrint((b->high - b->low) / b->step) + 1 : 0;
}

static double tau_khz(CmuTau *t)
{
    const TauBand *b = &t->raster[t->band];

    return (b->low + (t->step[t->band] - 1) * b->step) *
           (t->band == TAU_FM ? 1000 : 1);
}

static const RadioStation *tau_station(CmuTau *t, double *level)
{
    return radio_air_heard(&t->air, t->band != TAU_FM, tau_khz(t), level);
}

static void tau_report_tuner(CmuTau *t, bool name)
{
    unsigned step = t->step[t->band];
    uint8_t mode = t->storing ? MODE_STORING :
                   t->seeking > 0 ? MODE_SEEK_UP :
                   t->seeking < 0 ? MODE_SEEK_DOWN : MODE_RECEIVING;
    uint8_t d[13] = { name ? 7 : 3, mode, band_code[t->band], step, step >> 8 };

    memcpy(d + 5, t->ps, 8);
    t->send(t->opaque, REP_TUNER, d, name ? 13 : 5);
}

static void tau_report_rds(CmuTau *t)
{
    /* no flag for the programme type before it has been received */
    uint8_t d[16] = { 0x80 | 0x1e | (t->pty >= 0), t->pi >= 0 ? 0x10 : 0 };
    int n = 2;

    if (t->pty >= 0) {
        d[n++] = t->pty;
        d[n++] = 0;                     /* the type that was asked for */
    }
    d[n++] = t->af;
    d[n++] = MAX(t->tp, 0);
    d[n++] = t->reg;
    d[n++] = t->ta;
    if (t->pi >= 0) {
        stw_le_p(d + n, t->pi);
        n += 2;
    }
    t->send(t->opaque, REP_RDS, d, n);
}

static void tau_report_new_text(CmuTau *t, bool available)
{
    uint8_t d[4] = { 0x80 | 0x40, 0x01, available, available };

    t->send(t->opaque, REP_RDS, d, sizeof(d));
}

static void tau_report_text(CmuTau *t)
{
    char text[65];

    snprintf(text, sizeof(text), "%-64s", t->rt);
    for (int i = 0, at = 0; i <= 9; i++) {
        int n = i == 0 ? 5 : i == 9 ? 3 : 7;
        uint8_t d[9] = { 1, i, t->rt[0] != 0 };

        memcpy(d + (i ? 2 : 3), text + at, n);
        t->send(t->opaque, REP_TEXT, d, (i ? 2 : 3) + n);
        at += n;
    }
}

static void tau_report_audio(CmuTau *t)
{
    uint8_t d[6] = { 0x80 | 7, 0x10, t->muted[MUTE_EVENT - 1],
                     t->muted[MUTE_SOFT - 1], t->muted[MUTE_SYSTEM - 1],
                     t->volume };

    t->send(t->opaque, REP_AUDIO, d, sizeof(d));
}

static void tau_report_source(CmuTau *t)
{
    uint8_t d[4] = { 1, t->source, t->interrupt, 0 };

    t->send(t->opaque, REP_SOURCE_NOW, d, sizeof(d));
}

/* a new frequency: nothing is known about the station yet */
static void tau_tuned(CmuTau *t)
{
    bool had_text = t->rt[0];

    t->pi = t->pty = t->tp = -1;
    t->ps_seen = t->rt_seen = 0;
    t->groups = 0;
    memset(t->ps, 0, sizeof(t->ps));
    memset(t->rt, 0, sizeof(t->rt));
    memset(t->rt_new, 0, sizeof(t->rt_new));
    tau_report_tuner(t, true);
    if (had_text) {
        tau_report_new_text(t, false);
    }
}

static void tau_step(CmuTau *t, int by)
{
    unsigned n = band_steps(&t->raster[t->band]);
    int64_t to = (int64_t)t->step[t->band] - 1 + by;

    t->step[t->band] = (to % n + n) % n + 1;
}

/* on a station and not beside it, strong enough to stop at */
static const RadioStation *tau_receivable(CmuTau *t)
{
    double level;
    const RadioStation *s = tau_station(t, &level);
    double half = t->raster[t->band].step * (t->band == TAU_FM ? 500 : 0.5);

    return s && level >= t->seek_level && fabs(s->khz - tau_khz(t)) < half + 1e-6
           ? s : NULL;
}

/*
 * One entry of a list as three messages: head, seven characters of the name,
 * the last character. Both kinds of list are built like this.
 */
static void tau_send_entry(CmuTau *t, uint16_t id, uint8_t a, uint8_t b,
                           unsigned step)
{
    uint8_t first[8] = { 1, 0, a, b }, name[9] = { 1, 1 };
    uint8_t last[5] = { 1, 2 };
    unsigned now = t->step[t->band];
    const RadioStation *s;

    stw_le_p(first + 4, step);
    if (step) {
        t->step[t->band] = step;
        s = tau_receivable(t);
        t->step[t->band] = now;
        if (s && s->pi >= 0 && t->rds) {
            stw_le_p(first + 6, s->pi);
            memcpy(name + 2, s->ps, 7);
            last[2] = s->ps[7];
            last[3] = s->pty;
            last[4] = s->tp;
        }
    }
    t->send(t->opaque, id, first, sizeof(first));
    t->send(t->opaque, id, name, sizeof(name));
    t->send(t->opaque, id, last, sizeof(last));
}

/*
 * The stations of an auto store. The CMU takes ten at most and a step of 0 as
 * the end of the list. In the order of the band [GUESSED].
 */
static void tau_send_stored(CmuTau *t)
{
    uint8_t band = t->band == TAU_FM ? 2 : 1;

    for (int i = 0; i < t->listed; i++) {
        tau_send_entry(t, REP_STORED, band, i + 1, t->list[i]);
    }
    if (t->listed < STORED_MAX) {
        tau_send_entry(t, REP_STORED, band, t->listed + 1, 0);
    }
}

/* one channel of a seek, or the end of it */
static void tau_retune(void *opaque)
{
    CmuTau *t = opaque;
    bool found;

    if (!t->seeking) {
        return;
    }
    tau_step(t, t->seeking);
    found = tau_receivable(t);
    if (t->storing && found && t->listed < STORED_MAX) {
        t->list[t->listed++] = t->step[t->band];
    }
    if (t->step[t->band] != t->seek_from && (t->storing || !found)) {
        timer_mod(t->retune, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + TUNE_MS);
        return;
    }
    t->seeking = 0;
    if (t->storing) {
        t->storing = false;
        tau_send_stored(t);
    }
    tau_tuned(t);
}

static void tau_seek(CmuTau *t, int direction, bool store)
{
    if (t->storing) {                   /* back to where it began */
        t->step[t->band] = t->seek_from;
    }
    t->storing = store;
    t->listed = store ? 0 : t->listed;
    t->seeking = direction;
    t->seek_from = t->step[t->band];
    tau_report_tuner(t, false);
    timer_mod(t->retune, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + TUNE_MS);
}

/* before every request that tunes */
static void tau_stop(CmuTau *t)
{
    if (t->storing) {
        t->step[t->band] = t->seek_from;
        t->storing = false;
        t->listed = 0;
    }
    t->seeking = 0;
}

/* one RDS group of the station that is tuned in */
static void tau_group(void *opaque)
{
    CmuTau *t = opaque;
    double level;
    const RadioStation *s;
    uint16_t b[4];

    timer_mod(t->group, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + GROUP_NS);
    if (!t->rds || t->band != TAU_FM || t->seeking) {
        return;
    }
    s = tau_station(t, &level);
    if (!s || s->pi < 0 || level < RDS_LEVEL) {
        return;
    }
    radio_air_rds_group(s, t->groups++, b);
    if (b[0] != t->pi || (b[1] >> 5 & 31) != t->pty || (b[1] >> 10 & 1) != t->tp) {
        t->pi = b[0];
        t->pty = b[1] >> 5 & 31;
        t->tp = b[1] >> 10 & 1;
        tau_report_rds(t);
    }
    if (b[1] >> 11 == 0) {              /* 0A: name */
        unsigned at = b[1] & 3;

        stw_be_p(t->ps_new + 2 * at, b[3]);
        t->ps_seen |= 1 << at;
        if (t->ps_seen == 15) {
            t->ps_seen = 0;
            if (memcmp(t->ps, t->ps_new, 8)) {
                memcpy(t->ps, t->ps_new, 8);
                tau_report_tuner(t, true);
            }
        }
    } else if (b[1] >> 11 == 4) {       /* 2A: text, up to a return */
        unsigned at = b[1] & 15;
        char *end;

        stw_be_p(t->rt_new + 4 * at, b[2]);
        stw_be_p(t->rt_new + 4 * at + 2, b[3]);
        t->rt_seen |= 1 << at;
        end = memchr(t->rt_new, '\r', 64);
        if (t->rt_seen == 0xffff ||
            (end && t->rt_seen == (2u << (end - t->rt_new) / 4) - 1)) {
            if (end) {
                *end = 0;
            }
            t->rt_seen = 0;
            if (strcmp(t->rt, t->rt_new)) {
                memcpy(t->rt, t->rt_new, sizeof(t->rt));
                tau_report_new_text(t, true);
            }
            memset(t->rt_new, 0, sizeof(t->rt_new));
        }
    }
}

/*
 * All receivable stations of the band. A real tuner needs time for that and
 * reports "in progress" (1) first [GUESSED: here it is done at once].
 */
static void tau_list(CmuTau *t, uint8_t kind)
{
    unsigned now = t->step[t->band];

    t->listed = 0;
    for (unsigned n = band_steps(&t->raster[t->band]), i = 1;
         i <= n && t->listed < TAU_LIST; i++) {
        t->step[t->band] = i;
        if (tau_receivable(t)) {
            t->list[t->listed++] = i;
        }
    }
    t->step[t->band] = now;
    t->send(t->opaque, REP_LIST, (uint8_t[]) { 1, kind, 1, 0 }, 4);
    t->send(t->opaque, REP_LIST, (uint8_t[]) { 1, kind, 2, t->listed }, 4);
}

static void tau_list_entry(CmuTau *t, unsigned n)
{
    if (n && n <= t->listed) {
        tau_send_entry(t, REP_LIST_ENTRY, t->listed, n, t->list[n - 1]);
    }
}

static void tau_source(CmuTau *t, uint8_t on, uint8_t off)
{
    uint8_t d[3] = { 3, on, off };

    t->source = on;
    t->off = off;
    t->send(t->opaque, REP_SOURCE, d, sizeof(d));
    tau_report_source(t);
    tau_stop(t);
    if (on == SOURCE_FM && t->raster[TAU_FM].step > 0) {
        t->band = TAU_FM;
        tau_tuned(t);
    } else if (on == SOURCE_AM && t->band == TAU_FM &&
               t->raster[TAU_AM].step > 0) {
        t->band = TAU_AM;
        tau_tuned(t);
    }
}

static bool tau_direct(CmuTau *t, const uint8_t *v)
{
    unsigned step = lduw_le_p(v);
    TauBandNo band = v[5] == 1 ? TAU_LW : v[5] == 2 ? TAU_AM : t->band;

    /* v + 2: programme code of the wanted station; v[4]: HD subchannel */
    if (!step || step > band_steps(&t->raster[band])) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "tau: step %u is outside of band %d\n", step, band);
        return true;
    }
    tau_stop(t);
    t->band = band;
    t->step[band] = step;
    tau_tuned(t);
    return true;
}

bool cmu_tau_request(CmuTau *t, uint16_t id, const uint8_t *d, int len)
{
    int8_t value = len > 2 ? d[2] : 0;

    if (!t->connected || len < 3 || d[0] != PREFIX) {
        return false;
    }
    switch (id << 8 | d[1]) {
    case REQ_TUNE << 8 | 0x01:          /* steps up */
    case REQ_TUNE << 8 | 0x02:          /* steps down, a negative number */
        tau_stop(t);
        tau_step(t, value);
        tau_tuned(t);
        return true;
    case REQ_TUNE << 8 | 0x03:          /* seek: 2 up, 1 down */
    case REQ_TUNE << 8 | 0x05:          /* "quick seek" */
        if (value == 1 || value == 2) {
            tau_seek(t, value == 2 ? 1 : -1, false);
        } else {
            tau_stop(t);
            tau_tuned(t);
        }
        return true;
    case REQ_CONTROL << 8 | 0x11:       /* auto store: 1 start, else cancel */
        if (value == 1) {
            tau_seek(t, 1, true);
        } else if (t->storing) {
            tau_stop(t);
            tau_tuned(t);
        }
        return true;
    case REQ_LIST << 8 | 0x38:
        if (d[2] < 1 || d[2] > 3) {
            return false;
        }
        tau_stop(t);
        tau_list(t, d[2]);
        return true;
    case REQ_LIST_ENTRY << 8 | 0x3b:
        tau_list_entry(t, d[2]);
        return true;
    case REQ_DIRECT << 8 | 0x09:
        return len >= 8 && tau_direct(t, d + 2);
    case REQ_SOURCE << 8 | 0x68:
        if (len < 4) {
            return false;
        }
        tau_source(t, d[2], d[3]);
        return true;
    case REQ_AUDIO << 8 | 0x24:         /* 2 mute, 1 unmute; which */
        if (len < 4 || !d[3] || d[3] > 3) {
            return false;
        }
        t->muted[d[3] - 1] = d[2] == 2;
        tau_report_audio(t);
        return true;
    case REQ_AUDIO << 8 | 0x25:
        t->volume = MIN(d[2], VOLUME_MAX);
        tau_report_audio(t);
        return true;
    case REQ_AUDIO << 8 | 0x4d:         /* interrupt: 2 and 3 on, 1 off */
        t->interrupt = d[2] != 1;
        tau_report_source(t);
        return true;
    case REQ_RDS << 8 | 0x14:
        t->af = d[2];
        break;
    case REQ_RDS << 8 | 0x15:
        t->reg = d[2];
        break;
    case REQ_RDS << 8 | 0x17:
        t->ta = d[2];
        break;
    case REQ_TEXT << 8 | 0x45:
        tau_report_text(t);
        return true;
    default:
        return false;
    }
    tau_report_rds(t);
    return true;
}

void cmu_tau_report(CmuTau *t)
{
    /* type, destination, XM, connected, rear entertainment, AUX, DAB */
    uint8_t d[8] = { 0x0b, t->type, t->destination, 1 };

    if (!t->connected) {
        return;
    }
    t->send(t->opaque, REP_UNIT, d, 4);
    tau_report_audio(t);
    tau_report_source(t);
    tau_report_tuner(t, true);
    tau_report_rds(t);
    if (t->rt[0]) {
        tau_report_new_text(t, true);
    }
}

void cmu_tau_reset(CmuTau *t)
{
    if (!t->connected) {
        return;
    }
    t->band = TAU_FM;
    t->seeking = t->listed = 0;
    t->storing = false;
    t->source = t->off = t->interrupt = 0;
    t->pi = t->pty = t->tp = -1;
    t->ps_seen = t->rt_seen = 0;
    memset(t->muted, 0, sizeof(t->muted));
    memset(t->ps, 0, sizeof(t->ps));
    memset(t->rt, 0, sizeof(t->rt));
    timer_del(t->retune);
    timer_mod(t->group, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + GROUP_NS);
}

/* a number from 0 to max; without the key the value stays */
static bool key_int(GKeyFile *k, const char *name, int max, int *to,
                    Error **errp)
{
    g_autofree char *v = g_key_file_get_string(k, "tau", name, NULL);
    long n;

    if (!v) {
        return true;
    }
    if (qemu_strtol(g_strstrip(v), NULL, 0, &n) || n < 0 || n > max) {
        error_setg(errp, "unit file: [tau] %s = %s: not a number from 0 to %d",
                   name, v, max);
        return false;
    }
    *to = n;
    return true;
}

/* "lowest; highest; spacing" */
static bool key_band(GKeyFile *k, const char *name, TauBand *b, Error **errp)
{
    gsize n = 0;
    g_autofree double *v = g_key_file_get_double_list(k, "tau", name, &n, NULL);

    if (!v && !g_key_file_has_key(k, "tau", name, NULL)) {
        return true;
    }
    if (n != 3 || !(v[0] > 0 && v[1] > v[0] && v[2] > 0) ||
        !((v[1] - v[0]) / v[2] < 65535)) {
        error_setg(errp, "unit file: [tau] %s: needs lowest; highest; spacing",
                   name);
        return false;
    }
    *b = (TauBand) { v[0], v[1], v[2] };
    return true;
}

bool cmu_tau_init(CmuTau *t, GKeyFile *k, const char *air, TauSend send,
                  void *opaque, Error **errp)
{
    int rds = 1, type = 0, destination = 0, seek_level = 20, volume = 10;

    memset(t, 0, sizeof(*t));
    t->send = send;
    t->opaque = opaque;
    if (k && g_key_file_has_group(k, "tau")) {
        if (!key_band(k, "fm", &t->raster[TAU_FM], errp) ||
            !key_band(k, "am", &t->raster[TAU_AM], errp) ||
            !key_band(k, "lw", &t->raster[TAU_LW], errp) ||
            !key_int(k, "rds", 1, &rds, errp) ||
            !key_int(k, "type", 255, &type, errp) ||
            !key_int(k, "destination", 255, &destination, errp) ||
            !key_int(k, "seek_level", 120, &seek_level, errp) ||
            !key_int(k, "volume", VOLUME_MAX, &volume, errp)) {
            return false;
        }
        if (!t->raster[TAU_FM].step) {
            error_setg(errp, "unit file: [tau] needs an fm band");
            return false;
        }
        t->rds = rds;
        t->type = type;
        t->destination = destination;
        t->seek_level = seek_level;
        t->volume = volume;
        t->connected = true;
        t->air.path = g_strdup(air);
        for (int i = 0; i < TAU_BANDS; i++) {
            t->step[i] = 1;
        }
    }
    t->group = timer_new_ns(QEMU_CLOCK_VIRTUAL, tau_group, t);
    t->retune = timer_new_ms(QEMU_CLOCK_VIRTUAL, tau_retune, t);
    return true;
}
