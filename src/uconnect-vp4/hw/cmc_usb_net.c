/*
 * An ASIX AX88772 USB 2.0 Ethernet adapter, "cmc-usb-net".
 *
 * The VP4 firmware ships the QNX io-pkt drivers devn-asix and devn-rtl8150 (TODO.md, "USB network adapter"), so a
 * dongle that one of them binds to is the shortest way to give the radio a network. QEMU's own "usb-net" is a
 * CDC-ECM/RNDIS gadget (NetChip 0x0525), which neither QNX driver matches, so it is of no use here. This models the
 * real chip that devn-asix is written for instead: an AX88772 (0x0b95:0x7720), with the embedded 10/100 PHY at MII
 * address 0x10. It carries a frame to and from a QEMU network backend like any NIC (-netdev ...).
 *
 * What is grounded and what is guessed:
 *  - The vendor command numbers, the RX/TX framing and the register layout are the AX88772's own, taken from the
 *    chip's public programming interface (the in-tree Linux asix driver uses exactly these). They are not invented.
 *  - That the *stock* devn-asix binds to this model, that the QNX stack then brings an interface up, and that packets
 *    flow, could NOT be checked here: it needs the firmware, which is not in this repository. The qtest in
 *    tests/test_usbnet.py only shows the model is well formed and enumerates on the CMC's USB at high speed, that a
 *    NIC is created, and that its vendor-command register path answers. Binding and real traffic are unverified; see
 *    the handoff note. Treat this as "written, not proven", like the Wi-Fi and Bluetooth entries in TODO.md.
 *
 * Snapshots: like QEMU's own usb-net, and like every other device of this machine (cmc_no_vmstate), the state is not
 * described, so migration stays refused (README "Snapshots", tests/test_machine.py). --resume is not supported by
 * this machine at all; adding a real VMStateDescription to one device alone would not change that.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/usb.h"
#include "hw/usb/desc.h"
#include "net/net.h"
#include "migration/vmstate.h"
#include "qemu/log.h"

/* vendor commands, on the default control endpoint (VENDOR | DEVICE) */
enum {
    AX_CMD_SET_SW_MII        = 0x06,
    AX_CMD_READ_MII_REG      = 0x07,
    AX_CMD_WRITE_MII_REG     = 0x08,
    AX_CMD_STATMNGSTS_REG    = 0x09,
    AX_CMD_SET_HW_MII        = 0x0a,
    AX_CMD_READ_EEPROM       = 0x0b,
    AX_CMD_WRITE_EEPROM      = 0x0c,
    AX_CMD_WRITE_ENABLE      = 0x0d,
    AX_CMD_WRITE_DISABLE     = 0x0e,
    AX_CMD_READ_RX_CTL       = 0x0f,
    AX_CMD_WRITE_RX_CTL      = 0x10,
    AX_CMD_READ_IPG012       = 0x11,
    AX_CMD_WRITE_IPG0        = 0x12,
    AX_CMD_WRITE_IPG1        = 0x13,         /* OUT; the same number READ is READ_NODE_ID */
    AX_CMD_READ_NODE_ID      = 0x13,
    AX_CMD_WRITE_NODE_ID     = 0x14,         /* OUT with 6 bytes; the same number with 0 bytes is WRITE_IPG2 */
    AX_CMD_WRITE_MULTI_FILTER = 0x16,
    AX_CMD_READ_PHY_ID       = 0x19,
    AX_CMD_READ_MEDIUM_STATUS = 0x1a,
    AX_CMD_WRITE_MEDIUM_MODE = 0x1b,
    AX_CMD_READ_MONITOR_MODE = 0x1c,
    AX_CMD_WRITE_MONITOR_MODE = 0x1d,
    AX_CMD_READ_GPIOS        = 0x1e,
    AX_CMD_WRITE_GPIOS       = 0x1f,
    AX_CMD_SW_RESET          = 0x20,
    AX_CMD_SW_PHY_STATUS     = 0x21,
    AX_CMD_SW_PHY_SELECT     = 0x22,
};

