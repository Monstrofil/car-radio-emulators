/*
 * The USB OTG controller of the OMAP3730: a dual role core by Mentor ("MUSB") with its DMA engine, TI's wrapper
 * and the ULPI PHY behind it.
 *
 * As a host it has one USB port, for QEMU's devices. As a device it talks to a program outside QEMU, which plays the
 * USB host over a character device; the messages are described in HARDWARE.md.
 *
 * Facts from TI's public manuals: SPRUGN4 (DM37x, chapter 22.1: addresses, sizes, wrapper), SPRUH77 (OMAP-L138,
 * chapter 35: the same core, registers and behaviour in both roles), and from the public Linux driver
 * drivers/usb/musb (names and offsets of the DMA registers, versions, the core's behaviour at a role change). No code
 * is taken from it.
 *
 * Not modelled: isochronous endpoints, the test modes other than FORCE_HOST and FIFO_ACCESS, split transactions as
 * such, and wrong data toggles, which QEMU's USB devices do not know.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/iov.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "chardev/char-fe.h"
#include "exec/address-spaces.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/usb.h"
#include "hw/usb/desc.h"
#include "chr_queue.h"
#include "omap3.h"

#define EPS         16
#define CHANNELS    8
#define FIFO_RAM    (16 * KiB)
#define SLOT_MAX    4096            /* the largest size that TXFIFOSZ and RXFIFOSZ can name */
#define HWVERS      0x0720          /* 1.800, as public start messages of Linux on the DM3730 say */

enum {
    POWER_ISOUPDATE = 0x80, POWER_SOFTCONN = 0x40, POWER_HSENAB = 0x20, POWER_HSMODE = 0x10,
    POWER_RESET = 0x08, POWER_RESUME = 0x04, POWER_SUSPENDM = 0x02,

    INT_SUSPEND = 0x01, INT_RESUME = 0x02, INT_RESET = 0x04, INT_SOF = 0x08,
    INT_CONN = 0x10, INT_DISCON = 0x20, INT_SESSREQ = 0x40, INT_VBUSERR = 0x80,

    DEVCTL_BDEVICE = 0x80, DEVCTL_FSDEV = 0x40, DEVCTL_LSDEV = 0x20, DEVCTL_VBUS = 0x18,
    DEVCTL_HOSTMODE = 0x04, DEVCTL_HOSTREQ = 0x02, DEVCTL_SESSION = 0x01,

    TEST_FORCE_HOST = 0x80, TEST_FIFO_ACCESS = 0x40, TEST_FORCE_FS = 0x20, TEST_FORCE_HS = 0x10,

    CSR0_RXPKTRDY = 0x01, CSR0_TXPKTRDY = 0x02, CSR0_FLUSH = 0x100,
    CSR0P_SENTSTALL = 0x04, CSR0P_DATAEND = 0x08, CSR0P_SETUPEND = 0x10, CSR0P_SENDSTALL = 0x20,
    CSR0P_SERV_RXPKTRDY = 0x40, CSR0P_SERV_SETUPEND = 0x80,
    CSR0H_RXSTALL = 0x04, CSR0H_SETUPPKT = 0x08, CSR0H_ERROR = 0x10, CSR0H_REQPKT = 0x20,
    CSR0H_STATUSPKT = 0x40, CSR0H_NAKTIMEOUT = 0x80, CSR0H_TOGGLE = 0x200, CSR0H_TOGGLE_WR = 0x400,
    CSR0H_DISPING = 0x800,

    TX_TXPKTRDY = 0x01, TX_NOTEMPTY = 0x02, TX_ERROR = 0x04 /* device: UNDERRUN */, TX_FLUSH = 0x08,
    TX_SENDSTALL = 0x10, TX_STALLED = 0x20 /* host: RXSTALL, device: SENTSTALL */, TX_CLRTOG = 0x40,
    TX_NAKTIMEOUT = 0x80, TX_TOGGLE = 0x100, TX_TOGGLE_WR = 0x200, TX_DMAMODE = 0x400,
    TX_DMAENAB = 0x1000, TX_AUTOSET = 0x8000,

    RX_RXPKTRDY = 0x01, RX_FULL = 0x02, RX_ERROR = 0x04 /* device: OVERRUN */, RX_NAKTIMEOUT = 0x08,
    RX_FLUSH = 0x10, RX_REQPKT = 0x20 /* device: SENDSTALL */, RX_STALLED = 0x40, RX_CLRTOG = 0x80,
    RX_TOGGLE = 0x200, RX_TOGGLE_WR = 0x400, RX_DMAMODE = 0x800, RX_DMAENAB = 0x2000,
    RX_AUTOREQ = 0x4000, RX_AUTOCLEAR = 0x8000,

    DMA_ENABLE = 0x01, DMA_TX = 0x02, DMA_MODE1 = 0x04, DMA_IRQ = 0x08, DMA_ERROR = 0x100,

    /* the PHY's registers, ULPI 1.1 */
    ULPI_FUNC = 0x04, ULPI_IFACE = 0x07, ULPI_OTG = 0x0a, ULPI_RISE = 0x0d, ULPI_FALL = 0x10, ULPI_STATUS = 0x13,
    ULPI_LATCH = 0x14, ULPI_LAST_ALIAS = 0x12,
    ULPI_ID_PULLUP = 0x01, ULPI_DRV_VBUS = 0x60,
};

/* What of a write is kept, and which flags are cleared by a 0 */
#define TX_KEEP   (0xfc00 | TX_SENDSTALL)
#define RX_KEEP   (0xf800 | RX_REQPKT)

typedef enum { ID_LOW, ID_HIGH, ID_OPEN } IdPin;
static const char * const id_names[] = { "low", "high", "open" };

/* The state of a control transfer in the device role */
enum { EP0_IDLE, EP0_NODATA, EP0_OUT, EP0_IN, EP0_STATUS_OUT };

/* messages of the program outside; bit 4 set: the same with the roles exchanged */
enum {
    W_ATTACH = 1, W_DETACH, W_RESET, W_SETUP, W_OUT, W_IN, W_CANCEL, W_SUSPEND, W_RESUME,
    W_PULLUP = 0x81, W_WAKE = 0x85, W_ANSWER = 0x7e,    /* 0x82 to a SETUP, and so on */
    W_SWAPPED = 0x10,
};
enum { A_OK, A_STALL, A_GONE, A_CANCELLED, A_OVERFLOW };
#define WIRE_MAX        65536       /* length of a message as it stands in its first word */
#define WIRE_REQUESTS   256

typedef struct WireReq {
    uint8_t kind, ep;
    uint16_t tag;
    bool started;
    uint32_t want, done;
    GByteArray *data;
} WireReq;

typedef struct MusbFifo {
    uint8_t size;               /* TXFIFOSZ, RXFIFOSZ */
    uint16_t add;
    uint8_t head, count;        /* packets in it */
    uint16_t pos;               /* of the CPU or the DMA engine in the packet that it writes or reads */
    uint16_t len[2];
} MusbFifo;

typedef struct MusbEp {
    uint16_t txmaxp, txcsr, rxmaxp, rxcsr;      /* endpoint 0: txcsr is CSR0 */
    uint8_t txtype, txinterval, rxtype, rxinterval;
    uint8_t txaddr[4], rxaddr[4];               /* function, -, hub, hub port */
    MusbFifo tx, rx;
} MusbEp;

typedef struct MusbDma {
    uint16_t cntl;
    uint32_t addr, count;
} MusbDma;

/* A packet of the host role that QEMU's device has not finished, and the waiting after a NAK */
typedef struct MusbPacket {
    USBPacket p;
    bool busy;
    int64_t nak_since, next;
    uint8_t data[SLOT_MAX];
} MusbPacket;

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Musb, OMAP3_MUSB)
struct Omap3Musb {
    SysBusDevice parent_obj;
    MemoryRegion mmio, *memory;
    AddressSpace as;
    qemu_irq irq, dma_irq;
    USBBus bus;
    USBPort port;
    MusbPacket packet[2 * EPS];     /* [EPS..]: receive */
    QEMUTimer *bus_timer, *link_timer, *sof_timer;

    uint8_t faddr, power, intrusb, intrusbe, index, testmode, devctl, ulpi[16];
    uint16_t intrtx, intrrx, intrtxe, intrrxe, frame_seen;
    uint32_t sysconfig, interfsel, simenable, forcestdby, bigendian;
    uint8_t phy[64];
    MusbEp ep[EPS];
    uint8_t dma_intr;
    MusbDma dma[CHANNELS];
    uint8_t ram[FIFO_RAM];

    /* the core's own state */
    bool connected;             /* host: a device is on the bus */
    bool a_device;              /* the ID was low when the session began */
    bool handed_over;           /* an A device that is not the host any more */
    bool suspended;             /* device: by the host */
    bool vbus_seen;             /* VBUS from outside has begun a session; only a new one begins another */
    uint8_t ep0_phase;
    bool ep0_dataend, ep0_sendstall;
    uint8_t ep0_mps;            /* as the host outside learnt it from the descriptor */
    uint8_t host_addr;          /* and the address that it gave */
    int64_t addr_since;

    /* the cable */
    uint8_t id_pin;
    CharBackend chr;
    ChrQueue out;
    QEMUBH *drop_bh;
    GByteArray *in;
    GQueue req[2 * EPS];        /* [0] SETUP, [n] OUT, [EPS + n] IN */
    unsigned requests;
    bool attached, offer_high;
    int8_t told;                /* what the program knows of the pull-up: -1 off, else the speed */
    bool port_busy;             /* reset of the port: its detach and attach are no news */
    USBDevice *phone;           /* the program as a device, see the end */
};

static void kick(Omap3Musb *s);
static void link_update(Omap3Musb *s);
static void wire_input(Omap3Musb *s, uint8_t kind, uint8_t ep, uint16_t tag, const uint8_t *d, uint32_t len);

static int64_t now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static bool host_mode(Omap3Musb *s)
{
    return s->devctl & DEVCTL_HOSTMODE;
}

static bool session(Omap3Musb *s)
{
    return s->devctl & DEVCTL_SESSION;
}

/* ---- interrupts ---- */

static void irq_update(Omap3Musb *s)
{
    qemu_set_irq(s->irq, (s->intrtx & s->intrtxe) || (s->intrrx & s->intrrxe) || (s->intrusb & s->intrusbe));
    qemu_set_irq(s->dma_irq, s->dma_intr != 0);
}

static void raise_usb(Omap3Musb *s, uint8_t bits)
{
    s->intrusb |= bits;
    irq_update(s);
}

static void raise_tx(Omap3Musb *s, int n)
{
    s->intrtx |= 1 << n;
    irq_update(s);
}

static void raise_rx(Omap3Musb *s, int n)
{
    s->intrrx |= 1 << n;
    irq_update(s);
}

/* ---- FIFOs ---- */

static unsigned fifo_slots(int n, const MusbFifo *f)
{
    return n && (f->size & 0x10) ? 2 : 1;
}

static unsigned fifo_cap(int n, const MusbFifo *f)
{
    return n ? MIN(8u << (f->size & 15), SLOT_MAX) : 64;
}

static void fifo_flush(MusbFifo *f)
{
    f->head = f->count = 0;
    f->pos = f->len[0] = f->len[1] = 0;
}

static void fifo_copy(Omap3Musb *s, int n, const MusbFifo *f, unsigned slot, unsigned at, uint8_t *data, unsigned len,
                      bool to_ram)
{
    unsigned base = n ? (f->add & 0x1fff) * 8 + slot * fifo_cap(n, f) : 0;

    while (len) {
        unsigned a = (base + at) % FIFO_RAM, k = MIN(len, FIFO_RAM - a);

        if (to_ram) {
            memcpy(s->ram + a, data, k);
        } else {
            memcpy(data, s->ram + a, k);
        }
        at += k;
        data += k;
        len -= k;
    }
}

