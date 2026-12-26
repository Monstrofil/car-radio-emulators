/*
 * Phones on the radio's USB: into the accessory mode, then a session over the two bulk pipes.
 * The accessory protocol is Google's published one: https://source.android.com/docs/core/interaction/accessories/aoa
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/usb100.h>
#include <sys/usbdi.h>
#include "aa.h"

enum { APPLE = 0x05ac, GOOGLE = 0x18d1, ACCESSORY = 0x2d00, ACCESSORY_LAST = 0x2d05 };
enum { AOA_VERSION = 51, AOA_STRING = 52, AOA_START = 53 };
/* After a goodbye the phone may leave the accessory mode by itself. Back at the same port so soon nobody has plugged it in anew */
enum { SAME_PHONE_SECONDS = 3, BROKEN_MOST = 3, LONG_SESSION = 60 };
/* How long a phone may take to come back in the accessory mode, or after a reset: 10 s is a guess, the stand-in needs half a second */
enum { STEP_US = 200000, BACK_STEPS = 50 };
enum { BUSY_STEPS = 25 };       /* how often to ask for a device that a program of the radio has just now */
#define WAITS "/tmp/aa-waits"   /* for ../platform/later.c: we see each phone that comes */
enum { READ_SIZE = 0x4000, WRITE_SIZE = 0x5000, CONTROL_MS = 2000, WRITE_MS = 10000 };

static struct {
    struct usbd_connection *bus;
    pthread_mutex_t lock;
    pthread_cond_t news;
    usbd_device_instance_t wait[8];     /* came, not looked at yet */
    int waiting;
    bool not_yet;                       /* they are phones, and the other receiver has one: see turn.c */
    usbd_device_instance_t held;        /* the last one of them */
    usbd_device_instance_t phone;       /* in the session, or left after one */
    struct usbd_pipe *in, *out;
    bool running, gone;
    usbd_device_instance_t asked;       /* a phone that is to go and come back */
    int missing;                        /* it has gone, and is waited for: in steps of STEP_US */
    volatile bool stop;                 /* the session has to end */
    bool left, again;                   /* a phone without a session is still there; it is to have one */
    bool later;                         /* it is to have one, but the last has not ended yet */
    int tries;                          /* sessions that went wrong, one after the other */
    bool trying;                        /* there is a pause before the next */
    time_t gone_at;                     /* when the phone went */
    int left_path;
    bool said_goodbye;
    time_t left_at;
} u = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER };

/* Seconds. Not the time of day, which the radio sets some time after its start */
static time_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

static bool same(const usbd_device_instance_t *a, const usbd_device_instance_t *b)
{
    return a->path == b->path && a->devno == b->devno && a->generation == b->generation;
}

/* The two callbacks come from a thread of libusbdi, which must not wait */
static void inserted(struct usbd_connection *c, usbd_device_instance_t *i)
{
    if (i->ident.vendor == APPLE) {
        return;                         /* never opened, not even for a look: the radio's iPod programs and ../carplay want it */
    }
    if (platform.verbose) {
        say("USB: %s %d:%d.%d %04x:%04x, interface %d", "came", i->path, i->devno, i->generation, i->ident.vendor, i->ident.device, i->iface);
    }
    pthread_mutex_lock(&u.lock);
    if (i->iface == 0 && u.waiting < 8) {
        u.wait[u.waiting++] = *i;
        u.not_yet = false;
        pthread_cond_signal(&u.news);
    }
    pthread_mutex_unlock(&u.lock);
}

