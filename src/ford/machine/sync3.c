/*
 * Ford SYNC 3 head unit: TI OMAP5432 ES2.0, 2 CPUs, 1 or 2 GiB RAM, eMMC.
 *
 * The machine stands in for the boot ROM only. The ROM stand-in reads Ford's
 * first loader (MLO) from the eMMC; MLO sets up the PLLs and voltages and
 * loads the QNX boot image. All code after the ROM is unmodified firmware.
 *
 * Addresses and interrupt numbers: Linux omap5.dtsi, omap5-l4.dtsi and
 * omap5-l4-abe.dtsi. QNX counts interrupts as SPI + 32.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "chardev/char.h"
#include "hw/arm/boot.h"
#include "hw/boards.h"
#include "hw/cpu/a15mpcore.h"
#include "hw/i2c/i2c.h"
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/sd/sd.h"
#include "exec/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/arm/cpu-qom.h"
#include "cpu.h"
#include "target/arm/cpregs.h"
#include "omap5.h"
#include "sync3_bootrom.h"

#define TYPE_SYNC3_MACHINE MACHINE_TYPE_NAME("sync3")
OBJECT_DECLARE_SIMPLE_TYPE(Sync3MachineState, SYNC3_MACHINE)

#define SYNC3_CPUS       2
#define SYNC3_NUM_IRQ    192            /* 32 internal + 160 shared */
#define BOOTROM_BASE     0x40030000
#define BOOTROM_SIZE     0xc000
#define BOOTROM_PARAMS   (BOOTROM_BASE + 0x20)
#define SRAM_BASE        0x40300000
#define SRAM_SIZE        (128 * KiB)
#define PERIPHBASE       0x48210000
#define DMM_VIEWS_BASE   0x60000000
#define RAM_BASE         0x80000000

/* ROM boot parameters: U-Boot struct omap_boot_parameters */
#define PARAMS_DEVICE    8              /* byte */
#define PARAMS_RESET     9              /* byte */
#define PARAMS_ENTRY     12             /* used by our ROM stand-in only */
#define BOOT_DEVICE_MMC2 6              /* user area of the eMMC */

struct Sync3MachineState {
    MachineState parent_obj;
    A15MPPrivState mpcore;
    MemoryRegion bootrom, sram;
    BlockBackend *emmc;
    DeviceState *regs;
    Chardev *vmcu, *bluetooth;
    uint32_t reset_cause;               /* 0: not the guest's wish */
    bool started;                       /* it found its first loader once */
    uint8_t variant, revision;
    char *vehicle, *audio_capture;
};

static const struct { hwaddr base; int spi; } sync3_uart[] = {
    { 0x48020000, 74 },     /* UART3: console, first -serial */
    { 0x4806a000, 72 }, { 0x4806c000, 73 }, { 0x4806e000, 70 },
    { 0x48066000, 105 }, { 0x48068000, 106 },
}, sync3_i2c[] = {
    { 0x48070000, 56 }, { 0x48072000, 57 }, { 0x48060000, 61 },
    { 0x4807a000, 62 }, { 0x4807c000, 60 },
}, sync3_gpio[] = {
    { 0x4ae10000, 29 }, { 0x48055000, 30 }, { 0x48057000, 31 },
    { 0x48059000, 32 }, { 0x4805b000, 33 }, { 0x4805d000, 34 },
    { 0x48051000, 35 }, { 0x48053000, 121 },
}, sync3_timer[] = {
    { 0x4ae18000, 37 }, { 0x48032000, 38 }, { 0x48034000, 39 },
    { 0x48036000, 40 }, { 0x40138000, 41 }, { 0x4013a000, 42 },
    { 0x4013c000, 43 }, { 0x4013e000, 44 }, { 0x4803e000, 45 },
    { 0x48086000, 46 }, { 0x48088000, 47 },
};

/* SDMA request lines as the firmware uses them (omap5-l4.dtsi has them too) */
static const struct { hwaddr base; int spi, tx, rx; } sync3_mmc[] = {
    { 0x4809c000, 83, 61, 62 }, { 0x480b4000, 86, 47, 48 },
    { 0x480ad000, 94, 77, 78 }, { 0x480d1000, 96, 57, 58 },
    { 0x480d5000, 59, 59, 60 },
};
#define SYNC3_EMMC 1
#define SYNC3_SDIO 2                    /* MMC3, where the WLAN driver looks */
#define SYNC3_WLAN_IRQ 15               /* on GPIO1: its option irq_gpio=15 */

