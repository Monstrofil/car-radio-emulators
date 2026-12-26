/*
 * TI DRA74x (Jacinto 6): CPUs, memories, interrupt controller and peripherals,
 * shared by the boards. A stand-in for the boot ROM starts CPU0 at the address
 * the board chooses.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "exec/address-spaces.h"
#include "qemu/log.h"
#include "hw/irq.h"
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "system/reset.h"
#include "target/arm/cpu-qom.h"
#include "dra7_bootrom.h"
#include "dra7_devices.h"
#include "dra7_ipu.h"
#include "dra7_iva.h"
#include "dra7_mailbox.h"
#include "dra7_soc.h"
#include "dra7_xbar.h"
#include "log_limit.h"
#include "vp4r_dmm.h"
#include "vp4r_dss.h"
#include "vp4r_sgx.h"
#include "vp4r_usb.h"

#define NUM_IRQ       192               /* 160 shared + 32 private */
#define PERIPHBASE    0x48210000
#define PERIPH_SIZE   0x8000
#define BOOTROM_SIZE  0x1000
/* entry, argument, bridge: the words at 0xe0 of bootrom.S */
#define BOOTROM_PARAMS (0xe0 / 4)
#define BOOTROM_PARK  (DRA7_BOOTROM_BASE + 0x100)   /* "b ." */
#define TILER_BASE    0x60000000
#define TILER_SIZE    (512 * MiB)

static const struct { hwaddr base; int spi; } dra7_uart[] = {
    [DRA7_UART3] = { 0x48020000, 74 }, [DRA7_UART1] = { 0x4806a000, 72 },
    [DRA7_UART2] = { 0x4806c000, 73 }, [DRA7_UART4] = { 0x4806e000, 70 },
    [DRA7_UART5] = { 0x48066000, 105 }, [DRA7_UART6] = { 0x48068000, 101 },
    [DRA7_UART8] = { 0x48422000, 71 },
}, dra7_i2c[] = {
    { 0x48070000, 56 }, { 0x48072000, 57 }, { 0x48060000, 61 },
    { 0x4807a000, 62 }, { 0x4807c000, 60 },
}, dra7_mmc[] = {
    [DRA7_MMC2] = { 0x480b4000, 86 }, [DRA7_MMC1] = { 0x4809c000, 83 },
    [DRA7_MMC3] = { 0x480ad000, 94 }, [DRA7_MMC4] = { 0x480d1000, 96 },
}, dra7_gpio[] = {
    { 0x4ae10000, 29 }, { 0x48055000, 30 }, { 0x48057000, 31 },
    { 0x48059000, 32 }, { 0x4805b000, 33 }, { 0x4805d000, 34 },
    { 0x48051000, 35 }, { 0x48053000, 121 },
}, dra7_timer[] = {                     /* 1 to 4 and 9 to 11 */
    { 0x4ae18000, 37 }, { 0x48032000, 38 }, { 0x48034000, 39 },
    { 0x48036000, 40 }, { 0x4803e000, 45 }, { 0x48086000, 46 },
    { 0x48088000, 47 },
};

/* Sources of the interrupt crossbar */
#define XBAR_MMU_IPU2 396
static const int dra7_iva_source[DRA7_IVA_IRQS] = { 102, 136, 132 };
/* The shared interrupts up to 130 start with source n - 5 */
#define XBAR_OF_SPI(spi) ((spi) - 5)

static const struct { hwaddr base; int source; } dra7_mailbox[] = {
    { 0x48840000, 249 }, { 0x48842000, 253 }, { 0x48844000, 257 },
    { 0x48846000, 261 },                /* 5 to 8; one source for each user */
}, dra7_more_timers[] = {
    { 0x48820000, 36 }, { 0x48822000, 37 }, { 0x48824000, 38 },
    { 0x48826000, 39 }, { 0x4ae20000, 90 }, { 0x48828000, 339 },
    { 0x4882a000, 340 }, { 0x4882c000, 341 }, { 0x4882e000, 342 },
};

