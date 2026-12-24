/*
 * An invented telephone on USB that knows the Android Open Accessory protocol,
 * version 2.0, as far as Google documents it for makers of accessories:
 * https://source.android.com/docs/core/interaction/accessories/aoa
 *
 * It begins as a telephone that only charges. The three requests of the
 * protocol (51: which version, 52: who are you, 53: start) make it leave the
 * bus and come back as an accessory device, 18d1:2d00, with one bulk pipe in
 * each direction.
 *
 * What an application says on those pipes is not part of that protocol. Android
 * Auto's own language is not published: this device logs the begin of what
 * arrives and answers nothing. There is no application in it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/usb.h"
#include "migration/vmstate.h"
#include "../../usb/desc.h"

#define TYPE_ACCESSORY_PHONE "accessory-phone"
OBJECT_DECLARE_SIMPLE_TYPE(AccessoryPhone, ACCESSORY_PHONE)

#define PROTOCOL            2
#define REQUEST_PROTOCOL    (VendorDeviceRequest | 51)
#define REQUEST_STRING      (VendorDeviceOutRequest | 52)
#define REQUEST_START       (VendorDeviceOutRequest | 53)
#define REQUEST_AUDIO       (VendorDeviceOutRequest | 58)
#define LEAVE_MS            10              /* chosen, as the next */
#define AWAY_MS             500

enum { STR_MAKER = 1, STR_PRODUCT, STR_SERIAL };

static const USBDescStrings phone_strings = {
    [STR_MAKER] = "Virtual",
    [STR_PRODUCT] = "Virtual Phone",
    [STR_SERIAL] = "0000000000000001",
};

/* full speed: packets of 64 bytes; high speed: of 512 */
#define BULK_PIPES(size) (USBDescEndpoint[]) {                              \
        { .bEndpointAddress = USB_DIR_IN | 1,                               \
          .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = size }, \
        { .bEndpointAddress = USB_DIR_OUT | 1,                              \
          .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = size }, \
    }
#define INTERFACE(pipes, size) {                                            \
        .bInterfaceNumber = 0,                                              \
        .bNumEndpoints = pipes,                                             \
        .bInterfaceClass = USB_CLASS_VENDOR_SPEC,                           \
        .bInterfaceSubClass = 0xff,                                         \
        .eps = BULK_PIPES(size),                                            \
    }
#define DEVICE(interface) {                                                 \
        .bcdUSB = 0x0200,                                                   \
        .bMaxPacketSize0 = 64,                                              \
        .bNumConfigurations = 1,                                            \
        .confs = (USBDescConfig[]) { {                                      \
            .bNumInterfaces = 1,                                            \
            .bConfigurationValue = 1,                                       \
            .bmAttributes = USB_CFG_ATT_ONE,                                \
            .bMaxPower = 250,                                               \
            .nif = 1,                                                       \
            .ifs = &interface,                                              \
        } },                                                                \
    }

static const USBDescIface interface_charging = INTERFACE(0, 64);
static const USBDescIface interface_full = INTERFACE(2, 64);
static const USBDescIface interface_high = INTERFACE(2, 512);
static const USBDescDevice device_charging = DEVICE(interface_charging);
static const USBDescDevice device_full = DEVICE(interface_full);
static const USBDescDevice device_high = DEVICE(interface_high);

