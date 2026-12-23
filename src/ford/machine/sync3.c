/*
 * Ford SYNC 3 head unit: TI OMAP5432 (Jacinto 5), 2 CPUs, 1 GiB RAM.
 *
 * The machine replaces the boot ROM and IPL: it loads the QNX boot IFS from
 * -kernel and jumps to it.  From the QNX startup code onwards everything is
 * unmodified firmware.
 *
 * The OMAP5432 is the same TI Jacinto family as the DRA74x used by the VP4R
 * but its CM_CORE register block (DPLLs, clocks) lives at 0x4a004xxx instead
 * of the DRA74x's 0x4a005xxx.  CKGEN_CM2 at 0x4a008xxx and all peripherals
 * (UART, I2C, GPIO, timer) are at the same addresses.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/arm/boot.h"
#include "hw/boards.h"
#include "hw/cpu/a15mpcore.h"
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "exec/address-spaces.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/arm/cpu-qom.h"
#include "cpu.h"
#include "dra7_devices.h"
#include "vp4r_bootrom.h"

#define TYPE_SYNC3_MACHINE MACHINE_TYPE_NAME("sync3")
OBJECT_DECLARE_SIMPLE_TYPE(Sync3MachineState, SYNC3_MACHINE)

#define SYNC3_CPUS         2
#define SYNC3_NUM_IRQ      192
#define EXCVEC_BASE        0x00000000
#define EXCVEC_SIZE        0x1000
#define BOOTROM_BASE       0x40000000
#define BOOTROM_SIZE       0x1000
#define PERIPHBASE         0x48210000
#define RAM_BASE           0x80000000
#define BOOT_IFS_ADDR      0x80100000
#define STARTUP_HDR_MAGIC  0x00ff7eeb
#define STARTUP_HDR_OFFSET 8

/*
 * ARM exception vectors at address 0.  The QNX startup code triggers an
 * intentional UDF (divide-by-zero) for certain DPLL configurations.  The
 * undefined instruction handler returns to the instruction after the UDF,
 * allowing the startup code to recover gracefully.
 *
 * Layout: Reset=loop, Undef=movs pc lr, SWI=movs pc lr,
 * Prefetch=subs pc lr #4, Data=subs pc lr #8, Rsvd=loop, IRQ/FIQ=subs pc lr #4
 */
static const uint32_t sync3_excvec[] = {
    0xeafffffe, /* 0x00 Reset:    b .                       */
    0xe1b0f00e, /* 0x04 Undef:    movs pc, lr               */
    0xe1b0f00e, /* 0x08 SWI:      movs pc, lr               */
    0xe25ef004, /* 0x0C Prefetch: subs pc, lr, #4            */
    0xe25ef008, /* 0x10 Data:     subs pc, lr, #8            */
    0xeafffffe, /* 0x14 Reserved: b .                        */
    0xe25ef004, /* 0x18 IRQ:      subs pc, lr, #4            */
    0xe25ef004, /* 0x1C FIQ:      subs pc, lr, #4            */
};

struct Sync3MachineState {
    MachineState parent_obj;
    A15MPPrivState mpcore;
    uint8_t *ifs;
    size_t ifs_size;
};

/* OMAP5432 peripheral addresses and their GIC SPI numbers */
static const struct { hwaddr base; int spi; } sync3_uart[] = {
    { 0x48020000, 74 },     /* UART3: console, first -serial */
    { 0x4806a000, 72 }, { 0x4806c000, 73 }, { 0x4806e000, 70 },
    { 0x48066000, 105 }, { 0x48068000, 101 },
}, sync3_i2c[] = {
    { 0x48070000, 56 }, { 0x48072000, 57 }, { 0x48060000, 61 },
    { 0x4807a000, 62 }, { 0x4807c000, 60 },
}, sync3_gpio[] = {
    { 0x4ae10000, 29 }, { 0x48055000, 30 }, { 0x48057000, 31 },
    { 0x48059000, 32 }, { 0x4805b000, 33 }, { 0x4805d000, 34 },
    { 0x48051000, 35 }, { 0x48053000, 121 },
}, sync3_timer[] = {
    { 0x4ae18000, 37 }, { 0x48032000, 38 }, { 0x48034000, 39 },
    { 0x48036000, 40 }, { 0x4803e000, 45 }, { 0x48086000, 46 },
    { 0x48088000, 47 },
};

