/*
 * The audio control module (ACM): amplifier, volume knob and tuner, a
 * separate box on the car's CAN bus. docs/acm.md describes its protocol.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_SYNC3_ACM_H
#define HW_ARM_SYNC3_ACM_H

#include "qemu/osdep.h"

typedef struct Sync3Station {
    bool am;
    uint16_t freq;                      /* as on the bus, see acm.md */
    uint16_t pi;
    uint8_t pty;
    char name[8];                       /* RDS PS, padded with spaces */
} Sync3Station;

#define ACM_STACK       8
#define ACM_BANDS       6               /* by number; 0 is none */
#define ACM_PRESETS     31

typedef struct Sync3Acm {
    bool present;
    /* what the tuner may tune to; the region is the ACM's own */
    uint16_t fm_min, fm_max, fm_step, am_min, am_max, am_step;
    bool rds;
    bool ta, news, regional;            /* settings of the APIM's radio page */
    GArray *stations;

    uint8_t band;
    uint16_t freq[2];                   /* last of FM and AM */
    uint16_t preset[ACM_BANDS][ACM_PRESETS];    /* from 1; frequency + 1 */
    uint8_t current_preset;
    uint8_t treble, mid, bass, fade, balance;   /* 7 is the middle */
    uint8_t request;                    /* operation that was answered */
    /* who has the loudspeakers; the most urgent is first */
    struct {
        uint8_t source, priority;
    } stack[ACM_STACK];
    int stacked;

    /* sends a CAN frame */
    bool tuned;                             /* since the car was set up */
    void (*send)(void *opaque, uint16_t id, const uint8_t *data);
    void *opaque;
} Sync3Acm;

void sync3_acm_init(Sync3Acm *acm);
void sync3_acm_free(Sync3Acm *acm);
/* A line of the car's file; false if it is not for the ACM. */
bool sync3_acm_config(Sync3Acm *acm, const char *key, const char *value,
                      Error **errp);
/* Sends all its frames. */
void sync3_acm_start(Sync3Acm *acm);
/* Signals of one frame for the ACM; false if it is for somebody else. */
bool sync3_acm_receive(Sync3Acm *acm, const uint8_t *signals, int len);

#endif
