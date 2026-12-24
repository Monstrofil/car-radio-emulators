/*
 * Panasonic/Uconnect VP4R head unit: TI DRA74x (Jacinto 6), 2 GiB RAM, eMMC.
 *
 * The machine replaces the boot ROM and the IPL: it loads the QNX boot IFS from
 * the eMMC boot area chosen by NVM word 0x2B (or from -kernel) and passes the
 * board straps in the startup header, exactly where the IPL puts them. From the
 * QNX startup code onwards everything is the unmodified firmware.
 *
 * Copyright (c) 2026 vp4r project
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
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "hw/sd/sd.h"
#include "exec/address-spaces.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/gtimer.h"
#include "cpu.h"
#include "dra7_devices.h"
#include "vp4r_dmm.h"
#include "vp4r_dss.h"
#include "vp4r_sgx.h"
#include "rh850_spi.h"
#include "vp4r_secure.h"
#include "vp4r_bootrom.h"
#include "vp4r_usb.h"
#include "hw/i2c/i2c.h"
#include "vp4r_touch.h"
#include "dirana3.h"

#define TYPE_VP4R_MACHINE MACHINE_TYPE_NAME("vp4r")
OBJECT_DECLARE_SIMPLE_TYPE(Vp4rMachineState, VP4R_MACHINE)

#define VP4R_CPUS          2
#define VP4R_NUM_IRQ       192          /* 160 shared + 32 private */
#define EDMA_IRQ           49           /* routed by the crossbar at boot */
#define TOUCH_I2C          4            /* index of I2C5, the guest's pasi2c4 */
#define TOUCH_GPIO         2            /* index of GPIO3, the CHG line */
#define TOUCH_PIN          9
#define DIRANA3_I2C        3            /* index of I2C4, the guest's pasi2c3 */
#define DIRANA3_ADDRESS    0x1c
#define BOOTROM_BASE       0x40000000
#define BOOTROM_SIZE       0x1000
#define OCMC_BASE          0x40300000
#define OCMC_SIZE          (2560 * KiB)
#define PERIPHBASE         0x48210000
#define RAM_BASE           0x80000000
#define TILER_BASE         0x60000000
#define TILER_SIZE         (512 * MiB)
#define VP4R_UART_BT       0x48422000

/* eMMC layout */
#define EMMC_NVM_OFFSET    0x1700000
#define NVM_WORD_BOOT_AREA 0x2b
#define EMMC_BOOT_AREA_A   0xa00000
#define EMMC_BOOT_AREA_B   0x1100000
#define BOOT_IFS_ADDR      0x80100000
#define BOOT_IFS_MAX       (7 * MiB)
#define STARTUP_HDR_MAGIC  0x00ff7eeb
#define STARTUP_HDR_OFFSET 8            /* after the two-word entry stub */
#define STARTUP_INFO       0x40         /* startup_header.info[] */
#define STARTUP_INFO_BOARD 0x8000

struct Vp4rMachineState {
    MachineState parent_obj;
    A15MPPrivState mpcore;
    uint32_t board_info;   /* model_year<<24 | build<<16 | area<<8 | display */
    uint32_t boot_option;
    uint32_t boot_mode;    /* RH850 pins on GPIO4[4:3] */
    char *rh850_spi;       /* chardev of the SPI master */
    char *secure_key;      /* file with the VM's secure world keys */
    char *fuses;           /* the unit's DIE_ID and MAC fuse words */
    uint8_t *ifs;
    size_t ifs_size;
};

static const struct { hwaddr base; int spi; } vp4r_uart[] = {
    { 0x48020000, 74 },    /* UART3: console, first -serial */
    { 0x4806a000, 72 }, { 0x4806c000, 73 }, { 0x4806e000, 70 },
    { 0x48066000, 105 }, { 0x48068000, 101 },
    { VP4R_UART_BT, 71 },  /* UART8: Bluetooth HCI, "-chardev ID=vp4r-bt" */
}, vp4r_i2c[] = {
    { 0x48070000, 56 }, { 0x48072000, 57 }, { 0x48060000, 61 },
    { 0x4807a000, 62 }, { 0x4807c000, 60 },
}, vp4r_mmc[] = {
    { 0x480b4000, 86 },    /* MMC2: eMMC */
    { 0x4809c000, 83 }, { 0x480ad000, 94 }, { 0x480d1000, 96 },
}, vp4r_gpio[] = {
    { 0x4ae10000, 29 }, { 0x48055000, 30 }, { 0x48057000, 31 },
    { 0x48059000, 32 }, { 0x4805b000, 33 }, { 0x4805d000, 34 },
    { 0x48051000, 35 }, { 0x48053000, 121 },
}, vp4r_timer[] = {
    { 0x4ae18000, 37 }, { 0x48032000, 38 }, { 0x48034000, 39 },
    { 0x48036000, 40 }, { 0x4803e000, 45 }, { 0x48086000, 46 },
    { 0x48088000, 47 },
};