/* Sound links (omap5-l4-abe.dtsi); the names go into the capture files */
static const struct { const char *name; hwaddr base; int spi, tx, rx; }
sync3_mcbsp[] = {
    { "mcbsp1", 0x49022000, 17, 33, 34 }, { "mcbsp2", 0x49024000, 22, 17, 18 },
    { "mcbsp3", 0x49026000, 23, 19, 20 },
};

/*
 * Board identification: MLO reads GPIO2 pins 3, 4, 6, 7 and 29 as variant bits
 * 0..4, the hwid tool reads pins 24..26 as board revision (1 = A ... 7 = G).
 */
static uint32_t sync3_gpio2_straps(Sync3MachineState *s)
{
    static const uint8_t pins[] = { 3, 4, 6, 7, 29 };
    uint32_t straps = (s->revision & 7) << 24;

    for (int i = 0; i < ARRAY_SIZE(pins); i++) {
        straps |= ((s->variant >> i) & 1u) << pins[i];
    }
    return straps;
}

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

/*
 * The ROM's raw eMMC boot: at sector 0, 0x100, 0x200 or 0x300 there is a
 * configuration header (CHSETTINGS), and one sector later the GP header (size,
 * load address) with the image behind it. Without any the ROM looks for other
 * boot devices, which there are none of here: the entry 0 keeps it waiting.
 */
static void sync3_load_mlo(Sync3MachineState *s, uint32_t reset_cause)
{
    uint8_t *rom = memory_region_get_ram_ptr(&s->bootrom);
    uint8_t *params = rom + (BOOTROM_PARAMS - BOOTROM_BASE);
    uint8_t header[1024];

    for (int copy = 0; copy < 4; copy++) {
        int64_t offset = copy * 0x100 * 512;
        uint32_t size, dest;

        if (blk_pread(s->emmc, offset, sizeof(header), header, 0) < 0 ||
            memcmp(header + 0x14, "CHSETTINGS", 10)) {
            continue;
        }
        size = ldl_le_p(header + 512);
        dest = ldl_le_p(header + 516);
        if (dest < SRAM_BASE || size > SRAM_SIZE ||
            dest - SRAM_BASE > SRAM_SIZE - size) {
            continue;
        }
        if (blk_pread(s->emmc, offset + 520, size,
                      (uint8_t *)memory_region_get_ram_ptr(&s->sram) +
                      (dest - SRAM_BASE), 0) < 0) {
            continue;
        }
        params[PARAMS_DEVICE] = BOOT_DEVICE_MMC2;
        params[PARAMS_RESET] = reset_cause;
        stl_le_p(params + PARAMS_ENTRY, dest);
        memory_region_set_dirty(&s->sram, 0, SRAM_SIZE);
        memory_region_set_dirty(&s->bootrom, 0, BOOTROM_SIZE);
        s->started = true;
        return;
    }
    if (!s->started) {
        error_report("sync3: no first loader (MLO) on the eMMC image");
        exit(1);
    }
    warn_report("sync3: there is no first loader (MLO) on the eMMC any more; "
                "the processor stays in the boot ROM");
    stl_le_p(params + PARAMS_ENTRY, 0);
    memory_region_set_dirty(&s->bootrom, 0, BOOTROM_SIZE);
}