/* 1209:0001 is for tests (pid.codes): it belongs to no real telephone. */
static const USBDesc phone_charging = {
    .id = {
        .idVendor = 0x1209, .idProduct = 0x0001, .bcdDevice = 0x0100,
        .iManufacturer = STR_MAKER, .iProduct = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &device_charging,
    .high = &device_charging,
    .str = phone_strings,
};

/* These numbers are the protocol's: "accessory". */
static const USBDesc phone_accessory = {
    .id = {
        .idVendor = 0x18d1, .idProduct = 0x2d00, .bcdDevice = 0x0100,
        .iManufacturer = STR_MAKER, .iProduct = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &device_full,
    .high = &device_high,
    .str = phone_strings,
};

struct AccessoryPhone {
    USBDevice parent_obj;
    QEMUTimer *change;
    bool named;                             /* maker or model was told */
    uint32_t packets;
};

/* It leaves the bus after the request that starts it is answered. */
static void phone_change(void *opaque)
{
    USBDevice *dev = opaque;

    if (dev->attached) {
        usb_device_detach(dev);
        timer_mod(ACCESSORY_PHONE(dev)->change,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + AWAY_MS);
        return;
    }
    dev->usb_desc = &phone_accessory;
    usb_desc_init(dev);
    usb_device_attach(dev, &error_abort);
}

static void phone_control(USBDevice *dev, USBPacket *p, int request, int value,
                          int index, int length, uint8_t *data)
{
    static const char *const names[] = {
        "manufacturer", "model", "description", "version", "URI", "serial",
    };
    AccessoryPhone *s = ACCESSORY_PHONE(dev);
    int n = usb_desc_handle_control(dev, p, request, value, index, length,
                                    data);

    if (n >= 0) {
        return;
    }
    switch (request) {
    case REQUEST_PROTOCOL:
        qemu_log_mask(LOG_UNIMP, "phone: asked for the accessory protocol\n");
        stw_le_p(data, PROTOCOL);
        p->actual_length = MIN(length, 2);
        return;
    case REQUEST_STRING:
        if (index < ARRAY_SIZE(names) && dev->usb_desc != &phone_accessory) {
            qemu_log_mask(LOG_UNIMP, "phone: accessory's %s \"%.*s\"\n",
                          names[index], length, (char *)data);
            s->named |= index < 2 && length > 0;
            return;
        }
        break;
    case REQUEST_AUDIO:
        if (value == 0) {                   /* no sound over USB, please */
            return;
        }
        qemu_log_mask(LOG_UNIMP, "phone: USB sound %d is not done\n", value);
        break;
    case REQUEST_START:
        if (s->named && dev->usb_desc != &phone_accessory) {
            qemu_log_mask(LOG_UNIMP, "phone: becomes an accessory device\n");
            timer_mod(s->change,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + LEAVE_MS);
            return;
        }
        break;
    }
    qemu_log_mask(LOG_UNIMP, "phone: request %04x, %d, %d is refused\n",
                  request, value, index);
    p->status = USB_RET_STALL;
}

static void phone_data(USBDevice *dev, USBPacket *p)
{
    AccessoryPhone *s = ACCESSORY_PHONE(dev);
    uint8_t data[32];
    size_t n = MIN(p->iov.size, sizeof(data));
    g_autoptr(GString) text = NULL;

    if (p->pid == USB_TOKEN_IN) {
        p->status = USB_RET_NAK;            /* has nothing to say */
        return;
    }
    text = g_string_new(NULL);
    usb_packet_copy(p, data, n);
    for (size_t i = 0; i < n; i++) {
        g_string_append_printf(text, " %02x", data[i]);
    }
    qemu_log_mask(LOG_UNIMP, "phone: packet %u from the car, %zu bytes:%s\n",
                  s->packets++, p->iov.size, text->str);
    p->actual_length = p->iov.size;
}

static void phone_reset(USBDevice *dev)
{
}

/*
 * The machine starts again: the telephone comes back as the one that charges.
 * (A reset of the bus, phone_reset(), leaves an accessory device one.)
 */
static void phone_unplugged(DeviceState *qdev)
{
    USBDevice *dev = USB_DEVICE(qdev);
    AccessoryPhone *s = ACCESSORY_PHONE(qdev);

    s->named = false;
    s->packets = 0;
    if (!timer_pending(s->change) && dev->usb_desc == &phone_charging) {
        return;
    }
    timer_del(s->change);
    if (dev->attached) {
        usb_device_detach(dev);
    }
    dev->usb_desc = &phone_charging;
    usb_desc_init(dev);
    usb_device_attach(dev, &error_abort);
}

static void phone_realize(USBDevice *dev, Error **errp)
{
    AccessoryPhone *s = ACCESSORY_PHONE(dev);

    dev->usb_desc = &phone_charging;
    usb_desc_init(dev);
    s->change = timer_new_ms(QEMU_CLOCK_VIRTUAL, phone_change, dev);
}

static void phone_unrealize(USBDevice *dev)
{
    timer_free(ACCESSORY_PHONE(dev)->change);
}

static const VMStateDescription phone_vmstate = {
    .name = TYPE_ACCESSORY_PHONE,
    .unmigratable = 1,
};

static void phone_class_init(ObjectClass *klass, void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->product_desc = "Telephone with Android Open Accessory 2.0";
    uc->usb_desc = &phone_charging;
    uc->realize = phone_realize;
    uc->unrealize = phone_unrealize;
    uc->handle_reset = phone_reset;
    uc->handle_control = phone_control;
    uc->handle_data = phone_data;
    uc->handle_attach = usb_desc_attach;
    DEVICE_CLASS(klass)->vmsd = &phone_vmstate;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), phone_unplugged);
    set_bit(DEVICE_CATEGORY_USB, DEVICE_CLASS(klass)->categories);
}

static const TypeInfo phone_types[] = {
    {
        .name = TYPE_ACCESSORY_PHONE,
        .parent = TYPE_USB_DEVICE,
        .instance_size = sizeof(AccessoryPhone),
        .class_init = phone_class_init,
    },
};

DEFINE_TYPES(phone_types)
