/*
 * Cirrus Logic CS4234 sound codec: its control registers.
 *
 * AudioDriver looks for it on I2C4 (its /dev/i2c3) at 0x13: it pulses the reset
 * line (GPIO8_1), expects the device ID 42 34 00 and sets the registers. The
 * samples do not come through here; see omap5_mcbsp.c.
 *
 * Registers and their default values: Cirrus Logic's data sheet DS899F2,
 * section 5, "Register Quick Reference".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sync3CodecState, SYNC3_CODEC)

#define CODEC_REGS 0x23
#define CODEC_INT_NOTIFY1 0x21

struct Sync3CodecState {
    I2CSlave parent_obj;
    uint8_t regs[CODEC_REGS];
    uint8_t pointer;
    bool have_pointer, reset_line;
};

static const uint8_t codec_defaults[CODEC_REGS] = {
    [0x01] = 0x42, [0x02] = 0x34, [0x03] = 0x00,        /* device ID */
    [0x06] = 0x04,                      /* clock and serial port select */
    [0x07] = 0xff,                      /* sample width select */
    [0x08] = 0x48, [0x09] = 0x01,       /* serial port control, data select */
    [0x0a ... 0x0d] = 0xff,             /* masks of SDIN1 and SDIN2 */
    [0x0e] = 0x00,                      /* TPS control */
    [0x0f] = 0xc0, [0x10] = 0xff,       /* ADC control */
    [0x11] = 0xe0,                      /* low latency path */
    [0x12] = 0xe0, [0x13] = 0xe0, [0x14] = 0xbf, [0x15] = 0x1f, /* DAC */
    [0x16] = 0x87,                      /* volume mode */
    [0x17 ... 0x1c] = 0x10,             /* master volume, DAC1 to DAC5 */
    [0x1d] = 0xba,                      /* reserved */
    [0x1e] = 0x40, [0x1f] = 0x10, [0x20] = 0x20,        /* interrupts */
};

static void codec_reset(DeviceState *dev)
{
    Sync3CodecState *s = SYNC3_CODEC(dev);

    memcpy(s->regs, codec_defaults, sizeof(s->regs));
    s->pointer = 0;
    s->have_pointer = false;
}

static void codec_reset_line(void *opaque, int n, int level)
{
    Sync3CodecState *s = opaque;

    if (s->reset_line && !level) {
        codec_reset(DEVICE(s));
    }
    s->reset_line = level;
}

static int codec_event(I2CSlave *i2c, enum i2c_event event)
{
    Sync3CodecState *s = SYNC3_CODEC(i2c);

    if (event == I2C_START_SEND) {
        s->have_pointer = false;
    }
    return 0;
}

static int codec_send(I2CSlave *i2c, uint8_t data)
{
    Sync3CodecState *s = SYNC3_CODEC(i2c);

    if (!s->have_pointer) {
        s->pointer = data;
        s->have_pointer = true;
        return 0;
    }
    if (s->pointer > 0x05 && s->pointer < CODEC_INT_NOTIFY1) {
        qemu_log_mask(LOG_UNIMP, "codec: write 0x%02x <- 0x%02x\n", s->pointer,
                      data);
        s->regs[s->pointer] = data;
    }
    s->pointer++;
    return 0;
}

static uint8_t codec_recv(I2CSlave *i2c)
{
    Sync3CodecState *s = SYNC3_CODEC(i2c);
    uint8_t reg = s->pointer++;

    if (reg == 0x05) {
        /* The silicon revision, which only a real chip can tell. */
        qemu_log_mask(LOG_UNIMP, "codec: read of the revision\n");
    }
    return reg < CODEC_REGS ? s->regs[reg] : 0;
}

static const VMStateDescription codec_vmstate = {
    .name = TYPE_SYNC3_CODEC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Sync3CodecState),
        VMSTATE_UINT8_ARRAY(regs, Sync3CodecState, CODEC_REGS),
        VMSTATE_UINT8(pointer, Sync3CodecState),
        VMSTATE_BOOL(have_pointer, Sync3CodecState),
        VMSTATE_BOOL(reset_line, Sync3CodecState),
        VMSTATE_END_OF_LIST()
    }
};

static void codec_init(Object *obj)
{
    qdev_init_gpio_in_named(DEVICE(obj), codec_reset_line, "reset", 1);
}

static void codec_class_init(ObjectClass *klass, void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = codec_event;
    sc->send = codec_send;
    sc->recv = codec_recv;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), codec_reset);
    DEVICE_CLASS(klass)->vmsd = &codec_vmstate;
}

static const TypeInfo codec_types[] = {
    {
        .name = TYPE_SYNC3_CODEC,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Sync3CodecState),
        .instance_init = codec_init,
        .class_init = codec_class_init,
    },
};

DEFINE_TYPES(codec_types)
