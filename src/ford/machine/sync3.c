/*
 * Ford SYNC 3 head unit: TI OMAP5432 ES2.0, 2 CPUs, 1 or 2 GiB RAM, eMMC.
 *
 * The machine stands in for the boot ROM only. The ROM stand-in reads Ford's
 * first loader (MLO) from the eMMC; MLO sets up the PLLs and voltages and
 * loads the QNX boot image. All code after the ROM is unmodified firmware.
 *
 * The parts of the SoC that do not depend on the board are in omap5_soc.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "chardev/char.h"
#include "hw/boards.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "exec/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/runstate.h"
#include "system/system.h"
#include "omap5_soc.h"

#define TYPE_SYNC3_MACHINE MACHINE_TYPE_NAME("sync3")
OBJECT_DECLARE_SIMPLE_TYPE(Sync3MachineState, SYNC3_MACHINE)

struct Sync3MachineState {
    MachineState parent_obj;
    Omap5Soc soc;
    BlockBackend *emmc;
    Chardev *vmcu, *bluetooth;
    uint32_t reset_cause;               /* 0: not the guest's wish */
    bool started;                       /* it found its first loader once */
    uint8_t variant, revision;
    char *vehicle, *audio_capture;
};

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

/*
 * The ROM's raw eMMC boot: at sector 0, 0x100, 0x200 or 0x300 there is a
 * configuration header (CHSETTINGS), and one sector later the GP header (size,
 * load address) with the image behind it. Without any the ROM looks for other
 * boot devices, which there are none of here: the entry 0 keeps it waiting.
 */
static void sync3_load_mlo(Sync3MachineState *s, uint32_t reset_cause)
{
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
        if (dest < OMAP5_SRAM_BASE || size > OMAP5_SRAM_SIZE ||
            dest - OMAP5_SRAM_BASE > OMAP5_SRAM_SIZE - size) {
            continue;
        }
        if (blk_pread(s->emmc, offset + 520, size,
                      (uint8_t *)memory_region_get_ram_ptr(&s->soc.sram) +
                      (dest - OMAP5_SRAM_BASE), 0) < 0) {
            continue;
        }
        memory_region_set_dirty(&s->soc.sram, 0, OMAP5_SRAM_SIZE);
        omap5_soc_set_boot(&s->soc, OMAP5_BOOT_MMC2, reset_cause, dest);
        s->started = true;
        return;
    }
    if (!s->started) {
        error_report("sync3: no first loader (MLO) on the eMMC image");
        exit(1);
    }
    warn_report("sync3: there is no first loader (MLO) on the eMMC any more; "
                "the processor stays in the boot ROM");
    omap5_soc_set_boot(&s->soc, OMAP5_BOOT_MMC2, reset_cause, 0);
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
    omap5_soc_reset(&s->soc, type, cause);
    s->reset_cause = 0;
    sync3_load_mlo(s, cause);
}

/* Display controller and GPU (omap5.dtsi) */
static DeviceState *sync3_create_graphics(Omap5Soc *soc)
{
    omap5_create(TYPE_OMAP5_SGX, 0x56000000, omap5_soc_irq(soc, 21));
    return omap5_create(TYPE_OMAP5_DISPC, 0x58001000, omap5_soc_irq(soc, 25));
}

/*
 * CPLD on I2C4; serializer, display module and touch controller on I2C3. The
 * serializer's INTB is GPIO8_0: disp_rsrmgr makes it level sensitive, active
 * low, and attaches to interrupt 1224 = 1000 + 7 * 32.
 */
