/*
 * A CarPlay receiver for the Uconnect VP4: what its parts know of each other. See ../CARPLAY.md.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each part takes bytes as they come and calls its owner back; none of them waits, and none knows where the bytes come
 * from. One thread runs them all (platform: host.c on a PC). The functions marked "from any thread" take a lock.
 */
#ifndef CP_H
#define CP_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../platform/platform.h"        /* picture, sound, the radio's buttons and interface */

/* The picture. 640x480 is the VP4's screen, but not one of the sizes that Apple names in public: hence an option */
enum { SCREEN_W = 640, SCREEN_H = 480 };

/* Sound, for the functions of the platform; CH_VIDEO is there */
enum { CH_MAIN = CH_VIDEO + 1, CH_ALTERNATE, CH_MIC, CH_COUNT };

typedef struct Config {
    const char *name, *model, *maker, *serial, *firmware, *hardware, *language;     /* what the radio says of itself */
    const char *components;     /* file with more parameters of the identification, see accessory.c; may be NULL */
    const char *state;          /* folder for this radio's own key and the phones it knows */
    const char *i2c;            /* bus of the Apple chip */
    const char *mfi_dir;        /* folder with certificate.p7b and identity.pk8 for software MFi */
    const char *test_chip;      /* folder with test.key and test.pem: only in a program built with CP_TEST_CHIP */
    int width, height;
    int port;                   /* where the phone connects to; 0: as the platform likes it */
    bool only_device;           /* the USB port is never the host: no change of roles */
    bool verbose;
} Config;
extern Config config;

int64_t clock_ms(void);                             /* goes on evenly, from any beginning */

/* ---- a connection, made by the platform: a USB pipe pair, a TCP connection, a UDP port ---- */
typedef struct Conn Conn;
struct Conn {
    void (*data)(Conn *, const uint8_t *, int);     /* what came; for UDP one packet */
    void (*closed)(Conn *);                         /* by the other end or by an error; the Conn is freed afterwards */
    void *user;
    bool paused;                                    /* do not read for now */
};
bool conn_send(Conn *c, const void *data, int size);            /* all of it within a second, or false: c is worth nothing then */
bool conn_send_to(Conn *c, int port, const void *data, int size);   /* UDP, to the phone */
void conn_close(Conn *c);                           /* closed() is not called. Also allowed inside data() */
Conn *net_listen(int *port, void (*accepted)(Conn *new, void *user), void *user);   /* port 0: any, and then which */
Conn *net_udp(int *port);
void net_announce(int port);                        /* tell the phone's network (Bonjour) where the radio listens; 0: no more */
void net_wake(void);                                /* from any thread: look at paused and the times again */
/* The network of the platform: net_sockets.c with 127.0.0.1, or net_usb.c with the phone behind its cable. For the loop: */
struct pollfd;
bool net_start(const char *where);
int net_poll(void);                                 /* does what is due; milliseconds until the next time, or -1 */
int net_files(struct pollfd *p, int most);          /* what to wait for; how many. Then, with the same, */
void net_take(const struct pollfd *p, int count);

/* ---- iap2.c: link and messages ---- */
enum { IAP2_PACKET = 4096, IAP2_MESSAGE = 16384, IAP2_WAITING = 16 };

typedef struct Message { uint8_t data[4096]; int size; } Message;
void message_start(Message *m, int number);
void message_add(Message *m, int parameter, const void *data, int size);
void message_text(Message *m, int parameter, const char *text);
void message_number(Message *m, int parameter, int value, int size);
typedef struct Parameter { int number, size; const uint8_t *data; } Parameter;
bool message_next(const uint8_t **at, const uint8_t *end, Parameter *p);    /* false: the end, or not a parameter */

typedef struct Iap2 Iap2;
struct Iap2 {
    /* set by the owner */
    bool (*send)(Iap2 *, const uint8_t *, int);
    void (*up)(Iap2 *);
    void (*message)(Iap2 *, int number, const uint8_t *parameters, int size);
    void (*down)(Iap2 *, const char *why);          /* the link is over; iap2_start() begins again */
    /* the rest belongs to iap2.c */
    enum { LINK_DOWN, LINK_MARKER, LINK_SYN, LINK_UP } state;
    uint8_t in[IAP2_PACKET]; int have;
    uint8_t whole[IAP2_MESSAGE]; int whole_have;
    struct { uint8_t *data; int size; } queue[IAP2_WAITING];    /* from the oldest without acknowledgement on */
    int queued, sent;                               /* so many are in the queue, so many of them went out */
    uint8_t first, ack;                             /* number of queue[0]; the last one that came in order */
    int window, packet, retransmit, tries;          /* what the phone allows */
    int tried; int64_t due, ack_due;
    int unacked, resent, dropped, repeated;         /* the last three for the log and tests */
};
void iap2_start(Iap2 *l);
void iap2_stop(Iap2 *l);
void iap2_input(Iap2 *l, const uint8_t *data, int size);
int iap2_poll(Iap2 *l);                             /* does what is due; milliseconds until the next time, or -1 */
bool iap2_send(Iap2 *l, const Message *m);

