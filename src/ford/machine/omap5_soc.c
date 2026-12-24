/*
 * TI OMAP5432 ES2.0: the devices that every board has, with their addresses and
 * interrupts.
 *
 * Addresses and interrupt numbers: Linux omap5.dtsi, omap5-l4.dtsi and
 * omap5-l4-abe.dtsi. QNX counts interrupts as SPI + 32.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/i2c/i2c.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/sd/sd.h"
#include "exec/address-spaces.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/arm/cpu-qom.h"
#include "cpu.h"
#include "target/arm/cpregs.h"
#include "omap5_soc.h"
#include "sync3_bootrom.h"

#define NUM_IRQ          192            /* 32 internal + 160 shared */
#define BOOTROM_BASE     0x40030000
#define BOOTROM_SIZE     0xc000
#define BOOTROM_PARAMS   (BOOTROM_BASE + 0x20)
#define PERIPHBASE       0x48210000

/* ROM boot parameters: U-Boot struct omap_boot_parameters */
#define PARAMS_DEVICE    8              /* byte */
#define PARAMS_RESET     9              /* byte */
#define PARAMS_ENTRY     12             /* used by our ROM stand-in only */

static const struct { hwaddr base; int spi; } soc_uart[OMAP5_UARTS] = {
    { 0x48020000, 74 },     /* UART3: console, first -serial */
    { 0x4806a000, 72 }, { 0x4806c000, 73 }, { 0x4806e000, 70 },
    { 0x48066000, 105 }, { 0x48068000, 106 },
}, soc_i2c[OMAP5_I2CS] = {
    { 0x48070000, 56 }, { 0x48072000, 57 }, { 0x48060000, 61 },
    { 0x4807a000, 62 }, { 0x4807c000, 60 },
}, soc_gpio[OMAP5_GPIOS] = {
    { 0x4ae10000, 29 }, { 0x48055000, 30 }, { 0x48057000, 31 },
    { 0x48059000, 32 }, { 0x4805b000, 33 }, { 0x4805d000, 34 },
    { 0x48051000, 35 }, { 0x48053000, 121 },
}, soc_timer[OMAP5_TIMERS] = {
    { 0x4ae18000, 37 }, { 0x48032000, 38 }, { 0x48034000, 39 },
    { 0x48036000, 40 }, { 0x40138000, 41 }, { 0x4013a000, 42 },
    { 0x4013c000, 43 }, { 0x4013e000, 44 }, { 0x4803e000, 45 },
    { 0x48086000, 46 }, { 0x48088000, 47 },
};

/* SDMA request lines as the firmware uses them (omap5-l4.dtsi has them too) */
static const struct { hwaddr base; int spi, tx, rx; } soc_mmc[OMAP5_MMCS] = {
    { 0x4809c000, 83, 61, 62 }, { 0x480b4000, 86, 47, 48 },
    { 0x480ad000, 94, 77, 78 }, { 0x480d1000, 96, 57, 58 },
    { 0x480d5000, 59, 59, 60 },
};

AddressSpace omap5_dma_space;

/* L2 cache tuning: the loaders and the QNX startup set it through the ROM. */
static const ARMCPRegInfo soc_cpregs[] = {
    { .name = "L2ACTLR", .cp = 15, .opc1 = 1, .crn = 15, .crm = 0, .opc2 = 0,
      .access = PL1_RW, .type = ARM_CP_CONST, .resetvalue = 0 },
    { .name = "L2PFR", .cp = 15, .opc1 = 1, .crn = 15, .crm = 0, .opc2 = 3,
      .access = PL1_RW, .type = ARM_CP_CONST, .resetvalue = 0 },
};

static void soc_cpu_reset(void *opaque)
{
    ARMCPU *cpu = opaque;

    cpu_reset(CPU(cpu));
    cpu_set_pc(CPU(cpu), BOOTROM_BASE);
}

/* Parts of the CPUs' address space, for the DMA masters */
static MemoryRegion *soc_create_dma_space(uint64_t ram_size)
{
    const struct { const char *name; hwaddr base; uint64_t size; } parts[] = {
        { "dma-sram", OMAP5_SRAM_BASE, OMAP5_SRAM_SIZE },
        { "dma-dmm-views", OMAP5_VIEWS_BASE, OMAP5_RAM_BASE - OMAP5_VIEWS_BASE },
        { "dma-ram", OMAP5_RAM_BASE, ram_size },
    };
    MemoryRegion *dma = g_new(MemoryRegion, 1);

    memory_region_init(dma, NULL, "dma", 4 * GiB);
    for (int i = 0; i < ARRAY_SIZE(parts); i++) {
        MemoryRegion *part = g_new(MemoryRegion, 1);

        memory_region_init_alias(part, NULL, parts[i].name, get_system_memory(),
                                 parts[i].base, parts[i].size);
        memory_region_add_subregion(dma, parts[i].base, part);
    }
    address_space_init(&omap5_dma_space, dma, "sync3-dma");
    return dma;
}

