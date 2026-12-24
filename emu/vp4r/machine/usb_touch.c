/*
 * USB touch screen (a HID digitizer), the kind that comes with a separate
 * monitor: -device usb-touchscreen, fed by QEMU's pointer.
 *
 * QEMU's usb-tablet is a mouse with absolute axes. A driver that calibrates the
 * panel itself, like QNX's devi-hid with a calibration file, works on the raw
 * numbers and expects those of the panel the file was made for. So this device
 * reports what the properties say: the raw values at three corners of the
 * picture, and between them on straight lines. That also covers panels that are
 * mounted turned or mirrored, and slightly skewed ones.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/usb.h"
#include "hw/usb/desc.h"
#include "hw/usb/hid.h"
#include "migration/vmstate.h"
#include "ui/input.h"
#include "touch_pointer.h"

#define TYPE_USB_TOUCHSCREEN "usb-touchscreen"
OBJECT_DECLARE_SIMPLE_TYPE(UsbTouchState, USB_TOUCHSCREEN)

#define TOUCH_MAX           4095        /* logical maximum of both axes */
#define REPORT_SIZE         5           /* tip switch, x, y */
#define HID_REPORT          0x22        /* descriptor type */

struct UsbTouchState {
    USBDevice dev;
    USBEndpoint *intr;
    TouchPointer pointer;
    TouchContact shown;                 /* the last one that the guest got */
    uint8_t idle;
    struct {
        uint32_t x, y;
    } top_left, top_right, bottom_left; /* what the panel reports there */
};

static const uint8_t touch_report_descriptor[] = {
    0x05, 0x0d,         /* Usage Page (Digitizers) */
    0x09, 0x04,         /* Usage (Touch Screen) */
    0xa1, 0x01,         /* Collection (Application) */
    0x09, 0x42,         /*   Usage (Tip Switch) */
    0x15, 0x00,         /*   Logical Minimum (0) */
    0x25, 0x01,         /*   Logical Maximum (1) */
    0x75, 0x01,         /*   Report Size (1) */
    0x95, 0x01,         /*   Report Count (1) */
    0x81, 0x02,         /*   Input (Data, Variable, Absolute) */
    0x75, 0x07,         /*   Report Size (7) */
    0x81, 0x03,         /*   Input (Constant) */
    0x05, 0x01,         /*   Usage Page (Generic Desktop) */
    0x09, 0x30,         /*   Usage (X) */
    0x09, 0x31,         /*   Usage (Y) */
    0x26, TOUCH_MAX & 0xff, TOUCH_MAX >> 8,     /* Logical Maximum */
    0x75, 0x10,         /*   Report Size (16) */
    0x95, 0x02,         /*   Report Count (2) */
    0x81, 0x02,         /*   Input (Data, Variable, Absolute) */
    0xc0,               /* End Collection */
};

enum { STR_MANUFACTURER = 1, STR_PRODUCT };

static const USBDescStrings touch_strings = {
    [STR_MANUFACTURER] = "QEMU",
    [STR_PRODUCT]      = "Touch Screen",
};

static const USBDescIface touch_iface = {
    .bNumEndpoints   = 1,
    .bInterfaceClass = USB_CLASS_HID,
    .ndesc           = 1,
    .descs = (USBDescOther[]) {
        {
            .data = (uint8_t[]) {
                9, USB_DT_HID,
                0x11, 0x01,             /* HID 1.11 */
                0, 1,                   /* no country, one descriptor */
                HID_REPORT, sizeof(touch_report_descriptor), 0,
            },
        },
    },
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress = USB_DIR_IN | 1,
            .bmAttributes     = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize   = 8,
            .bInterval        = 10,
        },
    },
};

static const USBDescDevice touch_desc_device = {
    .bcdUSB             = 0x0110,
    .bMaxPacketSize0    = 8,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE,
            .bMaxPower           = 50,
            .nif                 = 1,
            .ifs                 = &touch_iface,
        },
    },
};

static const USBDesc touch_desc = {
    .id = {
        .idVendor      = 0x0627,        /* what QEMU's own HID devices use */
        .idProduct     = 0x0001,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct      = STR_PRODUCT,
    },
    .full = &touch_desc_device,
    .str  = touch_strings,
};

/* One axis of the raw position: its values at the three corners */
static uint16_t touch_raw(TouchContact *c, uint32_t origin, uint32_t right,
                          uint32_t bottom)
{
    int64_t sum = ((int64_t)right - origin) * c->x +
                  ((int64_t)bottom - origin) * c->y;

    sum = origin + (sum + (sum < 0 ? -TOUCH_MAX / 2 : TOUCH_MAX / 2)) / TOUCH_MAX;
    return MIN(MAX(sum, 0), TOUCH_MAX);
}

static void touch_report(UsbTouchState *s, uint8_t *report)
{
    report[0] = s->shown.down;
    stw_le_p(report + 1, touch_raw(&s->shown, s->top_left.x, s->top_right.x,
                                   s->bottom_left.x));
    stw_le_p(report + 3, touch_raw(&s->shown, s->top_left.y, s->top_right.y,
                                   s->bottom_left.y));
}

static void touch_input(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    touch_pointer_event(&USB_TOUCHSCREEN(dev)->pointer, evt);
}