static DeviceState *sync3_create(const char *type, hwaddr base, qemu_irq irq)
{
    DeviceState *dev = qdev_new(type);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    if (irq) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, irq);
    }
    return dev;
}

static void sync3_load_ifs(Sync3MachineState *s)
{
    const char *file = MACHINE(s)->kernel_filename;
    g_autoptr(GError) err = NULL;

    if (!file) {
        error_report("pass the QNX IFS with -kernel FILE");
        exit(1);
    }
    if (!g_file_get_contents(file, (char **)&s->ifs, &s->ifs_size, &err)) {
        error_report("cannot read boot IFS: %s", err->message);
        exit(1);
    }
    if (s->ifs_size < 0x108 ||
        ldl_le_p(s->ifs + STARTUP_HDR_OFFSET) != STARTUP_HDR_MAGIC) {
        error_report("boot IFS has no QNX startup header at offset 8");
        exit(1);
    }
    info_report("sync3: loading %zu-byte IFS at 0x%08x",
                s->ifs_size, BOOT_IFS_ADDR);
    rom_add_blob_fixed("sync3.boot-ifs", s->ifs, s->ifs_size, BOOT_IFS_ADDR);
}

static void sync3_cpu_reset(void *opaque)
{
    ARMCPU *cpu = opaque;

    cpu_reset(CPU(cpu));
    /* Jump to boot ROM; it configures GIC/SCR, parks CPU1, sends CPU0 to IFS */
    cpu_set_pc(CPU(cpu), BOOTROM_BASE);
}