/* What the CPU or the DMA engine puts behind what is there already; the rest does not fit */
static unsigned tx_load(Omap3Musb *s, int n, uint8_t *data, unsigned len)
{
    MusbFifo *f = &s->ep[n].tx;

    if (f->count >= fifo_slots(n, f)) {
        return 0;
    }
    len = MIN(len, fifo_cap(n, f) - f->pos);
    fifo_copy(s, n, f, (f->head + f->count) & 1, f->pos, data, len, true);
    f->pos += len;
    return len;
}

/* TXPKTRDY */
static void tx_commit(Omap3Musb *s, int n)
{
    MusbFifo *f = &s->ep[n].tx;

    if (f->count >= fifo_slots(n, f)) {
        return;
    }
    f->len[(f->head + f->count) & 1] = f->pos;
    f->pos = 0;
    f->count++;
    if (f->count < fifo_slots(n, f) && !(s->ep[n].txcsr & TX_DMAMODE)) {
        raise_tx(s, n);         /* the bit clears itself at once: there is room for a second one */
    }
    kick(s);
}

static void tx_drop(MusbFifo *f)
{
    if (f->count) {
        f->head ^= 1;
        f->count--;
    }
}

static unsigned rx_unload(Omap3Musb *s, int n, uint8_t *data, unsigned len)
{
    MusbFifo *f = &s->ep[n].rx;

    if (!f->count) {
        return 0;
    }
    len = MIN(len, f->len[f->head] - f->pos);
    fifo_copy(s, n, f, f->head, f->pos, data, len, false);
    f->pos += len;
    return len;
}

/* The bytes that one TXPKTRDY or RXPKTRDY stands for: with a multiplier the core splits and joins packets itself */
static unsigned block_size(int n, const MusbFifo *f, uint16_t maxp)
{
    return MIN((maxp & 0x7ff) * ((maxp >> 11) + 1), fifo_cap(n, f));
}

/* RXPKTRDY is cleared */
static void rx_drop(Omap3Musb *s, int n)
{
    MusbEp *e = &s->ep[n];
    MusbFifo *f = &e->rx;
    bool full;

    if (!f->count) {
        return;
    }
    full = f->len[f->head] == block_size(n, f, e->rxmaxp);
    f->head ^= 1;
    f->count--;
    f->pos = 0;
    if (n && host_mode(s) && (e->rxcsr & RX_AUTOREQ) && full) {
        e->rxcsr |= RX_REQPKT;
    }
    kick(s);
}

/* ---- DMA engine ---- */

/*
 * A channel in mode 1 waits for the endpoint's request, which DMAENAB lets out. One in mode 0 moves its one packet
 * without: the radio's own driver starts it from the endpoint's interrupt and leaves DMAENAB at 0.
 */
static MusbDma *dma_channel(Omap3Musb *s, int n, bool tx)
{
    bool request = tx ? s->ep[n].txcsr & TX_DMAENAB : s->ep[n].rxcsr & RX_DMAENAB;

    for (int i = 0; i < CHANNELS; i++) {
        uint16_t c = s->dma[i].cntl;

        if ((c & DMA_ENABLE) && !(c & DMA_TX) == !tx && ((c >> 4) & 15) == n && (request || !(c & DMA_MODE1))) {
            return &s->dma[i];
        }
    }
    return NULL;
}

static bool dma_copy(Omap3Musb *s, MusbDma *c, uint8_t *data, unsigned len, bool to_memory)
{
    MemTxResult r = address_space_rw(&s->as, c->addr, MEMTXATTRS_UNSPECIFIED, data, len, to_memory);

    if (r != MEMTX_OK) {
        c->cntl |= DMA_ERROR;
        return false;
    }
    c->addr += len;
    c->count -= len;
    return true;
}

static void dma_done(Omap3Musb *s, MusbDma *c)
{
    c->cntl &= ~DMA_ENABLE;
    if (c->cntl & DMA_IRQ) {
        s->dma_intr |= 1 << (c - s->dma);
        irq_update(s);
    }
}

static void dma_tx(Omap3Musb *s, int n)
{
    MusbEp *e = &s->ep[n];
    MusbFifo *f = &e->tx;
    uint8_t data[SLOT_MAX];
    MusbDma *c;

    while (n && f->count < fifo_slots(n, f) && (c = dma_channel(s, n, true))) {
        unsigned block = block_size(n, f, e->txmaxp);
        unsigned len = MIN(c->count, block - MIN(block, f->pos));

        if (len) {
            if (!dma_copy(s, c, data, len, false)) {
                dma_done(s, c);
                return;
            }
            tx_load(s, n, data, len);
        } else if (c->count) {
            return;             /* a full packet that nobody sends off */
        }
        if (block && f->pos == block && (e->txcsr & TX_AUTOSET)) {
            tx_commit(s, n);
        }
        if (!c->count || !(c->cntl & DMA_MODE1)) {
            dma_done(s, c);
            return;
        }
    }
}

static void dma_rx(Omap3Musb *s, int n)
{
    MusbEp *e = &s->ep[n];
    MusbFifo *f = &e->rx;
    uint8_t data[SLOT_MAX];
    MusbDma *c;

    while (n && f->count && (c = dma_channel(s, n, false))) {
        bool full = f->len[f->head] == block_size(n, f, e->rxmaxp);
        unsigned at = f->pos, len;

        if ((c->cntl & DMA_MODE1) && (e->rxcsr & RX_DMAMODE) && !full) {
            return;             /* a short packet is for the CPU */
        }
        len = rx_unload(s, n, data, MIN(c->count, SLOT_MAX));
        if (!len && c->count && f->len[f->head]) {
            return;             /* unloaded already; the CPU has to clear RXPKTRDY */
        }
        if (len && !dma_copy(s, c, data, len, true)) {
            f->pos = at;
            dma_done(s, c);
            return;
        }
        if (f->pos == f->len[f->head] && full && (e->rxcsr & RX_AUTOCLEAR)) {
            rx_drop(s, n);
        }
        if (!c->count || !(c->cntl & DMA_MODE1)) {
            dma_done(s, c);
            return;
        }
        if (!len) {
            return;
        }
    }
}

/* ---- the bus's events for an endpoint ---- */

/* A packet has left the FIFO */
static void tx_sent(Omap3Musb *s, int n)
{
    MusbEp *e = &s->ep[n];

    tx_drop(&e->tx);
    if (!n || (e->txcsr & (TX_DMAENAB | TX_DMAMODE)) != (TX_DMAENAB | TX_DMAMODE)) {
        raise_tx(s, n);
    }
    dma_tx(s, n);
}

/* The CPU has to look at the packet that is first now. Memory is up to date before the interrupt comes. */
static void rx_ready(Omap3Musb *s, int n)
{
    MusbEp *e = &s->ep[n];
    MusbFifo *f = &e->rx;

    while (f->count) {
        bool silent = (e->rxcsr & (RX_DMAENAB | RX_DMAMODE)) == (RX_DMAENAB | RX_DMAMODE) &&
                      f->len[f->head] == block_size(n, f, e->rxmaxp);
        unsigned before = f->count;

        dma_rx(s, n);
        if (!silent) {
            raise_rx(s, n);
        }
        if (f->count == before) {
            return;
        }
    }
}

static void rx_arrived(Omap3Musb *s, int n, uint8_t *data, unsigned len)
{
    MusbFifo *f = &s->ep[n].rx;
    unsigned slot = (f->head + f->count) & 1;

    if (f->count >= fifo_slots(n, f)) {
        return;                 /* the software filled it itself (TESTMODE) */
    }
    len = MIN(len, fifo_cap(n, f));
    fifo_copy(s, n, f, slot, 0, data, len, true);
    f->len[slot] = len;
    f->count++;
    if (!n) {
        f->pos = 0;
        raise_tx(s, 0);
    } else if (f->count == 1) {
        f->pos = 0;
        rx_ready(s, n);
    }
}

/* ---- host role ---- */

static void packet_cancel(MusbPacket *x)
{
    if (x->busy) {
        x->busy = false;
        usb_cancel_packet(&x->p);
    }
    x->nak_since = x->next = 0;
}

static void packets_cancel(Omap3Musb *s)
{
    for (int i = 0; i < 2 * EPS; i++) {
        packet_cancel(&s->packet[i]);
    }
}

/* The flags after which the core waits for the software */
static bool tx_halted(Omap3Musb *s, int n)
{
    return s->ep[n].txcsr & (n ? TX_ERROR | TX_STALLED | TX_NAKTIMEOUT
                               : CSR0H_RXSTALL | CSR0H_ERROR | CSR0H_NAKTIMEOUT);
}

/* Ends with an error or a NAK that lasted too long */
static void host_failed(Omap3Musb *s, int n, bool rx, bool stall)
{
    MusbEp *e = &s->ep[n];

    if (!n) {
        e->txcsr |= stall ? CSR0H_RXSTALL : CSR0H_ERROR;
        e->txcsr &= ~(CSR0H_REQPKT | CSR0H_SETUPPKT | CSR0H_STATUSPKT);
        fifo_flush(&e->tx);
        raise_tx(s, 0);
    } else if (rx) {
        e->rxcsr |= stall ? RX_STALLED : RX_ERROR;
        e->rxcsr &= ~RX_REQPKT;
        raise_rx(s, n);
    } else {
        e->txcsr |= stall ? TX_STALLED : TX_ERROR;
        fifo_flush(&e->tx);
        raise_tx(s, n);
    }
}

static void host_finished(Omap3Musb *s, MusbPacket *x)
{
    int i = x - s->packet, n = i % EPS;
    bool rx = i >= EPS;
    MusbEp *e = &s->ep[n];
    USBPacket *p = &x->p;

    x->nak_since = x->next = 0;
    if (p->status != USB_RET_SUCCESS) {
        host_failed(s, n, rx, p->status == USB_RET_STALL);
        return;
    }
    if (rx) {
        unsigned maxp = (n ? e->rxmaxp & 0x7ff : 0) ?: 64;
        unsigned len = MIN(p->actual_length, SLOT_MAX);
        bool odd = n && MAX(1, DIV_ROUND_UP(len, maxp)) & 1;

        if (!n) {
            e->txcsr &= ~(CSR0H_REQPKT | CSR0H_STATUSPKT);
            e->txcsr ^= CSR0H_TOGGLE;
        } else {
            e->rxcsr &= ~RX_REQPKT;
            e->rxcsr ^= odd ? RX_TOGGLE : 0;
        }
        rx_arrived(s, n, x->data, len);
        return;
    }
    if (!n) {
        e->txcsr = (e->txcsr & ~(CSR0H_SETUPPKT | CSR0H_STATUSPKT)) ^ CSR0H_TOGGLE;
    } else {
        unsigned maxp = (e->txmaxp & 0x7ff) ?: 1;

        e->txcsr ^= MAX(1, DIV_ROUND_UP(e->tx.len[e->tx.head], maxp)) & 1 ? TX_TOGGLE : 0;
    }
    tx_sent(s, n);
}

static void port_complete(USBPort *port, USBPacket *p)
{
    MusbPacket *x = container_of(p, MusbPacket, p);

    x->busy = false;
    if (p->status == USB_RET_REMOVE_FROM_QUEUE) {
        usb_cancel_packet(p);           /* one before it at the same endpoint of the device failed: once more */
    } else {
        host_finished(port->opaque, x);
    }
    kick(port->opaque);
}