static const struct { hwaddr base; uint64_t size; } dra7_dsp1_memory[] = {
    { 0x40800000, 288 * KiB }, { 0x40e00000, 32 * KiB },
    { 0x40f00000, 32 * KiB },           /* L2, L1P, L1D */
};

DeviceState *dra7_soc_create(const char *type, hwaddr base, qemu_irq irq)
{
    DeviceState *dev = qdev_new(type);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    if (irq) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, irq);
    }
    return dev;
}

static void cpu_reset_to_bootrom(void *opaque)
{
    ARMCPU *cpu = opaque;

    cpu_reset(CPU(cpu));
    cpu_set_pc(CPU(cpu), DRA7_BOOTROM_BASE);
}

void dra7_soc_create_display(Dra7Soc *soc, bool gpu_power_management)
{
    DeviceState *sgx, *dispc, *dmm = dra7_soc_create(TYPE_VP4R_DMM, VP4R_DMM_REGS_BASE, NULL);

    memory_region_add_subregion_overlap(get_system_memory(),
        VP4R_TILER_PAGE_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(dmm), VP4R_DMM_MMIO_PAGE_VIEW),
        1);
    dispc = dra7_soc_create(TYPE_VP4R_DISPC, VP4R_DISPC_BASE,
                            qdev_get_gpio_in(soc->gic, VP4R_DISPC_SPI));
    dispc->id = g_strdup("screen");     /* for -display sdl,device= and others */
    sgx = qdev_new(TYPE_VP4R_SGX);
    qdev_prop_set_bit(sgx, "power-management", gpu_power_management);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sgx), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(sgx), 0, VP4R_SGX_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(sgx), 0,
                       qdev_get_gpio_in(soc->gic, VP4R_SGX_SPI));
}

static MemTxResult private_read(void *opaque, hwaddr offset, uint64_t *value,
                                unsigned size, MemTxAttrs attrs)
{
    qemu_log_mask(LOG_GUEST_ERROR, "dra7: a DMA master or IPU2 reads %s, which "
                  "only the MPU has\n", (const char *)opaque);
    *value = 0;
    return MEMTX_DECODE_ERROR;
}

