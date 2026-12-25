/*
 * The V850 companion controller ("IOC") of the Harman CMC board, seen from the SPI link that
 * dev-ipc drives. It owns ignition, buttons, CAN and power in the real unit; here it runs the link
 * and leaves the message contents to the host.
 *
 * Link, recovered from dev-ipc 6.5.0 (byte wide SPI, two GPIO lines, falling edges):
 *   5e              start of communication
 *   a2 N            the host announces N bytes          -> ACK
 *   ch data...      those N bytes                       -> ACK
 *   (REQ)           the IOC has a message
 *   a1 00           the host asks for it                -> ACK
 *   <- a1 N         size, 0 for none                    -> ACK
 *   <- ch data...   those N bytes                       -> ACK
 * Channel 0 is flow control: version, channel count, then per channel bit 7 = may send and the
 * number of clients. Channel 1 is the watchdog and has no data.
 *
 * Channel 2 is the power state, in the order of onoff/main.lua: interface version (2), wake-up
 * reason (1 CAN), battery connect (0 normal), ignition (0 lock 1 off 2 accessory 3 on 4 start),
 * shutdown request, immediate shutdown request, anti-theft state (3 unlocked), anti-theft counter,
 * voltage event, lock time, power mode (1 standby 4 full operation). It is sent when the radio
 * opens or writes the channel, by default with the ignition on. A channel 2 message from the host
 * replaces it.
 *
 * Channel 3 is the touch panel, 01 and the raw x and y as 16 bit numbers, both 0 when released
 * (libmtouch-cmc.so). The display's pointer drives it.
 *
 * Channel 4 is the V850's own software (onoff/init.lua, onoff/main.lua, shutdown.lua). It runs either
 * its application or its boot loader, "bolo", which an update uses. Requests of the radio:
 *   11              reset, the V850 too, into the application
 *   21 fd           the same into the boot loader
 *   21 fe           what is running?  -> 61 fe, 1 boot loader, 2 application (3 the loader of the boot loader)
 *   13              switch the unit off
 *   21 fc           version of the boot loader: not known what a real one says, not answered
 * How the V850 resets the board is not known (it owns the power supply); here it is a power-on reset.
 * The boot loader has no model: only the answer to 21 fe is different until the next 11.
 *
 * Channel 6 is the car's CAN bus. To the radio: identifier (16 bit, high byte first) and data. The radio puts
 * the length in front; with 3 there is no data, and it is a request:
 *   03 03ff         which car? -> ffff and its family (bin/canservice: 1 PowerNet, 2 CUSW, 3 Fiat 330,
 *                   4 Fiat 520, 5 Fiat 940, 7 MP). It is asked ten times in 0.1 s; without an answer
 *                   canservice ends, and nobody publishes what the car sends
 * The car itself is four messages that a real bus repeats all the time, here once a second and when they
 * change, as long as a program of the radio has the channel open. "car gear P|R|N|D", "car speed KMH" and
 * "car light day|night" from the host change them. The fields are those of canservice's table; what is not
 * described at car_messages is zero.
 *
 * Channel 9 is the clock, which the V850 keeps while the unit is off (platform/clock/clock.lua): the time
 * on the display as seconds since 1970 (32 bit), year (16 bit), month, day, hour, minute, second. The radio
 * asks for nothing, it opens the channel, waits up to 2 s for this message and sets its clock by it; so it
 * is sent when the channel is opened. A message of the radio in the same form sets the V850's clock. All
 * ff would be a clock that was never set. Here the clock starts as QEMU's (-rtc) and a setting is lost with QEMU.
 *
 * Channel 18 is the text display of the instrument cluster (platform/platform_repetition.lua). The radio:
 *   4a              may texts be sent? -> 80 01 05, yes (06: not yet). Until then the radio sends none
 *   49 N line text  N characters of UTF-16, high byte first, for one line: 1 to 4 sound, 5 to 8 telephone,
 *                   0 clears. -> 80 01 and 01 taken, 02 send it again, 03 the length is wrong, 04 no such line
 * The real V850 hands the text to the cluster on CAN; here it only goes to the log, like all else. A cluster that has
 * no such line cannot be told from the emulator: every line is taken.
 *
 * chardev: text, one message per line, "<channel> <hex bytes>". Lines starting with ">" are what
 * the radio sent; a line without it, written by the host, is delivered to the radio, or is a "car" line.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "chardev/char-fe.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/ssi/ssi.h"
#include "ui/console.h"
#include "ui/input.h"
#include "system/rtc.h"
#include "system/runstate.h"
#include "chr_queue.h"
#include "omap3.h"

OBJECT_DECLARE_SIMPLE_TYPE(CmcIoc, CMC_IOC)

#define QUEUE 64
#define OUT_BYTES 65536         /* that wait for a program that reads slowly; more are dropped */
#define ACK_NS 20000
#define REQ_NS 100000
#define CAR_NS (1 * NANOSECONDS_PER_SECOND)

