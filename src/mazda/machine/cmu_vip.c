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
 * Every other message is acknowledged, as the link layer does, and logged as
 * having no answer. No vehicle data is made up: for the host this is a VIP
 * without a vehicle bus.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "hw/ssi/ssi.h"
#include "cmu_vip.h"

OBJECT_DECLARE_SIMPLE_TYPE(CmuVipState, CMU_VIP)

#define FRAME       20
#define SLOT_MS     10
#define QUEUE       16
#define TRIES       3
#define BEAT_START_MS   45000
#define BEAT_MS         2000
#define BEAT_LIMIT      3

#define MSG_HELLO       0x002
#define MSG_BEAT        0x030
#define MSG_BEAT_REQ    0x031
#define MSG_VBS_READY   0x144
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

static void vip_message(CmuVipState *s)
{
    unsigned id = lduw_le_p(s->rx) & 0x3ff;
    unsigned len = MIN(s->rx[2], 16);

    switch (id) {
    case MSG_HELLO:
        vip_send(s, MSG_HELLO, NULL, 0);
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
        }
        return;
    }
    if (!(s->seen[id / 8] & (1 << id % 8))) {
        s->seen[id / 8] |= 1 << id % 8;
        qemu_log_mask(LOG_UNIMP, "vip: message 0x%03x, %u bytes: no answer\n",
                      id, len);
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
    qemu_irq_raise(s->irq);
    timer_mod(s->slot, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SLOT_MS);
}

static void vip_realize(SSIPeripheral *dev, Error **errp)
{
    CmuVipState *s = CMU_VIP(dev);

    s->slot = timer_new_ms(QEMU_CLOCK_VIRTUAL, vip_slot, s);
    s->beat = timer_new_ms(QEMU_CLOCK_VIRTUAL, vip_beat, s);
    qdev_init_gpio_out(DEVICE(dev), &s->irq, 1);
}

static void vip_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    k->realize = vip_realize;
    k->transfer = vip_transfer;
    k->set_cs = vip_set_cs;
    k->cs_polarity = SSI_CS_LOW;
    device_class_set_legacy_reset(dc, vip_reset);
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
