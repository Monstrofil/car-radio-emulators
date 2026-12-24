/*
 * ASIX AX88772 USB 2.0 Ethernet adapter (0b95:7720), the kind of dongle the
 * firmware's usblauncher rules know: -device usb-asix,netdev=...
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/usb.h"
#include "hw/usb/desc.h"
#include "net/eth.h"
#include "net/net.h"

#define TYPE_USB_ASIX "usb-asix"
OBJECT_DECLARE_SIMPLE_TYPE(UsbAsixState, USB_ASIX)

/* vendor requests (bRequest) */
enum {
    AX_SET_SW_MII        = 0x06,
    AX_READ_MII          = 0x07,
    AX_WRITE_MII         = 0x08,
    AX_STMNGSTS          = 0x09,
    AX_SET_HW_MII        = 0x0a,
    AX_READ_EEPROM       = 0x0b,
    AX_WRITE_EEPROM      = 0x0c,
    AX_WRITE_ENABLE      = 0x0d,
    AX_WRITE_DISABLE     = 0x0e,
    AX_READ_RX_CTL       = 0x0f,
    AX_WRITE_RX_CTL      = 0x10,
    AX_READ_IPG          = 0x11,
    AX_WRITE_IPG         = 0x12,
    AX_READ_NODE_ID      = 0x13,
    AX_WRITE_NODE_ID     = 0x14,
    AX_WRITE_MULTI       = 0x16,
    AX_READ_PHY_ID       = 0x19,
    AX_READ_MEDIUM       = 0x1a,
    AX_WRITE_MEDIUM      = 0x1b,
    AX_READ_MONITOR      = 0x1c,
    AX_WRITE_MONITOR     = 0x1d,
    AX_READ_GPIOS        = 0x1e,
    AX_WRITE_GPIOS       = 0x1f,
    AX_SW_RESET          = 0x20,
    AX_SW_PHY_STATUS     = 0x21,
    AX_SW_PHY_SELECT     = 0x22,
};

#define AX_EMBEDDED_PHY   0x10
#define AX_EP_INTERRUPT   1
#define AX_EP_BULK_IN     2
#define AX_EP_BULK_OUT    3
#define AX_HEADER_LEN     4     /* le16 length, le16 ~length */
#define AX_MAX_FRAME      2048

#define MII_BMCR          0
#define MII_BMSR          1
#define MII_PHYSID1       2
#define MII_PHYSID2       3
#define MII_ADVERTISE     4
#define MII_LPA           5
#define BMCR_RESET        0x8000
#define BMCR_ANRESTART    0x0200

struct UsbAsixState {
    USBDevice dev;
    NICState *nic;
    NICConf conf;
    USBEndpoint *bulk_in;
    uint16_t rx_ctl, medium, monitor, gpios;
    uint16_t mii[32];
    uint8_t node_id[ETH_ALEN];
    /* frame waiting for the guest, with its header */
    uint8_t in_buf[AX_HEADER_LEN + AX_MAX_FRAME];
    unsigned in_len, in_pos;
    /* stream from the guest, not yet a whole frame */
    uint8_t out_buf[2 * (AX_HEADER_LEN + AX_MAX_FRAME)];
    unsigned out_len;
};

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIAL };

static const USBDescStrings asix_strings = {
    [STR_MANUFACTURER] = "ASIX Elec. Corp.",
    [STR_PRODUCT]      = "AX88772",
    [STR_SERIAL]       = "000001",
};

static const USBDescIface asix_iface = {
    .bNumEndpoints      = 3,
    .bInterfaceClass    = 0xff,
    .bInterfaceSubClass = 0xff,
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress = USB_DIR_IN | AX_EP_INTERRUPT,
            .bmAttributes     = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize   = 8,
            .bInterval        = 11,
        }, {
            .bEndpointAddress = USB_DIR_IN | AX_EP_BULK_IN,
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = 512,
        }, {
            .bEndpointAddress = USB_DIR_OUT | AX_EP_BULK_OUT,
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = 512,
        },
    },
};

static const USBDescDevice asix_desc_device = {
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0xff,
    .bDeviceSubClass    = 0xff,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE,
            .bMaxPower           = 125,
            .nif                 = 1,
            .ifs                 = &asix_iface,
        },
    },
};