typedef struct { uint8_t len, d[255]; } IocMsg;         /* len counts channel and data */

struct CmcIoc {
    SSIPeripheral parent;
    CharBackend chr;
    ChrQueue out;
    qemu_irq req, ack;                                  /* active low */
    QEMUTimer *ack_timer, *req_timer;
    enum { IDLE, TX_LEN, TX_DATA, RX_ZERO, RX_LEN, RX_DATA } state;
    bool up;
    uint32_t pos, need;
    uint8_t buf[256];
    IocMsg q[QUEUE];
    uint32_t head, tail;
    char line[1024];
    uint32_t line_len;
    uint8_t power[12];                                  /* channel and message */
    uint8_t last[256];                                  /* latest channel 2 message of the radio */
    uint32_t last_len;
    int x, y;                                           /* pointer, 0..INPUT_EVENT_ABS_MAX */
    bool down, sent_down;
    bool boot_loader;                                   /* not the application */
    uint8_t clients;                                    /* flow control byte of channel 2 */
    uint8_t clock_clients;                              /* the same of channel 9 */
    uint8_t can_clients;                                /* and of channel 6 */
    uint8_t family;                                     /* of the car */
    uint8_t car[4][11];                                 /* its messages: channel, identifier, data */
    QEMUTimer *car_timer;
    time_t clock_offset;                                /* against QEMU's clock */
};

static const uint8_t power_on[12] = { 2, 2, 1, 0, 3, 0, 0, 3, 0, 0, 0, 4 };

/* A car with an automatic gearbox that stands in P by day. In the order of enum car_message */
enum car_message { CAR_ENGINE, CAR_GEARBOX, CAR_BODY, CAR_CONFIG };
static const uint8_t car_messages[4][11] = {
    { 6, 0x03, 0x22, 0, 0, 0, 0, 13 },                  /* engine speed, km/h * 128 (low byte first), gear engaged (13 P) */
    { 6, 0x03, 0x32, 0, 'P', 0, 0, 0, 0, 0xf8 },        /* gear shown, gear chosen (0 P), language (31 no change) */
    { 6, 0x02, 0xfa, 0, 1, 0xff },                      /* doors, bit 0 day, light of the buttons, bit 0 reverse */
    { 6, 0x03, 0x0a, 0, 0, 0, 0, 0, 1 },                /* byte 5: automatic gearbox */
};
/* Shown, chosen, engaged. The numbers of those chosen but P are the ones of the VP4R, another radio of the same cars */
static const struct { char name; uint8_t chosen, engaged; } gears[] = {
    { 'P', 0, 13 }, { 'R', 1, 11 }, { 'N', 2, 0 }, { 'D', 4, 1 },
};

static void ioc_kick(CmcIoc *s)
{
    if (s->up && s->head != s->tail && !timer_pending(s->req_timer)) {
        timer_mod(s->req_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + REQ_NS);
    }
}

static void ioc_req(void *opaque)
{
    CmcIoc *s = opaque;
    if (s->state != IDLE) {
        ioc_kick(s);
        return;
    }
    qemu_irq_raise(s->req);
    qemu_irq_lower(s->req);
}

static void ioc_ack(void *opaque)
{
    CmcIoc *s = opaque;
    qemu_irq_raise(s->ack);
    qemu_irq_lower(s->ack);
}

static void ioc_send(CmcIoc *s, const uint8_t *d, int len)
{
    if (s->tail - s->head == QUEUE) {
        qemu_log_mask(LOG_GUEST_ERROR, "cmc-ioc: the radio does not collect its messages\n");
        return;
    }
    s->q[s->tail % QUEUE].len = len;
    memcpy(s->q[s->tail % QUEUE].d, d, len);
    s->tail++;
    ioc_kick(s);
}

