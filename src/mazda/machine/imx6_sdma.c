/*
 * i.MX6 smart DMA controller, as seen by the driver.
 *
 * The real block is a small RISC core that runs scripts from its own ROM and
 * from RAM. The ROM is not available and the scripts in RAM call routines in
 * it, so scripts are not executed. Modelled is what two of them do:
 *
 *  - the boot script on channel 0: load program memory, data memory and
 *    channel contexts;
 *  - mcu_2_ssish, which the stock kernel loads into RAM: memory to the two
 *    transmit registers of an SSI in turn, one watermark per DMA request. It
 *    keeps its state in the registers and scratch words of its channel
 *    context, as the original does. What was read from the script: the
 *    order of the accesses, the sample sizes, the scratch words. What its
 *    ROM routines do with a buffer descriptor is taken from the public
 *    description of the descriptors (reference manual, Linux driver).
 *
 * Starting a channel with any other script is logged.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <zlib.h>
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "qom/object.h"
#include "dma_ram.h"

#define TYPE_IMX6_SDMA "imx6-sdma"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6SdmaState, IMX6_SDMA)

enum {
    C0PTR = 0x000 / 4, INTR = 0x004 / 4, STATSTOP = 0x008 / 4,
    START = 0x00c / 4, EVTOVR = 0x010 / 4, DSPOVR = 0x014 / 4,
    HOSTOVR = 0x018 / 4, EVTPEND = 0x01c / 4, RESET_ = 0x024 / 4,
    INTRMSK = 0x02c / 4, CONFIG = 0x038 / 4, CHN0ADDR = 0x05c / 4,
    CHNPRI_0 = 0x100 / 4, CHNPRI_31 = 0x17c / 4,
    CHNENBL_0 = 0x200 / 4, CHNENBL_47 = 0x2bc / 4,
};

#define BD_DONE  0x01
#define BD_WRAP  0x02
#define BD_CONT  0x04
#define BD_INTR  0x08

#define C0_SETDM  0x01
#define C0_GETDM  0x02
#define C0_SETPM  0x04
#define C0_GETPM  0x08

#define RAM_WORDS 0x1000                /* from address 0x800 on */
#define CHANNELS  32
#define EVENTS    48

/* Words of a channel context, at address 0x800 + 32 * channel */
enum {
    CTX_PC = 0, CTX_R4 = 2 + 4, CTX_R6 = 2 + 6, CTX_R7 = 2 + 7,
    CTX_LEFT = 29, CTX_BUFFER = 30, CTX_WORDS = 32,
};

/* mcu_2_ssish: entry, the instruction after its "done", end, checksum */
#define SSISH_ENTRY  6242
#define SSISH_RESUME 6320
#define SSISH_END    6331
#define SSISH_CRC    0x12d9162a

/* The first transmit registers of the SSIs: all that mcu_2_ssish serves */
static const uint32_t ssi_tx[] = { 0x02028000, 0x0202c000, 0x02030000 };

#define TURN_BURSTS  8                  /* per change of a request line */
#define TURN_BDS     4                  /* descriptors opened per burst */

struct Imx6SdmaState {
    SysBusDevice parent_obj;
    MemoryRegion io;
    qemu_irq irq;
    uint32_t regs[0x300 / 4];
    uint32_t ram[RAM_WORDS];
    bool request[EVENTS];
    bool busy;
};

static void sdma_update_irq(Imx6SdmaState *s)
{
    qemu_set_irq(s->irq, s->regs[INTR] != 0);
}

