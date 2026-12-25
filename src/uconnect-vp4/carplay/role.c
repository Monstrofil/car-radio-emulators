/*
 * Who is the USB host. The phone is plugged in as a device; for CarPlay it wants to be the host, and the radio its device.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The requests, as others recorded them between iPhones and cars (../CARPLAY.md, [4] and [7]):
 *   C0 53, 4 bytes back: 01 00 00 00 if the phone can do it;  40 40, 500, 1000: milliamperes that it may take;
 *   40 51, 1: change. The phone leaves the bus and comes back as the host.
 * How long an iPhone waits for the radio then is not known. A stand-in phone met cars that were there after 0.5 to 1.1 s [7]; here
 * it is as soon as the phone has left the bus. The times below are ours.
 *
 * What the user may read of it goes to radio_state().
 * Every way out ends in the role of host: a phone that does not want to stays an ordinary device for the radio's other
 * programs. It is asked again only after it was unplugged.
 */
#include <string.h>
#include "usb.h"

enum { LEAVE_MS = 3000, COME_MS = 10000, IDLE_MS = 3000, EMPTY_MS = 5000, BACK_MS = 10000, TRIES = 3 };
enum { APPLE = 0x05ac, IPHONE = 0x1200 };           /* 12xx */

static enum {
    EMPTY,                                          /* host, nothing there that is ours */
    ASKED, CHARGE, CHANGE,                          /* host, the phone has a request */
    LEAVING,                                        /* it said yes and is still on the bus */
    COMING,                                         /* device, not yet configured */
    RUNNING,
} state;
static bool only_device, done_with;                 /* this phone was asked often enough */
static int tries;
static int64_t due = -1;                            /* the end of the state's time */
static bool off;                                    /* nobody is to be asked */
static const char *ending;                          /* role_end() */
static bool asked_again;                            /* role_again() */

static void enter(int new, int ms)
{
    state = new;
    due = ms < 0 ? -1 : clock_ms() + ms;
}

static void ask(int new, int request, int value, int index, int length)
{
    const uint8_t setup[8] = { request == 0x53 ? 0xc0 : 0x40, request, value, value >> 8, index, index >> 8, length, length >> 8 };

    enter(new, -1);                                 /* the driver answers in its time */
    port_ask(setup);
}

static void be_host(void)
{
    gadget_reset();
    if (only_device) {                              /* wait for the next one */
        enter(COMING, -1);
        return;
    }
    port_pull(false);
    port_turn(false);
    enter(EMPTY, EMPTY_MS);
}

/* It is found once more when the port has gone back to the stock driver. If not, it was pulled out before that: nobody tells */
static void leave_alone(const char *why)
{
    say("USB: %s: the phone stays an ordinary device", why);
    done_with = true;
    port_turn(false);
    enter(EMPTY, BACK_MS);
}

void role_start(bool device)
{
    only_device = device;
    done_with = false;
    tries = 0;
    port_turn(device);
    if (device) {
        port_pull(true);
        enter(COMING, -1);
    } else {
        enter(EMPTY, -1);
    }
}

void role_found(int vendor, int product)
{
    if (state != EMPTY || only_device || vendor != APPLE || (product & 0xff00) != IPHONE) {
        return;                                     /* a stick, a hub: not ours */
    }
    if (done_with || off) {
        due = -1;                                   /* here it is again, and its end will be told */
        port_turn(false);
        return;
    }
    if (++tries > TRIES) {
        leave_alone("too many changes of roles in vain");
        radio_state("refused");
        return;
    }
    say("USB: a phone, %04x:%04x", vendor, product);
    ask(ASKED, 0x53, 0, 0, 4);
}

void role_answer(const uint8_t *data, int size)
{
    static const uint8_t yes[4] = { 1, 0, 0, 0 };

    if (state == ASKED) {
        if (size != 4 || memcmp(data, yes, 4)) {
            leave_alone(size < 0 ? "no answer about CarPlay" : "no CarPlay");
        } else {
            radio_state("found");
            ask(CHARGE, 0x40, 500, 1000, 0);
        }
    } else if (state == CHARGE) {                   /* whatever it said: it only charges more slowly */
        ask(CHANGE, 0x51, 1, 0, 0);
    } else if (state == CHANGE) {
        if (size < 0) {
            leave_alone("it does not want to become the host");
            radio_state("refused");
        } else {
            enter(LEAVING, LEAVE_MS);
        }
    }
}

void role_left(void)
{
    if (state == LEAVING || state == CHANGE) {      /* it may be gone before its answer arrives */
        say("USB: the phone becomes the host");
        radio_state("connecting");
        port_turn(true);
        port_pull(true);
        enter(COMING, COME_MS);
    } else if (!only_device && state < LEAVING) {
        if (state != EMPTY) {
            say("USB: unplugged");
        }
        radio_state("unplugged");
        if (done_with) {                            /* that was the end with this one; the next may be another */
            done_with = false;
            tries = 0;
        }
        port_turn(false);
        enter(EMPTY, EMPTY_MS);
    }
}

void role_bus(int event)
{
    if (state != COMING && state != RUNNING) {
        return;
    }
    if (event == BUS_GONE) {
        say("USB: the phone is unplugged");
        radio_state("unplugged");
        be_host();
    } else if (event == BUS_RESET) {                /* the phone begins, or begins anew */
        gadget_reset();
        enter(COMING, only_device ? -1 : COME_MS);
    } else if (state == RUNNING) {
        /* The radio feeds the cable, so an unplugged phone looks like a silent one */
        due = event != BUS_IDLE ? -1 : due < 0 ? clock_ms() + IDLE_MS : due;    /* a driver may say it again and again */
    }
}

void role_configured(void)
{
    tries = 0;                                      /* it worked */
    enter(RUNNING, -1);
}

bool role_runs(void) { return state == RUNNING; }

void role_end(const char *how)
{
    session_lock(true);
    ending = how;
    session_lock(false);
    net_wake();
}

void role_again(void)
{
    session_lock(true);
    asked_again = true;
    session_lock(false);
    net_wake();
}

void role_allow(bool on)
{
    session_lock(true);
    off = !on;
    session_lock(false);
}

int role_poll(void)
{
    int64_t left;

    if (ending && (state == EMPTY || state >= COMING)) {            /* else when it is known how the change ends */
        const char *how = ending;
        ending = NULL;
        if (state != EMPTY) {
            gadget_reset();
            if (only_device) {
                enter(COMING, -1);
            } else {
                port_pull(false);
                leave_alone(how);
            }
            radio_state(how);
        }
    }
    if (asked_again) {
        asked_again = false;
        if (state == EMPTY && !only_device && !off) {
            done_with = false;
            tries = 0;
            port_again();
        }
    }
    left = due < 0 ? -1 : due - clock_ms();
    if (due >= 0 && left <= 0) {
        int was = state;
        due = -1;
        if (was == EMPTY) {
            tries = 0;                              /* nothing came for so long: the next one is a new one */
            done_with = false;
            radio_state("unplugged");
        } else if (was == LEAVING) {
            leave_alone("it said yes and does not go");
            radio_state("refused");
        } else if (was == COMING) {
            say("USB: the phone does not come as the host");
            be_host();
        } else if (was == RUNNING) {
            say("USB: the phone is silent: unplugged");
            radio_state("unplugged");
            be_host();
        }
        return role_poll();
    }
    return left > 60000 ? 60000 : left;
}