void sync3_reboot(uint32_t cause)
{
    SYNC3_MACHINE(current_machine)->reset_cause = cause;
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

static void sync3_machine_reset(MachineState *machine, ResetType type)
{
    Sync3MachineState *s = SYNC3_MACHINE(machine);
    /* system_reset in the monitor is the unit's power switched off and on */
    uint32_t cause = s->reset_cause ? s->reset_cause : OMAP5_RESET_COLD;

    /* before the UARTs, which take waiting bytes as soon as they have room */
    sync3_vmcu_reset(s->vmcu, s->reset_cause != 0);
    sync3_bluetooth_reset(s->bluetooth);
    qemu_devices_reset(type);
    omap5_regs_add_reset(s->regs, cause);
    s->reset_cause = 0;
    sync3_load_mlo(s, cause);
}

AddressSpace omap5_dma_space;

/* Parts of the CPUs' address space, for the DMA masters */
static MemoryRegion *sync3_create_dma_space(MemoryRegion *sysmem,
                                            uint64_t ram_size)
{
    const struct { const char *name; hwaddr base; uint64_t size; } parts[] = {
        { "dma-sram", SRAM_BASE, SRAM_SIZE },
        { "dma-dmm-views", DMM_VIEWS_BASE, RAM_BASE - DMM_VIEWS_BASE },
        { "dma-ram", RAM_BASE, ram_size },
    };
    MemoryRegion *dma = g_new(MemoryRegion, 1);

    memory_region_init(dma, NULL, "dma", 4 * GiB);
    for (int i = 0; i < ARRAY_SIZE(parts); i++) {
        MemoryRegion *part = g_new(MemoryRegion, 1);

        memory_region_init_alias(part, NULL, parts[i].name, sysmem,
                                 parts[i].base, parts[i].size);
        memory_region_add_subregion(dma, parts[i].base, part);
    }
    address_space_init(&omap5_dma_space, dma, "sync3-dma");
    return dma;
}

static void sync3_cpu_reset(void *opaque)
{
    ARMCPU *cpu = opaque;

    cpu_reset(CPU(cpu));
    cpu_set_pc(CPU(cpu), BOOTROM_BASE);
}

/* L2 cache tuning: MLO and the QNX startup set it through the ROM's monitor. */
static const ARMCPRegInfo sync3_cpregs[] = {
    { .name = "L2ACTLR", .cp = 15, .opc1 = 1, .crn = 15, .crm = 0, .opc2 = 0,
      .access = PL1_RW, .type = ARM_CP_CONST, .resetvalue = 0 },
    { .name = "L2PFR", .cp = 15, .opc1 = 1, .crn = 15, .crm = 0, .opc2 = 3,
      .access = PL1_RW, .type = ARM_CP_CONST, .resetvalue = 0 },
};

/* DMM/TILER, display controller and GPU (omap5.dtsi) */
static DeviceState *sync3_create_graphics(DeviceState *mp)
{
    DeviceState *dmm = sync3_create(TYPE_OMAP5_DMM, 0x4e000000, NULL);

    sysbus_mmio_map(SYS_BUS_DEVICE(dmm), 1, 0x78000000);
    sysbus_mmio_map(SYS_BUS_DEVICE(dmm), 2, DMM_VIEWS_BASE);
    sync3_create(TYPE_OMAP5_SGX, 0x56000000, qdev_get_gpio_in(mp, 21));
    return sync3_create(TYPE_OMAP5_DISPC, 0x58001000, qdev_get_gpio_in(mp, 25));
}

static DeviceState *sync3_i2c_slave(DeviceState *controller, const char *type,
                                    uint8_t address)
{
    I2CBus *bus = I2C_BUS(qdev_get_child_bus(controller, "i2c"));

    return DEVICE(i2c_slave_create_simple(bus, type, address));
}

/*
 * CPLD on I2C4; serializer, display module and touch controller on I2C3. The
 * serializer's INTB is GPIO8_0: disp_rsrmgr makes it level sensitive, active
 * low, and attaches to interrupt 1224 = 1000 + 7 * 32.
 */
static DeviceState *sync3_create_display(DeviceState **i2c, DeviceState *gpio8,
                                         DeviceState *dispc)
{
    DeviceState *cpld = sync3_i2c_slave(i2c[3], TYPE_SYNC3_CPLD, 0x18);
    DeviceState *display = sync3_i2c_slave(i2c[2], TYPE_SYNC3_DISPLAY, 0x14);
    DeviceState *touch = sync3_i2c_slave(i2c[2], TYPE_SYNC3_TOUCH, 0x4b);

    qdev_connect_gpio_out_named(cpld, "display-power", 0,
                                qdev_get_gpio_in_named(display, "power", 0));
    qdev_connect_gpio_out_named(dispc, "pclk", 0,
                                qdev_get_gpio_in_named(display, "pclk", 0));
    qdev_connect_gpio_out_named(display, "intb", 0,
                                qdev_get_gpio_in(gpio8, 0));
    qdev_connect_gpio_out_named(display, "touch-power", 0,
                                qdev_get_gpio_in_named(touch, "power", 0));
    qdev_connect_gpio_out_named(touch, "chg", 0,
                                qdev_get_gpio_in_named(display, "touch-chg", 0));
    return cpld;
}

/*
 * Port 2 waits for a clock from outside, port 3 makes one of the same rate and
 * format, and the codec is set up as slave with two data inputs. So port 3 is
 * taken here to drive the clock pins of all three (inferred, not seen on a
 * board).
 */
static void sync3_create_sound(Sync3MachineState *s, DeviceState *mp,
                               DeviceState *sdma, DeviceState **i2c,
                               DeviceState *gpio8)
{
    DeviceState *codec = sync3_i2c_slave(i2c[3], TYPE_SYNC3_CODEC, 0x13);
    DeviceState *port[ARRAY_SIZE(sync3_mcbsp)];

    qdev_connect_gpio_out(gpio8, 1, qdev_get_gpio_in_named(codec, "reset", 0));
    for (int i = 0; i < ARRAY_SIZE(sync3_mcbsp); i++) {
        port[i] = qdev_new(TYPE_OMAP5_MCBSP);
        qdev_prop_set_string(port[i], "name", sync3_mcbsp[i].name);
        if (s->audio_capture) {
            qdev_prop_set_string(port[i], "capture", s->audio_capture);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(port[i]), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(port[i]), 0, sync3_mcbsp[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(port[i]), 0,
                           qdev_get_gpio_in(mp, sync3_mcbsp[i].spi));
        qdev_connect_gpio_out_named(port[i], "dma-tx", 0,
                                    qdev_get_gpio_in(sdma, sync3_mcbsp[i].tx));
        qdev_connect_gpio_out_named(port[i], "dma-rx", 0,
                                    qdev_get_gpio_in(sdma, sync3_mcbsp[i].rx));
        /* DRR_REG, DXR_REG */
        omap5_sdma_add_port(sdma, get_system_memory(), sync3_mcbsp[i].base);
        omap5_sdma_add_port(sdma, get_system_memory(), sync3_mcbsp[i].base + 8);
    }
    omap5_mcbsp_set_clock(port[1], port[2]);
}

static void sync3_init(MachineState *machine)
{
    Sync3MachineState *s = SYNC3_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory(), *dma;
    DriveInfo *drive = drive_get(IF_SD, 0, 0);
    DeviceState *regs, *mp, *sdma, *pmic, *i2c[ARRAY_SIZE(sync3_i2c)];
    DeviceState *gpio[ARRAY_SIZE(sync3_gpio)], *cpld, *wlan;

    if (!drive) {
        error_report("sync3: pass the eMMC image with "
                     "-drive if=sd,format=raw,file=FILE");
        exit(1);
    }
    s->emmc = blk_by_legacy_dinfo(drive);

    for (int i = 0; i < machine->smp.cpus; i++) {
        Object *cpu = object_new(machine->cpu_type);

        object_property_set_bool(cpu, "has_el2", false, &error_fatal);
        object_property_set_int(cpu, "reset-cbar", PERIPHBASE, &error_fatal);
        /* r2p2, the revision that MLO expects of an ES2.0 chip */
        object_property_set_int(cpu, "midr", 0x412fc0f2, &error_fatal);
        /*
         * The delay loops of MLO and of the QNX startup count 6144 ticks per
         * millisecond: 19.2 MHz * 8 / 25 of the realtime counter.
         */
        object_property_set_int(cpu, "cntfrq", 6144000, &error_fatal);
        define_arm_cp_regs(ARM_CPU(cpu), sync3_cpregs);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        qemu_register_reset(sync3_cpu_reset, ARM_CPU(cpu));
    }

    memory_region_add_subregion(sysmem, RAM_BASE, machine->ram);
    memory_region_init_rom(&s->bootrom, NULL, "sync3.bootrom", BOOTROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, BOOTROM_BASE, &s->bootrom);
    memcpy(memory_region_get_ram_ptr(&s->bootrom), sync3_bootrom,
           sizeof(sync3_bootrom));
    memory_region_init_ram(&s->sram, NULL, "sync3.sram", SRAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, SRAM_BASE, &s->sram);
    dma = sync3_create_dma_space(sysmem, machine->ram_size);

    s->regs = regs = qdev_new(TYPE_OMAP5_REGS);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(regs), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(regs), 0, OMAP5_REGS_BASE, -10);
    /*
     * CTRL_CORE ID_CODE: OMAP5432 ES2.0 (Linux id.c, U-Boot omap.h
     * OMAP5432_CONTROL_ID_CODE_ES2_0). MLO refuses any other chip.
     */
    omap5_regs_preset(regs, 0x4a002204, 0x1b99802f);
    /*
     * CM_CLKSEL_SYS: the ROM measures the crystal and writes 4 = 19.2 MHz.
     * It is the only row of the CORE PLL table in MLO and in the QNX startup
     * that Ford changed from TI's values.
     */
    omap5_regs_preset(regs, 0x4ae06110, 4);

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

    s->vmcu = qemu_chardev_new("vmcu", TYPE_SYNC3_VMCU, NULL, NULL,
                               &error_fatal);
    s->bluetooth = qemu_chardev_new("bluetooth", TYPE_SYNC3_BLUETOOTH, NULL,
                                    NULL, &error_fatal);
    if (s->vehicle) {
        object_property_set_str(OBJECT(s->vmcu), "vehicle", s->vehicle,
                                &error_fatal);
    }
    for (int i = 0; i < ARRAY_SIZE(sync3_uart); i++) {
        DeviceState *dev = qdev_new(TYPE_OMAP5_UART);

        /* UART1 leads to the vehicle microcontroller, UART5 to the radio chip */
        qdev_prop_set_chr(dev, "chardev",
                          sync3_uart[i].base == 0x4806a000 ? s->vmcu :
                          sync3_uart[i].base == 0x48066000 ? s->bluetooth :
                          serial_hd(i));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, sync3_uart[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(mp, sync3_uart[i].spi));
    }
    for (int i = 0; i < ARRAY_SIZE(sync3_gpio); i++) {
        DeviceState *dev = qdev_new(TYPE_OMAP5_GPIO);

        qdev_prop_set_uint32(dev, "straps", i == 1 ? sync3_gpio2_straps(s) : 0);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, sync3_gpio[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(mp, sync3_gpio[i].spi));
        gpio[i] = dev;
    }
    for (int i = 0; i < ARRAY_SIZE(sync3_timer); i++) {
        sync3_create(TYPE_OMAP5_TIMER, sync3_timer[i].base,
                     qdev_get_gpio_in(mp, sync3_timer[i].spi));
    }
    for (int i = 0; i < ARRAY_SIZE(sync3_i2c); i++) {
        i2c[i] = sync3_create(TYPE_OMAP5_I2C, sync3_i2c[i].base,
                              qdev_get_gpio_in(mp, sync3_i2c[i].spi));
    }
    pmic = sync3_i2c_slave(i2c[0], TYPE_PALMAS, 0x48);
    omap5_regs_set_pmic(regs, pmic);

    wlan = qdev_new(TYPE_SYNC3_WLAN);
    qdev_realize_and_unref(wlan, NULL, &error_fatal);
    qdev_connect_gpio_out_named(wlan, "irq", 0,
                                qdev_get_gpio_in(gpio[0], SYNC3_WLAN_IRQ));

    sdma = sync3_create(TYPE_OMAP5_SDMA, 0x4a056000, qdev_get_gpio_in(mp, 12));
    for (int i = 1; i < 4; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(sdma), i,
                           qdev_get_gpio_in(mp, 12 + i));
    }
    for (int i = 0; i < ARRAY_SIZE(sync3_mmc); i++) {
        DeviceState *dev = sync3_create(TYPE_OMAP5_MMCHS, sync3_mmc[i].base,
                                        qdev_get_gpio_in(mp, sync3_mmc[i].spi));

        qdev_connect_gpio_out_named(dev, "dma-tx", 0,
                                    qdev_get_gpio_in(sdma, sync3_mmc[i].tx));
        qdev_connect_gpio_out_named(dev, "dma-rx", 0,
                                    qdev_get_gpio_in(sdma, sync3_mmc[i].rx));
        /* MMCHS_DATA */
        omap5_sdma_add_port(sdma, sysmem, sync3_mmc[i].base + 0x220);
        if (i == SYNC3_EMMC) {
            DeviceState *card = qdev_new(TYPE_EMMC);

            qdev_prop_set_drive_err(card, "drive", s->emmc, &error_fatal);
            qdev_realize_and_unref(card, qdev_get_child_bus(dev, "sd-bus"),
                                   &error_fatal);
        } else if (i == SYNC3_SDIO) {
            sync3_wlan_attach(wlan, dev);
        }
    }
    sync3_i2c_slave(i2c[3], TYPE_SYNC3_APPLEIC, 0x10);
    sync3_create_sound(s, mp, sdma, i2c, gpio[7]);
    sync3_usb_create(sysmem, dma, 0x4a030000, qdev_get_gpio_in(mp, 92));
    cpld = sync3_create_display(i2c, gpio[7], sync3_create_graphics(mp));
    qdev_connect_gpio_out_named(cpld, "wlan-power", 0,
                                qdev_get_gpio_in_named(wlan, "power", 0));
}