/* ---- chip.c: Apple's authentication chip behind an I2C bus ---- */
typedef struct Bus Bus;
struct Bus {
    /* One transfer to or from the chip; false if it did not answer, which is normal while it works */
    bool (*write)(Bus *, const uint8_t *, int);
    bool (*read)(Bus *, uint8_t *, int);
    bool (*lock)(Bus *, bool on);                   /* nobody else may use the bus meanwhile; false: not ours, hands off */
    void (*wait)(Bus *, int milliseconds);
};
typedef struct Chip { Bus *bus; bool test; int version, protocol; uint8_t certificate[1280]; int size; } Chip;
bool chip_open(Chip *c, Bus *bus);                  /* also reads the certificate */
int chip_sign(Chip *c, const uint8_t *challenge, int size, uint8_t signature[128]);     /* its size, 0 on failure. Waits */
/* The same by a thread of the chip's own: @done comes later under session_lock(). False: too many are waiting */
typedef void ChipDone(void *user, const uint8_t *signature, int size);
bool chip_ask(Chip *c, const uint8_t *challenge, int size, ChipDone *done, void *user);
int chip_waiting(void);                             /* so many questions have no answer yet */
void chip_forget(void *user);                       /* it is not there any more: no @done for it */
Bus *bus_open(void);                                /* chip_qnx.c, or chip_test.c; NULL if there is none */
Bus *mfi_bus_open(const char *folder);              /* chip_mfi.c: software MFi from certificate.p7b + identity.pk8 */

/* ---- accessory.c: who the radio is, and that it is genuine ---- */
bool accessory_init(void);
void accessory_run(Conn *phone);                    /* takes over the connection */
int accessory_poll(void);
extern Chip chip;

/* ---- crypto.c ---- */
bool random_bytes(void *data, int size);
void hkdf(uint8_t out[32], const uint8_t *key, int size, const char *salt, const char *info);
void nonce_text(uint8_t nonce[12], const char *text);
void nonce_number(uint8_t nonce[12], uint64_t n);
void seal(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12], const void *more, int more_size, const uint8_t *in, int size);
bool unseal(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12], const void *more, int more_size, const uint8_t *in, int size);
typedef struct Srp { uint8_t salt[16], secret[32], verifier[384], public[384], key[64]; } Srp;
bool srp_start(Srp *s, const char *user, const char *password);
bool srp_check(Srp *s, const char *user, const uint8_t *peer, int size, const uint8_t proof[64], uint8_t answer[64]);

/* A connection whose bytes are cut into sealed blocks */
typedef struct Sealed { uint8_t in[32], out[32]; uint64_t came, went; uint8_t *part; int have; bool on; } Sealed;
bool sealed_send(Sealed *s, Conn *c, const uint8_t *data, int size);
bool sealed_input(Sealed *s, const uint8_t *data, int size, bool (*plain)(void *, const uint8_t *, int), void *user);
void sealed_free(Sealed *s);

/* ---- pair.c ---- */
bool pair_init(void);                               /* this radio's key and the phones it knows */
typedef struct Pair {
    Srp *srp; int step;
    uint8_t shared[32], theirs[32], ours[32];       /* after the second message of pair-verify */
    bool verified;
} Pair;
int pair_setup(Pair *p, const uint8_t *in, int size, uint8_t *out, int room);   /* size of the answer, -1: nonsense */
int pair_verify(Pair *p, const uint8_t *in, int size, uint8_t *out, int room);
/* The second proof with the chip: the phone's request gives 20 or 32 bytes to sign (their number, -1: nonsense), then comes the answer */
typedef struct Exchange { uint8_t ours[32], shared[32]; } Exchange;
int auth_begin(Exchange *x, const uint8_t *in, int size, uint8_t digest[32]);
int auth_finish(const Exchange *x, const uint8_t *signature, int length, uint8_t *out, int room);
void pair_free(Pair *p);
const uint8_t *pair_public(void);                   /* this radio's public key, 32 bytes */
const char *pair_device(void);                      /* this radio's name for the phone, like 02:11:22:33:44:55 */

/* ---- plist.c: Apple's binary property lists ---- */
typedef struct Plist Plist;
struct Plist {
    enum { P_BOOL = 1, P_INT, P_REAL, P_TEXT, P_DATA, P_ARRAY, P_DICT } kind;
    int64_t number; double real;
    char *text; int size;                           /* text and data; both also have a 0 behind */
    char *key;                                      /* in a dictionary */
    Plist *first, *last, *next;                     /* members */
};
Plist *plist_read(const uint8_t *data, int size);
int plist_write(const Plist *p, uint8_t **data);    /* 0 on failure; the caller frees @data */
void plist_free(Plist *p);
Plist *plist_dict(void);
Plist *plist_array(void);
/* @to a dictionary, or an array with @key NULL. The new member; a finished one is taken over */
Plist *plist_add(Plist *to, const char *key, Plist *member);
Plist *plist_int(Plist *to, const char *key, int64_t v);
Plist *plist_bool(Plist *to, const char *key, bool v);
Plist *plist_text(Plist *to, const char *key, const char *v);
Plist *plist_data(Plist *to, const char *key, const void *v, int size);
const Plist *plist_get(const Plist *p, const char *key);        /* NULL if @p is no dictionary or has none */
int64_t plist_get_int(const Plist *p, const char *key, int64_t otherwise);
const char *plist_get_text(const Plist *p, const char *key);    /* "" if there is none */