/* The boot script: one command per buffer descriptor of channel 0 */
static void sdma_channel0(Imx6SdmaState *s)
{
    uint32_t ccb[2], bd[3];

    ram_read(s->regs[C0PTR], ccb, sizeof(ccb));
    hwaddr at = le32_to_cpu(ccb[0]) ?: le32_to_cpu(ccb[1]);

    for (int n = 0; n < 256; n++) {
        ram_read(at, bd, sizeof(bd));
        uint32_t mode = le32_to_cpu(bd[0]);
        uint32_t buf = le32_to_cpu(bd[1]), ext = le32_to_cpu(bd[2]);
        uint32_t count = mode & 0xffff, status = extract32(mode, 16, 8);
        uint32_t command = extract32(mode, 24, 8), word, bytes;

        if (!(status & BD_DONE)) {
            break;
        }
        switch (command & 0xf) {
        case C0_SETPM:                  /* 16-bit words */
        case C0_GETPM:
            word = ext / 2;
            bytes = count * 2;
            break;
        case C0_SETDM:                  /* 32-bit words */
        case C0_GETDM:
            word = ext;
            bytes = count * 4;
            break;
        default:
            word = 0;
            bytes = 0;
        }
        if (!bytes || word < 0x800 || word * 4ull + bytes >
            (0x800 + RAM_WORDS) * 4ull) {
            qemu_log_mask(LOG_UNIMP, "sdma: boot command 0x%02x address "
                          "0x%04x count %u\n", command, ext, count);
        } else if (command & (C0_SETPM | C0_SETDM)) {
            ram_read(buf, &s->ram[word - 0x800], bytes);
        } else {
            ram_write(buf, &s->ram[word - 0x800], bytes);
        }
        mode &= ~(BD_DONE << 16);
        bd[0] = cpu_to_le32(mode);
        ram_write(at, bd, 4);
        if (status & BD_WRAP) {
            break;
        }
        at += sizeof(bd);
    }
    s->regs[INTR] |= 1;
    s->regs[STATSTOP] &= ~1u;
    sdma_update_irq(s);
}

static void sdma_stop(Imx6SdmaState *s, int c, const char *why)
{
    s->regs[STATSTOP] &= ~(1u << c);
    if (why) {
        qemu_log_mask(LOG_UNIMP, "sdma: channel %d stops: %s\n", c, why);
    }
}

/* Does the program memory hold the script that is modelled here? */
static bool sdma_is_ssish(Imx6SdmaState *s)
{
    const uint8_t *code = (const uint8_t *)s->ram;      /* as loaded */

    return crc32(0, code + (SSISH_ENTRY - 0x1000) * 2,
                 (SSISH_END - SSISH_ENTRY) * 2) == SSISH_CRC;
}

/* Take the next buffer descriptor; false: there is none */
static bool sdma_open_bd(Imx6SdmaState *s, int c, uint32_t *ctx)
{
    hwaddr ccb = s->regs[C0PTR] + c * 16;
    uint32_t p[2], bd[2];

    if (!ram_read(ccb, p, sizeof(p)) || !ram_read(le32_to_cpu(p[0]) ?:
                                    le32_to_cpu(p[1]), bd, sizeof(bd))) {
        sdma_stop(s, c, "no memory at the buffer descriptor");
        return false;
    }
    ctx[CTX_R4] = le32_to_cpu(bd[0]);
    if (!(ctx[CTX_R4] >> 16 & BD_DONE)) {
        sdma_stop(s, c, NULL);          /* software is late: underrun */
        return false;
    }
    ctx[CTX_LEFT] = ctx[CTX_R4] & 0xffff;
    ctx[CTX_BUFFER] = le32_to_cpu(bd[1]);
    return true;
}

/* Hand a buffer back and go to the next descriptor */
static void sdma_close_bd(Imx6SdmaState *s, int c, uint32_t *ctx)
{
    hwaddr ccb = s->regs[C0PTR] + c * 16;
    uint32_t p[2], mode = ctx[CTX_R4] & ~(BD_DONE << 16), at;

    ram_read(ccb, p, sizeof(p));
    at = le32_to_cpu(p[0]) ?: le32_to_cpu(p[1]);
    stl_le_p(&ctx[CTX_R4], mode);
    ram_write(at, &ctx[CTX_R4], 4);
    ctx[CTX_R4] = mode;
    p[0] = mode >> 16 & BD_WRAP ? p[1] : cpu_to_le32(at + 12);
    ram_write(ccb, p, 4);
    if (mode >> 16 & BD_INTR) {
        s->regs[INTR] |= 1u << c;
        sdma_update_irq(s);
    }
    if (!(mode >> 16 & BD_CONT)) {
        sdma_stop(s, c, NULL);
    }
}

