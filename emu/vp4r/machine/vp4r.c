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
#include "hw/i2c/i2c.h"
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "hw/usb.h"
#include "dcsd_touch.h"
#include "dra7_devices.h"
#include "dra7_edma.h"
#include "dra7_mcasp.h"
#include "dra7_soc.h"
#include "fpdlink.h"
#include "rh850_spi.h"
#include "vp4r_panel.h"
#include "vp4r_secure.h"
#include "vp4r_touch.h"
#include "dirana3.h"

#define TYPE_VP4R_MACHINE MACHINE_TYPE_NAME("vp4r")
OBJECT_DECLARE_SIMPLE_TYPE(Vp4rMachineState, VP4R_MACHINE)

#define EDMA_IRQ           49           /* routed by the crossbar at boot */
#define TOUCH_I2C          DRA7_I2C5    /* the guest's pasi2c4 */
#define TOUCH_GPIO         2            /* index of GPIO3, the interrupt line */
#define TOUCH_PIN          9
#define DIRANA3_I2C        DRA7_I2C4    /* the guest's pasi2c3 */
#define DIRANA3_ADDRESS    0x1c

/*
 * Size of an external screen, as the firmware's gpiolib reads it: GPIO2 pin 27,
 * high for the 12 inch one
 */
#define DISPLAY_SIZE_GPIO  1            /* index of GPIO2 */
#define DISPLAY_SIZE_PIN   27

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

typedef enum {
    SCREEN_BUILT_IN,                    /* the head unit's own, 1024 x 768 */
    SCREEN_EXTERNAL_10,                 /* with a USB touch panel, 1024 x 768 */
    SCREEN_EXTERNAL_12,                 /* the same, 1280 x 800 */
    SCREEN_MOBIS,                       /* on the FPD-Link cable, 1024 x 768 */
    SCREEN_MELCO,                       /* the same, 800 x 1280 */
} Vp4rScreen;

static const char *const vp4r_screens[] = {
    [SCREEN_BUILT_IN] = "built-in",
    [SCREEN_EXTERNAL_10] = "external-10",
    [SCREEN_EXTERNAL_12] = "external-12",
    [SCREEN_MOBIS] = "mobis",
    [SCREEN_MELCO] = "melco",
};

struct Vp4rMachineState {
    MachineState parent_obj;
    Dra7Soc soc;
    uint32_t board_info;   /* model_year<<24 | build<<16 | area<<8 | display */
    uint32_t boot_option;
    uint32_t boot_mode;    /* RH850 pins on GPIO4[4:3] */
    char *rh850_spi;       /* chardev of the SPI master */
    char *panel;           /* chardev of the car behind the front panel */
    char *secure_key;      /* file with the VM's secure world keys */
    char *fuses;           /* the unit's DIE_ID and MAC fuse words */
    char *audio;           /* directory for what the McASPs send */
    char *microphone;      /* WAV file for what the microphone hears */
    DeviceState *microphone_port;
    Vp4rScreen screen;
    uint8_t *ifs;
    size_t ifs_size;
    BlockBackend *emmc;         /* where it came from, or NULL */
    bool started;
};

/*
 * Frame rates of the McASPs. The start script says which rate each port's driver
 * expects from the outside; McASP5 (Bluetooth) can also run at 16 kHz.
 */
static const uint32_t vp4r_mcasp_rate[DRA7_MCASPS] = {
    48000, 48000, 48000, 48000, 8000, 8000, 48000, 48000,
};

/*
 * McASP7 is wired to the Dirana3's input TDM1: the audio service selects that
 * input when the player starts to send there
 */
#define MEDIA_MCASP     6

/*
 * The programs that use the microphone (Android Auto, CarPlay, voice control) record
 * from McASP3. The way there leads through the Dirana3, see docs/sound.md
 */
#define MICROPHONE_MCASP 2