/*
 * The device is pulled out while the core talks to it. A lost connection shows at the next start of a frame or microframe;
 * three tries without an answer are over before that, so whoever waits hears of an error first. An interrupt endpoint is not
 * tried again within that time.
 */
static void host_unanswered(Omap3Musb *s)
{
    if (!s->connected || (s->power & (POWER_RESET | POWER_SUSPENDM))) {
        return;
    }
    for (int n = 0; n < EPS; n++) {
        MusbEp *e = &s->ep[n];

        if (e->tx.count && !tx_halted(s, n) && (!n || (e->txtype & 0x30) != 0x30)) {
            host_failed(s, n, false, false);
        } else if (!n && (e->txcsr & CSR0H_REQPKT) && !tx_halted(s, 0)) {
            host_failed(s, 0, true, false);
        }
        if (n && (e->rxcsr & RX_REQPKT) && !(e->rxcsr & (RX_ERROR | RX_NAKTIMEOUT | RX_STALLED)) &&
            (e->rxtype & 0x30) != 0x30) {
            host_failed(s, n, true, false);
        }
    }
}

/* The time after which the core stops trying: 2^(m-1) frames, at high speed microframes. 0: never */
static int64_t nak_limit(Omap3Musb *s, uint8_t type, uint8_t interval)
{
    if ((type & 0x30) == 0x30 || interval < 2) {        /* interrupt endpoints: the time between two tries */
        return 0;
    }
    return (int64_t)(s->power & POWER_HSMODE ? SCALE_MS / 8 : SCALE_MS) << (MIN(interval, 16) - 1);
}

/* Bytes that went over the bus, or 0: nothing to do, or it waits. *next: when to look again after a NAK */
static unsigned host_try(Omap3Musb *s, int n, bool rx, int64_t *next)
{
    MusbEp *e = &s->ep[n];
    MusbPacket *x = &s->packet[n + (rx ? EPS : 0)];
    MusbFifo *f = rx ? &e->rx : &e->tx;
    uint8_t type = rx && n ? e->rxtype : e->txtype, interval = rx && n ? e->rxinterval : e->txinterval;
    int pid = rx ? USB_TOKEN_IN : !n && (e->txcsr & CSR0H_SETUPPKT) ? USB_TOKEN_SETUP : USB_TOKEN_OUT;
    int64_t t = now_ns(), limit;
    USBDevice *dev;
    USBEndpoint *ep;
    unsigned len;

    if (x->busy) {
        return 0;
    }
    if (rx) {
        if (!(n ? e->rxcsr & RX_REQPKT : e->txcsr & CSR0H_REQPKT) || f->count >= fifo_slots(n, f) ||
            (n ? e->rxcsr & (RX_ERROR | RX_NAKTIMEOUT | RX_STALLED) : tx_halted(s, 0))) {
            return 0;
        }
    } else if (!f->count || tx_halted(s, n)) {
        return 0;
    }
    if (x->next > t) {
        *next = MIN(*next, x->next);
        return 0;
    }
    dev = usb_find_device(&s->port, (rx && n ? e->rxaddr : e->txaddr)[0] & 0x7f);
    if (!dev) {
        host_failed(s, n, rx, false);           /* three tries without an answer */
        return 1;
    }
    ep = usb_ep_get(dev, pid, n ? type & 15 : 0);
    if (!rx) {
        len = f->len[f->head];
        fifo_copy(s, n, f, f->head, 0, x->data, len, false);
    } else if (n) {
        len = block_size(n, f, e->rxmaxp);
    } else {
        len = dev->device && dev->device->bMaxPacketSize0 ? MIN(dev->device->bMaxPacketSize0, 64) : 64;
    }
    usb_packet_setup(&x->p, pid, ep, 0, 0, false, true);
    qemu_iovec_reset(&x->p.iov);
    usb_packet_addbuf(&x->p, x->data, len);
    usb_handle_packet(dev, &x->p);
    if (x->p.status == USB_RET_ASYNC) {
        x->busy = true;
        return 0;
    }
    if (x->p.status == USB_RET_NAK) {
        limit = nak_limit(s, n ? type : 0, interval);
        if (!x->nak_since) {
            x->nak_since = t;
        } else if (limit && t - x->nak_since >= limit) {
            x->nak_since = 0;
            if (!n) {
                e->txcsr |= CSR0H_NAKTIMEOUT;
                raise_tx(s, 0);
            } else if (rx) {
                e->rxcsr |= RX_NAKTIMEOUT;
                raise_rx(s, n);
            } else {
                e->txcsr |= TX_NAKTIMEOUT;
                raise_tx(s, n);
            }
            return 0;
        }
        x->next = t + SCALE_MS;
        *next = MIN(*next, x->next);
        return 0;
    }
    len = MAX(x->p.actual_length, 1);
    host_finished(s, x);
    return len;
}

static unsigned host_round(Omap3Musb *s, int64_t *next)
{
    unsigned bytes = 0;

    if (!s->connected || (s->power & (POWER_RESET | POWER_SUSPENDM))) {
        return 0;
    }
    for (int n = 0; n < EPS; n++) {
        bytes += host_try(s, n, false, next);
        if (!s->connected) {            /* the device has left in the middle of it */
            break;
        }
        bytes += host_try(s, n, true, next);
        if (!s->connected) {
            break;
        }
    }
    return bytes;
}

/* ---- device role: the program outside is the host ---- */

static void wire_drop(Omap3Musb *s)
{
    qemu_bh_schedule(s->drop_bh);
}

static void wire_send(Omap3Musb *s, uint8_t kind, uint8_t ep, uint16_t tag, const void *data, size_t len)
{
    uint8_t h[8];

    if (!qemu_chr_fe_backend_open(&s->chr)) {
        return;
    }
    stl_le_p(h, 4 + len);
    h[4] = kind;
    h[5] = ep;
    stw_le_p(h + 6, tag);
    if (!chr_queue_send(&s->out, h, sizeof(h), data, len)) {
        wire_drop(s);                   /* it cannot follow any more */
    }
}

static void req_free(WireReq *r)
{
    g_byte_array_unref(r->data);
    g_free(r);
}

static GQueue *req_queue(Omap3Musb *s, uint8_t kind, uint8_t ep)
{
    return &s->req[kind == W_SETUP ? 0 : kind == W_OUT ? ep & 15 : EPS + (ep & 15)];
}

static void req_answer(Omap3Musb *s, WireReq *r, uint8_t status)
{
    g_autofree uint8_t *d = NULL;
    size_t len = 0;

    if (r->kind == W_IN) {
        len = MIN(r->data->len, r->want);
    } else if (r->kind == W_SETUP && (r->data->data[0] & 0x80)) {
        len = MIN(r->done, r->want);
    }
    if (status != A_OK && status != A_OVERFLOW) {
        len = 0;
    }
    d = g_malloc(1 + len);
    d[0] = status;
    if (len) {
        memcpy(d + 1, r->data->data + (r->kind == W_SETUP ? 8 : 0), len);
    }
    g_queue_remove(req_queue(s, r->kind, r->ep), r);
    s->requests--;
    wire_send(s, W_ANSWER + r->kind, r->ep, r->tag, d, 1 + len);
    req_free(r);
}

static void reqs_answer(Omap3Musb *s, uint8_t status)
{
    for (int i = 0; i < 2 * EPS; i++) {
        WireReq *r;

        while ((r = g_queue_peek_head(&s->req[i]))) {
            req_answer(s, r, status);
        }
    }
}

static void ep0_finish(Omap3Musb *s, WireReq *r, uint8_t status)
{
    const uint8_t *d = r->data->data;

    if (status == A_OK && d[0] == 0 && d[1] == 5) {     /* SET_ADDRESS */
        s->host_addr = d[2] & 0x7f;
        s->addr_since = 0;
    }
    if (status == A_OK && d[0] == 0x80 && d[1] == 6 && d[3] == 1 && r->done >= 8 &&
        (d[15] == 8 || d[15] == 16 || d[15] == 32 || d[15] == 64)) {
        s->ep0_mps = d[15];
    }
    s->ep0_phase = EP0_IDLE;
    s->ep0_dataend = s->ep0_sendstall = false;
    if (status == A_STALL) {
        s->ep[0].txcsr |= CSR0P_SENTSTALL;
        fifo_flush(&s->ep[0].tx);
    }
    raise_tx(s, 0);
    req_answer(s, r, status);
}

/* One transaction of a control transfer. 0: NAK */
static unsigned ep0_step(Omap3Musb *s, WireReq *r)
{
    MusbEp *e = &s->ep[0];
    uint8_t *d = r->data->data;
    unsigned length = lduw_le_p(d + 6), len;

    if (!r->started) {
        if (s->ep0_phase != EP0_IDLE) {
            e->txcsr |= CSR0P_SETUPEND;         /* the one before was given up */
        }
        fifo_flush(&e->tx);
        fifo_flush(&e->rx);
        s->ep0_dataend = s->ep0_sendstall = false;
        s->ep0_phase = !length ? EP0_NODATA : d[0] & 0x80 ? EP0_IN : EP0_OUT;
        r->started = true;
        r->want = length;
        rx_arrived(s, 0, d, 8);
        return 8;
    }
    if (e->rx.count) {
        return 0;
    }
    if (s->ep0_sendstall) {
        ep0_finish(s, r, A_STALL);
        return 1;
    }
    switch (s->ep0_phase) {
    case EP0_NODATA:
        if (!s->ep0_dataend && !e->tx.count) {
            return 0;
        }
        fifo_flush(&e->tx);
        break;
    case EP0_OUT:
        if (r->done < length) {
            if (s->ep0_dataend) {
                ep0_finish(s, r, A_STALL);      /* more than the software wants */
                return 1;
            }
            len = MIN(length - r->done, s->ep0_mps);
            rx_arrived(s, 0, d + 8 + r->done, len);
            r->done += len;
            return len;
        }
        if (!s->ep0_dataend) {
            e->txcsr |= CSR0P_SETUPEND;
        }
        break;
    case EP0_IN:
        if (!e->tx.count) {
            if (!s->ep0_dataend) {
                return 0;
            }
            ep0_finish(s, r, A_STALL);          /* the host asks for more than there is */
            return 1;
        }
        len = e->tx.len[e->tx.head];
        g_byte_array_set_size(r->data, 8 + r->done + len);
        fifo_copy(s, 0, &e->tx, e->tx.head, 0, r->data->data + 8 + r->done, len, false);
        r->done += len;
        if (len < s->ep0_mps || r->done >= length) {
            s->ep0_phase = EP0_STATUS_OUT;
        }
        tx_sent(s, 0);
        return MAX(len, 1);
    case EP0_STATUS_OUT:
        if (!s->ep0_dataend) {
            e->txcsr |= CSR0P_SETUPEND;
        }
        break;
    default:                                    /* after a reset of the controller */
        req_answer(s, r, A_GONE);
        return 0;
    }
    ep0_finish(s, r, r->done > length ? A_OVERFLOW : A_OK);
    return 1;
}

static unsigned device_out(Omap3Musb *s, int n, WireReq *r)
{
    MusbEp *e = &s->ep[n];
    unsigned block = block_size(n, &e->rx, e->rxmaxp), len;

    if (e->rxcsr & RX_REQPKT) {                 /* SENDSTALL */
        e->rxcsr |= RX_STALLED;
        raise_rx(s, n);
        req_answer(s, r, A_STALL);
        return 1;
    }
    if (!block || e->rx.count >= fifo_slots(n, &e->rx)) {
        return 0;
    }
    len = MIN(r->data->len - r->done, block);
    r->done += len;
    rx_arrived(s, n, r->data->data + r->done - len, len);
    if (r->done == r->data->len) {
        req_answer(s, r, A_OK);
    }
    return MAX(len, 1);
}

