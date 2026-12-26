/*
 * The radio's USB port between two owners: the stock USB program io-usb, which knows only the host's role, and us (musb.c).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Without a phone the port is io-usb's, and sticks and all else work as ever. A phone is found and first asked through it too, like
 * any program of the radio does (libusbdi). Only when the phone can change roles, and shall, is the controller taken:
 *   - "umount" of its driver ends that one alone; the other controller and its devices go on. For the radio's programs the
 *     phone is unplugged then. VBUS goes for a moment, and the phone is found again, now by us.
 *   - Afterwards io-usb loads the driver again ("mount" to its own name, with the options from the radio's start), with one more
 *     option: "nodma". Without that the radio's kernel stopped, see musb.c. So a stick costs more processor time
 *     from then on until the radio starts again.
 * Both only when no other program is at the phone. What io-usb keeps for such a program it never frees after "umount", and when that has
 * happened some 16 times it takes no more devices at this port, until the radio starts again. So the radio's enum-usb gets its time to
 * look at a new phone, and the drivers for an iPod are ended first.
 * A thread of its own does all of this, since it takes up to some seconds; the rest hears of it from port_poll().
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/neutrino.h>
#include <sys/usb100.h>
#include <sys/usbdi.h>
#include "musb.h"

enum { REGISTERS = 0x480ab000, SIZE = 0x1000, INTERRUPT_NUMBER = 92 };
enum { IO_RIGHTS = 1 };                             /* _NTO_TCTL_IO of QNX 6.5; the headers of 6.6 have another number for that name */
enum { PRIORITY = 21, LOOK_MS = 100, STOCK_MS = 700, SETTLE_MS = 1000, FREE_MS = 200, FREE_STEPS = 15, APPLE = 0x05ac, CHANGE_ROLES = 0x51 };
static const char SERVER[] = "/dev/io-usb/io-usb", DRIVER[] = "/dev/io-usb/devu-omap3530-mg.so", LIBRARY[] = "devu-omap3530-mg.so",
                  OPTIONS[] = "ioport=0x480ab000,irq=92,ctrl_noping,nodma", CONTROLLER[] = "OMAP3530";

/* ---- what the main loop hears ---- */

typedef struct News { enum { FOUND, LEFT, ANSWER, CANNOT, SOCKET } kind; int vendor, product, size; uint8_t data[8]; } News;
enum { MOST = 16 };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t change = PTHREAD_COND_INITIALIZER;
static News news[MOST];
static int first, count;

static void hand_on(News n)
{
    pthread_mutex_lock(&lock);
    if (count < MOST) {
        news[(first + count++) % MOST] = n;
    }
    pthread_mutex_unlock(&lock);
    net_wake();
}

int port_poll(void)
{
    for (;;) {
        News n;
        bool some;
        pthread_mutex_lock(&lock);
        if ((some = count > 0)) {
            n = news[first];
            first = (first + 1) % MOST;
            count--;
        }
        pthread_mutex_unlock(&lock);
        if (!some) {
            break;
        }
        switch (n.kind) {
        case FOUND: role_found(n.vendor, n.product); break;
        case LEFT: role_left(); break;
        case ANSWER: role_answer(n.data, n.size); break;
        case CANNOT: role_bus(BUS_GONE); break;
        case SOCKET: radio_state("socket"); break;
        }
    }
    return musb_report() ? 0 : -1;
}

/* ---- what the main loop wants ---- */

static struct { bool ask, turn, device, end, again; uint8_t setup[8]; } wish;

void port_turn(bool device)
{
    pthread_mutex_lock(&lock);
    wish.turn = true;
    wish.device = device;
    pthread_cond_signal(&change);
    pthread_mutex_unlock(&lock);
}

void port_again(void)
{
    pthread_mutex_lock(&lock);
    wish.again = true;
    pthread_cond_signal(&change);
    pthread_mutex_unlock(&lock);
}

void port_ask(const uint8_t setup[8])
{
    pthread_mutex_lock(&lock);
    wish.ask = true;
    memcpy(wish.setup, setup, 8);
    pthread_cond_signal(&change);
    pthread_mutex_unlock(&lock);
}

/* ---- the phone while the port is io-usb's ---- */

