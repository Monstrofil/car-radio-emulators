/*
 * BMW NBT EVO: the companion chip between the OMAP5432 and flash, SATA,
 * Ethernet, PCIe and audio. The stock software calls it "ASIC" (boards C1 and
 * D1 with the 4026 number) or "FPGA" (the others); this is the ASIC.
 *
 * No documentation of this chip is known. What is here follows from the loader
 * (IPL 17193A) and from register names in the stock sysregs configuration; the
 * values marked INFERRED are choices that this software accepts, not readings
 * from a chip.
 *
 * The same address space appears on C2C at 0x5E000000 and on the memory bus of
 * the OMAP (GPMC, chip select 0) at 0x08000000, where the CPU starts:
 *
 *   0x000000  2 MiB window into the serial NOR flash
 *   0x200000  second PCIe controller (DesignWare): kept, no function
 *   0x400000  first PCIe controller: kept, no function
 *   0x404000  serial flash controller; at +0x100 the registers once more, which
 *             the stock flash driver uses while the window may stay on
 *   0x406000  SATA controller; at +0x178 the control port of its PHY
 *   0x40a000  UART like a 16550, registers 4 bytes apart: nobody at the other
 *             end, sends in no time
 *   0x40c000  GPIO, two banks 0x100 apart; pin 1 of the first is the OMAP's
 *             request to the V850 (low: active)
 *   0x40e000  interrupts: kept, no function
 *   0x40e800  clock meter
 *   0x40f000  revision, resets; at +0xd4 the control port of the Ethernet PHY
 *
 * A register without a rule returns what was last written, or 0, and its first
 * accesses are logged (-d unimp).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "nbtevo.h"

OBJECT_DECLARE_SIMPLE_TYPE(NbtevoIohubState, NBTEVO_IOHUB)

#define IOHUB_SIZE        (16 * MiB)
#define WINDOW_SIZE       (2 * MiB)
#define REGS_BASE         0x200000
#define REGS_SIZE         0x220000
#define REGS_WORDS        (REGS_SIZE / 4)

/* Serial flash controller */
#define SPI_BASE          0x404000
#define SPI_STATUS        (SPI_BASE + 0x14)
#define SPI_READY         (1u << 0)
#define SPI_COMMAND       (SPI_BASE + 0x20)     /* opcode << 8; starts */
#define SPI_ADDRESS       (SPI_BASE + 0x30)     /* flash address << 8 */
#define SPI_CLOCKS        (SPI_BASE + 0x50)     /* of the data phase, less 1 */
#define SPI_XIP           (SPI_BASE + 0x80)     /* bit 0: the window is on */
#define SPI_XIP_BASE      (SPI_BASE + 0xa0)     /* where in the flash it is */
#define SPI2_STATUS       (SPI_BASE + 0x114)
#define SPI2_COMMAND      (SPI_BASE + 0x120)
#define SPI2_RESULT       (SPI_BASE + 0x15c)    /* up to 4 bytes read */
#define FLASH_READ_DUAL   0x3b                  /* 2 bits per clock */

#define UART_BASE         0x40a000
#define UART_DATA         (UART_BASE + 0x00)
#define UART_INTERRUPT    (UART_BASE + 0x08)
#define UART_LINE         (UART_BASE + 0x0c)
#define UART_LATCH        (1u << 7)             /* the divisor is at UART_DATA */
#define UART_STATUS       (UART_BASE + 0x14)

#define GPIO_BASE         0x40c000
#define GPIO_IN           0x00
#define GPIO_OUT          0x04
#define GPIO_ENABLE       0x08
#define GPIO_SET          0x2c
#define GPIO_CLEAR        0x30
#define GPIO_REQUEST      (1u << 1)

#define METER_BASE        0x40e800
#define METER_CONTROL     METER_BASE            /* channels to measure */
#define METER_REFERENCE   (METER_BASE + 4)      /* clocks of 25 MHz */
#define METER_RESULT(n)   (METER_BASE + 0x10 + 0x20 * (n))