static const USBDesc asix_desc = {
    .id = {
        .idVendor      = 0x0b95,
        .idProduct     = 0x7720,
        .bcdDevice     = 0x0001,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct      = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .high = &asix_desc_device,
    .str  = asix_strings,
};

static void asix_mii_write(UsbAsixState *s, unsigned reg, uint16_t value)
{
    if (reg == MII_BMCR) {
        value &= ~(BMCR_RESET | BMCR_ANRESTART);    /* done at once */
    }
    if (reg != MII_BMSR && reg != MII_PHYSID1 && reg != MII_PHYSID2 &&
        reg != MII_LPA) {
        s->mii[reg] = value;
    }
}

static void asix_handle_control(USBDevice *dev, USBPacket *p, int request,
                                int value, int index, int length,
                                uint8_t *data)
{
    UsbAsixState *s = USB_ASIX(dev);
    uint8_t reply[ETH_ALEN] = { 0 };
    unsigned len = 0;

    if (usb_desc_handle_control(dev, p, request, value, index, length,
                                data) >= 0) {
        return;
    }
    if (request == (InterfaceOutRequest | USB_REQ_SET_INTERFACE)) {
        return;
    }
    if (request >> 8 == (VendorDeviceRequest >> 8)) {
        switch (request & 0xff) {
        case AX_READ_MII:
            stw_le_p(reply, value == AX_EMBEDDED_PHY ? s->mii[index & 31]
                                                     : 0xffff);
            len = 2;
            break;
        case AX_STMNGSTS:
            reply[0] = 1;       /* host may access the MII registers */
            len = 1;
            break;
        case AX_READ_EEPROM:
            len = 2;
            break;
        case AX_READ_RX_CTL:
            stw_le_p(reply, s->rx_ctl);
            len = 2;
            break;
        case AX_READ_IPG:
            reply[0] = 0x15;
            reply[1] = 0x0c;
            reply[2] = 0x12;
            len = 3;
            break;
        case AX_READ_NODE_ID:
            memcpy(reply, s->node_id, ETH_ALEN);
            len = ETH_ALEN;
            break;
        case AX_READ_PHY_ID:
            reply[0] = 0xe0;    /* no external PHY */
            reply[1] = AX_EMBEDDED_PHY;
            len = 2;
            break;
        case AX_READ_MEDIUM:
            stw_le_p(reply, s->medium);
            len = 2;
            break;
        case AX_READ_MONITOR:
            stw_le_p(reply, s->monitor);
            len = 1;
            break;
        case AX_READ_GPIOS:
            stw_le_p(reply, s->gpios);
            len = 1;
            break;
        case AX_SW_PHY_STATUS:
            len = 1;
            break;
        default:
            goto unknown;
        }
        len = MIN(len, length);
        memcpy(data, reply, len);
        p->actual_length = len;
        return;
    }
    if (request >> 8 == (VendorDeviceOutRequest >> 8)) {
        switch (request & 0xff) {
        case AX_WRITE_MII:
            if (value == AX_EMBEDDED_PHY && length >= 2) {
                asix_mii_write(s, index & 31, lduw_le_p(data));
            }
            break;
        case AX_WRITE_RX_CTL:
            s->rx_ctl = value;
            qemu_flush_queued_packets(qemu_get_queue(s->nic));
            break;
        case AX_WRITE_NODE_ID:
            memcpy(s->node_id, data, MIN(length, ETH_ALEN));
            break;
        case AX_WRITE_MEDIUM:
            s->medium = value;
            break;
        case AX_WRITE_MONITOR:
            s->monitor = value;
            break;
        case AX_WRITE_GPIOS:
            s->gpios = value;
            break;
        case AX_SET_SW_MII:
        case AX_SET_HW_MII:
        case AX_WRITE_EEPROM:
        case AX_WRITE_ENABLE:
        case AX_WRITE_DISABLE:
        case AX_WRITE_IPG:
        case AX_WRITE_IPG + 1:  /* IPG1, IPG2 of the older chip */
        case AX_WRITE_MULTI:
        case AX_SW_RESET:
        case AX_SW_PHY_SELECT:
            break;
        default:
            goto unknown;
        }
        return;
    }
unknown:
    qemu_log_mask(LOG_UNIMP, "usb-asix: request 0x%04x value 0x%x index 0x%x "
                  "length %d\n", request, value, index, length);
    p->status = USB_RET_STALL;
}

/* Send every complete frame of the guest's stream to the network. */
static void asix_transmit(UsbAsixState *s)
{
    unsigned pos = 0;

    while (s->out_len - pos >= AX_HEADER_LEN) {
        unsigned len = lduw_le_p(s->out_buf + pos) & 0x7ff;
        unsigned check = lduw_le_p(s->out_buf + pos + 2) & 0x7ff;
        unsigned next;

        if ((len ^ check) != 0x7ff) {
            /* not a header: padding after a transfer of whole packets */
            pos = s->out_len;
            break;
        }
        next = pos + AX_HEADER_LEN + ROUND_UP(len, 2);
        if (next > s->out_len) {
            break;
        }
        if (len) {
            qemu_send_packet(qemu_get_queue(s->nic),
                             s->out_buf + pos + AX_HEADER_LEN, len);
        }
        pos = next;
    }
    s->out_len -= pos;
    memmove(s->out_buf, s->out_buf + pos, s->out_len);
}

static void asix_handle_data(USBDevice *dev, USBPacket *p)
{
    UsbAsixState *s = USB_ASIX(dev);

    if (p->pid == USB_TOKEN_IN && p->ep->nr == AX_EP_INTERRUPT) {
        uint8_t status[8] = { 0xa1, 0, 0x01 };      /* link up */

        usb_packet_copy(p, status, MIN(p->iov.size, sizeof(status)));
    } else if (p->pid == USB_TOKEN_IN && p->ep->nr == AX_EP_BULK_IN) {
        size_t n = MIN(p->iov.size, s->in_len - s->in_pos);

        if (!s->in_len) {
            p->status = USB_RET_NAK;
            return;
        }
        usb_packet_copy(p, s->in_buf + s->in_pos, n);
        s->in_pos += n;
        if (s->in_pos == s->in_len) {
            s->in_len = s->in_pos = 0;
            qemu_flush_queued_packets(qemu_get_queue(s->nic));
        }
    } else if (p->pid == USB_TOKEN_OUT && p->ep->nr == AX_EP_BULK_OUT) {
        size_t left = p->iov.size;

        while (left) {
            size_t n = MIN(left, sizeof(s->out_buf) - s->out_len);

            if (!n) {
                s->out_len = 0;             /* lost sync: start over */
                continue;
            }
            usb_packet_copy(p, s->out_buf + s->out_len, n);
            s->out_len += n;
            left -= n;
            asix_transmit(s);
        }
    } else {
        p->status = USB_RET_STALL;
    }
}

static ssize_t asix_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    UsbAsixState *s = qemu_get_nic_opaque(nc);
    size_t len = MAX(size, ETH_ZLEN);

    if (!s->rx_ctl || len > AX_MAX_FRAME) {
        return size;            /* receiver off: drop */
    }
    if (s->in_len) {
        return 0;               /* queue until the guest took the last one */
    }
    memset(s->in_buf, 0, sizeof(s->in_buf));
    stw_le_p(s->in_buf, len);
    stw_le_p(s->in_buf + 2, ~len);
    memcpy(s->in_buf + AX_HEADER_LEN, buf, size);
    s->in_len = AX_HEADER_LEN + ROUND_UP(len, 2);
    s->in_pos = 0;
    usb_wakeup(s->bulk_in, 0);
    return size;
}