static struct usbd_connection *usb;
static bool taken;                                  /* the port is ours, or about to be: what io-usb says of it is no news */
/* @count: so many came; the next may come unseen. @since: when the last one came */
static struct { bool there; int count; int64_t since; usbd_device_instance_t at; } phone;

/* These two come from a thread of libusbdi, which must not wait */
static void inserted(struct usbd_connection *c, usbd_device_instance_t *i)
{
    if (i->ident.vendor != APPLE || i->iface != 0) {
        return;                                     /* not ours */
    }
    pthread_mutex_lock(&lock);
    phone.there = true;
    phone.count++;
    phone.since = clock_ms();
    phone.at = *i;
    pthread_cond_signal(&change);
    pthread_mutex_unlock(&lock);
}

static void removed(struct usbd_connection *c, usbd_device_instance_t *i)
{
    bool ours;

    pthread_mutex_lock(&lock);
    ours = phone.there && phone.at.path == i->path && phone.at.devno == i->devno && phone.at.generation == i->generation;
    phone.there = phone.there && !ours;
    ours = ours && !taken;
    pthread_mutex_unlock(&lock);
    if (ours) {
        hand_on((News){ .kind = LEFT });
    }
}

/* The size of the answer; -1: none; HELD: another program of the radio has the phone, as its iPod */
enum { HELD = -2 };

static int stock_request(usbd_device_instance_t *at, const uint8_t s[8], uint8_t data[8])
{
    struct usbd_device *dev = NULL;
    struct usbd_pipe *pipe = NULL;
    struct usbd_urb *urb = usbd_alloc_urb(NULL);
    int size = s[6] | s[7] << 8, got = -1;
    uint8_t *memory = usbd_alloc(size + 1);
    _Uint32t status = 0, n = 0;
    int e = usbd_attach(usb, at, 0, &dev);

    if (e) {
        say("USB: the phone is not ours: %s", strerror(e));
        got = e == EBUSY ? HELD : -1;
    } else if (urb && memory && size <= 8 && !usbd_open_pipe(dev, (usbd_descriptors_t *)usbd_device_descriptor(dev, NULL), &pipe)) {
        usbd_setup_vendor(urb, URB_DIR_IN, s[1], USB_TYPE_VENDOR | USB_RECIPIENT_DEVICE, s[2] | s[3] << 8, s[4] | s[5] << 8, memory, size);
        if (!usbd_io(urb, pipe, NULL, NULL, STOCK_MS) && !usbd_urb_status(urb, &status, &n) && n <= (_Uint32t)size) {
            memcpy(data, memory, got = n);
        }
    }
    if (pipe) {
        usbd_close_pipe(pipe);
    }
    if (dev) {
        usbd_detach(dev);
    }
    if (memory) {
        usbd_free(memory);
    }
    if (urb) {
        usbd_free_urb(urb);
    }
    return got;
}

/*
 * A phone can change roles only at this controller, and only without a hub before it: a hub passes no host on. Elsewhere it is asked
 * only whether it could, so that the user can be told of the other socket. False: the other receiver has a phone, not now
 */
static bool look_at(usbd_device_instance_t *i)
{
    static const uint8_t can_you[8] = { 0xc0, 0x53, 0, 0, 0, 0, 4 }, yes[4] = { 1 };
    usbd_hcd_info_t info;
    usbd_bus_topology_t t;
    uint8_t data[8];
    bool here;

    memset(&info, 0, sizeof(info));
    memset(&t, 0, sizeof(t));
    here = !usbd_hcd_ext_info(usb, i->path, &info) && !strncmp(info.controller, CONTROLLER, sizeof(info.controller));
    if (!here) {
        say("USB: a phone at the other controller, which is always the host");
    } else if (usbd_topology_ext(usb, i->path, &t) || i->devno >= 64) {
        say("USB: a phone, but io-usb does not say where: left alone");
        return true;
    } else if (config.verbose || t.ports[i->devno].upstream_devno) {
        say("USB: a phone, device %d at port %d of device %d", i->devno, t.ports[i->devno].upstream_port, t.ports[i->devno].upstream_devno);
    }
    if (!here || t.ports[i->devno].upstream_devno) {
        if (stock_request(i, can_you, data) == 4 && !memcmp(data, yes, 4)) {
            hand_on((News){ .kind = SOCKET });
        }
        return true;
    }
    if (!turn_take()) {
        return false;
    }
    hand_on((News){ .kind = FOUND, .vendor = i->ident.vendor, .product = i->ident.device });
    return true;
}

