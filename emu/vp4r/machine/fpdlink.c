/*
 * TI DS90UH925Q serializer and DS90UH926Q deserializer (FPD-Link III): video
 * for a display at the far end of a cable, and on the same cable an I2C bus
 * there and its interrupt line.
 *
 * From the public data sheets, SNLS336J and SNLS337M. The registers have the
 * reset values and writable bits of their tables; those that have an effect
 * here are the ones that let I2C transfers and the interrupt cross the cable.
 * The cable is always plugged in and the display always on. HDCP is not
 * modelled: its keys read as zero and authentication never completes. The
 * picture goes to QEMU's display directly, see vp4r_dss.c.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "fpdlink.h"

#define DESERIALIZER_ADDRESS    0x2c    /* the first of its ID pin's choices */

/* serializer registers */
#define SER_DEVICE_ID       0x00        /* address, bit 0: overrides the pin */
#define   ID_OVERRIDE       BIT(0)
#define FPD_RESET           0x01        /* the same in both chips */
#define   RESET_REGISTERS   BIT(1)
#define   RESET_KEEP        BIT(0)
#define SER_CONFIG          0x03
#define   PASS_THROUGH      BIT(3)
#define SER_DES_ID          0x06
#define   DES_ID_FROZEN     BIT(0)
#define SER_SLAVE_ID        0x07
#define SER_SLAVE_ALIAS     0x08
#define SER_I2C_CONTROL     0x17
#define   PASS_ALL          BIT(7)
#define SER_STS             0xc4
#define   STS_RX_INT        BIT(6)      /* level of INTB_IN */
#define SER_ICR             0xc6
#define SER_ISR             0xc7
#define   INT_RECEIVER      BIT(5)
#define   INT_GLOBAL        BIT(0)

typedef struct FpdRegister {
    uint8_t address, value, writable;
} FpdRegister;

static const FpdRegister ser_registers[] = {
    { SER_DEVICE_ID, 0x00, 0xff },
    { FPD_RESET, 0x00, 0x80 },
    { SER_CONFIG, 0xd2, 0xbb },
    { 0x04, 0x80, 0xaf },
    { 0x05, 0x00, 0x1f },
    { SER_DES_ID, DESERIALIZER_ADDRESS << 1, 0xff },    /* loaded by the link */
    { SER_SLAVE_ID, 0x00, 0xfe },
    { SER_SLAVE_ALIAS, 0x00, 0xfe },
    { 0x0c, 0x05, 0x00 },                               /* clock, link */
    { 0x0d, 0xa0, 0x0f },
    { 0x0e, 0x00, 0xff }, { 0x0f, 0x00, 0x9f }, { 0x10, 0x00, 0x99 },
    { 0x11, 0x00, 0x99 }, { 0x12, 0x00, 0x7f }, { 0x13, 0x10, 0x00 },
    { 0x14, 0x00, 0x06 }, { 0x16, 0xfe, 0xff },
    { SER_I2C_CONTROL, 0x5e, 0xbf },
    { 0x18, 0xa1, 0xff }, { 0x19, 0xa5, 0xff },
    { 0x64, 0x10, 0xf1 }, { 0x65, 0x00, 0x1f }, { 0x66, 0x00, 0xff },
    { 0x67, 0x00, 0xff },
    { 0xa0, 0x13, 0x00 }, { 0xc0, 0x00, 0x0f }, { 0xc2, 0x80, 0xff },
    { 0xc3, 0x00, 0x30 },
    { SER_STS, 0x28, 0x00 },                            /* receiver, locked */
    { SER_ICR, 0x00, 0xff },
    { 0xf0, '_', 0 }, { 0xf1, 'U', 0 }, { 0xf2, 'H', 0 }, { 0xf3, '9', 0 },
    { 0xf4, '2', 0 }, { 0xf5, '5', 0 },
};