qemu_irq omap5_soc_irq(Omap5Soc *s, int spi)
{
    return qdev_get_gpio_in(DEVICE(&s->mpcore), spi);
}

DeviceState *omap5_create(const char *type, hwaddr base, qemu_irq irq)
{
    DeviceState *dev = qdev_new(type);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    if (irq) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, irq);
    }
    return dev;
}

DeviceState *omap5_soc_i2c_slave(Omap5Soc *s, int controller, const char *type,
                                 uint8_t address)
{
    I2CBus *bus = I2C_BUS(qdev_get_child_bus(s->i2c[controller], "i2c"));

    return DEVICE(i2c_slave_create_simple(bus, type, address));
}

void omap5_soc_insert_emmc(Omap5Soc *s, BlockBackend *drive)
{
    DeviceState *card = qdev_new(TYPE_EMMC);

    qdev_prop_set_drive_err(card, "drive", drive, &error_fatal);
    qdev_realize_and_unref(card,
                           qdev_get_child_bus(s->mmc[OMAP5_EMMC], "sd-bus"),
                           &error_fatal);
}

static void soc_create_cpus(Omap5Soc *s, MachineState *machine, bool hypervisor)
{
    DeviceState *mp;

    for (int i = 0; i < machine->smp.cpus; i++) {
        Object *cpu = object_new(machine->cpu_type);

        object_property_set_bool(cpu, "has_el2", hypervisor, &error_fatal);
        object_property_set_int(cpu, "reset-cbar", PERIPHBASE, &error_fatal);
        /* r2p2, the revision that Ford's MLO expects of an ES2.0 chip */
        object_property_set_int(cpu, "midr", 0x412fc0f2, &error_fatal);
        /*
         * The delay loops of the loaders and of the QNX startup count 6144
         * ticks per millisecond: 19.2 MHz * 8 / 25 of the realtime counter.
         */
        object_property_set_int(cpu, "cntfrq", 6144000, &error_fatal);
        define_arm_cp_regs(ARM_CPU(cpu), soc_cpregs);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        qemu_register_reset(soc_cpu_reset, ARM_CPU(cpu));
    }

    object_initialize_child(OBJECT(machine), "mpcore", &s->mpcore,
                            TYPE_A15MPCORE_PRIV);
    mp = DEVICE(&s->mpcore);
    qdev_prop_set_uint32(mp, "num-cpu", machine->smp.cpus);
    qdev_prop_set_uint32(mp, "num-irq", NUM_IRQ);
    sysbus_realize(SYS_BUS_DEVICE(mp), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(mp), 0, PERIPHBASE);
    for (int i = 0; i < machine->smp.cpus; i++) {
        DeviceState *cpu = DEVICE(qemu_get_cpu(i));
        const int lines[] = { ARM_CPU_IRQ, ARM_CPU_FIQ, ARM_CPU_VIRQ,
                              ARM_CPU_VFIQ };

        for (int l = 0; l < (hypervisor ? 4 : 2); l++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(mp), i + l * machine->smp.cpus,
                               qdev_get_gpio_in(cpu, lines[l]));
        }
    }
}

static void soc_create_memory(Omap5Soc *s, MachineState *machine)
{
    MemoryRegion *sysmem = get_system_memory();

    memory_region_add_subregion(sysmem, OMAP5_RAM_BASE, machine->ram);
    memory_region_init_rom(&s->bootrom, NULL, "sync3.bootrom", BOOTROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, BOOTROM_BASE, &s->bootrom);
    memcpy(memory_region_get_ram_ptr(&s->bootrom), sync3_bootrom,
           sizeof(sync3_bootrom));
    memory_region_init_ram(&s->sram, NULL, "sync3.sram", OMAP5_SRAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, OMAP5_SRAM_BASE, &s->sram);
    s->dma = soc_create_dma_space(machine->ram_size);
}

static void soc_create_regs(Omap5Soc *s, void (*reboot)(uint32_t cause))
{
    s->regs = qdev_new(TYPE_OMAP5_REGS);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->regs), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(s->regs), 0, OMAP5_REGS_BASE, -10);
    omap5_regs_set_reboot(s->regs, reboot);
    /*
     * CTRL_CORE ID_CODE: OMAP5432 ES2.0 (Linux id.c, U-Boot omap.h
     * OMAP5432_CONTROL_ID_CODE_ES2_0). Ford's MLO refuses any other chip.
     */
    omap5_regs_preset(s->regs, 0x4a002204, 0x1b99802f);
    /*
     * CM_CLKSEL_SYS: the ROM measures the crystal and writes 4 = 19.2 MHz.
     * It is the only row of the CORE PLL table in Ford's MLO and QNX startup
     * that Ford changed from TI's values, and what the NBT EVO's loader writes
     * if the ROM has left a 0.
     */
    omap5_regs_preset(s->regs, 0x4ae06110, 4);
}