#define SYSTEM_REVISION   0x40f000
#define SYSTEM_TYPE       0x40f008
#define SYSTEM_VERSION    0x40f018

/* Control port of a PHY: control word, and the answer in the next one */
#define PHY_DATA          0xffff
#define PHY_CAP_ADDRESS   (1u << 16)
#define PHY_CAP_DATA      (1u << 17)
#define PHY_WRITE         (1u << 18)
#define PHY_READ          (1u << 19)
#define PHY_ACK           (1u << 16)
#define PHY_REGS          0x100

typedef struct IohubPhy {
    uint16_t address, data;
    uint16_t regs[PHY_REGS];
} IohubPhy;

static const uint32_t phy_port[] = { 0x406178, 0x40f0d4 };  /* SATA, Ethernet */

struct NbtevoIohubState {
    SysBusDevice parent_obj;
    MemoryRegion container, window, flash, fifo, regs_mem;
    MemoryRegion on_c2c;
    BlockBackend *blk;
    uint32_t flash_size;
    qemu_irq request;

    uint32_t regs[REGS_WORDS];
    IohubPhy phy[ARRAY_SIZE(phy_port)];
    uint32_t read_at, read_left;        /* manual read under way */
    unsigned long *seen;                /* logged: a read and a write bit */
};

/*
 * What the loader expects of the channels, in MHz. That a good board has exactly
 * these is INFERRED.
 */
static const uint16_t meter_mhz[] = {
    200, 200, 100, 400, 200, 33, 33, 20, 125, 125, 125, 125,
};
#define METER_CRYSTAL     25

static uint32_t *iohub_reg(NbtevoIohubState *s, uint32_t addr)
{
    return &s->regs[(addr - REGS_BASE) / 4];
}

static void iohub_log(NbtevoIohubState *s, uint32_t addr, bool write,
                      uint32_t value)
{
    if (qemu_loglevel_mask(LOG_UNIMP) &&
        !test_and_set_bit((addr - REGS_BASE) / 4 * 2 + write, s->seen)) {
        qemu_log("nbtevo-iohub: %s 0x%06x %s 0x%08x\n",
                 write ? "write" : "read ", addr, write ? "<-" : "->", value);
    }
}

/* The window shows flash, or the data of a read that software started. */
static void iohub_update_window(NbtevoIohubState *s)
{
    uint32_t base = *iohub_reg(s, SPI_XIP_BASE);
    bool on = *iohub_reg(s, SPI_XIP) & 1;

    if (base > s->flash_size - WINDOW_SIZE) {
        OMAP5_LIMIT("flash window at 0x%08x, beyond the flash", base);
        base = 0;
    }
    /* INFERRED: whole pages. QEMU needs that much, and the loader uses no less. */
    base &= ~0xfffu;
    memory_region_transaction_begin();
    memory_region_set_alias_offset(&s->window, base);
    memory_region_set_enabled(&s->window, on);
    memory_region_set_enabled(&s->fifo, !on);
    memory_region_transaction_commit();
}

static uint64_t fifo_read(void *opaque, hwaddr offset, unsigned size)
{
    NbtevoIohubState *s = opaque;
    const uint8_t *flash = memory_region_get_ram_ptr(&s->flash);
    uint32_t value = 0;

    for (int i = 0; i < size; i++) {
        uint8_t byte = 0xff;

        if (s->read_left) {
            byte = flash[s->read_at % s->flash_size];
            s->read_at++;
            s->read_left--;
        } else {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "nbtevo-iohub: flash data read without a command\n");
        }
        value |= (uint32_t)byte << i * 8;
    }
    return value;
}

static void fifo_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    OMAP5_LIMIT("writes to the flash are ignored");
}