/*
 * GPIO1_2, GPIO1_3 and GPIO6_8 from the GPIO table of rs_radio, GPIO3_14 from
 * libpasi2cabs
 */
static const struct {
    uint8_t gpio, pin;                  /* gpio: index in vp4r_gpio */
} vp4r_dirana3_line[] = {
    [DIRANA3_RDS1] = { 0, 2 }, [DIRANA3_RDS2] = { 0, 3 },
    [DIRANA3_QUALITY] = { 5, 8 }, [DIRANA3_READY] = { 2, 14 },
};

static DeviceState *vp4r_create(const char *type, hwaddr base, qemu_irq irq)
{
    DeviceState *dev = qdev_new(type);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    if (irq) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, irq);
    }
    return dev;
}

static void vp4r_load_ifs(Vp4rMachineState *s, BlockBackend *emmc)
{
    const char *file = MACHINE(s)->kernel_filename;
    uint32_t *info;

    if (file) {
        g_autoptr(GError) err = NULL;

        if (!g_file_get_contents(file, (char **)&s->ifs, &s->ifs_size, &err)) {
            error_report("cannot read boot IFS: %s", err->message);
            exit(1);
        }
    } else {
        uint32_t area;

        if (!emmc) {
            error_report("no boot IFS: attach an eMMC image "
                         "(-drive if=sd,...) or pass -kernel FILE");
            exit(1);
        }
        if (blk_pread(emmc, EMMC_NVM_OFFSET + NVM_WORD_BOOT_AREA * 4, 4, &area,
                      0) < 0) {
            error_report("cannot read the NVM area of the eMMC image");
            exit(1);
        }
        area = le32_to_cpu(area);
        info_report("vp4r: NVM word 0x2b = %u, booting eMMC area %c", area,
                    area == 2 ? 'B' : 'A');
        s->ifs_size = BOOT_IFS_MAX;
        s->ifs = g_malloc(s->ifs_size);
        if (blk_pread(emmc, area == 2 ? EMMC_BOOT_AREA_B : EMMC_BOOT_AREA_A,
                      s->ifs_size, s->ifs, 0) < 0) {
            error_report("cannot read the boot IFS from the eMMC image");
            exit(1);
        }
    }
    if (s->ifs_size < 0x108 ||
        ldl_le_p(s->ifs + STARTUP_HDR_OFFSET) != STARTUP_HDR_MAGIC) {
        error_report("boot IFS has no QNX startup header at offset 8");
        exit(1);
    }
    info = (uint32_t *)(s->ifs + STARTUP_HDR_OFFSET + STARTUP_INFO);
    info[0] = cpu_to_le32(STARTUP_INFO_BOARD | 12 << 16);  /* type, size */
    info[1] = cpu_to_le32(s->board_info);
    info[2] = cpu_to_le32(s->boot_option);
    info[3] = 0;                                           /* end of list */
    rom_add_blob_fixed("vp4r.boot-ifs", s->ifs, s->ifs_size, BOOT_IFS_ADDR);
}

static void vp4r_cpu_reset(void *opaque)
{
    ARMCPU *cpu = opaque;

    cpu_reset(CPU(cpu));
    cpu_set_pc(CPU(cpu), BOOTROM_BASE);
}

static void vp4r_create_display(DeviceState *mp)
{
    DeviceState *dmm = vp4r_create(TYPE_VP4R_DMM, VP4R_DMM_REGS_BASE, NULL);

    memory_region_add_subregion_overlap(get_system_memory(),
        VP4R_TILER_PAGE_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(dmm), VP4R_DMM_MMIO_PAGE_VIEW),
        1);
    vp4r_create(TYPE_VP4R_DISPC, VP4R_DISPC_BASE,
                qdev_get_gpio_in(mp, VP4R_DISPC_SPI));
    vp4r_create(TYPE_VP4R_SGX, VP4R_SGX_BASE,
                qdev_get_gpio_in(mp, VP4R_SGX_SPI));
}