static const FpdRegister des_registers[] = {
    { 0x00, DESERIALIZER_ADDRESS << 1, 0x00 },          /* cannot be moved */
    { FPD_RESET, 0x04, 0x84 },
    { 0x02, 0x00, 0xff }, { 0x03, 0xf0, 0x5d }, { 0x04, 0xfe, 0xff },
    { 0x05, 0x2e, 0xff }, { 0x06, 0x00, 0x5f }, { 0x07, 0x18, 0xff },
    { 0x08, 0x00, 0xfe }, { 0x09, 0x00, 0xfe }, { 0x0a, 0x00, 0xfe },
    { 0x0b, 0x00, 0xfe }, { 0x0c, 0x00, 0xfe }, { 0x0d, 0x00, 0xfe },
    { 0x0e, 0x00, 0xfe }, { 0x0f, 0x00, 0xfe }, { 0x10, 0x00, 0xfe },
    { 0x11, 0x00, 0xfe }, { 0x12, 0x00, 0xfe }, { 0x13, 0x10, 0xfe },
    { 0x14, 0x00, 0xfe }, { 0x15, 0x00, 0xfe }, { 0x16, 0x00, 0xfe },
    { 0x17, 0x00, 0xfe },
    { 0x1c, 0x03, 0x00 },                               /* signal, locked */
    { 0x1d, 0xa0, 0x0f }, { 0x1e, 0x00, 0xff }, { 0x1f, 0x00, 0x9f },
    { 0x20, 0x00, 0x99 }, { 0x21, 0x00, 0x99 }, { 0x22, 0x00, 0xff },
    { 0x23, 0x10, 0x80 }, { 0x24, 0x08, 0x0f }, { 0x26, 0x83, 0xff },
    { 0x27, 0x84, 0xff }, { 0x29, 0x00, 0xff }, { 0x2a, 0x00, 0xf0 },
    { 0x2b, 0x00, 0x81 }, { 0x2c, 0x00, 0x0f }, { 0x3a, 0x00, 0xf0 },
    { 0x41, 0x03, 0x1f }, { 0x44, 0x60, 0xef }, { 0x56, 0x08, 0x08 },
    { 0x64, 0x10, 0xf1 }, { 0x65, 0x00, 0x1f }, { 0x66, 0x00, 0xff },
    { 0x67, 0x00, 0xff }, { 0xc1, 0x00, 0x02 },
    { 0xf0, '_', 0 }, { 0xf1, 'U', 0 }, { 0xf2, 'H', 0 }, { 0xf3, '9', 0 },
    { 0xf4, '2', 0 }, { 0xf5, '6', 0 },
};

/* What both chips have: registers behind an address byte */
typedef struct FpdChip {
    uint8_t regs[256];
    uint8_t address;
    bool address_known;                 /* in this write transfer */
} FpdChip;

static const VMStateDescription fpd_chip_vmstate = {
    .name = "fpdlink-chip",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(regs, FpdChip, 256),
        VMSTATE_UINT8(address, FpdChip),
        VMSTATE_BOOL(address_known, FpdChip),
        VMSTATE_END_OF_LIST()
    }
};

static void fpd_registers_reset(FpdChip *c, const FpdRegister *table, int n)
{
    memset(c->regs, 0, sizeof(c->regs));
    for (int i = 0; i < n; i++) {
        c->regs[table[i].address] = table[i].value;
    }
}

static void fpd_event(FpdChip *c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        c->address_known = false;
    }
}

/* Returns whether "data" is a value for a register; its bits are then set. */
static bool fpd_send(FpdChip *c, const char *name, const FpdRegister *table,
                     int n, uint8_t data)
{
    if (!c->address_known) {
        c->address_known = true;
        c->address = data;
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (table[i].address == c->address) {
            c->regs[c->address] = (c->regs[c->address] & ~table[i].writable) |
                                  (data & table[i].writable);
            return true;
        }
    }
    qemu_log_mask(LOG_UNIMP, "%s: write 0x%02x to register 0x%02x\n", name,
                  data, c->address);
    return true;
}

/* ------------------------------------------------------------------------
 * Serializer
 */
OBJECT_DECLARE_SIMPLE_TYPE(Ds90uh925State, DS90UH925)

struct Ds90uh925State {
    I2CSlave parent_obj;
    FpdChip chip;
    I2CBus *display;                    /* the bus at the other end */
    qemu_irq intb;                      /* low while an interrupt waits */
    bool intb_in;                       /* level at the deserializer */
};

