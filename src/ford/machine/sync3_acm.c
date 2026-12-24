/*
 * The audio control module (ACM) of a Ford with SYNC 3, as far as the
 * unmodified firmware of the APIM tells what it expects from it.
 *
 * Messages, bits and the meaning of the numbers come from VS_CANShadow (which
 * packs and unpacks the signals), AudioModeResrcServer (which negotiates who
 * may use the loudspeakers) and HMI_AL (which shows the radio). What an ACM
 * does between a request and its status is our choice; it is marked below.
 * The stations are invented and come from the car's file.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "sync3_acm.h"

/* frames that it sends */
#define FRAME_RESPONSE  0x1e6
#define FRAME_PS_NAME   0x1e9
#define FRAME_TUNER     0x2d5
#define FRAME_ANNOUNCE  0x2d6
#define FRAME_VOLUME    0x2d8
#define FRAME_SOUND     0x2d9
#define FRAME_PRESET    0x2dc
#define FRAME_ACTION    0x2f5

/* signals that it receives, by their number in the signal database */
#define SIGNAL          0x01000000
#define SIG_REGIONAL    0xb0            /* 1 off, 2 on; so is its status */
#define SIG_TA          0xb5            /* 3 off, 2 on; status 0 off, 1 on */
#define SIG_NEWS        0xb9            /* 2 off, 1 on; status 0 off, 1 on */
#define SIG_STORE       0xb3            /* preset to store in, or 0 */
#define SIG_TUNE_FREQ   0xbc
#define SIG_TUNE        0xbd
#define SIG_TUNE_PROG   0xbe            /* HD Radio programme, not used here */
#define SIG_MID         0xbf            /* sound: 7 is the middle, 15 none */
#define SIG_PRIORITY    0xc0
#define SIG_SOURCE      0xc1
#define SIG_REQUESTER   0xc2
#define SIG_OPERATION   0xc3
#define SIG_FADE        0xcc
#define SIG_BALANCE     0xcd
#define SIG_TREBLE      0xce
#define SIG_BASS        0xcf
#define SIG_SEEK        0xee
/* five signals of one request: what, preset, page, band, preset again */
#define SIG_LIST_FIRST  0xfa
#define SIG_LIST        0xfb
#define SIG_PRESET      0xfc
#define SIG_BAND        0xfe
#define SOUND_NONE      15
#define SOUND_MIDDLE    7
#define PRESET_NONE     0x1f

/* SIG_LIST; with 0 the request is for a band. 6 asks for a list of presets,
 * which would be sent with another protocol (not done, see acm.md) */
#define LIST_RECALL     1
/* SIG_SEEK. 6 and 7 are the buttons held down, 12 is "Autoset" */
enum { SEEK_STOP = 1, SEEK_UP, SEEK_DOWN };

/* ACU_AROperationType */
enum { OP_INACTIVE, OP_REQUEST, OP_RELEASE, OP_RELEASE_ALL, OP_GET, OP_GET_ALL };
/* ACU_ARResponse */
enum { RSP_INACTIVE, RSP_ACCEPTED, RSP_NO_CONTROL, RSP_DENIED, RSP_UPDATE };
/* ACU_RUResRequestStatus */
enum { RES_NONE, RES_DEALLOCATED, RES_ALLOCATED, RES_STACKED, RES_GRANTED };

#define SOURCE_RADIO    0               /* e_AmfmRadio */
#define SOURCE_NONE     12              /* e_NotReqSrcType */
#define PRIORITY_RADIO  7               /* e_Radio */
#define PRIORITY_NONE   14              /* e_NotReqPriority */

/* ACU_CurrentRadioBand */
enum { BAND_FM1 = 1, BAND_FM2, BAND_FM3, BAND_AM1, BAND_AM2 };

#define FM_BASE         76000           /* kHz; steps of 50 kHz */
#define AM_BASE         153             /* kHz; steps of 1 kHz */

static bool acm_is_am(Sync3Acm *acm)
{
    return acm->band >= BAND_AM1;
}

/* ---- status ---- */