/* What tells this unit's chip from others; the values stay out of the source. */
static void vp4r_preset_fuses(DeviceState *regs, const char *fuses)
{
    static const hwaddr address[] = {
        0x4ae0c200, 0x4ae0c204, 0x4ae0c208, 0x4ae0c20c, 0x4ae0c210, /* DIE_ID */
        0x4a002514, 0x4a002518,                                     /* MAC */
    };
    g_auto(GStrv) words = NULL;

    if (!fuses) {
        return;
    }
    words = g_strsplit(fuses, ":", -1);
    if (g_strv_length(words) != ARRAY_SIZE(address)) {
        error_report("fuses: expected %zu words", ARRAY_SIZE(address));
        exit(1);
    }
    for (int i = 0; i < ARRAY_SIZE(address); i++) {
        dra7_regfile_preset(regs, address[i], strtoul(words[i], NULL, 16));
    }
}

static void vp4r_init(MachineState *machine)
{
    Vp4rMachineState *s = VP4R_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *rom = g_new(MemoryRegion, 1), *ocmc = g_new(MemoryRegion, 1);
    MemoryRegion *tiler = g_new(MemoryRegion, 1);
    DeviceState *regs, *mp, *dirana3;
    DeviceState *gpio[ARRAY_SIZE(vp4r_gpio)], *i2c[ARRAY_SIZE(vp4r_i2c)];
    BlockBackend *emmc = NULL;

    if (machine->ram_size != 2 * GiB) {
        error_report("the VP4R has exactly 2 GiB of RAM");
        exit(1);
    }
    for (int i = 0; i < machine->smp.cpus; i++) {
        Object *cpu = object_new(machine->cpu_type);

        object_property_set_bool(cpu, "has_el2", false, &error_fatal);
        object_property_set_int(cpu, "reset-cbar", PERIPHBASE, &error_fatal);
        object_property_set_int(cpu, "midr", 0x412fc0f2, &error_fatal);
        object_property_set_int(cpu, "cntfrq", 6144000, &error_fatal);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        qemu_register_reset(vp4r_cpu_reset, ARM_CPU(cpu));
    }

    memory_region_add_subregion(sysmem, RAM_BASE, machine->ram);
    memory_region_init_rom(rom, NULL, "vp4r.bootrom", BOOTROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, BOOTROM_BASE, rom);
    rom_add_blob_fixed("vp4r.bootrom", vp4r_bootrom, sizeof(vp4r_bootrom),
                       BOOTROM_BASE);
    memory_region_init_ram(ocmc, NULL, "vp4r.ocmc", OCMC_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, OCMC_BASE, ocmc);

    /* Plain RAM; vp4r_create_display() puts the page-mode view over it */
    memory_region_init_ram(tiler, NULL, "vp4r.tiler", TILER_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, TILER_BASE, tiler);

    regs = qdev_new(TYPE_DRA7_REGFILE);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(regs), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(regs), 0, 0x40000000, -10);
    dra7_regfile_preset(regs, 0x4ae06110, 2);           /* SYS_CLKSEL: 20 MHz */
    dra7_regfile_preset(regs, 0x4ae0c204, 0x1b99002f);  /* DRA752 ES1.1 */
    dra7_regfile_preset(regs, 0x4ae0c214, 0x2e6404cc);  /* PROD_ID, as on units */
    vp4r_preset_fuses(regs, s->fuses);
    dra7_regfile_preset(regs, 0x4a00516c, 75 << 8);     /* MPU PLL: 1.5 GHz */
    dra7_regfile_preset(regs, 0x4a005170, 1);
    dra7_regfile_preset(regs, 0x4a080014, 1);           /* OCP2SCP1/3 reset */
    dra7_regfile_preset(regs, 0x4a090014, 1);
    for (hwaddr spi = 0x48098000; spi <= 0x4809a000; spi += 0x2000) {
        dra7_regfile_preset(regs, spi + 0x114, 1);      /* McSPI1/2 reset */
    }
    dra7_regfile_preset(regs, 0x480b8114, 1);           /* McSPI3/4 reset */
    dra7_regfile_preset(regs, 0x480ba114, 1);
    /* PLLCTRL status of USB3, SATA, video 1/2 and HDMI: reset done, locked */
    static const uint32_t pll_status[] = {
        0x4a084c04, 0x4a096804, 0x58004304, 0x58009304, 0x58040204,
    };
    for (int i = 0; i < ARRAY_SIZE(pll_status); i++) {
        dra7_regfile_preset(regs, pll_status[i], 3);
    }
    dra7_regfile_preset(regs, 0x4ae07d04, 1);           /* RSTST: cold reset */
    /* PLLs as the IPL leaves them: locked */
    static const uint32_t clkmode[] = {
        0x4a005120, 0x4a005160, 0x4a0051a0, 0x4a0051e0, 0x4a005210, 0x4a005234,
        0x4a005284, 0x4a0052a8, 0x4a0052d8, 0x4a008140, 0x4a008180, 0x4a008200,
    };
    for (int i = 0; i < ARRAY_SIZE(clkmode); i++) {
        dra7_regfile_preset(regs, clkmode[i], 7);
    }

    object_initialize_child(OBJECT(machine), "mpcore", &s->mpcore,
                            TYPE_A15MPCORE_PRIV);
    mp = DEVICE(&s->mpcore);
    qdev_prop_set_uint32(mp, "num-cpu", machine->smp.cpus);
    qdev_prop_set_uint32(mp, "num-irq", VP4R_NUM_IRQ);
    sysbus_realize(SYS_BUS_DEVICE(mp), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(mp), 0, PERIPHBASE);
    for (int i = 0; i < machine->smp.cpus; i++) {
        DeviceState *cpu = DEVICE(qemu_get_cpu(i));

        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i,
                           qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i + machine->smp.cpus,
                           qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
    }

    vp4r_usb_init(mp);
    for (int i = 0; i < ARRAY_SIZE(vp4r_uart); i++) {
        DeviceState *dev = qdev_new(TYPE_DRA7_UART);

        qdev_prop_set_chr(dev, "chardev",
                          vp4r_uart[i].base == VP4R_UART_BT
                          ? qemu_chr_find("vp4r-bt") : serial_hd(i));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, vp4r_uart[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(mp, vp4r_uart[i].spi));
    }
    for (int i = 0; i < ARRAY_SIZE(vp4r_gpio); i++) {
        DeviceState *dev = qdev_new(TYPE_DRA7_GPIO);

        gpio[i] = dev;

        qdev_prop_set_uint32(dev, "straps", i == 3 ? s->boot_mode << 3 : 0);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, vp4r_gpio[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(mp, vp4r_gpio[i].spi));
    }
    for (int i = 0; i < ARRAY_SIZE(vp4r_i2c); i++) {
        i2c[i] = vp4r_create(TYPE_DRA7_I2C, vp4r_i2c[i].base,
                             qdev_get_gpio_in(mp, vp4r_i2c[i].spi));
    }
    vp4r_touch_create(I2C_BUS(qdev_get_child_bus(i2c[TOUCH_I2C], "i2c")),
                      qdev_get_gpio_in(gpio[TOUCH_GPIO], TOUCH_PIN));
    dirana3 = DEVICE(i2c_slave_create_simple(
        I2C_BUS(qdev_get_child_bus(i2c[DIRANA3_I2C], "i2c")), TYPE_DIRANA3,
        DIRANA3_ADDRESS));
    for (int i = 0; i < DIRANA3_NUM_LINES; i++) {
        qdev_connect_gpio_out_named(dirana3, DIRANA3_LINES, i,
            qdev_get_gpio_in(gpio[vp4r_dirana3_line[i].gpio],
                             vp4r_dirana3_line[i].pin));
    }
    for (int i = 0; i < ARRAY_SIZE(vp4r_timer); i++) {
        vp4r_create(TYPE_DRA7_TIMER, vp4r_timer[i].base,
                    qdev_get_gpio_in(mp, vp4r_timer[i].spi));
    }
    for (int i = 0; i < ARRAY_SIZE(vp4r_mmc); i++) {
        DeviceState *dev = vp4r_create(TYPE_DRA7_HSMMC, vp4r_mmc[i].base,
                                       qdev_get_gpio_in(mp, vp4r_mmc[i].spi));
        DriveInfo *drive = i == 0 ? drive_get(IF_SD, 0, 0) : NULL;

        if (drive) {
            DeviceState *card = qdev_new(TYPE_EMMC);

            emmc = blk_by_legacy_dinfo(drive);
            /* before the card, which takes write permission on the image */
            vp4r_load_ifs(s, emmc);
            qdev_prop_set_drive_err(card, "drive", emmc, &error_fatal);
            qdev_realize_and_unref(card, qdev_get_child_bus(dev, "sd-bus"),
                                   &error_fatal);
        }
    }
    if (!emmc) {
        vp4r_load_ifs(s, NULL);
    }
    vp4r_create_display(mp);
    vp4r_secure_create(s->secure_key);
    if (s->rh850_spi) {
        Chardev *master = qemu_chr_find(s->rh850_spi);

        if (!master) {
            error_report("rh850: no chardev '%s'", s->rh850_spi);
            exit(1);
        }
        vp4r_rh850_spi_create(master, qdev_get_gpio_in(mp, EDMA_IRQ));
    }
}