#define AX_HOST_EN          0x01            /* STATMNGSTS: host has the MII */
#define AX_AX88772_CHIPCODE 0x00
#define AX_RX_CTL_SO        0x0080          /* start operation: RX on */
#define AX_RX_CTL_AB        0x0008
#define AX_DEFAULT_RX_CTL   (AX_RX_CTL_SO | AX_RX_CTL_AB)
#define AX88772_MEDIUM_DEFAULT 0x0306       /* FD | PS | AC | RE */
#define AX_EMBD_PHY_ADDR    0x10
#define AX_EEPROM_LEN       0x200

/* the embedded PHY: link up, auto-negotiation complete, 10/100 full and half */
#define PHY_BMCR    0
#define PHY_BMSR    1
#define PHY_ID1     2
#define PHY_ID2     3
#define PHY_ANAR    4
#define PHY_ANLPAR  5

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIAL };

static const USBDescStrings strings = {
    [STR_MANUFACTURER] = "ASIX Elec. Corp.",
    [STR_PRODUCT]      = "AX88772",
    [STR_SERIAL]       = "1",
};

static const USBDescIface iface = {
    .bInterfaceNumber = 0,
    .bNumEndpoints = 3,
    .bInterfaceClass = USB_CLASS_VENDOR_SPEC,
    .bInterfaceSubClass = 0xff,
    .bInterfaceProtocol = 0x00,
    .eps = (USBDescEndpoint[]) {
        { .bEndpointAddress = USB_DIR_IN | 1, .bmAttributes = USB_ENDPOINT_XFER_INT,
          .wMaxPacketSize = 8, .bInterval = 11 /* 2^10 microframes at high speed */ },
        { .bEndpointAddress = USB_DIR_IN | 2, .bmAttributes = USB_ENDPOINT_XFER_BULK,
          .wMaxPacketSize = 512 },
        { .bEndpointAddress = USB_DIR_OUT | 3, .bmAttributes = USB_ENDPOINT_XFER_BULK,
          .wMaxPacketSize = 512 },
    },
};

/* the full-speed view keeps 64-byte bulk packets, for a port that is not high speed */
static const USBDescIface iface_full = {
    .bInterfaceNumber = 0,
    .bNumEndpoints = 3,
    .bInterfaceClass = USB_CLASS_VENDOR_SPEC,
    .bInterfaceSubClass = 0xff,
    .eps = (USBDescEndpoint[]) {
        { .bEndpointAddress = USB_DIR_IN | 1, .bmAttributes = USB_ENDPOINT_XFER_INT,
          .wMaxPacketSize = 8, .bInterval = 0xff },
        { .bEndpointAddress = USB_DIR_IN | 2, .bmAttributes = USB_ENDPOINT_XFER_BULK,
          .wMaxPacketSize = 64 },
        { .bEndpointAddress = USB_DIR_OUT | 3, .bmAttributes = USB_ENDPOINT_XFER_BULK,
          .wMaxPacketSize = 64 },
    },
};

static const USBDescDevice high = {
    .bcdUSB = 0x0200, .bMaxPacketSize0 = 64, .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        { .bNumInterfaces = 1, .bConfigurationValue = 1,
          .bmAttributes = USB_CFG_ATT_ONE, .bMaxPower = 125 /* 250 mA */,
          .nif = 1, .ifs = &iface },
    },
};
static const USBDescDevice full = {
    .bcdUSB = 0x0200, .bMaxPacketSize0 = 64, .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        { .bNumInterfaces = 1, .bConfigurationValue = 1,
          .bmAttributes = USB_CFG_ATT_ONE, .bMaxPower = 125,
          .nif = 1, .ifs = &iface_full },
    },
};