/* ---- taking the controller, and giving it back ---- */

static volatile void *registers;                   /* NULL: the port is not ours */
static bool found;                                  /* as host we have the phone that io-usb had */
static volatile bool listening;
static pthread_t listener;

static void *interrupts(void *unused)
{
    struct sigevent e;
    int id;

    ThreadCtl(IO_RIGHTS, 0);
    SIGEV_INTR_INIT(&e);
    if ((id = InterruptAttachEvent(INTERRUPT_NUMBER, &e, 0)) == -1) {
        say("USB: no interrupt: %s", strerror(errno));
        return NULL;
    }
    while (listening) {
        uint64_t most = LOOK_MS * 1000000ull;       /* also to see that it is over */
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &most, NULL);
        if (!InterruptWait(0, NULL)) {
            musb_interrupt();
            InterruptUnmask(INTERRUPT_NUMBER, id);
        }
    }
    InterruptDetach(id);
    return NULL;
}

static bool driver_there(void) { return !access(DRIVER, F_OK); }

static void load_driver(void)
{
    if (mount(LIBRARY, SERVER, _MFLAG_OCB, "io-usb", OPTIONS, -1) || !driver_there()) {
        say("USB: io-usb does not take the port back: %s", strerror(errno));
    }
}

static bool take(void)
{
    void *m;

    pthread_mutex_lock(&lock);
    taken = true;
    pthread_mutex_unlock(&lock);
    if (driver_there() && umount(DRIVER, 0)) {
        say("USB: io-usb keeps the port: %s", strerror(errno));
        return false;
    }
    m = mmap_device_memory(NULL, SIZE, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, REGISTERS);
    if (m == MAP_FAILED) {
        say("USB: no registers: %s", strerror(errno));
        return false;
    }
    registers = m;
    musb_open(registers);
    listening = true;
    if (pthread_create(&listener, NULL, interrupts, NULL)) {
        listening = false;
        return false;
    }
    say("USB: the port is ours");
    return true;
}

static void give_back(void)
{
    if (registers) {
        musb_close();
        if (listening) {
            listening = false;
            pthread_join(listener, NULL);
        }
        munmap_device_memory((void *)registers, SIZE);
        registers = NULL;
        found = false;
    }
    pthread_mutex_lock(&lock);
    taken = phone.there = false;                    /* io-usb finds it again */
    pthread_mutex_unlock(&lock);
    if (!driver_there()) {
        load_driver();
        say("USB: the port is io-usb's again");
    }
}

/* ---- the thread ---- */

/* Nobody else is at the phone any more. False: it has gone meanwhile */
static bool settled(usbd_device_instance_t *at)
{
    bool there, old;
    int64_t since;

    pthread_mutex_lock(&lock);
    since = phone.since;
    pthread_mutex_unlock(&lock);
    old = clock_ms() >= since + SETTLE_MS;          /* it has waited for its turn, or for "start again" */
    while (clock_ms() < since + SETTLE_MS) {
        usleep(20000);
    }
    if (old) {
        radio_free(at->path, at->devno);
        for (int i = 0; i < FREE_STEPS; i++) {      /* they take their time */
            struct usbd_device *dev;
            int e;

            usleep(FREE_MS * 1000);
            if (!(e = usbd_attach(usb, at, 0, &dev))) {
                usbd_detach(dev);
            }
            if (e != EBUSY) {
                break;
            }
        }
    }
    pthread_mutex_lock(&lock);
    there = phone.there && phone.since == since;
    pthread_mutex_unlock(&lock);
    return there;
}

