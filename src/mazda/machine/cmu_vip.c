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
 *  - What comes from the vehicle bus, also from the VIP firmware: after 0x144
 *    it reports everything once (0xf3d06), later only what has changed. Only
 *    the wheel speeds, 0x100, are sent by a task of their own, every 1000
 *    ticks of the clock that the heartbeat uses with 2000, and only if the
 *    vehicle sends them (0xe5c94, 0xe5d3e). The host counts messages of any
 *    kind: 60 turns of its loop without one, and it resets the VIP ("Missing
 *    Messages"). So a vehicle that sends its wheel speeds keeps the link up.
 *    Flags 0x0f, then four 16 bit values; above 40000 is taken as invalid.
 *    [NOT FROM THE FIRMWARE: 0.01 km/h with 10000 for standstill, as the
 *    public opendbc description of this bus has it.]
 *  - Day or night, 0x0e0: 1 is day. The VIP takes it from two bits of a message
 *    of the vehicle (0xe6fe6) and starts with day. After the host's 0x002 it
 *    repeats what it knows, and nothing if the vehicle has not said anything
 *    (0xc9ba4). The host's display service has a contrast for each.
 *  - It keeps the last audio sources: 0x240 sets them, 0x241 asks for them,
 *    0x242 is the answer (0xf642e).
 *  - The tuner and amplifier unit is behind the VIP, see cmu_tau.c.
 *
 * Property "unit": a text file that says what the vehicle and its TAU are, see
 * unit-us.ini. Without it no vehicle data is made up: for the host this is a
 * VIP without a vehicle bus. Property "air": what the tuner receives.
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
#define QUEUE       64      /* room for all reports and a radio text */
#define TRIES       3
#define BEAT_START_MS   45000
#define BEAT_MS         2000
#define BEAT_LIMIT      3
#define SPEED_MS        1000
#define SPEED_ZERO      10000
#define SPEED_MAX       40000

#define MSG_HELLO       0x002
#define MSG_BEAT        0x030
#define MSG_BEAT_REQ    0x031
#define MSG_DAY         0x0e0
#define MSG_SPEED       0x100
#define MSG_VBS_READY   0x144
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
    bool vehicle;               /* there is a vehicle bus with wheel speeds */
    uint8_t day;
    uint16_t speed;
    uint8_t sources[3];         /* last used, the one before, last broadcast */
    QEMUTimer *speed_timer;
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
        qemu_log_mask(LOG_GUEST_ERROR, "vip: queue full, 0x%03x lost\n", id);
        return;
    }
    frame_make(s->queue[(s->head + s->count++) % QUEUE], id, data, len);
}

static void vip_report(void *opaque, uint16_t id, const uint8_t *data, int len)
{
    vip_send(opaque, id, data, len);
}

static void vip_speed(void *opaque)
{
    CmuVipState *s = opaque;
    uint8_t d[9] = { 0x0f };

    for (int i = 0; i < 4; i++) {
        stw_le_p(d + 1 + 2 * i, s->speed);
    }
    vip_send(s, MSG_SPEED, d, sizeof(d));
    timer_mod(s->speed_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SPEED_MS);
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
            cmu_tau_report(&s->tau);
            if (s->vehicle && !timer_pending(s->speed_timer)) {
                vip_speed(s);
            }
        }
        return;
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
    timer_del(s->speed_timer);
    cmu_tau_reset(&s->tau);
    qemu_irq_raise(s->irq);
    timer_mod(s->slot, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SLOT_MS);
}

/* the [vehicle] group of a unit file */
static bool vip_unit(CmuVipState *s, GKeyFile *k, Error **errp)
{
    g_autoptr(GError) err = NULL;
    g_autofree int *sources = NULL;
    gsize n = 0;
    double kmh;

    if (!g_key_file_load_from_file(k, s->unit, 0, &err)) {
        error_setg(errp, "unit file %s: %s", s->unit, err->message);
        return false;
    }
    if (!g_key_file_has_group(k, "vehicle")) {
        return true;
    }
    s->vehicle = true;
    kmh = g_key_file_get_double(k, "vehicle", "speed", NULL);
    if (!(kmh >= 0 && kmh <= (SPEED_MAX - SPEED_ZERO) / 100)) {
        error_setg(errp, "unit file %s: speed is out of range", s->unit);
        return false;
    }
    s->speed = SPEED_ZERO + lrint(kmh * 100);
    s->day = !g_key_file_get_boolean(k, "vehicle", "night", NULL);
    sources = g_key_file_get_integer_list(k, "vehicle", "sources", &n, NULL);
    for (int i = 0; i < MIN(n, 3); i++) {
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
    cmu_tau_init(&s->tau, k, s->air, vip_report, s);
    s->speed_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, vip_speed, s);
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
