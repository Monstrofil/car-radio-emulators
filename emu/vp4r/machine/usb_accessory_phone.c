/*
 * A telephone on USB that knows the Android Open Accessory protocol, version
 * 2.0, as far as Google documents it for makers of accessories:
 * https://source.android.com/docs/core/interaction/accessories/aoa
 *
 * It begins as a telephone that only charges, and like any Android telephone it
 * offers its files with MTP meanwhile (phone_mtp.c). The three requests of the
 * protocol (51: which version, 52: who are you, 53: start) make it leave the
 * bus and come back as an accessory device, 18d1:2d00, with one bulk pipe in
 * each direction.
 *
 * What an application says on those pipes is not part of that protocol, and
 * there is no application in here. With the property "chardev" the two pipes
 * are joined to the program at the other end of a character device: the bytes
 * of one direction go out as they come, those of the other are what the car
 * reads. Then the cable follows the program:
 *
 *  - the telephone is plugged in while a program is connected;
 *  - when the program goes, the telephone leaves the bus, and the next program
 *    finds a telephone that only charges;
 *  - when the car ends the session (a USB reset, a restart, the port without
 *    power) the program is disconnected.
 *
 * A program that does not read makes the car wait: the pipe answers NAK, as the
 * pipe of a telephone whose application is busy. Nothing in the middle of a
 * session is ever dropped, because the two sides could not go on after that.
 * Without "chardev" the device logs the begin of what arrives, and is silent.
 *
 * A session does not survive a snapshot: the program is not part of it. The
 * telephone is unplugged after loading.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/fifo8.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/usb.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "../../usb/desc.h"
#include "chr_queue.h"
#include "phone_mtp.h"

#define TYPE_ACCESSORY_PHONE "accessory-phone"
OBJECT_DECLARE_SIMPLE_TYPE(AccessoryPhone, ACCESSORY_PHONE)

#define PROTOCOL            2
#define REQUEST_PROTOCOL    (VendorDeviceRequest | 51)
#define REQUEST_STRING      (VendorDeviceOutRequest | 52)
#define REQUEST_START       (VendorDeviceOutRequest | 53)
#define REQUEST_AUDIO       (VendorDeviceOutRequest | 58)
#define LEAVE_MS            10              /* chosen, as the next */
#define AWAY_MS             500
#define TO_APP_MAX          (1 * MiB)       /* also the longest transfer */
#define FROM_APP_MAX        (64 * KiB)

#define MTP_CANCEL          (ClassInterfaceOutRequest | 0x64)
#define MTP_RESET           (ClassInterfaceOutRequest | 0x66)
#define MTP_STATUS          (ClassInterfaceRequest | 0x67)
#define MTP_STATUS_OK       0x2001

enum { STR_MAKER = 1, STR_PRODUCT, STR_SERIAL, STR_MTP };

static const USBDescStrings phone_strings = {
    [STR_MAKER] = "Virtual",
    [STR_PRODUCT] = "Virtual Phone",
    [STR_SERIAL] = "0000000000000001",
    [STR_MTP] = "MTP",
};

/* full speed: packets of 64 bytes; high speed: of 512 */
#define BULK_PIPES(size)                                                    \
        { .bEndpointAddress = USB_DIR_IN | 1,                               \
          .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = size }, \
        { .bEndpointAddress = USB_DIR_OUT | 1,                              \
          .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = size }
#define ACCESSORY(size) {                                                   \
        .bInterfaceNumber = 0,                                              \
        .bNumEndpoints = 2,                                                 \
        .bInterfaceClass = USB_CLASS_VENDOR_SPEC,                           \
        .bInterfaceSubClass = 0xff,                                         \
        .eps = (USBDescEndpoint[]) { BULK_PIPES(size) },                    \
    }
#define MTP(size) {                                                         \
        .bInterfaceNumber = 0,                                              \
        .bNumEndpoints = 3,                                                 \
        .bInterfaceClass = USB_CLASS_STILL_IMAGE,                           \
        .bInterfaceSubClass = 1,                                            \
        .bInterfaceProtocol = 1,                                            \
        .iInterface = STR_MTP,                                              \
        .eps = (USBDescEndpoint[]) {                                        \
            BULK_PIPES(size),                                               \
            { .bEndpointAddress = USB_DIR_IN | 2,                           \
              .bmAttributes = USB_ENDPOINT_XFER_INT, .wMaxPacketSize = 28,  \
              .bInterval = 6 },                                             \
        },                                                                  \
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