static unsigned device_in(Omap3Musb *s, int n, WireReq *r)
{
    MusbEp *e = &s->ep[n];
    unsigned maxp = e->txmaxp & 0x7ff, len, at = r->data->len;

    if (e->txcsr & TX_SENDSTALL) {
        e->txcsr |= TX_STALLED;
        raise_tx(s, n);
        req_answer(s, r, A_STALL);
        return 1;
    }
    if (!e->tx.count) {
        return 0;
    }
    len = e->tx.len[e->tx.head];
    g_byte_array_set_size(r->data, at + len);
    fifo_copy(s, n, &e->tx, e->tx.head, 0, r->data->data + at, len, false);
    tx_sent(s, n);
    if (at + len >= r->want || !len || !maxp || len % maxp) {
        req_answer(s, r, at + len > r->want ? A_OVERFLOW : A_OK);
    }
    return MAX(len, 1);
}

static unsigned device_round(Omap3Musb *s, int64_t *next)
{
    unsigned bytes = 0;
    WireReq *r;

    if (s->told < 0 || s->suspended || !s->requests) {
        return 0;
    }
    if ((s->faddr & 0x7f) != s->host_addr) {
        /* The host gives the device 2 ms after SET_ADDRESS (USB 2.0, 9.2.6.3), and then nobody answers */
        if (!s->addr_since) {
            s->addr_since = now_ns();
        }
        if (now_ns() - s->addr_since >= 5 * SCALE_MS) {
            qemu_log_mask(LOG_GUEST_ERROR, "omap3-musb: FADDR is %d, the host uses address %d\n", s->faddr,
                          s->host_addr);
            reqs_answer(s, A_GONE);
        } else {
            *next = s->addr_since + 5 * SCALE_MS;
        }
        return 0;
    }
    s->addr_since = 0;
    r = g_queue_peek_head(&s->req[0]);
    if (r) {
        bytes += ep0_step(s, r);
    }
    for (int n = 1; n < EPS; n++) {
        r = g_queue_peek_head(&s->req[n]);
        if (r) {
            bytes += device_out(s, n, r);
        }
        r = g_queue_peek_head(&s->req[EPS + n]);
        if (r) {
            bytes += device_in(s, n, r);
        }
    }
    return bytes;
}

/* ---- the bus's clock ---- */

static void kick(Omap3Musb *s)
{
    int64_t t = now_ns() + SCALE_US;

    if (!timer_pending(s->bus_timer) || timer_expire_time_ns(s->bus_timer) > t) {
        timer_mod(s->bus_timer, t);
    }
}

static void bus_run(void *opaque)
{
    Omap3Musb *s = opaque;
    int64_t next = INT64_MAX, t = now_ns();
    unsigned bytes = host_mode(s) ? host_round(s, &next) : device_round(s, &next);

    if (bytes) {
        /* 480 or 12 Mbit/s, and some 50 bytes for tokens, handshakes and gaps */
        next = MIN(next, t + (bytes + 50) * (s->power & POWER_HSMODE ? 17 : 667));
    }
    if (next != INT64_MAX && (!timer_pending(s->bus_timer) || timer_expire_time_ns(s->bus_timer) > next)) {
        timer_mod(s->bus_timer, next);
    }
}

static bool frames_run(Omap3Musb *s)
{
    return host_mode(s) ? s->connected && !(s->power & (POWER_RESET | POWER_SUSPENDM))
                        : s->told >= 0 && !s->suspended;
}

static uint16_t frame(Omap3Musb *s)
{
    if (frames_run(s)) {
        uint16_t f = (now_ns() / SCALE_MS) & 0x7ff;

        if (f != s->frame_seen) {
            s->frame_seen = f;
            s->intrusb |= INT_SOF;
        }
    }
    return s->frame_seen;
}

static void sof_update(Omap3Musb *s)
{
    if ((s->intrusbe & INT_SOF) && frames_run(s)) {
        if (!timer_pending(s->sof_timer)) {
            timer_mod(s->sof_timer, (now_ns() / SCALE_MS + 1) * SCALE_MS);
        }
    } else {
        timer_del(s->sof_timer);
    }
}

static void sof_tick(void *opaque)
{
    Omap3Musb *s = opaque;

    frame(s);
    irq_update(s);
    sof_update(s);
}

/* ---- the cable: ID, VBUS, session, pull-up ---- */

/* A hub is on the port: the program outside is behind it, and a hub passes no host on */
static bool behind_hub(Omap3Musb *s)
{
    return s->port.dev && object_dynamic_cast(OBJECT(s->port.dev), "usb-hub");
}

static bool vbus_outside(Omap3Musb *s)
{
    return s->attached && !behind_hub(s);
}

static bool vbus_own(Omap3Musb *s)
{
    return session(s) && s->a_device && (s->phy[ULPI_OTG] & ULPI_DRV_VBUS);
}

static bool id_is_low(Omap3Musb *s)
{
    return s->id_pin == ID_LOW || (s->id_pin == ID_OPEN && !(s->phy[ULPI_OTG] & ULPI_ID_PULLUP));
}

static uint8_t phy_status(Omap3Musb *s)
{
    bool on = vbus_outside(s) || vbus_own(s);

    return (on ? 0x06 : 0x08) | (id_is_low(s) ? 0 : 0x10);  /* VbusValid, SessValid; SessEnd; IdGnd is 0 at ground */
}

static void phy_update(Omap3Musb *s)
{
    uint8_t now = phy_status(s), old = s->phy[ULPI_STATUS];

    s->phy[ULPI_LATCH] |= (now & ~old & s->phy[ULPI_RISE]) | (~now & old & s->phy[ULPI_FALL]);
    s->phy[ULPI_STATUS] = now;
}

/* The device has gone, or the bus has */
static void host_disconnect(Omap3Musb *s, uint8_t interrupt)
{
    if (!s->connected) {
        return;
    }
    s->connected = false;
    packets_cancel(s);
    s->devctl &= ~(DEVCTL_FSDEV | DEVCTL_LSDEV);
    s->power &= ~POWER_HSMODE;
    if (interrupt) {
        raise_usb(s, interrupt);
    }
}

/* The pull-up at D+, which is all that the host outside sees of us */
static void pullup_update(Omap3Musb *s)
{
    bool on = !host_mode(s) && session(s) && vbus_outside(s) && (s->power & POWER_SOFTCONN) &&
              (!s->a_device || s->handed_over);
    int8_t now = !on ? -1 : s->power & POWER_HSMODE ? 1 :
                 s->told < 0 ? (s->power & POWER_HSENAB) && s->offer_high : s->told;

    if (now == s->told) {
        return;
    }
    if (now < 0) {
        s->power &= ~(POWER_HSMODE | POWER_SUSPENDM);
        s->suspended = false;
        s->host_addr = 0;
        s->ep0_phase = EP0_IDLE;
        s->ep0_mps = 64;
    }
    s->told = now;
    wire_send(s, W_PULLUP, 0, 0, (uint8_t[2]) { now >= 0, MAX(now, 0) }, 2);
    if (now < 0) {
        reqs_answer(s, A_GONE);
    }
}

static void session_end(Omap3Musb *s, uint8_t interrupt)
{
    host_disconnect(s, 0);
    if (s->a_device) {
        s->phy[ULPI_OTG] &= ~ULPI_DRV_VBUS;
    }
    s->devctl &= ~(DEVCTL_SESSION | DEVCTL_HOSTMODE | DEVCTL_HOSTREQ);
    s->handed_over = false;
    if (interrupt) {
        raise_usb(s, interrupt);
    }
}

static void session_begin(Omap3Musb *s)
{
    s->a_device = id_is_low(s) || (s->testmode & TEST_FORCE_HOST);
    s->handed_over = false;
    s->devctl = (s->devctl & ~DEVCTL_BDEVICE) | DEVCTL_SESSION | (s->a_device ? 0 : DEVCTL_BDEVICE);
    if (s->a_device) {
        s->phy[ULPI_OTG] |= ULPI_DRV_VBUS;
        timer_mod(s->link_timer, now_ns() + 2 * SCALE_MS);
    } else if (!vbus_outside(s)) {
        timer_mod(s->link_timer, now_ns() + 100 * SCALE_MS);    /* asks for VBUS (SRP), and nobody answers */
    }
}

/* Something about the ID, VBUS or the software's wishes has changed */
static void link_update(Omap3Musb *s)
{
    bool vbus;

    if (session(s) && s->a_device && !(s->phy[ULPI_OTG] & ULPI_DRV_VBUS)) {
        session_end(s, INT_VBUSERR);            /* the software took VBUS away with the PHY's register */
    }
    if (session(s) && !(s->testmode & TEST_FORCE_HOST) && s->a_device == !id_is_low(s)) {
        session_end(s, s->a_device ? 0 : INT_DISCON);
    }
    vbus = vbus_outside(s) && !id_is_low(s);
    if (vbus && !s->vbus_seen && !session(s)) {
        session_begin(s);
    }
    s->vbus_seen = vbus;
    phy_update(s);
    pullup_update(s);
    sof_update(s);
}

static void link_tick(void *opaque)
{
    Omap3Musb *s = opaque;

    if (!session(s)) {
        return;
    }
    if (!s->a_device) {
        if (!vbus_outside(s)) {
            session_end(s, 0);
        }
    } else if (!s->handed_over) {
        USBDevice *dev = s->port.dev;

        s->devctl |= DEVCTL_HOSTMODE;
        if (dev && dev->attached && !s->connected) {
            s->connected = true;
            s->devctl |= dev->speed == USB_SPEED_LOW ? DEVCTL_LSDEV : DEVCTL_FSDEV;
            raise_usb(s, INT_CONN);
        }
    }
    link_update(s);
}

static void port_attach(USBPort *port)
{
    Omap3Musb *s = port->opaque;

    if (s->port_busy) {
        return;
    }
    if (s->handed_over) {
        s->handed_over = false;                 /* it is a device again, and we are the host */
    }
    link_update(s);
    if (session(s) && s->a_device) {
        timer_mod(s->link_timer, now_ns() + 2 * SCALE_MS);
    }
}

static void port_detach(USBPort *port)
{
    Omap3Musb *s = port->opaque;

    if (s->port_busy) {
        return;
    }
    if (s->connected && (s->power & POWER_SUSPENDM)) {
        /*
         * The device leaves a suspended bus: it wants to be the host (HNP). The core turns to the device role although
         * its ID is low; the interrupt tells it.
         */
        host_disconnect(s, INT_DISCON);
        s->devctl &= ~DEVCTL_HOSTMODE;
        s->power &= ~POWER_SUSPENDM;
        s->handed_over = true;
    }
    host_unanswered(s);
    host_disconnect(s, INT_DISCON);
    link_update(s);
}

static void port_child_detach(USBPort *port, USBDevice *child)
{
    Omap3Musb *s = port->opaque;

    for (int i = 0; i < 2 * EPS; i++) {
        if (s->packet[i].busy && s->packet[i].p.ep->dev == child) {
            packet_cancel(&s->packet[i]);
            kick(s);
        }
    }
}

static void port_wakeup(USBPort *port)
{
    Omap3Musb *s = port->opaque;

    if (s->connected && (s->power & POWER_SUSPENDM)) {
        s->power = (s->power & ~POWER_SUSPENDM) | POWER_RESUME;
        raise_usb(s, INT_RESUME);
    }
}

static void bus_wakeup(USBBus *bus, USBEndpoint *ep, unsigned int stream)
{
    Omap3Musb *s = container_of(bus, Omap3Musb, bus);

    for (int i = 0; i < 2 * EPS; i++) {
        s->packet[i].next = 0;
    }
    kick(s);
}

