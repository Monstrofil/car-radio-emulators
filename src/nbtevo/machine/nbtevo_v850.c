/*
 * BMW NBT EVO: the V850 vehicle controller's end of its SPI link to the OMAP.
 *
 * The V850 (the stock software says "IOC") is the master of McSPI2. What the
 * messages say is not decided here but by a program at the other end of a
 * character device (../v850.py). Here are the clock and the three lines beside
 * it. They have the names of the stock /etc/io-ipc-o5.cfg:
 *
 *   SRQ     from the OMAP, on a pin of the companion chip
 *   SACK    to the OMAP, GPIO8 pin 6
 *   TXDONE  from the OMAP, GPIO8 pin 4
 *
 * While the OMAP starts, only SRQ is used, low active: the loader and later the
 * plugin of the "starter" ask for one message each. From then on the driver
 * io-ipc sends and receives frames, with all three lines, high active:
 *
 *   OMAP to V850   SRQ high, SACK high, SRQ low, SACK low, the frame, SACK high,
 *                  TXDONE high
 *   V850 to OMAP   the frame, SACK high, TXDONE high
 *
 * This is what ioipc-spi-omap543x.so does, and the traces of the V850's own
 * driver, whose texts the head unit has in /opt/sys/etc/Trace.tr, name the same
 * edges in the same order.
 *
 * Wire format of the character device: a 16-bit little-endian length, followed
 * by that many bytes.
 *   QEMU -> program  2 bytes: the number of a request, counted from 1 after
 *                    each reset; it stays at 32767
 *                    more: 0 in 2 bytes, and then a frame of the OMAP as it was
 *                    clocked out, 16 to 4112 bytes
 *   program -> QEMU  the number of the request that this answers, 2 bytes, and
 *                    then the bytes to clock into the slave. Bit 15 set: this is
 *                    the last request of the start, frames follow
 *                    or 0 in 2 bytes, and then a frame for the OMAP. The next
 *                    one is not read before this one has got through
 *
 * INFERRED from the programs that use the lines, as no description of the link
 * is known:
 *   - During the start, the falling edge is the request. The plugin makes two in
 *     a row, low, high, low, but reads one message; so an edge that comes before
 *     the answer to the last one is complete is no new request. (Emulated, the
 *     two can be milliseconds apart: the answer has begun by then.)
 *   - When the line has been high for a while, the request has ended: the loader
 *     lets it go when it has got enough or has waited long enough. An answer
 *     that comes later, or what is left of one, is not sent.
 *   - After the last request, a line that stays high is SRQ. (The V850's traces
 *     have a "boot state" that ends with "SPI is ready for IPC".)
 *   - The length of a frame of the OMAP is in its first word, and both ends fill
 *     up to a multiple of 16 bytes. The OMAP's DMA would not end otherwise.
 *   - While one end sends, the other sends zeros, which are no message.
 *   - The clock is 1 MHz, the plugin's default for the other direction. Its time
 *     limits leave room for much less. (The V850 can do 250 kHz to 10 MHz.)
 * INVENTED: the V850 takes 100 us to react to a line, and gives a frame up when
 * the OMAP has not moved for a second.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "chardev/char-fe.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "chr_queue.h"
#include "nbtevo.h"

OBJECT_DECLARE_SIMPLE_TYPE(NbtevoV850State, NBTEVO_V850)

/* The longest message known is 7 + 8192 bytes, filled up to a multiple of 512 */
#define FRAME_MAX         (16 * KiB)
#define HEADER            2
#define NUMBER            2
#define NUMBER_MAX        INT16_MAX
#define NUMBER_LAST       (1u << 15)
/* A frame of the IPC: a header of 4 or 8 bytes and up to 4095 */
#define IPC_BLOCK         16
#define IPC_MAX           4112
#define QUEUE_MAX         (64 * KiB)    /* messages that nobody reads */
/* For each word of the slave, however long it is: all software here uses 8 bits */
#define BYTE_NS           (8 * SCALE_US)
#define END_NS            (100 * SCALE_MS)
#define REACTION_NS       (100 * SCALE_US)
#define GIVE_UP_NS        (1 * NANOSECONDS_PER_SECOND)
/* Between looks at a slave that is not ready, or at the clock */
#define PAUSE_NS          (2 * OMAP5_TIMER_MIN_NS)

enum {
    V850_START,                 /* SRQ makes requests */
    V850_IDLE,
    V850_ACKNOWLEDGED,          /* SACK is high until SRQ goes low */
    V850_TAKES, V850_SENDS,     /* a frame is under way */
    V850_DONE,                  /* SACK is high until TXDONE goes high */
    V850_STATES
};