/* Channel 4 */
static void ioc_software(CmcIoc *s, const uint8_t *d, int len)
{
    int request = len == 1 ? d[0] : len == 2 ? d[0] << 8 | d[1] : 0;

    switch (request) {
    case 0x11:
    case 0x21fd:
        s->boot_loader = request != 0x11;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        break;
    case 0x13:
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        break;
    case 0x21fe:
        ioc_send(s, (uint8_t[]){ 4, 0x61, 0xfe, s->boot_loader ? 1 : 2 }, 4);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "cmc-ioc: request on channel 4 not known\n");
        break;
    }
}

/* Channel 9 */
static void ioc_send_clock(CmcIoc *s)
{
    uint8_t m[12] = { 9 };
    struct tm t;

    qemu_get_timedate(&t, s->clock_offset);
    stl_le_p(m + 1, mktimegm(&t));
    stw_le_p(m + 5, t.tm_year + 1900);
    m[7] = t.tm_mon + 1;
    m[8] = t.tm_mday;
    m[9] = t.tm_hour;
    m[10] = t.tm_min;
    m[11] = t.tm_sec;
    ioc_send(s, m, sizeof(m));
}

static void ioc_set_clock(CmcIoc *s, const uint8_t *d, int len)
{
    struct tm t;

    if (len != 11) {
        qemu_log_mask(LOG_UNIMP, "cmc-ioc: message on channel 9 not known\n");
        return;
    }
    qemu_get_timedate(&t, 0);                   /* qemu_timedate_diff() ignores "-rtc clock=vm" */
    s->clock_offset = (uint32_t)ldl_le_p(d) - mktimegm(&t);
}

/* Channel 6 */
static void ioc_car(CmcIoc *s)
{
    timer_mod(s->car_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CAR_NS);
    if (!s->up || !s->can_clients || s->boot_loader || s->power[4] < 2 || s->tail - s->head > QUEUE / 2) {
        return;                                         /* nobody listens, or the car is off */
    }
    for (int i = 0; i < ARRAY_SIZE(s->car); i++) {
        ioc_send(s, s->car[i], sizeof(s->car[i]));
    }
}

static void ioc_car_timer(void *opaque)
{
    ioc_car(opaque);
}

static void ioc_can(CmcIoc *s, const uint8_t *d, int len)
{
    if (len == 3 && d[0] == 3 && lduw_be_p(d + 1) == 0x3ff && !s->boot_loader) {
        ioc_send(s, (uint8_t[]){ 6, 0xff, 0xff, s->family }, 4);
    }
}

/* Channel 18 */
static void ioc_cluster(CmcIoc *s, const uint8_t *d, int len)
{
    int answer;

    if (s->boot_loader) {
        return;
    }
    if (len == 1 && d[0] == 0x4a) {
        answer = 5;
    } else if (len >= 3 && d[0] == 0x49) {
        answer = len == 3 + 2 * d[1] ? 1 : 3;
    } else {
        qemu_log_mask(LOG_UNIMP, "cmc-ioc: message on channel 18 not known\n");
        return;
    }
    ioc_send(s, (uint8_t[]){ 18, 0x80, 1, answer }, 4);
}

/* "car gear D" and so on, from the host */
static void ioc_set_car(CmcIoc *s, const char *line)
{
    char gear, light[6];
    unsigned speed;
    int end = 0;

    if (sscanf(line, "car gear %c%n", &gear, &end) == 1 && !line[end]) {
        for (int i = 0; i < ARRAY_SIZE(gears); i++) {
            if (gears[i].name == gear) {
                s->car[CAR_GEARBOX][4] = gear;
                s->car[CAR_GEARBOX][5] = gears[i].chosen;
                s->car[CAR_ENGINE][7] = gears[i].engaged;
                s->car[CAR_BODY][6] = gear == 'R';
            }
        }
    } else if (sscanf(line, "car speed %u%n", &speed, &end) == 1 && !line[end]) {
        stw_le_p(s->car[CAR_ENGINE] + 5, MIN(speed, 500) * 128);
    } else if (sscanf(line, "car light %5s%n", light, &end) == 1 && !line[end]) {
        s->car[CAR_BODY][4] = strcmp(light, "night") != 0;
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "cmc-ioc: not known: %s\n", line);
        return;
    }
    ioc_car(s);
}