static void acm_send_tuner(Sync3Acm *acm)
{
    bool am = acm_is_am(acm);
    uint16_t freq = acm->freq[am];
    uint8_t tuner[8] = { acm->band, 0, 0, 0, freq >> 8, freq };
    uint8_t name[8] = { 0 };

    for (int i = 0; acm->rds && i < acm->stations->len; i++) {
        Sync3Station *st = &g_array_index(acm->stations, Sync3Station, i);

        if (st->am == am && st->freq == freq && !am) {
            tuner[0] |= st->pty << 3;
            stw_be_p(tuner + 2, st->pi);
            memcpy(name, st->name, 8);
        }
    }
    acm->send(acm->opaque, FRAME_TUNER, tuner);
    acm->send(acm->opaque, FRAME_PS_NAME, name);
}

static void acm_send_action(Sync3Acm *acm, uint8_t seek)
{
    uint8_t action[8] = { acm->band << 4, seek << 3 };

    acm->send(acm->opaque, FRAME_ACTION, action);
}

static void acm_send_preset(Sync3Acm *acm, uint8_t stored)
{
    uint8_t data[8] = { acm->current_preset, stored, 0, PRESET_NONE };

    acm->send(acm->opaque, FRAME_PRESET, data);
}

static void acm_send_sound(Sync3Acm *acm)
{
    /* the volume is that of the knob, which is not modelled: our choice */
    uint8_t volume[8] = { 0, 10 << 3, acm->mid };
    uint8_t sound[8] = {
        0, acm->bass << 4 | acm->treble, acm->balance << 4 | acm->fade, 0,
        (acm->regional ? 2 : 1) << 1,
    };

    acm->send(acm->opaque, FRAME_VOLUME, volume);
    acm->send(acm->opaque, FRAME_SOUND, sound);
}

/* announcements that may interrupt; no station of ours sends any */
static void acm_send_announce(Sync3Acm *acm)
{
    uint8_t data[8] = { [6] = acm->news << 6 | acm->ta << 4 };

    acm->send(acm->opaque, FRAME_ANNOUNCE, data);
}

static void acm_respond(Sync3Acm *acm, int operation, int response,
                        int source, int priority)
{
    uint8_t data[8] = {
        response << 5 | operation << 2, source, priority << 4 | RES_NONE << 1,
        SOURCE_NONE << 4 | PRIORITY_NONE,
    };

    acm->send(acm->opaque, FRAME_RESPONSE, data);
}

static void acm_update(Sync3Acm *acm, int status, int source, int priority)
{
    uint8_t data[8] = {
        RSP_UPDATE << 5 | OP_INACTIVE << 2, SOURCE_NONE,
        PRIORITY_NONE << 4 | status << 1, source << 4 | priority,
    };

    acm->send(acm->opaque, FRAME_RESPONSE, data);
}

static void acm_update_top(Sync3Acm *acm)
{
    if (acm->stacked) {
        acm_update(acm, RES_GRANTED, acm->stack[0].source,
                   acm->stack[0].priority);
    } else {
        acm_update(acm, RES_NONE, SOURCE_NONE, PRIORITY_NONE);
    }
}

/* ---- who may use the loudspeakers ---- */

static void acm_remove(Sync3Acm *acm, int i)
{
    acm->stacked--;
    memmove(acm->stack + i, acm->stack + i + 1,
            (acm->stacked - i) * sizeof(acm->stack[0]));
}

/*
 * Our choice: a source with a priority from the radio's on is entertainment
 * and replaces the one before; the others (telephone, voice, traffic news)
 * only interrupt it. The firmware speaks of "stacked" and "granted" sources
 * and expects the radio back after a release.
 */
static void acm_request(Sync3Acm *acm, uint8_t source, uint8_t priority)
{
    int i;

    for (i = acm->stacked - 1; i >= 0; i--) {
        if (acm->stack[i].source == source ||
            (acm->stack[i].priority >= PRIORITY_RADIO &&
             priority >= PRIORITY_RADIO)) {
            acm_remove(acm, i);
        }
    }
    if (acm->stacked == ACM_STACK) {
        acm_respond(acm, OP_REQUEST, RSP_DENIED, source, priority);
        return;
    }
    for (i = 0; i < acm->stacked && acm->stack[i].priority <= priority; i++) {
        /* more urgent */
    }
    memmove(acm->stack + i + 1, acm->stack + i,
            (acm->stacked - i) * sizeof(acm->stack[0]));
    acm->stack[i].source = source;
    acm->stack[i].priority = priority;
    acm->stacked++;
    acm_respond(acm, OP_REQUEST, RSP_ACCEPTED, source, priority);
    acm_update(acm, i ? RES_STACKED : RES_GRANTED, source, priority);
}