static bool is_ssi_tx(uint32_t addr)
{
    for (int i = 0; i < ARRAY_SIZE(ssi_tx); i++) {
        if (addr == ssi_tx[i]) {
            return true;
        }
    }
    return false;
}

static void sdma_to_peripheral(uint32_t addr, uint32_t value)
{
    uint8_t b[4];

    stl_le_p(b, value);
    address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                        b, sizeof(b));
}

/* One DMA request: up to one watermark, but never past the end of a buffer */
static void sdma_ssish_burst(Imx6SdmaState *s, int c)
{
    uint32_t *ctx = &s->ram[c * CTX_WORDS];
    uint32_t pc = ctx[CTX_PC] & 0x3fff, size, bytes;
    uint8_t data[256];

    if (!is_ssi_tx(ctx[CTX_R6])) {      /* the guest may write any address */
        sdma_stop(s, c, "it does not write to an SSI");
        return;
    }
    if (pc == SSISH_ENTRY) {
        if (!sdma_open_bd(s, c, ctx)) {
            return;
        }
        ctx[CTX_PC] = SSISH_RESUME;
    }
    for (int n = 0; ctx[CTX_LEFT] == 0; n++) {
        sdma_close_bd(s, c, ctx);
        if (n == TURN_BDS || !(s->regs[STATSTOP] >> c & 1) ||
            !sdma_open_bd(s, c, ctx)) {
            ctx[CTX_PC] = SSISH_ENTRY;
            return;
        }
    }
    switch (extract32(ctx[CTX_R4], 24, 2)) {
    case 0:
        size = 4;
        break;
    case 2:
        size = 2;
        break;
    default:
        sdma_stop(s, c, "samples of 8 and 24 bits are not modelled");
        return;
    }
    bytes = MIN(MIN(ctx[CTX_R7], ctx[CTX_LEFT]), sizeof(data));
    ctx[CTX_LEFT] -= bytes;
    bytes &= ~(2 * size - 1);           /* the loop moves pairs */
    ram_read(ctx[CTX_BUFFER], data, bytes);
    ctx[CTX_BUFFER] += bytes;
    for (uint32_t i = 0; i < bytes; i += size) {
        sdma_to_peripheral(ctx[CTX_R6] + (i / size & 1) * 4,
                           size == 2 ? lduw_le_p(data + i)
                                     : ldl_le_p(data + i));
    }
    if (ctx[CTX_LEFT] == 0) {           /* the interrupt comes at the end */
        sdma_close_bd(s, c, ctx);
        ctx[CTX_PC] = SSISH_ENTRY;
    }
}

/*
 * A DMA request line. While it is up, the channels that listen to it run. The
 * device calls again if it still wants more, so the work per call is limited.
 */
static void sdma_request(void *opaque, int event, int level)
{
    Imx6SdmaState *s = opaque;

    s->request[event] = level;
    if (s->busy) {                      /* a transfer moved the line */
        return;
    }
    s->busy = true;
    for (int n = 0; n < TURN_BURSTS && s->request[event]; n++) {
        uint32_t run = s->regs[CHNENBL_0 + event] & s->regs[DSPOVR] &
                       (s->regs[STATSTOP] | s->regs[HOSTOVR]) & ~1u;

        if (!run) {
            break;
        }
        for (int c = 1; c < CHANNELS; c++) {
            uint32_t pc = s->ram[c * CTX_WORDS + CTX_PC] & 0x3fff;

            if ((run >> c & 1) && s->regs[CHNPRI_0 + c] &&
                (pc == SSISH_ENTRY || pc == SSISH_RESUME)) {
                sdma_ssish_burst(s, c);
            }
        }
    }
    s->busy = false;
}