static NetClientInfo asix_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = asix_receive,
};

static void asix_handle_reset(USBDevice *dev)
{
    UsbAsixState *s = USB_ASIX(dev);

    s->rx_ctl = s->medium = s->monitor = s->gpios = 0;
    s->in_len = s->in_pos = s->out_len = 0;
    memcpy(s->node_id, s->conf.macaddr.a, ETH_ALEN);
    memset(s->mii, 0, sizeof(s->mii));
    s->mii[MII_BMCR] = 0x3100;          /* 100 Mbit/s full duplex, autoneg */
    s->mii[MII_BMSR] = 0x782d;          /* link up, autoneg complete */
    s->mii[MII_PHYSID1] = 0x003b;
    s->mii[MII_PHYSID2] = 0x1861;
    s->mii[MII_ADVERTISE] = 0x01e1;
    s->mii[MII_LPA] = 0x45e1;
}

static void asix_realize(USBDevice *dev, Error **errp)
{
    UsbAsixState *s = USB_ASIX(dev);

    usb_desc_init(dev);
    s->bulk_in = usb_ep_get(dev, USB_TOKEN_IN, AX_EP_BULK_IN);
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&asix_net_info, &s->conf, TYPE_USB_ASIX,
                          dev->qdev.id, &dev->qdev.mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static void asix_unrealize(USBDevice *dev)
{
    qemu_del_nic(USB_ASIX(dev)->nic);
}

static const Property asix_properties[] = {
    DEFINE_NIC_PROPERTIES(UsbAsixState, conf),
};

static const VMStateDescription asix_vmstate = {
    .name = TYPE_USB_ASIX,
    .unmigratable = 1,
};

static void asix_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize        = asix_realize;
    uc->unrealize      = asix_unrealize;
    uc->product_desc   = "ASIX AX88772";
    uc->usb_desc       = &asix_desc;
    uc->handle_attach  = usb_desc_attach;
    uc->handle_reset   = asix_handle_reset;
    uc->handle_control = asix_handle_control;
    uc->handle_data    = asix_handle_data;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    device_class_set_props(dc, asix_properties);
    dc->vmsd = &asix_vmstate;
}

static const TypeInfo asix_type_info = {
    .name          = TYPE_USB_ASIX,
    .parent        = TYPE_USB_DEVICE,
    .instance_size = sizeof(UsbAsixState),
    .class_init    = asix_class_init,
};

static void asix_register_types(void)
{
    type_register_static(&asix_type_info);
}

type_init(asix_register_types)
