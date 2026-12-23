/*
 * The display side of the SYNC 3 board on I2C3: the FPD-Link III serializer on
 * the board, and in the display module, reached over the link, the deserializer
 * and the module's microcontroller (second generation modules).
 *
 * What is known comes from the firmware's disp_rsrmgr and from the data sheets
 * of TI's DS90UB925Q and DS90UB926Q, whose registers it uses:
 *
 *   serializer     0x14 by strap; disp_rsrmgr resets it, then writes its device
 *                  ID register and goes on at 0x15. 0x0c general status: bit 0
 *                  link, bit 2 pixel clock. 0xc6/0xc7 interrupt control and
 *                  status; INTB is low until the status is read.
 *   deserializer   0x35. 0x1c general status: bit 0 lock.
 *   module         0x71. The first byte of an answer repeats the register.
 *                  0 status: byte 2 bits 0-1 touch controller running, bit 2
 *                  display on; 1 module type; 2 backlight; 4 display enable;
 *                  0x30 interrupt cause: bit 0 status change, bit 1 buttons.
 *
 * Other registers of the module (part numbers, serial number) are not known:
 * they read as 0xff, and every such read is logged.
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

OBJECT_DECLARE_SIMPLE_TYPE(Sync3DisplayState, SYNC3_DISPLAY)

#define SER_STRAP_ADDRESS  0x14
#define SER_ID             0x00
#define SER_RESET          0x01
#define   SER_RESET_ALL    0x02
#define SER_STATUS         0x0c
#define   SER_LINK         0x01
#define   SER_PCLK         0x04
#define SER_ICR            0xc6
#define SER_ISR            0xc7
#define   ICR_RX_INT       0x20
#define   ICR_ENABLE       0x01

#define DES_ADDRESS        0x35
#define DES_STATUS         0x1c
#define   DES_LOCK         0x01

#define MODULE_ADDRESS     0x71
#define MODULE_STATUS      0x00
#define   STATUS_TOUCH     0x01         /* of byte 2 */
#define   STATUS_ON        0x04
#define MODULE_TYPE        0x01
#define MODULE_DSR         0x03
#define MODULE_ENABLE      0x04
#define MODULE_BUTTONS     0x07
#define MODULE_CAUSE       0x30

enum { SERIALIZER, DESERIALIZER, MODULE, CHIPS };

struct Sync3DisplayState {
    I2CSlave parent_obj;
    qemu_irq intb;                      /* to the SoC, active low */
    qemu_irq touch_power;
    uint8_t type;
    uint8_t regs[CHIPS][256];
    uint8_t chip, pointer, position;
    bool have_pointer;
    bool power, pclk, touch_chg;
};

static void display_update_intb(Sync3DisplayState *s)
{
    const uint8_t *ser = s->regs[SERIALIZER];

    qemu_set_irq(s->intb, !((ser[SER_ICR] & ICR_ENABLE) &&
                            (ser[SER_ISR] & ser[SER_ICR] & ICR_RX_INT)));
}

static void serializer_reset(Sync3DisplayState *s)
{
    memset(s->regs[SERIALIZER], 0, 256);
    s->regs[SERIALIZER][SER_ID] = SER_STRAP_ADDRESS << 1;
    display_update_intb(s);
}

static void module_reset(Sync3DisplayState *s)
{
    memset(s->regs[DESERIALIZER], 0, 256);
    memset(s->regs[MODULE], 0, 256);
}

static bool display_match(I2CSlave *candidate, uint8_t address, bool broadcast,
                          I2CNodeList *current_devs)
{
    Sync3DisplayState *s = SYNC3_DISPLAY(candidate);
    I2CNode *node;

    if (broadcast) {
        return false;
    }
    if (address == s->regs[SERIALIZER][SER_ID] >> 1) {
        s->chip = SERIALIZER;
    } else if (s->power && address == DES_ADDRESS) {
        s->chip = DESERIALIZER;
    } else if (s->power && address == MODULE_ADDRESS) {
        s->chip = MODULE;
    } else {
        return false;
    }
    node = g_new(I2CNode, 1);
    node->elt = candidate;
    QLIST_INSERT_HEAD(current_devs, node, next);
    return true;
}

static int display_event(I2CSlave *i2c, enum i2c_event event)
{
    Sync3DisplayState *s = SYNC3_DISPLAY(i2c);

    if (event == I2C_START_SEND) {
        s->have_pointer = false;
    } else if (event == I2C_START_RECV) {
        s->position = 0;
    }
    return 0;
}

static int display_send(I2CSlave *i2c, uint8_t data)
{
    static const char *const names[] = { "serializer", "deserializer",
                                         "module" };
    Sync3DisplayState *s = SYNC3_DISPLAY(i2c);
    uint8_t reg = s->pointer;

    if (!s->have_pointer) {
        s->pointer = data;
        s->have_pointer = true;
        return 0;
    }
    if (s->regs[s->chip][reg] != data) {
        qemu_log_mask(LOG_UNIMP, "display: %s 0x%02x <- 0x%02x\n",
                      names[s->chip], reg, data);
    }
    s->regs[s->chip][reg] = data;
    s->pointer++;
    if (s->chip == SERIALIZER) {
        if (reg == SER_RESET && (data & SER_RESET_ALL)) {
            serializer_reset(s);
        }
        display_update_intb(s);
    }
    return 0;
}

