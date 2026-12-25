/*
 * The radio's OTG controller in both roles: the core is Mentor's, inside the OMAP3730 at 0x480ab000.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Written from public texts, no code was taken from them: TI's manuals SPRUGN4 (DM37x: addresses and the wrapper) and SPRUH77
 * (OMAP-L138: the same core, all registers and what software has to do in both roles), the ULPI 1.1 register set, and for the
 * change of roles what the Linux driver drivers/usb/musb says about the core.
 *
 * All data goes through the processor. The core's DMA engine must not be used: the stock driver leaves its handler for that
 * interrupt (93) behind when it goes, with memory that is freed, and the next such interrupt stops the radio's kernel (measured).
 *
 * As the host it does only what is needed before the phone changes roles: one device at the port, control requests.
 *
 * How the controller becomes the device although it was the host. Its role hangs on the ID signal when a session begins:
 *   - ID low: the host has to suspend the bus, and when the device leaves it then, the core turns itself into the device (the
 *     role change of USB OTG). So the bus is suspended right behind the answer to the last request.
 *   - ID not connected: the PHY has a pull-up for it, and with that on a new session begins as the device.
 * Which of the two a real radio has is not known.
 */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "musb.h"

/* ---- registers ---- */

enum {
    FADDR = 0x00, POWER = 0x01, INTRTX = 0x02, INTRRX = 0x04, INTRTXE = 0x06, INTRRXE = 0x08, INTRUSB = 0x0a, INTRUSBE = 0x0b,
    INDEX = 0x0e, TESTMODE = 0x0f,
    /* of the endpoint in INDEX; for endpoint 0: CSR0, COUNT0, TYPE0, NAKLIMIT0 */
    TXMAXP = 0x10, TXCSR = 0x12, RXMAXP = 0x14, RXCSR = 0x16, RXCOUNT = 0x18, TXTYPE = 0x1a, TXINTERVAL = 0x1b,
    FIFO = 0x20, DEVCTL = 0x60, TXFIFOSZ = 0x62, RXFIFOSZ = 0x63, TXFIFOADD = 0x64, RXFIFOADD = 0x66,
    ULPI_DATA = 0x74, ULPI_ADDRESS = 0x75, ULPI_CONTROL = 0x76, TXFUNCADDR = 0x80, TXHUBADDR = 0x82, TXHUBPORT = 0x83,
    OTG_SYSCONFIG = 0x404, OTG_FORCESTDBY = 0x414,
};
enum { P_SUSPEND = 0x02, P_RESET = 0x08, P_HIGH = 0x10, P_HIGH_ENABLE = 0x20, P_CONNECT = 0x40 };
enum { I_SUSPEND = 0x01, I_RESUME = 0x02, I_RESET = 0x04, I_SOF = 0x08, I_CONNECT = 0x10, I_DISCONNECT = 0x20, I_VBUS = 0x80 };
enum { D_SESSION = 0x01, D_HOST = 0x04, D_LOW_SPEED = 0x20 };
/* CSR0 as device */
enum { Z_RX_READY = 0x01, Z_TX_READY = 0x02, Z_SENT_STALL = 0x04, Z_DATA_END = 0x08, Z_SETUP_END = 0x10, Z_STALL = 0x20,
       Z_RX_SERVED = 0x40, Z_END_SERVED = 0x80, Z_FLUSH = 0x100 };
/* CSR0 as host */
enum { H_RX_READY = 0x01, H_TX_READY = 0x02, H_STALLED = 0x04, H_SETUP = 0x08, H_ERROR = 0x10, H_REQUEST = 0x20, H_STATUS = 0x40,
       H_TIMEOUT = 0x80, H_FLUSH = 0x100, H_NO_PING = 0x800 };
enum { T_READY = 0x01, T_NOT_EMPTY = 0x02, T_FLUSH = 0x08, T_STALL = 0x10, T_TOGGLE = 0x40, T_MODE = 0x2000 };
enum { R_READY = 0x01, R_FLUSH = 0x10, R_STALL = 0x20, R_TOGGLE = 0x80 };
/* The PHY (ULPI 1.1) */
enum { PHY_OTG_SET = 0x0b, PHY_OTG_CLEAR = 0x0c, PHY_STATUS = 0x13, PHY_ID_PULLUP = 0x01, PHY_VBUS = 0x60, PHY_ID_HIGH = 0x10 };

