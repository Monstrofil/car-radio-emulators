/*
 * The control session of iAP2: the radio says what it is and proves with Apple's chip that it may.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Order, as in the published recordings of iPhones: the phone asks for the identification and accepts it, asks for the
 * chip's certificate, sends a challenge, and says that the answer is right. Then it looks for the radio in the network.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cp.h"

enum {
    IDENTIFY = 0x1d00, IDENTIFICATION, IDENTIFIED, NOT_IDENTIFIED,
    GET_CERTIFICATE = 0xaa00, CERTIFICATE, CHALLENGE, RESPONSE, REFUSED, GENUINE,
    CARPLAY_AVAILABLE = 0x4300,
};
/* Parameters of the identification that were seen in recordings of cars */
enum { NAME, MODEL, MAKER, SERIAL, FIRMWARE, HARDWARE, WE_SEND, WE_TAKE, LANGUAGE = 12, LANGUAGES };

Chip chip;
static Iap2 l;
static Conn *phone;
static bool genuine, over;
static uint8_t components[2048];                    /* finished parameters from the file */
static int components_size;

/*
 * The identification also has parameters with members of their own: how the radio is joined to the phone (number 10 hex, with
 * the USB interface for CarPlay), and what it knows of the car. Which member has which number was found only in sources
 * that seem to go back to Apple's confidential specification. So they are not here: a file may add them, one a line,
 * "NUMBER DATA" in hex. An iPhone will hardly start CarPlay without them. See CARPLAY.md.
 */
static bool read_components(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[1200];

    if (!f) {
        say("%s does not open", path);
        return false;
    }
    while (fgets(line, sizeof(line), f)) {
        char *at = line, *end;
        long number = strtol(line, &end, 16);
        uint8_t *p = components + components_size;
        int size = 0, digits, v;
        if (line[0] == '#' || line[0] == '\n') {
            continue;
        }
        if (components_size + 5 > (int)sizeof(components)) {
            say("%s is too long", path);
            fclose(f);
            return false;
        }
        for (at = end; sscanf(at, " %2x%n", (unsigned *)&v, &digits) == 1; at += digits) {
            if (components_size + 4 + size >= (int)sizeof(components)) {
                break;
            }
            p[4 + size++] = v;
        }
        if (end == line || number < 0 || number > 0xffff || (*at && *at != '\n')) {
            say("%s: this line makes no sense: %s", path, line);
            fclose(f);
            return false;
        }
        p[0] = (size + 4) >> 8;
        p[1] = size + 4;
        p[2] = number >> 8;
        p[3] = number;
        components_size += size + 4;
    }
    fclose(f);
    return true;
}

static void tell(const Message *m)
{
    if (!iap2_send(&l, m)) {
        say("message %02x%02x does not go out", m->data[4], m->data[5]);
    }
}

static void identify(void)
{
    Message m;

    message_start(&m, IDENTIFICATION);
    message_text(&m, NAME, config.name);
    message_text(&m, MODEL, config.model);
    message_text(&m, MAKER, config.maker);
    message_text(&m, SERIAL, config.serial);
    message_text(&m, FIRMWARE, config.firmware);
    message_text(&m, HARDWARE, config.hardware);
    message_add(&m, WE_SEND, NULL, 0);              /* lists of message numbers: nothing more than what is here anyway */
    message_add(&m, WE_TAKE, NULL, 0);
    message_text(&m, LANGUAGE, config.language);
    message_text(&m, LANGUAGES, config.language);
    for (int at = 0, n; at < components_size; at += n) {
        n = components[at] << 8 | components[at + 1];
        message_add(&m, components[at + 2] << 8 | components[at + 3], components + at + 4, n - 4);
    }
    tell(&m);
}

static void answer(void *user, const uint8_t *signature, int n)
{
    Message m;

    if (!n) {
        say("the phone's challenge gets no answer");
        role_end("refused");
        return;
    }
    message_start(&m, RESPONSE);
    message_add(&m, 0, signature, n);
    tell(&m);
}

static void challenged(const uint8_t *data, int size)
{
    const uint8_t *at = data;
    Parameter p = { .size = 0 };

    while (message_next(&at, data + size, &p) && p.number) {
        p.size = 0;                                 /* one challenge a message: each may take seconds */
    }
    if (!p.size || !chip_ask(&chip, p.data, p.size, answer, &l)) {
        answer(NULL, NULL, 0);
    }
}

static void took(Iap2 *l, int number, const uint8_t *data, int size)
{
    const uint8_t *at = data;
    Message m;
    Parameter p;

    switch (number) {
    case IDENTIFY:
        identify();
        break;
    case IDENTIFIED:
        say("the phone accepts what the radio is");
        break;
    case NOT_IDENTIFIED:
        while (message_next(&at, data + size, &p)) {
            say("the phone does not accept parameter %x of the identification", p.number);
        }
        break;
    case GET_CERTIFICATE:
        message_start(&m, CERTIFICATE);
        message_add(&m, 0, chip.certificate, chip.size);
        tell(&m);
        break;
    case CHALLENGE:
        challenged(data, size);
        break;
    case GENUINE:
        say("the phone takes the radio for genuine");
        if (!genuine) {
            genuine = true;
            session_open();
        }
        break;
    case REFUSED:
        say("the phone does not take the radio for genuine");
        genuine = false;
        session_close();
        role_end("refused");
        break;
    case CARPLAY_AVAILABLE:
        /* Newer phones want an answer with addresses. Its members for the cable: no lawful source, see CARPLAY.md */
        say("the phone offers CarPlay by message 4300: not answered");
        break;
    default:
        say("message %04x is not known, %d bytes", number, size);
    }
}

static bool link_send(Iap2 *l, const uint8_t *data, int size) { return phone && conn_send(phone, data, size); }
static void link_up(Iap2 *l) { say("iAP2 link: %d packets of %d bytes", l->window, l->packet); }

static void link_down(Iap2 *l, const char *why)
{
    say("iAP2 link: %s", why);
    chip_forget(l);
    genuine = false;
    over = true;                                    /* accessory_poll() begins again: here iap2.c is still at work */
}

static void data(Conn *c, const uint8_t *data, int size) { iap2_input(&l, data, size); }

static void closed(Conn *c)
{
    say("the phone is gone");
    phone = NULL;
    genuine = over = false;
    chip_forget(&l);
    iap2_stop(&l);
    session_close();
}

bool accessory_init(void)
{
    Bus *bus = bus_open();

    l.send = link_send;
    l.up = link_up;
    l.message = took;
    l.down = link_down;
    chip.test = config.test_chip != NULL;
    components_size = 0;
    return (!config.components || read_components(config.components)) && bus && chip_open(&chip, bus);
}

void accessory_run(Conn *c)
{
    if (phone) {
        conn_close(phone);
        closed(phone);
    }
    phone = c;
    c->data = data;
    c->closed = closed;
    over = false;
    iap2_start(&l);
}

int accessory_poll(void)
{
    if (over && phone) {
        over = false;
        session_close();
        iap2_start(&l);
    }
    int next = iap2_poll(&l);
    return over && phone ? 0 : next;
}
