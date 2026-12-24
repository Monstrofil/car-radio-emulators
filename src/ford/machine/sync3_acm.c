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
#define FRAME_ACTION    0x2f5

/* signals that it receives, by their number in the signal database */
#define SIGNAL          0x01000000
#define SIG_TUNE_FREQ   0xbc
#define SIG_TUNE        0xbd
#define SIG_TUNE_PROG   0xbe            /* HD Radio programme, not used here */
#define SIG_PRIORITY    0xc0
#define SIG_SOURCE      0xc1
#define SIG_REQUESTER   0xc2
#define SIG_OPERATION   0xc3
#define SIG_SEEK        0xee
#define SIG_LIST_FIRST  0xfa
#define SIG_BAND        0xfe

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
    acm->freq[am] = freq;
    acm_send_tuner(acm);
}

static void acm_receive_signal(Sync3Acm *acm, const uint8_t *value)
{
    /* the band is not in the request: it is the current one */
    if (value[SIG_TUNE] == 1) {
        acm_tune(acm, lduw_le_p(value + 0x100));
    }
}

bool sync3_acm_receive(Sync3Acm *acm, const uint8_t *signals, int len)
{
    /* by the low byte of the signal's number; the frequency has 16 bits */
    uint8_t value[0x102] = { 0 };
    bool seen[0x100] = { false };

    if (!acm->present) {
        return false;
    }
    while (len >= 5) {
        uint32_t id = ldl_le_p(signals) - SIGNAL;

        if (id != SIG_SEEK && (id < SIG_TUNE_FREQ || id > SIG_OPERATION) &&
            (id < SIG_LIST_FIRST || id > SIG_BAND)) {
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
        acm_receive_signal(acm, value);
    } else if (seen[SIG_OPERATION]) {
        acm_operation(acm, value[SIG_OPERATION], value[SIG_SOURCE],
                      value[SIG_PRIORITY]);
    } else {
        return false;
    }
    return true;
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
    int n = am ? (int)f - AM_BASE : (int)(f * 1000 + 0.5) - FM_BASE;

    if (end == text || *end || n < 0) {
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
        int step = words == 3 ? g_ascii_strtod(word[2], NULL) *
                                (am ? 1 : 20) + 0.5 : 0;

        if (lo < 0 || hi <= lo || step <= 0) {
            error_setg(errp, "expected: %s LOWEST HIGHEST STEP", key);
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
        for (int i = acm->stations->len - 1; i >= 0; i--) {
            Sync3Station *st = &g_array_index(acm->stations, Sync3Station, i);

            acm->freq[st->am] = st->freq;
        }
        acm_send_tuner(acm);
        acm_send_action(acm, 0);
        acm_respond(acm, OP_INACTIVE, RSP_INACTIVE, SOURCE_NONE, PRIORITY_NONE);
    }
}

void sync3_acm_init(Sync3Acm *acm)
{
    acm->band = BAND_FM1;
    acm->stations = g_array_new(false, false, sizeof(Sync3Station));
}

void sync3_acm_free(Sync3Acm *acm)
{
    g_array_free(acm->stations, true);
}