static volatile uint8_t *regs;                      /* NULL: the controller is not ours */
#define R8(a) (*(volatile uint8_t *)(regs + (a)))
#define R16(a) (*(volatile uint16_t *)(regs + (a)))
#define R32(a) (*(volatile uint32_t *)(regs + (a)))

enum { ENDS = 8, ROOM = 1024 };                     /* memory for two packets of 512 bytes for each */
enum { CONNECT_MS = 3000, REQUEST_MS = 700, LEAVE_ID_MS = 20, REPORTS = 64 };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t event;                        /* as host */
static enum { NOBODY, HOST, DEVICE } role;
static uint32_t old_sysconfig, old_standby;

typedef struct End {
    bool open, stalled, busy, end;
    int packet, size, at;
    uint8_t *to; const uint8_t *from;
} End;
static End in[ENDS], out[ENDS];
static bool pulled;                                 /* wanted by port_pull() */

/* Endpoint 0 as device. ASKED and HELD: the core waits for us, since it is not told that its packet was read */
static struct {
    enum { IDLE, ASKED, SENDS, TAKES, HELD, STATUS } state;
    uint8_t setup[8], data[256]; int size, at; bool empty;      /* @empty: an empty packet has to follow */
    uint8_t *to; int address;                       /* the new one, or -1 */
} zero;

/* What the owner of the program has not heard of yet */
static struct { bool left, gone, reset, setup, zero_done; int idle; uint8_t in_done, out_done; int in_size[ENDS], out_size[ENDS]; } news;
static struct { bool there, done, handed; int address; } host;      /* @done: an interrupt of endpoint 0; @handed: the core is the device */

static void later(struct timespec *t, int ms)
{
    clock_gettime(CLOCK_MONOTONIC, t);
    t->tv_sec += ms / 1000;
    t->tv_nsec += ms % 1000 * 1000000L;
    if (t->tv_nsec >= 1000000000L) {
        t->tv_nsec -= 1000000000L;
        t->tv_sec++;
    }
}

/* With the lock. Until @what is true */
static bool wait_for(const bool *what, int ms)
{
    struct timespec t;

    later(&t, ms);
    while (!*what && regs) {
        if (pthread_cond_timedwait(&event, &lock, &t) == ETIMEDOUT) {
            break;
        }
    }
    return *what && regs;
}

static void sleep_unlocked(int ms)
{
    pthread_mutex_unlock(&lock);
    usleep(ms * 1000);
    pthread_mutex_lock(&lock);
}

/* ---- the PHY ---- */

static bool phy_wait(void)
{
    for (int i = 0; i < 1000; i++) {
        if (R8(ULPI_CONTROL) & 2) {
            R8(ULPI_CONTROL) = 0;
            return true;
        }
        usleep(1);
    }
    R8(ULPI_CONTROL) = 0;
    return false;
}

static void phy_write(int a, int v)
{
    R8(ULPI_ADDRESS) = a;
    R8(ULPI_DATA) = v;
    R8(ULPI_CONTROL) = 1;
    phy_wait();
}

static int phy_read(int a)                          /* -1: no answer */
{
    R8(ULPI_ADDRESS) = a;
    R8(ULPI_CONTROL) = 5;
    return phy_wait() ? R8(ULPI_DATA) : -1;
}

/* ---- packets ---- */

static void fifo_in(int n, const uint8_t *p, int size)      /* to the bus */
{
    uint32_t w;

    for (; size >= 4; size -= 4, p += 4) {
        memcpy(&w, p, 4);
        R32(FIFO + 4 * n) = w;
    }
    for (; size > 0; size--) {
        R8(FIFO + 4 * n) = *p++;
    }
}

static void fifo_out(int n, uint8_t *p, int size)
{
    uint32_t w;

    for (; size >= 4; size -= 4, p += 4) {
        w = R32(FIFO + 4 * n);
        memcpy(p, &w, 4);
    }
    for (; size > 0; size--) {
        *p++ = R8(FIFO + 4 * n);
    }
}

