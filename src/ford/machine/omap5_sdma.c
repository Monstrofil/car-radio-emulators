/*
 * OMAP system DMA controller (sDMA, Linux "ti,omap5430-sdma"): 32 logical
 * channels, 127 request lines, four interrupt lines.
 *
 * A synchronised channel moves one element, frame, block or packet for each
 * request. Request lines are level inputs here: the peripheral holds its line
 * for as long as it wants data moved. Transfers run from a timer, outside the
 * register write that started them. (A bottom half would not do: block reads
 * inside a peripheral's register access run those in the middle of it.)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "exec/address-spaces.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(Omap5SdmaState, OMAP5_SDMA)

#define SDMA_CHANNELS 32
#define SDMA_REQUESTS 128
#define SDMA_LINES    4
#define SDMA_BUDGET   65536               /* elements per timer run */
#define SDMA_PAUSE_NS (250 * SCALE_US)    /* before it goes on: 1 GB/s */

/* channel registers, offsets from 0x80 + channel * 0x60 */
enum {
    C_CCR = 0x00, C_CLNK = 0x04, C_CICR = 0x08, C_CSR = 0x0c, C_CSDP = 0x10,
    C_CEN = 0x14, C_CFN = 0x18, C_CSSA = 0x1c, C_CDSA = 0x20, C_CSEI = 0x24,
    C_CSFI = 0x28, C_CDEI = 0x2c, C_CDFI = 0x30, C_CSAC = 0x34, C_CDAC = 0x38,
    C_CCEN = 0x3c, C_CCFN = 0x40, C_COLOR = 0x44, C_SIZE = 0x60,
};

#define CEN_MASK      0x00ffffffu
#define CFN_MASK      0x0000ffffu
#define TYPE_RESERVED 3                   /* in CSDP: 0..2 are 1, 2, 4 bytes */

#define CCR_FS        (1u << 5)
#define CCR_ENABLE    (1u << 7)
#define CCR_RD_ACTIVE (1u << 9)
#define CCR_WR_ACTIVE (1u << 10)
#define CCR_CONST_FILL (1u << 16)
#define CCR_BS        (1u << 18)
#define CCR_SRC_SYNC  (1u << 24)
#define CLNK_ENABLE   (1u << 15)
#define CSR_HALF      (1u << 2)
#define CSR_FRAME     (1u << 3)
#define CSR_LAST      (1u << 4)
#define CSR_BLOCK     (1u << 5)
#define CSR_SYNC      (1u << 6)
#define CSR_PACKET    (1u << 7)

typedef struct SdmaChannel {
    uint32_t regs[C_SIZE / 4];
    uint32_t src, dst;              /* current addresses */
    uint32_t element, frame;        /* transferred so far */
    uint64_t burst;                 /* elements left of the last request */
    bool ended;                     /* CCFN still tells the end of a block */
} SdmaChannel;

struct Omap5SdmaState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq[SDMA_LINES];
    QEMUTimer *timer;
    SdmaChannel ch[SDMA_CHANNELS];
    uint8_t request[SDMA_REQUESTS];
    uint32_t status[SDMA_LINES], enable[SDMA_LINES], sysconfig, gcr;
};

#define CH(c, r) ((c)->regs[(r) / 4])