static void sync3_init(MachineState *machine)
{
    Sync3MachineState *s = SYNC3_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    DeviceState *regs, *mp;

    /* CPUs */
    for (int i = 0; i < machine->smp.cpus; i++) {
        Object *cpu = object_new(machine->cpu_type);

        object_property_set_bool(cpu, "has_el2", false, &error_fatal);
        object_property_set_int(cpu, "reset-cbar", PERIPHBASE, &error_fatal);
        object_property_set_int(cpu, "midr", 0x412fc0f2, &error_fatal);
        object_property_set_int(cpu, "cntfrq", 6144000, &error_fatal);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        qemu_register_reset(sync3_cpu_reset, ARM_CPU(cpu));
    }

    /* RAM */
    memory_region_add_subregion(sysmem, RAM_BASE, machine->ram);

    /* Exception vectors at address 0.  The QNX startup code may trigger a
     * deliberate UDF (divide-by-zero); without vectors the CPU loops on
     * prefetch aborts.  The undef handler returns past the UDF. */
    {
        MemoryRegion *ev = g_new(MemoryRegion, 1);
        memory_region_init_rom(ev, NULL, "sync3.excvec", EXCVEC_SIZE,
                               &error_fatal);
        memory_region_add_subregion(sysmem, EXCVEC_BASE, ev);
        rom_add_blob_fixed("sync3.excvec", sync3_excvec,
                           sizeof(sync3_excvec), EXCVEC_BASE);
    }

    /* Boot ROM: configures GIC security, parks CPU1, drops to non-secure SVC.
     * Reuses the VP4R boot ROM which is compatible (same PERIPHBASE). */
    {
        MemoryRegion *rom = g_new(MemoryRegion, 1);
        memory_region_init_rom(rom, NULL, "sync3.bootrom", BOOTROM_SIZE,
                               &error_fatal);
        memory_region_add_subregion(sysmem, BOOTROM_BASE, rom);
        rom_add_blob_fixed("sync3.bootrom", vp4r_bootrom,
                           sizeof(vp4r_bootrom), BOOTROM_BASE);
    }

    /*
     * Register file: catch-all for the entire OMAP5 L3/L4 peripheral space.
     * Reads return the last written value (or preset); DPLL IDLEST and
     * CLKSTCTRL registers are computed dynamically.
     */
    regs = qdev_new(TYPE_DRA7_REGFILE);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(regs), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(regs), 0, 0x40000000, -10);

    /* SYS_CLKSEL: 19.2 MHz input clock (value 4).
     * The DPLL config tables in the QNX startup code have valid entries only
     * for SYS_CLKSEL values 1,3,4,5,7.  Values 2 and 6 are reserved on
     * OMAP5 and their table entries are 0xFFFFFFFF (disabled), causing a
     * divide-by-zero crash.  19.2 MHz is the standard OMAP5 EVM clock. */
    dra7_regfile_preset(regs, 0x4ae06110, 4);

    /* OMAP5432 ID: CONTROL_STD_FUSE_OPP_VDD_CORE_x */
    dra7_regfile_preset(regs, 0x4a002204, 0x0b94402f);  /* OMAP5432 */

    /* OMAP5432 CKGEN_CM1 DPLLs: preset CLKMODE to lock mode so the regfile's
     * IDLEST logic returns "locked".  The firmware then skips the lock wait. */
    static const uint32_t omap5_cm1_clkmode[] = {
        0x4a004120,  /* DPLL_CORE */
        0x4a004160,  /* DPLL_MPU */
        0x4a0041a0,  /* DPLL_IVA */
        0x4a0041e0,  /* DPLL_ABE */
        0x4a004210,  /* DPLL_USB */
    };
    for (int i = 0; i < ARRAY_SIZE(omap5_cm1_clkmode); i++) {
        dra7_regfile_preset(regs, omap5_cm1_clkmode[i], 7);
    }
    /* CKGEN_CM2 DPLLs (same addresses as DRA74x) */
    static const uint32_t omap5_cm2_clkmode[] = {
        0x4a008140,  /* DPLL_PER */
        0x4a008180,  /* DPLL_UNIPRO1 */
        0x4a008200,  /* DPLL_UNIPRO2 */
    };
    for (int i = 0; i < ARRAY_SIZE(omap5_cm2_clkmode); i++) {
        dra7_regfile_preset(regs, omap5_cm2_clkmode[i], 7);
    }

    /* DPLL CLKSEL registers (base + 0x0C): multiplier and divider.
     * The QNX startup reads these to compute current clock rates.  A zero
     * MULT field causes a divide-by-zero crash in the firmware, so every
     * DPLL must start with a non-zero CLKSEL.  Format: MULT bits [19:8],
     * DIV bits [7:0].  Values emulate what the SYNC 3 MLO/IPL configures. */
    static const struct { uint32_t clksel; uint32_t val; } dpll_clksel[] = {
        { 0x4a00412c, 0x00010a04 },  /* DPLL_CORE: M=266, N=4 */
        { 0x4a00416c, 0x00004b00 },  /* DPLL_MPU: M=75, N=0 */
        { 0x4a0041ac, 0x00004b00 },  /* DPLL_IVA: M=75, N=0 */
        { 0x4a0041ec, 0x00017700 },  /* DPLL_ABE: M=375, N=0 */
        { 0x4a00421c, 0x00019000 },  /* DPLL_UNIPRO1: M=400, N=0 */
        { 0x4a00814c, 0x00001400 },  /* DPLL_PER: M=20, N=0 */
        { 0x4a00818c, 0x00019007 },  /* DPLL_USB: M=400, N=7 */
        { 0x4a00820c, 0x00019000 },  /* DPLL_UNIPRO2: M=400, N=0 */
    };
    for (int i = 0; i < ARRAY_SIZE(dpll_clksel); i++) {
        dra7_regfile_preset(regs, dpll_clksel[i].clksel, dpll_clksel[i].val);
    }

    /* DPLL M2 output dividers (base + 0x10): must be non-zero. */
    static const uint32_t dpll_m2[] = {
        0x4a004130,  /* CORE M2 */
        0x4a004170,  /* MPU M2 */
        0x4a0041b0,  /* IVA M2 */
        0x4a0041f0,  /* ABE M2 */
        0x4a004220,  /* UNIPRO1 M2 */
        0x4a008150,  /* PER M2 */
        0x4a008190,  /* USB M2 */
        0x4a008210,  /* UNIPRO2 M2 */
    };
    for (int i = 0; i < ARRAY_SIZE(dpll_m2); i++) {
        dra7_regfile_preset(regs, dpll_m2[i], 1);
    }

    /* McSPI SYSCONFIG: reset-done */
    dra7_regfile_preset(regs, 0x48098114, 1);
    dra7_regfile_preset(regs, 0x4809a114, 1);

    /* OCP2SCP reset-done */
    dra7_regfile_preset(regs, 0x4a080014, 1);
    dra7_regfile_preset(regs, 0x4a090014, 1);

    /* SATA/USB3 PHY PLL lock status (bit 1 = locked) */
    dra7_regfile_preset(regs, 0x4a084c04, 0x02);

    /* PRM_RSTST: cold reset occurred */
    dra7_regfile_preset(regs, 0x4ae07d04, 1);

    /* GIC: Cortex-A15 MP core */
    object_initialize_child(OBJECT(machine), "mpcore", &s->mpcore,
                            TYPE_A15MPCORE_PRIV);
    mp = DEVICE(&s->mpcore);
    qdev_prop_set_uint32(mp, "num-cpu", machine->smp.cpus);
    qdev_prop_set_uint32(mp, "num-irq", SYNC3_NUM_IRQ);
    sysbus_realize(SYS_BUS_DEVICE(mp), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(mp), 0, PERIPHBASE);
    for (int i = 0; i < machine->smp.cpus; i++) {
        DeviceState *cpu = DEVICE(qemu_get_cpu(i));

        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i,
                           qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i + machine->smp.cpus,
                           qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
    }

    /* UARTs */
    for (int i = 0; i < ARRAY_SIZE(sync3_uart); i++) {
        DeviceState *dev = qdev_new(TYPE_DRA7_UART);

        qdev_prop_set_chr(dev, "chardev", serial_hd(i));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, sync3_uart[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(mp, sync3_uart[i].spi));
    }

    /* GPIO */
    for (int i = 0; i < ARRAY_SIZE(sync3_gpio); i++) {
        DeviceState *dev = qdev_new(TYPE_DRA7_GPIO);

        qdev_prop_set_uint32(dev, "straps", 0);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, sync3_gpio[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(mp, sync3_gpio[i].spi));
    }

    /* I2C */
    for (int i = 0; i < ARRAY_SIZE(sync3_i2c); i++) {
        sync3_create(TYPE_DRA7_I2C, sync3_i2c[i].base,
                     qdev_get_gpio_in(mp, sync3_i2c[i].spi));
    }

    /* Timers */
    for (int i = 0; i < ARRAY_SIZE(sync3_timer); i++) {
        sync3_create(TYPE_DRA7_TIMER, sync3_timer[i].base,
                     qdev_get_gpio_in(mp, sync3_timer[i].spi));
    }

    /* Boot IFS */
    sync3_load_ifs(s);
}

static void sync3_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Ford SYNC 3 head unit (TI OMAP5432)";
    mc->init = sync3_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    mc->max_cpus = SYNC3_CPUS;
    mc->default_cpus = SYNC3_CPUS;
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "sync3.ram";
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
}

static const TypeInfo sync3_machine = {
    .name = TYPE_SYNC3_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(Sync3MachineState),
    .class_init = sync3_class_init,
};

static void sync3_register_types(void)
{
    type_register_static(&sync3_machine);
}

type_init(sync3_register_types)