struct NbtevoV850State {
    SysBusDevice parent_obj;
    CharBackend chr;
    ChrQueue queue;             /* a snapshot has a new program: not in it */
    DeviceState *mcspi;
    qemu_irq sack;
    QEMUTimer *timer;           /* the next byte, or the V850's next step */
    QEMUTimer *end;             /* the OMAP has not moved for too long */
    uint8_t in[HEADER + NUMBER + FRAME_MAX];
    unsigned in_length;
    bool resumed;               /* tell the new program about the request */

    uint8_t state;
    bool low, txdone;           /* the lines */
    bool ready;                 /* TXDONE has gone high since the frame */
    bool asked, answered, last;
    uint16_t number;
    uint32_t length, position;  /* of the frame under way */
    int64_t next;               /* when the next byte is complete */
    uint8_t frame[FRAME_MAX];
    uint32_t waiting;           /* length of a frame of the program */
    uint8_t taken[IPC_MAX];
};

static void v850_announce(NbtevoV850State *s)
{
    uint8_t message[HEADER + NUMBER];

    if (qemu_chr_fe_backend_connected(&s->chr)) {
        stw_le_p(message, NUMBER);
        stw_le_p(message + HEADER, s->number);
        chr_queue_send(&s->queue, message, HEADER, message + HEADER, NUMBER);
    }
}

static bool v850_clocks(NbtevoV850State *s)
{
    return s->position < s->length;
}

/*
 * Clock what is due by now. With more to come, the timer is set for it; at the
 * end of a frame it is set for the V850's next step.
 */
static void v850_clock(NbtevoV850State *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool takes = s->state == V850_TAKES;

    while (v850_clocks(s) && s->next <= now) {
        uint32_t word;

        if (!omap5_mcspi_clock(s->mcspi, takes ? 0 : s->frame[s->position],
                               takes ? &word : NULL)) {
            s->next = now + BYTE_NS;
            break;
        }
        if (takes) {
            s->taken[s->position] = word;
        }
        s->position++;
        s->next += BYTE_NS;
        if (takes && s->position == sizeof(uint32_t)) {
            uint32_t header = ldl_le_p(s->taken);

            /* length in bits 4 to 15; bit 30: a checksum of 4 bytes follows */
            s->length = ROUND_UP(sizeof(header) + extract32(header, 4, 12) +
                                 (extract32(header, 30, 1) ? 4 : 0), IPC_BLOCK);
            assert(s->length <= sizeof(s->taken));
        }
    }
    if (v850_clocks(s)) {
        timer_mod(s->timer, now + PAUSE_NS);
    } else if (s->state == V850_START) {
        timer_del(s->timer);
    } else {
        timer_mod(s->timer, now + REACTION_NS);
    }
}

/* Software looks at the slave: the timer may be late, on a busy host. */
static void v850_poll(void *opaque)
{
    NbtevoV850State *s = opaque;

    if (v850_clocks(s)) {
        v850_clock(s);
    }
}

static void v850_stop(NbtevoV850State *s)
{
    timer_del(s->timer);
    s->length = s->position = 0;
}

static void v850_transfer(NbtevoV850State *s, int state, unsigned length)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->state = state;
    s->length = length;
    s->position = 0;
    s->next = now + BYTE_NS;
    timer_mod(s->timer, s->next);
}

/* The V850's IPC driver: what it does next. */
static void v850_step(NbtevoV850State *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    switch (s->state) {
    case V850_IDLE:
        if (!s->low) {
            s->state = V850_ACKNOWLEDGED;
            qemu_set_irq(s->sack, 1);
        } else if (s->waiting) {
            v850_transfer(s, V850_SENDS, s->waiting);
        } else {
            return;
        }
        break;
    case V850_ACKNOWLEDGED:
        if (!s->low) {
            return;
        }
        qemu_set_irq(s->sack, 0);
        /* so much until the first word says more */
        v850_transfer(s, V850_TAKES, IPC_BLOCK);
        break;
    case V850_TAKES:
    case V850_SENDS:
        if (s->state == V850_TAKES) {
            uint8_t header[HEADER + NUMBER] = {};

            stw_le_p(header, NUMBER + s->length);
            if (qemu_chr_fe_backend_connected(&s->chr)) {
                chr_queue_send(&s->queue, header, sizeof(header), s->taken,
                               s->length);
            }
        } else {
            s->waiting = 0;
        }
        v850_stop(s);
        s->state = V850_DONE;
        s->ready = false;       /* it may be high from the frame before */
        qemu_set_irq(s->sack, 1);
        break;
    case V850_DONE:
        if (!s->ready) {
            return;
        }
        qemu_set_irq(s->sack, 0);
        s->state = V850_IDLE;
        timer_del(s->end);
        timer_mod(s->timer, now + REACTION_NS);
        return;
    default:
        return;
    }
    timer_mod(s->end, now + GIVE_UP_NS);
}