static void removed(struct usbd_connection *c, usbd_device_instance_t *i)
{
    if (platform.verbose) {
        say("USB: %s %d:%d.%d %04x:%04x, interface %d", "went", i->path, i->devno, i->generation, i->ident.vendor, i->ident.device, i->iface);
    }
    pthread_mutex_lock(&u.lock);
    for (int k = u.waiting; k-- > 0; ) {
        if (same(&u.wait[k], i)) {
            memmove(u.wait + k, u.wait + k + 1, (--u.waiting - k) * sizeof(*u.wait));
        }
    }
    if (same(&u.held, i)) {                 /* the next device at this socket can have the same numbers, and need be no phone */
        memset(&u.held, 0, sizeof(u.held));
    }
    if (same(&u.asked, i)) {
        memset(&u.asked, 0, sizeof(u.asked));
        u.missing = 1;
        pthread_cond_signal(&u.news);
    }
    if (!u.gone && same(&u.phone, i)) {
        u.gone_at = now();
        u.gone = true;                  /* perhaps a little after a transfer has failed, and the session is over */
        u.left = u.again = false;
        if (u.running) {
            usbd_abort_pipe(u.in);
            usbd_abort_pipe(u.out);
        } else if (u.trying || (u.tries && now() - u.left_at < SAME_PHONE_SECONDS)) {
            u.missing = 1;              /* by itself, after a session that went wrong: see went() */
        } else if (!u.missing) {        /* otherwise accessory_session() says it when all is closed */
            show_state("unplugged");
        }
    }
    pthread_mutex_unlock(&u.lock);
}

/* ---- transfers ---- */

/*
 * usbd_io() of this radio waits for the end of a transfer on the control pipe, and then calls nobody back. On every other
 * pipe it returns at once, also without a callback: the block is still in use then.
 */
static void transferred(struct usbd_urb *urb, struct usbd_pipe *pipe, void *done)
{
    sem_post(done);
}

/* For bulk pipes: starts what @urb was set up for and waits until it is over. The number of bytes, or -1 with errno */
static int transfer(struct usbd_urb *urb, struct usbd_pipe *pipe, _Uint32t milliseconds)
{
    _Uint32t status = 0, n = 0;
    sem_t done;
    int e;

    sem_init(&done, 0, 0);
    e = usbd_io(urb, pipe, transferred, &done, milliseconds);
    if (!e) {
        while (sem_wait(&done)) {
        }
        e = usbd_urb_status(urb, &status, &n);
    }
    sem_destroy(&done);
    errno = e;
    return e ? -1 : (int)n;
}

/* ---- accessory mode ---- */

static int request(struct usbd_pipe *pipe, struct usbd_urb *urb, int number, int index, const char *text, uint8_t *answer)
{
    int size = text ? strlen(text) + 1 : answer ? 2 : 0, e;
    uint8_t *data = usbd_alloc(size ? size : 1);
    _Uint32t status = 0, n = 0;

    if (!data) {
        return ENOMEM;
    }
    memset(data, 0, size);
    if (text) {
        memcpy(data, text, size);
    }
    usbd_setup_vendor(urb, answer ? URB_DIR_IN : size ? URB_DIR_OUT : URB_DIR_NONE, number,
                      USB_TYPE_VENDOR | USB_RECIPIENT_DEVICE, 0, index, data, size);
    e = usbd_io(urb, pipe, NULL, NULL, CONTROL_MS);
    if (!e && answer) {
        /* A device that does not know the request may say nothing instead of refusing it */
        e = usbd_urb_status(urb, &status, &n);
        e = e ? e : n < size ? ENOTSUP : 0;
        memcpy(answer, data, size);
    }
    usbd_free(data);
    return e;
}

/* Is it worth asking? A phone shows an interface for pictures (MTP) or one of its maker; sticks and hubs do not */
static bool may_be_phone(struct usbd_device *dev, const usbd_device_instance_t *i)
{
    usbd_interface_descriptor_t *d = usbd_interface_descriptor(dev, i->config, i->iface, i->alternate, NULL);
    int class = d ? d->bInterfaceClass : -1;

    if (platform.verbose) {
        say("USB device %04x:%04x, configuration %d, interface class %d", i->ident.vendor, i->ident.device, i->config, class);
    }
    return i->ident.vendor == GOOGLE || class == 6 || class == 0xff;
}

static bool is_accessory(const usbd_device_instance_t *i)
{
    return i->ident.vendor == GOOGLE && i->ident.device >= ACCESSORY && i->ident.device <= ACCESSORY_LAST;
}

/* It will go, and come back */
static void expect(const usbd_device_instance_t *i)
{
    pthread_mutex_lock(&u.lock);
    u.asked = *i;
    u.missing = 0;
    show_state("found");
    pthread_mutex_unlock(&u.lock);
}

static void leave(const usbd_device_instance_t *i, const char *state, bool again);