static DeviceState *sync3_create_display(Omap5Soc *soc, DeviceState *dispc)
{
    DeviceState *cpld = omap5_soc_i2c_slave(soc, 3, TYPE_SYNC3_CPLD, 0x18);
    DeviceState *display = omap5_soc_i2c_slave(soc, 2, TYPE_SYNC3_DISPLAY, 0x14);
    DeviceState *touch = omap5_soc_i2c_slave(soc, 2, TYPE_SYNC3_TOUCH, 0x4b);

    qdev_connect_gpio_out_named(cpld, "display-power", 0,
                                qdev_get_gpio_in_named(display, "power", 0));
    qdev_connect_gpio_out_named(dispc, "pclk", 0,
                                qdev_get_gpio_in_named(display, "pclk", 0));
    qdev_connect_gpio_out_named(display, "intb", 0,
                                qdev_get_gpio_in(soc->gpio[7], 0));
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
static void sync3_create_sound(Sync3MachineState *s)
{
    Omap5Soc *soc = &s->soc;
    DeviceState *codec = omap5_soc_i2c_slave(soc, 3, TYPE_SYNC3_CODEC, 0x13);
    DeviceState *port[ARRAY_SIZE(sync3_mcbsp)];

    qdev_connect_gpio_out(soc->gpio[7], 1,
                          qdev_get_gpio_in_named(codec, "reset", 0));
    for (int i = 0; i < ARRAY_SIZE(sync3_mcbsp); i++) {
        port[i] = qdev_new(TYPE_OMAP5_MCBSP);
        qdev_prop_set_string(port[i], "name", sync3_mcbsp[i].name);
        if (s->audio_capture) {
            qdev_prop_set_string(port[i], "capture", s->audio_capture);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(port[i]), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(port[i]), 0, sync3_mcbsp[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(port[i]), 0,
                           omap5_soc_irq(soc, sync3_mcbsp[i].spi));
        qdev_connect_gpio_out_named(port[i], "dma-tx", 0,
                                    qdev_get_gpio_in(soc->sdma,
                                                     sync3_mcbsp[i].tx));
        qdev_connect_gpio_out_named(port[i], "dma-rx", 0,
                                    qdev_get_gpio_in(soc->sdma,
                                                     sync3_mcbsp[i].rx));
        /* DRR_REG, DXR_REG */
        omap5_sdma_add_port(soc->sdma, get_system_memory(), sync3_mcbsp[i].base);
        omap5_sdma_add_port(soc->sdma, get_system_memory(),
                            sync3_mcbsp[i].base + 8);
    }
    omap5_mcbsp_set_clock(port[1], port[2]);
}

static void sync3_init(MachineState *machine)
{
    Sync3MachineState *s = SYNC3_MACHINE(machine);
    Omap5Soc *soc = &s->soc;
    Omap5SocConfig config = {
        /* never needed by this firmware, and never tried with it */
        .hypervisor = false,
        .straps[1] = sync3_gpio2_straps(s),
        .reboot = sync3_reboot,
    };
    DriveInfo *drive = drive_get(IF_SD, 0, 0);
    DeviceState *cpld, *wlan;

    if (!drive) {
        error_report("sync3: pass the eMMC image with "
                     "-drive if=sd,format=raw,file=FILE");
        exit(1);
    }
    s->emmc = blk_by_legacy_dinfo(drive);

    s->vmcu = qemu_chardev_new("vmcu", TYPE_SYNC3_VMCU, NULL, NULL,
                               &error_fatal);
    s->bluetooth = qemu_chardev_new("bluetooth", TYPE_SYNC3_BLUETOOTH, NULL,
                                    NULL, &error_fatal);
    if (s->vehicle) {
        object_property_set_str(OBJECT(s->vmcu), "vehicle", s->vehicle,
                                &error_fatal);
    }
    for (int i = 0; i < OMAP5_UARTS; i++) {
        config.serial[i] = serial_hd(i);
    }
    /* UART1 leads to the vehicle microcontroller, UART5 to the radio chip */
    config.serial[1] = s->vmcu;
    config.serial[4] = s->bluetooth;

    omap5_soc_init(soc, machine, &config);
    omap5_soc_insert_emmc(soc, s->emmc);
    omap5_regs_set_pmic(soc->regs, omap5_soc_i2c_slave(soc, 0, TYPE_PALMAS, 0x48));

    wlan = qdev_new(TYPE_SYNC3_WLAN);
    qdev_realize_and_unref(wlan, NULL, &error_fatal);
    qdev_connect_gpio_out_named(wlan, "irq", 0,
                                qdev_get_gpio_in(soc->gpio[0], SYNC3_WLAN_IRQ));
    sync3_wlan_attach(wlan, soc->mmc[SYNC3_SDIO]);

    omap5_soc_i2c_slave(soc, 3, TYPE_SYNC3_APPLEIC, 0x10);
    sync3_create_sound(s);
    sync3_usb_create(get_system_memory(), soc->dma, 0x4a030000,
                     omap5_soc_irq(soc, 92));
    cpld = sync3_create_display(soc, sync3_create_graphics(soc));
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
    omap5_soc_machine_class(mc);
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "sync3.ram";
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
