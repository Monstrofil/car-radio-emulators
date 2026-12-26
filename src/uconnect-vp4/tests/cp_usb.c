/*
 * The iAP2 part in the emulated radio: over the two bulk pipes that ../android-auto/usb_qnx.c opens to QEMU's virtual phone.
 * Only a test: a real iPhone is reached in another way (CARPLAY.md, "By cable"), and there is no network behind this.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * usb_qnx.c is compiled with -Dconfig=usb_config, since its configuration is not ours.
 */
#include <pthread.h>
#include <unistd.h>
#include "../carplay/cp.h"

typedef struct Link Link;                           /* as in ../android-auto/aa.h */
struct Link {
    int (*read)(Link *, uint8_t *, int);
    bool (*write)(Link *, const uint8_t *, int);
};
int link_loop(const char *where);
void session_run(Link *link);
struct { const char *text[4]; bool insecure; const char *hook; bool verbose; } usb_config;     /* zeroes will do */

static struct Bulk { Conn c; Link *link; bool gone, over; } bulk;

bool conn_send(Conn *c, const void *data, int size) { return !bulk.gone && bulk.link->write(bulk.link, data, size); }
bool conn_send_to(Conn *c, int port, const void *data, int size) { return false; }
void conn_close(Conn *c) { }
Conn *net_listen(int *port, void (*accepted)(Conn *, void *), void *user) { say("this test ends here: no network"); return NULL; }
Conn *net_udp(int *port) { return NULL; }
void net_announce(int port) { }
void net_wake(void) { }

static void *reader(void *user)
{
    static uint8_t b[0x4000];
    int n;

    while ((n = bulk.link->read(bulk.link, b, sizeof(b))) > 0) {
        session_lock(true);
        bulk.c.data(&bulk.c, b, n);
        session_lock(false);
    }
    session_lock(true);
    bulk.gone = true;
    bulk.c.closed(&bulk.c);
    session_lock(false);
    return NULL;
}

void session_run(Link *link)
{
    pthread_t t;

    bulk = (struct Bulk){ .link = link };
    session_lock(true);
    accessory_run(&bulk.c);
    session_lock(false);
    if (pthread_create(&t, NULL, reader, NULL)) {
        return;
    }
    for (bool gone = false; !gone; usleep(10000)) {
        session_lock(true);
        accessory_poll();
        gone = bulk.gone;
        session_lock(false);
    }
    pthread_join(t, NULL);
}

int platform_loop(const char *where) { return link_loop(where); }
int platform_no_chip(void) { return 1; }

bool video_init(void) { return true; }
void video_size(int w, int h) { }
void video_data(const uint8_t *data, int size) { }
void video_show(bool on) { }
void video_end(void) { }
void sound_start(int ch) { }
void sound_data(int ch, const uint8_t *data, int size) { }
void sound_stop(int ch) { }
void mic_open(bool on) { }
void radio_sound(bool on, bool lent) { }
void radio_screen(bool on, bool by_phone) { }
bool radio_heard(int ch, const uint8_t *data, int size) { return true; }
bool radio_turn(void) { return true; }
void radio_session(bool on) { }
void role_end(const char *state) { }