static void touch_input_sync(DeviceState *dev)
{
    UsbTouchState *s = USB_TOUCHSCREEN(dev);

    if (touch_pointer_sync(&s->pointer)) {
        usb_wakeup(s->intr, 0);
    }
}

static const QemuInputHandler touch_input_handler = {
    .name = "USB touch screen",
    .mask = TOUCH_POINTER_EVENTS,
    .event = touch_input,
    .sync = touch_input_sync,
};

static void touch_handle_reset(USBDevice *dev)
{
    UsbTouchState *s = USB_TOUCHSCREEN(dev);

    touch_pointer_reset(&s->pointer);
    memset(&s->shown, 0, sizeof(s->shown));
    s->idle = 0;
}

static void touch_handle_control(USBDevice *dev, USBPacket *p, int request,
                                 int value, int index, int length,
                                 uint8_t *data)
{
    UsbTouchState *s = USB_TOUCHSCREEN(dev);
    uint8_t report[REPORT_SIZE];

    if (usb_desc_handle_control(dev, p, request, value, index, length,
                                data) >= 0) {
        return;
    }
    switch (request) {
    case InterfaceRequest | USB_REQ_GET_DESCRIPTOR:
        if (value >> 8 != HID_REPORT) {
            break;
        }
        p->actual_length = MIN(length, sizeof(touch_report_descriptor));
        memcpy(data, touch_report_descriptor, p->actual_length);
        return;
    case HID_GET_REPORT:
        touch_report(s, report);
        p->actual_length = MIN(length, sizeof(report));
        memcpy(data, report, p->actual_length);
        return;
    case HID_GET_IDLE:
        data[0] = s->idle;
        p->actual_length = MIN(length, 1);
        return;
    case HID_SET_IDLE:                  /* kept, but nothing is repeated */
        s->idle = value >> 8;
        return;
    }
    p->status = USB_RET_STALL;
}

static void touch_handle_data(USBDevice *dev, USBPacket *p)
{
    UsbTouchState *s = USB_TOUCHSCREEN(dev);
    uint8_t report[REPORT_SIZE];

    if (p->pid != USB_TOKEN_IN || p->ep->nr != 1) {
        p->status = USB_RET_STALL;
    } else if (!touch_pointer_next(&s->pointer, &s->shown)) {
        p->status = USB_RET_NAK;
    } else {
        touch_report(s, report);
        usb_packet_copy(p, report, MIN(p->iov.size, sizeof(report)));
    }
}

static void touch_realize(USBDevice *dev, Error **errp)
{
    UsbTouchState *s = USB_TOUCHSCREEN(dev);

    if (MAX(MAX(s->top_left.x, s->top_left.y),
            MAX(MAX(s->top_right.x, s->top_right.y),
                MAX(s->bottom_left.x, s->bottom_left.y))) > TOUCH_MAX) {
        error_setg(errp, "the panel's raw values go from 0 to %d", TOUCH_MAX);
        return;
    }
    usb_desc_init(dev);
    s->intr = usb_ep_get(dev, USB_TOKEN_IN, 1);
    s->pointer.width = s->pointer.height = TOUCH_MAX + 1;
    qemu_input_handler_activate(
        qemu_input_handler_register(DEVICE(dev), &touch_input_handler));
}

static const VMStateDescription touch_vmstate = {
    .name = TYPE_USB_TOUCHSCREEN,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_USB_DEVICE(dev, UsbTouchState),
        VMSTATE_STRUCT(pointer, UsbTouchState, 1, vmstate_touch_pointer,
                       TouchPointer),
        VMSTATE_UINT16(shown.x, UsbTouchState),
        VMSTATE_UINT16(shown.y, UsbTouchState),
        VMSTATE_BOOL(shown.down, UsbTouchState),
        VMSTATE_UINT8(idle, UsbTouchState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property touch_properties[] = {
    DEFINE_PROP_UINT32("top-left-x", UsbTouchState, top_left.x, 0),
    DEFINE_PROP_UINT32("top-left-y", UsbTouchState, top_left.y, 0),
    DEFINE_PROP_UINT32("top-right-x", UsbTouchState, top_right.x, TOUCH_MAX),
    DEFINE_PROP_UINT32("top-right-y", UsbTouchState, top_right.y, 0),
    DEFINE_PROP_UINT32("bottom-left-x", UsbTouchState, bottom_left.x, 0),
    DEFINE_PROP_UINT32("bottom-left-y", UsbTouchState, bottom_left.y, TOUCH_MAX),
};

static void touch_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize        = touch_realize;
    uc->product_desc   = "QEMU USB Touch Screen";
    uc->usb_desc       = &touch_desc;
    uc->handle_reset   = touch_handle_reset;
    uc->handle_control = touch_handle_control;
    uc->handle_data    = touch_handle_data;
    uc->handle_attach  = usb_desc_attach;
    dc->desc = "USB touch screen (HID digitizer)";
    dc->vmsd = &touch_vmstate;
    device_class_set_props(dc, touch_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo touch_types[] = {
    {
        .name = TYPE_USB_TOUCHSCREEN,
        .parent = TYPE_USB_DEVICE,
        .instance_size = sizeof(UsbTouchState),
        .class_init = touch_class_init,
    },
};

DEFINE_TYPES(touch_types)