static void soc_create_mmc(Omap5Soc *s)
{
    for (int i = 0; i < OMAP5_MMCS; i++) {
        DeviceState *dev = omap5_create(TYPE_OMAP5_MMCHS, soc_mmc[i].base,
                                        omap5_soc_irq(s, soc_mmc[i].spi));

        qdev_connect_gpio_out_named(dev, "dma-tx", 0,
                                    qdev_get_gpio_in(s->sdma, soc_mmc[i].tx));
        qdev_connect_gpio_out_named(dev, "dma-rx", 0,
                                    qdev_get_gpio_in(s->sdma, soc_mmc[i].rx));
        /* MMCHS_DATA */
        omap5_sdma_add_port(s->sdma, get_system_memory(),
                            soc_mmc[i].base + 0x220);
        s->mmc[i] = dev;
    }
}

void omap5_soc_init(Omap5Soc *s, MachineState *machine,
                    const Omap5SocConfig *config)
{
    soc_create_cpus(s, machine, config->hypervisor);
    soc_create_memory(s, machine);
    soc_create_regs(s, config->reboot);

    for (int i = 0; i < OMAP5_UARTS; i++) {
        DeviceState *dev = qdev_new(TYPE_OMAP5_UART);

        qdev_prop_set_chr(dev, "chardev", config->serial[i]);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, soc_uart[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           omap5_soc_irq(s, soc_uart[i].spi));
        s->uart[i] = dev;
    }
    for (int i = 0; i < OMAP5_GPIOS; i++) {
        DeviceState *dev = qdev_new(TYPE_OMAP5_GPIO);

        qdev_prop_set_uint32(dev, "straps", config->straps[i]);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, soc_gpio[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           omap5_soc_irq(s, soc_gpio[i].spi));
        s->gpio[i] = dev;
    }
    for (int i = 0; i < OMAP5_TIMERS; i++) {
        s->timer[i] = omap5_create(TYPE_OMAP5_TIMER, soc_timer[i].base,
                                   omap5_soc_irq(s, soc_timer[i].spi));
    }
    for (int i = 0; i < OMAP5_I2CS; i++) {
        s->i2c[i] = omap5_create(TYPE_OMAP5_I2C, soc_i2c[i].base,
                                 omap5_soc_irq(s, soc_i2c[i].spi));
    }

    s->sdma = omap5_create(TYPE_OMAP5_SDMA, 0x4a056000, omap5_soc_irq(s, 12));
    for (int i = 1; i < 4; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(s->sdma), i, omap5_soc_irq(s, 12 + i));
    }
    soc_create_mmc(s);

    s->dmm = omap5_create(TYPE_OMAP5_DMM, OMAP5_DMM_BASE, NULL);
    /*
     * The tiler server of the NBT EVO reads and writes these registers with the
     * sDMA only. So does Linux on the DRA7, for TI's erratum i878. A refill that
     * starts this way has its usual limits, and reads through omap5_dma_space,
     * where the registers are not: it cannot start another one.
     */
    omap5_sdma_add_window(s->sdma, get_system_memory(), OMAP5_DMM_BASE,
                          OMAP5_DMM_REGS_SIZE);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->dmm), 1, 0x78000000);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->dmm), 2, OMAP5_VIEWS_BASE);
}

void omap5_soc_reset(Omap5Soc *s, ResetType type, uint32_t cause)
{
    qemu_devices_reset(type);
    omap5_regs_add_reset(s->regs, cause);
}

void omap5_soc_set_boot(Omap5Soc *s, uint8_t device, uint32_t cause,
                        uint32_t entry)
{
    uint8_t *params = (uint8_t *)memory_region_get_ram_ptr(&s->bootrom) +
                      (BOOTROM_PARAMS - BOOTROM_BASE);

    params[PARAMS_DEVICE] = device;
    params[PARAMS_RESET] = cause;
    stl_le_p(params + PARAMS_ENTRY, entry);
    memory_region_set_dirty(&s->bootrom, 0, BOOTROM_SIZE);
}

void omap5_soc_machine_class(MachineClass *mc)
{
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    /*
     * The guest's page size. Without this QEMU works with 1 KiB pages: every
     * guest page is then a "large" one, whose invalidation flushes the TLB.
     */
    mc->minimum_page_bits = 12;
    mc->max_cpus = OMAP5_CPUS;
    mc->default_cpus = OMAP5_CPUS;
    mc->block_default_type = IF_SD;
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
}
