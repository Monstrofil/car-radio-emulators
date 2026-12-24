/*
 * WLAN half of the TI WL18xx radio chip: an SDIO card on one of the OMAP5's
 * MMC controllers, with an interrupt line of its own on GPIO1_15.
 *
 * There is no radio behind it. The chip hears one access point, which exists
 * only here: open, no encryption, 802.11 open-system authentication. A station
 * that joins it finds a router (sync3_router.c), which has no line to anywhere:
 * nothing of this reaches the host's network.
 *
 * The chip shows its bus through four windows in SDIO function 2. The driver
 * (devnp-ti18xx_omap5.so) sets up the clocks, loads the firmware into the
 * chip's memory and starts its processor; from then on it talks to that
 * firmware through a command mailbox, an event mailbox and a status block. The
 * firmware is not executed here: this model takes its place, as far as the
 * driver uses it. Anything else is logged and answered with "unknown".
 *
 * Facts: the driver itself; Linux wlcore/wl18xx for names and structures, whose
 * offsets and sizes agree with those that the driver uses.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "hw/qdev-core.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "net/eth.h"
#include "omap5.h"
#include "sync3_router.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sync3WlanState, SYNC3_WLAN)

/* SDIO */
#define FN_WLAN             2
#define CCCR_IO_ENABLE      0x02
#define CCCR_IO_READY       0x03
#define FBR_BLOCK_SIZE(fn)  (0x100 * (fn) + 0x10)
#define R5_STATE_CMD        0x1000
#define R5_OUT_OF_RANGE     0x0100
#define TRANSFER_MAX        (512 * 512)

#define ELP_CTRL            0x1fffc         /* function 0. bit 0: wake up */

/* in function 2, behind the windows */
#define WINDOWS             4
#define WINDOW_REGS         0x1ffc0         /* size and start of each */

/* on the chip's bus */
#define REG_CLOCK_DETECT    0xa020a4        /* half word at ..a6 */
#define CLOCK_26_MHZ        5
#define REG_MAC             0xa02602
#define REG_PLATFORM        0xa0e3e0
#define PLATFORM_185X       5               /* the driver accepts 5 and 6 */
#define REG_IRQ_POLARITY    0xa00064        /* bit 1: the line is active low */
#define REG_ECPU_CONTROL    0x802004        /* bit 0: run */
#define REG_TRIGGER         0x805078
#define TRIGGER_COMMAND     (1u << 28)
#define TRIGGER_EVENT_ACK   (1u << 29)
#define REG_IRQ_MASK        0x8050dc
#define REG_IRQ_STATUS      0x8050e8
#define REG_IRQ_ACK         0x8050f0
#define REG_IRQ_CLEAR       0x8050f8        /* reading it clears */
#define REG_CHIP_ID         0x81542c
#define CHIP_ID_185X_PG20   0x06030111
#define REG_COMMAND_BOX     0x8154ec        /* where the mailboxes are */
#define REG_EVENT_BOX       0x8154f0
#define REG_DATA            0xc00018        /* packets, always this address */

/* the firmware's memory; status and command box where drivers expect them */
#define MEM_STATUS          0xb00404
#define MEM_COMMAND         0xb007b4
#define MEM_EVENT           0xb00c00        /* our choice */
#define EVENT_BOX_SIZE      0xb4

enum {                                      /* interrupts */
    IRQ_INIT_COMPLETE = 1u << 1, IRQ_EVENT_A = 1u << 2, IRQ_EVENT_B = 1u << 3,
    IRQ_COMMAND = 1u << 4, IRQ_AWAKE = 1u << 5, IRQ_DATA = 1u << 6,
};

/* status block; the interrupt register precedes it, so offsets are 4 less */
#define STATUS_RX_COUNT     0x00
#define STATUS_RX_DESC      0x04            /* 32 words */
#define STATUS_TIME         0x84
#define STATUS_TX_RELEASED  0x90            /* memory blocks, ever */
#define STATUS_TX_TOTAL     0x94
#define STATUS_TX_AC        0x98            /* packets per access category */
#define STATUS_TX_LINK      0x9c            /* packets per link */
#define STATUS_TX_INDEX     0xb4            /* ring of finished packets */
#define STATUS_TX_DONE      0xb5
#define STATUS_THRESHOLDS   0xdc
#define TX_RING             33
#define TX_NOT_PADDED       0x80            /* another packet follows */
#define TX_HEADER_PAD       (1u << 1)       /* attribute: 2 bytes before */
#define TX_BLOCKS           64              /* our choice */
#define LINKS               16

