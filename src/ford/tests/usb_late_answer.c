/*
 * For the tests only, and only in a build with ASan (SANITIZE=1): a USB device
 * that takes 5 ms for a vendor request. A request with an odd number stalls
 * then, the others get bytes 0x5a.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"

#ifdef __SANITIZE_ADDRESS__
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/usb.h"
#include "hw/usb/desc.h"

#define TYPE_USB_LATE_ANSWER "usb-late-answer"
OBJECT_DECLARE_SIMPLE_TYPE(UsbLateAnswer, USB_LATE_ANSWER)

#define ANSWER_NS (5 * SCALE_MS)

struct UsbLateAnswer {
    USBDevice parent_obj;
    USBPacket *packet;              /* the one without an answer */
    QEMUTimer *timer;
    int request, length;
};

static const USBDescIface late_interface = {
    .bInterfaceClass = USB_CLASS_VENDOR_SPEC,
};

static const USBDescDevice late_device = {
    .bcdUSB = 0x0200,
    .bMaxPacketSize0 = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces = 1,
            .bConfigurationValue = 1,
            .bmAttributes = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER,
            .nif = 1,
            .ifs = &late_interface,
        },
    },
};

static const USBDesc late_desc = {
    .id = { .idVendor = 1, .idProduct = 2 },
    .high = &late_device,
};

static void late_answer(void *opaque)
{
    UsbLateAnswer *s = opaque;
    USBDevice *dev = USB_DEVICE(s);
    USBPacket *p = s->packet;

    s->packet = NULL;
    if (s->request & 1) {
        p->status = USB_RET_STALL;
    } else {
        memset(dev->data_buf, 0x5a, s->length);
        p->actual_length = s->length;
        p->status = USB_RET_SUCCESS;
    }
    usb_generic_async_ctrl_complete(dev, p);
}

static void late_control(USBDevice *dev, USBPacket *p, int request, int value,
                         int index, int length, uint8_t *data)
{
    UsbLateAnswer *s = USB_LATE_ANSWER(dev);

    if (usb_desc_handle_control(dev, p, request, value, index, length,
                                data) >= 0) {
        return;
    }
    assert(!s->packet);             /* one control transfer at a time */
    s->packet = p;
    s->request = request;
    s->length = length;
    p->status = USB_RET_ASYNC;
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ANSWER_NS);
}

static void late_cancel(USBDevice *dev, USBPacket *p)
{
    UsbLateAnswer *s = USB_LATE_ANSWER(dev);

    s->packet = NULL;
    timer_del(s->timer);
}

static void late_realize(USBDevice *dev, Error **errp)
{
    usb_desc_init(dev);
    USB_LATE_ANSWER(dev)->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, late_answer,
                                               dev);
}

static void late_unrealize(USBDevice *dev)
{
    timer_free(USB_LATE_ANSWER(dev)->timer);
}

static void late_class_init(ObjectClass *klass, void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->product_desc = "Late answer";
    uc->usb_desc = &late_desc;
    uc->realize = late_realize;
    uc->unrealize = late_unrealize;
    uc->handle_attach = usb_desc_attach;
    uc->handle_control = late_control;
    uc->cancel_packet = late_cancel;
}

static const TypeInfo late_types[] = {
    {
        .name = TYPE_USB_LATE_ANSWER,
        .parent = TYPE_USB_DEVICE,
        .instance_size = sizeof(UsbLateAnswer),
        .class_init = late_class_init,
    },
};

DEFINE_TYPES(late_types)
#endif