static void v850_parse(NbtevoV850State *s);

static void v850_timer(void *opaque)
{
    NbtevoV850State *s = opaque;

    if (v850_clocks(s)) {
        v850_clock(s);
    } else {
        v850_step(s);
        v850_parse(s);                  /* there may be room for a frame */
    }
}

/* A line moved: the V850 will see it. */
static void v850_react(NbtevoV850State *s)
{
    if (s->state != V850_START && !v850_clocks(s)) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                            REACTION_NS);
    }
}

static void v850_end(void *opaque)
{
    NbtevoV850State *s = opaque;

    if (s->state == V850_START) {
        /* SRQ has been high for long enough */
        s->asked = false;
        if (s->last && s->answered && !v850_clocks(s)) {
            s->state = V850_IDLE;
        }
        v850_stop(s);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "nbtevo-v850: the OMAP does not go on, "
                      "state %d, byte %u of %u\n", s->state, s->position,
                      s->length);
        qemu_set_irq(s->sack, 0);
        if (s->state == V850_SENDS) {
            s->waiting = 0;
        }
        s->state = V850_IDLE;
        v850_stop(s);
    }
    v850_react(s);
}

static void v850_request(void *opaque, int n, int level)
{
    NbtevoV850State *s = opaque;

    if (s->low == !level) {
        return;
    }
    s->low = !level;
    if (s->state != V850_START) {
        v850_react(s);
        return;
    }
    if (level) {
        timer_mod(s->end, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + END_NS);
        return;
    }
    timer_del(s->end);
    if (!s->asked || (s->answered && !v850_clocks(s))) {
        v850_stop(s);
        s->asked = true;
        s->answered = s->last = false;
        s->number = MIN(s->number + 1, NUMBER_MAX);
        v850_announce(s);
    }
}

static void v850_txdone(void *opaque, int n, int level)
{
    NbtevoV850State *s = opaque;

    if (s->txdone == level) {
        return;
    }
    s->txdone = level;
    if (level) {
        s->ready = true;
        v850_react(s);
    }
}

static void v850_answer(NbtevoV850State *s, unsigned number,
                        const uint8_t *data, unsigned length)
{
    if (s->state != V850_START || !s->asked || s->answered ||
        (number & ~NUMBER_LAST) != s->number) {
        qemu_log_mask(LOG_GUEST_ERROR, "nbtevo-v850: answer to request %u, "
                      "which has ended\n", number & ~NUMBER_LAST);
        return;
    }
    s->answered = true;
    s->last = number & NUMBER_LAST;
    memcpy(s->frame, data, length);
    v850_transfer(s, V850_START, length);
}

static void v850_frame(NbtevoV850State *s, const uint8_t *data, unsigned length)
{
    if (s->state == V850_START || length > IPC_MAX) {
        qemu_log_mask(LOG_GUEST_ERROR, "nbtevo-v850: a frame of %u bytes, "
                      "dropped\n", length);
        return;
    }
    s->waiting = ROUND_UP(length, IPC_BLOCK);
    memset(s->frame, 0, s->waiting);
    memcpy(s->frame, data, length);
    v850_react(s);
}

static int v850_can_receive(void *opaque)
{
    NbtevoV850State *s = opaque;

    return sizeof(s->in) - s->in_length;
}

/* What the program has sent, as far as there is room for it. */
static void v850_parse(NbtevoV850State *s)
{
    while (s->in_length >= HEADER) {
        unsigned length = lduw_le_p(s->in);
        unsigned total = HEADER + length, number;

        if (length <= NUMBER || length > NUMBER + FRAME_MAX) {
            error_report("nbtevo-v850: message of %u bytes from the program",
                         length);
            s->in_length = 0;           /* lost framing: start over */
            break;
        }
        if (s->in_length < total) {
            break;
        }
        number = lduw_le_p(s->in + HEADER);
        if (number) {
            v850_answer(s, number, s->in + HEADER + NUMBER, length - NUMBER);
        } else if (s->waiting) {
            return;
        } else {
            v850_frame(s, s->in + HEADER + NUMBER, length - NUMBER);
        }
        s->in_length -= total;
        memmove(s->in, s->in + total, s->in_length);
    }
    qemu_chr_fe_accept_input(&s->chr);
}

static void v850_receive(void *opaque, const uint8_t *buf, int size)
{
    NbtevoV850State *s = opaque;

    memcpy(s->in + s->in_length, buf, size);
    s->in_length += size;
    v850_parse(s);
}

static void v850_event(void *opaque, QEMUChrEvent event)
{
    NbtevoV850State *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        chr_queue_closed(&s->queue);
        s->in_length = 0;
    }
}