static void answer(const uint8_t setup[8], usbd_device_instance_t *at, bool there)
{
    News n = { .kind = ANSWER, .size = -1 };
    int vendor = 0, product = 0;

    if (!registers && setup[0] & 0x80) {            /* a question: the phone may stay what it is */
        n.size = there ? stock_request(at, setup, n.data) : -1;
        if (n.size != HELD) {
            hand_on(n);
            return;
        }                                           /* it has waited for its turn. Without the driver nobody has it, and we ask */
    }
    if (!registers && there && settled(at) && take()) {
        found = musb_host(&vendor, &product);
        if (!found) {
            say("USB: the phone is not found again");
        } else if (vendor != (int)at->ident.vendor || product != (int)at->ident.device) {
            say("USB: %04x:%04x is not the phone that was there", vendor, product);
            found = false;
        }
    }
    n.size = registers && found ? musb_request(setup, n.data, setup[1] == CHANGE_ROLES) : -1;
    hand_on(n);
}

static void *owner(void *unused)
{
    bool device = false;                            /* our role */
    int seen = 0;                                   /* the number of the phone that was looked at last */
    bool not_yet = false;                           /* it is a phone for us, but not our turn */

    for (;;) {
        typeof(wish) w;
        usbd_device_instance_t at;
        bool there;
        int number;

        pthread_mutex_lock(&lock);
        if (not_yet) {                              /* the other receiver ends its session some time */
            struct timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            t.tv_sec++;
            while (!wish.ask && !wish.turn && !wish.end && !wish.again && !pthread_cond_timedwait(&change, &lock, &t)) {
            }
            not_yet = false;
        }
        while (!wish.ask && !wish.turn && !wish.end && !wish.again && (taken || !phone.there || phone.count == seen)) {
            pthread_cond_wait(&change, &lock);
        }
        if (wish.again) {
            seen = 0;
            wish.again = false;
        }
        w = wish;
        wish.ask = wish.turn = false;
        there = phone.there;
        number = phone.count;
        at = phone.at;
        pthread_mutex_unlock(&lock);
        if (w.end) {
            give_back();
            say("the end");
            exit(0);
        }
        if (w.turn && w.device && !device) {
            device = true;
            if ((!registers && !take()) || !musb_device()) {
                hand_on((News){ .kind = CANNOT });
            }
        } else if (w.turn && !w.device && taken) {
            device = false;
            give_back();
            there = false;
        }
        if (w.turn && !w.device) {
            turn_leave();
        }
        if (w.ask) {
            answer(w.setup, &at, there);
        }
        if (there && number != seen && !taken) {
            if (look_at(&at)) {
                seen = number;
            } else {
                not_yet = true;
            }
        }
    }
    return NULL;
}

/* Whoever stops this program gets the port back */
static sem_t stop;

static void on_signal(int number) { sem_post(&stop); }

static void *signals(void *unused)
{
    while (sem_wait(&stop)) {
    }
    pthread_mutex_lock(&lock);
    wish.end = true;
    pthread_cond_signal(&change);
    pthread_mutex_unlock(&lock);
    return NULL;
}

bool net_start(const char *where)
{
    static usbd_device_ident_t apple = { APPLE, USBD_CONNECT_WILDCARD, USBD_CONNECT_WILDCARD, USBD_CONNECT_WILDCARD, USBD_CONNECT_WILDCARD };
    static usbd_funcs_t funcs = { _USBDI_NFUNCS, inserted, removed, NULL };
    usbd_connect_parm_t p = { .path = where, .vusb = USB_VERSION, .vusbd = USBD_VERSION, .ident = &apple, .funcs = &funcs,
                              .connect_wait = USBD_CONNECT_WAIT };
    struct sched_param s = { .sched_priority = PRIORITY };
    pthread_attr_t a;
    pthread_t t;
    int e;

    sem_init(&stop, 0, 0);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    ThreadCtl(IO_RIGHTS, 0);
    if (!driver_there()) {                          /* somebody took it and was killed */
        say("USB: the port has no driver: loaded again");
        load_driver();
    }
    if ((e = usbd_connect(&p, &usb))) {
        say("no connection to the USB program: %s", strerror(e));
        return false;
    }
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_RR);
    pthread_attr_setschedparam(&a, &s);
    if (pthread_create(&t, NULL, signals, NULL) || !net_usb_start(config.only_device) || pthread_create(&t, &a, owner, NULL)) {
        return false;
    }
    return true;
}

/* Nothing to wait for but net_wake() */
int net_files(struct pollfd *p, int most) { return 0; }
void net_take(const struct pollfd *p, int count) { }