static MemTxResult private_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size, MemTxAttrs attrs)
{
    qemu_log_mask(LOG_GUEST_ERROR, "dra7: a DMA master or IPU2 writes %s, which "
                  "only the MPU has\n", (const char *)opaque);
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps private_ops = {
    .read_with_attrs = private_read,
    .write_with_attrs = private_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

/* @region is for the Cortex-A15 only; at its place others get an error */
static void map_private(Dra7Soc *soc, hwaddr base, MemoryRegion *region,
                        uint64_t size, const char *name)
{
    MemoryRegion *refused = g_new(MemoryRegion, 1);

    memory_region_init_io(refused, NULL, &private_ops, (void *)name,
                          "dra7.mpu-only", size);
    memory_region_add_subregion(get_system_memory(), base, refused);
    memory_region_add_subregion_overlap(&soc->mpu_memory, base, region, 1);
}

static void create_mpu_space(Dra7Soc *soc, MachineState *machine)
{
    memory_region_init(&soc->mpu_memory, OBJECT(machine), "dra7.mpu", 4 * GiB);
    memory_region_init_alias(&soc->interconnect, OBJECT(machine),
                             "dra7.interconnect", get_system_memory(), 0, 4 * GiB);
    memory_region_add_subregion(&soc->mpu_memory, 0, &soc->interconnect);
    address_space_init(&soc->mpu_space, &soc->mpu_memory, "dra7.mpu");
}

static void create_cpus(Dra7Soc *soc, MachineState *machine)
{
    for (int i = 0; i < machine->smp.cpus; i++) {
        Object *cpu = object_new(machine->cpu_type);

        object_property_set_bool(cpu, "has_el2", false, &error_fatal);
        object_property_set_int(cpu, "reset-cbar", PERIPHBASE, &error_fatal);
        object_property_set_int(cpu, "midr", 0x412fc0f2, &error_fatal);
        object_property_set_int(cpu, "cntfrq", 6144000, &error_fatal);
        object_property_set_link(cpu, "memory", OBJECT(&soc->mpu_memory),
                                 &error_fatal);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        qemu_register_reset(cpu_reset_to_bootrom, ARM_CPU(cpu));
    }
}

static void create_memories(Dra7Soc *soc, MachineState *machine,
                            const Dra7SocConfig *config)
{
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *rom = g_new(MemoryRegion, 1), *ocmc = g_new(MemoryRegion, 1);
    MemoryRegion *tiler = g_new(MemoryRegion, 1);
    uint32_t code[ARRAY_SIZE(dra7_bootrom)];

    memcpy(code, dra7_bootrom, sizeof(code));
    code[BOOTROM_PARAMS] = config->boot_entry;
    code[BOOTROM_PARAMS + 1] = config->boot_argument;
    code[BOOTROM_PARAMS + 2] = config->secure_bridge;

    memory_region_add_subregion(sysmem, DRA7_RAM_BASE, machine->ram);
    memory_region_init_rom(rom, NULL, "dra7.bootrom", BOOTROM_SIZE,
                           &error_fatal);
    map_private(soc, DRA7_BOOTROM_BASE, rom, BOOTROM_SIZE, "the boot ROM");
    rom_add_blob_fixed_as("dra7.bootrom", code, sizeof(code), DRA7_BOOTROM_BASE,
                          &soc->mpu_space);
    memory_region_init_ram(ocmc, NULL, "dra7.ocmc", DRA7_OCMC_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, DRA7_OCMC_BASE, ocmc);

    /* Plain RAM; dra7_soc_create_display() puts the page-mode view over it */
    memory_region_init_ram(tiler, NULL, "dra7.tiler", TILER_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, TILER_BASE, tiler);
}

void dra7_soc_set_boot(Dra7Soc *soc, uint32_t entry, uint32_t argument)
{
    uint32_t words[] = {
        cpu_to_le32(entry ?: BOOTROM_PARK), cpu_to_le32(argument),
    };

    address_space_write_rom(&soc->mpu_space,
                            DRA7_BOOTROM_BASE + BOOTROM_PARAMS * 4,
                            MEMTXATTRS_UNSPECIFIED, words, sizeof(words));
}

/* Registers without a model that must not read as zero */
static void preset_registers(DeviceState *regs)
{
    /* PLLCTRL status of USB3, SATA, video 1/2 and HDMI: reset done, locked */
    static const uint32_t pll_status[] = {
        0x4a084c04, 0x4a096804, 0x58004304, 0x58009304, 0x58040204,
    };

    dra7_regfile_preset(regs, 0x4ae06110, 2);           /* SYS_CLKSEL: 20 MHz */
    dra7_regfile_preset(regs, 0x4ae0c204, 0x1b99002f);  /* DRA752 ES1.1 */
    dra7_regfile_preset(regs, 0x4ae0c214, 0x2e6404cc);  /* PROD_ID, as on units */
    dra7_regfile_preset(regs, 0x4a080014, 1);           /* OCP2SCP1/3 reset */
    dra7_regfile_preset(regs, 0x4a090014, 1);
    for (hwaddr spi = 0x48098000; spi <= 0x4809a000; spi += 0x2000) {
        dra7_regfile_preset(regs, spi + 0x114, 1);      /* McSPI1/2 reset */
    }
    dra7_regfile_preset(regs, 0x480b8114, 1);           /* McSPI3/4 reset */
    dra7_regfile_preset(regs, 0x480ba114, 1);
    for (int i = 0; i < ARRAY_SIZE(pll_status); i++) {
        dra7_regfile_preset(regs, pll_status[i], 3);
    }
    dra7_regfile_preset(regs, 0x4ae07d04, 1);           /* RSTST: cold reset */
}

static DeviceState *create_gic(Dra7Soc *soc, MachineState *machine)
{
    DeviceState *mp;

    object_initialize_child(OBJECT(machine), "mpcore", &soc->mpcore,
                            TYPE_A15MPCORE_PRIV);
    mp = DEVICE(&soc->mpcore);
    qdev_prop_set_uint32(mp, "num-cpu", machine->smp.cpus);
    qdev_prop_set_uint32(mp, "num-irq", NUM_IRQ);
    sysbus_realize(SYS_BUS_DEVICE(mp), &error_fatal);
    map_private(soc, PERIPHBASE, sysbus_mmio_get_region(SYS_BUS_DEVICE(mp), 0),
                PERIPH_SIZE, "the interrupt controller");
    for (int i = 0; i < machine->smp.cpus; i++) {
        DeviceState *cpu = DEVICE(qemu_get_cpu(i));

        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i,
                           qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i + machine->smp.cpus,
                           qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
    }
    return mp;
}

/* Everything that IPU2 and the MPU share; the other devices come first */
static void create_ipu2(Dra7Soc *soc)
{
    SysBusDevice *xbar = SYS_BUS_DEVICE(soc->xbar);

    sysbus_mmio_map(xbar, 0, DRA7_XBAR_IPU2_BASE);
    sysbus_mmio_map(xbar, 1, DRA7_XBAR_MPU_BASE);
    for (int i = 0; i < DRA7_XBAR_MPU_LINES; i++) {
        qdev_connect_gpio_out_named(soc->xbar, DRA7_XBAR_MPU, i,
                                    qdev_get_gpio_in(soc->gic, i));
    }
    for (int i = 0; i < ARRAY_SIZE(dra7_mailbox); i++) {
        DeviceState *dev = dra7_soc_create(TYPE_DRA7_MAILBOX,
                                           dra7_mailbox[i].base, NULL);

        for (int user = 0; user < DRA7_MAILBOX_USERS; user++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), user,
                qdev_get_gpio_in(soc->xbar, dra7_mailbox[i].source + user));
        }
    }
    for (int i = 0; i < ARRAY_SIZE(dra7_more_timers); i++) {
        dra7_soc_create(TYPE_DRA7_TIMER, dra7_more_timers[i].base,
                        qdev_get_gpio_in(soc->xbar, dra7_more_timers[i].source));
    }
    for (int i = 0; i < ARRAY_SIZE(dra7_dsp1_memory); i++) {
        MemoryRegion *ram = g_new(MemoryRegion, 1);
        g_autofree char *name = g_strdup_printf("dra7.dsp1-%d", i);

        memory_region_init_ram(ram, NULL, name, dra7_dsp1_memory[i].size,
                               &error_fatal);
        memory_region_add_subregion(get_system_memory(),
                                    dra7_dsp1_memory[i].base, ram);
    }

    soc->ipu2 = dra7_soc_create(TYPE_DRA7_IPU, DRA7_IPU2_BASE,
                                qdev_get_gpio_in(soc->xbar, XBAR_MMU_IPU2));
    for (int i = 0; i < DRA7_IPU_RESETS; i++) {
        qdev_connect_gpio_out_named(soc->regs, DRA7_REGFILE_IPU2_RESET, i,
            qdev_get_gpio_in_named(soc->ipu2, DRA7_IPU_RESET, i));
    }
    for (int i = 0; i < DRA7_XBAR_IPU2_LINES; i++) {
        qdev_connect_gpio_out_named(soc->xbar, DRA7_XBAR_IPU2, i,
            qdev_get_gpio_in_named(soc->ipu2, DRA7_IPU_IRQ, i));
    }
}

