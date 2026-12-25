/*
 * Apple's authentication chip: its certificate, and signatures. The key never leaves it.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Registers and order as in Apple's own open HomeKitADK (HAPMFiHWAuth.c, Apache-2.0); no code is from there. That
 * code knows protocol 2 (RSA, SHA-1) and 3 (ECDSA, SHA-256). The radio's stock iPod driver accepts protocol 1 and 2.
 * Protocol 1 has other registers and is refused here. Which one a VP4 has is not known.
 *
 * A signature may take a second or more, and a dead chip many seconds. So during a session only a thread of its own waits here.
 */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "cp.h"

enum { DEVICE_VERSION = 0x00, PROTOCOL = 0x02, ERROR_CODE = 0x05, CONTROL = 0x10, SIGNATURE_SIZE = 0x11, SIGNATURE = 0x12,
       CHALLENGE_SIZE = 0x20, CHALLENGE = 0x21, CERTIFICATE_SIZE = 0x30, CERTIFICATE = 0x31, PAGE = 128 };
enum { START = 1, SIGNED = 0x10, FAILED = 0x80 };
enum { STEP_MS = 50, STEPS = 40 };                  /* the stock driver's patience with a chip that works */

/* The chip does not answer while it is busy: then again */
static bool put(Chip *c, int number, const void *data, int size)
{
    uint8_t b[1 + PAGE];

    b[0] = number;
    memcpy(b + 1, data, size);
    for (int i = 0; i < STEPS; i++) {
        if (c->bus->write(c->bus, b, size + 1)) {
            return true;
        }
        c->bus->wait(c->bus, STEP_MS);
    }
    return false;
}

static bool get(Chip *c, int number, uint8_t *data, int size)
{
    if (!put(c, number, "", 0)) {
        return false;
    }
    for (int i = 0; i < STEPS; i++) {
        if (c->bus->read(c->bus, data, size)) {
            return true;
        }
        c->bus->wait(c->bus, STEP_MS);
    }
    return false;
}

static int get_number(Chip *c, int number, int size)
{
    uint8_t b[2];
    return !get(c, number, b, size) ? -1 : size == 2 ? b[0] << 8 | b[1] : b[0];
}

static bool read_certificate(Chip *c)
{
    int size = get_number(c, CERTIFICATE_SIZE, 2);

    if (size < 1 || size > (int)sizeof(c->certificate)) {
        say("Apple chip: a certificate of %d bytes", size);
        return false;
    }
    for (int at = 0, n; at < size; at += n) {
        n = size - at < PAGE ? size - at : PAGE;
        if (!get(c, CERTIFICATE + at / PAGE, c->certificate + at, n)) {
            return false;
        }
    }
    c->size = size;
    return true;
}

bool chip_open(Chip *c, Bus *bus)
{
    bool ok = false;

    c->bus = bus;
    c->size = 0;
    if (!bus->lock(bus, true)) {
        return false;                               /* somebody else is at work with the chip: not a byte from us */
    }
    c->version = get_number(c, DEVICE_VERSION, 1);
    c->protocol = c->version < 0 ? -1 : get_number(c, PROTOCOL, 1);
    if (c->protocol < 0) {
        say("Apple chip: no answer");
    } else if (c->protocol != 2 && c->protocol != 3) {
        say("Apple chip: device version %d with protocol %d is not supported", c->version, c->protocol);
    } else if (!read_certificate(c)) {
        say("Apple chip: no certificate");
    } else {
        say("Apple chip: device version %d, protocol %d, certificate of %d bytes", c->version, c->protocol, c->size);
        ok = true;
    }
    bus->lock(bus, false);
    return ok;
}

