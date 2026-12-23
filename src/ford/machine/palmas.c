/*
 * TI Palmas family PMIC (TWL6035/TWL6037) as companion of the OMAP5432.
 *
 * Three register pages sit at I2C addresses 0x48..0x4a on I2C1. The SoC's
 * voltage controller reaches the SMPS voltage registers through address 0x12
 * on its own bus. Registers without a function here keep what is written to
 * them; reading one that nobody wrote is logged, because its value comes from
 * the OTP memory of the real chip.
 *
 * Register map: Linux include/linux/mfd/palmas.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(PalmasState, PALMAS)

#define PALMAS_ADDRESS 0x48
#define PALMAS_PAGES   3

struct PalmasState {
    I2CSlave parent_obj;
    uint8_t regs[PALMAS_PAGES][256];
    uint8_t written[PALMAS_PAGES][256 / 8];
    uint8_t page, pointer;
    bool have_pointer;
};

static bool palmas_match(I2CSlave *candidate, uint8_t address, bool broadcast,
                         I2CNodeList *current_devs)
{
    PalmasState *s = PALMAS(candidate);
    I2CNode *node;

    if (address < PALMAS_ADDRESS || address >= PALMAS_ADDRESS + PALMAS_PAGES) {
        return false;
    }
    s->page = address - PALMAS_ADDRESS;
    node = g_new(struct I2CNode, 1);
    node->elt = candidate;
    QLIST_INSERT_HEAD(current_devs, node, next);
    return true;
}

static int palmas_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        PALMAS(i2c)->have_pointer = false;
    }
    return 0;
}

static void palmas_store(PalmasState *s, uint8_t page, uint8_t reg,
                         uint8_t value)
{
    s->regs[page][reg] = value;
    s->written[page][reg / 8] |= 1 << (reg % 8);
}

static int palmas_send(I2CSlave *i2c, uint8_t data)
{
    PalmasState *s = PALMAS(i2c);

    if (!s->have_pointer) {
        s->pointer = data;
        s->have_pointer = true;
        return 0;
    }
    qemu_log_mask(LOG_UNIMP, "palmas: write 0x%02x:0x%02x <- 0x%02x\n",
                  PALMAS_ADDRESS + s->page, s->pointer, data);
    palmas_store(s, s->page, s->pointer++, data);
    return 0;
}

static uint8_t palmas_recv(I2CSlave *i2c)
{
    PalmasState *s = PALMAS(i2c);
    uint8_t reg = s->pointer++;

    if (!(s->written[s->page][reg / 8] & (1 << (reg % 8)))) {
        qemu_log_mask(LOG_UNIMP, "palmas: read 0x%02x:0x%02x before any write\n",
                      PALMAS_ADDRESS + s->page, reg);
    }
    return s->regs[s->page][reg];
}

/* A write by the PRM voltage controller: SMPS voltages on page 0. */
void palmas_dvs_write(DeviceState *dev, uint8_t reg, uint8_t value)
{
    qemu_log_mask(LOG_UNIMP, "palmas: voltage controller 0x%02x <- 0x%02x\n",
                  reg, value);
    palmas_store(PALMAS(dev), 0, reg, value);
}

static void palmas_reset(DeviceState *dev)
{
    PalmasState *s = PALMAS(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->written, 0, sizeof(s->written));
    s->page = s->pointer = 0;
    s->have_pointer = false;
}

static const VMStateDescription palmas_vmstate = {
    .name = TYPE_PALMAS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, PalmasState),
        VMSTATE_UINT8_2DARRAY(regs, PalmasState, PALMAS_PAGES, 256),
        VMSTATE_UINT8_2DARRAY(written, PalmasState, PALMAS_PAGES, 256 / 8),
        VMSTATE_UINT8(page, PalmasState),
        VMSTATE_UINT8(pointer, PalmasState),
        VMSTATE_BOOL(have_pointer, PalmasState),
        VMSTATE_END_OF_LIST()
    }
};

static void palmas_class_init(ObjectClass *klass, void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->match_and_add = palmas_match;
    sc->event = palmas_event;
    sc->send = palmas_send;
    sc->recv = palmas_recv;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), palmas_reset);
    DEVICE_CLASS(klass)->vmsd = &palmas_vmstate;
}

static const TypeInfo palmas_types[] = {
    {
        .name = TYPE_PALMAS,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(PalmasState),
        .class_init = palmas_class_init,
    },
};

DEFINE_TYPES(palmas_types)