static void ser_update(Ds90uh925State *s)
{
    uint8_t *regs = s->chip.regs;
    uint8_t enabled = regs[SER_ISR] & regs[SER_ICR] & INT_RECEIVER;

    regs[SER_ISR] = (regs[SER_ISR] & INT_RECEIVER) |
                    (enabled ? INT_GLOBAL : 0);
    qemu_set_irq(s->intb, !(enabled && (regs[SER_ICR] & INT_GLOBAL)));
}

static void ser_intb_in(void *opaque, int n, int level)
{
    Ds90uh925State *s = opaque;

    if (s->intb_in && !level) {
        s->chip.regs[SER_ISR] |= INT_RECEIVER;
    }
    s->intb_in = level;
    ser_update(s);
}

static uint8_t ser_address(Ds90uh925State *s)
{
    uint8_t id = s->chip.regs[SER_DEVICE_ID];

    return id & ID_OVERRIDE ? id >> 1 : I2C_SLAVE(s)->address;
}

/* The address at the other end for one on this side, or -1 */
static int ser_remote_address(Ds90uh925State *s, uint8_t address)
{
    uint8_t *regs = s->chip.regs;

    if (address == 0) {
        return -1;
    }
    if (address == regs[SER_DES_ID] >> 1) {
        return DESERIALIZER_ADDRESS;
    }
    if (address == regs[SER_SLAVE_ALIAS] >> 1 &&
        (regs[SER_CONFIG] & PASS_THROUGH)) {
        return regs[SER_SLAVE_ID] >> 1;
    }
    /* a deserializer with another ID answers to that one only */
    if ((regs[SER_I2C_CONTROL] & PASS_ALL) && address != DESERIALIZER_ADDRESS) {
        return address;
    }
    return -1;
}

static bool ser_match(I2CSlave *candidate, uint8_t address, bool broadcast,
                      I2CNodeList *current_devs)
{
    Ds90uh925State *s = DS90UH925(candidate);
    int remote;

    if (address == ser_address(s) && !broadcast) {
        I2CNode *node = g_new(struct I2CNode, 1);

        node->elt = candidate;
        QLIST_INSERT_HEAD(current_devs, node, next);
        return true;
    }
    remote = broadcast ? -1 : ser_remote_address(s, address);
    return remote >= 0 && i2c_scan_bus(s->display, remote, false, current_devs);
}

static int ser_event(I2CSlave *slave, enum i2c_event event)
{
    fpd_event(&DS90UH925(slave)->chip, event);
    return 0;
}

static uint8_t ser_recv(I2CSlave *slave)
{
    Ds90uh925State *s = DS90UH925(slave);
    uint8_t *regs = s->chip.regs, value;

    switch (s->chip.address) {
    case SER_DEVICE_ID:
        return ser_address(s) << 1 | (regs[SER_DEVICE_ID] & ID_OVERRIDE);
    case SER_STS:
        return regs[SER_STS] | (s->intb_in ? STS_RX_INT : 0);
    case SER_ISR:                       /* reading releases the line */
        value = regs[SER_ISR];
        regs[SER_ISR] = 0;
        ser_update(s);
        return value;
    default:
        return regs[s->chip.address];
    }
}

static void ser_reset_registers(Ds90uh925State *s)
{
    fpd_registers_reset(&s->chip, ser_registers, ARRAY_SIZE(ser_registers));
    ser_update(s);
}

static int ser_send(I2CSlave *slave, uint8_t data)
{
    Ds90uh925State *s = DS90UH925(slave);

    if (!fpd_send(&s->chip, TYPE_DS90UH925, ser_registers,
                  ARRAY_SIZE(ser_registers), data)) {
        return 0;
    }
    if (s->chip.address == FPD_RESET && (data & RESET_REGISTERS)) {
        ser_reset_registers(s);
    } else if (s->chip.address == SER_DES_ID && !(data & DES_ID_FROZEN)) {
        s->chip.regs[SER_DES_ID] = DESERIALIZER_ADDRESS << 1;
    }
    ser_update(s);
    return 0;
}

static void ser_reset(DeviceState *dev)
{
    Ds90uh925State *s = DS90UH925(dev);

    s->chip.address = 0;
    s->chip.address_known = false;
    s->intb_in = true;
    ser_reset_registers(s);
}

