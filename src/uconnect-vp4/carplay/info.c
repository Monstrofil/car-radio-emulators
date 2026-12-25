/*
 * What the radio tells the phone about itself: all values that only a real iPhone can judge, in one place.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * None of this was tried with an iPhone, and which fields it insists on is not known. Where the names come from:
 *   [air]   ordinary AirPlay receivers: UxPlay (its values are an Apple TV's), openairplay/airplay2-receiver
 *   [car]   seen on the wire from a real car or a real iPhone, as published by others
 *   [apple] Apple's WWDC sessions 722 and 723 of 2016
 * Other receivers send more, among it the driver's side and numbers for the input devices. Those names were found only in projects
 * that do not say where they have them from: left out.
 */
#include <stdio.h>
#include <string.h>
#include "cp.h"

/* Any fixed numbers; made for this program */
const char DISPLAY[] = "5a1f2c0e-6c1b-4a57-9d0b-6d0f3f7b1e01";
const char HID_TOUCH[] = "5a1f2c0e-6c1b-4a57-9d0b-6d0f3f7b1e02";
const char HID_MEDIA[] = "5a1f2c0e-6c1b-4a57-9d0b-6d0f3f7b1e03";
const char HID_PHONE[] = "5a1f2c0e-6c1b-4a57-9d0b-6d0f3f7b1e04";

/* Bits of "features" [air]. Bits 7, 9, 18, 26, 30, 32 and 38 are also in a real car's list [car] */
#define BIT(n) (1LL << (n))
enum { SCREEN = 7, SOUND = 9, SOUND_PCM = 18, CHIP = 26, ONE_SERVICE = 30, CARPLAY = 32, SEALED_CONTROL = 38 };

/* ---- sound. The bits of a format [air] ---- */

static const struct { int bit, rate, voices; } FORMATS[] = {
    { 2, 8000, 1 }, { 4, 16000, 1 }, { 6, 24000, 1 }, { 8, 32000, 1 }, { 10, 44100, 1 }, { 11, 44100, 2 }, { 14, 48000, 1 },
    { 15, 48000, 2 },
};
enum { N_FORMATS = sizeof(FORMATS) / sizeof(*FORMATS) };

bool format_known(int64_t format, int *rate, int *voices)
{
    for (int i = 0; i < N_FORMATS; i++) {
        if (format == BIT(FORMATS[i].bit)) {
            *rate = FORMATS[i].rate;
            *voices = FORMATS[i].voices;
            return true;
        }
    }
    return false;
}

/* By cable plain samples with 44.1 or 48 kHz [apple]; for calls and speech also fewer, as a real car offers [car].
 * The car's microphone: 16 kHz is what the VP4 records. Apple's slide asks for 24 at least, so both are offered */
enum { MAIN = 100, ALTERNATE = 101 };
static const struct { int type; const char *kind; int64_t out, in; } SOUNDS[] = {
    { MAIN, "default", BIT(11) | BIT(14) | BIT(15), 0 },
    { MAIN, "media", BIT(11) | BIT(15), 0 },
    { MAIN, "alert", BIT(11) | BIT(14) | BIT(15), 0 },
    { MAIN, "telephony", BIT(4) | BIT(6), BIT(4) | BIT(6) },
    { MAIN, "speechRecognition", BIT(4) | BIT(6), BIT(4) | BIT(6) },
    { ALTERNATE, "default", BIT(11) | BIT(14) | BIT(15), 0 },
};
enum { N_SOUNDS = sizeof(SOUNDS) / sizeof(*SOUNDS) };

int64_t info_sound(int ch, int type)
{
    int64_t all = 0;

    for (int i = 0; i < N_SOUNDS; i++) {
        if (SOUNDS[i].type == type) {
            all |= ch == CH_MIC ? SOUNDS[i].in : SOUNDS[i].out;
        }
    }
    return all;
}

/* ---- input: USB HID, whose descriptors are a public standard. Each device brings its own ---- */

static const uint8_t TOUCH[] = {                    /* one finger; the screen has no more */
    0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,             /* digitizers: touch screen, application */
    0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02,             /*   finger */
    0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,     /* tip switch, 1 bit */
    0x75, 0x07, 0x95, 0x01, 0x81, 0x03,             /*     7 bits without meaning */
    0x05, 0x01, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x01,           /* 0 to 32767, 16 bits */
    0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02, /*     X, Y */
    0xc0, 0xc0,
};
static const uint8_t MEDIA[] = {                    /* one byte: the pressed key's place in the list, or 0 */
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x15, 0x01, 0x25, 0x03, 0x75, 0x08, 0x95, 0x01,
    0x09, 0xcd, 0x09, 0xb5, 0x09, 0xb6, 0x81, 0x00, 0xc0,       /* play or pause, next, previous */
};
static const uint8_t PHONE[] = {
    0x05, 0x0b, 0x09, 0x01, 0xa1, 0x01, 0x15, 0x01, 0x25, 0x02, 0x75, 0x08, 0x95, 0x01,
    0x09, 0x20, 0x09, 0x26, 0x81, 0x00, 0xc0,                   /* hook switch, drop */
};

