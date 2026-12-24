/*
 * The vehicle microcontroller (VMCU) of the SYNC 3 board, as the SoC sees it
 * on UART1. The VMCU owns the CAN buses, the ignition and wake inputs and the
 * SoC's power supply; the SoC asks it over this link why it was started and
 * which power state it shall take.
 *
 * Neither its firmware nor a document about it is available. The protocol
 * comes from the other end, SS_SCM_IPC and SS_PowerManager of the unmodified
 * firmware:
 *
 *   wire       00, COBS code, 00. Besides the usual codes 01..cf (n-1 bytes
 *              and a zero) and d0 (cf bytes), d3..df are 3..15 zeros and
 *              e0..fe are 0..30 bytes and two zeros. A 16 bit sum of the bytes
 *              follows the message, low byte first. An urgent message may cut
 *              a long one between two codes; the rest follows later and
 *              starts with d1.
 *   transport  byte 0: channel << 2 | kind; kind 0 data to be acknowledged,
 *              1 data, 2 acknowledge. byte 1: sequence number << 1; in an
 *              acknowledge the next one expected, bit 0 set if it only
 *              reports the receive window, which is in bytes 2-3.
 *   link       channel 0: byte 2 1 setup, 81 response, 2 complete, 3 and 83
 *              tear down; byte 3 identifier. Setup: bytes 4-5 tie breaker (the
 *              SoC sends 1 and gives way to 0), 6-9 signature of the
 *              configuration.
 *   messages   byte 2 function, answers have bit 7 set; byte 3 transaction.
 *
 * What the model says about the car (its configuration and what its ECUs send)
 * comes from a file, see sync3_vehicle.c; without one it is a car with the
 * ignition on, no configuration and nothing on its CAN buses. Requests whose
 * answer is not known are logged and stay unanswered.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/fifo8.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "system/rtc.h"
#include "system/runstate.h"
#include "omap5.h"
#include "sync3_vehicle.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sync3VmcuState, SYNC3_VMCU)

#define MESSAGE_MAX     0x100e
#define WIRE_MAX        (MESSAGE_MAX + 2 + MESSAGE_MAX / 0xcf + 4)

#define CODE_RESUME     0xd1

enum { KIND_DATA, KIND_PLAIN, KIND_ACK };

/* channels */
#define CH_LINK         0x00
#define CH_WATCHDOG     0x04
#define CH_POWER        0x08
#define CH_CAN_SIGNALS  0x1c
#define CH_IBD          0x26            /* vehicle and configuration data */

/* CH_LINK */
#define LINK_SETUP      0x01
#define LINK_COMPLETE   0x02
#define LINK_TEARDOWN   0x03
#define ANSWER          0x80

/* CH_POWER */
#define PM_GET_STATE            0x01
#define PM_SET_STATE            0x02
#define PM_GET_WAKE_SOURCE      0x03
#define PM_GET_ACTIVITY_TIMER   0x04
#define PM_GET_REBOOT_SOURCE    0x05
#define PM_ACTIVITY             0x06
#define PM_ACTIVITY_PHONE       0x07
#define PM_SET_RTC              0x09
#define PM_RTC_TIMER            0x0a    /* from the VMCU */
#define PM_SET_GPS_STATUS       0x0b
#define PM_ACTIVITY_LBI         0x0c
#define PM_SET_NM_STATUS        0x42

/* power states, as SS_PowerManager names or uses them */
#define STATE_INFOTAINMENT      0       /* ignition on */
#define STATE_SUSPEND           6
#define STATE_OFF               7
#define STATE_REBOOT            8

/*
 * SS_PowerManager tests the reboot source only for 0x40, "power"; which number
 * a VMCU gives for a reboot that the SoC asked for is not known, 0 is ours.
 */
#define REBOOT_SOURCE_POWER     0x40
#define REBOOT_SOURCE_OTHER     0
#define START_NORMAL            0       /* 0x10 is "battery connected" */
#define START_REBOOT            1
#define WAKE_SOURCE_IGNITION    0x20