/* What has come of a message stays: the framing would be lost with it. */
static void v850_reset(Object *obj, ResetType type)
{
    NbtevoV850State *s = NBTEVO_V850(obj);

    v850_stop(s);
    timer_del(s->end);
    s->state = V850_START;
    s->low = s->txdone = s->ready = s->asked = s->answered = s->last = false;
    s->waiting = 0;
    s->number = 0;
    s->next = 0;
    memset(s->frame, 0, sizeof(s->frame));
    memset(s->taken, 0, sizeof(s->taken));
    chr_queue_reset(&s->queue);
}

static void v850_reset_exit(Object *obj, ResetType type)
{
    NbtevoV850State *s = NBTEVO_V850(obj);

    qemu_set_irq(s->sack, 0);
    v850_parse(s);                      /* a frame that waited is dropped */
}

static int v850_post_load(void *opaque, int version_id)
{
    NbtevoV850State *s = opaque;

    s->in_length = 0;
    s->resumed = true;
    return s->state >= V850_STATES || s->length > FRAME_MAX ||
           s->position > s->length || s->waiting > IPC_MAX ||
           (s->state == V850_TAKES && s->length > IPC_MAX) ? -EINVAL : 0;
}

/* The program of a resumed VM is a new process that has seen nothing yet. */
static void v850_vm_state(void *opaque, bool running, RunState state)
{
    NbtevoV850State *s = opaque;

    if (running && s->resumed) {
        s->resumed = false;
        if (s->asked && !s->answered) {
            v850_announce(s);
        }
    }
}

static const VMStateDescription v850_vmstate = {
    .name = TYPE_NBTEVO_V850,
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = v850_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, NbtevoV850State),
        VMSTATE_TIMER_PTR(end, NbtevoV850State),
        VMSTATE_UINT8(state, NbtevoV850State),
        VMSTATE_BOOL(low, NbtevoV850State),
        VMSTATE_BOOL(txdone, NbtevoV850State),
        VMSTATE_BOOL(ready, NbtevoV850State),
        VMSTATE_BOOL(asked, NbtevoV850State),
        VMSTATE_BOOL(answered, NbtevoV850State),
        VMSTATE_BOOL(last, NbtevoV850State),
        VMSTATE_UINT16(number, NbtevoV850State),
        VMSTATE_UINT32(length, NbtevoV850State),
        VMSTATE_UINT32(position, NbtevoV850State),
        VMSTATE_INT64(next, NbtevoV850State),
        VMSTATE_UINT8_ARRAY(frame, NbtevoV850State, FRAME_MAX),
        VMSTATE_UINT32(waiting, NbtevoV850State),
        VMSTATE_UINT8_ARRAY(taken, NbtevoV850State, IPC_MAX),
        VMSTATE_END_OF_LIST()
    }
};

static void v850_realize(DeviceState *dev, Error **errp)
{
    NbtevoV850State *s = NBTEVO_V850(dev);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, v850_timer, s);
    s->end = timer_new_ns(QEMU_CLOCK_VIRTUAL, v850_end, s);
    chr_queue_init(&s->queue, &s->chr, TYPE_NBTEVO_V850, QUEUE_MAX);
    qemu_chr_fe_set_handlers(&s->chr, v850_can_receive, v850_receive,
                             v850_event, NULL, s, NULL, true);
    qemu_add_vm_change_state_handler(v850_vm_state, s);
}

static void v850_init(Object *obj)
{
    qdev_init_gpio_in_named(DEVICE(obj), v850_request, "request", 1);
    qdev_init_gpio_in_named(DEVICE(obj), v850_txdone, "txdone", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &NBTEVO_V850(obj)->sack, "sack", 1);
}

static const Property v850_properties[] = {
    DEFINE_PROP_CHR("chardev", NbtevoV850State, chr),
};

static void v850_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = v850_realize;
    dc->vmsd = &v850_vmstate;
    dc->user_creatable = false;         /* nbtevo_v850_create() */
    device_class_set_props(dc, v850_properties);
    RESETTABLE_CLASS(klass)->phases.hold = v850_reset;
    RESETTABLE_CLASS(klass)->phases.exit = v850_reset_exit;
}

DeviceState *nbtevo_v850_create(Chardev *program, DeviceState *mcspi)
{
    DeviceState *dev = qdev_new(TYPE_NBTEVO_V850);

    NBTEVO_V850(dev)->mcspi = mcspi;
    if (program) {
        qdev_prop_set_chr(dev, "chardev", program);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    omap5_mcspi_set_master(mcspi, v850_poll, dev);
    return dev;
}

static const TypeInfo nbtevo_v850_types[] = {
    {
        .name = TYPE_NBTEVO_V850,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(NbtevoV850State),
        .instance_init = v850_init,
        .class_init = v850_class_init,
    },
};

DEFINE_TYPES(nbtevo_v850_types)