static void ser_realize(DeviceState *dev, Error **errp)
{
    Ds90uh925State *s = DS90UH925(dev);

    s->display = i2c_init_bus(dev, "display");
    s->intb_in = true;
    qdev_init_gpio_in(dev, ser_intb_in, 1);
    qdev_init_gpio_out(dev, &s->intb, 1);
}

/* Like i2c_slave_post_load(), for a device behind this one */
static int ser_post_load(void *opaque, int version_id)
{
    I2CSlave *slave = opaque;
    I2CBus *bus = I2C_BUS(qdev_get_parent_bus(DEVICE(slave)));

    if (QLIST_EMPTY(&bus->current_devs) &&
        bus->saved_address != slave->address && bus->saved_address < 0x80) {
        ser_match(slave, bus->saved_address, false, &bus->current_devs);
    }
    return 0;
}

static const VMStateDescription ser_vmstate = {
    .name = TYPE_DS90UH925,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ser_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Ds90uh925State),
        VMSTATE_STRUCT(chip, Ds90uh925State, 1, fpd_chip_vmstate, FpdChip),
        VMSTATE_BOOL(intb_in, Ds90uh925State),
        VMSTATE_END_OF_LIST()
    }
};

static void ser_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *slave = I2C_SLAVE_CLASS(klass);

    dc->realize = ser_realize;
    dc->vmsd = &ser_vmstate;
    dc->user_creatable = false;         /* fpdlink_create() wires it */
    device_class_set_legacy_reset(dc, ser_reset);
    slave->event = ser_event;
    slave->recv = ser_recv;
    slave->send = ser_send;
    slave->match_and_add = ser_match;
}

/* ------------------------------------------------------------------------
 * Deserializer: here only its registers. Its INTB_IN pin goes to the
 * serializer's model without a stop.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Ds90uh926State, DS90UH926)

struct Ds90uh926State {
    I2CSlave parent_obj;
    FpdChip chip;
};

static int des_event(I2CSlave *slave, enum i2c_event event)
{
    fpd_event(&DS90UH926(slave)->chip, event);
    return 0;
}

static uint8_t des_recv(I2CSlave *slave)
{
    FpdChip *c = &DS90UH926(slave)->chip;

    return c->regs[c->address];
}

static int des_send(I2CSlave *slave, uint8_t data)
{
    FpdChip *c = &DS90UH926(slave)->chip;

    if (fpd_send(c, TYPE_DS90UH926, des_registers, ARRAY_SIZE(des_registers),
                 data) &&
        c->address == FPD_RESET && (data & RESET_REGISTERS)) {
        fpd_registers_reset(c, des_registers, ARRAY_SIZE(des_registers));
    }
    return 0;
}

static void des_reset(DeviceState *dev)
{
    FpdChip *c = &DS90UH926(dev)->chip;

    c->address = 0;
    c->address_known = false;
    fpd_registers_reset(c, des_registers, ARRAY_SIZE(des_registers));
}

static const VMStateDescription des_vmstate = {
    .name = TYPE_DS90UH926,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Ds90uh926State),
        VMSTATE_STRUCT(chip, Ds90uh926State, 1, fpd_chip_vmstate, FpdChip),
        VMSTATE_END_OF_LIST()
    }
};

static void des_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *slave = I2C_SLAVE_CLASS(klass);

    dc->vmsd = &des_vmstate;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, des_reset);
    slave->event = des_event;
    slave->recv = des_recv;
    slave->send = des_send;
}

static const TypeInfo fpdlink_types[] = {
    {
        .name = TYPE_DS90UH925,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Ds90uh925State),
        .class_init = ser_class_init,
    }, {
        .name = TYPE_DS90UH926,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Ds90uh926State),
        .class_init = des_class_init,
    },
};

DEFINE_TYPES(fpdlink_types)

I2CBus *fpdlink_create(I2CBus *bus, uint8_t address, qemu_irq intb,
                       qemu_irq *intb_in)
{
    Ds90uh925State *s = DS90UH925(i2c_slave_create_simple(bus, TYPE_DS90UH925,
                                                          address));

    qdev_connect_gpio_out(DEVICE(s), 0, intb);
    i2c_slave_create_simple(s->display, TYPE_DS90UH926, DESERIALIZER_ADDRESS);
    *intb_in = qdev_get_gpio_in(DEVICE(s), 0);
    return s->display;
}