enum {                                      /* commands */
    CMD_INTERROGATE = 1, CMD_CONFIGURE = 2, CMD_ENABLE_RX = 3,
    CMD_ENABLE_TX = 4, CMD_DISABLE_RX = 5, CMD_DISABLE_TX = 6, CMD_SCAN = 7,
    CMD_STOP_SCAN = 8, CMD_SET_KEYS = 9, CMD_SET_TEMPLATE = 12,
    CMD_SET_PS_MODE = 19, CMD_SCAN_SSIDS = 28, CMD_SET_PEER_STATE = 31,
    CMD_REMAIN_ON_CHANNEL = 32, CMD_CANCEL_REMAIN_ON_CHANNEL = 33,
    CMD_ADD_PEER = 37, CMD_REMOVE_PEER = 38, CMD_ROLE_ENABLE = 39,
    CMD_ROLE_DISABLE = 40, CMD_ROLE_START = 41, CMD_ROLE_STOP = 42,
    CMD_DFS_CHANNELS = 60,
};
enum { STATUS_SUCCESS = 1, STATUS_UNKNOWN_CMD = 2, STATUS_UNKNOWN_IE = 3 };
enum { ACX_MEM_CFG = 0x01, ACX_MEM_MAP = 0x04, ACX_EVENT_MASK = 0x11 };
#define COMMAND_MAX         0x400
#define EVENT_SCAN_COMPLETE (1u << 8)
#define EVENT_PEER_REMOVED  (1u << 15)
#define EVENT_NETWORK_FOUND (1u << 16)      /* by a scan of type 1 */
#define EVENT_ON_CHANNEL    (1u << 18)
#define EVENT_DFS_CONFIGURED (1u << 19)
/* in the event mailbox */
#define EVENT_RESULTS       4               /* of each scan type, 1 byte */
#define EVENT_LINKS_REMOVED 0x10            /* bitmap of links, 4 bytes */
#define EVENT_ROLES_ON_CHANNEL 0x18         /* bitmap of roles, 2 bytes */

/* CMD_SCAN, behind the header */
#define SCAN_TYPE           1               /* 0: once; 1: for a known name */
#define SCAN_PASSIVE        12              /* channels per band: 2.4, 5, 4.9 */
#define SCAN_ACTIVE         15
#define SCAN_CHANNELS       28
#define SCAN_CHANNEL_SIZE   12
#define SCAN_CHANNELS_2G    14
#define SCAN_TAG            661             /* returned with each result */

/* class of a received packet */
#define RX_CLASS_MANAGEMENT 1
#define RX_CLASS_DATA       2
#define RX_CLASS_BEACON     4

/* 802.11, first byte of a frame: type and subtype */
#define FC_ASSOC_REQUEST    0x00
#define FC_ASSOC_RESPONSE   0x10
#define FC_REASSOC_REQUEST  0x20
#define FC_REASSOC_RESPONSE 0x30
#define FC_PROBE_REQUEST    0x40
#define FC_PROBE_RESPONSE   0x50
#define FC_DISASSOC         0xa0
#define FC_AUTH             0xb0
#define FC_DEAUTH           0xc0
#define FC_DATA             0x08
#define FC_IS_DATA(x)       (((x) & 0x0c) == 0x08)
#define FC_NO_DATA          0x40            /* of a data frame: it has none */
#define FC_QOS              0x80            /* of a data frame */
#define FC1_TO_DS           0x01            /* second byte */
#define FC1_FROM_DS         0x02
#define HEADER              24
#define STATUS_REFUSED      1
#define STATUS_AUTH_KIND    13
#define REASON_NOT_AUTHENTICATED 6
#define REASON_NOT_ASSOCIATED    7
#define AP_CAPABILITIES     0x0401          /* ESS, short slots */
#define BUS_BLOCK           256             /* received packets start on one */
#define SCAN_TIME_MS        100             /* our choice */

/*
 * How much of the chip's address space may hold something. The firmware and
 * its data take some 600 KiB; which parts of the space are memory is not known.
 */
#define MEMORY_PAGES        1024
#define CHIP_PAGE          4096u
/* Packets that wait for the driver: as many as the status block can name. */
#define RX_SLOTS            32

/* the access point that only exists here */
#define AP_CHANNEL          6
#define AP_RSSI             -50
static const uint8_t ap_address[6] = { 0x02, 0x45, 0x4e, 0x00, 0x00, 0x02 };
static const char ap_ssid[] = "Virtual WLAN";

/* The real address is in the chip's fuses, one per chip: this is invented. */
static const uint8_t own_address[6] = { 0x02, 0x59, 0x53, 0x00, 0x00, 0x02 };

struct Sync3WlanState {
    DeviceState parent_obj;
    qemu_irq irq;
    QEMUTimer *scan;
    GHashTable *memory;                     /* pages of the chip's bus */
    bool powered, running, asleep;
    uint32_t pending, mask;

    /* SDIO */
    uint8_t cccr[0x400];
    struct { uint32_t size, start; } window[WINDOWS];
    uint32_t transfer_reg;                  /* argument of CMD53 */
    uint32_t length, pos;
    uint8_t *data;

    /* what the firmware remembers */
    GQueue *rx;                             /* GByteArray: packets to fetch */
    uint8_t link;                           /* that the station sends on */
    bool authenticated, associated;         /* what the access point knows */
    uint16_t sequence;
    uint8_t rx_count, tx_index, scan_tag, scan_type;
    bool known;                             /* the driver looks for our name */
    uint32_t tx_released, event_mask, events;
    uint8_t event_data[EVENT_BOX_SIZE];
    int event_box;
    bool event_busy;
    char version[2][20];                    /* found in the loaded firmware */
    int versions;
};

/* ---- the chip's bus ---- */

/* NULL: nothing was ever written there, or with "make" that memory is full */
static uint8_t *wlan_page(Sync3WlanState *s, uint32_t addr, bool make)
{
    gpointer page = GUINT_TO_POINTER(addr / CHIP_PAGE);
    uint8_t *data = g_hash_table_lookup(s->memory, page);

    if (!data && make && g_hash_table_size(s->memory) < MEMORY_PAGES) {
        data = g_malloc0(CHIP_PAGE);
        g_hash_table_insert(s->memory, page, data);
    }
    return data;
}

/* A byte that the model itself uses: wlan_clear() has made its page. */
static uint8_t *wlan_byte(Sync3WlanState *s, uint32_t addr)
{
    return wlan_page(s, addr, false) + addr % CHIP_PAGE;
}

