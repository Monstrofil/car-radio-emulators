/*
 * Power sequencing CPLD of the SYNC 3 board, I2C address 0x18 on I2C4.
 *
 * Registers as the firmware's dev-cpld and cpld programs use and name them:
 *   0x00, 0x01  version, major and minor (the updater compares it with the
 *               cpld_MY17.jpf of the package)
 *   0x10        USB charger: port 1 CD0, CD1, SMPS_EN, VBOOST in bits 0..3,
 *               port 2 in bits 4..7
 *   0x11        bit 0 WiLink antenna, 1 Bluetooth and 2 WLAN enable,
 *               3 GNSS receiver out of reset
 *   0x12        bit 0 audio codec out of reset
 *   0x13        bit 0 display power
 *   0x14        bits 0..1 video ADC power and reset
 * The switches are stored and read back; only display power and the WLAN enable
 * have an effect.
 * The programming interface of the chip (0x40) is not there, so an update of
 * the CPLD fails with an error.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sync3CpldState, SYNC3_CPLD)

#define CPLD_VERSION_MAJOR 0x00
#define CPLD_VERSION_MINOR 0x01
#define CPLD_DISPLAY       0x13
#define DISPLAY_ON         0x01
#define CPLD_RADIO         0x11
#define WLAN_ON            0x04

struct Sync3CpldState {
    I2CSlave parent_obj;
    qemu_irq display_power, wlan_power;
    uint16_t version;
    uint8_t regs[256];
    uint8_t pointer;
    bool have_pointer;
};

static int cpld_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        SYNC3_CPLD(i2c)->have_pointer = false;
    }
    return 0;
}

static int cpld_send(I2CSlave *i2c, uint8_t data)
{
    Sync3CpldState *s = SYNC3_CPLD(i2c);

    if (!s->have_pointer) {
        s->pointer = data;
        s->have_pointer = true;
        return 0;
    }
    qemu_log_mask(LOG_UNIMP, "cpld: write 0x%02x <- 0x%02x\n", s->pointer,
                  data);
    if (s->pointer > CPLD_VERSION_MINOR) {
        s->regs[s->pointer] = data;
    }
    if (s->pointer == CPLD_DISPLAY) {
        qemu_set_irq(s->display_power, data & DISPLAY_ON);
    } else if (s->pointer == CPLD_RADIO) {
        qemu_set_irq(s->wlan_power, !!(data & WLAN_ON));
    }
    s->pointer++;
    return 0;
}

static uint8_t cpld_recv(I2CSlave *i2c)
{
    Sync3CpldState *s = SYNC3_CPLD(i2c);

    return s->regs[s->pointer++];
}

static void cpld_reset(DeviceState *dev)
{
    Sync3CpldState *s = SYNC3_CPLD(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[CPLD_VERSION_MAJOR] = s->version >> 8;
    s->regs[CPLD_VERSION_MINOR] = s->version;
    s->pointer = 0;
    s->have_pointer = false;
    qemu_set_irq(s->display_power, 0);
    qemu_set_irq(s->wlan_power, 0);
}

static const VMStateDescription cpld_vmstate = {
    .name = TYPE_SYNC3_CPLD,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Sync3CpldState),
        VMSTATE_UINT8_ARRAY(regs, Sync3CpldState, 256),
        VMSTATE_UINT8(pointer, Sync3CpldState),
        VMSTATE_BOOL(have_pointer, Sync3CpldState),
        VMSTATE_END_OF_LIST()
    }
};

static void cpld_realize(DeviceState *dev, Error **errp)
{
    qdev_init_gpio_out_named(dev, &SYNC3_CPLD(dev)->display_power,
                             "display-power", 1);
    qdev_init_gpio_out_named(dev, &SYNC3_CPLD(dev)->wlan_power,
                             "wlan-power", 1);
}

static const Property cpld_properties[] = {
    /* 3.3: what this firmware's updater leaves in the CPLD of a MY17 board */
    DEFINE_PROP_UINT16("version", Sync3CpldState, version, 0x0303),
};

static void cpld_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    dc->realize = cpld_realize;
    device_class_set_legacy_reset(dc, cpld_reset);
    device_class_set_props(dc, cpld_properties);
    dc->vmsd = &cpld_vmstate;
    sc->event = cpld_event;
    sc->send = cpld_send;
    sc->recv = cpld_recv;
}

static const TypeInfo cpld_types[] = {
    {
        .name = TYPE_SYNC3_CPLD,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Sync3CpldState),
        .class_init = cpld_class_init,
    },
};

DEFINE_TYPES(cpld_types)
