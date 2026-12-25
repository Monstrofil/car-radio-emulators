/*
 * A high speed hub, for the cars that have one between the radio and the socket. Nothing is known of the real one's
 * chip, so it carries QEMU's own numbers and is QEMU's hub ("usb-hub"), which knows only USB 1.1, with other
 * descriptors and faster ports. Slow devices behind it need no split transactions here.
 *
 * It says that its report of changes has the one byte that it sends. "usb-hub" says two and sends one with less than
 * eight ports; the radio's driver throws that away, so that nothing that is plugged in later is seen.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/usb.h"
#include "hw/usb/desc.h"

#define TYPE_CMC_USB_HUB "cmc-usb-hub"

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIALNUMBER };

static const USBDescStrings strings = {
    [STR_MANUFACTURER] = "QEMU",
    [STR_PRODUCT]      = "QEMU USB 2.0 Hub",
    [STR_SERIALNUMBER] = "1",
};

static const USBDescIface iface = {
    .bNumEndpoints = 1, .bInterfaceClass = USB_CLASS_HUB,
    .eps = (USBDescEndpoint[]) {
        { .bEndpointAddress = USB_DIR_IN | 1, .bmAttributes = USB_ENDPOINT_XFER_INT, .wMaxPacketSize = 1, .bInterval = 12 },
    }
};

#define CONFIGURATION (USBDescConfig[]) { \
        { .bNumInterfaces = 1, .bConfigurationValue = 1, \
          .bmAttributes = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER | USB_CFG_ATT_WAKEUP, .nif = 1, .ifs = &iface }, \
    }

static const USBDescDevice full = {
    .bcdUSB = 0x0200, .bDeviceClass = USB_CLASS_HUB, .bMaxPacketSize0 = 64, .bNumConfigurations = 1, .confs = CONFIGURATION,
};
static const USBDescDevice high = {
    .bcdUSB = 0x0200, .bDeviceClass = USB_CLASS_HUB, .bDeviceProtocol = 1 /* one translator for all ports */,
    .bMaxPacketSize0 = 64, .bNumConfigurations = 1, .confs = CONFIGURATION,
};

static const USBDesc descriptors = {
    .id = { .idVendor = 0x0409, .idProduct = 0x55aa, .bcdDevice = 0x0200, .iManufacturer = STR_MANUFACTURER,
            .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIALNUMBER },
    .full = &full, .high = &high, .str = strings,
};

static USBDeviceRealize hub_realize;
static void (*hub_control)(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data);

static void realize(USBDevice *dev, Error **errp)
{
    USBPort *port;
    Error *err = NULL;

    if (object_property_get_uint(OBJECT(dev), "ports", &error_abort) > 7) {
        error_setg(errp, "this hub has 1 to 7 ports");
        return;
    }
    hub_realize(dev, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }
    QTAILQ_FOREACH(port, &usb_bus_from_device(dev)->free, next) {
        if (port->opaque == dev) {
            port->speedmask |= USB_SPEED_MASK_HIGH;
        }
    }
}

static void control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    USBPort *port;

    hub_control(dev, p, request, value, index, length, data);
    if (request != (0xa300 | USB_REQ_GET_STATUS) || p->status != USB_RET_SUCCESS || !(data[0] & 2)) {
        return;
    }
    QTAILQ_FOREACH(port, &usb_bus_from_device(dev)->used, next) {
        if (port->opaque == dev && port->index == index - 1 && port->dev && port->dev->speed == USB_SPEED_HIGH) {
            data[1] |= 4;               /* PORT_HIGH_SPEED, of a port that is enabled */
        }
    }
}

static void instance_init(Object *obj)
{
    qdev_prop_set_uint32(DEVICE(obj), "ports", 4);
}

static void class_init(ObjectClass *oc, void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    hub_realize = uc->realize;
    hub_control = uc->handle_control;
    uc->realize = realize;
    uc->handle_attach = usb_desc_attach;
    uc->handle_control = control;
    uc->product_desc = "QEMU USB 2.0 Hub";
    uc->usb_desc = &descriptors;
}

static const TypeInfo hub_types[] = {
    { .name = TYPE_CMC_USB_HUB, .parent = "usb-hub", .instance_init = instance_init, .class_init = class_init },
};
DEFINE_TYPES(hub_types)
