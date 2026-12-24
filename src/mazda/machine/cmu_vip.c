/*
 * Mazda CMU: SPI link to the vehicle interface processor (VIP)
 *
 * The VIP is a Renesas M16C with firmware of its own (vip/ in the update
 * package). It is NOT emulated. This is the far end of its SPI link, written
 * from the host's side of it, /jci/vim/vim_app and libjcimod_can.so:
 *
 *  - ECSPI2, chip select GPIO2_26. A transfer has 20 bytes in each direction:
 *    message number (16 bit, little endian), length, 16 bytes of data, and
 *    the sum of the first 19 bytes. All zeros: nothing to send. The host
 *    leaves the chip select low between transfers, so bytes are counted.
 *  - 0x3c1 acknowledges the previous frame, 0x3c2 asks for it again.
 *  - The host starts a transfer only after a falling edge of GPIO2_10, and
 *    drops what it has queued if none comes for 500 ms. So the VIP has to
 *    offer transfers all the time.
 *  - The host sends 0x002 ("SysHello") at its start and takes 0x002 as the
 *    sign that communication is established.
 *  - The CAN module sends 0x144 with the value 1 ("VBS ready") every 500 ms
 *    until 0x144 with a value other than 0 comes back.
 *
 *  - Heartbeat, from the VIP firmware (version 10.13.012, heartbeat task at
 *    0xca250): a tick every 2 s, the first one after 45 s. A 0x030 from the
 *    host clears the counters. After three ticks without one, 0x031 asks for
 *    it. After three such requests the VIP takes measures against the host;
 *    that is only logged here.
 *
 * GUESSED: that the 45 s start with the first 0x002 of the host, and the
 * time between two offered transfers (SLOT_MS).
 *
 * What the VIP sends without being asked, also from its firmware. Its queue
 * holds 100 messages and is not cleared by the host's 0x002, so what it had to
 * say since its own start comes right after the first exchange:
 *
 *  - once after its start: 0x044, the accessory line is on (0xe46b4), and
 *    0x041, the vehicle bus is awake (0xe3b08, not without a bus). 0x046 asks
 *    for 0x041 again. [Which of the two is first was not found out.]
 *  - within 10 ms after each 0x002 of the host (0xc9b6e): 0x0c0, eight pins;
 *    0x0e2, ignition; 0x0e0, day or night, only if the vehicle has said it.
 *    The host switches the power of microphone, camera and USB with 0x04a,
 *    0x04b and 0x04c. A pin that has a new level three times in 10 ms steps
 *    makes another 0x0c0.
 *  - after 0x144: its answer; the settings of the user that the VIP keeps for
 *    the vehicle's units, once (0xecb46), with 0xff for what no unit has said.
 *    The values here are those of a VIP with nothing stored (0xedb88). Then
 *    all reports about the vehicle (0xf3d06), later only what has changed.
 *    Of these there are the two that come from the vehicle's message about
 *    ignition, gear and lights (0xe6f46): 0x0e0 and 0x118. About 100 others
 *    each need a message of a unit that this vehicle does not have.
 *  - from then on every 100 ms (task at 0xe5d4c): 0x100, wheel speeds, if the
 *    vehicle sends them, and 0x175, with or without a vehicle. The host counts
 *    messages of any kind: 60 turns of its loop without one, and it resets
 *    the VIP ("Missing Messages"). So 0x175 keeps the link up.
 *  - 0x1d5 asks for one report again; 0x118 and 0x17f are answered.
 *
 * Wheel speeds: flags 0x0f, then four 16 bit values; above 40000 is taken as
 * invalid. [NOT FROM THE FIRMWARE: 0.01 km/h with 10000 for standstill, as the
 * public opendbc description of this bus has it.] Day (1) or night: two bits
 * of the vehicle's message have to be set for night (0xe6fe6). Ignition: the
 * positions 4, 5 and 8 count as on (0xc9f12). Gear is 0 here, which is not
 * reverse (1, 0xe6f94).
 *
 * NOT SENT: 0x039, every 5 s, how often the idle loop of the VIP ran. There is
 * no such loop here. The host puts it into a queue; no use of it was found.
 * NOT ANSWERED: 0x244, which gets 0x245 with three stored volumes. What they
 * are in a VIP with nothing stored was not found out.
 * GUESSED: that 0x0e0 and 0x118 come right after the settings. The VIP sends
 * them with the next message of the vehicle.
 *
 * And what it does for the sound:
 *
 *  - It keeps the last audio sources: 0x240 sets them, 0x241 asks for them,
 *    0x242 is the answer (0xf642e).
 *  - The tuner and amplifier unit is behind the VIP, see cmu_tau.c.
 *
 * Property "unit": a text file that says what the vehicle and its TAU are, see
 * unit-us.ini. Without it no vehicle data is made up: for the host this is a
 * VIP whose vehicle bus sleeps. Property "air": what the tuner receives.
 *
 * Every other message is acknowledged, as the link layer does, and logged as
 * having no answer.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/ssi/ssi.h"
#include "cmu_vip.h"
#include "cmu_tau.h"
#include <math.h>

OBJECT_DECLARE_SIMPLE_TYPE(CmuVipState, CMU_VIP)

#define FRAME       20
#define SLOT_MS     10
#define QUEUE       100     /* as in the VIP */
#define TRIES       3
#define BEAT_START_MS   45000
#define BEAT_MS         2000
#define BEAT_LIMIT      3
#define TASK_MS         100
#define PINS_MS         30
#define SPEED_ZERO      10000
#define SPEED_MAX       40000