static const MemoryRegionOps fifo_ops = {
    .read = fifo_read,
    .write = fifo_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void iohub_flash_command(NbtevoIohubState *s, uint32_t word)
{
    uint8_t opcode = word >> 8;

    if (opcode != FLASH_READ_DUAL) {
        OMAP5_LIMIT("flash command 0x%02x is not done", opcode);
        return;
    }
    s->read_at = *iohub_reg(s, SPI_ADDRESS) >> 8;
    s->read_left = ((uint64_t)*iohub_reg(s, SPI_CLOCKS) + 1) / 4;
}

static void iohub_measure(NbtevoIohubState *s, uint32_t channels)
{
    uint32_t reference = *iohub_reg(s, METER_REFERENCE);

    for (int i = 0; i < ARRAY_SIZE(meter_mhz); i++) {
        if (channels & 1u << i) {
            *iohub_reg(s, METER_RESULT(i)) =
                (uint64_t)reference * meter_mhz[i] / METER_CRYSTAL;
        }
    }
}

static uint32_t iohub_phy_answer(NbtevoIohubState *s, int port)
{
    IohubPhy *phy = &s->phy[port];
    uint32_t control = *iohub_reg(s, phy_port[port]);
    uint32_t value = 0;

    if (control & (PHY_CAP_ADDRESS | PHY_CAP_DATA | PHY_WRITE | PHY_READ)) {
        value |= PHY_ACK;
    }
    if ((control & PHY_READ) && phy->address < PHY_REGS) {
        value |= phy->regs[phy->address];
    }
    return value;
}

static void iohub_phy_control(NbtevoIohubState *s, int port, uint32_t old,
                              uint32_t word)
{
    IohubPhy *phy = &s->phy[port];
    uint32_t rising = word & ~old;

    if (rising & PHY_CAP_ADDRESS) {
        phy->address = word & PHY_DATA;
    }
    if (rising & PHY_CAP_DATA) {
        phy->data = word & PHY_DATA;
    }
    if ((rising & (PHY_READ | PHY_WRITE)) && phy->address >= PHY_REGS) {
        OMAP5_LIMIT("PHY register 0x%04x is not there", phy->address);
    } else if (rising & PHY_WRITE) {
        phy->regs[phy->address] = phy->data;
    }
}

/* INFERRED: the line is pulled up. Software drives it high before it uses it. */
static void iohub_update_request(NbtevoIohubState *s)
{
    qemu_set_irq(s->request, !(*iohub_reg(s, GPIO_BASE + GPIO_ENABLE) &
                               ~*iohub_reg(s, GPIO_BASE + GPIO_OUT) &
                               GPIO_REQUEST));
}

static uint64_t iohub_read(void *opaque, hwaddr offset, unsigned size)
{
    NbtevoIohubState *s = opaque;
    uint32_t addr = REGS_BASE + (offset & ~3);
    uint32_t value = *iohub_reg(s, addr);

    if (addr >= GPIO_BASE && addr < GPIO_BASE + 0x200) {
        uint32_t bank = addr & ~0xff;

        switch (addr & 0xff) {
        case GPIO_IN:                   /* nothing drives the inputs */
            value = *iohub_reg(s, bank + GPIO_OUT) &
                    *iohub_reg(s, bank + GPIO_ENABLE);
            break;
        case GPIO_SET:                  /* INFERRED: the loader writes back */
        case GPIO_CLEAR:                /* what it has read, with more bits */
            value = 0;
            break;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(phy_port); i++) {
        if (addr == phy_port[i] + 4) {
            value = iohub_phy_answer(s, i);
        }
    }
    if (addr == SPI_STATUS || addr == SPI2_STATUS) {
        value = SPI_READY;
    } else if (addr == SPI2_RESULT) {
        value = UINT32_MAX;             /* see SPI2_COMMAND */
    } else if (addr == UART_STATUS) {
        value = 0x60;                   /* nothing received, all sent */
    } else if (addr == UART_INTERRUPT) {
        value = 1;                      /* none */
    } else if (addr == UART_DATA && !(*iohub_reg(s, UART_LINE) & UART_LATCH)) {
        value = 0;
    }
    iohub_log(s, addr, false, value);
    return omap5_part(value, offset, size);
}

static void iohub_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    NbtevoIohubState *s = opaque;
    uint32_t addr = REGS_BASE + (offset & ~3);
    uint32_t *reg = iohub_reg(s, addr);
    uint32_t old = *reg;
    uint32_t word = omap5_merge(old, offset, value, size);

    iohub_log(s, addr, true, word);
    if (addr >= GPIO_BASE && addr < GPIO_BASE + 0x200) {
        uint32_t *out = iohub_reg(s, (addr & ~0xff) + GPIO_OUT);

        switch (addr & 0xff) {
        case GPIO_IN:
            return;
        case GPIO_SET:
            *out |= omap5_merge(0, offset, value, size);
            iohub_update_request(s);
            return;
        case GPIO_CLEAR:
            *out &= ~omap5_merge(0, offset, value, size);
            iohub_update_request(s);
            return;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(phy_port); i++) {
        if (addr == phy_port[i]) {
            iohub_phy_control(s, i, old, word);
        } else if (addr == phy_port[i] + 4) {
            return;
        }
    }
    switch (addr) {
    case SYSTEM_REVISION:
    case SYSTEM_TYPE:
    case SYSTEM_VERSION:
        return;
    case SPI_COMMAND:
        *reg = word;
        iohub_flash_command(s, word);
        return;
    case SPI2_COMMAND:
        /*
         * The driver asks for the ID of the flash chip, which is not known here.
         * INFERRED: so no chip answers, and the driver gives up.
         */
        OMAP5_LIMIT("command 0x%02x through the second registers of the flash "
                    "controller: no chip answers", extract32(word, 8, 8));
        break;
    case SPI_XIP:
    case SPI_XIP_BASE:
        *reg = word;
        if (word != old) {
            iohub_update_window(s);
        }
        return;
    case METER_CONTROL:
        iohub_measure(s, word);         /* done at once: reads as 0 */
        return;
    case GPIO_BASE + GPIO_OUT:
    case GPIO_BASE + GPIO_ENABLE:
        *reg = word;
        iohub_update_request(s);
        return;
    }
    *reg = word;
}

static const MemoryRegionOps iohub_ops = {
    .read = iohub_read,
    .write = iohub_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void iohub_reset_hold(Object *obj, ResetType type)
{
    NbtevoIohubState *s = NBTEVO_IOHUB(obj);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->phy, 0, sizeof(s->phy));  /* INFERRED: only ever printed */
    s->read_at = s->read_left = 0;
    /* the CPU starts in the window, before any software */
    *iohub_reg(s, SPI_XIP) = 1;
    /*
     * INFERRED: bit 0 is the ASIC (the loader prints "ASIC" and leaves out what
     * only the FPGA needs). SYSTEM_REVISION is 0, for which the loader takes
     * SYSTEM_VERSION instead, and this is the version that the stock script
     * fpga-version-check.sh wants of the ASIC.
     */
    *iohub_reg(s, SYSTEM_TYPE) = 1;
    *iohub_reg(s, SYSTEM_VERSION) = 0x01000000;
}

static void iohub_reset_exit(Object *obj, ResetType type)
{
    iohub_update_window(NBTEVO_IOHUB(obj));
    iohub_update_request(NBTEVO_IOHUB(obj));
}

static int iohub_post_load(void *opaque, int version_id)
{
    iohub_update_window(opaque);
    return 0;
}

static const VMStateDescription iohub_phy_vmstate = {
    .name = "nbtevo-iohub-phy",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(address, IohubPhy),
        VMSTATE_UINT16(data, IohubPhy),
        VMSTATE_UINT16_ARRAY(regs, IohubPhy, PHY_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription iohub_vmstate = {
    .name = TYPE_NBTEVO_IOHUB,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = iohub_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, NbtevoIohubState, REGS_WORDS),
        VMSTATE_STRUCT_ARRAY(phy, NbtevoIohubState, ARRAY_SIZE(phy_port), 1,
                             iohub_phy_vmstate, IohubPhy),
        VMSTATE_UINT32(read_at, NbtevoIohubState),
        VMSTATE_UINT32(read_left, NbtevoIohubState),
        VMSTATE_END_OF_LIST()
    }
};

/* Regions: the chip as the memory bus sees it, and once more for C2C */
static void iohub_realize(DeviceState *dev, Error **errp)
{
    NbtevoIohubState *s = NBTEVO_IOHUB(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    int64_t size;

    if (!s->blk) {
        error_setg(errp, "the flash needs an image");
        return;
    }
    size = blk_getlength(s->blk);
    if (size < WINDOW_SIZE || size > 256 * MiB || !is_power_of_2(size)) {
        error_setg(errp, "the flash image has %" PRId64 " bytes, not a power of "
                   "two from 2 MiB to 256 MiB", size);
        return;
    }
    s->flash_size = size;
    if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ, BLK_PERM_ALL, errp) < 0 ||
        !memory_region_init_rom(&s->flash, OBJECT(dev), "nbtevo.flash", size,
                                errp)) {
        return;
    }
    if (blk_pread(s->blk, 0, size, memory_region_get_ram_ptr(&s->flash), 0) < 0) {
        error_setg(errp, "cannot read the flash image");
        return;
    }

    memory_region_init(&s->container, OBJECT(dev), TYPE_NBTEVO_IOHUB,
                       IOHUB_SIZE);
    memory_region_init_alias(&s->window, OBJECT(dev), "nbtevo-iohub.xip",
                             &s->flash, 0, WINDOW_SIZE);
    memory_region_add_subregion(&s->container, 0, &s->window);
    memory_region_init_io(&s->fifo, OBJECT(dev), &fifo_ops, s,
                          "nbtevo-iohub.fifo", WINDOW_SIZE);
    memory_region_set_enabled(&s->fifo, false);
    memory_region_add_subregion(&s->container, 0, &s->fifo);
    memory_region_init_io(&s->regs_mem, OBJECT(dev), &iohub_ops, s,
                          "nbtevo-iohub.regs", REGS_SIZE);
    memory_region_add_subregion(&s->container, REGS_BASE, &s->regs_mem);
    memory_region_init_alias(&s->on_c2c, OBJECT(dev), "nbtevo-iohub.c2c",
                             &s->container, 0, IOHUB_SIZE);
    sysbus_init_mmio(sbd, &s->container);
    sysbus_init_mmio(sbd, &s->on_c2c);
    s->seen = bitmap_new(REGS_WORDS * 2);
}

static void iohub_link(void *opaque, int n, int level)
{
    memory_region_set_enabled(&NBTEVO_IOHUB(opaque)->on_c2c, level);
}

static void iohub_init(Object *obj)
{
    qdev_init_gpio_in_named(DEVICE(obj), iohub_link, "link", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &NBTEVO_IOHUB(obj)->request,
                             "request", 1);
}

static const Property iohub_properties[] = {
    DEFINE_PROP_DRIVE("drive", NbtevoIohubState, blk),
};

static void iohub_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = iohub_realize;
    dc->vmsd = &iohub_vmstate;
    device_class_set_props(dc, iohub_properties);
    rc->phases.hold = iohub_reset_hold;
    rc->phases.exit = iohub_reset_exit;
}

static const TypeInfo nbtevo_iohub_types[] = {
    {
        .name = TYPE_NBTEVO_IOHUB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(NbtevoIohubState),
        .instance_init = iohub_init,
        .class_init = iohub_class_init,
    },
};

DEFINE_TYPES(nbtevo_iohub_types)