static const USBDesc descriptors = {
    .id = { .idVendor = 0x0b95, .idProduct = 0x7720, .bcdDevice = 0x0001,
            .iManufacturer = STR_MANUFACTURER, .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIAL },
    .full = &full, .high = &high, .str = strings,
};

#define TYPE_CMC_USB_NET "cmc-usb-net"
OBJECT_DECLARE_SIMPLE_TYPE(CmcUsbNet, CMC_USB_NET)

struct CmcUsbNet {
    USBDevice dev;

    NICState *nic;
    NICConf conf;
    USBEndpoint *intr;
    USBEndpoint *bulk_in;

    /* registers */
    uint8_t  mac[6];
    uint16_t rx_ctl;
    uint16_t medium;
    uint8_t  gpios;
    uint8_t  monitor;
    uint8_t  ipg[3];
    uint8_t  multi[8];
    uint8_t  phy_select;
    bool     sw_mii;
    uint16_t phy[32];
    uint8_t  eeprom[AX_EEPROM_LEN];

    /* a frame on its way to the host (bulk IN, endpoint 2) */
    unsigned in_ptr, in_len;
    uint8_t  in_buf[2048];
    /* bytes from the host still to be unpacked into frames (bulk OUT, endpoint 3) */
    unsigned out_ptr;
    uint8_t  out_buf[2048];

    char usbstring_mac[13];
};

static void cmc_net_reset_in(CmcUsbNet *s)
{
    s->in_ptr = s->in_len = 0;
    if (s->nic) {
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }
}

/* RX is on only once the driver has set the Start-Operation bit and the device is configured */
static bool cmc_net_can_receive(NetClientState *nc)
{
    CmcUsbNet *s = qemu_get_nic_opaque(nc);

    return s->dev.config && (s->rx_ctl & AX_RX_CTL_SO) && s->in_len == 0;
}

static ssize_t cmc_net_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    CmcUsbNet *s = qemu_get_nic_opaque(nc);
    uint32_t hdr;
    unsigned pad;

    if (!s->dev.config || !(s->rx_ctl & AX_RX_CTL_SO)) {
        return -1;
    }
    pad = size & 1;                                     /* each frame is padded to an even length */
    if (size == 0 || 4 + size + pad > sizeof(s->in_buf)) {
        return size;                                    /* drop; too big for one URB here */
    }
    /* AX88772 receive header: length in the low 16 bits, its ones' complement in the high 16 */
    hdr = (uint32_t)size | ((uint32_t)(size ^ 0xffff) << 16);
    stl_le_p(s->in_buf, hdr);
    memcpy(s->in_buf + 4, buf, size);
    if (pad) {
        s->in_buf[4 + size] = 0;
    }
    s->in_len = 4 + size + pad;
    s->in_ptr = 0;
    usb_wakeup(s->bulk_in, 0);
    return size;
}

static void cmc_net_cleanup(NetClientState *nc)
{
    CmcUsbNet *s = qemu_get_nic_opaque(nc);

    s->nic = NULL;
}

static NetClientInfo net_cmc_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = cmc_net_can_receive,
    .receive = cmc_net_receive,
    .cleanup = cmc_net_cleanup,
};

static void cmc_net_handle_reset(USBDevice *dev)
{
    CmcUsbNet *s = CMC_USB_NET(dev);

    s->rx_ctl = 0;
    s->out_ptr = 0;
    s->sw_mii = false;
    cmc_net_reset_in(s);
}

static uint16_t phy_read(CmcUsbNet *s, int reg)
{
    return reg < 32 ? s->phy[reg] : 0;
}

static void phy_write(CmcUsbNet *s, int reg, uint16_t val)
{
    if (reg >= 32 || reg == PHY_BMSR || reg == PHY_ID1 || reg == PHY_ID2) {
        return;                                         /* status and identifier are read-only */
    }
    if (reg == PHY_BMCR) {
        val &= ~0x8200;                                 /* reset and restart-autoneg finish at once */
    }
    s->phy[reg] = val;
}

