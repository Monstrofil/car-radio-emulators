/*
 * The host of the invented telephone: see sync3_phone.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SYNC3_PHONE_H
#define SYNC3_PHONE_H

#define PHONE_CHANNELS  8
#define PHONE_MTU       672                 /* L2CAP's default */

/* Sends one L2CAP packet (length, channel, data) to the car. */
typedef void PhoneSend(void *opaque, const uint8_t *packet, int len);

#define PSM_SDP             1
#define PSM_RFCOMM          3
#define HANDSFREE_CHANNEL   1               /* chosen: RFCOMM server channel */

typedef struct Sync3Phone {
    PhoneSend *send;
    void *opaque;
    uint8_t identifier;                     /* of the last request sent */
    struct {
        uint16_t psm;                       /* 0: free */
        uint16_t peer;                      /* the car's channel number */
        int agreed;                         /* on its settings: of 2 sides */
    } channel[PHONE_CHANNELS];

    /* the telephone's own look at the car's services */
    int look;                               /* the question under way */
    int found_len;
    uint8_t found[4096];

    /* RFCOMM: the session and the hands-free channel */
    bool open[2], ready, with_credits;
    int credits;                            /* frames that the car takes */
    int frame_data;
    int line_len, text_len;
    char line[128], text[1024];
} Sync3Phone;

/* A new connection: no channels. */
void sync3_phone_connected(Sync3Phone *p);
/* One whole L2CAP packet from the car */
void sync3_phone_receive(Sync3Phone *p, const uint8_t *packet, int len);
/* From a protocol of the telephone to the car */
void sync3_phone_send(Sync3Phone *p, uint16_t psm, const void *data, int len);

/* Asks the car for its services, as telephones do after pairing. */
void sync3_phone_look(Sync3Phone *p);

void sync3_handsfree_connected(Sync3Phone *p);
void sync3_handsfree_receive(Sync3Phone *p, const uint8_t *frame, int len);

#endif
