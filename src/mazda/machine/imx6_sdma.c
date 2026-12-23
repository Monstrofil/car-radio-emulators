/*
 * i.MX6 smart DMA controller, as seen by the driver.
 *
 * The real block is a small RISC core that runs scripts from its own ROM and
 * from RAM. The ROM is not available, so scripts are not executed. Modelled
 * is what the boot script does on channel 0: load program memory, data
 * memory and channel contexts. Starting any other channel is logged.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "exec/cpu-common.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "qom/object.h"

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
#define BD_INTR  0x08

#define C0_SETDM  0x01
#define C0_GETDM  0x02
#define C0_SETPM  0x04
#define C0_GETPM  0x08

#define RAM_WORDS 0x1000                /* from address 0x800 on */

struct Imx6SdmaState {
    SysBusDevice parent_obj;
    MemoryRegion io;
    qemu_irq irq;
    uint32_t regs[0x300 / 4];
    uint32_t ram[RAM_WORDS];
};

static void sdma_update_irq(Imx6SdmaState *s)
{
    qemu_set_irq(s->irq, s->regs[INTR] != 0);
}

/* The boot script: one command per buffer descriptor of channel 0 */
static void sdma_channel0(Imx6SdmaState *s)
{
    uint32_t ccb[2], bd[3];

    cpu_physical_memory_read(s->regs[C0PTR], ccb, sizeof(ccb));
    hwaddr at = le32_to_cpu(ccb[0]) ?: le32_to_cpu(ccb[1]);

    for (int n = 0; n < 256; n++) {
        cpu_physical_memory_read(at, bd, sizeof(bd));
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
            cpu_physical_memory_read(buf, &s->ram[word - 0x800], bytes);
        } else {
            cpu_physical_memory_write(buf, &s->ram[word - 0x800], bytes);
        }
        mode &= ~(BD_DONE << 16);
        bd[0] = cpu_to_le32(mode);
        cpu_physical_memory_write(at, bd, 4);
        if (status & BD_WRAP) {
            break;
        }
        at += sizeof(bd);
    }
    s->regs[INTR] |= 1;
    s->regs[STATSTOP] &= ~1u;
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
        if (value & ~1u) {
            qemu_log_mask(LOG_UNIMP, "sdma: start of channels 0x%08x\n",
                          (uint32_t)value & ~1u);
        }
        break;
    case RESET_:
        s->regs[r] = 0;                 /* a reset is over at once */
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

static void sdma_reset(DeviceState *dev)
{
    Imx6SdmaState *s = IMX6_SDMA(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[CONFIG] = 3;
    s->regs[CHN0ADDR] = 0x50;
}

static void sdma_init(Object *obj)
{
    Imx6SdmaState *s = IMX6_SDMA(obj);

    memory_region_init_io(&s->io, obj, &sdma_ops, s, "sdma", 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->io);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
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