static void ask_for_accessory(struct usbd_device *dev, const usbd_device_instance_t *i)
{
    /* the first two are what the app is registered for */
    static const char *const names[] = { "Android", "Android Auto", "Android Auto", "2.0.1", "https://www.android.com/auto/", "1" };
    struct usbd_pipe *pipe;
    struct usbd_urb *urb = usbd_alloc_urb(NULL);
    uint8_t version[2] = { 0 };
    int e = usbd_open_pipe(dev, (usbd_descriptors_t *)usbd_device_descriptor(dev, NULL), &pipe);

    if (e || !urb) {
        say("control pipe: %s", strerror(e));
        turn_leave();
    } else {
        e = request(pipe, urb, AOA_VERSION, 0, NULL, version);
        if (e || !(version[0] | version[1])) {
            say("no Android phone, or one without accessory mode: %s", strerror(e));
            turn_leave();
        } else {
            say("the phone knows accessory protocol %d", version[0] | version[1] << 8);
            expect(i);
            for (int n = 0; !e && n < 6; n++) {
                e = request(pipe, urb, AOA_STRING, n, names[n], NULL);
            }
            e = e ? e : request(pipe, urb, AOA_START, 0, NULL, NULL);
            say("asked for accessory mode: %s", strerror(e));
            if (e) {
                leave(i, "refused", false);
            }
        }
        usbd_close_pipe(pipe);
    }
    if (urb) {
        usbd_free_urb(urb);
    }
}

static bool knows_accessory(struct usbd_device *dev)
{
    struct usbd_pipe *pipe;
    struct usbd_urb *urb = usbd_alloc_urb(NULL);
    uint8_t version[2] = { 0 };
    bool yes = false;

    if (urb && !usbd_open_pipe(dev, (usbd_descriptors_t *)usbd_device_descriptor(dev, NULL), &pipe)) {
        yes = !request(pipe, urb, AOA_VERSION, 0, NULL, version) && (version[0] | version[1]);
        usbd_close_pipe(pipe);
    }
    if (urb) {
        usbd_free_urb(urb);
    }
    return yes;
}

/* While a phone waited for its turn the radio has started its driver for the files of a phone (see ../platform/later.c), which keeps it */
static void end_driver(const usbd_device_instance_t *i)
{
    char device[16];

    snprintf(device, sizeof(device), "%02x:%02x", i->path, i->devno);
    control_run("free", device);
}

/* ---- the session's pipes ---- */

typedef struct UsbLink {
    Link link;
    struct usbd_urb *in, *out;
    uint8_t *from, *to;                 /* memory that the USB controller reaches */
} UsbLink;

static int usb_read(Link *link, uint8_t *data, int size)
{
    UsbLink *l = (UsbLink *)link;
    int n;

    do {
        if (u.gone || u.stop) {
            return 0;
        }
        usbd_setup_bulk(l->in, URB_DIR_IN | URB_SHORT_XFER_OK, l->from, size < READ_SIZE ? size : READ_SIZE);
        n = transfer(l->in, u.in, USBD_TIME_INFINITY);
    } while (!n);
    if (n < 0) {
        if (!u.gone && !u.stop) {
            say("USB read: %s", strerror(errno));
        }
        return 0;
    }
    memcpy(data, l->from, n);
    return n;
}

static bool usb_transfer(UsbLink *l, const uint8_t *data, int size)
{
    memcpy(l->to, data, size);
    usbd_setup_bulk(l->out, URB_DIR_OUT, l->to, size);
    if (u.gone || transfer(l->out, u.out, WRITE_MS) != size) {
        if (!u.gone) {
            say("USB write: %s", strerror(errno));
        }
        return false;
    }
    return true;
}

static bool usb_write(Link *link, const uint8_t *data, int size)
{
    /* A transfer ends for the phone with a packet that is not full: so never send one that is a multiple of 512 */
    for (int n; size > 0; data += n, size -= n) {
        n = size > WRITE_SIZE ? WRITE_SIZE - 1 : size % 512 ? size : size - 1;
        if (!usb_transfer((UsbLink *)link, data, n)) {
            return false;
        }
    }
    return true;
}