static char *vp4r_get_fuses(Object *obj, Error **errp)
{
    return g_strdup(VP4R_MACHINE(obj)->fuses);
}

static void vp4r_set_fuses(Object *obj, const char *value, Error **errp)
{
    VP4R_MACHINE(obj)->fuses = g_strdup(value);
}

static char *vp4r_get_secure_key(Object *obj, Error **errp)
{
    return g_strdup(VP4R_MACHINE(obj)->secure_key);
}

static void vp4r_set_secure_key(Object *obj, const char *value, Error **errp)
{
    VP4R_MACHINE(obj)->secure_key = g_strdup(value);
}

static char *vp4r_get_rh850(Object *obj, Error **errp)
{
    return g_strdup(VP4R_MACHINE(obj)->rh850_spi);
}

static void vp4r_set_rh850(Object *obj, const char *value, Error **errp)
{
    VP4R_MACHINE(obj)->rh850_spi = g_strdup(value);
}

#define VP4R_UINT32_PROP(name)                                                \
static void vp4r_get_##name(Object *obj, Visitor *v, const char *prop,        \
                            void *opaque, Error **errp)                       \
{                                                                             \
    visit_type_uint32(v, prop, &VP4R_MACHINE(obj)->name, errp);               \
}                                                                             \
static void vp4r_set_##name(Object *obj, Visitor *v, const char *prop,        \
                            void *opaque, Error **errp)                       \
{                                                                             \
    visit_type_uint32(v, prop, &VP4R_MACHINE(obj)->name, errp);               \
}
VP4R_UINT32_PROP(board_info)
VP4R_UINT32_PROP(boot_option)
VP4R_UINT32_PROP(boot_mode)