static USBPortOps port_ops = {
    .attach = port_attach, .detach = port_detach, .child_detach = port_child_detach, .wakeup = port_wakeup,
    .complete = port_complete,
};
static USBBusOps bus_ops = { .wakeup_endpoint = bus_wakeup };

/* The software ends the reset of the bus */
static void host_reset_done(Omap3Musb *s)
{
    bool high = (s->power & POWER_HSENAB) && !(s->testmode & TEST_FORCE_FS);
    int mask = USB_SPEED_MASK_LOW | USB_SPEED_MASK_FULL | (high ? USB_SPEED_MASK_HIGH : 0);

    s->power &= ~POWER_HSMODE;
    if (!s->connected) {
        return;
    }
    packets_cancel(s);
    s->port_busy = true;
    s->port.speedmask = mask;
    usb_port_reset(&s->port);
    s->port_busy = false;
    if (s->port.dev->speed == USB_SPEED_HIGH) {
        s->power |= POWER_HSMODE;
    }
    kick(s);
}

/* ---- registers of the core ---- */

static void power_write(Omap3Musb *s, uint8_t v)
{
    uint8_t old = s->power;

    if (host_mode(s)) {
        s->power = (v & ~POWER_HSMODE) | (old & POWER_HSMODE);
        if ((old & POWER_RESET) && !(v & POWER_RESET)) {
            host_reset_done(s);
        }
        if (v & POWER_RESUME) {
            s->power &= ~POWER_SUSPENDM;
        }
        kick(s);
    } else {
        uint8_t ro = POWER_HSMODE | POWER_RESET | POWER_SUSPENDM;

        s->power = (v & ~ro) | (old & ro);
        if (s->suspended && (v & POWER_RESUME)) {
            s->power &= ~POWER_SUSPENDM;
        }
        if (s->suspended && (old & POWER_RESUME) && !(v & POWER_RESUME)) {
            wire_send(s, W_WAKE, 0, 0, NULL, 0);
        }
    }
    link_update(s);
}

static void devctl_write(Omap3Musb *s, uint8_t v)
{
    s->devctl = (s->devctl & ~DEVCTL_HOSTREQ) | (v & DEVCTL_HOSTREQ);
    if ((v & DEVCTL_SESSION) && !session(s)) {
        session_begin(s);
    } else if (!(v & DEVCTL_SESSION) && session(s)) {
        session_end(s, 0);
    }
    link_update(s);
}

static uint8_t devctl_read(Omap3Musb *s)
{
    return s->devctl | (vbus_outside(s) || vbus_own(s) ? DEVCTL_VBUS : 0);
}

static uint16_t csr0_read(Omap3Musb *s)
{
    MusbEp *e = &s->ep[0];

    return e->txcsr | (e->rx.count ? CSR0_RXPKTRDY : 0) | (e->tx.count ? CSR0_TXPKTRDY : 0);
}

static void csr0_write(Omap3Musb *s, uint16_t v, uint16_t mask)
{
    MusbEp *e = &s->ep[0];

    if (host_mode(s)) {
        uint16_t w0c = CSR0H_RXSTALL | CSR0H_ERROR | CSR0H_NAKTIMEOUT;
        uint16_t rw = CSR0H_SETUPPKT | CSR0H_REQPKT | CSR0H_STATUSPKT | CSR0H_DISPING;

        if ((v & mask) & CSR0H_TOGGLE_WR) {
            rw |= CSR0H_TOGGLE;
        }
        e->txcsr &= ~(w0c & mask & ~v);
        e->txcsr = (e->txcsr & ~(rw & mask)) | (v & rw & mask);
        if (!(e->txcsr & CSR0H_REQPKT)) {
            packet_cancel(&s->packet[EPS]);
        }
        if ((v & mask) & CSR0_FLUSH) {
            packet_cancel(&s->packet[0]);
            fifo_flush(&e->tx);
            fifo_flush(&e->rx);
        } else {
            /*
             * The radio's own driver asks for the next packet of a long answer by writing back what it read, RXPKTRDY
             * with it, and REQPKT. That one is empty then and makes room. No public text says so: it follows from
             * the driver, which has no other way for an answer of more than one packet.
             */
            bool next = (v & mask) & CSR0H_REQPKT && e->rx.count && e->rx.pos == e->rx.len[e->rx.head];

            if ((mask & CSR0_RXPKTRDY) && (!(v & CSR0_RXPKTRDY) || next)) {
                rx_drop(s, 0);
            }
            if ((v & mask) & CSR0_TXPKTRDY) {
                tx_commit(s, 0);
            }
        }
        kick(s);
        return;
    }
    v &= mask;
    if ((mask & CSR0P_SENTSTALL) && !(v & CSR0P_SENTSTALL)) {
        e->txcsr &= ~CSR0P_SENTSTALL;
    }
    if (v & CSR0P_SERV_SETUPEND) {
        e->txcsr &= ~CSR0P_SETUPEND;
    }
    if (v & CSR0_FLUSH) {
        fifo_flush(&e->tx);
        fifo_flush(&e->rx);
    }
    if (v & CSR0P_SENDSTALL) {
        s->ep0_sendstall = s->ep0_phase != EP0_IDLE;
    }
    if (v & CSR0P_DATAEND) {
        s->ep0_dataend = s->ep0_phase != EP0_IDLE;
    }
    if (v & CSR0_TXPKTRDY) {
        tx_commit(s, 0);
    }
    if (v & CSR0P_SERV_RXPKTRDY) {
        rx_drop(s, 0);
    }
    kick(s);
}

static uint16_t txcsr_read(Omap3Musb *s, int n)
{
    MusbEp *e = &s->ep[n];

    return e->txcsr | (e->tx.count >= fifo_slots(n, &e->tx) ? TX_TXPKTRDY : 0) |
           (e->tx.count || e->tx.pos ? TX_NOTEMPTY : 0);
}

static void txcsr_write(Omap3Musb *s, int n, uint16_t v, uint16_t mask)
{
    MusbEp *e = &s->ep[n];
    uint16_t w0c = TX_ERROR | TX_STALLED | (host_mode(s) ? TX_NAKTIMEOUT : 0), rw = TX_KEEP;

    if (host_mode(s)) {
        rw &= ~TX_SENDSTALL;
        if ((v & mask) & TX_TOGGLE_WR) {
            rw |= TX_TOGGLE;
        }
    }
    e->txcsr &= ~(w0c & mask & ~v);
    e->txcsr = (e->txcsr & ~(rw & mask)) | (v & rw & mask);
    v &= mask;
    if (v & TX_CLRTOG) {
        e->txcsr &= ~TX_TOGGLE;
    }
    if (v & TX_FLUSH) {
        packet_cancel(&s->packet[n]);
        if (e->tx.count) {
            tx_drop(&e->tx);
            raise_tx(s, n);
        }
        e->tx.pos = 0;
    } else if (v & TX_TXPKTRDY) {
        tx_commit(s, n);
    }
    dma_tx(s, n);
    kick(s);
}

static uint16_t rxcsr_read(Omap3Musb *s, int n)
{
    MusbEp *e = &s->ep[n];

    return e->rxcsr | (e->rx.count ? RX_RXPKTRDY : 0) | (e->rx.count >= fifo_slots(n, &e->rx) ? RX_FULL : 0);
}

static void rxcsr_write(Omap3Musb *s, int n, uint16_t v, uint16_t mask)
{
    MusbEp *e = &s->ep[n];
    uint16_t w0c = RX_ERROR | RX_STALLED | (host_mode(s) ? RX_NAKTIMEOUT : 0), rw = RX_KEEP;
    bool drop = (mask & RX_RXPKTRDY) && !(v & RX_RXPKTRDY);

    if (host_mode(s)) {
        rw &= ~RX_TOGGLE_WR;
        if ((v & mask) & RX_TOGGLE_WR) {
            rw |= RX_TOGGLE;
        }
    }
    e->rxcsr &= ~(w0c & mask & ~v);
    e->rxcsr = (e->rxcsr & ~(rw & mask)) | (v & rw & mask);
    v &= mask;
    if (v & RX_CLRTOG) {
        e->rxcsr &= ~RX_TOGGLE;
    }
    if (host_mode(s) && !(e->rxcsr & RX_REQPKT)) {
        packet_cancel(&s->packet[EPS + n]);
    }
    if (((v & RX_FLUSH) || drop) && e->rx.count) {
        rx_drop(s, n);
        rx_ready(s, n);                         /* the second packet of a double FIFO */
    } else {
        dma_rx(s, n);
    }
    kick(s);
}

/* Offsets 0 to 15 of an endpoint's registers, in halves of a word */
static uint16_t ep_read(Omap3Musb *s, int n, unsigned a)
{
    MusbEp *e = &s->ep[n];

    switch (a) {
    case 0x0: return n ? e->txmaxp : 0;
    case 0x2: return n ? txcsr_read(s, n) : csr0_read(s);
    case 0x4: return n ? e->rxmaxp : 0;
    case 0x6: return n ? rxcsr_read(s, n) : 0;
    case 0x8: return e->rx.count ? e->rx.len[e->rx.head] : 0;
    case 0xa: return e->txtype | e->txinterval << 8;
    case 0xc: return n ? e->rxtype | e->rxinterval << 8 : 0;
    case 0xe: return n ? 0 : 0xde00;    /* CONFIGDATA: split, combine, high bandwidth, dynamic FIFOs, soft connect */
    }
    return 0;
}

static void ep_write(Omap3Musb *s, int n, unsigned a, uint16_t v, uint16_t mask)
{
    MusbEp *e = &s->ep[n];

    switch (a) {
    case 0x0:
        e->txmaxp = n ? (e->txmaxp & ~mask) | (v & mask) : 0;
        break;
    case 0x2:
        if (n) {
            txcsr_write(s, n, v, mask);
        } else {
            csr0_write(s, v, mask);
        }
        break;
    case 0x4:
        e->rxmaxp = n ? (e->rxmaxp & ~mask) | (v & mask) : 0;
        break;
    case 0x6:
        if (n) {
            rxcsr_write(s, n, v, mask);
        }
        break;
    case 0xa:
        e->txtype = mask & 0xff ? v : e->txtype;
        e->txinterval = mask & 0xff00 ? v >> 8 : e->txinterval;
        break;
    case 0xc:
        e->rxtype = mask & 0xff ? v : e->rxtype;
        e->rxinterval = mask & 0xff00 ? v >> 8 : e->rxinterval;
        break;
    }
}

static uint8_t phy_read(Omap3Musb *s, uint8_t r)
{
    uint8_t v;

    r &= 0x3f;
    if (r >= ULPI_FUNC && r <= ULPI_LAST_ALIAS) {
        r -= (r - ULPI_FUNC) % 3;               /* the addresses that set and clear read the register itself */
    }
    v = s->phy[r];
    if (r == ULPI_LATCH) {
        s->phy[r] = 0;
    }
    return v;
}

static void phy_write(Omap3Musb *s, uint8_t r, uint8_t v)
{
    r &= 0x3f;
    if (r >= ULPI_FUNC && r <= ULPI_LAST_ALIAS) {
        int k = (r - ULPI_FUNC) % 3;
        uint8_t *p = &s->phy[r - k];

        *p = k == 0 ? v : k == 1 ? *p | v : *p & ~v;
        if (r - k == ULPI_FUNC) {
            *p &= ~0x20;                        /* Reset clears itself */
        }
        link_update(s);
    } else if (r >= 0x16) {
        s->phy[r] = v;
    }
}