static void usb_stop(Link *link)
{
    pthread_mutex_lock(&u.lock);
    if (u.running && !u.gone) {
        u.stop = true;
        usbd_abort_pipe(u.in);
        usbd_abort_pipe(u.out);
    }
    pthread_mutex_unlock(&u.lock);
}

/* It stays plugged in, without a session. @state: for the page; @again: it is to have another session at once */
static void leave(const usbd_device_instance_t *i, const char *state, bool again)
{
    pthread_mutex_lock(&u.lock);
    if (!same(&u.phone, i)) {
        u.gone = false;
    }
    u.phone = *i;                                   /* also if the numbers are the same, the rest may be another */
    memset(&u.asked, 0, sizeof(u.asked));
    u.missing = 0;
    u.left = !u.gone;
    u.again = u.left && (again || u.later);
    u.later = false;
    u.left_path = i->path;
    u.left_at = now();
    if (u.gone) {
        show_state("unplugged");
    } else if (!u.again) {                          /* else begin_again() says so */
        show_state(state);
    }
    pthread_mutex_unlock(&u.lock);
}

/* What went wrong may go well the next time, but not for ever */
static void after_session(const usbd_device_instance_t *i, End end, bool ran, bool was_long)
{
    bool again, gone;

    pthread_mutex_lock(&u.lock);
    u.tries = was_long || end == END_GOODBYE ? 0 : u.tries;
    again = u.trying = end == END_BROKEN && ++u.tries <= BROKEN_MOST;
    pthread_mutex_unlock(&u.lock);
    if (again) {
        say("another try, %d of %d", u.tries, BROKEN_MOST);
        sleep(2);
    }
    pthread_mutex_lock(&u.lock);
    u.trying = false;
    gone = u.gone && u.tries;
    if (gone) {                                     /* it comes back by itself, or link_loop() says that it does not */
        u.missing = 1;
        show_state(again ? "found" : ran ? "ended" : "refused");
    }
    pthread_mutex_unlock(&u.lock);
    if (gone) {
        return;
    }
    u.said_goodbye = end == END_GOODBYE;
    leave(i, end == END_GOODBYE || ran ? "ended" : "refused", again);
}

/* With u.lock held: the phone went during a session. Before that had really begun it need not be the user who pulled the cable:
   a phone that does not like this radio may go by itself, come back as a telephone, and so on for ever */
static void went(void)
{
    if (show_runs()) {
        u.tries = 0;
        show_state("unplugged");
    } else {
        say("the phone went before the session had begun, %d of %d", ++u.tries, BROKEN_MOST + 1);
        u.missing = 1;
        show_state("found");
    }
}

void link_again(void)
{
    pthread_mutex_lock(&u.lock);
    u.again = u.left;
    u.later = !u.left;
    u.tries = 0;
    pthread_cond_signal(&u.news);
    pthread_mutex_unlock(&u.lock);
}