/* CH_CAN_SIGNALS */
#define CAN_SEND_SIGNALS        0x02
#define CAN_RECEIVE_SIGNALS     0x04    /* what is the last value? */
#define CAN_SET_FILTER          0x05
#define FILTER_ALWAYS           0
#define FILTER_NEVER            1
#define FILTER_NEW_IS_DIFFERENT 5
#define CAN_REGISTER            0x06
#define WHEN_MISSING            0x14    /* tell if the frame stays away */
#define CAN_INDICATE            0x0a    /* from the VMCU: a new value */
#define CAN_GET_CAPABILITIES    0x0b
#define CAN_MISSING             0x88    /* status of an indication */
/* Chosen by us; the firmware does not tell how long a VMCU waits. */
#define CAN_MISSING_MS          3000

/* the signal database of this firmware; it logs an error if ours differs */
#define CAN_DATABASE            0x031b

/* CH_IBD: get and set objects, named by a major and a minor number */
#define IBD_GET                 0x02
#define IBD_SET                 0x03
#define IBD_NOT_SUPPORTED       9
#define IBD_VALUE_MAX           64      /* our longest one */
#define OID_VMCU_VERSION        210     /* minor 0 */

/* BodyInformation_3: byte 0 bits 7..4 are the ignition status */
#define FRAME_IGNITION          0x018003b3
#define IGNITION_OFF            0x1
#define IGNITION_RUN            0x4

struct Sync3VmcuState {
    Chardev parent_obj;
    Fifo8 out;                          /* bytes on their way to the SoC */
    uint8_t in[WIRE_MAX];
    int in_len;                         /* -1: skip to the next frame */
    uint8_t cut[WIRE_MAX];              /* first part of an interrupted one */
    int cut_len;
    bool up, told_state, ignition;
    bool rebooted;                      /* the SoC asked for its last start */
    uint8_t setup_id, transaction;
    uint16_t indication;
    uint8_t send_seq[64], expect_seq[64];
    QEMUTimer window_timer, rtc_timer, missing_timer;
    int64_t rtc_offset;                 /* of the VMCU's clock to -rtc, in s */
    Sync3Vehicle vehicle;
    GHashTable *registered;             /* signal groups to tell the SoC about */
    GHashTable *missing;                /* ... and to tell if they stay away */
};

/*
 * How many signal groups the SoC may ask about; the firmware asks about some
 * hundred.
 */
#define GROUPS_MAX 4096

/*
 * Our receive windows, from the firmware's table of channels (SS_SCM_IPC,
 * 0x125314). The SoC reports its own every 500 ms; so do we.
 */
#define WINDOW_PERIOD_MS 500
static const struct {
    uint8_t channel;
    uint16_t window;
} vmcu_channels[] = {
    { 0x04, 256 }, { 0x08, 1024 }, { 0x18, 1024 }, { 0x1c, 2048 },
    { 0x21, 16384 }, { 0x22, 16384 }, { 0x26, 16384 }, { 0x3f, 16384 },
};

static void vmcu_log(const char *what, const uint8_t *data, int len)
{
    g_autofree char *hex = g_malloc(3 * 48 + 4);
    char *p = hex;

    *p = 0;
    for (int i = 0; i < MIN(len, 48); i++) {
        p += sprintf(p, " %02x", data[i]);
    }
    if (len > 48) {
        strcpy(p, " ..");
    }
    qemu_log_mask(LOG_UNIMP, "vmcu: %s%s\n", what, hex);
}

static void vmcu_flush(Sync3VmcuState *s)
{
    int room = qemu_chr_be_can_write(CHARDEV(s));

    while (room > 0 && !fifo8_is_empty(&s->out)) {
        uint32_t n;
        const uint8_t *p = fifo8_pop_bufptr(
            &s->out, MIN(room, fifo8_num_used(&s->out)), &n);

        qemu_chr_be_write(CHARDEV(s), (uint8_t *)p, n);
        room = qemu_chr_be_can_write(CHARDEV(s));
    }
}