static uint8_t module_recv(Sync3DisplayState *s)
{
    uint8_t position = s->position;
    bool on = s->regs[MODULE][MODULE_ENABLE] == 3 && s->pclk;

    s->position = MIN(position + 1, 255);
    if (position == 0) {
        return s->pointer;
    }
    switch (s->pointer) {
    case MODULE_STATUS:
        return position == 2 ? STATUS_TOUCH | (on ? STATUS_ON : 0) : 0;
    case MODULE_TYPE:
        return position == 1 ? s->type : 0;
    case MODULE_DSR: case MODULE_BUTTONS: case MODULE_CAUSE:
        return 0;
    default:
        if (position == 1) {
            qemu_log_mask(LOG_UNIMP, "display: module register 0x%02x is not "
                          "known\n", s->pointer);
        }
        return 0xff;
    }
}

static uint8_t display_recv(I2CSlave *i2c)
{
    Sync3DisplayState *s = SYNC3_DISPLAY(i2c);
    uint8_t reg, value;

    if (s->chip == MODULE) {
        return module_recv(s);
    }
    reg = s->pointer++;
    value = s->regs[s->chip][reg];
    if (s->chip == DESERIALIZER) {
        return reg == DES_STATUS && s->pclk ? value | DES_LOCK : value;
    }
    if (reg == SER_STATUS) {
        value = (s->power ? SER_LINK : 0) | (s->pclk ? SER_PCLK : 0);
    } else if (reg == SER_ISR) {
        s->regs[SERIALIZER][SER_ISR] = 0;
        display_update_intb(s);
    }
    return value;
}

static void display_set_power(void *opaque, int n, int level)
{
    Sync3DisplayState *s = opaque;

    if (s->power != !!level) {
        qemu_log_mask(LOG_UNIMP, "display: power %s\n", level ? "on" : "off");
        s->power = level;
        module_reset(s);
        qemu_set_irq(s->touch_power, level);
    }
}

static void display_set_pclk(void *opaque, int n, int level)
{
    SYNC3_DISPLAY(opaque)->pclk = level;
}

/* The touch controller's CHG line drives INTB_IN: a falling edge is latched. */
static void display_set_touch(void *opaque, int n, int level)
{
    Sync3DisplayState *s = opaque;

    if (s->power && s->touch_chg && !level) {
        s->regs[SERIALIZER][SER_ISR] |= ICR_RX_INT;
        display_update_intb(s);
    }
    s->touch_chg = level;
}

static void display_reset(DeviceState *dev)
{
    Sync3DisplayState *s = SYNC3_DISPLAY(dev);

    serializer_reset(s);
    module_reset(s);
    s->chip = s->pointer = s->position = 0;
    s->have_pointer = false;
}

static const VMStateDescription display_vmstate = {
    .name = TYPE_SYNC3_DISPLAY,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Sync3DisplayState),
        VMSTATE_UINT8_2DARRAY(regs, Sync3DisplayState, CHIPS, 256),
        VMSTATE_UINT8(chip, Sync3DisplayState),
        VMSTATE_UINT8(pointer, Sync3DisplayState),
        VMSTATE_UINT8(position, Sync3DisplayState),
        VMSTATE_BOOL(have_pointer, Sync3DisplayState),
        VMSTATE_BOOL(power, Sync3DisplayState),
        VMSTATE_BOOL(pclk, Sync3DisplayState),
        VMSTATE_BOOL(touch_chg, Sync3DisplayState),
        VMSTATE_END_OF_LIST()
    }
};

static void display_realize(DeviceState *dev, Error **errp)
{
    Sync3DisplayState *s = SYNC3_DISPLAY(dev);

    s->touch_chg = true;
    qdev_init_gpio_out_named(dev, &s->intb, "intb", 1);
    qdev_init_gpio_out_named(dev, &s->touch_power, "touch-power", 1);
    qdev_init_gpio_in_named(dev, display_set_power, "power", 1);
    qdev_init_gpio_in_named(dev, display_set_pclk, "pclk", 1);
    qdev_init_gpio_in_named(dev, display_set_touch, "touch-chg", 1);
}

static const Property display_properties[] = {
    /* 0x0c: 8 inch 800x480 module of 2017 ("SDM8_SHARP_0xC") */
    DEFINE_PROP_UINT8("module-type", Sync3DisplayState, type, 0x0c),
};

static void display_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    dc->realize = display_realize;
    device_class_set_legacy_reset(dc, display_reset);
    device_class_set_props(dc, display_properties);
    dc->vmsd = &display_vmstate;
    sc->match_and_add = display_match;
    sc->event = display_event;
    sc->send = display_send;
    sc->recv = display_recv;
}

static const TypeInfo display_types[] = {
    {
        .name = TYPE_SYNC3_DISPLAY,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Sync3DisplayState),
        .class_init = display_class_init,
    },
};

DEFINE_TYPES(display_types)