/* As many packets as the endpoint's memory takes */
static void send_more(int n)
{
    End *e = &in[n];

    R8(INDEX) = n;
    while (e->busy && !e->stalled && !(R16(TXCSR) & T_READY)) {
        int size = e->size - e->at < e->packet ? e->size - e->at : e->packet;
        fifo_in(n, e->from + e->at, size);
        R16(TXCSR) = T_MODE | T_READY;
        e->at += size;
        if (e->at == e->size && (size < e->packet || !e->end)) {
            e->busy = false;
            news.in_done |= 1 << n;
            news.in_size[n] = e->size;
        }                                           /* else one more, and be it an empty one */
    }
}

static void take_more(int n)
{
    End *e = &out[n];

    R8(INDEX) = n;
    while (e->busy && !e->stalled && (R16(RXCSR) & R_READY)) {
        int size = R16(RXCOUNT), fits = size < e->size - e->at ? size : e->size - e->at;
        fifo_out(n, e->to + e->at, fits);
        R16(RXCSR) = fits < size ? R_FLUSH : 0;
        e->at += fits;
        if (size < e->packet || e->at == e->size) {
            e->busy = false;
            news.out_done |= 1 << n;
            news.out_size[n] = e->at;
        }
    }
}

/* ---- endpoint 0 as device ---- */

static void zero_send(void)
{
    int size = zero.size - zero.at < PACKET_0 ? zero.size - zero.at : PACKET_0;
    bool last = zero.at + size == zero.size && (size < PACKET_0 || !zero.empty);

    fifo_in(0, zero.data + zero.at, size);
    zero.at += size;
    zero.state = last ? STATUS : SENDS;
    R16(TXCSR) = last ? Z_TX_READY | Z_DATA_END : Z_TX_READY;
}

static void zero_interrupt(void)
{
    int csr, n;

    R8(INDEX) = 0;
    csr = R16(TXCSR);
    if (csr & Z_SENT_STALL) {
        R16(TXCSR) = 0;
        zero.state = zero.state == ASKED ? ASKED : IDLE;
    }
    if (zero.state == STATUS) {                     /* that is over: the new address counts from here on */
        if (zero.address >= 0) {
            R8(FADDR) = zero.address;
            zero.address = -1;
        }
        zero.state = csr & Z_TX_READY ? STATUS : IDLE;
    }
    if (csr & Z_SETUP_END) {                        /* the phone has given up its request, or begun a new one */
        R16(TXCSR) = Z_END_SERVED;
        zero.state = IDLE;
        news.setup = news.zero_done = false;
        csr = R16(TXCSR);
    }
    if (zero.state == SENDS && !(csr & Z_TX_READY)) {
        zero_send();
        return;
    }
    if (!(csr & Z_RX_READY) || zero.state == ASKED || zero.state == HELD) {
        return;
    }
    n = R16(RXCOUNT);
    if (zero.state == TAKES) {
        n = n < zero.size - zero.at ? n : zero.size - zero.at;
        fifo_out(0, zero.to + zero.at, n);
        zero.at += n;
        if (n < PACKET_0 || zero.at == zero.size) {
            zero.state = HELD;                      /* the phone gets no answer before somebody has looked at it */
            news.zero_done = true;
        } else {
            R16(TXCSR) = Z_RX_SERVED;
        }
        return;
    }
    if (n != 8) {
        R16(TXCSR) = Z_RX_SERVED | Z_STALL;
        return;
    }
    fifo_out(0, zero.setup, 8);
    if (zero.setup[0] == 0 && zero.setup[1] == 5) { /* SET_ADDRESS */
        zero.address = zero.setup[2] & 0x7f;
        zero.state = STATUS;
        R16(TXCSR) = Z_RX_SERVED | Z_DATA_END;
    } else {
        zero.state = ASKED;
        news.setup = true;
    }
}

/* An answer to the request that was given to gadget_setup() last, not to one that came meanwhile */
static bool zero_open(void)
{
    if (role != DEVICE || !regs || news.setup || (zero.state != ASKED && zero.state != HELD)) {
        return false;
    }
    R8(INDEX) = 0;
    return !(R16(TXCSR) & Z_SETUP_END);             /* else the interrupt is on its way */
}

static void zero_answer(const uint8_t *data, int size, bool end)
{
    if (!zero_open()) {
        return;
    }
    if (zero.state == HELD || !(zero.setup[0] & 0x80)) {
        zero.state = STATUS;
        R16(TXCSR) = Z_RX_SERVED | Z_DATA_END;
        return;
    }
    zero.size = size < (int)sizeof(zero.data) ? size : (int)sizeof(zero.data);
    memcpy(zero.data, data, zero.size);
    zero.at = 0;
    zero.empty = end;
    R16(TXCSR) = Z_RX_SERVED;
    zero_send();
}