static void wlan_get(Sync3WlanState *s, uint32_t addr, void *buf, uint32_t len)
{
    for (uint32_t n; len; addr += n, buf += n, len -= n) {
        uint8_t *page = wlan_page(s, addr, false);

        n = MIN(len, CHIP_PAGE - addr % CHIP_PAGE);
        if (page) {
            memcpy(buf, page + addr % CHIP_PAGE, n);
        } else {
            memset(buf, 0, n);
        }
    }
}

static void wlan_put(Sync3WlanState *s, uint32_t addr, const void *buf,
                     uint32_t len)
{
    for (uint32_t n; len; addr += n, buf += n, len -= n) {
        uint8_t *page = wlan_page(s, addr, true);

        n = MIN(len, CHIP_PAGE - addr % CHIP_PAGE);
        if (page) {
            memcpy(page + addr % CHIP_PAGE, buf, n);
        } else {
            OMAP5_LIMIT("the WLAN chip has no more memory for 0x%x", addr);
        }
    }
}

static uint32_t wlan_get32(Sync3WlanState *s, uint32_t addr)
{
    uint8_t v[4];

    wlan_get(s, addr, v, 4);
    return ldl_le_p(v);
}

static void wlan_put32(Sync3WlanState *s, uint32_t addr, uint32_t value)
{
    uint8_t v[4];

    stl_le_p(v, value);
    wlan_put(s, addr, v, 4);
}

static void wlan_update(Sync3WlanState *s)
{
    bool active = s->powered && (s->pending & ~s->mask);
    bool low = !s->powered || (wlan_get32(s, REG_IRQ_POLARITY) & 2);

    /* without power the line is taken to be pulled up */
    qemu_set_irq(s->irq, active != low);
}

static void wlan_raise(Sync3WlanState *s, uint32_t bits)
{
    s->pending |= bits;
    wlan_update(s);
}

/* ---- firmware ---- */

/* Events wait until the driver has taken the one before. */
static void wlan_send_events(Sync3WlanState *s)
{
    uint32_t events = s->events & ~s->event_mask;

    s->events = 0;
    if (!events || s->event_busy) {
        s->events = s->event_busy ? events : 0;
        return;
    }
    stl_le_p(s->event_data, events);
    wlan_put(s, MEM_EVENT + s->event_box * EVENT_BOX_SIZE, s->event_data,
             EVENT_BOX_SIZE);
    memset(s->event_data, 0, EVENT_BOX_SIZE);
    s->event_busy = true;
    wlan_raise(s, s->event_box ? IRQ_EVENT_B : IRQ_EVENT_A);
    s->event_box ^= 1;
}