static void vp4r_instance_init(Object *obj)
{
    VP4R_MACHINE(obj)->board_info = 0x02000003; /* MY20, area 0 (USA), display 3 */
    VP4R_MACHINE(obj)->boot_option = 2;         /* internal; 0 is SD card */
}

static void vp4r_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Panasonic/Uconnect VP4R head unit (TI DRA74x)";
    mc->init = vp4r_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    /*
     * The guest's page size. Without this QEMU works with 1 KiB pages: every
     * guest page is then a "large" one, whose invalidation flushes the TLB.
     */
    mc->minimum_page_bits = 12;
    mc->max_cpus = VP4R_CPUS;
    mc->default_cpus = VP4R_CPUS;
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "vp4r.ram";
    mc->block_default_type = IF_SD;
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    object_class_property_add(oc, "board-info", "uint32", vp4r_get_board_info,
                              vp4r_set_board_info, NULL, NULL);
    object_class_property_set_description(oc, "board-info",
        "strap word: model_year<<24 | build_status<<16 | area_code<<8 | display");
    object_class_property_add(oc, "boot-option", "uint32", vp4r_get_boot_option,
                              vp4r_set_boot_option, NULL, NULL);
    object_class_property_set_description(oc, "boot-option",
        "boot source reported by the IPL: 2 internal (NOR/eMMC), 0 SD card");
    object_class_property_add(oc, "boot-mode", "uint32", vp4r_get_boot_mode,
                              vp4r_set_boot_mode, NULL, NULL);
    object_class_property_set_description(oc, "boot-mode",
        "RH850 mode pins: 0 application, 1 flashloader, 2 ecall, 3 test");
    object_class_property_add_str(oc, "secure-key", vp4r_get_secure_key,
                                  vp4r_set_secure_key);
    object_class_property_set_description(oc, "secure-key",
        "64-byte file with the keys of the secure world stand-in");
    object_class_property_add_str(oc, "fuses", vp4r_get_fuses,
                                  vp4r_set_fuses);
    object_class_property_set_description(oc, "fuses",
        "chip identity: 5 DIE_ID words, MAC high and low, hex, ':' between");
    object_class_property_add_str(oc, "rh850", vp4r_get_rh850,
                                  vp4r_set_rh850);
    object_class_property_set_description(oc, "rh850",
        "chardev of the RH850 as SPI master on McSPI1 (guest/rh850.py)");
}

static const TypeInfo vp4r_machine_type = {
    .name = TYPE_VP4R_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(Vp4rMachineState),
    .instance_init = vp4r_instance_init,
    .class_init = vp4r_class_init,
};

static void vp4r_register_types(void)
{
    type_register_static(&vp4r_machine_type);
}

type_init(vp4r_register_types)