#define MSG_HELLO       0x002
#define MSG_BEAT        0x030
#define MSG_BEAT_REQ    0x031
#define MSG_BUS         0x041
#define MSG_ACCESSORY   0x044
#define MSG_BUS_GET     0x046
#define MSG_POWER_MIC   0x04a
#define MSG_POWER_CAM   0x04b
#define MSG_POWER_USB   0x04c
#define MSG_PINS        0x0c0
#define MSG_DAY         0x0e0
#define MSG_IGNITION    0x0e2
#define MSG_SPEED       0x100
#define MSG_BODY        0x118
#define MSG_VBS_READY   0x144
#define MSG_ACTIVE      0x175
#define MSG_SETTINGS    0x17f
#define MSG_REPORT_GET  0x1d5
#define MSG_SOURCES_SET 0x240
#define MSG_SOURCES_GET 0x241
#define MSG_SOURCES     0x242
#define MSG_ACK         0x3c1
#define MSG_NAK         0x3c2

struct CmuVipState {
    SSIPeripheral parent_obj;

    QEMUTimer *slot, *beat;
    qemu_irq irq;

    uint8_t rx[FRAME], tx[FRAME];
    unsigned pos;
    uint16_t link;              /* ACK or NAK that is due, or 0 */
    bool sending;               /* this transfer carries queue[head] */
    bool awaiting;              /* the one before did: its answer is due */
    unsigned tries;
    unsigned quiet, requests;   /* heartbeat: ticks and requests since 0x030 */

    uint8_t queue[QUEUE][FRAME];
    unsigned head, count;
    uint8_t seen[0x400 / 8];    /* messages already logged */

    char *unit, *air;           /* properties: file names */
    bool vehicle;               /* there is a vehicle bus */
    uint8_t day, ignition;      /* ignition: position */
    uint8_t power;              /* bits: microphone, camera, USB */
    bool introduced;            /* the messages since the VIP's start are out */
    bool settings_told;
    bool full;                  /* that the queue is full has been logged */
    uint16_t speed;
    uint8_t sources[3];         /* last used, the one before, last broadcast */
    QEMUTimer *task, *pins;
    CmuTau tau;
};

static uint8_t frame_sum(const uint8_t *f)
{
    uint8_t sum = 0;

    for (int i = 0; i < FRAME - 1; i++) {
        sum += f[i];
    }
    return sum;
}