static uint16_t core_read(Omap3Musb *s, unsigned a, uint16_t mask)
{
    MusbEp *e = &s->ep[s->index];
    uint16_t v;

    if (a >= 0x10 && a < 0x20) {
        return ep_read(s, s->index, a - 0x10);
    }
    if (a >= 0x80 && a < 0x100) {
        const uint8_t *p = (a & 4 ? s->ep[(a >> 3) & 15].rxaddr : s->ep[(a >> 3) & 15].txaddr) + (a & 2);

        return p[0] | p[1] << 8;
    }
    if (a >= 0x100 && a < 0x200) {
        return ep_read(s, (a >> 4) & 15, a & 15);
    }
    switch (a) {
    case 0x00: return s->faddr | s->power << 8;
    case 0x02:
        v = s->intrtx;
        s->intrtx &= ~mask;
        irq_update(s);
        return v;
    case 0x04:
        v = s->intrrx;
        s->intrrx &= ~mask;
        irq_update(s);
        return v;
    case 0x06: return s->intrtxe;
    case 0x08: return s->intrrxe;
    case 0x0a:
        frame(s);
        v = s->intrusb | s->intrusbe << 8;
        if (mask & 0xff) {
            s->intrusb = 0;
            if (!host_mode(s)) {
                s->power &= ~POWER_SUSPENDM;
            }
            irq_update(s);
        }
        return v;
    case 0x0c: return frame(s);
    case 0x0e: return s->index | s->testmode << 8;
    case 0x60: return devctl_read(s);
    case 0x62: return s->index ? e->tx.size | e->rx.size << 8 : 0x0303;
    case 0x64: return s->index ? e->tx.add : 0;
    case 0x66: return s->index ? e->rx.add : 0;
    case 0x6c: return HWVERS;
    case 0x78: return 0xff | 0x8c << 8;         /* 15 + 15 endpoints; 8 DMA channels, 2^12 words */
    case 0x7a: return 0x5c | 0x00 << 8;
    case 0x7c: return 0x80 | 0x77 << 8;
    case 0x7e: return 0x72;
    }
    if (a >= 0x70 && a < 0x78) {
        return s->ulpi[a - 0x70] | s->ulpi[a - 0x6f] << 8;
    }
    return 0;
}

static void core_write(Omap3Musb *s, unsigned a, uint16_t v, uint16_t mask)
{
    MusbEp *e = &s->ep[s->index];

    if (a >= 0x10 && a < 0x20) {
        ep_write(s, s->index, a - 0x10, v, mask);
        return;
    }
    if (a >= 0x80 && a < 0x100) {
        uint8_t *p = (a & 4 ? s->ep[(a >> 3) & 15].rxaddr : s->ep[(a >> 3) & 15].txaddr) + (a & 2);

        if (mask & 0xff) {
            p[0] = v;
        }
        if ((a & 2) && (mask & 0xff00)) {
            p[1] = v >> 8;
        }
        return;
    }
    if (a >= 0x100 && a < 0x200) {
        ep_write(s, (a >> 4) & 15, a & 15, v, mask);
        return;
    }
    if (a >= 0x70 && a < 0x78) {
        if (mask & 0xff) {
            s->ulpi[a - 0x70] = v;
        }
        if (mask & 0xff00) {
            s->ulpi[a - 0x6f] = v >> 8;
        }
        if (a == 0x76 && (mask & 1) && (v & 1)) {       /* REQ: an access to the PHY's register */
            if (v & 4) {
                s->ulpi[4] = phy_read(s, s->ulpi[5]);
            } else {
                phy_write(s, s->ulpi[5], s->ulpi[4]);
            }
            s->ulpi[6] = (v & 4) | 2;                   /* complete */
        }
        return;
    }
    switch (a) {
    case 0x00:
        if (mask & 0xff) {
            s->faddr = v & 0x7f;
            kick(s);
        }
        if (mask & 0xff00) {
            power_write(s, v >> 8);
        }
        break;
    case 0x06:
        s->intrtxe = (s->intrtxe & ~mask) | (v & mask);
        irq_update(s);
        break;
    case 0x08:
        s->intrrxe = ((s->intrrxe & ~mask) | (v & mask)) & 0xfffe;
        irq_update(s);
        break;
    case 0x0a:
        if (mask & 0xff00) {
            s->intrusbe = v >> 8;
            sof_update(s);
            irq_update(s);
        }
        break;
    case 0x0e:
        if (mask & 0xff) {
            s->index = v & 15;
        }
        if (mask & 0xff00) {
            s->testmode = v >> 8;
            if (s->testmode & TEST_FIFO_ACCESS) {
                s->testmode &= ~TEST_FIFO_ACCESS;
                fifo_flush(&s->ep[0].rx);
                s->ep[0].rx.len[0] = s->ep[0].tx.count ? s->ep[0].tx.len[s->ep[0].tx.head] : s->ep[0].tx.pos;
                s->ep[0].rx.count = 1;
                fifo_flush(&s->ep[0].tx);
            }
        }
        break;
    case 0x60:
        if (mask & 0xff) {
            devctl_write(s, v);
        }
        break;
    case 0x62:
        if (s->index && (mask & 0xff)) {
            packet_cancel(&s->packet[s->index]);
            e->tx.size = v & 0x1f;
            fifo_flush(&e->tx);
        }
        if (s->index && (mask & 0xff00)) {
            packet_cancel(&s->packet[EPS + s->index]);
            e->rx.size = (v >> 8) & 0x1f;
            fifo_flush(&e->rx);
        }
        break;
    case 0x64:
        e->tx.add = s->index ? ((e->tx.add & ~mask) | (v & mask)) & 0x1fff : 0;
        break;
    case 0x66:
        e->rx.add = s->index ? ((e->rx.add & ~mask) | (v & mask)) & 0x1fff : 0;
        break;
    }
}

/* ---- FIFO window, DMA registers, wrapper ---- */

static uint32_t fifo_read(Omap3Musb *s, int n, unsigned size)
{
    uint8_t d[4] = { 0 };

    if (rx_unload(s, n, d, size) == size) {
        MusbEp *e = &s->ep[n];

        if (n && (e->rxcsr & RX_AUTOCLEAR) && !(e->rxcsr & RX_DMAENAB) && e->rx.pos == e->rx.len[e->rx.head] &&
            e->rx.pos == block_size(n, &e->rx, e->rxmaxp)) {
            rx_drop(s, n);
            rx_ready(s, n);
        }
    }
    return ldl_le_p(d);
}

static void fifo_write(Omap3Musb *s, int n, uint32_t v, unsigned size)
{
    MusbEp *e = &s->ep[n];
    uint8_t d[4];

    stl_le_p(d, v);
    if (tx_load(s, n, d, size) < size) {
        qemu_log_mask(LOG_GUEST_ERROR, "omap3-musb: more than fits into the FIFO of endpoint %d\n", n);
    } else if (n && (e->txcsr & TX_AUTOSET) && !(e->txcsr & TX_DMAENAB) && e->tx.pos &&
               e->tx.pos == block_size(n, &e->tx, e->txmaxp)) {
        tx_commit(s, n);
    }
}

static uint32_t dma_read(Omap3Musb *s, unsigned a)
{
    MusbDma *c = &s->dma[((a - 0x200) >> 4) & 7];
    uint32_t v;

    if (a == 0x200) {
        v = s->dma_intr;
        s->dma_intr = 0;
        irq_update(s);
        return v;
    }
    switch (a & 15) {
    case 0x4: return c->cntl;
    case 0x8: return c->addr;
    case 0xc: return c->count;
    }
    return 0;
}

static void dma_write(Omap3Musb *s, unsigned a, uint32_t v)
{
    MusbDma *c = &s->dma[((a - 0x200) >> 4) & 7];

    switch (a & 15) {
    case 0x4:
        c->cntl = v & 0x7ff & ~(v & DMA_ENABLE ? DMA_ERROR : 0);
        if (v & DMA_ENABLE) {
            int n = (v >> 4) & 15;

            if (v & DMA_TX) {
                dma_tx(s, n);
            } else {
                dma_rx(s, n);
            }
        }
        break;
    case 0x8:
        c->addr = v & ~3u;                      /* from version 1.8 on the two low bits do not count */
        break;
    case 0xc:
        c->count = v;
        break;
    }
}

static void musb_reset(DeviceState *dev);

static uint32_t wrapper_read(Omap3Musb *s, unsigned a)
{
    switch (a) {
    case 0x400: return 0x40;                    /* OTG_REVISION */
    case 0x404: return s->sysconfig;
    case 0x408: return 1;                       /* OTG_SYSSTATUS: reset done */
    case 0x40c: return s->interfsel;
    case 0x410: return s->simenable;
    case 0x414: return s->forcestdby;
    case 0x418: return s->bigendian;
    }
    return 0;
}

static void wrapper_write(Omap3Musb *s, unsigned a, uint32_t v)
{
    switch (a) {
    case 0x404:
        if (v & 2) {
            musb_reset(DEVICE(s));
        } else {
            s->sysconfig = v & 0x301d;
        }
        break;
    case 0x40c: s->interfsel = v & 3; break;
    case 0x410: s->simenable = v & 1; break;
    case 0x414: s->forcestdby = v & 1; break;
    case 0x418: s->bigendian = v & 1; break;
    }
}

static uint64_t musb_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Musb *s = opaque;
    uint32_t v;

    if (a >= 0x20 && a < 0x60) {
        return fifo_read(s, (a - 0x20) >> 2, size);
    }
    if (a >= 0x200) {
        v = a < 0x280 ? dma_read(s, a & ~3) : wrapper_read(s, a & ~3);
        return extract32(v, (a & 3) * 8, size * 8);
    }
    if (size == 4) {
        v = core_read(s, a, 0xffff);
        return v | (uint32_t)core_read(s, a + 2, 0xffff) << 16;
    }
    if (size == 2) {
        return core_read(s, a, 0xffff);
    }
    return (core_read(s, a & ~1, a & 1 ? 0xff00 : 0xff) >> (a & 1 ? 8 : 0)) & 0xff;
}

static void musb_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Musb *s = opaque;

    if (a >= 0x20 && a < 0x60) {
        fifo_write(s, (a - 0x20) >> 2, v, size);
    } else if (a >= 0x200) {
        if (size < 4) {
            uint32_t old = a >= 0x280 ? wrapper_read(s, a & ~3) : (a & ~3) == 0x200 ? 0 : dma_read(s, a & ~3);

            v = deposit32(old, (a & 3) * 8, size * 8, v);
        }
        if (a < 0x280) {
            dma_write(s, a & ~3, v);
        } else {
            wrapper_write(s, a & ~3, v);
        }
    } else if (size == 4) {
        core_write(s, a, v, 0xffff);
        core_write(s, a + 2, v >> 16, 0xffff);
    } else if (size == 2) {
        core_write(s, a, v, 0xffff);
    } else {
        core_write(s, a & ~1, (v & 0xff) * 0x101, a & 1 ? 0xff00 : 0xff);
    }
}

