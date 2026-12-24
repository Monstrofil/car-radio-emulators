/*
 * Mazda CMU: tuner and amplifier unit (TAU)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CMU_TAU_H
#define CMU_TAU_H

#include "radio_air.h"

/* one band of a TAU: the frequencies behind its step numbers */
typedef struct TauBand {
    double low, high, step;     /* MHz for FM, kHz for AM; step 0: no band */
} TauBand;

#define TAU_LIST        32      /* [GUESSED] */

typedef enum { TAU_FM, TAU_AM, TAU_LW, TAU_BANDS } TauBandNo;

typedef void (*TauSend)(void *opaque, uint16_t id, const uint8_t *data, int len);

typedef struct CmuTau {
    /* the unit, from the file */
    bool connected;
    bool rds;
    uint8_t type, destination;
    int seek_level;
    TauBand raster[TAU_BANDS];
    RadioAir air;

    TauSend send;
    void *opaque;
    QEMUTimer *group, *retune;

    /* what it does */
    TauBandNo band;
    unsigned step[TAU_BANDS];
    uint8_t source, off, interrupt, volume, muted[3];
    uint8_t af, reg, ta;
    int seeking;                /* +1, -1, 0 */
    unsigned seek_from;
    bool storing;               /* auto store: a seek that notes all stations */

    /* what it has received of the station */
    uint64_t groups;
    int pi, pty, tp;            /* -1: not received yet */
    char ps[8], ps_new[8], rt[65], rt_new[65];
    unsigned ps_seen;
    uint32_t rt_seen;

    unsigned list[TAU_LIST];    /* steps of the receivable stations */
    int listed;
} CmuTau;

/* the [tau] group of a unit file; k may be NULL: no TAU. False: bad values */
bool cmu_tau_init(CmuTau *t, GKeyFile *k, const char *air, TauSend send,
                  void *opaque, Error **errp);
void cmu_tau_reset(CmuTau *t);
/* everything it has to report, as the VIP asks for at the start of the host */
void cmu_tau_report(CmuTau *t);
/* a request of the host. false: not one for the TAU, or not modelled */
bool cmu_tau_request(CmuTau *t, uint16_t id, const uint8_t *data, int len);

#endif
