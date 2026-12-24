/*
 * The host of the invented telephone: see bt_phone.c.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_BT_PHONE_H
#define HW_ARM_BT_PHONE_H

#define PHONE_CHANNELS  8
#define PHONE_MTU       672                 /* L2CAP's default */

/* Sends one L2CAP packet (length, channel, data) to the car. */
typedef void PhoneSend(void *opaque, const uint8_t *packet, int len);
/* Calls bt_phone_continue() with @step after a time, if the car is there. */
typedef void PhoneWait(void *opaque, int ms, int step);
enum { STEP_LOOK, STEP_RINGS, STEP_ANSWERED };

#define PSM_SDP             1
#define PSM_RFCOMM          3
#define HANDSFREE_CHANNEL   1               /* chosen: RFCOMM server channel */

typedef struct BtPhone {
    PhoneSend *send;
    PhoneWait *wait;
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
    bool tells;                             /* the car wants to be told news */
    enum { NO_CALL, DIALS, RINGS, TALKS } call;
    char number[32];                        /* that was called last */
} BtPhone;

/* A new connection: no channels. */
void bt_phone_connected(BtPhone *p);
/* One whole L2CAP packet from the car */
void bt_phone_receive(BtPhone *p, const uint8_t *packet, int len);
/* From a protocol of the telephone to the car */
void bt_phone_send(BtPhone *p, uint16_t psm, const void *data, int len);

/* Asks the car for its services, as telephones do after pairing. */
void bt_phone_look(BtPhone *p);
void bt_phone_continue(BtPhone *p, int step);

void bt_handsfree_connected(BtPhone *p);
void bt_handsfree_receive(BtPhone *p, const uint8_t *frame, int len);
void bt_handsfree_continue(BtPhone *p, int step);

#endif