static void sdma_schedule(Omap5SdmaState *s, int ns)
{
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

static void sdma_update(Omap5SdmaState *s)
{
    for (int i = 0; i < SDMA_LINES; i++) {
        qemu_set_irq(s->irq[i], (s->status[i] & s->enable[i]) != 0);
    }
}

static void sdma_event(Omap5SdmaState *s, int n, uint32_t bits)
{
    SdmaChannel *c = &s->ch[n];

    bits &= CH(c, C_CICR);
    if (bits) {
        CH(c, C_CSR) |= bits;
        for (int i = 0; i < SDMA_LINES; i++) {
            s->status[i] |= 1u << n;
        }
    }
}

static int sdma_sync(SdmaChannel *c)
{
    return (CH(c, C_CCR) & 0x1f) | ((CH(c, C_CCR) >> 19) & 3) << 5;
}

static void sdma_start(SdmaChannel *c)
{
    c->src = CH(c, C_CSSA);
    c->dst = CH(c, C_CDSA);
    c->element = c->frame = c->burst = 0;
}

static unsigned sdma_type(SdmaChannel *c)
{
    return CH(c, C_CSDP) & 3;
}

/* Address of the element after this one, for an addressing mode of CCR. */
static uint32_t sdma_step(uint32_t addr, unsigned mode, unsigned size,
                          bool frame_end, uint32_t ei, uint32_t fi)
{
    switch (mode) {
    case 0:                                 /* constant */
        return addr;
    case 1:                                 /* post-increment */
        return addr + size;
    case 2:                                 /* single index */
        return addr + size + (int16_t)ei - 1;
    default:                                /* double index */
        return addr + size + (frame_end ? fi - 1 : (int16_t)ei - 1);
    }
}

/* Move one element. Returns false when the block has ended. */
static bool sdma_element(Omap5SdmaState *s, int n)
{
    SdmaChannel *c = &s->ch[n];
    uint32_t ccr = CH(c, C_CCR);
    unsigned size = 1 << sdma_type(c);
    uint32_t value = 0;
    bool frame_end;

    assert(size <= sizeof(value));
    if (ccr & CCR_CONST_FILL) {
        value = CH(c, C_COLOR);
    } else {
        address_space_read(&address_space_memory, c->src,
                           MEMTXATTRS_UNSPECIFIED, &value, size);
    }
    address_space_write(&address_space_memory, c->dst, MEMTXATTRS_UNSPECIFIED,
                        &value, size);
    if (!(CH(c, C_CSR) & CSR_FRAME)) {
        c->ended = false;
    }
    c->element++;
    frame_end = c->element >= CH(c, C_CEN);
    c->src = sdma_step(c->src, (ccr >> 12) & 3, size, frame_end,
                       CH(c, C_CSEI), CH(c, C_CSFI));
    c->dst = sdma_step(c->dst, (ccr >> 14) & 3, size, frame_end,
                       CH(c, C_CDEI), CH(c, C_CDFI));
    if (frame_end) {
        c->element = 0;
        c->frame++;
        if (c->frame >= CH(c, C_CFN)) {
            c->ended = true;
            sdma_event(s, n, CSR_FRAME | CSR_LAST | CSR_BLOCK);
            return false;
        }
        sdma_event(s, n, CSR_FRAME);
    }
    return true;
}

/* Elements that one request stands for. */
static uint64_t sdma_burst(SdmaChannel *c)
{
    uint32_t ccr = CH(c, C_CCR);

    switch (ccr & (CCR_FS | CCR_BS)) {
    case 0:
        return 1;
    case CCR_FS:
        return CH(c, C_CEN);
    case CCR_BS:
        return (uint64_t)CH(c, C_CEN) * CH(c, C_CFN);
    default:                                /* packet: size in the frame index */
        return (ccr & CCR_SRC_SYNC ? CH(c, C_CSFI) : CH(c, C_CDFI)) & 0xffff;
    }
}

/*
 * A run ends after SDMA_BUDGET elements, also in the middle of a burst: the
 * emulator does nothing else meanwhile.
 */
static void sdma_run(void *opaque)
{
    Omap5SdmaState *s = opaque;
    int budget = SDMA_BUDGET;
    bool again = false;

    for (int n = 0; n < SDMA_CHANNELS; n++) {
        SdmaChannel *c = &s->ch[n];

        while (CH(c, C_CCR) & CCR_ENABLE) {
            int sync = sdma_sync(c);
            bool more = CH(c, C_CEN) && CH(c, C_CFN);

            if (sync && !c->burst && !s->request[sync]) {
                break;
            }
            if (budget <= 0) {
                again = true;
                break;
            }
            if (sdma_type(c) == TYPE_RESERVED) {
                qemu_log_mask(LOG_GUEST_ERROR, "sdma: channel %d has the "
                              "reserved data type 3 and is stopped\n", n);
                CH(c, C_CCR) &= ~CCR_ENABLE;
                break;
            }
            if (!c->burst) {
                c->burst = MAX(sync ? sdma_burst(c) : CH(c, C_CEN), 1);
            }
            do {
                more = more && sdma_element(s, n);
                budget--;
                /* an element may reach registers, also those of its channel */
            } while (more && c->burst && --c->burst && budget > 0 &&
                     (CH(c, C_CCR) & CCR_ENABLE) &&
                     sdma_type(c) != TYPE_RESERVED);
            if (!more) {
                uint32_t link = CH(c, C_CLNK);

                c->burst = 0;
                CH(c, C_CCR) &= ~CCR_ENABLE;
                if (link & CLNK_ENABLE) {
                    SdmaChannel *next = &s->ch[link & 0x1f];

                    sdma_start(next);
                    CH(next, C_CCR) |= CCR_ENABLE;
                    again = true;
                }
            }
        }
    }
    sdma_update(s);
    if (again) {
        sdma_schedule(s, SDMA_PAUSE_NS);
    }
}

static void sdma_request(void *opaque, int line, int level)
{
    Omap5SdmaState *s = opaque;

    s->request[line] = level;
    if (level) {
        sdma_schedule(s, 0);
    }
}

/* The request lines are the peripherals', which hold them as they want. */
static void sdma_reset(DeviceState *dev)
{
    Omap5SdmaState *s = OMAP5_SDMA(dev);

    timer_del(s->timer);
    memset(s->ch, 0, sizeof(s->ch));
    memset(s->status, 0, sizeof(s->status));
    memset(s->enable, 0, sizeof(s->enable));
    s->sysconfig = 0;
    s->gcr = 0x00010010;
    sdma_update(s);
}

static uint64_t sdma_read(void *opaque, hwaddr offset, unsigned size)
{
    Omap5SdmaState *s = opaque;
    SdmaChannel *c;

    if (offset >= 0x80 && offset < 0x80 + SDMA_CHANNELS * C_SIZE) {
        c = &s->ch[(offset - 0x80) / C_SIZE];
        offset = (offset - 0x80) % C_SIZE;
        switch (offset) {
        case C_CSAC:
            return c->src;
        case C_CDAC:
            return c->dst;
        /*
         * What is left, not what is done: deva-ctrl-mcbsp-omap4 takes both
         * from CEN and CFN. At the end of a block it expects CCFN to be 0,
         * although the channel is linked to itself; so the counters are loaded
         * again with the next request, here 0.17 ms later. The emulated CPU
         * may need longer to get there, so the 0 stays until the guest has
         * cleared the event.
         */
        case C_CCEN:
            return CH(c, C_CEN) - (c->ended ? 0 : c->element);
        case C_CCFN:
            return c->ended ? 0 : CH(c, C_CFN) - c->frame;
        default:
            return c->regs[offset / 4];
        }
    }
    switch (offset) {
    case 0x00:
        return 0x00010900;                  /* revision, OMAP4/5 */
    case 0x08 ... 0x14:
        return s->status[(offset - 0x08) / 4];
    case 0x18 ... 0x24:
        return s->enable[(offset - 0x18) / 4];
    case 0x28:
        return 1;                           /* reset done */
    case 0x2c:
        return s->sysconfig;
    case 0x64:
        return 0x001c0000;                  /* constant fill, transparent copy */
    case 0x6c:
        return 0x1ff;                       /* addressing modes */
    case 0x70:
        return 0xf3;                        /* synchronisation modes, linking */
    case 0x74:
        return 0x1ffe;                      /* interrupt sources */
    case 0x78:
        return s->gcr;
    default:
        return 0;
    }
}

static void sdma_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Omap5SdmaState *s = opaque;
    SdmaChannel *c;

    if (offset >= 0x80 && offset < 0x80 + SDMA_CHANNELS * C_SIZE) {
        c = &s->ch[(offset - 0x80) / C_SIZE];
        offset = (offset - 0x80) % C_SIZE;
        switch (offset) {
        case C_CCR:
            if (value & ~CH(c, C_CCR) & CCR_ENABLE) {
                sdma_start(c);
                c->ended = false;
                sdma_schedule(s, 0);
            }
            CH(c, C_CCR) = value & ~(CCR_RD_ACTIVE | CCR_WR_ACTIVE);
            break;
        case C_CSR:
            CH(c, C_CSR) &= ~value;
            break;
        case C_CSAC ... C_CCFN:
            break;
        case C_CEN:
            CH(c, C_CEN) = value & CEN_MASK;
            break;
        case C_CFN:
            CH(c, C_CFN) = value & CFN_MASK;
            break;
        default:
            c->regs[offset / 4] = value;
            break;
        }
        return;
    }
    switch (offset) {
    case 0x08 ... 0x14:
        s->status[(offset - 0x08) / 4] &= ~value;
        break;
    case 0x18 ... 0x24:
        s->enable[(offset - 0x18) / 4] = value;
        break;
    case 0x2c:
        if (value & 2) {
            sdma_reset(DEVICE(s));
        }
        s->sysconfig = value & ~2;
        break;
    case 0x78:
        s->gcr = value;
        break;
    }
    sdma_update(s);
}