static int sign(Chip *c, const uint8_t *challenge, int size, uint8_t *signature)
{
    uint8_t n[2] = { size >> 8, size }, start = START;
    int status, length;

    get_number(c, ERROR_CODE, 1);                   /* forget an old one */
    if (c->protocol == 2 && !put(c, CHALLENGE_SIZE, n, 2)) {
        return 0;
    }
    if (!put(c, CHALLENGE, challenge, size)) {
        return 0;
    }
    if (c->protocol == 2) {
        n[0] = 0;
        n[1] = PAGE;
        if (!put(c, SIGNATURE_SIZE, n, 2)) {
            return 0;
        }
    }
    if (!put(c, CONTROL, &start, 1)) {
        return 0;
    }
    for (int i = 0; ; i++) {
        status = get_number(c, CONTROL, 1);
        if (status < 0 || status & FAILED || i == STEPS) {
            say("Apple chip: no signature, status %d, error %d", status, get_number(c, ERROR_CODE, 1));
            return 0;
        }
        if (status == SIGNED) {
            break;
        }
        c->bus->wait(c->bus, STEP_MS);
    }
    length = get_number(c, SIGNATURE_SIZE, 2);
    if (length < 1 || length > PAGE || (c->protocol == 3 && length != 64) || !get(c, SIGNATURE, signature, length)) {
        return 0;
    }
    return length;
}

int chip_sign(Chip *c, const uint8_t *challenge, int size, uint8_t signature[128])
{
    int n = 0;

    /* What a phone sends: 20 bytes for protocol 2 (USENIX recording), 32 for 3 */
    if (!c->size || size != (c->protocol == 2 ? 20 : 32)) {
        say("Apple chip: a challenge of %d bytes does not suit protocol %d", size, c->protocol);
        return 0;
    }
    if (!c->bus->lock(c->bus, true)) {
        return 0;
    }
    n = sign(c, challenge, size, signature);
    c->bus->lock(c->bus, false);
    return n;
}

/* ---- the thread ---- */

enum { JOBS = 8 };                                  /* the phone's own question, and one for each control connection */
static struct Job { Chip *chip; uint8_t challenge[32]; int size; ChipDone *done; void *user; } jobs[JOBS];
static int waiting;                                 /* so many; jobs[0] may be under way */
static bool runs;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;   /* taken behind session_lock(), never the other way round */
static pthread_cond_t more = PTHREAD_COND_INITIALIZER;

static void *work(void *none)
{
    for (;;) {
        struct Job job;
        uint8_t signature[128];
        int n;

        pthread_mutex_lock(&mutex);
        while (!waiting) {
            pthread_cond_wait(&more, &mutex);
        }
        job = jobs[0];
        pthread_mutex_unlock(&mutex);
        n = job.done ? chip_sign(job.chip, job.challenge, job.size, signature) : 0;
        session_lock(true);
        pthread_mutex_lock(&mutex);
        job = jobs[0];                              /* it may have been forgotten meanwhile */
        memmove(jobs, jobs + 1, --waiting * sizeof(*jobs));
        pthread_mutex_unlock(&mutex);
        if (job.done) {
            job.done(job.user, signature, n);
        }
        session_lock(false);
        net_wake();
    }
    return NULL;
}

bool chip_ask(Chip *c, const uint8_t *challenge, int size, ChipDone *done, void *user)
{
    pthread_t t;
    bool ok;

    pthread_mutex_lock(&mutex);
    if (!runs && !pthread_create(&t, NULL, work, NULL)) {
        pthread_detach(t);
        runs = true;
    }
    if ((ok = runs && waiting < JOBS && size >= 0 && size <= (int)sizeof(jobs->challenge))) {
        struct Job *j = &jobs[waiting++];
        *j = (struct Job){ .chip = c, .size = size, .done = done, .user = user };
        memcpy(j->challenge, challenge, size);
        pthread_cond_signal(&more);
    }
    pthread_mutex_unlock(&mutex);
    return ok;
}

int chip_waiting(void)
{
    pthread_mutex_lock(&mutex);
    int n = waiting;
    pthread_mutex_unlock(&mutex);
    return n;
}

void chip_forget(void *user)
{
    pthread_mutex_lock(&mutex);
    for (int i = 0; i < waiting; i++) {
        if (jobs[i].user == user) {
            jobs[i].done = NULL;
        }
    }
    pthread_mutex_unlock(&mutex);
}