/* ---- usb.h: the endpoints as device ---- */

static bool ours(int endpoint) { return regs && role == DEVICE && (endpoint & 15) > 0 && (endpoint & 15) < ENDS; }

static void clear_end(int endpoint)                 /* its memory and its data toggle */
{
    int n = endpoint & 15;

    R8(INDEX) = n;
    if (endpoint & 0x80) {
        for (int i = 0; i < 3 && (R16(TXCSR) & (T_READY | T_NOT_EMPTY)); i++) {
            R16(TXCSR) = T_MODE | T_FLUSH | T_READY;
        }
        R16(TXCSR) = T_MODE | T_TOGGLE;
        in[n].busy = false;
        news.in_done &= ~(1 << n);
    } else {
        for (int i = 0; i < 3 && (R16(RXCSR) & R_READY); i++) {
            R16(RXCSR) = R_FLUSH;
        }
        R16(RXCSR) = R_TOGGLE;
        out[n].busy = false;
        news.out_done &= ~(1 << n);
    }
}

void port_open(int endpoint, int kind, int packet)
{
    int n = endpoint & 15, bits = 0;

    pthread_mutex_lock(&lock);
    if (ours(endpoint)) {
        while (8 << bits < packet) {
            bits++;
        }
        R8(INDEX) = n;
        /* Behind the 64 bytes of endpoint 0: two packets each, 0x10, so that one can go while the other is filled */
        if (endpoint & 0x80) {
            R8(TXFIFOSZ) = bits | 0x10;
            R16(TXFIFOADD) = (64 + (n - 1) * 2 * ROOM) / 8;
            R16(TXMAXP) = packet;
            in[n] = (End){ .open = true, .packet = packet };
        } else {
            R8(RXFIFOSZ) = bits | 0x10;
            R16(RXFIFOADD) = (64 + (n - 1) * 2 * ROOM + ROOM) / 8;
            R16(RXMAXP) = packet;
            out[n] = (End){ .open = true, .packet = packet };
        }
        clear_end(endpoint);
    }
    pthread_mutex_unlock(&lock);
}

void port_close(int endpoint)
{
    pthread_mutex_lock(&lock);
    if (ours(endpoint)) {
        clear_end(endpoint);
        R16(endpoint & 0x80 ? TXMAXP : RXMAXP) = 0;
        (endpoint & 0x80 ? in : out)[endpoint & 15].open = false;
    }
    pthread_mutex_unlock(&lock);
}

void port_read(int endpoint, uint8_t *to, int size)
{
    pthread_mutex_lock(&lock);
    if (!endpoint) {
        if (zero_open() && zero.state == ASKED) {
            zero.to = to;
            zero.size = size;
            zero.at = 0;
            zero.state = TAKES;
            R16(TXCSR) = Z_RX_SERVED;
        }
    } else if (ours(endpoint) && out[endpoint & 15].open) {
        End *e = &out[endpoint & 15];
        e->to = to;
        e->size = size;
        e->at = 0;
        e->busy = true;
        take_more(endpoint & 15);
    }
    pthread_mutex_unlock(&lock);
    net_wake();                                     /* it may be over already */
}

void port_write(int endpoint, const uint8_t *data, int size, bool end)
{
    pthread_mutex_lock(&lock);
    if (!endpoint) {
        zero_answer(data, size, end);
    } else if (ours(endpoint) && in[endpoint & 15].open) {
        End *e = &in[endpoint & 15];
        e->from = data;
        e->size = size;
        e->at = 0;
        e->end = end;
        e->busy = true;
        send_more(endpoint & 15);
    }
    pthread_mutex_unlock(&lock);
    net_wake();
}

void port_stall(int endpoint, bool on)
{
    int n = endpoint & 15;

    pthread_mutex_lock(&lock);
    if (!endpoint) {
        if (on && zero_open()) {
            zero.state = IDLE;
            R16(TXCSR) = Z_RX_SERVED | Z_STALL;
        }
    } else if (ours(endpoint)) {
        R8(INDEX) = n;
        if (endpoint & 0x80) {
            in[n].stalled = on;
            R16(TXCSR) = T_MODE | (on ? T_STALL : T_TOGGLE);
            send_more(n);
        } else {
            out[n].stalled = on;
            /* R_READY written as 1 changes nothing, as 0 it would drop a packet that nobody has read */
            R16(RXCSR) = (R16(RXCSR) & R_READY) | (on ? R_STALL : R_TOGGLE);
            take_more(n);
        }
    }
    pthread_mutex_unlock(&lock);
    net_wake();
}