static const MemoryRegionOps sdma_ops = {
    .read = sdma_read,
    .write = sdma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static int sdma_post_load(void *opaque, int version_id)
{
    sdma_schedule(OMAP5_SDMA(opaque), 0);
    return 0;
}

static const VMStateDescription sdma_channel_vmstate = {
    .name = "omap5-sdma-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, SdmaChannel, C_SIZE / 4),
        VMSTATE_UINT32(src, SdmaChannel),
        VMSTATE_UINT32(dst, SdmaChannel),
        VMSTATE_UINT32(element, SdmaChannel),
        VMSTATE_UINT32(frame, SdmaChannel),
        VMSTATE_UINT64(burst, SdmaChannel),
        VMSTATE_BOOL(ended, SdmaChannel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription sdma_vmstate = {
    .name = TYPE_OMAP5_SDMA,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = sdma_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, Omap5SdmaState, SDMA_CHANNELS, 1,
                             sdma_channel_vmstate, SdmaChannel),
        VMSTATE_UINT8_ARRAY(request, Omap5SdmaState, SDMA_REQUESTS),
        VMSTATE_UINT32_ARRAY(status, Omap5SdmaState, SDMA_LINES),
        VMSTATE_UINT32_ARRAY(enable, Omap5SdmaState, SDMA_LINES),
        VMSTATE_UINT32(sysconfig, Omap5SdmaState),
        VMSTATE_UINT32(gcr, Omap5SdmaState),
        VMSTATE_END_OF_LIST()
    }
};

static void sdma_init(Object *obj)
{
    Omap5SdmaState *s = OMAP5_SDMA(obj);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sdma_run, s);
    memory_region_init_io(&s->iomem, obj, &sdma_ops, s, TYPE_OMAP5_SDMA,
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (int i = 0; i < SDMA_LINES; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    qdev_init_gpio_in(DEVICE(obj), sdma_request, SDMA_REQUESTS);
}

static void sdma_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), sdma_reset);
    DEVICE_CLASS(klass)->vmsd = &sdma_vmstate;
}

static const TypeInfo omap5_sdma_types[] = {
    {
        .name = TYPE_OMAP5_SDMA,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5SdmaState),
        .instance_init = sdma_init,
        .class_init = sdma_class_init,
    },
};

DEFINE_TYPES(omap5_sdma_types)