static void accessory_session(struct usbd_device *dev, const usbd_device_instance_t *i)
{
    UsbLink l = { .link = { usb_read, usb_write, usb_stop } };
    time_t since = now();
    End end = END_BROKEN;
    bool gone = false;
    struct usbd_pipe *in = NULL, *out = NULL;
    usbd_descriptors_t *d;
    struct usbd_desc_node *node = NULL;

    pthread_mutex_lock(&u.lock);
    memset(&u.asked, 0, sizeof(u.asked));           /* it is here */
    if (!u.gone) {
        show_state("connecting");
    }
    pthread_mutex_unlock(&u.lock);
    if (usbd_select_config(dev, i->config) || usbd_select_interface(dev, i->iface, i->alternate)) {
        say("the accessory's configuration: %s", strerror(errno));
    }
    usbd_interface_descriptor(dev, i->config, i->iface, i->alternate, &node);
    for (int n = 0; node && (d = usbd_parse_descriptors(dev, node, USB_DESC_ENDPOINT, n, NULL)); n++) {
        if ((d->endpoint.bmAttributes & 3) == 2) {
            struct usbd_pipe **p = d->endpoint.bEndpointAddress & 0x80 ? &in : &out;
            if (!*p && usbd_open_pipe(dev, d, p)) {
                say("a pipe does not open: %s", strerror(errno));
            }
        }
    }
    l.in = usbd_alloc_urb(NULL);
    l.out = usbd_alloc_urb(NULL);
    l.from = usbd_alloc(READ_SIZE);
    l.to = usbd_alloc(WRITE_SIZE);
    if (in && out && l.in && l.out && l.from && l.to) {
        pthread_mutex_lock(&u.lock);
        u.in = in;
        u.out = out;
        u.stop = u.left = u.again = u.later = false;
        u.running = true;
        pthread_mutex_unlock(&u.lock);
        say("a phone in accessory mode");
        end = session_run(&l.link);
        for (int n = 0; end == END_GONE && n < 10 && !u.gone; n++) {    /* a transfer fails a little before removed() is called */
            usleep(100000);
        }
        pthread_mutex_lock(&u.lock);
        u.running = false;
        gone = u.gone;
        if (gone) {
            went();
        }
        pthread_mutex_unlock(&u.lock);
    } else {
        say("the accessory has no pair of bulk pipes, or there is no memory for them");
    }
    if (in) {
        usbd_abort_pipe(in);
        usbd_close_pipe(in);
    }
    if (out) {
        usbd_abort_pipe(out);
        usbd_close_pipe(out);
    }
    if (l.in) usbd_free_urb(l.in);
    if (l.out) usbd_free_urb(l.out);
    if (l.from) usbd_free(l.from);
    if (l.to) usbd_free(l.to);
    if (!gone) {
        after_session(i, end, show_runs(), now() - since > LONG_SESSION);
    }
}

static bool just_left(const usbd_device_instance_t *i)
{
    return u.said_goodbye && i->path == u.left_path && now() - u.left_at < SAME_PHONE_SECONDS;
}

/* Has this telephone been tried often enough? One that the user has plugged in begins anew: it was not awaited, and was away longer
   than one takes that only leaves the accessory mode */
static bool enough(const usbd_device_instance_t *i)
{
    bool so;

    pthread_mutex_lock(&u.lock);
    if (!u.missing && !same(&u.asked, i) && !(i->path == u.phone.path && now() - u.gone_at < SAME_PHONE_SECONDS)) {
        u.tries = 0;
    }
    so = u.tries > BROKEN_MOST;
    pthread_mutex_unlock(&u.lock);
    if (so) {
        say("USB device %04x:%04x: no more tries until the user wants it", i->ident.vendor, i->ident.device);
    }
    return so;
}

/* False: it is a phone, and it is not our turn. Until then it is an ordinary device */
static bool look_at(usbd_device_instance_t *i)
{
    bool ours = true, waited = same(&u.held, i);
    struct usbd_device *dev;
    int e;

    if (waited) {
        if (!turn_take()) {
            return false;
        }
        end_driver(i);
    }
    e = usbd_attach(u.bus, i, 0, &dev);

    for (int n = 0; e == EBUSY && n < BUSY_STEPS; n++) {
        usleep(STEP_US);
        e = usbd_attach(u.bus, i, 0, &dev);
    }
    if (e) {
        say("USB device %04x:%04x: %s", i->ident.vendor, i->ident.device, strerror(e));
        if (waited && e != EBUSY) {
            turn_leave();
        } else if (waited || is_accessory(i) || same(&u.asked, i)) {    /* or the user wants it, but a driver of the radio has it */
            leave(i, "refused", false);
        }
        return true;
    }
    if (is_accessory(i)) {
        if ((ours = turn_take())) {
            accessory_session(dev, i);
        }
    } else if (just_left(i)) {
        say("USB device %04x:%04x: the phone that has just said goodbye", i->ident.vendor, i->ident.device);
        leave(i, "ended", false);
    } else if (may_be_phone(dev, i) && !turn_take()) {
        ours = !knows_accessory(dev);                   /* one with files only has nothing to wait for */
    } else if (may_be_phone(dev, i)) {
        say("USB device %04x:%04x: is it a phone?", i->ident.vendor, i->ident.device);
        if (enough(i)) {
            leave(i, "refused", false);
            turn_leave();                           /* the state may be the same as before */
        } else {
            ask_for_accessory(dev, i);
        }
    } else if (waited) {
        turn_leave();
    }
    usbd_detach(dev);
    return ours;
}

