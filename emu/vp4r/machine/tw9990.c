/*
 * TW9990 video decoder, with no camera connected.
 *
 * Everything here is taken from the unit's RvcApp, not from a description of the
 * chip: it writes its settings, prints register 0 as the chip's number without
 * comparing it, and takes a camera as present when bits 6, 5 and 3 of register 1
 * are all set. So the registers keep what is written, register 1 stays zero ("no
 * camera"), and other registers read as zero until they are written; what the
 * chip has there after a reset is not known, and a read is logged once.
 *
 * Guesses: it does not answer while it is in reset, and its interrupt line, which
 * is not connected here, stays quiet without a camera.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "tw9990.h"

#define TYPE_TW9990 "tw9990"
OBJECT_DECLARE_SIMPLE_TYPE(Tw9990State, TW9990)

#define REG_CAMERA      0x01

struct Tw9990State {
    I2CSlave parent_obj;
    uint8_t regs[256], known[256];
    uint8_t reg;
    bool addressed;                     /* the register number was sent */
    bool running;                       /* not in reset */
};

static void tw_clear(Tw9990State *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->known, 0, sizeof(s->known));
    s->known[REG_CAMERA] = 1;
    s->reg = 0;
    s->addressed = false;
}

static int tw_event(I2CSlave *i2c, enum i2c_event event)
{
    Tw9990State *s = TW9990(i2c);

    if (event == I2C_START_SEND) {
        s->addressed = false;
    }
    return (event == I2C_START_SEND || event == I2C_START_RECV) && !s->running;
}

static int tw_send(I2CSlave *i2c, uint8_t data)
{
    Tw9990State *s = TW9990(i2c);

    if (!s->addressed) {
        s->reg = data;
        s->addressed = true;
        return 0;
    }
    if (s->reg != REG_CAMERA) {
        s->regs[s->reg] = data;
        s->known[s->reg] = 1;
    }
    s->reg++;
    return 0;
}

static uint8_t tw_recv(I2CSlave *i2c)
{
    Tw9990State *s = TW9990(i2c);

    if (!s->known[s->reg]) {
        s->known[s->reg] = 1;
        qemu_log_mask(LOG_UNIMP, "tw9990: read %02x, reset value unknown\n",
                      s->reg);
    }
    return s->regs[s->reg++];
}

static void tw_reset_line(void *opaque, int n, int level)
{
    Tw9990State *s = opaque;

    s->running = level;
    if (!level) {
        tw_clear(s);
    }
}

static void tw_reset(DeviceState *dev)
{
    tw_clear(TW9990(dev));
    TW9990(dev)->running = true;        /* the pin is not driven: pulled up */
}

static void tw_init(Object *obj)
{
    qdev_init_gpio_in(DEVICE(obj), tw_reset_line, 1);
}

static const VMStateDescription tw_vmstate = {
    .name = TYPE_TW9990,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Tw9990State),
        VMSTATE_UINT8_ARRAY(regs, Tw9990State, 256),
        VMSTATE_UINT8_ARRAY(known, Tw9990State, 256),
        VMSTATE_UINT8(reg, Tw9990State),
        VMSTATE_BOOL(addressed, Tw9990State),
        VMSTATE_BOOL(running, Tw9990State),
        VMSTATE_END_OF_LIST()
    }
};

static void tw_class_init(ObjectClass *klass, void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = tw_event;
    sc->send = tw_send;
    sc->recv = tw_recv;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), tw_reset);
    DEVICE_CLASS(klass)->vmsd = &tw_vmstate;
}

DeviceState *tw9990_create(I2CBus *bus, uint8_t address)
{
    return DEVICE(i2c_slave_create_simple(bus, TYPE_TW9990, address));
}

static const TypeInfo tw_types[] = {
    {
        .name = TYPE_TW9990,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Tw9990State),
        .instance_init = tw_init,
        .class_init = tw_class_init,
    },
};

DEFINE_TYPES(tw_types)