static void acm_release(Sync3Acm *acm, uint8_t source, uint8_t priority)
{
    acm_respond(acm, OP_RELEASE, RSP_ACCEPTED, source, priority);
    for (int i = acm->stacked - 1; i >= 0; i--) {
        if (acm->stack[i].source == source) {
            acm_remove(acm, i);
        }
    }
    acm_update(acm, RES_DEALLOCATED, source, priority);
    if (acm->stacked) {
        acm_update_top(acm);
    }
}

static void acm_operation(Sync3Acm *acm, uint8_t operation, uint8_t source,
                          uint8_t priority)
{
    /* the APIM sets the signals back to inactive after each request */
    if (operation == acm->request) {
        return;
    }
    acm->request = operation;
    switch (operation) {
    case OP_REQUEST:
        acm_request(acm, source, priority);
        break;
    case OP_RELEASE:
        acm_release(acm, source, priority);
        break;
    case OP_RELEASE_ALL:
        acm->stacked = 0;
        acm_respond(acm, operation, RSP_ACCEPTED, source, priority);
        break;
    case OP_GET:
    case OP_GET_ALL:
        acm_update_top(acm);
        break;
    }
}

/* ---- tuner ---- */

static void acm_tune(Sync3Acm *acm, uint16_t freq)
{
    bool am = acm_is_am(acm);

    if (freq < (am ? acm->am_min : acm->fm_min) ||
        freq > (am ? acm->am_max : acm->fm_max)) {
        qemu_log_mask(LOG_UNIMP, "acm: %s channel %d is outside of the band\n",
                      am ? "AM" : "FM", freq);
        return;
    }
    if ((freq - (am ? acm->am_min : acm->fm_min)) %
        (am ? acm->am_step : acm->fm_step)) {
        /* our choice: it is tuned to all the same */
        qemu_log_mask(LOG_UNIMP, "acm: %s channel %d is off the raster of this "
                      "ACM; what a real one does then is not known\n",
                      am ? "AM" : "FM", freq);
    }
    acm->freq[am] = freq;
    acm->current_preset = PRESET_NONE;
    for (int i = 1; i < ACM_PRESETS; i++) {
        if (acm->preset[acm->band][i] == freq + 1) {
            acm->current_preset = i;
            break;
        }
    }
    acm_send_tuner(acm);
    acm_send_preset(acm, PRESET_NONE);
}

/* The next station that there is; round the end of the band */
static void acm_seek(Sync3Acm *acm, bool up)
{
    bool am = acm_is_am(acm);
    int first = -1, next = -1, freq = acm->freq[am];

    for (int k = 0; k < acm->stations->len; k++) {
        int i = up ? k : acm->stations->len - 1 - k;
        Sync3Station *st = &g_array_index(acm->stations, Sync3Station, i);

        if (st->am != am) {
            continue;
        }
        first = first < 0 ? st->freq : first;
        if (next < 0 && (up ? st->freq > freq : st->freq < freq)) {
            next = st->freq;
        }
    }
    if (first >= 0) {
        acm_tune(acm, next < 0 ? first : next);
    }
}

/* What the source page asks for is numbered otherwise than the status */
static void acm_set_band(Sync3Acm *acm, uint8_t request)
{
    static const uint8_t band[] = {
        [1] = BAND_FM1, [2] = BAND_FM2, [4] = BAND_FM3,
        [5] = BAND_AM1, [6] = BAND_AM2,
    };

    if (request >= ARRAY_SIZE(band) || !band[request]) {
        qemu_log_mask(LOG_UNIMP, "acm: no band %d\n", request);
        return;
    }
    acm->band = band[request];
    acm_tune(acm, acm->freq[acm_is_am(acm)]);
    acm_send_action(acm, 0);
}

