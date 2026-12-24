/*
 * The air that an emulated tuner receives: stations from a text file.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef VP4R_RADIO_AIR_H
#define VP4R_RADIO_AIR_H

typedef struct RadioStation {
    char *name;                         /* only for messages */
    bool am, stereo, tp;
    double khz;
    int level, multipath, pty, pi;      /* pi -1: no RDS */
    char ps[9], rt[65];
    uint8_t af[7];                      /* codes of the RDS standard */
    int n_af;
    int pre_us;                         /* the transmitter's pre-emphasis */
} RadioStation;

typedef struct RadioAir {
    char *path;                         /* NULL: nothing is on the air */
    GPtrArray *stations;
    int noise;                          /* level of an empty channel, dBuV */
    time_t mtime;
    int64_t checked;
} RadioAir;

/* Reads the file again if it has changed; at most once a second. */
void radio_air_refresh(RadioAir *air);

/*
 * The strongest signal in a channel, and its level in dBuV. NULL if only noise
 * is left; the level is that of the noise then.
 */
const RadioStation *radio_air_heard(RadioAir *air, bool am, double khz,
                                    double *level);

/* RDS group n of a station: name and other frequencies, radio text */
void radio_air_rds_group(const RadioStation *t, uint64_t n, uint16_t b[4]);

#endif
