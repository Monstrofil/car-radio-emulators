/*
 * The cable to the phone, as its parts know of each other: the USB port in both roles, what the radio is as a USB device, and
 * the network inside of this program. See ../CARPLAY.md, "By cable".
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *   driver (port_qnx.c, or usb_wire.c on a PC) --- role.c      who is host and who is device
 *                                               \- gadget.c    descriptors, requests, iAP2's pipe, network frames in blocks (ncm.c)
 *                                                     \- net_usb.c   lwIP, Bonjour (mdns.c), and what the other parts see as a Conn
 *
 * Everything here runs under session_lock(), and nothing waits.
 */
#ifndef CP_USB_H
#define CP_USB_H
#include "cp.h"

/* ---- the driver of the port. On the radio: port_qnx.c, which shares the port with the stock USB program, and musb.c ---- */

/*
 * The role. As host it reports the phone with role_found(). The phone gets its 5 V from the radio in both roles. false comes
 * also when we are the host already: we want nothing more of the phone, and other programs may have it
 */
void port_turn(bool device);
void port_again(void);                              /* as host: report a phone that is there once more */

/* As host: one control request of the phone's vendor kind. role_answer() comes later, always, in some seconds at most */
void port_ask(const uint8_t setup[8]);

/*
 * As device. Endpoints are numbers with bit 7 for "to the phone". The driver answers SET_ADDRESS itself and gives every other
 * request to gadget_setup(). A transfer ends with gadget_done(), never inside these functions; port_close() and a bus reset
 * drop it without. One transfer at a time for each endpoint; its bytes belong to the driver until then.
 */
enum { PACKET_0 = 64, BULK = 2, INTERRUPT = 3 };
void port_pull(bool on);                            /* the pull-up: the phone may see us */
bool port_high(void);                               /* high speed, else full */
void port_open(int endpoint, int kind, int packet); /* also begins its data toggle anew */
void port_close(int endpoint);
void port_read(int endpoint, uint8_t *to, int size);    /* until a short packet came or @size bytes, a multiple of the packet */
void port_write(int endpoint, const uint8_t *data, int size, bool end);     /* @end: the phone shall see the end, if need be by an
                                                       empty packet. Endpoint 0 with 0 bytes: the request is done */
void port_stall(int endpoint, bool on);             /* endpoint 0: the request is refused */

int port_poll(void);                                /* the driver's turn: all its reports come from in here or from net_take(). Time as in net_poll() */

/* ---- role.c. The driver reports ---- */
void role_start(bool only_device);                  /* @only_device: there is no change of roles, the phone is always the host */
void role_found(int vendor, int product);           /* as host: a device was plugged in and has its address */
void role_answer(const uint8_t *data, int size);    /* to port_ask(); -1: refused, or none in time */
void role_left(void);                               /* as host: it is off the bus */
enum { BUS_RESET, BUS_IDLE, BUS_AWAKE, BUS_GONE };  /* idle: for 3 ms nothing. Gone: only if the driver can know it */
void role_bus(int event);                           /* as device */
void role_configured(void);                         /* from gadget.c: the phone chose our configuration */
int role_poll(void);                                /* milliseconds until the next time, or -1 */

/* ---- gadget.c ---- */
void gadget_start(const uint8_t card[6]);           /* the address of the phone's end of the network */
void gadget_reset(void);                            /* bus reset, or the end */
void gadget_setup(const uint8_t setup[8]);          /* the driver: a request of the phone */
void gadget_done(int endpoint, int size);           /* the driver: a transfer is over */
bool gadget_iap2(const void *data, int size);       /* to the phone; false: it takes nothing any more */
void gadget_iap2_wait(bool on);                     /* take no more from the phone for now */
bool gadget_frame(const uint8_t *frame, int size);  /* an Ethernet frame to the phone; false: dropped */

/* ---- net_usb.c: what comes of it ---- */
bool net_usb_start(bool only_device);               /* also starts the port; behind pair_init(). Then net_poll() all the time */
void cable_up(bool on);                             /* the phone uses us, or no more */
void cable_iap2(const uint8_t *data, int size);
void cable_net(bool on);                            /* the network card */
void cable_frame(const uint8_t *frame, int size);

/* ---- ncm.c: Ethernet frames in blocks (USB-IF, Network Control Model 1.0, with 16-bit numbers and no checksum) ---- */
enum { FRAME_MIN = 14, FRAME_MAX = 1514, NCM_BLOCK = 16384, NCM_BLOCK_MIN = 2048, NCM_FRAMES = 32 };
int ncm_read(const uint8_t *block, int size, void (*frame)(const uint8_t *, int));  /* the number of frames; -1: not a sound block,
                                                       and then none of them was given away */
typedef struct NcmBlock { uint8_t data[NCM_BLOCK]; int size, count; struct { int at, size; } frame[NCM_FRAMES]; } NcmBlock;
void ncm_begin(NcmBlock *b);
bool ncm_add(NcmBlock *b, const uint8_t *frame, int size, int room);    /* false: full. @room: the largest block that the phone takes */
int ncm_end(NcmBlock *b, int number);               /* its size */

/* ---- mdns.c: the names on the cable (RFC 6762 and 6763), as far as two machines need them ---- */
enum { MDNS_PACKET = 1400, MDNS_TEXTS = 8 };
typedef struct Mdns {
    void (*send)(const uint8_t *packet, int size);  /* to ff02::fb, port 5353 */
    /* A service that we look for: where it is. Again if that changes */
    void (*found)(const char *name, const uint8_t address[16], int port);
} Mdns;
void mdns_start(const Mdns *calls, const char *host, const uint8_t address[16]);
void mdns_stop(void);                               /* without a goodbye: the cable is gone */
void mdns_offer(const char *type, const char *name, int port, const char texts[][100], int count);  /* port 0: no more */
void mdns_look(const char *type);                   /* like "_carplay-ctrl._tcp"; NULL: no more */
void mdns_input(const uint8_t *packet, int size);   /* from port 5353 of a machine on the cable */
int mdns_poll(void);
#endif