static void vmcu_send_frame(Sync3VmcuState *s, const uint8_t *msg, int len)
{
    uint8_t data[MESSAGE_MAX + 3], wire[WIRE_MAX + 2];
    int code = 1, n = 2;
    uint16_t sum = 0;

    assert(len <= MESSAGE_MAX);
    memcpy(data, msg, len);
    for (int i = 0; i < len; i++) {
        sum += msg[i];
    }
    data[len++] = sum;
    data[len++] = sum >> 8;
    data[len++] = 0;                    /* implied by the last code */

    wire[0] = 0;
    for (int i = 0; i < len; i++) {
        if (data[i]) {
            wire[n++] = data[i];
            if (n - code < 0xd0) {
                continue;
            }
            wire[code] = 0xd0;
        } else {
            wire[code] = n - code;
        }
        code = n++;
    }
    n = code;
    wire[n++] = 0;

    if (fifo8_num_free(&s->out) < n) {
        OMAP5_LIMIT("%u bytes wait in the microcontroller, others are lost",
                    fifo8_num_used(&s->out));
        return;
    }
    fifo8_push_all(&s->out, wire, n);
    vmcu_flush(s);
}

static void vmcu_send(Sync3VmcuState *s, int channel, uint8_t function,
                      const uint8_t *body, int len)
{
    uint8_t msg[MESSAGE_MAX] = {
        channel << 2 | KIND_DATA, s->send_seq[channel] << 1, function,
    };

    if (!s->up) {
        return;
    }
    assert(len <= MESSAGE_MAX - 3);
    s->send_seq[channel] = (s->send_seq[channel] + 1) & 0x7f;
    memcpy(msg + 3, body, len);
    vmcu_send_frame(s, msg, len + 3);
}

static void vmcu_send_ack(Sync3VmcuState *s, int channel, bool window_only)
{
    uint16_t window = 0x1000;
    uint8_t msg[4];

    for (int i = 0; i < ARRAY_SIZE(vmcu_channels); i++) {
        if (vmcu_channels[i].channel == channel) {
            window = vmcu_channels[i].window;
        }
    }
    msg[0] = channel << 2 | KIND_ACK;
    msg[1] = s->expect_seq[channel] << 1 | window_only;
    stw_le_p(msg + 2, window);
    vmcu_send_frame(s, msg, sizeof(msg));
}

