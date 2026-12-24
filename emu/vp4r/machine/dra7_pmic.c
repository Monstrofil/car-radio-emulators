/*
 * TPS659038 power controller: a register file behind its four I2C addresses.
 * Boot loader and frequency scaling write SMPS voltages; nothing here acts on
 * them. A register that is read before it was written reads as zero and is
 * logged, because its reset value is not modelled.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "dra7_pmic.h"

OBJECT_DECLARE_SIMPLE_TYPE(Dra7PmicState, DRA7_PMIC)

struct Dra7PmicState {
    I2CSlave parent_obj;
    uint8_t regs[256], known[256];
    uint8_t reg;
    bool addressed;             /* the register number was sent */
};

static int pmic_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        DRA7_PMIC(i2c)->addressed = false;
    }
    return 0;
}

static int pmic_send(I2CSlave *i2c, uint8_t data)
{
    Dra7PmicState *s = DRA7_PMIC(i2c);

    if (!s->addressed) {
        s->reg = data;
        s->addressed = true;
        return 0;
    }
    qemu_log_mask(LOG_UNIMP, "pmic %02x: write %02x <- %02x\n", i2c->address,
                  s->reg, data);
    s->known[s->reg] = 1;
    s->regs[s->reg++] = data;
    return 0;
}

static uint8_t pmic_recv(I2CSlave *i2c)
{
    Dra7PmicState *s = DRA7_PMIC(i2c);

    if (!s->known[s->reg]) {
        s->known[s->reg] = 1;
        qemu_log_mask(LOG_UNIMP, "pmic %02x: read %02x, reset value unknown\n",
                      i2c->address, s->reg);
    }
    return s->regs[s->reg++];
}

static void pmic_reset(DeviceState *dev)
{
    Dra7PmicState *s = DRA7_PMIC(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->known, 0, sizeof(s->known));
    s->reg = 0;
    s->addressed = false;
}

static const VMStateDescription pmic_vmstate = {
    .name = TYPE_DRA7_PMIC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Dra7PmicState),
        VMSTATE_UINT8_ARRAY(regs, Dra7PmicState, 256),
        VMSTATE_UINT8_ARRAY(known, Dra7PmicState, 256),
        VMSTATE_UINT8(reg, Dra7PmicState),
        VMSTATE_BOOL(addressed, Dra7PmicState),
        VMSTATE_END_OF_LIST()
    }
};

static void pmic_class_init(ObjectClass *klass, void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = pmic_event;
    sc->send = pmic_send;
    sc->recv = pmic_recv;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), pmic_reset);
    DEVICE_CLASS(klass)->vmsd = &pmic_vmstate;
}

void dra7_pmic_create(I2CBus *bus)
{
    for (uint8_t address = 0x58; address <= 0x5b; address++) {
        i2c_slave_create_simple(bus, TYPE_DRA7_PMIC, address);
    }
}

static const TypeInfo pmic_types[] = {
    {
        .name = TYPE_DRA7_PMIC,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Dra7PmicState),
        .class_init = pmic_class_init,
    },
};

DEFINE_TYPES(pmic_types)