/* A frame from the air, behind the descriptor that the firmware adds. */
static void wlan_receive(Sync3WlanState *s, const uint8_t *frame, int len,
                         int class, int link, int tag, int channel)
{
    int total = 16 + len;
    uint8_t desc[16] = {
        [2] = tag << 3, [5] = channel, [6] = (uint8_t)AP_RSSI, [7] = 40,
        [12] = class, [13] = link,
    };
    uint32_t slot = s->rx_count % RX_SLOTS;
    GByteArray *packet;

    if (g_queue_get_length(s->rx) >= RX_SLOTS) {
        OMAP5_LIMIT("%d packets wait in the WLAN chip, others are lost",
                    RX_SLOTS);
        return;
    }
    packet = g_byte_array_new();
    stw_le_p(desc, total);
    stl_le_p(desc + 8, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
    g_byte_array_append(packet, desc, sizeof(desc));
    g_byte_array_append(packet, frame, len);
    g_byte_array_set_size(packet, total);
    g_queue_push_tail(s->rx, packet);

    wlan_put32(s, MEM_STATUS + STATUS_RX_DESC + 4 * slot, total << 8 | 1);
    *wlan_byte(s, MEM_STATUS + STATUS_RX_COUNT) = ++s->rx_count;
    wlan_raise(s, IRQ_DATA);
}

/* ---- the access point ---- */

/* A management frame's header, from the access point to the station */
static int ap_header(Sync3WlanState *s, uint8_t *frame, int type)
{
    memset(frame, 0, HEADER);
    frame[0] = type;
    memcpy(frame + 4, own_address, 6);
    memcpy(frame + 10, ap_address, 6);
    memcpy(frame + 16, ap_address, 6);
    stw_le_p(frame + 22, s->sequence++ << 4);
    return HEADER;
}

static int ap_rates(uint8_t *at)
{
    memcpy(at, "\x01\x08\x82\x84\x8b\x96\x0c\x12\x18\x24", 10);
    memcpy(at + 10, "\x32\x04\x30\x48\x60\x6c", 6);     /* more rates */
    return 16;
}

/* Open, no encryption. */
static void ap_probe_response(Sync3WlanState *s, int class, int link, int tag)
{
    uint8_t frame[128];
    int len = strlen(ap_ssid), n = ap_header(s, frame, FC_PROBE_RESPONSE);

    stq_le_p(frame + n, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
    stw_le_p(frame + n + 8, 100);           /* beacon interval */
    stw_le_p(frame + n + 10, AP_CAPABILITIES);
    n += 12;
    frame[n++] = 0;                         /* SSID */
    frame[n++] = len;
    memcpy(frame + n, ap_ssid, len);
    n += len;
    n += ap_rates(frame + n);
    frame[n++] = 3;                         /* channel */
    frame[n++] = 1;
    frame[n++] = AP_CHANNEL;
    wlan_receive(s, frame, n, class, link, tag, AP_CHANNEL);
}

static void ap_authenticate(Sync3WlanState *s, const uint8_t *body, int len)
{
    uint8_t frame[HEADER + 6];
    int n = ap_header(s, frame, FC_AUTH);
    int status = 0;

    if (len < 6 || lduw_le_p(body + 2) != 1) {
        return;
    }
    if (lduw_le_p(body)) {                  /* not the open system */
        status = STATUS_AUTH_KIND;
    }
    s->authenticated = !status;
    s->associated = false;
    stw_le_p(frame + n, lduw_le_p(body));
    stw_le_p(frame + n + 2, 2);
    stw_le_p(frame + n + 4, status);
    wlan_receive(s, frame, n + 6, RX_CLASS_MANAGEMENT, s->link, 0, AP_CHANNEL);
}

static void ap_leave(Sync3WlanState *s, int type, int reason)
{
    uint8_t frame[HEADER + 2];
    int n = ap_header(s, frame, type);

    stw_le_p(frame + n, reason);
    wlan_receive(s, frame, n + 2, RX_CLASS_MANAGEMENT, s->link, 0, AP_CHANNEL);
}

static void ap_associate(Sync3WlanState *s, const uint8_t *body, int len,
                         bool again)
{
    uint8_t frame[HEADER + 32];
    int at = again ? 10 : 4, n, status = STATUS_REFUSED;

    if (!s->authenticated) {
        ap_leave(s, FC_DEAUTH, REASON_NOT_AUTHENTICATED);
        return;
    }
    for (; at + 2 <= len && at + 2 + body[at + 1] <= len;
         at += 2 + body[at + 1]) {
        if (!body[at] && body[at + 1] == strlen(ap_ssid) &&
            !memcmp(body + at + 2, ap_ssid, body[at + 1])) {
            status = 0;
        }
    }
    s->associated = !status;
    qemu_log_mask(LOG_UNIMP, "wlan: the station %s\n",
                  status ? "is refused: other name" : "has joined");
    n = ap_header(s, frame, again ? FC_REASSOC_RESPONSE : FC_ASSOC_RESPONSE);
    stw_le_p(frame + n, AP_CAPABILITIES);
    stw_le_p(frame + n + 2, status);
    stw_le_p(frame + n + 4, status ? 0 : 0xc001);
    n += 6;
    n += ap_rates(frame + n);
    wlan_receive(s, frame, n, RX_CLASS_MANAGEMENT, s->link, 0, AP_CHANNEL);
}

/* From the router to the station */
static void ap_deliver(Sync3WlanState *s, const uint8_t *packet, int len)
{
    uint8_t frame[HEADER + ROUTER_FRAME_MAX];
    int n = ap_header(s, frame, FC_DATA);

    frame[1] = FC1_FROM_DS;
    memcpy(frame + 4, packet, 6);
    memcpy(frame + 16, packet + 6, 6);
    memcpy(frame + n, "\xaa\xaa\x03\0\0", 6);
    memcpy(frame + n + 6, packet + 12, len - 12);
    wlan_receive(s, frame, n + 6 + len - 12, RX_CLASS_DATA, s->link, 0,
                 AP_CHANNEL);
}

/* A data frame: LLC and SNAP make way for an Ethernet header. */
static void ap_forward(Sync3WlanState *s, const uint8_t *frame, int len)
{
    int header = HEADER + (frame[0] & FC_QOS ? 2 : 0);
    uint8_t packet[ROUTER_FRAME_MAX], answer[ROUTER_FRAME_MAX];

    if (frame[0] & FC_NO_DATA) {
        return;                             /* only tells of power saving */
    }
    if (!s->associated) {
        ap_leave(s, FC_DISASSOC, REASON_NOT_ASSOCIATED);
        return;
    }
    if ((frame[1] & (FC1_TO_DS | FC1_FROM_DS)) != FC1_TO_DS ||
        len < header + 8 || memcmp(frame + header, "\xaa\xaa\x03\0\0", 5)) {
        qemu_log_mask(LOG_UNIMP, "wlan: data frame %02x %02x is not known\n",
                      frame[0], frame[1]);
        return;
    }
    len -= header + 6;                      /* type and data */
    if (12 + len > sizeof(packet)) {
        return;
    }
    memcpy(packet, frame + 16, 6);
    memcpy(packet + 6, frame + 10, 6);
    memcpy(packet + 12, frame + header + 6, len);
    len = sync3_router_receive(ap_address, packet, 12 + len, answer);
    if (len) {
        ap_deliver(s, answer, len);
    }
}

/* What the station sends. */
static void ap_hear(Sync3WlanState *s, const uint8_t *frame, int len)
{
    const uint8_t *body = frame + HEADER;

    if (len < HEADER) {
        return;
    }
    if (frame[0] == FC_PROBE_REQUEST) {
        ap_probe_response(s, RX_CLASS_BEACON, s->link, 0);
        return;
    }
    if (memcmp(frame + 4, ap_address, 6)) {
        return;
    }
    len -= HEADER;
    if (FC_IS_DATA(frame[0])) {
        ap_forward(s, frame, len + HEADER);
        return;
    }
    switch (frame[0]) {
    case FC_AUTH:
        ap_authenticate(s, body, len);
        break;
    case FC_ASSOC_REQUEST:
    case FC_REASSOC_REQUEST:
        ap_associate(s, body, len, frame[0] == FC_REASSOC_REQUEST);
        break;
    case FC_DEAUTH:
        s->authenticated = false;
        /* fall through */
    case FC_DISASSOC:
        s->associated = false;
        qemu_log_mask(LOG_UNIMP, "wlan: the station has left\n");
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "wlan: frame %02x is not known\n", frame[0]);
        break;
    }
}

/* ---- commands ---- */

/*
 * The networks that a scan of type 1 looks for: their number, then 34 bytes for
 * each: kind, length, name
 */
static bool wlan_knows_ap(const uint8_t *list)
{
    for (int i = 0; i < MIN(list[0], 16); i++) {
        const uint8_t *entry = list + 1 + 34 * i;

        if (entry[1] == strlen(ap_ssid) &&
            !memcmp(entry + 2, ap_ssid, entry[1])) {
            return true;
        }
    }
    return false;
}

static void wlan_scan_done(void *opaque)
{
    Sync3WlanState *s = opaque;

    /* Type 1 ends with its first report: the driver counts on that. */
    ap_probe_response(s, RX_CLASS_BEACON, 0, s->scan_tag);
    s->event_data[EVENT_RESULTS + s->scan_type] = 1;
    s->events |= s->scan_type ? EVENT_NETWORK_FOUND : EVENT_SCAN_COMPLETE;
    wlan_send_events(s);
}

static bool wlan_scan_hears(const uint8_t *scan)
{
    int channels = MIN(scan[SCAN_PASSIVE] + scan[SCAN_ACTIVE],
                       SCAN_CHANNELS_2G);

    for (int i = 0; i < channels; i++) {
        if (scan[SCAN_CHANNELS + i * SCAN_CHANNEL_SIZE + 6] == AP_CHANNEL) {
            return true;
        }
    }
    return false;
}

static int wlan_interrogate(Sync3WlanState *s, uint8_t *data)
{
    uint16_t id = lduw_le_p(data);

    if (id == ACX_MEM_MAP) {
        memset(data + 4, 0, 96);
        stl_le_p(data + 4 + 18 * 4, TX_BLOCKS);
        stl_le_p(data + 4 + 19 * 4, TX_BLOCKS);
        return STATUS_SUCCESS;
    }
    qemu_log_mask(LOG_UNIMP, "wlan: element %02x is not known\n", id);
    return STATUS_UNKNOWN_IE;
}

static void wlan_command(Sync3WlanState *s)
{
    uint8_t box[COMMAND_MAX];
    uint8_t *data = box + 4;
    int status = STATUS_SUCCESS;
    uint16_t cmd;

    wlan_get(s, MEM_COMMAND, box, sizeof(box));
    cmd = lduw_le_p(box);
    qemu_log_mask(LOG_UNIMP, "wlan: command %d, %02x %02x %02x %02x %02x %02x "
                  "%02x %02x\n", cmd, data[0], data[1], data[2], data[3],
                  data[4], data[5], data[6], data[7]);
    switch (cmd) {
    case CMD_INTERROGATE:
        status = wlan_interrogate(s, data);
        break;
    case CMD_CONFIGURE:
        if (lduw_le_p(data) == ACX_EVENT_MASK) {
            s->event_mask = ldl_le_p(data + 4);
        }
        break;
    case CMD_ROLE_ENABLE:
        /* the driver asks with 0xff; the number is the firmware's to choose */
        if (data[0] == 0xff) {
            data[0] = data[1];
        }
        break;
    case CMD_SCAN:
        s->scan_tag = data[SCAN_TAG] & 7;
        s->scan_type = data[SCAN_TYPE] & 1;
        qemu_log_mask(LOG_UNIMP, "wlan: scan of type %d, %d + %d channels at "
                      "2.4 GHz, tag %d: %s\n", data[SCAN_TYPE],
                      data[SCAN_PASSIVE], data[SCAN_ACTIVE], s->scan_tag,
                      !wlan_scan_hears(data) ? "not on our channel" :
                      s->scan_type && !s->known ? "for another network" :
                      "finds the access point");
        if (wlan_scan_hears(data) && (!s->scan_type || s->known)) {
            timer_mod(s->scan, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                               SCAN_TIME_MS);
        } else if (!s->scan_type) {
            s->events |= EVENT_SCAN_COMPLETE;
        }                                   /* type 1 goes on listening */
        break;
    case CMD_STOP_SCAN:
        timer_del(s->scan);
        s->events |= data[SCAN_TYPE] ? EVENT_NETWORK_FOUND
                                     : EVENT_SCAN_COMPLETE;
        break;
    case CMD_SCAN_SSIDS:
        s->known = wlan_knows_ap(data);
        break;
    case CMD_REMAIN_ON_CHANNEL:
        /* there at once */
        stw_le_p(s->event_data + EVENT_ROLES_ON_CHANNEL, 1u << (data[0] & 15));
        s->events |= EVENT_ON_CHANNEL;
        break;
    case CMD_REMOVE_PEER:
        stl_le_p(s->event_data + EVENT_LINKS_REMOVED, 1u << (data[0] % LINKS));
        s->events |= EVENT_PEER_REMOVED;
        break;
    case CMD_DFS_CHANNELS:
        s->events |= EVENT_DFS_CONFIGURED;
        break;
    case CMD_ENABLE_RX:
    case CMD_ENABLE_TX:
    case CMD_DISABLE_RX:
    case CMD_DISABLE_TX:
    case CMD_SET_TEMPLATE:
    case CMD_SET_KEYS:
    case CMD_SET_PS_MODE:
    case CMD_SET_PEER_STATE:
    case CMD_CANCEL_REMAIN_ON_CHANNEL:
    case CMD_ADD_PEER:
    case CMD_ROLE_DISABLE:
    case CMD_ROLE_START:
    case CMD_ROLE_STOP:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "wlan: command %d is not known\n", cmd);
        status = STATUS_UNKNOWN_CMD;
        break;
    }
    stw_le_p(box + 2, status);
    wlan_put(s, MEM_COMMAND, box, sizeof(box));
    wlan_raise(s, IRQ_COMMAND);
    wlan_send_events(s);
}