static void vmcu_send_windows(void *opaque)
{
    Sync3VmcuState *s = opaque;

    if (s->up) {
        for (int i = 0; i < ARRAY_SIZE(vmcu_channels); i++) {
            vmcu_send_ack(s, vmcu_channels[i].channel, true);
        }
        timer_mod(&s->window_timer, WINDOW_PERIOD_MS +
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    }
}

static void vmcu_set_state(Sync3VmcuState *s)
{
    uint8_t body[] = {
        ++s->transaction,
        0,                              /* power level: only logged */
        s->ignition ? STATE_INFOTAINMENT : STATE_SUSPEND,
        0,
        0,                              /* no load shed, voltage in range */
    };

    s->told_state = true;
    vmcu_send(s, CH_POWER, PM_SET_STATE, body, sizeof(body));
}

/*
 * The battery-backed clock is the VMCU's: it reports UTC in seconds. That it
 * does so every second follows from the receiver, VS_Clock, which has no clock
 * of its own and logs only the reports with second 0.
 */
static void vmcu_send_rtc(void *opaque)
{
    Sync3VmcuState *s = opaque;
    uint8_t body[5] = { 0 };

    if (s->up && s->told_state) {
        struct tm tm;

        qemu_get_timedate(&tm, s->rtc_offset);
        body[0] = ++s->transaction;
        stl_le_p(body + 1, mktimegm(&tm));
        vmcu_send(s, CH_POWER, PM_RTC_TIMER, body, sizeof(body));
    }
    timer_mod(&s->rtc_timer, 1000 + qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
}

/* ---- messages ---- */

static void vmcu_link(Sync3VmcuState *s, const uint8_t *msg, int len)
{
    uint8_t answer[14] = { CH_LINK << 2 | KIND_PLAIN, 0, 0, msg[3] };

    switch (msg[2]) {
    case LINK_SETUP:
        if (len < 10) {
            return;
        }
        /*
         * The SoC asks every 21 ms. Ask back with the lower tie breaker; it
         * answers and waits for us to complete the setup. The signature is
         * the one of its board type, which we take from its request.
         */
        s->up = s->told_state = false;
        g_hash_table_remove_all(s->registered);
        g_hash_table_remove_all(s->missing);
        memset(s->send_seq, 0, sizeof(s->send_seq));
        memset(s->expect_seq, 0, sizeof(s->expect_seq));
        answer[2] = LINK_SETUP;
        answer[3] = ++s->setup_id;
        memcpy(answer + 6, msg + 6, 4);
        vmcu_send_frame(s, answer, 14);
        break;
    case LINK_SETUP | ANSWER:
        if (s->up || msg[3] != s->setup_id) {
            return;
        }
        answer[2] = LINK_COMPLETE;
        vmcu_send_frame(s, answer, 10);
        s->up = true;
        sync3_acm_start(&s->vehicle.acm);
        /* the SoC resets its channels when it sees the link up */
        timer_mod(&s->window_timer, 20 + qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
        break;
    case LINK_TEARDOWN:
        s->up = false;
        answer[2] = LINK_TEARDOWN | ANSWER;
        vmcu_send_frame(s, answer, 4);
        break;
    }
}

static void vmcu_power(Sync3VmcuState *s, const uint8_t *msg, int len)
{
    uint8_t tid = len > 3 ? msg[3] : 0;

    switch (msg[2]) {
    case PM_SET_STATE | ANSWER:
        /* with transaction 0: the power manager is ready for its first state */
        if (!s->told_state) {
            vmcu_set_state(s);
        }
        return;
    case PM_GET_STATE: {
        uint8_t body[] = { tid, 0, 0, STATE_INFOTAINMENT, 0, 0 };

        body[3] = s->ignition ? STATE_INFOTAINMENT : STATE_SUSPEND;
        vmcu_send(s, CH_POWER, PM_GET_STATE | ANSWER, body, sizeof(body));
        return;
    }
    case PM_GET_REBOOT_SOURCE: {
        uint8_t body[] = {
            tid, 0, 0, 0,
            s->rebooted ? REBOOT_SOURCE_OTHER : REBOOT_SOURCE_POWER,
        };

        vmcu_send(s, CH_POWER, PM_GET_REBOOT_SOURCE | ANSWER, body,
                  sizeof(body));
        return;
    }
    case PM_GET_WAKE_SOURCE: {
        uint8_t body[] = {
            tid, 0, s->rebooted ? START_REBOOT : START_NORMAL,
            WAKE_SOURCE_IGNITION, 0,
        };

        vmcu_send(s, CH_POWER, PM_GET_WAKE_SOURCE | ANSWER, body,
                  sizeof(body));
        return;
    }
    case PM_SET_STATE: {
        uint8_t body[] = { tid, 0, 0 };
        uint8_t state = len > 5 ? msg[5] : 0xff;

        vmcu_log("power state request", msg + 3, len - 3);
        vmcu_send(s, CH_POWER, PM_SET_STATE | ANSWER, body, sizeof(body));
        /* the VMCU switches the SoC's supply: a reboot is a cold start too */
        if (state == STATE_OFF) {
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        } else if (state == STATE_REBOOT) {
            sync3_reboot(OMAP5_RESET_COLD);
        }
        return;
    }
    case PM_SET_RTC:
        if (len >= 8) {
            struct tm tm;

            qemu_get_timedate(&tm, 0);
            s->rtc_offset = (int64_t)(uint32_t)ldl_le_p(msg + 4) -
                            mktimegm(&tm);
        }
        /* fall through */
    case PM_SET_GPS_STATUS:
    case PM_SET_NM_STATUS: {
        uint8_t body[] = { tid, 0 };

        vmcu_send(s, CH_POWER, msg[2] | ANSWER, body, sizeof(body));
        return;
    }
    case PM_ACTIVITY:
    case PM_ACTIVITY_PHONE:
    case PM_ACTIVITY_LBI:
        return;                         /* no answer is expected */
    }
    vmcu_log("unknown power message", msg, len);
}

/*
 * Signal arrays: status, transaction (16 bits), count (16 bits), then for each
 * a number (32 bits) and its value. What the SoC receives are whole CAN frames
 * of 8 bytes, the last byte first (VS_CANShadow turns them round); what it
 * sends are single signals of a length that only the signal database knows.
 */
static void vmcu_send_frame_value(Sync3VmcuState *s, uint8_t function,
                                  uint16_t transaction, uint32_t group)
{
    const uint8_t *data = sync3_vehicle_frame(&s->vehicle, group);
    uint8_t body[17] = { 0 };

    if (!data) {
        return;
    }
    stw_le_p(body + 1, transaction);
    stw_le_p(body + 3, 1);
    stl_le_p(body + 5, group);
    for (int i = 0; i < 8; i++) {
        body[9 + i] = data[7 - i];
    }
    vmcu_send(s, CH_CAN_SIGNALS, function, body, sizeof(body));
}

static void vmcu_remember(GHashTable *groups, uint32_t group)
{
    if (g_hash_table_size(groups) < GROUPS_MAX) {
        g_hash_table_add(groups, GUINT_TO_POINTER(group));
    } else {
        OMAP5_LIMIT("the microcontroller knows %d signal groups, others are "
                    "left out", GROUPS_MAX);
    }
}

static void vmcu_frame_changed(Sync3VmcuState *s, uint32_t group)
{
    if (g_hash_table_contains(s->registered, GUINT_TO_POINTER(group))) {
        vmcu_send_frame_value(s, CAN_INDICATE, ++s->indication, group);
    }
}

/*
 * When to tell about a new value. The numbers are those of OSEK COM: the
 * firmware sets 5 for nearly all frames, and 1 for just those that it asks
 * for once a second.
 */
static void vmcu_set_filter(Sync3VmcuState *s, uint32_t group, uint8_t filter)
{
    if (filter != FILTER_ALWAYS && filter != FILTER_NEW_IS_DIFFERENT) {
        if (filter != FILTER_NEVER) {
            vmcu_log("unknown filter", &filter, 1);
        }
        g_hash_table_remove(s->registered, GUINT_TO_POINTER(group));
        return;
    }
    vmcu_remember(s->registered, group);
    /* the ECUs repeat their frames; the first one is new */
    vmcu_frame_changed(s, group);
}

static void vmcu_acm_send(void *opaque, uint16_t id, const uint8_t *data)
{
    Sync3VmcuState *s = opaque;

    vmcu_frame_changed(s, sync3_vehicle_store(&s->vehicle, id, data));
}

/* Nobody sends these frames on the buses of this car. */
static void vmcu_send_missing(void *opaque)
{
    Sync3VmcuState *s = opaque;
    GHashTableIter iter;
    gpointer group;

    g_hash_table_iter_init(&iter, s->missing);
    while (s->up && g_hash_table_iter_next(&iter, &group, NULL)) {
        if (!sync3_vehicle_frame(&s->vehicle, GPOINTER_TO_UINT(group))) {
            uint8_t body[17] = { CAN_MISSING };

            stw_le_p(body + 1, ++s->indication);
            stw_le_p(body + 3, 1);
            stl_le_p(body + 5, GPOINTER_TO_UINT(group));
            vmcu_send(s, CH_CAN_SIGNALS, CAN_INDICATE, body, sizeof(body));
        }
    }
    g_hash_table_remove_all(s->missing);
}

static void vmcu_can(Sync3VmcuState *s, const uint8_t *msg, int len)
{
    switch (len > 3 ? msg[2] : 0xff) {
    case CAN_GET_CAPABILITIES: {
        uint8_t body[13] = { 0, msg[3] };

        stw_le_p(body + 3, CAN_DATABASE);
        vmcu_send(s, CH_CAN_SIGNALS, msg[2] | ANSWER, body, sizeof(body));
        return;
    }
    case CAN_RECEIVE_SIGNALS:
        if (len < 12 || lduw_le_p(msg + 6) != 1 ||
            !sync3_vehicle_frame(&s->vehicle, ldl_le_p(msg + 8))) {
            break;
        }
        vmcu_send_frame_value(s, msg[2] | ANSWER, lduw_le_p(msg + 4),
                              ldl_le_p(msg + 8));
        return;
    case CAN_SEND_SIGNALS:
    case CAN_SET_FILTER:
    case CAN_REGISTER: {
        uint8_t body[3] = { 0 };

        if (len < 6) {
            break;
        }
        memcpy(body + 1, msg + 4, 2);
        vmcu_send(s, CH_CAN_SIGNALS, msg[2] | ANSWER, body, sizeof(body));
        if (msg[2] == CAN_SET_FILTER && len > 10) {
            vmcu_set_filter(s, ldl_le_p(msg + 6), msg[10]);
        } else if (msg[2] == CAN_REGISTER && len >= 12 &&
                   msg[3] == WHEN_MISSING) {
            vmcu_remember(s->missing, ldl_le_p(msg + 8));
            timer_mod(&s->missing_timer, CAN_MISSING_MS +
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
        } else {
            vmcu_log(msg[2] == CAN_SEND_SIGNALS ? "CAN signals" :
                     "CAN request, answered but not done:", msg + 2, len - 2);
            if (msg[2] == CAN_SEND_SIGNALS && len > 8) {
                sync3_acm_receive(&s->vehicle.acm, msg + 8, len - 8);
            }
        }
        return;
    }
    }
    vmcu_log("unknown CAN message", msg, len);
}

/*
 * Get: transaction, count, then major and minor of each. The answer has a
 * status (16 bits) before the count, and the length and value of each object.
 * The SoC holds back its other requests until the answer is there. It uses the
 * same messages to answer requests of the VMCU, where status 9 is "not
 * supported"; that is our answer for what we do not know, and for objects that
 * no longer fit into the longest message.
 */
static void vmcu_ibd(Sync3VmcuState *s, const uint8_t *msg, int len)
{
    uint8_t body[MESSAGE_MAX - 3] = { len > 3 ? msg[3] : 0 };
    int n = 5, found = 0, count = len > 5 ? lduw_le_p(msg + 4) : 0;

    switch (msg[2]) {
    case IBD_GET:
        for (int i = 0; i < count && 10 + 4 * i <= len; i++) {
            const uint8_t *oid = msg + 6 + 4 * i;
            uint16_t major = lduw_le_p(oid), minor = lduw_le_p(oid + 2);
            uint8_t value[IBD_VALUE_MAX];
            int bytes = sync3_vehicle_config(&s->vehicle, major, minor, value);

            if (major == OID_VMCU_VERSION && minor == 0 &&
                s->vehicle.vmcu_version) {
                pstrcpy((char *)value, sizeof(value), s->vehicle.vmcu_version);
                bytes = strlen((char *)value) + 1;
            }
            if (!bytes) {
                vmcu_log("unknown object", oid, 4);
                continue;
            }
            if (n + 6 + bytes > sizeof(body)) {
                vmcu_log("no room in the answer for", oid, 4);
                continue;
            }
            memcpy(body + n, oid, 4);
            stw_le_p(body + n + 4, bytes);
            memcpy(body + n + 6, value, bytes);
            n += 6 + bytes;
            found++;
        }
        stw_le_p(body + 1, found == count ? 0 : IBD_NOT_SUPPORTED);
        stw_le_p(body + 3, found);
        vmcu_send(s, CH_IBD, IBD_GET | ANSWER, body, n);
        return;
    case IBD_SET:
        /* what the SoC reports for the diagnostics that the VMCU answers */
        vmcu_log("object, not kept:", msg + 4, len - 4);
        vmcu_send(s, CH_IBD, IBD_SET | ANSWER, body, 3);
        return;
    }
    vmcu_log("unknown object message", msg, len);
}

static void vmcu_message(Sync3VmcuState *s, const uint8_t *msg, int len)
{
    int channel = msg[0] >> 2;

    if (channel == CH_LINK) {
        if (len >= 4) {
            vmcu_link(s, msg, len);
        }
        return;
    }
    if (!s->up) {
        return;
    }
    switch (msg[0] & 3) {
    case KIND_ACK:
        return;                         /* the line does not lose anything */
    case KIND_DATA:
        if (msg[1] >> 1 != s->expect_seq[channel]) {
            vmcu_log("repeated or lost message", msg, len);
            vmcu_send_ack(s, channel, false);
            return;
        }
        s->expect_seq[channel] = (s->expect_seq[channel] + 1) & 0x7f;
        vmcu_send_ack(s, channel, false);
        break;
    }
    switch (channel) {
    case CH_WATCHDOG:
        break;
    case CH_POWER:
        vmcu_power(s, msg, len);
        break;
    case CH_CAN_SIGNALS:
        vmcu_can(s, msg, len);
        break;
    case CH_IBD:
        vmcu_ibd(s, msg, len);
        break;
    default:
        vmcu_log("unknown message", msg, len);
        break;
    }
}

/* ---- wire ---- */

/* Returns false if the frame is not complete. */
static bool vmcu_frame(Sync3VmcuState *s, const uint8_t *in, int in_len)
{
    uint8_t msg[WIRE_MAX * 2];
    int len = 0, zeros = 0;
    uint16_t sum = 0;

    for (int i = 0; i < in_len;) {
        uint8_t code = in[i++];
        int bytes, next = 0;

        if (len + zeros + 0x100 > sizeof(msg)) {
            return false;
        }
        memset(msg + len, 0, zeros);
        len += zeros;
        if (code <= 0xcf) {
            bytes = code - 1;
            next = 1;
        } else if (code == 0xd0) {
            bytes = 0xcf;
        } else if (code >= 0xd3 && code <= 0xdf) {
            bytes = 0;
            next = code & 0xf;
        } else if (code >= 0xe0 && code <= 0xfe) {
            bytes = code & 0x1f;
            next = 2;
        } else {
            return false;
        }
        if (bytes > in_len - i) {
            return false;
        }
        memcpy(msg + len, in + i, bytes);
        len += bytes;
        i += bytes;
        zeros = next;
    }
    if (zeros > 1) {                    /* the last zero is only implied */
        memset(msg + len, 0, zeros - 1);
        len += zeros - 1;
    }
    if (len < 5) {
        return false;
    }
    len -= 2;
    for (int i = 0; i < len; i++) {
        sum += msg[i];
    }
    if (sum != lduw_le_p(msg + len)) {
        return false;
    }
    if (len > MESSAGE_MAX) {            /* a code can stand for many zeros */
        vmcu_log("too long:", msg, len);
        return true;
    }
    vmcu_message(s, msg, len);
    return true;
}

static void vmcu_receive(Sync3VmcuState *s)
{
    if (s->in[0] == CODE_RESUME) {
        int len = s->in_len - 1;

        /* the first part may be empty */
        if (s->cut_len + len > sizeof(s->cut)) {
            vmcu_log("second part too long:", s->in, s->in_len);
            s->cut_len = 0;
            return;
        }
        memcpy(s->cut + s->cut_len, s->in + 1, len);
        s->cut_len += len;
        if (vmcu_frame(s, s->cut, s->cut_len)) {
            s->cut_len = 0;
        }
    } else if (!vmcu_frame(s, s->in, s->in_len)) {
        if (s->cut_len) {
            vmcu_log("incomplete frame:", s->cut, s->cut_len);
        }
        memcpy(s->cut, s->in, s->in_len);
        s->cut_len = s->in_len;
    }
}

static int vmcu_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    Sync3VmcuState *s = SYNC3_VMCU(chr);

    for (int i = 0; i < len; i++) {
        if (buf[i] == 0) {
            if (s->in_len > 0) {
                vmcu_receive(s);
            }
            s->in_len = 0;
        } else if (s->in_len >= 0) {
            if (s->in_len == sizeof(s->in)) {
                s->in_len = -1;
            } else {
                s->in[s->in_len++] = buf[i];
            }
        }
    }
    return len;
}

static void vmcu_accept_input(Chardev *chr)
{
    vmcu_flush(SYNC3_VMCU(chr));
}

/*
 * The SoC and its UART start again; the car goes on as it is. What the SoC
 * asked to be told ends with the next set-up of the link, as without a reset.
 */
void sync3_vmcu_reset(Chardev *chr, bool rebooted)
{
    Sync3VmcuState *s = SYNC3_VMCU(chr);

    s->rebooted = rebooted;
    s->up = s->told_state = false;
    s->in_len = s->cut_len = 0;
    fifo8_reset(&s->out);
    timer_del(&s->window_timer);
    timer_del(&s->missing_timer);
}

static bool vmcu_get_ignition(Object *obj, Error **errp)
{
    return SYNC3_VMCU(obj)->ignition;
}

static void vmcu_set_ignition(Object *obj, bool value, Error **errp)
{
    Sync3VmcuState *s = SYNC3_VMCU(obj);

    if (s->ignition != value) {
        uint8_t *frame = sync3_vehicle_frame(&s->vehicle, FRAME_IGNITION);

        s->ignition = value;
        if (frame) {
            frame[0] = (frame[0] & 0xf) |
                       (value ? IGNITION_RUN : IGNITION_OFF) << 4;
            vmcu_frame_changed(s, FRAME_IGNITION);
        }
        if (s->up && s->told_state) {
            vmcu_set_state(s);
        }
    }
}

static void vmcu_set_vehicle(Object *obj, const char *value, Error **errp)
{
    sync3_vehicle_load(&SYNC3_VMCU(obj)->vehicle, value, errp);
}

/* An ECU sends another value; for experiments: "0x3b3 40 00 ..." */
static void vmcu_set_can_frame(Object *obj, const char *value, Error **errp)
{
    Sync3VmcuState *s = SYNC3_VMCU(obj);
    uint32_t group = sync3_vehicle_set_frame(&s->vehicle, value, errp);

    if (group) {
        vmcu_frame_changed(s, group);
    }
}

static void vmcu_init(Object *obj)
{
    Sync3VmcuState *s = SYNC3_VMCU(obj);

    s->ignition = true;
    fifo8_create(&s->out, 64 * 1024);
    timer_init_ms(&s->window_timer, QEMU_CLOCK_VIRTUAL, vmcu_send_windows, s);
    timer_init_ms(&s->rtc_timer, QEMU_CLOCK_VIRTUAL, vmcu_send_rtc, s);
    timer_mod(&s->rtc_timer, 1000 + qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    timer_init_ms(&s->missing_timer, QEMU_CLOCK_VIRTUAL, vmcu_send_missing, s);
    s->registered = g_hash_table_new(NULL, NULL);
    s->missing = g_hash_table_new(NULL, NULL);
    sync3_vehicle_init(&s->vehicle);
    s->vehicle.acm.send = vmcu_acm_send;
    s->vehicle.acm.opaque = s;
}

static void vmcu_finalize(Object *obj)
{
    Sync3VmcuState *s = SYNC3_VMCU(obj);

    timer_del(&s->window_timer);
    timer_del(&s->rtc_timer);
    timer_del(&s->missing_timer);
    fifo8_destroy(&s->out);
    g_hash_table_destroy(s->registered);
    g_hash_table_destroy(s->missing);
    sync3_vehicle_free(&s->vehicle);
}

static void vmcu_class_init(ObjectClass *oc, void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->internal = true;
    cc->chr_write = vmcu_chr_write;
    cc->chr_accept_input = vmcu_accept_input;
    object_class_property_add_bool(oc, "ignition", vmcu_get_ignition,
                                   vmcu_set_ignition);
    object_class_property_add_str(oc, "vehicle", NULL, vmcu_set_vehicle);
    object_class_property_add_str(oc, "can-frame", NULL, vmcu_set_can_frame);
}

static const TypeInfo vmcu_info = {
    .name = TYPE_SYNC3_VMCU,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(Sync3VmcuState),
    .instance_init = vmcu_init,
    .instance_finalize = vmcu_finalize,
    .class_init = vmcu_class_init,
};

static void vmcu_register_types(void)
{
    type_register_static(&vmcu_info);
}

type_init(vmcu_register_types)