static void ioc_message(CmcIoc *s)
{
    g_autoptr(GString) t = g_string_new(NULL);
    uint8_t clients, clock_clients;

    switch (s->buf[0]) {
    case 0:
        /* flow control: same channels, everything may be sent, one client each */
        clients = s->need > 5 ? s->buf[5] : 0;
        clock_clients = s->need > 12 ? s->buf[12] & 0x7f : 0;
        s->can_clients = s->need > 9 ? s->buf[9] & 0x7f : 0;
        for (int i = 3; i < s->need; i++) {
            s->buf[i] = 0x81;
        }
        s->up = true;
        ioc_send(s, s->buf, s->need);
        if (clients != s->clients) {
            s->clients = clients;
            qemu_log_mask(LOG_UNIMP, "ioc channel 2 flow control %02x\n", s->clients);
            ioc_send(s, s->power, sizeof(s->power));
        }
        if (clock_clients > s->clock_clients) {
            ioc_send_clock(s);
        }
        s->clock_clients = clock_clients;
        return;
    case 1:
        ioc_send(s, s->buf, 1);
        return;
    }
    if (s->buf[0] == 2 && (s->need != s->last_len || memcmp(s->last, s->buf, s->need))) {
        /* the radio repeats its state twice a second; answer when it says something new */
        s->last_len = s->need;
        memcpy(s->last, s->buf, s->need);
        ioc_send(s, s->power, sizeof(s->power));
    }
    g_string_printf(t, "> %u", s->buf[0]);
    for (int i = 1; i < s->need; i++) {
        g_string_append_printf(t, "%s%02x", i == 1 ? " " : "", s->buf[i]);
    }
    g_string_append_c(t, '\n');
    qemu_log_mask(LOG_UNIMP, "ioc %s", t->str);
    chr_queue_send(&s->out, NULL, 0, t->str, t->len);
    if (s->buf[0] == 4) {
        ioc_software(s, s->buf + 1, s->need - 1);
    } else if (s->buf[0] == 9) {
        ioc_set_clock(s, s->buf + 1, s->need - 1);
    } else if (s->buf[0] == 6) {
        ioc_can(s, s->buf + 1, s->need - 1);
    } else if (s->buf[0] == 18) {
        ioc_cluster(s, s->buf + 1, s->need - 1);
    }
}

static uint32_t ioc_transfer(SSIPeripheral *p, uint32_t v)
{
    CmcIoc *s = CMC_IOC(p);
    IocMsg *m = &s->q[s->head % QUEUE];
    uint8_t r = 0;
    bool ack = false;

    switch (s->state) {
    case IDLE:
        if (v == 0x5e) {
            s->up = false;
            s->head = s->tail = 0;
        } else if (v == 0xa2) {
            s->state = TX_LEN;
        } else if (v == 0xa1) {
            s->state = RX_ZERO;
        }
        break;
    case TX_LEN:
        s->need = v;
        s->pos = 0;
        s->state = v ? TX_DATA : IDLE;
        ack = true;
        break;
    case TX_DATA:
        s->buf[s->pos++] = v;
        if (s->pos == s->need) {
            s->state = IDLE;
            ack = true;
            ioc_message(s);
        }
        break;
    case RX_ZERO:
        s->state = RX_LEN;
        s->pos = 0;
        ack = true;
        break;
    case RX_LEN:
        s->need = s->head == s->tail ? 0 : m->len;
        r = s->pos ? s->need : 0xa1;
        if (s->pos++) {
            s->pos = 0;
            s->state = s->need ? RX_DATA : IDLE;
            ack = true;
        }
        break;
    case RX_DATA:
        r = m->d[s->pos++];
        if (s->pos == s->need) {
            s->state = IDLE;
            s->head++;
            ack = true;
            ioc_kick(s);
        }
        break;
    }
    if (ack) {
        timer_mod(s->ack_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ACK_NS);
    }
    return r;
}

static int ioc_can_receive(void *opaque)
{
    return 256;
}

static void ioc_receive(void *opaque, const uint8_t *b, int n)
{
    CmcIoc *s = opaque;

    for (; n--; b++) {
        if (*b != '\n') {
            if (s->line_len < sizeof(s->line) - 1) {
                s->line[s->line_len++] = *b;
            }
            continue;
        }
        char *p = s->line;
        uint8_t d[255];
        int len = 1;
        s->line[s->line_len] = 0;
        s->line_len = 0;
        if (g_str_has_prefix(p, "car ")) {
            ioc_set_car(s, p);
        }
        if (!g_ascii_isdigit(*p)) {
            continue;
        }
        d[0] = strtoul(p, &p, 10);
        while (len < sizeof(d)) {
            while (*p == ' ') {
                p++;
            }
            if (!g_ascii_isxdigit(p[0]) || !g_ascii_isxdigit(p[1])) {
                break;
            }
            d[len++] = g_ascii_xdigit_value(p[0]) << 4 | g_ascii_xdigit_value(p[1]);
            p += 2;
        }
        if (d[0] == 2 && len == sizeof(s->power)) {
            memcpy(s->power, d, len);
        }
        if (d[0] > 1) {
            ioc_send(s, d, len);
        }
    }
}