static void cmc_net_handle_control(USBDevice *dev, USBPacket *p, int request, int value,
                                   int index, int length, uint8_t *data)
{
    CmcUsbNet *s = CMC_USB_NET(dev);
    int cmd = request & 0xff;

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }

    if ((request & ~0xff) == VendorDeviceRequest) {             /* vendor IN */
        switch (cmd) {
        case AX_CMD_READ_NODE_ID:
            if (length >= 6) {
                memcpy(data, s->mac, 6);
                p->actual_length = 6;
            }
            return;
        case AX_CMD_READ_PHY_ID:
            data[0] = AX_EMBD_PHY_ADDR;                         /* external PHY slot: the embedded one */
            data[1] = AX_EMBD_PHY_ADDR;                         /* internal PHY: offset 1, must be 0x10 */
            p->actual_length = 2;
            return;
        case AX_CMD_STATMNGSTS_REG:
            data[0] = AX_HOST_EN | AX_AX88772_CHIPCODE;         /* host owns the MII; chip is a plain 772 */
            p->actual_length = 1;
            return;
        case AX_CMD_READ_MII_REG:
            stw_le_p(data, phy_read(s, index & 0x1f));
            p->actual_length = 2;
            return;
        case AX_CMD_READ_RX_CTL:
            stw_le_p(data, s->rx_ctl);
            p->actual_length = 2;
            return;
        case AX_CMD_READ_MEDIUM_STATUS:
            stw_le_p(data, s->medium);
            p->actual_length = 2;
            return;
        case AX_CMD_READ_IPG012:
            if (length >= 3) {
                memcpy(data, s->ipg, 3);
                p->actual_length = 3;
            }
            return;
        case AX_CMD_READ_GPIOS:
            data[0] = s->gpios;
            p->actual_length = 1;
            return;
        case AX_CMD_READ_MONITOR_MODE:
            data[0] = s->monitor;
            p->actual_length = 1;
            return;
        case AX_CMD_SW_PHY_STATUS:
            data[0] = 0;
            p->actual_length = 1;
            return;
        case AX_CMD_READ_EEPROM: {
            unsigned off = (value & 0xff) * 2;                 /* a 16-bit word address */
            if (off + 1 < sizeof(s->eeprom)) {
                stw_le_p(data, lduw_le_p(s->eeprom + off));
            } else {
                stw_le_p(data, 0xffff);
            }
            p->actual_length = 2;
            return;
        }
        default:
            memset(data, 0, length);                           /* a command we do not model: read as zero */
            p->actual_length = length;
            qemu_log_mask(LOG_UNIMP, "cmc-usb-net: vendor read 0x%02x unhandled\n", cmd);
            return;
        }
    }

    if ((request & ~0xff) == VendorDeviceOutRequest) {         /* vendor OUT */
        switch (cmd) {
        case AX_CMD_SET_SW_MII:
            s->sw_mii = true;
            return;
        case AX_CMD_SET_HW_MII:
            s->sw_mii = false;
            return;
        case AX_CMD_WRITE_MII_REG:
            if (length >= 2) {
                phy_write(s, index & 0x1f, lduw_le_p(data));
            }
            return;
        case AX_CMD_WRITE_RX_CTL:
            s->rx_ctl = value;
            if (s->nic && (s->rx_ctl & AX_RX_CTL_SO)) {
                qemu_flush_queued_packets(qemu_get_queue(s->nic));
            }
            return;
        case AX_CMD_WRITE_MEDIUM_MODE:
            s->medium = value;
            return;
        case AX_CMD_WRITE_NODE_ID:
            if (length >= 6) {                                 /* 6 bytes => set MAC; 0 bytes => WRITE_IPG2, ignore */
                memcpy(s->mac, data, 6);
            }
            return;
        case AX_CMD_WRITE_GPIOS:
            s->gpios = value;
            return;
        case AX_CMD_WRITE_MONITOR_MODE:
            s->monitor = value;
            return;
        case AX_CMD_WRITE_MULTI_FILTER:
            if (length >= 8) {
                memcpy(s->multi, data, 8);
            }
            return;
        case AX_CMD_WRITE_IPG0:                                /* 772: IPG0|IPG1 in value, IPG2 in index */
            s->ipg[0] = value & 0xff;
            s->ipg[1] = value >> 8;
            s->ipg[2] = index & 0xff;
            return;
        case AX_CMD_WRITE_IPG1:
            s->ipg[1] = value & 0xff;
            return;
        case AX_CMD_WRITE_EEPROM: {
            unsigned off = (value & 0xff) * 2;
            if (off + 1 < sizeof(s->eeprom)) {
                stw_le_p(s->eeprom + off, index);
            }
            return;
        }
        case AX_CMD_SW_PHY_SELECT:
            s->phy_select = value & 0xff;
            return;
        case AX_CMD_SW_RESET:
        case AX_CMD_WRITE_ENABLE:
        case AX_CMD_WRITE_DISABLE:
            return;
        default:
            qemu_log_mask(LOG_UNIMP, "cmc-usb-net: vendor write 0x%02x unhandled\n", cmd);
            return;
        }
    }

    p->status = USB_RET_STALL;
}