static const USBDescIface interface_mtp_full = MTP(64);
static const USBDescIface interface_mtp_high = MTP(512);
static const USBDescIface interface_full = ACCESSORY(64);
static const USBDescIface interface_high = ACCESSORY(512);
static const USBDescDevice device_mtp_full = DEVICE(interface_mtp_full);
static const USBDescDevice device_mtp_high = DEVICE(interface_mtp_high);
static const USBDescDevice device_full = DEVICE(interface_full);
static const USBDescDevice device_high = DEVICE(interface_high);

/*
 * 1209:0001 is for tests (pid.codes): it belongs to no real telephone. A head
 * unit may talk only to makers that it knows: the property "vendorid" is for it.
 */
static const USBDesc phone_charging = {
    .id = {
        .idVendor = 0x1209, .idProduct = 0x0001, .bcdDevice = 0x0100,
        .iManufacturer = STR_MAKER, .iProduct = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &device_mtp_full,
    .high = &device_mtp_high,
    .str = phone_strings,
    /* a car's rules find MTP by this, not by the class */
    .msos = &(const USBDescMSOS) { .CompatibleID = "MTP" },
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
    USBDesc charging;
    uint16_t vendor;
    CharBackend chr;
    ChrQueue to_app;
    Fifo8 from_app;
    PhoneMtp mtp;
    VMChangeStateEntry *vm_state;
    QEMUTimer *change;          /* it leaves the bus or comes back */
    QEMUTimer *room;            /* the car may go on sending */
    bool connected;             /* a program is at the other end */
    bool unplugged;             /* somebody pulled the cable out */
    bool accessory;             /* what it is */
    bool next;                  /* ... and will be when it comes back */
    bool named;                 /* maker or model was told */
    bool session;               /* data went over the pipes */
    int32_t saved_speed, saved_configuration;
    uint32_t packets;
};

/* Would somebody plug it in? */
static bool phone_wanted(AccessoryPhone *s)
{
    return !s->unplugged &&
           (s->connected || !qemu_chr_fe_backend_connected(&s->chr));
}

static void phone_change_in(AccessoryPhone *s, int ms)
{
    /* the guest's clock: nothing changes while the machine is stopped */
    timer_mod(s->change, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms);
}

/* The car ended the session, if there was one. The program has to begin anew. */
static void phone_end_session(AccessoryPhone *s)
{
    fifo8_reset(&s->from_app);
    chr_queue_closed(&s->to_app);
    s->packets = 0;
    if (s->session) {
        s->session = false;
        qemu_chr_fe_disconnect(&s->chr);    /* phone_event() does the rest */
    }
}

static void phone_be(AccessoryPhone *s, bool accessory)
{
    USBDevice *dev = USB_DEVICE(s);

    s->accessory = accessory;
    s->named = false;
    phone_mtp_reset(&s->mtp);
    dev->usb_desc = accessory ? &phone_accessory : &s->charging;
    /*
     * The accessory has no descriptor for Microsoft's systems. QEMU's common
     * code would still offer that of the telephone, and then look for it in
     * vain: a host that asks for it stopped the emulator.
     */
    usb_desc_set_string(dev, 0xee, NULL);
    dev->flags &= ~(1 << USB_DEV_FLAG_MSOS_DESC_IN_USE);
    usb_desc_init(dev);
}

static void phone_change(void *opaque)
{
    AccessoryPhone *s = opaque;
    USBDevice *dev = opaque;

    if (dev->attached) {
        usb_device_detach(dev);
        phone_end_session(s);
        phone_change_in(s, AWAY_MS);
    } else if (phone_wanted(s)) {
        phone_be(s, s->next);
        usb_device_attach(dev, &error_abort);
    }
}

/* After a request that the car wants to see answered first */
static void phone_leave(AccessoryPhone *s, bool come_back_as_accessory)
{
    s->next = come_back_as_accessory;
    phone_change_in(s, LEAVE_MS);
}

static void phone_event(void *opaque, QEMUChrEvent event)
{
    AccessoryPhone *s = opaque;
    USBDevice *dev = opaque;

    switch (event) {
    case CHR_EVENT_OPENED:
        s->connected = true;
        if (!dev->attached && !timer_pending(s->change)) {
            phone_change_in(s, AWAY_MS);
        }
        break;
    case CHR_EVENT_CLOSED:
        s->connected = false;
        s->session = false;
        fifo8_reset(&s->from_app);
        chr_queue_closed(&s->to_app);
        if (dev->attached) {
            phone_leave(s, false);
        } else {
            s->next = false;
        }
        break;
    default:
        break;
    }
}

static bool phone_pipes_open(AccessoryPhone *s)
{
    USBDevice *dev = USB_DEVICE(s);

    return dev->attached && s->accessory && dev->configuration;
}

/* What the program says too early waits in its socket. */
static int phone_can_receive(void *opaque)
{
    AccessoryPhone *s = opaque;

    return runstate_is_running() && phone_pipes_open(s) ?
           fifo8_num_free(&s->from_app) : 0;
}

static void phone_receive(void *opaque, const uint8_t *data, int size)
{
    AccessoryPhone *s = opaque;

    fifo8_push_all(&s->from_app, data, size);
    usb_wakeup(usb_ep_get(USB_DEVICE(s), USB_TOKEN_IN, 1), 0);
}

static void phone_vm_state(void *opaque, bool running, RunState state)
{
    if (running) {
        qemu_chr_fe_accept_input(&ACCESSORY_PHONE(opaque)->chr);
    }
}

static void phone_sent_some(void *opaque)
{
    timer_mod(ACCESSORY_PHONE(opaque)->room,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

static void phone_room(void *opaque)
{
    if (phone_pipes_open(opaque)) {
        usb_wakeup(usb_ep_get(USB_DEVICE(opaque), USB_TOKEN_OUT, 1), 0);
    }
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
    if (!s->accessory) {
        switch (request) {
        case MTP_STATUS:
            stw_le_p(data, 4);
            stw_le_p(data + 2, MTP_STATUS_OK);
            p->actual_length = MIN(length, 4);
            return;
        case MTP_RESET:
        case MTP_CANCEL:
            phone_mtp_reset(&s->mtp);
            return;
        }
    }
    switch (request) {
    case REQUEST_PROTOCOL:
        qemu_log_mask(LOG_UNIMP, "phone: asked for the accessory protocol\n");
        stw_le_p(data, PROTOCOL);
        p->actual_length = MIN(length, 2);
        return;
    case REQUEST_STRING:
        if (index < ARRAY_SIZE(names) && !s->accessory) {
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
        if (s->named && !s->accessory) {
            qemu_log_mask(LOG_UNIMP, "phone: becomes an accessory device\n");
            phone_leave(s, true);
            return;
        }
        break;
    }
    qemu_log_mask(LOG_UNIMP, "phone: request %04x, %d, %d is refused\n",
                  request, value, index);
    p->status = USB_RET_STALL;
}

/* from the car */
static void phone_out(AccessoryPhone *s, USBPacket *p)
{
    size_t size = p->iov.size;
    g_autofree uint8_t *data = NULL;

    if (size > TO_APP_MAX) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "phone: a transfer of %zu bytes is refused\n", size);
        p->status = USB_RET_STALL;
        return;
    }
    if (s->connected && !chr_queue_has_room(&s->to_app, size)) {
        p->status = USB_RET_NAK;            /* phone_room() */
        return;
    }
    data = g_malloc(size);
    usb_packet_copy(p, data, size);
    p->actual_length = size;
    if (s->packets++ < 8) {                 /* enough to see what it speaks */
        g_autoptr(GString) text = g_string_new(NULL);

        for (size_t i = 0; i < MIN(size, 16); i++) {
            g_string_append_printf(text, " %02x", data[i]);
        }
        qemu_log_mask(LOG_UNIMP, "phone: packet from the car, %zu bytes:%s\n",
                      size, text->str);
    }
    if (s->connected && size) {
        s->session = true;
        chr_queue_send(&s->to_app, NULL, 0, data, size);
    }
}

/* to the car */
static void phone_in(AccessoryPhone *s, USBPacket *p)
{
    size_t left = MIN(p->iov.size, fifo8_num_used(&s->from_app));

    if (!left) {
        p->status = USB_RET_NAK;            /* phone_receive() */
        return;
    }
    s->session = true;
    while (left) {
        uint32_t n;
        const uint8_t *data = fifo8_pop_bufptr(&s->from_app, left, &n);

        usb_packet_copy(p, (void *)data, n);
        left -= n;
    }
    qemu_chr_fe_accept_input(&s->chr);
}

/* the pipes of the telephone that only charges */
static void phone_mtp(AccessoryPhone *s, USBPacket *p)
{
    USBDevice *dev = USB_DEVICE(s);
    uint8_t command[64];
    const uint8_t *data;
    size_t size = p->iov.size;

    if (p->ep->nr == 2 || (p->pid == USB_TOKEN_IN) == phone_mtp_ready(&s->mtp)) {
        p->status = USB_RET_NAK;            /* no events; wait for a command */
    } else if (p->pid == USB_TOKEN_IN) {
        size = phone_mtp_read(&s->mtp, &data, size);
        usb_packet_copy(p, (void *)data, size);
        if (phone_mtp_ready(&s->mtp)) {
            usb_wakeup(usb_ep_get(dev, USB_TOKEN_OUT, 1), 0);
        }
    } else {
        usb_packet_copy(p, command, MIN(size, sizeof(command)));
        p->actual_length = size;
        if (!phone_mtp_command(&s->mtp, command, size)) {
            p->status = USB_RET_STALL;
        } else if (!phone_mtp_ready(&s->mtp)) {
            usb_wakeup(usb_ep_get(dev, USB_TOKEN_IN, 1), 0);
        }
    }
}

static void phone_data(USBDevice *dev, USBPacket *p)
{
    AccessoryPhone *s = ACCESSORY_PHONE(dev);

    if (dev->configuration && !s->accessory) {
        phone_mtp(s, p);
    } else if (!phone_pipes_open(s) || p->ep->nr != 1) {
        p->status = USB_RET_STALL;
    } else if (p->pid == USB_TOKEN_IN) {
        phone_in(s, p);
    } else {
        phone_out(s, p);
    }
}

/* The car resets the bus: at the start of each enumeration, or to end it */
static void phone_bus_reset(USBDevice *dev)
{
    phone_mtp_reset(&ACCESSORY_PHONE(dev)->mtp);
    phone_end_session(ACCESSORY_PHONE(dev));
}

/* The car starts anew: a telephone without a car is no accessory any more. */
static void phone_reset(DeviceState *qdev)
{
    AccessoryPhone *s = ACCESSORY_PHONE(qdev);
    USBDevice *dev = USB_DEVICE(qdev);

    timer_del(s->change);
    timer_del(s->room);
    if (dev->attached && s->accessory) {
        usb_device_detach(dev);
    }
    s->next = false;
    s->named = false;
    phone_mtp_reset(&s->mtp);
    phone_end_session(s);
    if (!dev->attached || !phone_wanted(s)) {
        phone_change_in(s, AWAY_MS);
    }
}

static void phone_realize(USBDevice *dev, Error **errp)
{
    AccessoryPhone *s = ACCESSORY_PHONE(dev);

    s->charging = phone_charging;
    s->charging.id.idVendor = s->vendor;
    fifo8_create(&s->from_app, FROM_APP_MAX);
    chr_queue_init(&s->to_app, &s->chr, "phone", TO_APP_MAX);
    s->to_app.sent_some = phone_sent_some;
    s->to_app.opaque = s;
    s->change = timer_new_ms(QEMU_CLOCK_VIRTUAL, phone_change, s);
    s->room = timer_new_ns(QEMU_CLOCK_VIRTUAL, phone_room, s);
    s->vm_state = qemu_add_vm_change_state_handler(phone_vm_state, s);
    phone_be(s, false);
    if (qemu_chr_fe_backend_connected(&s->chr)) {
        dev->auto_attach = 0;
        qemu_chr_fe_set_handlers(&s->chr, phone_can_receive, phone_receive,
                                 phone_event, NULL, s, NULL, true);
    }
}

static void phone_unrealize(USBDevice *dev)
{
    AccessoryPhone *s = ACCESSORY_PHONE(dev);

    qemu_del_vm_change_state_handler(s->vm_state);
    qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, NULL, NULL, NULL, NULL, false);
    phone_end_session(s);
    chr_queue_destroy(&s->to_app);
    timer_free(s->change);
    timer_free(s->room);
    fifo8_destroy(&s->from_app);
}

static bool phone_get_unplugged(Object *obj, Error **errp)
{
    return ACCESSORY_PHONE(obj)->unplugged;
}

/* The hand at the cable. It stays out until it is put in again. */
static void phone_set_unplugged(Object *obj, bool unplugged, Error **errp)
{
    AccessoryPhone *s = ACCESSORY_PHONE(obj);
    USBDevice *dev = USB_DEVICE(obj);

    s->unplugged = unplugged;
    if (!qdev_is_realized(&dev->qdev)) {
        return;
    }
    if (unplugged && dev->attached) {
        timer_del(s->change);
        s->next = false;
        usb_device_detach(dev);
        phone_end_session(s);
    } else if (!dev->attached && !timer_pending(s->change)) {
        phone_change_in(s, AWAY_MS);
    }
}

static int phone_pre_save(void *opaque)
{
    AccessoryPhone *s = opaque;

    s->saved_speed = USB_DEVICE(s)->speed;
    s->saved_configuration = USB_DEVICE(s)->configuration;
    return 0;
}

static int phone_post_load(void *opaque, int version_id)
{
    AccessoryPhone *s = opaque;
    USBDevice *dev = opaque;
    bool ended = s->session || (dev->attached && !phone_wanted(s));

    if (s->saved_speed != USB_SPEED_FULL && s->saved_speed != USB_SPEED_HIGH) {
        return -EINVAL;
    }
    if (dev->attached) {
        bool named = s->named;
        PhoneMtp mtp = s->mtp;

        phone_be(s, s->accessory);
        s->named = named;
        s->mtp = mtp;
        dev->speed = s->saved_speed;
        usb_desc_attach(dev);
        if (s->saved_configuration) {
            USBPacket p = { .actual_length = 0 };

            usb_desc_handle_control(dev, &p, DeviceOutRequest |
                                    USB_REQ_SET_CONFIGURATION,
                                    s->saved_configuration, 0, 0, NULL);
        }
    }
    s->session = false;
    if (ended) {
        phone_leave(s, false);
    } else if (!dev->attached && !timer_pending(s->change) && phone_wanted(s)) {
        phone_change_in(s, AWAY_MS);
    }
    return 0;
}

static const VMStateDescription phone_vmstate = {
    .name = TYPE_ACCESSORY_PHONE,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = phone_pre_save,
    .post_load = phone_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_USB_DEVICE(parent_obj, AccessoryPhone),
        VMSTATE_BOOL(accessory, AccessoryPhone),
        VMSTATE_BOOL(next, AccessoryPhone),
        VMSTATE_BOOL(named, AccessoryPhone),
        VMSTATE_BOOL(session, AccessoryPhone),
        VMSTATE_STRUCT(mtp, AccessoryPhone, 1, vmstate_phone_mtp, PhoneMtp),
        VMSTATE_INT32(saved_speed, AccessoryPhone),
        VMSTATE_INT32(saved_configuration, AccessoryPhone),
        VMSTATE_TIMER_PTR(change, AccessoryPhone),
        VMSTATE_END_OF_LIST()
    }
};

static const Property phone_properties[] = {
    DEFINE_PROP_UINT16("vendorid", AccessoryPhone, vendor, 0x1209),
    DEFINE_PROP_CHR("chardev", AccessoryPhone, chr),
};

static void phone_class_init(ObjectClass *klass, void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->product_desc = "Telephone with Android Open Accessory 2.0";
    uc->usb_desc = &phone_charging;
    uc->realize = phone_realize;
    uc->unrealize = phone_unrealize;
    uc->handle_reset = phone_bus_reset;
    uc->handle_control = phone_control;
    uc->handle_data = phone_data;
    uc->handle_attach = usb_desc_attach;
    DEVICE_CLASS(klass)->vmsd = &phone_vmstate;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), phone_reset);
    device_class_set_props(DEVICE_CLASS(klass), phone_properties);
    object_class_property_add_bool(klass, "unplugged", phone_get_unplugged,
                                   phone_set_unplugged);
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
