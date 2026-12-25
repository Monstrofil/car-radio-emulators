/*
 * Phones on the radio's USB: into the accessory mode, then a session over the two bulk pipes.
 * The accessory protocol is Google's published one: https://source.android.com/docs/core/interaction/accessories/aoa
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/usb100.h>
#include <sys/usbdi.h>
#include "aa.h"

enum { GOOGLE = 0x18d1, ACCESSORY = 0x2d00, ACCESSORY_LAST = 0x2d05 };
enum { AOA_VERSION = 51, AOA_STRING = 52, AOA_START = 53 };
enum { STEP_US = 200000, BACK_STEPS = 50 };                 /* 10 s: a guess, the stand-in needs half a second */
enum { READ_SIZE = 0x4000, WRITE_SIZE = 0x5000, CONTROL_MS = 2000, WRITE_MS = 10000 };

static struct {
    struct usbd_connection *bus;
    pthread_mutex_t lock;
    pthread_cond_t news;
    usbd_device_instance_t wait[8];     /* came, not looked at yet */
    int waiting;
    usbd_device_instance_t phone;       /* in the session */
    struct usbd_pipe *in, *out;
    bool here;                          /* it is plugged in */
    bool running, gone;
    usbd_device_instance_t asked;       /* a phone that is to come back in the accessory mode */
    int missing;                        /* it has gone for that, and is waited for: in steps of STEP_US */
} u = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER };

static bool same(const usbd_device_instance_t *a, const usbd_device_instance_t *b)
{
    return a->path == b->path && a->devno == b->devno && a->generation == b->generation;
}

/* The two callbacks come from a thread of libusbdi, which must not wait */
static void inserted(struct usbd_connection *c, usbd_device_instance_t *i)
{
    if (config.verbose) {
        say("USB: %s %d:%d.%d %04x:%04x, interface %d", "came", i->path, i->devno, i->generation, i->ident.vendor, i->ident.device, i->iface);
    }
    pthread_mutex_lock(&u.lock);
    if (i->iface == 0 && u.waiting < 8) {
        u.wait[u.waiting++] = *i;
        pthread_cond_signal(&u.news);
    }
    pthread_mutex_unlock(&u.lock);
}