bool port_high(void)
{
    bool high;

    pthread_mutex_lock(&lock);
    high = regs && R8(POWER) & P_HIGH;
    pthread_mutex_unlock(&lock);
    return high;
}

static void set_pull(void)
{
    if (regs && role == DEVICE) {
        R8(POWER) = P_HIGH_ENABLE | (pulled ? P_CONNECT : 0);
    }
}

void port_pull(bool on)
{
    pthread_mutex_lock(&lock);
    pulled = on;
    set_pull();
    pthread_mutex_unlock(&lock);
}

/* ---- interrupts ---- */

static void nothing_open(void)
{
    memset(in, 0, sizeof(in));
    memset(out, 0, sizeof(out));
    zero.state = IDLE;
    zero.address = -1;
    news.setup = news.zero_done = false;
    news.in_done = news.out_done = 0;
    news.idle = -1;
}

static void allow_interrupts(void)
{
    R16(INTRTXE) = 0xffff;
    R16(INTRRXE) = 0xfffe;
    R8(INTRUSBE) = 0xff & ~I_SOF;
}

static void device_interrupt(int usb, int tx, int rx)
{
    if (usb & I_RESET) {
        nothing_open();
        news.reset = true;
        allow_interrupts();                         /* the core has forgotten them */
        tx = rx = 0;                                /* they may be from before; what is new comes again */
        R8(INDEX) = 0;
        tx |= (R16(TXCSR) & Z_RX_READY) != 0;
    }
    if (usb & I_DISCONNECT || R8(DEVCTL) & D_HOST) {        /* no VBUS any more; or the phone is not the host any more */
        nothing_open();
        news.gone = true;
        return;
    }
    if (usb & (I_SUSPEND | I_RESUME)) {
        news.idle = usb & I_SUSPEND && !(usb & I_RESUME);
    } else if (news.idle == 1 && (tx | rx)) {
        news.idle = 0;
    }
    if (tx & 1) {
        zero_interrupt();
    }
    for (int n = 1; n < ENDS; n++) {
        if (tx >> n & 1 && in[n].open) {
            send_more(n);
        }
        if (rx >> n & 1 && out[n].open) {
            take_more(n);
        }
    }
}

static void host_interrupt(int usb, int tx)
{
    if (usb & I_CONNECT) {
        host.there = true;
    }
    if (usb & (I_DISCONNECT | I_VBUS) && host.there) {
        host.there = false;
        host.handed = !(R8(DEVCTL) & D_HOST);
        host.done = true;                           /* nothing more comes to who waits */
        news.left = true;
    }
    if (tx & 1) {
        host.done = true;
    }
    pthread_cond_broadcast(&event);
}

void musb_interrupt(void)
{
    pthread_mutex_lock(&lock);
    if (regs) {
        int tx = R16(INTRTX), rx = R16(INTRRX), usb = R8(INTRUSB);      /* reading clears them */
        if (role == DEVICE) {
            device_interrupt(usb, tx, rx);
        } else if (role == HOST) {
            host_interrupt(usb, tx);
        }
    }
    pthread_mutex_unlock(&lock);
    net_wake();
}

/*
 * One thing at a time: what is called may close and open everything. The order: what makes the rest worthless comes first. Not for
 * ever: a phone can send as fast as this takes it, and then nothing else in the program would have its turn. True: there may be more
 */