/* interrupt endpoint: the link-status report. byte 2 bit 0 set = PHY link up */
static void cmc_net_handle_statusin(CmcUsbNet *s, USBPacket *p)
{
    uint8_t buf[8] = { 0, 0, 0x01, 0, 0, 0, 0, 0 };

    if (p->iov.size < 8) {
        p->status = USB_RET_STALL;
        return;
    }
    usb_packet_copy(p, buf, 8);
}

static void cmc_net_handle_datain(CmcUsbNet *s, USBPacket *p)
{
    unsigned len;

    if (!s->in_len || s->in_ptr >= s->in_len) {
        cmc_net_reset_in(s);
        p->status = USB_RET_NAK;
        return;
    }
    len = s->in_len - s->in_ptr;
    if (len > p->iov.size) {
        len = p->iov.size;
    }
    usb_packet_copy(p, s->in_buf + s->in_ptr, len);
    s->in_ptr += len;
    if (s->in_ptr >= s->in_len && ((s->in_len & 511) || !len)) {
        cmc_net_reset_in(s);                            /* no short packet needed */
    }
}

static void cmc_net_handle_dataout(CmcUsbNet *s, USBPacket *p)
{
    unsigned room = sizeof(s->out_buf) - s->out_ptr;
    unsigned take = p->iov.size < room ? p->iov.size : room;

    usb_packet_copy(p, s->out_buf + s->out_ptr, take);
    s->out_ptr += take;

    /* unpack every whole frame the host has queued: 4-byte header, frame, maybe a 4-byte pad */
    while (s->out_ptr >= 4) {
        uint32_t hdr = ldl_le_p(s->out_buf);
        unsigned plen = hdr & 0xffff;
        unsigned chk = (hdr >> 16) & 0xffff;

        if ((plen ^ chk) != 0xffff) {
            s->out_ptr = 0;                             /* header lost: drop what we have */
            break;
        }
        if (plen == 0) {                                /* the padding word 0xffff0000 */
            memmove(s->out_buf, s->out_buf + 4, s->out_ptr - 4);
            s->out_ptr -= 4;
            continue;
        }
        if (s->out_ptr < 4 + plen) {
            break;                                      /* wait for the rest of the frame */
        }
        if (s->nic) {
            qemu_send_packet(qemu_get_queue(s->nic), s->out_buf + 4, plen);
        }
        memmove(s->out_buf, s->out_buf + 4 + plen, s->out_ptr - (4 + plen));
        s->out_ptr -= 4 + plen;
    }
}