static void frame_make(uint8_t *f, uint16_t id, const uint8_t *data, int len)
{
    memset(f, 0, FRAME);
    stw_le_p(f, id);
    f[2] = len;
    if (len) {
        memcpy(f + 3, data, len);
    }
    f[FRAME - 1] = frame_sum(f);
}

static void vip_send(CmuVipState *s, uint16_t id, const uint8_t *data, int len)
{
    if (s->count == QUEUE) {
        if (!s->full) {
            qemu_log_mask(LOG_GUEST_ERROR, "vip: queue full, 0x%03x lost\n",
                          id);
        }
        s->full = true;
        return;
    }
    s->full = false;
    frame_make(s->queue[(s->head + s->count++) % QUEUE], id, data, len);
}

static void vip_report(void *opaque, uint16_t id, const uint8_t *data, int len)
{
    vip_send(opaque, id, data, len);
}

#define VIP_SEND(s, id, ...) do {                               \
        const uint8_t d_[] = { __VA_ARGS__ };                   \
        vip_send(s, id, d_, sizeof(d_));                        \
    } while (0)

/* what the VIP sends every 100 ms */
static void vip_task(void *opaque)
{
    CmuVipState *s = opaque;

    if (s->vehicle) {
        uint8_t d[9] = { 0x0f };

        for (int i = 0; i < 4; i++) {
            stw_le_p(d + 1 + 2 * i, s->speed);
        }
        vip_send(s, MSG_SPEED, d, sizeof(d));
    }
    VIP_SEND(s, MSG_ACTIVE, 2, 0x0f, 0xff, 0xff);
    timer_mod(s->task, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + TASK_MS);
}

/* 1: the vehicle bus is awake, 2: it sleeps */
static void vip_bus(CmuVipState *s)
{
    VIP_SEND(s, MSG_BUS, s->vehicle ? 1 : 2, 0);
}

/*
 * Power good of microphone, camera and USB, reverse, the switches of the three
 * supplies, and the inhibit output of the bus transceiver, low if it is awake.
 * The supplies have no faults here: power is good if it is switched on.
 */
static void vip_pins(void *opaque)
{
    CmuVipState *s = opaque;
    uint8_t mic = s->power & 1, cam = s->power >> 1 & 1, usb = s->power >> 2;

    VIP_SEND(s, MSG_PINS, mic, cam, usb, 0, mic, cam, usb, !s->vehicle);
}

/* the host switches a supply with the character 0 or 1 */
static void vip_power(CmuVipState *s, int bit, uint8_t c)
{
    uint8_t power = s->power;

    if (c == '0' || c == '1') {
        power = deposit32(power, bit, 1, c == '1');
    }
    if (power != s->power) {
        s->power = power;
        timer_mod(s->pins, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + PINS_MS);
    }
}

static bool vip_ignition_on(CmuVipState *s)
{
    return s->ignition == 4 || s->ignition == 5 || s->ignition == 8;
}

/* what the vehicle's message about ignition, gear and lights leads to */
static void vip_body(CmuVipState *s)
{
    uint8_t night = !s->day;

    /*
     * which of the next bytes are valid (0x1f), gear, parking brake, lights,
     * one byte as received, dimmed, a flag, nothing, key, ignition, a flag
     */
    VIP_SEND(s, MSG_BODY, 0x1f, 0, 0, night, 0, night, 0, 0, 0, s->ignition, 0);
}

/*
 * The settings that are kept here for the vehicle's units. The names are those
 * in the log texts of the host's settings module.
 */
#define HUD_TILT        14
#define HUD_ROTATION    3
#define HUD_INTENSITY   2       /* set point of the automatic brightness */
#define HUD_AUTO_OFF    0
#define HUD_MANUAL      20      /* brightness without the automatic */

static void vip_hud_status(CmuVipState *s)
{
    VIP_SEND(s, 0x124, 0xff, 0x3f, 0, 0, 0xff, 0, 0xff, 0xff, 0, 0xff, 0xff,
             0xff, 0xff, 0xff, 0xff, 0);
}