bool musb_report(void)
{
    for (int i = 0; i < REPORTS; i++) {
        enum { NONE, LEFT, GONE, RESET, IDLES, DONE_IN, DONE_OUT, DONE_ZERO, SETUP } what = NONE;
        uint8_t setup[8];
        int n = 0, size = 0;

        pthread_mutex_lock(&lock);
        if (news.left) {
            news.left = false;
            what = LEFT;
        } else if (news.gone) {
            news.gone = news.reset = false;
            what = GONE;
        } else if (news.reset) {
            news.reset = false;
            what = RESET;
        } else if (news.idle >= 0) {
            size = news.idle;
            news.idle = -1;
            what = IDLES;
        } else if (news.out_done) {
            for (; !(news.out_done >> n & 1); n++) {
            }
            news.out_done &= ~(1 << n);
            size = news.out_size[n];
            what = DONE_OUT;
        } else if (news.in_done) {
            for (; !(news.in_done >> n & 1); n++) {
            }
            news.in_done &= ~(1 << n);
            size = news.in_size[n];
            what = DONE_IN;
        } else if (news.zero_done) {
            news.zero_done = false;
            size = zero.at;
            what = DONE_ZERO;
        } else if (news.setup) {
            news.setup = false;
            memcpy(setup, zero.setup, 8);
            what = SETUP;
        }
        pthread_mutex_unlock(&lock);
        switch (what) {
        case NONE: return false;
        case LEFT: role_left(); break;
        case GONE: role_bus(BUS_GONE); break;
        case RESET: role_bus(BUS_RESET); break;
        case IDLES: role_bus(size ? BUS_IDLE : BUS_AWAKE); break;
        case DONE_IN: gadget_done(n | 0x80, size); break;
        case DONE_OUT: gadget_done(n, size); break;
        case DONE_ZERO: gadget_done(0, size); break;
        case SETUP: gadget_setup(setup); break;
        }
    }
    return true;
}

/* ---- the roles ---- */

void musb_open(volatile void *registers)
{
    static bool begun;
    pthread_condattr_t a;

    if (!begun) {
        begun = true;
        pthread_condattr_init(&a);
        pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
        pthread_cond_init(&event, &a);
    }
    pthread_mutex_lock(&lock);
    regs = registers;
    role = NOBODY;
    memset(&news, 0, sizeof(news));
    memset(&host, 0, sizeof(host));
    nothing_open();
    old_sysconfig = R32(OTG_SYSCONFIG);
    old_standby = R32(OTG_FORCESTDBY);
    R32(OTG_FORCESTDBY) = 0;
    R32(OTG_SYSCONFIG) = 1 << 12 | 1 << 3;          /* the wrapper does not sleep */
    R8(TESTMODE) = 0;
    R8(DEVCTL) = 0;
    allow_interrupts();
    (void)R16(INTRTX);
    (void)R16(INTRRX);
    (void)R8(INTRUSB);
    pthread_mutex_unlock(&lock);
}

void musb_close(void)
{
    pthread_mutex_lock(&lock);
    if (regs) {
        R16(INTRTXE) = R16(INTRRXE) = 0;
        R8(INTRUSBE) = 0;
        R8(POWER) = 0;
        R8(DEVCTL) = 0;
        phy_write(PHY_OTG_CLEAR, PHY_ID_PULLUP | PHY_VBUS);
        (void)R16(INTRTX);
        (void)R16(INTRRX);
        (void)R8(INTRUSB);
        R32(OTG_SYSCONFIG) = old_sysconfig;
        R32(OTG_FORCESTDBY) = old_standby;
        regs = NULL;
        role = NOBODY;
        nothing_open();
        memset(&news, 0, sizeof(news));
        news.idle = -1;
    }
    pthread_mutex_unlock(&lock);
}

/* One step of a control request. The value of CSR0 behind it, or -1 */
static int host_step(int csr)
{
    int got;

    host.done = false;
    R8(INDEX) = 0;
    R16(TXCSR) = csr;
    if (!wait_for(&host.done, REQUEST_MS) || !host.there) {
        if (regs) {
            R8(INDEX) = 0;
            R16(TXCSR) = H_FLUSH;
        }
        return -1;
    }
    R8(INDEX) = 0;
    got = R16(TXCSR);
    if (got & (H_STALLED | H_ERROR | H_TIMEOUT)) {
        R16(TXCSR) = 0;
        return -1;
    }
    return got;
}