static void cmc_net_handle_data(USBDevice *dev, USBPacket *p)
{
    CmcUsbNet *s = CMC_USB_NET(dev);

    switch (p->pid) {
    case USB_TOKEN_IN:
        if (p->ep->nr == 1) {
            cmc_net_handle_statusin(s, p);
            return;
        }
        if (p->ep->nr == 2) {
            cmc_net_handle_datain(s, p);
            return;
        }
        break;
    case USB_TOKEN_OUT:
        if (p->ep->nr == 3) {
            cmc_net_handle_dataout(s, p);
            return;
        }
        break;
    default:
        break;
    }
    p->status = USB_RET_STALL;
}

static void cmc_net_realize(USBDevice *dev, Error **errp)
{
    CmcUsbNet *s = CMC_USB_NET(dev);

    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    s->intr = usb_ep_get(dev, USB_TOKEN_IN, 1);
    s->bulk_in = usb_ep_get(dev, USB_TOKEN_IN, 2);

    s->medium = AX88772_MEDIUM_DEFAULT;
    s->rx_ctl = 0;
    s->phy[PHY_BMCR] = 0x3100;                          /* autoneg on, 100M, full duplex */
    s->phy[PHY_BMSR] = 0x782d;                          /* link up, autoneg complete, 10/100 full+half */
    s->phy[PHY_ID1]  = 0x003b;                          /* the AX88772 embedded PHY identifier */
    s->phy[PHY_ID2]  = 0x1881;
    s->phy[PHY_ANAR] = 0x01e1;
    s->phy[PHY_ANLPAR] = 0x45e1;

    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    memcpy(s->mac, s->conf.macaddr.a, 6);
    /* a driver that reads the MAC from the serial EEPROM (words 4..6) gets the same one */
    stw_le_p(s->eeprom + 8,  s->mac[0] | s->mac[1] << 8);
    stw_le_p(s->eeprom + 10, s->mac[2] | s->mac[3] << 8);
    stw_le_p(s->eeprom + 12, s->mac[4] | s->mac[5] << 8);

    s->nic = qemu_new_nic(&net_cmc_info, &s->conf, object_get_typename(OBJECT(s)),
                          dev->qdev.id, &dev->qdev.mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
    snprintf(s->usbstring_mac, sizeof(s->usbstring_mac), "%02X%02X%02X%02X%02X%02X",
             s->mac[0], s->mac[1], s->mac[2], s->mac[3], s->mac[4], s->mac[5]);
}

static void cmc_net_unrealize(USBDevice *dev)
{
    CmcUsbNet *s = CMC_USB_NET(dev);

    qemu_del_nic(s->nic);
}

/* Like QEMU's usb-net and every other device of this machine, the state is not described, so savevm/migration
 * stay refused (see the file header and tests/test_machine.py). */
static const VMStateDescription vmstate_cmc_net = {
    .name = "cmc-usb-net",
    .unmigratable = 1,
};

static const Property cmc_net_properties[] = {
    DEFINE_NIC_PROPERTIES(CmcUsbNet, conf),
};

static void cmc_net_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    uc->realize        = cmc_net_realize;
    uc->unrealize      = cmc_net_unrealize;
    uc->product_desc   = "ASIX AX88772 USB Ethernet";
    uc->usb_desc       = &descriptors;
    uc->handle_reset   = cmc_net_handle_reset;
    uc->handle_control = cmc_net_handle_control;
    uc->handle_data    = cmc_net_handle_data;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    dc->fw_name = "network";
    dc->vmsd = &vmstate_cmc_net;
    device_class_set_props(dc, cmc_net_properties);
}

static const TypeInfo cmc_net_types[] = {
    { .name = TYPE_CMC_USB_NET, .parent = TYPE_USB_DEVICE,
      .instance_size = sizeof(CmcUsbNet), .class_init = cmc_net_class_init },
};
DEFINE_TYPES(cmc_net_types)