static void sdma_start(Imx6SdmaState *s, uint32_t channels)
{
    for (int c = 1; c < CHANNELS; c++) {
        uint32_t pc = s->ram[c * CTX_WORDS + CTX_PC] & 0x3fff;

        if ((channels >> c & 1) &&
            !((pc == SSISH_ENTRY || pc == SSISH_RESUME) && sdma_is_ssish(s))) {
            qemu_log_mask(LOG_UNIMP, "sdma: channel %d started with a script "
                          "at %u that is not modelled\n", c, pc);
            s->ram[c * CTX_WORDS + CTX_PC] = 0;
        }
        if ((channels & s->regs[EVTOVR]) >> c & 1) {
            qemu_log_mask(LOG_UNIMP, "sdma: channel %d started with EVTOVR: "
                          "it still waits for its request line\n", c);
        }
    }
}

static void sdma_reset(DeviceState *dev)
{
    Imx6SdmaState *s = IMX6_SDMA(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[CONFIG] = 3;
    s->regs[CHN0ADDR] = 0x50;
    sdma_update_irq(s);
}

static uint64_t sdma_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6SdmaState *s = opaque;
    unsigned r = offset / 4;

    switch (r) {
    case START:
        return s->regs[STATSTOP];
    case C0PTR ... STATSTOP:
    case EVTOVR ... EVTPEND:
    case RESET_:
    case INTRMSK:
    case CONFIG:
    case CHN0ADDR:
    case CHNPRI_0 ... CHNPRI_31:
    case CHNENBL_0 ... CHNENBL_47:
        return s->regs[r];
    default:
        qemu_log_mask(LOG_UNIMP, "sdma: read 0x%03" HWADDR_PRIx "\n", offset);
        return 0;
    }
}

static void sdma_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Imx6SdmaState *s = opaque;
    unsigned r = offset / 4;

    switch (r) {
    case INTR:
        s->regs[r] &= ~value;
        sdma_update_irq(s);
        break;
    case STATSTOP:
        s->regs[r] &= ~value;
        break;
    case START:
        s->regs[STATSTOP] |= value;
        if (value & 1) {
            sdma_channel0(s);
        }
        sdma_start(s, value);
        break;
    case RESET_:
        if (value & 1) {                /* over at once; the RAM stays */
            sdma_reset(DEVICE(s));
        }
        break;
    case C0PTR:
    case EVTOVR ... HOSTOVR:
    case INTRMSK:
    case CONFIG:
    case CHN0ADDR:
    case CHNPRI_0 ... CHNPRI_31:
    case CHNENBL_0 ... CHNENBL_47:
        s->regs[r] = value;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sdma: write 0x%03" HWADDR_PRIx " = 0x%08x\n",
                      offset, (uint32_t)value);
    }
}

static const MemoryRegionOps sdma_ops = {
    .read = sdma_read,
    .write = sdma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void sdma_init(Object *obj)
{
    Imx6SdmaState *s = IMX6_SDMA(obj);

    memory_region_init_io(&s->io, obj, &sdma_ops, s, "sdma", 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->io);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in(DEVICE(obj), sdma_request, EVENTS);
}

static void sdma_class_init(ObjectClass *oc, void *data)
{
    DEVICE_CLASS(oc)->desc = "i.MX6 smart DMA controller";
    device_class_set_legacy_reset(DEVICE_CLASS(oc), sdma_reset);
}

static const TypeInfo sdma_info = {
    .name = TYPE_IMX6_SDMA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Imx6SdmaState),
    .instance_init = sdma_init,
    .class_init = sdma_class_init,
};

static void sdma_register(void)
{
    type_register_static(&sdma_info);
}
type_init(sdma_register)