static void vip_hud_brightness(CmuVipState *s)
{
    VIP_SEND(s, 0x177, HUD_INTENSITY);
    VIP_SEND(s, 0x178, HUD_AUTO_OFF);
    VIP_SEND(s, 0x161, HUD_MANUAL);
}

static void vip_settings(CmuVipState *s)
{
    /* 0x17d has five parts; all but these bytes are from units not there */
    static const uint8_t parts[5] = { 16, 14, 13, 13, 11 };

    vip_hud_status(s);
    VIP_SEND(s, MSG_SETTINGS, 1, HUD_TILT);
    VIP_SEND(s, MSG_SETTINGS, 2, HUD_ROTATION);
    VIP_SEND(s, 0x134, 0xff, 0x1f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    vip_hud_brightness(s);
    VIP_SEND(s, MSG_SETTINGS, 4, 1);            /* there may be a camera */
    for (int i = 0; i < 5; i++) {
        uint8_t d[16];

        memset(d, 0xff, sizeof(d));
        d[0] = i;
        if (i == 0) {
            memset(d + 1, 0, 3);
        } else if (i == 3 && s->vehicle) {
            d[11] = d[12] = 0;
        }
        vip_send(s, 0x17d, d, parts[i]);
    }
    VIP_SEND(s, 0x12f, 0x80, 0x80, 0, 0);
    VIP_SEND(s, 0x131, 0, 4, 1);
    VIP_SEND(s, MSG_SETTINGS, 4, 1);
    VIP_SEND(s, 0x103, 1, 0, 0);
}

static void vip_sources(CmuVipState *s)
{
    uint8_t d[8] = { 0, s->sources[0], s->sources[1], s->sources[2] };

    vip_send(s, MSG_SOURCES, d, sizeof(d));
}

static void vip_message(CmuVipState *s)
{
    unsigned id = lduw_le_p(s->rx) & 0x3ff;
    unsigned len = MIN(s->rx[2], 16);

    switch (id) {
    case MSG_HELLO:
        vip_send(s, MSG_HELLO, NULL, 0);
        if (!s->introduced) {
            s->introduced = true;
            VIP_SEND(s, MSG_ACCESSORY, 1, 0);
            if (s->vehicle) {
                vip_bus(s);
            }
            qemu_log_mask(LOG_UNIMP, "vip: its idle count, 0x039, is not "
                          "sent\n");
        }
        vip_pins(s);
        VIP_SEND(s, MSG_IGNITION, s->vehicle && vip_ignition_on(s));
        if (s->vehicle) {
            vip_send(s, MSG_DAY, &s->day, 1);
        }
        s->quiet = s->requests = 0;
        timer_mod(s->beat,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + BEAT_START_MS);
        return;
    case MSG_BEAT:
        s->quiet = s->requests = 0;
        return;
    case MSG_VBS_READY:
        if (len && s->rx[3] == 1) {
            vip_send(s, MSG_VBS_READY, s->rx + 3, 1);
            if (!s->settings_told) {
                s->settings_told = true;
                vip_settings(s);
            }
            if (s->vehicle) {
                vip_send(s, MSG_DAY, &s->day, 1);
                vip_body(s);
            }
            cmu_tau_report(&s->tau);
            if (!timer_pending(s->task)) {
                vip_task(s);
            }
        }
        return;
    case MSG_BUS_GET:
        vip_bus(s);
        return;
    case MSG_POWER_MIC:
    case MSG_POWER_CAM:
    case MSG_POWER_USB:
        if (len) {
            vip_power(s, id - MSG_POWER_MIC, s->rx[3]);
        }
        return;
    case MSG_REPORT_GET:
        if (len >= 2 && lduw_le_p(s->rx + 3) == MSG_BODY && s->vehicle) {
            vip_body(s);
            return;
        }
        if (len >= 2 && lduw_le_p(s->rx + 3) == MSG_SETTINGS) {
            VIP_SEND(s, MSG_SETTINGS, 2, HUD_ROTATION);
            VIP_SEND(s, MSG_SETTINGS, 1, HUD_TILT);
            vip_hud_status(s);
            vip_hud_brightness(s);
            return;
        }
        break;
    case MSG_SOURCES_SET:
        if (len >= 3) {
            memcpy(s->sources, s->rx + 3, 3);
            return;
        }
        break;
    case MSG_SOURCES_GET:
        vip_sources(s);
        return;
    }
    if (cmu_tau_request(&s->tau, id, s->rx + 3, len)) {
        return;
    }
    if (!(s->seen[id / 8] & (1 << id % 8))) {
        g_autoptr(GString) hex = qemu_hexdump_line(NULL, s->rx + 3, len, 1, 0);

        s->seen[id / 8] |= 1 << id % 8;
        qemu_log_mask(LOG_UNIMP, "vip: message 0x%03x, %u bytes (%s): "
                      "no answer\n", id, len, hex->str);
    }
}

static void vip_frame(CmuVipState *s)
{
    uint16_t id = lduw_le_p(s->rx);
    bool awaiting = s->awaiting;

    s->link = 0;
    s->awaiting = s->sending;
    if (awaiting && (id == MSG_ACK || ++s->tries == TRIES)) {
        if (id != MSG_ACK) {
            qemu_log_mask(LOG_GUEST_ERROR, "vip: 0x%03x not acknowledged\n",
                          lduw_le_p(s->queue[s->head]));
        }
        s->head = (s->head + 1) % QUEUE;
        s->count--;
        s->tries = 0;
    }
    if (id == 0 || id == MSG_ACK || id == MSG_NAK) {
        return;
    }
    if (frame_sum(s->rx) != s->rx[FRAME - 1]) {
        s->link = MSG_NAK;
        return;
    }
    s->link = MSG_ACK;
    vip_message(s);
}

static void vip_frame_start(CmuVipState *s)
{
    s->sending = false;
    if (s->link) {
        frame_make(s->tx, s->link, NULL, 0);
    } else if (s->count && !s->awaiting) {
        memcpy(s->tx, s->queue[s->head], FRAME);
        s->sending = true;
    } else {
        memset(s->tx, 0, FRAME);
    }
}

static uint32_t vip_transfer(SSIPeripheral *dev, uint32_t val)
{
    CmuVipState *s = CMU_VIP(dev);
    uint8_t out;

    if (s->pos == 0) {
        vip_frame_start(s);
    }
    s->rx[s->pos] = val;
    out = s->tx[s->pos++];
    if (s->pos == FRAME) {
        s->pos = 0;
        vip_frame(s);
    }
    return out;
}

/* a cut-off frame ends here */
static int vip_set_cs(SSIPeripheral *dev, bool inactive)
{
    CMU_VIP(dev)->pos = 0;
    return 0;
}

static void vip_slot(void *opaque)
{
    CmuVipState *s = opaque;

    qemu_irq_lower(s->irq);
    qemu_irq_raise(s->irq);
    timer_mod(s->slot, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SLOT_MS);
}

static void vip_beat(void *opaque)
{
    CmuVipState *s = opaque;

    if (++s->quiet >= BEAT_LIMIT) {
        if (s->requests == BEAT_LIMIT) {
            qemu_log_mask(LOG_UNIMP, "vip: no heartbeat from the host\n");
        }
        s->quiet = 0;
        s->requests++;
        vip_send(s, MSG_BEAT_REQ, NULL, 0);
    }
    timer_mod(s->beat, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + BEAT_MS);
}

static void vip_reset(DeviceState *dev)
{
    CmuVipState *s = CMU_VIP(dev);

    s->pos = s->head = s->count = s->tries = 0;
    s->link = 0;
    s->sending = s->awaiting = false;
    memset(s->seen, 0, sizeof(s->seen));
    timer_del(s->beat);
    timer_del(s->task);
    timer_del(s->pins);
    s->power = 7;
    s->introduced = s->settings_told = s->full = false;
    cmu_tau_reset(&s->tau);
    qemu_irq_raise(s->irq);
    timer_mod(s->slot, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SLOT_MS);
}

/*
 * Numbers of the [vehicle] group of a unit file, up to three with a semicolon
 * between them. A key that is not there is 0; anything else that is not a
 * number from 0 to max is refused, also with a comment behind it.
 */
static bool vip_key(CmuVipState *s, GKeyFile *k, const char *key, double max,
                    double *v, int n, Error **errp)
{
    g_autofree char *text = g_key_file_get_value(k, "vehicle", key, NULL);
    /* the space: an empty value is one word and not none */
    g_autofree char *line = text ? g_strconcat(text, " ", NULL) : NULL;
    g_auto(GStrv) words = line ? g_strsplit(line, ";", 0) : NULL;

    for (int i = 0; words && words[i]; i++) {
        const char *end = NULL;
        double x;

        g_strstrip(words[i]);
        if (i && !*words[i] && !words[i + 1]) {
            break;                      /* a semicolon at the end */
        }
        if (i == n || qemu_strtod(words[i], &end, &x) || end == words[i] ||
            *end || !(x >= 0 && x <= max)) {
            error_setg(errp, "unit file %s: [vehicle] %s = %s: not a number "
                       "from 0 to %g", s->unit, key, text, max);
            return false;
        }
        v[i] = x;
    }
    return true;
}

static bool vip_unit(CmuVipState *s, GKeyFile *k, Error **errp)
{
    g_autoptr(GError) err = NULL;
    double speed = 0, night = 0, ignition = 0, sources[3] = { 0 };

    if (!g_key_file_load_from_file(k, s->unit, 0, &err)) {
        error_setg(errp, "unit file %s: %s", s->unit, err->message);
        return false;
    }
    if (!g_key_file_has_group(k, "vehicle")) {
        return true;
    }
    if (!vip_key(s, k, "speed", (SPEED_MAX - SPEED_ZERO) / 100, &speed, 1,
                 errp) ||
        !vip_key(s, k, "night", 1, &night, 1, errp) ||
        !vip_key(s, k, "ignition", 15, &ignition, 1, errp) ||
        !vip_key(s, k, "sources", 255, sources, 3, errp)) {
        return false;
    }
    s->vehicle = true;
    s->speed = SPEED_ZERO + lrint(speed * 100);
    s->day = night == 0;
    s->ignition = ignition;
    for (int i = 0; i < 3; i++) {
        s->sources[i] = sources[i];
    }
    return true;
}

static void vip_realize(SSIPeripheral *dev, Error **errp)
{
    CmuVipState *s = CMU_VIP(dev);
    g_autoptr(GKeyFile) k = g_key_file_new();

    if (s->unit && !vip_unit(s, k, errp)) {
        return;
    }
    if (!cmu_tau_init(&s->tau, k, s->air, vip_report, s, errp)) {
        return;
    }
    s->task = timer_new_ms(QEMU_CLOCK_VIRTUAL, vip_task, s);
    s->pins = timer_new_ms(QEMU_CLOCK_VIRTUAL, vip_pins, s);
    s->slot = timer_new_ms(QEMU_CLOCK_VIRTUAL, vip_slot, s);
    s->beat = timer_new_ms(QEMU_CLOCK_VIRTUAL, vip_beat, s);
    qdev_init_gpio_out(DEVICE(dev), &s->irq, 1);
}

static const Property vip_properties[] = {
    DEFINE_PROP_STRING("unit", CmuVipState, unit),
    DEFINE_PROP_STRING("air", CmuVipState, air),
};

static void vip_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    k->realize = vip_realize;
    k->transfer = vip_transfer;
    k->set_cs = vip_set_cs;
    k->cs_polarity = SSI_CS_LOW;
    device_class_set_legacy_reset(dc, vip_reset);
    device_class_set_props(dc, vip_properties);
    dc->user_creatable = false;
}

static const TypeInfo vip_type = {
    .name = TYPE_CMU_VIP,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(CmuVipState),
    .class_init = vip_class_init,
};

static void vip_register(void)
{
    type_register_static(&vip_type);
}

type_init(vip_register)