static void acm_preset(Sync3Acm *acm, uint8_t what, uint8_t preset)
{
    if (what != LIST_RECALL || !preset || preset >= ACM_PRESETS) {
        qemu_log_mask(LOG_UNIMP, "acm: preset request %d, %d is not done\n",
                      what, preset);
    } else if (acm->preset[acm->band][preset]) {
        acm_tune(acm, acm->preset[acm->band][preset] - 1);
    }
}

static void acm_store(Sync3Acm *acm, uint8_t preset)
{
    if (preset && preset < ACM_PRESETS) {
        acm->preset[acm->band][preset] = acm->freq[acm_is_am(acm)] + 1;
        acm->current_preset = preset;
        acm_send_preset(acm, preset);
    } else {
        acm_send_preset(acm, PRESET_NONE);
    }
}

/* The APIM sets each signal back to "none" after the request. */
static bool acm_receive_signal(Sync3Acm *acm, uint8_t id, const uint8_t *value)
{
    uint8_t v = value[id];
    uint8_t *sound = id == SIG_MID ? &acm->mid : id == SIG_FADE ? &acm->fade :
                     id == SIG_BALANCE ? &acm->balance :
                     id == SIG_TREBLE ? &acm->treble : &acm->bass;

    switch (id) {
    case SIG_TUNE:
        /* the band is not in the request: it is the current one */
        if (v == 1) {
            acm_tune(acm, lduw_le_p(value + 0x100));
        }
        return true;
    case SIG_REGIONAL:
        if (v) {
            acm->regional = v == 2;
            acm_send_sound(acm);
        }
        return true;
    case SIG_TA:
    case SIG_NEWS:
        if (v) {
            *(id == SIG_TA ? &acm->ta : &acm->news) = v == (id == SIG_TA ? 2 : 1);
            acm_send_announce(acm);
        }
        return true;
    case SIG_STORE:
        acm_store(acm, v);
        return true;
    case SIG_SEEK:
        if (v == SEEK_UP || v == SEEK_DOWN) {
            acm_seek(acm, v == SEEK_UP);
        } else if (v > SEEK_DOWN) {
            qemu_log_mask(LOG_UNIMP, "acm: seek mode %d is not done\n", v);
        }
        return true;
    case SIG_LIST:
        if (v) {
            acm_preset(acm, v, value[SIG_PRESET]);
        } else if (value[SIG_BAND]) {
            acm_set_band(acm, value[SIG_BAND]);
        }
        return true;
    case SIG_OPERATION:
        acm_operation(acm, v, value[SIG_SOURCE], value[SIG_PRIORITY]);
        return true;
    case SIG_MID:
    case SIG_FADE:
    case SIG_BALANCE:
    case SIG_TREBLE:
    case SIG_BASS:
        if (v < SOUND_NONE) {
            *sound = v;
            acm_send_sound(acm);
        }
        return true;
    }
    return false;
}

static bool acm_knows(uint32_t id)
{
    return id == SIG_REGIONAL || id == SIG_TA || id == SIG_NEWS ||
           id == SIG_STORE || id == SIG_SEEK ||
           (id >= SIG_TUNE_FREQ && id <= SIG_OPERATION) ||
           (id >= SIG_FADE && id <= SIG_BASS) ||
           (id >= SIG_LIST_FIRST && id <= SIG_BAND);
}

bool sync3_acm_receive(Sync3Acm *acm, const uint8_t *signals, int len)
{
    /* by the low byte of the signal's number; the frequency has 16 bits */
    uint8_t value[0x102] = { 0 };
    bool seen[0x100] = { false }, known = false;

    if (!acm->present) {
        return false;
    }
    while (len >= 5) {
        uint32_t id = ldl_le_p(signals) - SIGNAL;

        if (!acm_knows(id)) {
            return false;
        }
        seen[id] = true;
        value[id] = signals[4];
        signals += 5;
        len -= 5;
        if (id == SIG_TUNE_FREQ && len) {
            value[0x100] = signals[-1];
            value[0x101] = *signals++;
            len--;
        }
    }
    if (seen[SIG_TUNE]) {
        /* comes with source and requester, but is no request for them */
        return acm_receive_signal(acm, SIG_TUNE, value);
    }
    for (int id = 0; id < ARRAY_SIZE(seen); id++) {
        known |= seen[id] && acm_receive_signal(acm, id, value);
    }
    return known;
}

/* ---- configuration ---- */