/* The frame behind the host's descriptor goes on the air. */
static void wlan_air(Sync3WlanState *s, const uint8_t *data, uint32_t size)
{
    uint32_t at = 16 + (lduw_le_p(data + 10) & TX_HEADER_PAD ? 2 : 0);
    uint32_t end = MIN(size, lduw_le_p(data));

    if (at < end) {
        s->link = data[14] % LINKS;
        ap_hear(s, data + at, end - at);
    }
}

/* Packets of one burst: each starts with a descriptor, its length in bytes. */
static void wlan_transmit(Sync3WlanState *s, const uint8_t *data, uint32_t len)
{
    while (len >= 16) {
        uint32_t size = ROUND_UP(lduw_le_p(data), 4);
        uint8_t blocks = data[2], id = data[12], link = data[14] % LINKS;

        if (size < 16) {
            break;
        }
        qemu_log_mask(LOG_UNIMP, "wlan: packet %d of %d bytes on link %d, "
                      "attributes %04x, frame %04x\n", id, size, link,
                      lduw_le_p(data + 10), len >= 18 ? lduw_be_p(data + 16)
                                                      : 0);
        s->tx_released += blocks;
        wlan_put32(s, MEM_STATUS + STATUS_TX_RELEASED, s->tx_released);
        ++*wlan_byte(s, MEM_STATUS + STATUS_TX_AC);
        ++*wlan_byte(s, MEM_STATUS + STATUS_TX_LINK + link);
        *wlan_byte(s, MEM_STATUS + STATUS_TX_DONE + s->tx_index) = id & 0x7f;
        s->tx_index = (s->tx_index + 1) % TX_RING;
        *wlan_byte(s, MEM_STATUS + STATUS_TX_INDEX) = s->tx_index;
        wlan_raise(s, IRQ_DATA);
        size = MIN(size, len);
        wlan_air(s, data, size);
        if (!(data[3] & TX_NOT_PADDED)) {
            break;                          /* the last one of the burst */
        }
        data += size;
        len -= size;
    }
}

