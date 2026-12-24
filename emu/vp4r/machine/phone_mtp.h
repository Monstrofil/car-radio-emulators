/*
 * The MTP side of the telephone in usb_accessory_phone.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_PHONE_MTP_H
#define HW_ARM_PHONE_MTP_H

#define PHONE_MTP_REPLY_MAX 512

typedef struct PhoneMtp {
    bool session;
    uint8_t reply[PHONE_MTP_REPLY_MAX];     /* one or two containers */
    uint32_t length;
    uint32_t at;                            /* so much of it was read */
} PhoneMtp;

extern const VMStateDescription vmstate_phone_mtp;

void phone_mtp_reset(PhoneMtp *m);
/* Has the last answer been read? Only then may the next command come. */
bool phone_mtp_ready(const PhoneMtp *m);
/* One transfer from the car. False: it is none that MTP knows. */
bool phone_mtp_command(PhoneMtp *m, const uint8_t *data, size_t size);
/* Up to @size bytes for the car, of one container at most: it ends a transfer */
size_t phone_mtp_read(PhoneMtp *m, const uint8_t **data, size_t size);

#endif