/* Requests without data or with data from the device: there are no others here */
static int host_request(const uint8_t setup[8], uint8_t *data)
{
    int most = setup[6] | setup[7] << 8, at = 0, n, packet = PACKET_0;
    bool reads = setup[0] & 0x80 && most;

    if (!host.there) {
        return -1;
    }
    R8(INDEX) = 0;
    R8(TXFUNCADDR) = host.address;
    R8(TXHUBADDR) = R8(TXHUBPORT) = 0;
    R8(TXTYPE) = R8(POWER) & P_HIGH ? 1 << 6 : R8(DEVCTL) & D_LOW_SPEED ? 3 << 6 : 2 << 6;
    R8(TXINTERVAL) = 0;                             /* it may say NAK as long as it likes: we have a time of our own */
    fifo_in(0, setup, 8);
    if (host_step(H_SETUP | H_TX_READY) < 0) {
        return -1;
    }
    while (reads && at < most) {
        int csr = host_step(H_REQUEST);
        if (csr < 0 || !(csr & H_RX_READY)) {
            return -1;
        }
        n = R16(RXCOUNT);
        if (n > most - at) {
            R16(TXCSR) = H_FLUSH;
            return -1;
        }
        fifo_out(0, data + at, n);
        R16(TXCSR) = 0;
        at += n;
        if (n < packet) {
            break;
        }
    }
    if (reads) {
        n = host_step(H_STATUS | H_TX_READY | H_NO_PING);
    } else {
        n = host_step(H_STATUS | H_REQUEST | H_NO_PING);
        if (n >= 0) {
            R16(TXCSR) = 0;
        }
    }
    return n < 0 ? -1 : at;
}

int musb_request(const uint8_t setup[8], uint8_t *data, bool leaves)
{
    int n;

    pthread_mutex_lock(&lock);
    n = regs && role == HOST ? host_request(setup, data) : -1;
    if (n >= 0 && leaves && host.there) {
        R8(POWER) |= P_SUSPEND;                     /* before the device is gone, see the top */
    }
    pthread_mutex_unlock(&lock);
    return n;
}

bool musb_host(int *vendor, int *product)
{
    static const uint8_t DESCRIPTOR[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 }, ADDRESS[8] = { 0, 5, 1 };
    uint8_t d[18];
    bool ok = false;

    pthread_mutex_lock(&lock);
    if (regs) {
        role = HOST;
        memset(&host, 0, sizeof(host));
        phy_write(PHY_OTG_CLEAR, PHY_ID_PULLUP);
        phy_write(PHY_OTG_SET, PHY_VBUS);
        R8(POWER) = P_HIGH_ENABLE;
        R8(DEVCTL) = D_SESSION;
        ok = wait_for(&host.there, CONNECT_MS);
    }
    if (ok) {
        sleep_unlocked(100);                        /* USB 2.0, 7.1.7.3: until the plug sits */
        R8(POWER) |= P_RESET;
        sleep_unlocked(50);
        R8(POWER) &= ~P_RESET;
        sleep_unlocked(20);
        ok = host.there && host_request(DESCRIPTOR, d) == 18 && host_request(ADDRESS, NULL) == 0;
    }
    if (ok) {
        host.address = 1;
        sleep_unlocked(10);
        *vendor = d[8] | d[9] << 8;
        *product = d[10] | d[11] << 8;
    }
    news.left = false;                              /* who called knows it from the answer */
    ok = ok && host.there;
    pthread_mutex_unlock(&lock);
    return ok;
}

bool musb_device(void)
{
    int id = 0;

    pthread_mutex_lock(&lock);
    if (!regs) {
        pthread_mutex_unlock(&lock);
        return false;
    }
    nothing_open();
    if (role != HOST || !host.handed) {
        R8(DEVCTL) = 0;
        role = NOBODY;
        phy_write(PHY_OTG_SET, PHY_ID_PULLUP);
        sleep_unlocked(LEAVE_ID_MS);
        id = phy_read(PHY_STATUS);
        if (id < 0 || !(id & PHY_ID_HIGH)) {
            phy_write(PHY_OTG_CLEAR, PHY_ID_PULLUP);
            pthread_mutex_unlock(&lock);
            say("USB: this port cannot be a device: %s", id < 0 ? "its PHY does not answer" : "its ID signal is low");
            return false;
        }
        phy_write(PHY_OTG_SET, PHY_VBUS);           /* the phone is fed by the radio in both roles */
        role = DEVICE;
        set_pull();
        R8(DEVCTL) = D_SESSION;
    } else {
        role = DEVICE;
        set_pull();
    }
    allow_interrupts();
    pthread_mutex_unlock(&lock);
    say("USB: the port is a device now, %s", id ? "its ID signal is high" : "handed over by the phone");
    return true;
}
