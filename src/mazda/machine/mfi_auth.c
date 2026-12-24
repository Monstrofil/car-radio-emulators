/*
 * Authentication coprocessor for Apple accessories, without its secret.
 *
 * The CMU has this chip on I2C3 at address 0x10. Its certificate and private
 * key exist only inside of a real chip and are not emulated: the certificate
 * has no length, a request to sign reports an error, so an Apple device will
 * refuse this unit. The stock driver (i2c_session.ko) needs the chip to be
 * there: it reads register 0, the device version, and expects 5. Without an
 * answer the services for all USB media do not start. The registers are known
 * from public descriptions only; each access but the version is logged.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_MFI_AUTH "mfi-auth"
OBJECT_DECLARE_SIMPLE_TYPE(MfiAuthState, MFI_AUTH)

enum { DEVICE_VERSION = 0x00, CONTROL_STATUS = 0x10 };

#define VERSION       5
#define STATUS_ERROR  0x80

struct MfiAuthState {
    I2CSlave parent_obj;
    uint8_t reg;
    uint8_t position;           /* in a register of several bytes */
    bool addressed;
    bool failed;                /* a request to sign has been refused */
};

static int mfi_event(I2CSlave *i2c, enum i2c_event event)
{
    MfiAuthState *s = MFI_AUTH(i2c);

    s->position = 0;
    if (event == I2C_START_SEND) {
        s->addressed = false;
    }
    return 0;
}

static int mfi_send(I2CSlave *i2c, uint8_t data)
{
    MfiAuthState *s = MFI_AUTH(i2c);

    if (!s->addressed) {
        s->addressed = true;
        s->reg = data;
        return 0;
    }
    if (s->position == 0) {
        qemu_log_mask(LOG_UNIMP, "mfi-auth: write to register 0x%02x\n",
                      s->reg);
    }
    if (s->reg == CONTROL_STATUS && s->position == 0 && data) {
        s->failed = true;
    }
    s->position = MIN(s->position + 1, 0xff);
    return 0;
}

static uint8_t mfi_recv(I2CSlave *i2c)
{
    MfiAuthState *s = MFI_AUTH(i2c);
    uint8_t position = s->position;

    s->position = MIN(s->position + 1, 0xff);
    if (position == 0 && s->reg == DEVICE_VERSION) {
        return VERSION;
    }
    if (position == 0) {
        qemu_log_mask(LOG_UNIMP, "mfi-auth: read of register 0x%02x\n",
                      s->reg);
        if (s->reg == CONTROL_STATUS && s->failed) {
            return STATUS_ERROR;
        }
    }
    return 0;
}

static void mfi_reset(DeviceState *dev)
{
    MfiAuthState *s = MFI_AUTH(dev);

    s->reg = s->position = 0;
    s->addressed = s->failed = false;
}

static void mfi_class_init(ObjectClass *klass, void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    DEVICE_CLASS(klass)->desc = "Apple accessory authentication chip, "
                                "without certificate and key";
    device_class_set_legacy_reset(DEVICE_CLASS(klass), mfi_reset);
    k->event = mfi_event;
    k->send = mfi_send;
    k->recv = mfi_recv;
}

static const TypeInfo mfi_info = {
    .name = TYPE_MFI_AUTH,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(MfiAuthState),
    .class_init = mfi_class_init,
};

static void mfi_register(void)
{
    type_register_static(&mfi_info);
}
type_init(mfi_register)
