/*
 * Apple's authentication coprocessor on I2C4 (the firmware's /dev/i2c3, 0x10):
 * its version register and nothing else.
 *
 * "cpld iap version" reads register 0 at each start and knows two values: 3 is
 * a 2.0B, 5 a 2.0C. Which one a unit has is not known; 5 is the newer. Without
 * an answer the start of USB waits six seconds longer than in a car, and
 * MediaService gives up before the USB services are there.
 *
 * Certificate and signatures need the key in a real chip: such reads fail, and
 * no iPhone will accept this one.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sync3AppleIcState, SYNC3_APPLEIC)

struct Sync3AppleIcState {
    I2CSlave parent_obj;
    uint8_t pointer;
};

static int appleic_event(I2CSlave *i2c, enum i2c_event event)
{
    Sync3AppleIcState *s = SYNC3_APPLEIC(i2c);

    if (event == I2C_START_RECV && s->pointer != 0) {
        qemu_log_mask(LOG_UNIMP, "appleic: read of register 0x%02x refused\n",
                      s->pointer);
        return -1;
    }
    return 0;
}

static int appleic_send(I2CSlave *i2c, uint8_t data)
{
    SYNC3_APPLEIC(i2c)->pointer = data;
    return 0;
}

static uint8_t appleic_recv(I2CSlave *i2c)
{
    return 5;
}

static const VMStateDescription appleic_vmstate = {
    .name = TYPE_SYNC3_APPLEIC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Sync3AppleIcState),
        VMSTATE_UINT8(pointer, Sync3AppleIcState),
        VMSTATE_END_OF_LIST()
    }
};

static void appleic_class_init(ObjectClass *klass, void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = appleic_event;
    sc->send = appleic_send;
    sc->recv = appleic_recv;
    DEVICE_CLASS(klass)->vmsd = &appleic_vmstate;
}

static const TypeInfo appleic_types[] = {
    {
        .name = TYPE_SYNC3_APPLEIC,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Sync3AppleIcState),
        .class_init = appleic_class_init,
    },
};

DEFINE_TYPES(appleic_types)