/*
 * GPIO1_2, GPIO1_3 and GPIO6_8 from the GPIO table of rs_radio, GPIO3_14 from
 * libpasi2cabs
 */
static const struct {
    uint8_t gpio, pin;                  /* gpio: index in soc->gpio */
} vp4r_dirana3_line[] = {
    [DIRANA3_RDS1] = { 0, 2 }, [DIRANA3_RDS2] = { 0, 3 },
    [DIRANA3_QUALITY] = { 5, 8 }, [DIRANA3_READY] = { 2, 14 },
};

/* The boot image as the eMMC has it now, or what is wrong with it */
static const char *vp4r_read_ifs(Vp4rMachineState *s, BlockBackend *emmc)
{
    uint32_t area;

    if (blk_pread(emmc, EMMC_NVM_OFFSET + NVM_WORD_BOOT_AREA * 4, 4, &area,
                  0) < 0) {
        return "cannot read the NVM area of the eMMC image";
    }
    area = le32_to_cpu(area);
    info_report("vp4r: NVM word 0x2b = %u, booting eMMC area %c", area,
                area == 2 ? 'B' : 'A');
    if (blk_pread(emmc, area == 2 ? EMMC_BOOT_AREA_B : EMMC_BOOT_AREA_A,
                  s->ifs_size, s->ifs, 0) < 0) {
        return "cannot read the boot IFS from the eMMC image";
    }
    return NULL;
}

/* What the IPL tells the startup program */
static bool vp4r_fill_ifs(Vp4rMachineState *s)
{
    uint32_t *info;

    if (s->ifs_size < 0x108 ||
        ldl_le_p(s->ifs + STARTUP_HDR_OFFSET) != STARTUP_HDR_MAGIC) {
        return false;
    }
    info = (uint32_t *)(s->ifs + STARTUP_HDR_OFFSET + STARTUP_INFO);
    info[0] = cpu_to_le32(STARTUP_INFO_BOARD | 12 << 16);  /* type, size */
    info[1] = cpu_to_le32(s->board_info);
    info[2] = cpu_to_le32(s->boot_option);
    info[3] = 0;                                           /* end of list */
    return true;
}

static void vp4r_load_ifs(Vp4rMachineState *s, BlockBackend *emmc)
{
    const char *file = MACHINE(s)->kernel_filename, *problem;

    if (file) {
        g_autoptr(GError) err = NULL;

        if (!g_file_get_contents(file, (char **)&s->ifs, &s->ifs_size, &err)) {
            error_report("cannot read boot IFS: %s", err->message);
            exit(1);
        }
    } else {
        if (!emmc) {
            error_report("no boot IFS: attach an eMMC image "
                         "(-drive if=sd,...) or pass -kernel FILE");
            exit(1);
        }
        s->ifs_size = BOOT_IFS_MAX;
        s->ifs = g_malloc(s->ifs_size);
        problem = vp4r_read_ifs(s, emmc);
        if (problem) {
            error_report("%s", problem);
            exit(1);
        }
        s->emmc = emmc;
    }
    if (!vp4r_fill_ifs(s)) {
        error_report("boot IFS has no QNX startup header at offset 8");
        exit(1);
    }
    rom_add_blob_fixed("vp4r.boot-ifs", s->ifs, s->ifs_size, BOOT_IFS_ADDR);
}