static int acm_station_order(gconstpointer a, gconstpointer b)
{
    const Sync3Station *x = a, *y = b;

    return x->am != y->am ? x->am - y->am : x->freq - y->freq;
}

/* "98.1" MHz or "1010" kHz to the number on the bus; -1 on error */
static int acm_channel(bool am, const char *text)
{
    char *end;
    double f = g_ascii_strtod(text, &end);
    int n;

    if (end == text || *end || !(f >= 0 && f < 10000)) {
        return -1;
    }
    n = am ? (int)f - AM_BASE : (int)(f * 1000 + 0.5) - FM_BASE;
    if (n < 0) {
        return -1;
    }
    n = am ? n : n / 50;
    return n < 0x800 ? n : -1;
}

bool sync3_acm_config(Sync3Acm *acm, const char *key, const char *value,
                      Error **errp)
{
    g_auto(GStrv) word = g_strsplit_set(value, " \t", 5);
    int words = g_strv_length(word);

    if (!strcmp(key, "acm-rds")) {
        acm->rds = !strcmp(value, "1");
        return true;
    }
    if (!strcmp(key, "acm-fm") || !strcmp(key, "acm-am")) {
        bool am = key[4] == 'a';
        uint16_t *range = am ? &acm->am_min : &acm->fm_min;
        int lo = words == 3 ? acm_channel(am, word[0]) : -1;
        int hi = words == 3 ? acm_channel(am, word[1]) : -1;
        double width = words == 3 ? g_ascii_strtod(word[2], NULL) : 0;
        int step = width > 0 && width < 1000 ? width * (am ? 1 : 20) + 0.5 : 0;

        if (lo < 0 || hi <= lo || step <= 0 || (hi - lo) % step) {
            error_setg(errp, "expected: %s LOWEST HIGHEST STEP, with a whole "
                       "number of steps", key);
            return true;
        }
        range[0] = lo;
        range[1] = hi;
        range[2] = step;
        acm->freq[am] = lo;
        acm->present = true;
        return true;
    }
    if (!strcmp(key, "station")) {
        Sync3Station st = { .am = words && !strcmp(word[0], "am") };
        int freq = words >= 2 ? acm_channel(st.am, word[1]) : -1;
        unsigned pi = 0, pty = 0;

        if (freq < 0 || (words > 2 && qemu_strtoui(word[2], NULL, 0, &pi)) ||
            (words > 3 && qemu_strtoui(word[3], NULL, 0, &pty)) ||
            pi > 0xffff || pty > 31) {
            error_setg(errp, "expected: station fm|am FREQUENCY [PI PTY NAME]");
            return true;
        }
        st.freq = freq;
        st.pi = pi;
        st.pty = pty;
        memset(st.name, ' ', 8);
        if (words > 4) {
            memcpy(st.name, word[4], MIN(strlen(word[4]), 8));
        }
        g_array_append_val(acm->stations, st);
        g_array_sort(acm->stations, acm_station_order);
        return true;
    }
    return false;
}

void sync3_acm_start(Sync3Acm *acm)
{
    if (acm->present) {
        acm->request = OP_INACTIVE;
        acm->stacked = 0;
        /* the first station to begin with; then it stays where it is */
        for (int i = acm->stations->len - 1; i >= 0 && !acm->tuned; i--) {
            Sync3Station *st = &g_array_index(acm->stations, Sync3Station, i);

            acm->freq[st->am] = st->freq;
        }
        acm->tuned = true;
        acm_send_tuner(acm);
        acm_send_action(acm, 0);
        acm_send_preset(acm, PRESET_NONE);
        acm_send_sound(acm);
        acm_send_announce(acm);
        acm_respond(acm, OP_INACTIVE, RSP_INACTIVE, SOURCE_NONE, PRIORITY_NONE);
    }
}

void sync3_acm_init(Sync3Acm *acm)
{
    acm->band = BAND_FM1;
    acm->current_preset = PRESET_NONE;
    acm->treble = acm->mid = acm->bass = SOUND_MIDDLE;
    acm->fade = acm->balance = SOUND_MIDDLE;
    acm->stations = g_array_new(false, false, sizeof(Sync3Station));
}

void sync3_acm_free(Sync3Acm *acm)
{
    g_array_free(acm->stations, true);
}