static void ioc_event(void *opaque, QEMUChrEvent event)
{
    CmcIoc *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        chr_queue_closed(&s->out);
        s->line_len = 0;
    }
}

/* the range that the driver maps to the 640x480 screen when it has no calibration */
#define TOUCH(v, lo, hi) ((lo) + (v) * ((hi) - (lo)) / INPUT_EVENT_ABS_MAX)

static void ioc_pointer(DeviceState *dev, QemuConsole *con, InputEvent *evt)
{
    CmcIoc *s = CMC_IOC(dev);
    if (evt->type == INPUT_EVENT_KIND_ABS) {
        InputMoveEvent *m = evt->u.abs.data;
        *(m->axis == INPUT_AXIS_X ? &s->x : &s->y) = m->value;
    } else if (evt->u.btn.data->button == INPUT_BUTTON_LEFT) {
        s->down = evt->u.btn.data->down;
    }
}

static void ioc_pointer_sync(DeviceState *dev)
{
    CmcIoc *s = CMC_IOC(dev);
    uint8_t m[6] = { 3, 1 };

    if (!s->up || (!s->down && !s->sent_down) ||
        (s->down && s->sent_down && s->tail - s->head > 4)) {
        return;                                         /* nothing to say, or moving too fast */
    }
    if (s->down) {
        stw_le_p(m + 2, TOUCH(s->x, 0x40, 0xf98));
        stw_le_p(m + 4, TOUCH(s->y, 0x80, 0xf60));
    }
    s->sent_down = s->down;
    ioc_send(s, m, sizeof(m));
}

static const QemuInputHandler ioc_touch = {
    .name = "CMC touch panel",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = ioc_pointer,
    .sync = ioc_pointer_sync,
};

static void ioc_realize(SSIPeripheral *p, Error **errp)
{
    CmcIoc *s = CMC_IOC(p);

    memcpy(s->power, power_on, sizeof(s->power));
    memcpy(s->car, car_messages, sizeof(s->car));
    s->car_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ioc_car_timer, s);
    s->ack_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ioc_ack, s);
    s->req_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ioc_req, s);
    qdev_init_gpio_out_named(DEVICE(s), &s->req, "req", 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->ack, "ack", 1);
    chr_queue_init(&s->out, &s->chr, TYPE_CMC_IOC, OUT_BYTES);
    qemu_chr_fe_set_handlers(&s->chr, ioc_can_receive, ioc_receive, ioc_event, NULL, s, NULL, true);
    qemu_input_handler_register(DEVICE(s), &ioc_touch);
}

static void ioc_reset(DeviceState *dev)
{
    CmcIoc *s = CMC_IOC(dev);
    s->state = IDLE;
    s->up = false;
    s->head = s->tail = 0;
    s->clients = s->clock_clients = s->can_clients = 0;
    s->last_len = 0;
    s->down = s->sent_down = false;
    timer_del(s->ack_timer);                /* the ignition stays as the car has it, the V850 its mode and its clock */
    timer_del(s->req_timer);
    timer_mod(s->car_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CAR_NS);
}

static const Property ioc_props[] = {
    DEFINE_PROP_CHR("chardev", CmcIoc, chr),
    DEFINE_PROP_UINT8("family", CmcIoc, family, 1),     /* -global cmc-ioc.family=N */
};

static void ioc_class_init(ObjectClass *oc, void *data)
{
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(oc);
    k->realize = ioc_realize;
    k->transfer = ioc_transfer;
    k->cs_polarity = SSI_CS_LOW;
    device_class_set_legacy_reset(DEVICE_CLASS(oc), ioc_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
    device_class_set_props(DEVICE_CLASS(oc), ioc_props);
}

static const TypeInfo ioc_types[] = {
    {
        .name = TYPE_CMC_IOC, .parent = TYPE_SSI_PERIPHERAL,
        .instance_size = sizeof(CmcIoc), .class_init = ioc_class_init,
    },
};
DEFINE_TYPES(ioc_types)