static const MemoryRegionOps musb_ops = {
    .read = musb_read, .write = musb_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- the program outside ---- */

/* A reset of the bus, as the device sees it */
static void device_bus_reset(Omap3Musb *s)
{
    reqs_answer(s, A_CANCELLED);
    if (s->told < 0) {
        return;
    }
    s->faddr = s->host_addr = 0;
    s->addr_since = 0;
    s->index = 0;
    s->suspended = false;
    s->ep0_phase = EP0_IDLE;
    s->ep0_dataend = s->ep0_sendstall = false;
    s->ep0_mps = 64;
    for (int n = 0; n < EPS; n++) {
        s->ep[n].txcsr = s->ep[n].rxcsr = 0;
        fifo_flush(&s->ep[n].tx);
        fifo_flush(&s->ep[n].rx);
    }
    s->intrtx = s->intrrx = 0;
    s->intrtxe = 0xffff;
    s->intrrxe = 0xfffe;
    s->power &= ~(POWER_HSMODE | POWER_SUSPENDM);
    if ((s->power & POWER_HSENAB) && s->offer_high && !(s->testmode & TEST_FORCE_FS)) {
        s->power |= POWER_HSMODE;
    } else if (s->told > 0) {
        s->told = 0;                            /* less than was promised */
        wire_send(s, W_PULLUP, 0, 0, (uint8_t[2]) { 1, 0 }, 2);
    }
    pullup_update(s);
    raise_usb(s, INT_RESET);
}

static void cable_detach(Omap3Musb *s)
{
    if (!s->attached) {
        return;
    }
    s->attached = false;
    if (session(s) && !s->a_device) {
        session_end(s, INT_DISCON);
    } else if (s->handed_over) {                /* the other side stopped being the host: our turn again */
        s->handed_over = false;
        raise_usb(s, INT_DISCON);
        timer_mod(s->link_timer, now_ns() + 2 * SCALE_MS);
    }
    link_update(s);
}

static void wire_request(Omap3Musb *s, uint8_t kind, uint8_t ep, uint16_t tag, const uint8_t *d, uint32_t len)
{
    WireReq *r;

    if (s->requests >= WIRE_REQUESTS || (ep & 0x70) ||
        (kind == W_SETUP && (len < 8 || (d[0] & 0x80 ? len != 8 || lduw_le_p(d + 6) > WIRE_MAX - 5
                                                     : len != 8 + lduw_le_p(d + 6)))) ||
        (kind == W_IN && (len != 4 || (uint32_t)ldl_le_p(d) > WIRE_MAX - 5))) {
        qemu_log_mask(LOG_GUEST_ERROR, "omap3-musb: the program outside sent a broken request\n");
        wire_drop(s);
        return;
    }
    if (kind != W_SETUP && !(ep & 15)) {        /* endpoint 0 knows only control transfers */
        wire_send(s, W_ANSWER + kind, ep, tag, (uint8_t[1]) { A_STALL }, 1);
        return;
    }
    r = g_new0(WireReq, 1);
    r->kind = kind;
    r->ep = ep;
    r->tag = tag;
    r->data = g_byte_array_new();
    if (kind == W_IN) {
        r->want = ldl_le_p(d);
    } else if (len) {
        g_byte_array_append(r->data, d, len);
    }
    g_queue_push_tail(req_queue(s, kind, ep), r);
    s->requests++;
    if (s->told < 0) {
        req_answer(s, r, A_GONE);
        return;
    }
    kick(s);
}

static void wire_cancel(Omap3Musb *s, uint16_t tag)
{
    for (int i = 0; i < 2 * EPS; i++) {
        for (GList *l = s->req[i].head; l; l = l->next) {
            WireReq *r = l->data;

            if (r->tag == tag) {
                req_answer(s, r, A_CANCELLED);
                return;
            }
        }
    }
}

static void wire_message(Omap3Musb *s, uint8_t kind, uint8_t ep, uint16_t tag, const uint8_t *d, uint32_t len)
{
    switch (kind) {
    case W_ATTACH:
        s->offer_high = len && d[0];
        if (!s->attached) {
            s->attached = true;
            if (vbus_outside(s) && id_is_low(s) && !session(s)) {
                raise_usb(s, INT_SESSREQ);
            }
            link_update(s);
        }
        break;
    case W_DETACH:
        cable_detach(s);
        break;
    case W_RESET:
        device_bus_reset(s);
        break;
    case W_SETUP: case W_OUT: case W_IN:
        wire_request(s, kind, ep, tag, d, len);
        break;
    case W_CANCEL:
        wire_cancel(s, tag);
        break;
    case W_SUSPEND:
        if (s->told >= 0 && !s->suspended) {
            s->suspended = true;
            s->power |= POWER_SUSPENDM;
            raise_usb(s, INT_SUSPEND);
        }
        break;
    case W_RESUME:
        if (s->suspended) {
            s->suspended = false;
            s->power &= ~POWER_SUSPENDM;
            raise_usb(s, INT_RESUME);
            kick(s);
        }
        break;
    default:
        wire_input(s, kind, ep, tag, d, len);
        break;
    }
    sof_update(s);
}

/* Always some: so a failed write does not close the connection in the middle of a message (tcp_chr_write()) */
static int wire_can_receive(void *opaque)
{
    return 4096;
}

static void wire_receive(void *opaque, const uint8_t *buf, int size)
{
    Omap3Musb *s = opaque;
    unsigned at = 0;

    g_byte_array_append(s->in, buf, size);
    while (s->in->len - at >= 4) {
        const uint8_t *m = s->in->data + at;
        uint32_t len = ldl_le_p(m);

        if (len < 4 || len > WIRE_MAX) {
            qemu_log_mask(LOG_GUEST_ERROR, "omap3-musb: the program outside sent a message of %u bytes\n", len);
            wire_drop(s);
            at = s->in->len;
            break;
        }
        if (s->in->len - at - 4 < len) {
            break;
        }
        wire_message(s, m[4], m[5], lduw_le_p(m + 6), m + 8, len - 4);
        at += 4 + len;
    }
    g_byte_array_remove_range(s->in, 0, at);
}

static void phone_remove(Omap3Musb *s);

static void wire_event(void *opaque, QEMUChrEvent event)
{
    Omap3Musb *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        chr_queue_closed(&s->out);
        g_byte_array_set_size(s->in, 0);
        reqs_answer(s, A_CANCELLED);
        phone_remove(s);
        cable_detach(s);
    }
}

static void wire_drop_bh(void *opaque)
{
    Omap3Musb *s = opaque;

    if (qemu_chr_fe_backend_open(&s->chr)) {
        qemu_chr_fe_disconnect(&s->chr);
    }
}

/* ---- the program outside as an ordinary device, before a role change (see HARDWARE.md) ---- */

#define TYPE_WIRE_PHONE "cmc-wire-phone"
OBJECT_DECLARE_SIMPLE_TYPE(WirePhone, WIRE_PHONE)
struct WirePhone {
    USBDevice parent_obj;
    Omap3Musb *musb;
    uint16_t tag;
    uint8_t speed;
    struct { USBPacket *p; uint16_t tag; uint8_t kind; } open[2 * EPS];
};

static void phone_ask(WirePhone *w, USBPacket *p, uint8_t kind, const uint8_t *data, size_t len)
{
    int nr = kind == W_SETUP ? 0 : p->ep->nr + (kind == W_IN ? EPS : 0);

    w->open[nr].p = p;
    w->open[nr].kind = kind;
    w->open[nr].tag = ++w->tag;
    wire_send(w->musb, W_SWAPPED | kind, p->ep->nr | (kind == W_IN ? 0x80 : 0), w->tag, data, len);
    p->status = USB_RET_ASYNC;
}

static void phone_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    WirePhone *w = WIRE_PHONE(dev);
    g_autofree uint8_t *m = g_malloc(8 + length);
    bool in = dev->setup_buf[0] & 0x80;

    if (w->open[0].p) {
        p->status = USB_RET_STALL;
        return;
    }
    memcpy(m, dev->setup_buf, 8);
    memcpy(m + 8, data, in ? 0 : length);
    phone_ask(w, p, W_SETUP, m, 8 + (in ? 0 : length));
}

static void phone_data(USBDevice *dev, USBPacket *p)
{
    WirePhone *w = WIRE_PHONE(dev);

    if (p->pid == USB_TOKEN_IN) {
        uint8_t want[4];

        stl_le_p(want, p->iov.size);
        phone_ask(w, p, W_IN, want, 4);
    } else {
        g_autofree uint8_t *m = g_malloc(p->iov.size + 1);

        iov_to_buf(p->iov.iov, p->iov.niov, 0, m, p->iov.size);
        phone_ask(w, p, W_OUT, m, p->iov.size);
    }
}

static void phone_cancel(USBDevice *dev, USBPacket *p)
{
    WirePhone *w = WIRE_PHONE(dev);

    for (int i = 0; i < 2 * EPS; i++) {
        if (w->open[i].p == p) {
            w->open[i].p = NULL;
            wire_send(w->musb, W_SWAPPED | W_CANCEL, 0, w->open[i].tag, NULL, 0);
        }
    }
}

static void phone_reset(USBDevice *dev)
{
    wire_send(WIRE_PHONE(dev)->musb, W_SWAPPED | W_RESET, 0, 0, NULL, 0);
}

static void phone_realize(USBDevice *dev, Error **errp)
{
    WirePhone *w = WIRE_PHONE(dev);

    dev->speedmask = USB_SPEED_MASK_FULL | (w->speed ? USB_SPEED_MASK_HIGH : 0);
}

/* Also when somebody removes it by QEMU's monitor */
static void phone_unrealize(USBDevice *dev)
{
    Omap3Musb *s = WIRE_PHONE(dev)->musb;

    if (s->phone == dev) {
        s->phone = NULL;
    }
}

static void phone_answer(WirePhone *w, uint8_t kind, uint16_t tag, const uint8_t *d, uint32_t len)
{
    USBDevice *dev = USB_DEVICE(w);

    for (int i = 0; i < 2 * EPS; i++) {
        USBPacket *p = w->open[i].p;

        if (!p || w->open[i].tag != tag || w->open[i].kind != kind || !len) {
            continue;
        }
        w->open[i].p = NULL;
        p->status = d[0] == A_OK ? USB_RET_SUCCESS : d[0] == A_STALL ? USB_RET_STALL : USB_RET_IOERROR;
        d++;
        len--;
        if (kind == W_SETUP) {
            bool in = dev->setup_buf[0] & 0x80;

            len = MIN(len, MIN(dev->setup_len, sizeof(dev->data_buf)));
            p->actual_length = in ? len : dev->setup_len;
            if (in) {
                memcpy(dev->data_buf, d, len);
            }
            if (p->status == USB_RET_SUCCESS && dev->setup_buf[0] == 0 && dev->setup_buf[1] == USB_REQ_SET_ADDRESS) {
                dev->addr = dev->setup_buf[2] & 0x7f;
            }
            usb_generic_async_ctrl_complete(dev, p);
        } else {
            if (kind == W_IN && len > p->iov.size) {
                len = p->iov.size;
                p->status = USB_RET_BABBLE;
            }
            if (kind == W_IN) {
                usb_packet_copy(p, (void *)d, len);
            } else if (p->status == USB_RET_SUCCESS) {
                p->actual_length = p->iov.size;
            }
            usb_packet_complete(dev, p);
        }
        return;
    }
}

static void phone_remove(Omap3Musb *s)
{
    USBDevice *dev = s->phone;

    if (dev) {
        s->phone = NULL;
        object_unparent(OBJECT(dev));
    }
}

static void wire_input(Omap3Musb *s, uint8_t kind, uint8_t ep, uint16_t tag, const uint8_t *d, uint32_t len)
{
    if (kind == (W_PULLUP | W_SWAPPED)) {
        Error *err = NULL;
        DeviceState *dev;

        phone_remove(s);
        if (!len || !d[0]) {
            return;
        }
        dev = qdev_new(TYPE_WIRE_PHONE);
        WIRE_PHONE(dev)->musb = s;
        WIRE_PHONE(dev)->speed = len > 1 && d[1];
        s->phone = USB_DEVICE(dev);
        if (!s->port.dev) {
            qdev_prop_set_string(dev, "port", "otg");     /* else QEMU puts a hub of its own in between */
        }
        if (!qdev_realize_and_unref(dev, BUS(&s->bus), &err)) {
            s->phone = NULL;
            warn_reportf_err(err, "omap3-musb: ");
        }
    } else if (kind >= 0x92 && kind <= 0x94 && s->phone) {
        phone_answer(WIRE_PHONE(s->phone), kind - 0x90 + 2, tag, d, len);
    }
}