/* ---- session.c: control connection, commands, modes ---- */
extern int64_t clock_offset;                        /* the phone's clock minus ours, in NTP's 32.32 */
int session_open(void);                             /* waits for the phone in the network; the port, or -1 */
void session_close(void);
int session_poll(void);
bool session_expects(void);                         /* the phone may come and has not yet */
void session_invite(Conn *c);                       /* a connection to the phone's own service: ask it to come */
/* From any thread, also without a session: these, and session_ack(), session_touch(), session_key(), session_mic() and
   session_picture_lost() of platform.h */
enum { KEY_PLAY_PAUSE = 85, KEY_NEXT = 87, KEY_PREVIOUS = 88, KEY_CALL = 5, KEY_HANG_UP = 6 };      /* Android's numbers */
/*
 * Who has the screen and the main sound is written down by the phone; the radio asks. Take: until given back. Borrow: for a
 * while, then it goes back to where it was (reversing camera). What the radio takes or borrows it has at once, and what it
 * borrowed the phone cannot get before BRING_BACK. A loan is also remembered while there is no session.
 */
enum { TAKE = 1, GIVE_BACK, BORROW, BRING_BACK };
void session_transfer(bool screen, int how, const char *why);
bool session_runs(void);
const char *session_sound_kind(int ch);             /* of CH_MAIN or CH_ALTERNATE: "media", "telephony" ...; "": there is none */
void session_show(void);                            /* the user wants to see CarPlay */
void session_lock(bool on);                         /* the platform's thread holds it whenever it calls into these parts */

/* ---- info.c: what the radio tells the phone about itself; all values that only a real iPhone can judge ---- */
#define SOURCE_VERSION "320.17"
Plist *info_make(void);
Plist *info_modes(void);
int info_texts(char (*texts)[100], int most);       /* the same in short, for Bonjour; how many */
int64_t info_sound(int ch, int type);               /* the formats for a type of sound, as bits */
bool format_known(int64_t format, int *rate, int *voices);
int hid_touch(uint8_t report[5], bool down, int x, int y);
int hid_key(uint8_t report[1], int code, bool down, const char **device);
extern const char HID_TOUCH[], HID_MEDIA[], HID_PHONE[], DISPLAY[];

/* ---- media.c ---- */
typedef struct Screen Screen;
Screen *screen_open(const uint8_t key[32], int *port);
void screen_close(Screen *s);
void screen_ack(Screen *s);
typedef struct Stream Stream;
Stream *sound_open(int ch, const uint8_t in[32], const uint8_t out[32], int rate, int voices, int phone_port, int *port);
void sound_close(Stream *s);
void sound_mic(Stream *s, const int16_t *samples, int count);

/*
 * ---- what the program around it does: host.c for tests, radio_qnx.c in the radio ----
 * With these, video_data(), video_show(), video_end(), sound_start(), sound_data(), sound_stop(), mic_open() and the rates are as in
 * platform.h; there is no session_ack() for sound. All come under session_lock(), and none may wait for long.
 */
int platform_loop(const char *where);               /* sessions with each phone that comes; returns on errors only */
int loop_run(const char *where, int input, void (*line)(char *), int (*more)(void));   /* loop.c: the loop itself. @line gets what
                                                       @input (or -1) says; @more does what is due, time as in net_poll() */
int platform_no_chip(void);                         /* instead of the loop: no session is possible. The program's exit status */
void video_size(int w, int h);                      /* the phone's picture, before the first one and when it changes */
void radio_screen(bool on, bool by_phone);          /* the phone has the screen or not; who wanted that. After video_show() */
void radio_sound(bool on, bool lent);               /* the phone has the main sound or not; @lent: for a while, as for a call */
bool radio_heard(int ch, const uint8_t *data, int size);    /* before sound_data(); false: not to be played */
void radio_free(int bus, int device);               /* the radio's own drivers for an iPod let go of that phone. Takes a moment */
bool radio_turn(void);                              /* no other phone has a session: see ../platform/turn.c */
void radio_session(bool on);
void radio_state(const char *state);                /* the phone at the cable: a word of ../platform/show.c. From role.c and port_qnx.c */

/* ---- net_usb.c and role.c, for the program around them ---- */
void net_invite(void);                              /* ask the phone in the network to come (again) */
void role_end(const char *state);                   /* the phone becomes an ordinary device again, and @state is said. From any thread */
bool role_runs(void);                               /* the phone is the host and has our configuration */
void role_again(void);                              /* may it be asked once more? From any thread */
void role_allow(bool on);                           /* false: no phone is asked for now */
#endif