/* What tells this unit's chip from others; the values stay out of the source. */
static void vp4r_preset_fuses(DeviceState *regs, const char *file)
{
    static const hwaddr address[] = {
        0x4ae0c200, 0x4ae0c204, 0x4ae0c208, 0x4ae0c20c, 0x4ae0c210, /* DIE_ID */
        0x4a002514, 0x4a002518,                                     /* MAC */
    };
    g_auto(GStrv) words = NULL;
    g_autofree char *fuses = NULL;
    g_autoptr(GError) err = NULL;

    if (!file) {
        return;
    }
    if (!g_file_get_contents(file, &fuses, NULL, &err)) {
        error_report("fuses: %s", err->message);
        exit(1);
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

/* PLLs as the IPL, which this machine replaces, leaves them: locked */
static void vp4r_preset_ipl(DeviceState *regs)
{
    static const uint32_t clkmode[] = {
        0x4a005120, 0x4a005160, 0x4a0051a0, 0x4a0051e0, 0x4a005210, 0x4a005234,
        0x4a005284, 0x4a0052a8, 0x4a0052d8, 0x4a008140, 0x4a008180, 0x4a008200,
    };

    for (int i = 0; i < ARRAY_SIZE(clkmode); i++) {
        dra7_regfile_preset(regs, clkmode[i], 7);
    }
    dra7_regfile_preset(regs, 0x4a00516c, 75 << 8);     /* MPU PLL: 1.5 GHz */
    dra7_regfile_preset(regs, 0x4a005170, 1);
}

/*
 * What the 10 inch screen's touch panel reports at the edges of the picture.
 * The start script gives devi-hid a resolution and a calibration file, but this
 * devi-hid never uses the resolution and so finds no line for it in the file.
 * What remains is its scaling without a calibration, raw * 639 / 1023 across and
 * raw * 479 / 1023 down. These values become 1024 x 768 that way; see
 * docs/displays.md.
 */
static void vp4r_create_usb_touch(USBBus *bus, Vp4rScreen screen)
{
    DeviceState *dev = qdev_new("usb-touchscreen");

    if (screen == SCREEN_EXTERNAL_10) {
        qdev_prop_set_uint32(dev, "max-x", 1639);
        qdev_prop_set_uint32(dev, "max-y", 1640);
    }
    usb_realize_and_unref(USB_DEVICE(dev), bus, &error_fatal);
}

static void vp4r_create_touch(Vp4rMachineState *s)
{
    I2CBus *bus = I2C_BUS(qdev_get_child_bus(s->soc.i2c[TOUCH_I2C], "i2c"));
    qemu_irq line = qdev_get_gpio_in(s->soc.gpio[TOUCH_GPIO], TOUCH_PIN);
    unsigned build = extract32(s->board_info, 16, 8);
    I2CBus *display;
    qemu_irq display_line;

    switch (s->screen) {
    case SCREEN_BUILT_IN:
        vp4r_touch_create(bus, line);
        break;
    case SCREEN_EXTERNAL_10:
    case SCREEN_EXTERNAL_12:
        /* on the second controller, so that usb-bus.0 stays free for others */
        vp4r_create_usb_touch(USB_BUS(QLIST_FIRST(&s->soc.usb[1]->child_bus)),
                              s->screen);
        break;
    case SCREEN_MOBIS:
    case SCREEN_MELCO:
        /*
         * The serializer's address is a strap on the board. The firmware
         * (libwfdcfg-Mobis.so) looks at the build status to know it.
         */
        display = fpdlink_create(bus, build == 1 || build == 2 ? 0x0d : 0x0c,
                                 line, &display_line);
        dcsd_touch_create(display, s->screen == SCREEN_MOBIS ? DCSD_MOBIS
                                                             : DCSD_MELCO,
                          display_line);
        break;
    }
}

/* The chardev that a machine option names, or NULL for no option */
static Chardev *vp4r_chardev(const char *option, const char *name)
{
    Chardev *chr = name ? qemu_chr_find(name) : NULL;

    if (name && !chr) {
        error_report("%s: no chardev '%s'", option, name);
        exit(1);
    }
    return chr;
}

static void vp4r_init(MachineState *machine)
{
    Vp4rMachineState *s = VP4R_MACHINE(machine);
    Dra7Soc *soc = &s->soc;
    Dra7SocConfig config = {
        .boot_entry = BOOT_IFS_ADDR,
        .secure_bridge = true,
        .straps[3] = s->boot_mode << 3,
        .straps[DISPLAY_SIZE_GPIO] =
            s->screen == SCREEN_EXTERNAL_12 ? 1u << DISPLAY_SIZE_PIN : 0,
        .ipu2 = true,
    };
    DriveInfo *drive = drive_get(IF_SD, 0, 0);
    DeviceState *dirana3, *edma;
    Chardev *rh850;

    if (machine->ram_size != 2 * GiB) {
        error_report("the VP4R has exactly 2 GiB of RAM");
        exit(1);
    }
    for (int i = 0; i < DRA7_UARTS; i++) {
        config.uart[i] = serial_hd(i);
    }
    config.uart[DRA7_UART8] = qemu_chr_find("vp4r-bt");     /* Bluetooth HCI */
    dra7_soc_init(soc, machine, &config);
    vp4r_preset_fuses(soc->regs, s->fuses);
    vp4r_preset_ipl(soc->regs);

    vp4r_create_touch(s);
    dirana3 = DEVICE(i2c_slave_new(TYPE_DIRANA3, DIRANA3_ADDRESS));
    if (s->audio) {
        qdev_prop_set_string(dirana3, "directory", s->audio);
    }
    i2c_slave_realize_and_unref(I2C_SLAVE(dirana3),
        I2C_BUS(qdev_get_child_bus(soc->i2c[DIRANA3_I2C], "i2c")), &error_fatal);
    for (int i = 0; i < DIRANA3_NUM_LINES; i++) {
        qdev_connect_gpio_out_named(dirana3, DIRANA3_LINES, i,
            qdev_get_gpio_in(soc->gpio[vp4r_dirana3_line[i].gpio],
                             vp4r_dirana3_line[i].pin));
    }
    if (drive) {
        DeviceState *card = qdev_new(TYPE_EMMC);
        BlockBackend *emmc = blk_by_legacy_dinfo(drive);

        /* before the card, which takes write permission on the image */
        vp4r_load_ifs(s, emmc);
        qdev_prop_set_drive_err(card, "drive", emmc, &error_fatal);
        qdev_realize_and_unref(card, qdev_get_child_bus(soc->mmc[DRA7_MMC2],
                                                        "sd-bus"),
                               &error_fatal);
    } else {
        vp4r_load_ifs(s, NULL);
    }
    dra7_soc_create_display(soc, false);
    vp4r_panel_create(qemu_console_lookup_by_index(0),
                      vp4r_chardev("panel", s->panel));
    vp4r_secure_create(s->secure_key, &soc->mpu_memory);
    edma = dra7_edma_create(qdev_get_gpio_in(soc->gic, EDMA_IRQ));
    for (int i = 0; i < DRA7_MCASPS; i++) {
        DeviceState *mcasp = dra7_mcasp_create(i, edma, soc->xbar,
                                               vp4r_mcasp_rate[i], s->audio);

        if (i == MEDIA_MCASP) {
            dra7_mcasp_listen(mcasp, dirana3_tdm1, dirana3);
        }
        if (i == MICROPHONE_MCASP) {
            s->microphone_port = mcasp;
            dra7_mcasp_hear(mcasp, s->microphone ?: "", &error_fatal);
        }
    }
    rh850 = vp4r_chardev("rh850", s->rh850_spi);
    if (rh850) {
        vp4r_rh850_spi_create(rh850, edma);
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

static char *vp4r_get_audio(Object *obj, Error **errp)
{
    return g_strdup(VP4R_MACHINE(obj)->audio);
}

static void vp4r_set_audio(Object *obj, const char *value, Error **errp)
{
    VP4R_MACHINE(obj)->audio = g_strdup(value);
}

static char *vp4r_get_microphone(Object *obj, Error **errp)
{
    return g_strdup(VP4R_MACHINE(obj)->microphone);
}

/* Also while the machine runs: qom-set */
static void vp4r_set_microphone(Object *obj, const char *value, Error **errp)
{
    Vp4rMachineState *s = VP4R_MACHINE(obj);

    if (!s->microphone_port || dra7_mcasp_hear(s->microphone_port, value, errp)) {
        g_free(s->microphone);
        s->microphone = g_strdup(value);
    }
}

static bool vp4r_get_listens(Object *obj, Error **errp)
{
    Vp4rMachineState *s = VP4R_MACHINE(obj);

    return s->microphone_port && dra7_mcasp_listens(s->microphone_port);
}

static char *vp4r_get_screen(Object *obj, Error **errp)
{
    return g_strdup(vp4r_screens[VP4R_MACHINE(obj)->screen]);
}

static void vp4r_set_screen(Object *obj, const char *value, Error **errp)
{
    for (int i = 0; i < ARRAY_SIZE(vp4r_screens); i++) {
        if (!strcmp(value, vp4r_screens[i])) {
            VP4R_MACHINE(obj)->screen = i;
            return;
        }
    }
    error_setg(errp, "no screen '%s'", value);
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

static char *vp4r_get_panel(Object *obj, Error **errp)
{
    return g_strdup(VP4R_MACHINE(obj)->panel);
}

static void vp4r_set_panel(Object *obj, const char *value, Error **errp)
{
    VP4R_MACHINE(obj)->panel = g_strdup(value);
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
    dra7_soc_machine_init_ipu2(MACHINE(obj));
}

/* The IPL reads the image at every start: the guest may have installed another */
static void vp4r_reset(MachineState *machine, ResetType type)
{
    Vp4rMachineState *s = VP4R_MACHINE(machine);
    const char *problem;

    qemu_devices_reset(type);
    if (!s->emmc || !s->started) {              /* the first one is loaded */
        s->started = true;
        return;
    }
    problem = vp4r_read_ifs(s, s->emmc);
    if (!problem && !vp4r_fill_ifs(s)) {
        problem = "boot IFS has no QNX startup header at offset 8";
    }
    if (problem) {
        /* the image from before must not start in its place */
        error_report("%s: the CPU stays in the boot ROM", problem);
        dra7_soc_set_boot(&s->soc, 0, 0);
        return;
    }
    address_space_write(&address_space_memory, BOOT_IFS_ADDR,
                        MEMTXATTRS_UNSPECIFIED, s->ifs, s->ifs_size);
}

static void vp4r_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Panasonic/Uconnect VP4R head unit (TI DRA74x)";
    mc->init = vp4r_init;
    mc->reset = vp4r_reset;
    dra7_soc_machine_class_init(mc);
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "vp4r.ram";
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
        "file with the chip identity: 5 DIE_ID words, MAC high and low, hex, ':' "
        "between");
    object_class_property_add_str(oc, "audio", vp4r_get_audio, vp4r_set_audio);
    object_class_property_set_description(oc, "audio",
        "directory for WAV files of what each serial audio port sends");
    object_class_property_add_str(oc, "microphone", vp4r_get_microphone,
                                  vp4r_set_microphone);
    object_class_property_set_description(oc, "microphone",
        "WAV file that the microphone hears each time the radio listens");
    object_class_property_add_bool(oc, "microphone-listens", vp4r_get_listens,
                                   NULL);
    object_class_property_set_description(oc, "microphone-listens",
        "whether the radio records from the microphone's port now");
    object_class_property_add_str(oc, "screen", vp4r_get_screen,
                                  vp4r_set_screen);
    object_class_property_set_description(oc, "screen",
        "built-in, external-10, external-12, mobis or melco; board-info has to "
        "fit, see docs/displays.md");
    object_class_property_add_str(oc, "rh850", vp4r_get_rh850,
                                  vp4r_set_rh850);
    object_class_property_set_description(oc, "rh850",
        "chardev of the RH850 as SPI master on McSPI1 (guest/rh850.py)");
    object_class_property_add_str(oc, "panel", vp4r_get_panel,
                                  vp4r_set_panel);
    object_class_property_set_description(oc, "panel",
        "chardev of the car behind the buttons and knobs (guest/car.py)");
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