static void phone_class_init(ObjectClass *oc, void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);

    uc->product_desc = "Program outside, as a device";
    uc->realize = phone_realize;
    uc->unrealize = phone_unrealize;
    uc->handle_reset = phone_reset;
    uc->handle_control = phone_control;
    uc->handle_data = phone_data;
    uc->cancel_packet = phone_cancel;
    dc->user_creatable = false;
    dc->vmsd = &cmc_no_vmstate;
}

/* ---- device ---- */

static void musb_reset(DeviceState *dev)
{
    Omap3Musb *s = OMAP3_MUSB(dev);

    packets_cancel(s);
    timer_del(s->bus_timer);
    timer_del(s->link_timer);
    timer_del(s->sof_timer);
    s->devctl = DEVCTL_BDEVICE;
    s->power = POWER_HSENAB;
    s->connected = s->a_device = s->handed_over = s->suspended = s->vbus_seen = false;
    s->faddr = s->host_addr = s->index = s->testmode = 0;
    s->intrtx = s->intrrx = s->intrusb = s->dma_intr = 0;
    s->intrtxe = 0xffff;
    s->intrrxe = 0xfffe;
    s->intrusbe = 0x06;
    s->frame_seen = 0;
    s->addr_since = 0;
    s->ep0_phase = EP0_IDLE;
    s->ep0_dataend = s->ep0_sendstall = false;
    s->ep0_mps = 64;
    memset(s->ulpi, 0, sizeof(s->ulpi));
    memset(s->ep, 0, sizeof(s->ep));
    memset(s->dma, 0, sizeof(s->dma));
    memset(s->ram, 0, sizeof(s->ram));
    s->sysconfig = 1;
    s->interfsel = 1;
    s->simenable = s->bigendian = 0;
    s->forcestdby = 1;
    memset(s->phy, 0, sizeof(s->phy));          /* the ID registers too: this PHY's maker is not known */
    s->phy[ULPI_FUNC] = 0x41;
    s->phy[ULPI_OTG] = 0x06;
    s->phy[ULPI_RISE] = s->phy[ULPI_FALL] = 0x1f;
    s->phy[ULPI_STATUS] = phy_status(s);
    irq_update(s);
    pullup_update(s);                           /* the other end sees the pull-up go */
    if (vbus_outside(s)) {
        link_update(s);
    }
}

static char *get_id(Object *obj, Error **errp)
{
    return g_strdup(id_names[OMAP3_MUSB(obj)->id_pin]);
}

static void set_id(Object *obj, const char *v, Error **errp)
{
    Omap3Musb *s = OMAP3_MUSB(obj);

    for (int i = 0; i < ARRAY_SIZE(id_names); i++) {
        if (!strcmp(v, id_names[i])) {
            s->id_pin = i;
            if (DEVICE(s)->realized) {
                link_update(s);
            }
            return;
        }
    }
    error_setg(errp, "the ID pin is low, high or open, not %s", v);
}

static void musb_realize(DeviceState *dev, Error **errp)
{
    Omap3Musb *s = OMAP3_MUSB(dev);

    if (!s->memory) {
        error_setg(errp, "omap3-musb: 'memory' is not set");
        return;
    }
    address_space_init(&s->as, s->memory, "omap3-musb");
    usb_bus_new(&s->bus, sizeof(s->bus), &bus_ops, dev);
    usb_register_port(&s->bus, &s->port, s, 0, &port_ops,
                      USB_SPEED_MASK_LOW | USB_SPEED_MASK_FULL | USB_SPEED_MASK_HIGH);
    /* Not "1": QEMU names a USB device's state after its port only, and stops if the EHCI has the same device there */
    pstrcpy(s->port.path, sizeof(s->port.path), "otg");
    for (int i = 0; i < 2 * EPS; i++) {
        usb_packet_init(&s->packet[i].p);
        g_queue_init(&s->req[i]);
    }
    s->bus_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, bus_run, s);
    s->link_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, link_tick, s);
    s->sof_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sof_tick, s);
    s->drop_bh = qemu_bh_new(wire_drop_bh, s);
    s->in = g_byte_array_new();
    s->told = -1;
    chr_queue_init(&s->out, &s->chr, "omap3-musb", 4 * MiB);
    qemu_chr_fe_set_handlers(&s->chr, wire_can_receive, wire_receive, wire_event, NULL, s, NULL, true);
}

static void musb_init(Object *obj)
{
    Omap3Musb *s = OMAP3_MUSB(obj);

    memory_region_init_io(&s->mmio, obj, &musb_ops, s, "omap3-musb", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->dma_irq);
    s->told = -1;
}

/* ---- snapshot: the core and its FIFOs. The cable and the program at its end are not part of it. ---- */

static int musb_pre_load(void *opaque)
{
    Omap3Musb *s = opaque;

    packets_cancel(s);
    return 0;
}

static int musb_post_load(void *opaque, int version)
{
    Omap3Musb *s = opaque;

    if (s->index >= EPS || s->ep0_phase > EP0_STATUS_OUT) {
        return -EINVAL;
    }
    for (int n = 0; n < EPS; n++) {
        for (int k = 0; k < 2; k++) {
            MusbFifo *f = k ? &s->ep[n].rx : &s->ep[n].tx;

            if (f->head > 1 || f->count > fifo_slots(n, f) || f->pos > fifo_cap(n, f) ||
                f->len[0] > fifo_cap(n, f) || f->len[1] > fifo_cap(n, f) ||
                (k && f->count && f->pos > f->len[f->head])) {
                return -EINVAL;
            }
        }
    }
    if (s->connected && !(s->port.dev && s->port.dev->attached)) {
        host_disconnect(s, INT_DISCON);
    }
    /* What the host outside had asked is lost for the restored software, and the other way round */
    reqs_answer(s, A_CANCELLED);
    if (s->ep0_phase != EP0_IDLE) {
        s->ep0_phase = EP0_IDLE;
        s->ep[0].txcsr |= CSR0P_SETUPEND;
        raise_tx(s, 0);
    }
    if (session(s) && !s->a_device && !vbus_outside(s)) {
        session_end(s, INT_DISCON);
    }
    link_update(s);
    kick(s);
    return 0;
}

static const VMStateDescription vmstate_fifo = {
    .name = "omap3-musb/fifo", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(size, MusbFifo), VMSTATE_UINT16(add, MusbFifo), VMSTATE_UINT8(head, MusbFifo),
        VMSTATE_UINT8(count, MusbFifo), VMSTATE_UINT16(pos, MusbFifo), VMSTATE_UINT16_ARRAY(len, MusbFifo, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ep = {
    .name = "omap3-musb/ep", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(txmaxp, MusbEp), VMSTATE_UINT16(txcsr, MusbEp), VMSTATE_UINT16(rxmaxp, MusbEp),
        VMSTATE_UINT16(rxcsr, MusbEp), VMSTATE_UINT8(txtype, MusbEp), VMSTATE_UINT8(txinterval, MusbEp),
        VMSTATE_UINT8(rxtype, MusbEp), VMSTATE_UINT8(rxinterval, MusbEp), VMSTATE_UINT8_ARRAY(txaddr, MusbEp, 4),
        VMSTATE_UINT8_ARRAY(rxaddr, MusbEp, 4), VMSTATE_STRUCT(tx, MusbEp, 1, vmstate_fifo, MusbFifo),
        VMSTATE_STRUCT(rx, MusbEp, 1, vmstate_fifo, MusbFifo),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_dma = {
    .name = "omap3-musb/dma", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(cntl, MusbDma), VMSTATE_UINT32(addr, MusbDma), VMSTATE_UINT32(count, MusbDma),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_musb = {
    .name = "omap3-musb", .version_id = 1, .minimum_version_id = 1,
    .pre_load = musb_pre_load, .post_load = musb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(faddr, Omap3Musb), VMSTATE_UINT8(power, Omap3Musb), VMSTATE_UINT8(intrusb, Omap3Musb),
        VMSTATE_UINT8(intrusbe, Omap3Musb), VMSTATE_UINT8(index, Omap3Musb), VMSTATE_UINT8(testmode, Omap3Musb),
        VMSTATE_UINT8(devctl, Omap3Musb), VMSTATE_UINT8_ARRAY(ulpi, Omap3Musb, 16),
        VMSTATE_UINT16(intrtx, Omap3Musb), VMSTATE_UINT16(intrrx, Omap3Musb), VMSTATE_UINT16(intrtxe, Omap3Musb),
        VMSTATE_UINT16(intrrxe, Omap3Musb), VMSTATE_UINT16(frame_seen, Omap3Musb),
        VMSTATE_UINT32(sysconfig, Omap3Musb), VMSTATE_UINT32(interfsel, Omap3Musb),
        VMSTATE_UINT32(simenable, Omap3Musb), VMSTATE_UINT32(forcestdby, Omap3Musb),
        VMSTATE_UINT32(bigendian, Omap3Musb), VMSTATE_UINT8_ARRAY(phy, Omap3Musb, 64),
        VMSTATE_STRUCT_ARRAY(ep, Omap3Musb, EPS, 1, vmstate_ep, MusbEp), VMSTATE_UINT8(dma_intr, Omap3Musb),
        VMSTATE_STRUCT_ARRAY(dma, Omap3Musb, CHANNELS, 1, vmstate_dma, MusbDma),
        VMSTATE_UINT8_ARRAY(ram, Omap3Musb, FIFO_RAM),
        VMSTATE_BOOL(connected, Omap3Musb), VMSTATE_BOOL(a_device, Omap3Musb), VMSTATE_BOOL(handed_over, Omap3Musb),
        VMSTATE_BOOL(suspended, Omap3Musb), VMSTATE_BOOL(vbus_seen, Omap3Musb),
        VMSTATE_UINT8(ep0_phase, Omap3Musb), VMSTATE_BOOL(ep0_dataend, Omap3Musb),
        VMSTATE_BOOL(ep0_sendstall, Omap3Musb), VMSTATE_UINT8(ep0_mps, Omap3Musb), VMSTATE_UINT8(host_addr, Omap3Musb),
        VMSTATE_INT64(addr_since, Omap3Musb),
        VMSTATE_TIMER_PTR(bus_timer, Omap3Musb), VMSTATE_TIMER_PTR(link_timer, Omap3Musb),
        VMSTATE_TIMER_PTR(sof_timer, Omap3Musb),
        VMSTATE_END_OF_LIST()
    }
};

static const Property musb_properties[] = {
    DEFINE_PROP_LINK("memory", Omap3Musb, memory, TYPE_MEMORY_REGION, MemoryRegion *),
    DEFINE_PROP_CHR("chardev", Omap3Musb, chr),
};

static void musb_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = musb_realize;
    dc->vmsd = &vmstate_musb;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, musb_reset);
    device_class_set_props(dc, musb_properties);
    object_class_property_add_str(oc, "id-pin", get_id, set_id);
}

static const TypeInfo musb_types[] = {
    { .name = TYPE_OMAP3_MUSB, .parent = TYPE_SYS_BUS_DEVICE, .instance_size = sizeof(Omap3Musb),
      .instance_init = musb_init, .class_init = musb_class_init },
    { .name = TYPE_WIRE_PHONE, .parent = TYPE_USB_DEVICE, .instance_size = sizeof(WirePhone),
      .class_init = phone_class_init },
};
DEFINE_TYPES(musb_types)
