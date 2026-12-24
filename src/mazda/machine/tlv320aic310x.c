/*
 * TI TLV320AIC310x audio codec, control interface
 *
 * The register file behind I2C: page select, address auto-increment, software
 * reset and the power-on values. Source: TI data sheet and the register
 * defaults in Linux, sound/soc/codecs/tlv320aic3x.c. No sound is produced.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_TLV320AIC310X "tlv320aic310x"
OBJECT_DECLARE_SIMPLE_TYPE(Aic310xState, TLV320AIC310X)

struct Aic310xState {
    I2CSlave parent_obj;

    uint8_t reg[2][128];
    bool written[2][128];
    uint8_t page;
    uint8_t address;
    bool addressed;             /* the first byte of a write has arrived */
};

static const struct { uint8_t reg, value; } power_on[] = {
    { 3, 0x10 }, { 4, 0x04 }, { 11, 0x01 }, { 15, 0x80 }, { 16, 0x80 },
    { 17, 0xff }, { 18, 0xff }, { 19, 0x78 }, { 20, 0x78 }, { 21, 0x78 },
    { 22, 0x78 }, { 23, 0x78 }, { 24, 0x78 }, { 27, 0xfe }, { 30, 0xfe },
    { 32, 0x18 }, { 33, 0x18 }, { 43, 0x80 }, { 44, 0x80 }, { 51, 0x04 },
    { 58, 0x04 }, { 65, 0x04 }, { 72, 0x04 }, { 102, 0x02 },
};

static void aic310x_reset_registers(Aic310xState *s)
{
    memset(s->reg, 0, sizeof(s->reg));
    memset(s->written, 0, sizeof(s->written));
    for (int i = 0; i < ARRAY_SIZE(power_on); i++) {
        s->reg[0][power_on[i].reg] = power_on[i].value;
    }
    s->page = 0;
}

static int aic310x_event(I2CSlave *i2c, enum i2c_event event)
{
    Aic310xState *s = TLV320AIC310X(i2c);

    if (event == I2C_START_SEND) {
        s->addressed = false;
    }
    return 0;
}

static int aic310x_send(I2CSlave *i2c, uint8_t data)
{
    Aic310xState *s = TLV320AIC310X(i2c);
    uint8_t r;

    if (!s->addressed) {
        s->address = data & 0x7f;
        s->addressed = true;
        return 0;
    }
    r = s->address;
    s->address = (r + 1) & 0x7f;
    if (r == 0) {
        s->page = data & 1;
    } else if (s->page == 0 && r == 1 && (data & 0x80)) {
        aic310x_reset_registers(s);
    } else {
        s->reg[s->page][r] = data;
        s->written[s->page][r] = true;
    }
    return 0;
}

static uint8_t aic310x_recv(I2CSlave *i2c)
{
    Aic310xState *s = TLV320AIC310X(i2c);
    uint8_t r = s->address;

    s->address = (r + 1) & 0x7f;
    if (r == 0) {
        return s->page;
    }
    /* flags and power states, and the filter coefficients of page 1 */
    if (s->page ? !s->written[1][r] : r == 13 || r == 36 ||
                                      (r >= 94 && r <= 97)) {
        qemu_log_mask(LOG_UNIMP, "aic310x: page %d register %d is not "
                      "modelled, reads 0x%02x\n", s->page, r,
                      s->reg[s->page][r]);
    }
    return s->reg[s->page][r];
}

static void aic310x_reset(DeviceState *dev)
{
    Aic310xState *s = TLV320AIC310X(dev);

    aic310x_reset_registers(s);
    s->address = 0;
    s->addressed = false;
}

static void aic310x_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    dc->desc = "TLV320AIC310x audio codec, registers only";
    device_class_set_legacy_reset(dc, aic310x_reset);
    k->event = aic310x_event;
    k->send = aic310x_send;
    k->recv = aic310x_recv;
}

static const TypeInfo aic310x_info = {
    .name = TYPE_TLV320AIC310X,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Aic310xState),
    .class_init = aic310x_class_init,
};

static void aic310x_register(void)
{
    type_register_static(&aic310x_info);
}
type_init(aic310x_register)