/*
 * As if it were plugged in anew: that ends the accessory mode, and it comes as the telephone that it was. A phone that
 * nobody has talked to stays as it is, and the USB stack says nothing then.
 */
static void begin_again(usbd_device_instance_t *i)
{
    struct usbd_device *dev;
    bool here = true;
    int e;

    if (!turn_take()) {
        say("the other receiver has a phone: not now");
        return;
    }
    e = usbd_attach(u.bus, i, 0, &dev);
    if (e == EBUSY) {                               /* it was an ordinary device since the last session: the radio reads its files */
        end_driver(i);
        for (int n = 0; e == EBUSY && n < BUSY_STEPS; n++) {
            usleep(STEP_US);
            e = usbd_attach(u.bus, i, 0, &dev);
        }
    }
    expect(i);
    if (!e) {
        e = usbd_reset_device(dev);
        usbd_detach(dev);
        e = e == ENODEV ? 0 : e;                    /* it is gone at once */
    }
    say("the phone is reset: %s", strerror(e));
    for (int k = 0; here && k < 20; k++) {
        usleep(100000);
        pthread_mutex_lock(&u.lock);
        here = u.left;
        pthread_mutex_unlock(&u.lock);
    }
    if (here) {
        look_at(i);
    }
}

int link_loop(const char *where)
{
    static usbd_device_ident_t any = { USBD_CONNECT_WILDCARD, USBD_CONNECT_WILDCARD, USBD_CONNECT_WILDCARD,
                                       USBD_CONNECT_WILDCARD, USBD_CONNECT_WILDCARD };
    static usbd_funcs_t funcs = { _USBDI_NFUNCS, inserted, removed, NULL };
    usbd_connect_parm_t p = { .path = where, .vusb = USB_VERSION, .vusbd = USBD_VERSION, .ident = &any, .funcs = &funcs,
                              .connect_wait = USBD_CONNECT_WAIT };
    /*
     * This thread reads what the phone sends, and a thread of the library, which inherits the priority, says when a
     * transfer is over: neither must wait for the decoder.
     */
    pthread_setschedprio(pthread_self(), 15);
    int e = usbd_connect(&p, &u.bus);

    if (e) {
        say("no connection to the USB stack: %s", strerror(e));
        return 1;
    }
    say("waiting for a phone");
    close(creat(WAITS, 0644));
    for (;;) {
        usbd_device_instance_t i;
        pthread_mutex_lock(&u.lock);
        while ((!u.waiting || u.not_yet) && !u.again) {
            if (u.waiting && !u.missing) {          /* is it our turn now? */
                pthread_mutex_unlock(&u.lock);
                sleep(1);
                pthread_mutex_lock(&u.lock);
                u.not_yet = false;
                continue;
            }
            if (!u.missing) {
                pthread_cond_wait(&u.news, &u.lock);
                continue;
            }
            pthread_mutex_unlock(&u.lock);          /* no clock: the radio sets it now and then */
            usleep(STEP_US);
            pthread_mutex_lock(&u.lock);
            if (u.missing && ++u.missing > BACK_STEPS) {
                u.missing = 0;
                show_state("unplugged");
            }
        }
        if (u.again) {
            i = u.phone;
            u.again = u.said_goodbye = false;             /* removed() clears u.left */
            pthread_mutex_unlock(&u.lock);
            begin_again(&i);
            continue;
        }
        i = u.wait[0];
        if (is_accessory(&i) || same(&u.phone, &i)) {   /* noted before it is looked at: it may go meanwhile. Numbers are used again */
            u.phone = i;
            u.gone = false;
        }
        if (is_accessory(&i)) {
            u.missing = 0;
        }
        memmove(u.wait, u.wait + 1, --u.waiting * sizeof(*u.wait));
        pthread_mutex_unlock(&u.lock);
        if (!look_at(&i)) {
            pthread_mutex_lock(&u.lock);
            if (u.waiting < 8) {                    /* if it went just now, the next look says so */
                u.wait[u.waiting++] = i;
            }
            u.held = i;
            u.not_yet = u.waiting == 1;
            pthread_mutex_unlock(&u.lock);
        }
    }
}