static void sync3_get_u8(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    Sync3MachineState *s = SYNC3_MACHINE(obj);
    uint8_t value = strcmp(name, "variant") ? s->revision : s->variant;

    visit_type_uint8(v, name, &value, errp);
}

static void sync3_set_u8(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    Sync3MachineState *s = SYNC3_MACHINE(obj);
    uint8_t value;

    if (visit_type_uint8(v, name, &value, errp)) {
        *(strcmp(name, "variant") ? &s->revision : &s->variant) = value;
    }
}

static char *sync3_get_vehicle(Object *obj, Error **errp)
{
    return g_strdup(SYNC3_MACHINE(obj)->vehicle);
}

static void sync3_set_vehicle(Object *obj, const char *value, Error **errp)
{
    Sync3MachineState *s = SYNC3_MACHINE(obj);

    g_free(s->vehicle);
    s->vehicle = g_strdup(value);
}

static char *sync3_get_capture(Object *obj, Error **errp)
{
    return g_strdup(SYNC3_MACHINE(obj)->audio_capture);
}

static void sync3_set_capture(Object *obj, const char *value, Error **errp)
{
    Sync3MachineState *s = SYNC3_MACHINE(obj);

    g_free(s->audio_capture);
    s->audio_capture = g_strdup(value);
}