/* The chip keeps its address with the last byte first. */
static void wlan_own_address(uint8_t *mac)
{
    for (int i = 0; i < 6; i++) {
        mac[i] = own_address[5 - i];
    }
}

static void wlan_start(Sync3WlanState *s)
{
    uint8_t info[0x54] = { 0 };

    s->running = true;
    wlan_put32(s, REG_COMMAND_BOX, MEM_COMMAND);
    wlan_put32(s, REG_EVENT_BOX, MEM_EVENT);
    wlan_put32(s, MEM_STATUS + STATUS_TX_TOTAL, TX_BLOCKS);
    /* limits of the host's queues per link: our choice, all the same */
    for (int i = 0; i < 7; i++) {
        *wlan_byte(s, MEM_STATUS + STATUS_THRESHOLDS + i) = 8;
    }
    /* the driver reads this from the command box */
    wlan_own_address(info);
    memcpy(info + 8, s->version[0], 20);
    stl_le_p(info + 0x1c, CHIP_ID_185X_PG20);
    memcpy(info + 0x40, s->version[1], 20);
    wlan_put(s, MEM_COMMAND, info, sizeof(info));
    qemu_log_mask(LOG_UNIMP, "wlan: firmware \"%s\" started\n", s->version[0]);
    wlan_raise(s, IRQ_INIT_COMPLETE);
}

/* ---- registers ---- */

static bool wlan_covers(uint32_t addr, uint32_t len, uint32_t reg)
{
    return reg >= addr && reg - addr < len;
}