/* The video accelerator, which IPU2's program drives */
static void create_iva(Dra7Soc *soc)
{
    DeviceState *iva = dra7_soc_create(TYPE_DRA7_IVA, DRA7_IVA_BASE,
                                qdev_get_gpio_in(soc->xbar, dra7_iva_source[0]));

    sysbus_mmio_map(SYS_BUS_DEVICE(iva), 1, DRA7_IVA_SL2_BASE);
    for (int i = 1; i < DRA7_IVA_IRQS; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(iva), i,
                           qdev_get_gpio_in(soc->xbar, dra7_iva_source[i]));
    }
    for (int i = 0; i < DRA7_IVA_RESETS; i++) {
        qdev_connect_gpio_out_named(soc->regs, DRA7_REGFILE_IVA_RESET, i,
            qdev_get_gpio_in_named(iva, DRA7_IVA_RESET, i));
    }
    dra7_regfile_set_iva(soc->regs, dra7_iva_standby, iva);
}

void dra7_soc_init(Dra7Soc *soc, MachineState *machine,
                   const Dra7SocConfig *config)
{
    log_limit_start();
    create_mpu_space(soc, machine);
    create_cpus(soc, machine);
    create_memories(soc, machine, config);
    soc->regs = qdev_new(TYPE_DRA7_REGFILE);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(soc->regs), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(soc->regs), 0, 0x40000000, -10);
    preset_registers(soc->regs);
    soc->gic = create_gic(soc, machine);
    if (config->ipu2) {
        soc->xbar = qdev_new(TYPE_DRA7_XBAR);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(soc->xbar), &error_fatal);
    }
    vp4r_usb_init(soc->gic, soc->usb);
    for (int i = 0; i < DRA7_UARTS; i++) {
        DeviceState *dev = qdev_new(TYPE_DRA7_UART);

        qdev_prop_set_chr(dev, "chardev", config->uart[i]);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, dra7_uart[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(soc->gic, dra7_uart[i].spi));
    }
    for (int i = 0; i < DRA7_GPIOS; i++) {
        DeviceState *dev = qdev_new(TYPE_DRA7_GPIO);

        soc->gpio[i] = dev;
        qdev_prop_set_uint32(dev, "straps", config->straps[i]);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, dra7_gpio[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(soc->gic, dra7_gpio[i].spi));
    }
    for (int i = 0; i < DRA7_I2CS; i++) {
        soc->i2c[i] = dra7_soc_create(TYPE_DRA7_I2C, dra7_i2c[i].base,
                                qdev_get_gpio_in(soc->gic, dra7_i2c[i].spi));
    }
    for (int i = 0; i < ARRAY_SIZE(dra7_timer); i++) {
        int spi = dra7_timer[i].spi;
        qemu_irq irq = qdev_get_gpio_in(soc->gic, spi);

        if (config->ipu2) {
            irq = qdev_get_gpio_in(soc->xbar, XBAR_OF_SPI(spi));
        }
        dra7_soc_create(TYPE_DRA7_TIMER, dra7_timer[i].base, irq);
    }
    for (int i = 0; i < DRA7_MMCS; i++) {
        soc->mmc[i] = dra7_soc_create(TYPE_DRA7_HSMMC, dra7_mmc[i].base,
                                qdev_get_gpio_in(soc->gic, dra7_mmc[i].spi));
    }
    if (config->ipu2) {
        create_ipu2(soc);
        create_iva(soc);
    }
}

/* QEMU counts the cores of IPU2 and IVA as CPUs, but -smp is about the MPU only */
void dra7_soc_machine_init_ipu2(MachineState *machine)
{
    machine->smp.max_cpus = DRA7_CPUS + DRA7_IPU_CORES + DRA7_IVA_CORES;
}

void dra7_soc_machine_class_init(MachineClass *mc)
{
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    /*
     * The guest's page size. Without this QEMU works with 1 KiB pages: every
     * guest page is then a "large" one, whose invalidation flushes the TLB.
     */
    mc->minimum_page_bits = 12;
    mc->max_cpus = DRA7_CPUS;
    mc->default_cpus = DRA7_CPUS;
    mc->block_default_type = IF_SD;
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
}