static void sync3_instance_init(Object *obj)
{
    Sync3MachineState *s = SYNC3_MACHINE(obj);

    s->variant = 3;             /* MY17, no navigation, 1 GiB RAM, 8 GB eMMC */
    s->revision = 1;
}

static void sync3_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Ford SYNC 3 head unit (TI OMAP5432)";
    mc->init = sync3_init;
    mc->reset = sync3_machine_reset;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    /*
     * The guest's page size. Without this QEMU works with 1 KiB pages: every
     * guest page is then a "large" one, whose invalidation flushes the TLB.
     */
    mc->minimum_page_bits = 12;
    mc->max_cpus = SYNC3_CPUS;
    mc->default_cpus = SYNC3_CPUS;
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "sync3.ram";
    mc->block_default_type = IF_SD;
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    object_class_property_add(oc, "variant", "uint8", sync3_get_u8,
                              sync3_set_u8, NULL, NULL);
    object_class_property_set_description(oc, "variant",
        "board variant straps 0..31 (3: MY17 non-nav 1 GiB, 8 GB eMMC)");
    object_class_property_add(oc, "revision", "uint8", sync3_get_u8,
                              sync3_set_u8, NULL, NULL);
    object_class_property_set_description(oc, "revision",
        "board revision straps 1..7 (A..G)");
    object_class_property_add_str(oc, "vehicle", sync3_get_vehicle,
                                  sync3_set_vehicle);
    object_class_property_set_description(oc, "vehicle",
        "file with the car's configuration and CAN frames");
    object_class_property_add_str(oc, "audio-capture", sync3_get_capture,
                                  sync3_set_capture);
    object_class_property_set_description(oc, "audio-capture",
        "path prefix of WAV files with what the sound links send");
}

static const TypeInfo sync3_machine = {
    .name = TYPE_SYNC3_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(Sync3MachineState),
    .instance_init = sync3_instance_init,
    .class_init = sync3_class_init,
};

static void sync3_register_types(void)
{
    type_register_static(&sync3_machine);
}

type_init(sync3_register_types)