int hid_touch(uint8_t report[5], bool down, int x, int y)
{
    x = x < 0 ? 0 : x >= config.width ? config.width - 1 : x;
    y = y < 0 ? 0 : y >= config.height ? config.height - 1 : y;
    x = x * 32767 / (config.width - 1);
    y = y * 32767 / (config.height - 1);
    report[0] = down;
    report[1] = x;
    report[2] = x >> 8;
    report[3] = y;
    report[4] = y >> 8;
    return 5;
}

int hid_key(uint8_t report[1], int code, bool down, const char **device)
{
    int place = code == KEY_PLAY_PAUSE || code == KEY_CALL ? 1 : code == KEY_NEXT || code == KEY_HANG_UP ? 2 :
                code == KEY_PREVIOUS ? 3 : 0;

    *device = code == KEY_CALL || code == KEY_HANG_UP ? HID_PHONE : HID_MEDIA;
    report[0] = down ? place : 0;
    return place ? 1 : 0;
}

static void device(Plist *to, const char *uuid, const char *name, const uint8_t *descriptor, int size)
{
    Plist *d = plist_add(to, NULL, plist_dict());   /* the names [car] */

    plist_text(d, "uuid", uuid);
    plist_text(d, "name", name);
    plist_data(d, "hidDescriptor", descriptor, size);
}

/* ---- */

/* The start: the radio has screen and sound, and the phone may take them at any time. Names and numbers [car] */
Plist *info_modes(void)
{
    Plist *modes = plist_dict(), *list = plist_add(modes, "resources", plist_array());

    for (int id = 1; id <= 2; id++) {
        Plist *r = plist_add(list, NULL, plist_dict());
        plist_int(r, "resourceID", id);
        plist_int(r, "transferType", 1);
        plist_int(r, "transferPriority", 100);
        plist_int(r, "takeConstraint", 100);
    }
    plist_add(modes, "appStates", plist_array());
    return modes;
}

#define FEATURES (BIT(SCREEN) | BIT(SOUND) | BIT(SOUND_PCM) | BIT(CHIP) | BIT(ONE_SERVICE) | BIT(CARPLAY) | BIT(SEALED_CONTROL))

/* Names and form [air], and a real car's list has the first five [car]. "pi", a number for a group of receivers, is left out: what an
 * iPhone wants to see there is not known */
int info_texts(char (*texts)[100], int most)
{
    char key[65];
    int n = 0;

    for (int i = 0; i < 32; i++) {
        snprintf(key + 2 * i, 3, "%02x", pair_public()[i]);
    }
    snprintf(texts[n++], 100, "deviceid=%s", pair_device());
    snprintf(texts[n++], 100, "features=0x%X,0x%X", (unsigned)FEATURES, (unsigned)(FEATURES >> 32));
    snprintf(texts[n++], 100, "flags=0x4");
    snprintf(texts[n++], 100, "model=%.80s", config.model);
    snprintf(texts[n++], 100, "srcvers=" SOURCE_VERSION);
    snprintf(texts[n++], 100, "pk=%s", key);
    return n;
}

Plist *info_make(void)
{
    Plist *p = plist_dict(), *list, *d;

    plist_text(p, "deviceID", pair_device());       /* [air] */
    plist_text(p, "macAddress", pair_device());
    plist_text(p, "name", config.name);
    plist_text(p, "model", config.model);
    plist_text(p, "manufacturer", config.maker);
    plist_text(p, "sourceVersion", SOURCE_VERSION); /* what a car of 2020 says [car] */
    plist_int(p, "features", FEATURES);
    plist_int(p, "statusFlags", 4);                 /* [car] */

    list = plist_add(p, "displays", plist_array()); /* [air], [car] */
    d = plist_add(list, NULL, plist_dict());
    plist_text(d, "uuid", DISPLAY);
    plist_int(d, "widthPixels", config.width);
    plist_int(d, "heightPixels", config.height);
    plist_int(d, "widthPhysical", 0);               /* an Apple TV says 0 too. The VP4's glass was not measured */
    plist_int(d, "heightPhysical", 0);
    plist_int(d, "maxFPS", 30);                     /* the least that Apple asks for [apple] */

    list = plist_add(p, "hidDevices", plist_array());
    device(list, HID_TOUCH, "Touch screen", TOUCH, sizeof(TOUCH));
    device(list, HID_MEDIA, "Media keys", MEDIA, sizeof(MEDIA));
    device(list, HID_PHONE, "Telephone keys", PHONE, sizeof(PHONE));

    list = plist_add(p, "audioFormats", plist_array());     /* [air] */
    for (int i = 0; i < N_SOUNDS; i++) {
        d = plist_add(list, NULL, plist_dict());
        plist_int(d, "type", SOUNDS[i].type);
        plist_text(d, "audioType", SOUNDS[i].kind);
        plist_int(d, "audioOutputFormats", SOUNDS[i].out);
        plist_int(d, "audioInputFormats", SOUNDS[i].in);
    }
    list = plist_add(p, "audioLatencies", plist_array());
    for (int type = MAIN; type <= ALTERNATE; type++) {
        d = plist_add(list, NULL, plist_dict());
        plist_int(d, "type", type);
        plist_text(d, "audioType", "default");
        plist_int(d, "inputLatencyMicros", 0);
        plist_int(d, "outputLatencyMicros", 0);
    }
    plist_add(p, "modes", info_modes());
    return p;
}