static void removed(struct usbd_connection *c, usbd_device_instance_t *i)
{
    if (config.verbose) {
        say("USB: %s %d:%d.%d %04x:%04x, interface %d", "went", i->path, i->devno, i->generation, i->ident.vendor, i->ident.device, i->iface);
    }
    pthread_mutex_lock(&u.lock);
    for (int k = u.waiting; k-- > 0; ) {
        if (same(&u.wait[k], i)) {
            memmove(u.wait + k, u.wait + k + 1, (--u.waiting - k) * sizeof(*u.wait));
        }
    }
    if (same(&u.asked, i)) {
        u.missing = 1;
        pthread_cond_signal(&u.news);
    }
    if (u.here && same(&u.phone, i)) {
        u.here = false;
        if (!u.running) {                               /* otherwise accessory_session() says it when all is closed */
            show_state("unplugged");
        }
    }
    if (u.running && !u.gone && same(&u.phone, i)) {
        u.gone = true;
        usbd_abort_pipe(u.in);
        usbd_abort_pipe(u.out);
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

    if (!data) {
        return ENOMEM;
    }
    if (text) {
        memcpy(data, text, size);
    }
    usbd_setup_vendor(urb, answer ? URB_DIR_IN : size ? URB_DIR_OUT : URB_DIR_NONE, number,
                      USB_TYPE_VENDOR | USB_RECIPIENT_DEVICE, 0, index, data, size);
    e = usbd_io(urb, pipe, NULL, NULL, CONTROL_MS);
    if (!e && answer) {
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

    if (config.verbose) {
        say("USB device %04x:%04x, configuration %d, interface class %d", i->ident.vendor, i->ident.device, i->config, class);
    }
    return i->ident.vendor == GOOGLE || class == 6 || class == 0xff;
}

static bool is_accessory(const usbd_device_instance_t *i)
{
    return i->ident.vendor == GOOGLE && i->ident.device >= ACCESSORY && i->ident.device <= ACCESSORY_LAST;
}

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
    } else {
        e = request(pipe, urb, AOA_VERSION, 0, NULL, version);
        if (e || !(version[0] | version[1])) {
            say("no Android phone, or one without accessory mode: %s", strerror(e));
        } else {
            say("the phone knows accessory protocol %d", version[0] | version[1] << 8);
            pthread_mutex_lock(&u.lock);
            u.asked = *i;
            u.missing = 0;
            show_state("found");
            pthread_mutex_unlock(&u.lock);
            for (int n = 0; !e && n < 6; n++) {
                e = request(pipe, urb, AOA_STRING, n, names[n], NULL);
            }
            e = e ? e : request(pipe, urb, AOA_START, 0, NULL, NULL);
            say("asked for accessory mode: %s", strerror(e));
            if (e) {
                show_state("refused");
            }
        }
        usbd_close_pipe(pipe);
    }
    if (urb) {
        usbd_free_urb(urb);
    }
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
        if (u.gone) {
            return 0;
        }
        usbd_setup_bulk(l->in, URB_DIR_IN | URB_SHORT_XFER_OK, l->from, size < READ_SIZE ? size : READ_SIZE);
        n = transfer(l->in, u.in, USBD_TIME_INFINITY);
    } while (!n);
    if (n < 0) {
        if (!u.gone) {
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

static void accessory_session(struct usbd_device *dev, const usbd_device_instance_t *i)
{
    UsbLink l = { .link = { usb_read, usb_write } };
    struct usbd_pipe *in = NULL, *out = NULL;
    usbd_descriptors_t *d;
    struct usbd_desc_node *node = NULL;

    pthread_mutex_lock(&u.lock);
    if (u.here) {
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
        u.gone = false;
        u.running = true;
        pthread_mutex_unlock(&u.lock);
        say("a phone in accessory mode");
        session_run(&l.link);
        for (int n = 0; n < 10 && !u.gone; n++) {       /* a transfer fails a little before removed() is called */
            usleep(100000);
        }
        pthread_mutex_lock(&u.lock);
        u.running = false;
        show_over(!u.here);
        pthread_mutex_unlock(&u.lock);
    } else {
        say("the accessory has no pair of bulk pipes, or there is no memory for them");
        pthread_mutex_lock(&u.lock);
        show_over(!u.here);
        pthread_mutex_unlock(&u.lock);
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
}

static void look_at(usbd_device_instance_t *i)
{
    struct usbd_device *dev;
    int e = usbd_attach(u.bus, i, 0, &dev);

    if (e) {
        say("USB device %04x:%04x: %s", i->ident.vendor, i->ident.device, strerror(e));
        if (is_accessory(i)) {
            pthread_mutex_lock(&u.lock);
            show_over(!u.here);
            pthread_mutex_unlock(&u.lock);
        }
        return;
    }
    if (is_accessory(i)) {
        accessory_session(dev, i);
    } else if (may_be_phone(dev, i)) {
        say("USB device %04x:%04x: is it a phone?", i->ident.vendor, i->ident.device);
        ask_for_accessory(dev, i);
    }
    usbd_detach(dev);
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
    for (;;) {
        usbd_device_instance_t i;
        pthread_mutex_lock(&u.lock);
        while (!u.waiting) {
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
        i = u.wait[0];
        if (is_accessory(&i)) {                     /* noted before it is looked at: it may go meanwhile */
            u.phone = i;
            u.here = true;
            u.missing = 0;
        }
        memmove(u.wait, u.wait + 1, --u.waiting * sizeof(*u.wait));
        pthread_mutex_unlock(&u.lock);
        look_at(&i);
    }
}