static void wlan_bus_read(Sync3WlanState *s, uint32_t addr, uint8_t *buf,
                          uint32_t len)
{
    if (addr == REG_DATA) {
        GByteArray *packet = g_queue_pop_head(s->rx);

        memset(buf, 0, len);
        for (uint32_t pos = 0; packet; packet = g_queue_pop_head(s->rx)) {
            memcpy(buf + pos, packet->data, MIN(packet->len, len - pos));
            pos += ROUND_UP(packet->len, BUS_BLOCK);
            g_byte_array_free(packet, true);
            if (pos >= len) {
                break;
            }
        }
        return;
    }
    if (wlan_covers(addr, len, REG_IRQ_STATUS)) {
        wlan_put32(s, REG_IRQ_STATUS, s->pending);
    }
    if (wlan_covers(addr, len, REG_IRQ_CLEAR)) {
        wlan_put32(s, REG_IRQ_CLEAR, s->pending);
        s->pending = 0;
        wlan_update(s);
    }
    if (wlan_covers(addr, len, MEM_STATUS)) {
        wlan_put32(s, MEM_STATUS + STATUS_TIME,
                   qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
    }
    wlan_get(s, addr, buf, len);
}

/*
 * The running firmware puts its versions into the command box. Since it does
 * not run here they are looked for in the image that the driver loads: the two
 * texts that begin with "Rev " and a digit. No table leads to them.
 */
static void wlan_find_version(Sync3WlanState *s, const uint8_t *buf,
                              uint32_t len)
{
    for (uint32_t i = 0; s->versions < 2 && i + 24 < len; i++) {
        if (!memcmp(buf + i, "Rev ", 4) && g_ascii_isdigit(buf[i + 4])) {
            pstrcpy(s->version[s->versions++], sizeof(s->version[0]),
                    (const char *)buf + i);
        }
    }
}

static void wlan_bus_write(Sync3WlanState *s, uint32_t addr, const uint8_t *buf,
                           uint32_t len)
{
    /* the driver writes whole words; of a part the rest does nothing */
    unsigned part = MIN(len, 4);
    uint8_t word[4] = { 0 };
    uint32_t value;

    memcpy(word, buf, part);
    value = ldl_le_p(word);
    if (addr == REG_DATA) {
        wlan_transmit(s, buf, len);
        return;
    }
    if (!s->running) {
        wlan_find_version(s, buf, len);
    }
    wlan_put(s, addr, buf, len);
    switch (addr) {
    case REG_IRQ_MASK:
        s->mask = deposit32(s->mask, 0, part * 8, value);
        wlan_update(s);
        break;
    case REG_IRQ_ACK:
        s->pending &= ~value;
        wlan_update(s);
        break;
    case REG_IRQ_POLARITY:
        wlan_update(s);
        break;
    case REG_ECPU_CONTROL:
        if ((value & 1) && !s->running) {
            wlan_start(s);
        }
        break;
    case REG_TRIGGER:
        if (!s->running) {
            break;
        }
        if (value & TRIGGER_EVENT_ACK) {
            s->event_busy = false;
            wlan_send_events(s);
        }
        if (value & TRIGGER_COMMAND) {
            wlan_command(s);
        }
        break;
    }
}

/* ---- SDIO ---- */

static void wlan_window_access(Sync3WlanState *s, uint32_t addr, uint8_t *buf,
                               uint32_t len, bool write)
{
    uint32_t base = 0;

    if (addr >= WINDOW_REGS) {
        for (uint32_t i = 0; i + 4 <= len; i += 4) {
            uint32_t reg = (addr + i - WINDOW_REGS) / 4;
            uint32_t *field = reg & 1 ? &s->window[reg / 2 % WINDOWS].start
                                      : &s->window[reg / 2 % WINDOWS].size;

            if (write) {
                *field = ldl_le_p(buf + i);
            } else {
                stl_le_p(buf + i, *field);
            }
        }
        return;
    }
    /* The windows follow each other; an access may cross into the next. */
    for (int i = 0; i < WINDOWS && len; base += s->window[i++].size) {
        uint32_t offset = addr - base, n;

        if (offset >= s->window[i].size) {
            continue;
        }
        n = MIN(len, s->window[i].size - offset);
        if (write) {
            wlan_bus_write(s, s->window[i].start + offset, buf, n);
        } else {
            wlan_bus_read(s, s->window[i].start + offset, buf, n);
        }
        addr += n;
        buf += n;
        len -= n;
    }
    if (len) {
        qemu_log_mask(LOG_UNIMP, "wlan: access of %d bytes at 0x%x is outside "
                      "of the windows\n", len, addr);
        if (!write) {
            memset(buf, 0, len);
        }
    }
}

/* The driver lets the chip sleep between its accesses. */
static void wlan_sleep_access(Sync3WlanState *s, uint8_t *buf, bool write)
{
    if (!write) {
        buf[0] = s->asleep ? 0 : 3;
        return;
    }
    if ((buf[0] & 1) && s->asleep) {
        wlan_raise(s, IRQ_AWAKE);
    }
    s->asleep = !(buf[0] & 1);
}

static void wlan_access(Sync3WlanState *s, int fn, uint32_t addr, uint8_t *buf,
                        uint32_t len, bool write)
{
    if (fn == FN_WLAN) {
        wlan_window_access(s, addr, buf, len, write);
        return;
    }
    if (!fn && addr == ELP_CTRL) {
        wlan_sleep_access(s, buf, write);
        return;
    }
    for (uint32_t i = 0; i < len; i++, addr++) {
        if (fn || addr >= sizeof(s->cccr)) {
            qemu_log_mask(LOG_UNIMP, "wlan: function %d, 0x%x is not known\n",
                          fn, addr);
            buf[i] = write ? buf[i] : 0;
        } else if (write) {
            s->cccr[addr] = buf[i];
            s->cccr[CCCR_IO_READY] = s->cccr[CCCR_IO_ENABLE];
        } else {
            buf[i] = s->cccr[addr];
        }
    }
}

static size_t wlan_sdio_command(void *opaque, uint8_t cmd, uint32_t arg,
                                uint8_t *response)
{
    Sync3WlanState *s = opaque;
    int fn = (arg >> 28) & 7;
    uint8_t byte = arg;

    if (!s->powered) {
        return 0;
    }
    switch (cmd) {
    case 0:
        return 0;
    case 5:                                 /* ready, two functions */
        stl_be_p(response, 0xa0ffff00);
        return 4;
    case 3:
        stl_be_p(response, 0x00010000);
        return 4;
    case 7:
        stl_be_p(response, 0);
        return 4;
    case 52:
        wlan_access(s, fn, (arg >> 9) & 0x1ffff, &byte, 1, arg >> 31);
        stl_be_p(response, R5_STATE_CMD | byte);
        return 4;
    case 53:
        s->transfer_reg = arg;
        s->length = arg & 0x1ff ?: 512;
        s->pos = 0;
        if (arg & (1u << 27)) {
            s->length = (arg & 0x1ff) *
                        lduw_le_p(s->cccr + FBR_BLOCK_SIZE(fn & 3));
        }
        if (!s->length || s->length > TRANSFER_MAX) {
            stl_be_p(response, R5_STATE_CMD | R5_OUT_OF_RANGE);
            s->length = 0;
            return 4;
        }
        if (!(arg >> 31)) {
            wlan_access(s, fn, (arg >> 9) & 0x1ffff, s->data, s->length, false);
        }
        stl_be_p(response, R5_STATE_CMD);
        return 4;
    }
    qemu_log_mask(LOG_UNIMP, "wlan: SDIO command %d is not known\n", cmd);
    return 0;
}

/* The controller moves whole words, also for a length that is not one. */
static void wlan_sdio_read(void *opaque, uint8_t *buf, size_t len)
{
    Sync3WlanState *s = opaque;
    size_t n = MIN(len, s->length - s->pos);

    memcpy(buf, s->data + s->pos, n);
    memset(buf + n, 0, len - n);
    s->pos += n;
}

static void wlan_sdio_write(void *opaque, const uint8_t *buf, size_t len)
{
    Sync3WlanState *s = opaque;
    size_t n = MIN(len, s->length - s->pos);

    memcpy(s->data + s->pos, buf, n);
    s->pos += n;
    if (n && s->pos == s->length) {
        wlan_access(s, (s->transfer_reg >> 28) & 7,
                    (s->transfer_reg >> 9) & 0x1ffff, s->data, s->length, true);
    }
}

static const Omap5SdioOps wlan_sdio_ops = {
    .command = wlan_sdio_command,
    .read = wlan_sdio_read,
    .write = wlan_sdio_write,
};

void sync3_wlan_attach(DeviceState *dev, DeviceState *mmchs)
{
    omap5_mmchs_set_sdio(mmchs, &wlan_sdio_ops, SYNC3_WLAN(dev));
}

/* ---- device ---- */

static void wlan_clear(Sync3WlanState *s)
{
    uint8_t mac[6];

    g_hash_table_remove_all(s->memory);
    g_queue_clear_full(s->rx, (GDestroyNotify)g_byte_array_unref);
    timer_del(s->scan);
    memset(s->cccr, 0, sizeof(s->cccr));
    memset(s->window, 0, sizeof(s->window));
    memset(s->version, 0, sizeof(s->version));
    memset(s->event_data, 0, sizeof(s->event_data));
    s->running = s->asleep = s->event_busy = false;
    s->pending = s->events = s->tx_released = 0;
    s->mask = s->event_mask = 0xffffffff;
    s->length = s->pos = 0;
    s->rx_count = s->tx_index = 0;
    s->event_box = s->versions = 0;
    s->authenticated = s->associated = s->known = false;
    s->link = s->sequence = 0;

    /* all that wlan_byte() is used for */
    wlan_page(s, MEM_STATUS, true);
    wlan_put32(s, REG_CHIP_ID, CHIP_ID_185X_PG20);
    wlan_put32(s, REG_PLATFORM, PLATFORM_185X);
    wlan_put32(s, REG_CLOCK_DETECT, CLOCK_26_MHZ << 16);
    wlan_own_address(mac);
    wlan_put(s, REG_MAC, mac, 6);
}

/* The CPLD switches the WLAN half on and off. */
static void wlan_set_power(void *opaque, int n, int level)
{
    Sync3WlanState *s = opaque;

    if (s->powered != !!level) {
        s->powered = level;
        qemu_log_mask(LOG_UNIMP, "wlan: %s\n", level ? "on" : "off");
        wlan_clear(s);
        wlan_update(s);
    }
}

static void wlan_reset(DeviceState *dev)
{
    Sync3WlanState *s = SYNC3_WLAN(dev);

    wlan_clear(s);
    wlan_update(s);
}

static void wlan_init(Object *obj)
{
    Sync3WlanState *s = SYNC3_WLAN(obj);

    s->memory = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    s->rx = g_queue_new();
    s->data = g_malloc0(TRANSFER_MAX);
    s->scan = timer_new_ms(QEMU_CLOCK_VIRTUAL, wlan_scan_done, s);
    qdev_init_gpio_in_named(DEVICE(obj), wlan_set_power, "power", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->irq, "irq", 1);
}

static void wlan_finalize(Object *obj)
{
    Sync3WlanState *s = SYNC3_WLAN(obj);

    timer_free(s->scan);
    g_queue_free_full(s->rx, (GDestroyNotify)g_byte_array_unref);
    g_hash_table_destroy(s->memory);
    g_free(s->data);
}

/* The chip's memory is not saved: refuse a snapshot. */
static const VMStateDescription wlan_vmstate = {
    .name = TYPE_SYNC3_WLAN,
    .unmigratable = 1,
};

static void wlan_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), wlan_reset);
    DEVICE_CLASS(klass)->vmsd = &wlan_vmstate;
}

static const TypeInfo sync3_wlan_types[] = {
    {
        .name = TYPE_SYNC3_WLAN,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(Sync3WlanState),
        .instance_init = wlan_init,
        .instance_finalize = wlan_finalize,
        .class_init = wlan_class_init,
    },
};

DEFINE_TYPES(sync3_wlan_types)
