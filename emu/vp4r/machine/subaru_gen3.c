/*
 * Harman/Subaru Starlink Gen 3.0 "High" head unit: TI DRA74x, 2 GiB RAM, eMMC.
 *
 * Only the boot ROM is replaced. At every reset it looks for a boot image with
 * a configuration header (the package's "mlo"), copies it to the on-chip RAM
 * and starts it with the boot parameter block that names the boot device. The
 * boot loader, the QNX image it loads and everything after are the firmware's.
 *
 * -drive if=sd,index=0   eMMC: boot partition 1, boot partition 2, user area
 * -drive if=sd,index=1   SD card
 * uart-boot=FILE         a boot image that the ROM receives over UART3 while
 *                        the eMMC is blank: the way in of a service bench
 * uart-first=on          ... although the eMMC has one, as with other SYSBOOT
 *                        pins
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "hw/irq.h"
#include "hw/i2c/i2c.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/system.h"
#include "chardev/char.h"
#include "hw/ssi/ssi.h"
#include "bcm4339_bt.h"
#include "dra7_devices.h"
#include "dra7_edma.h"
#include "dra7_mcasp.h"
#include "dra7_mcspi.h"
#include "si479xx.h"
#include "dra7_pmic.h"
#include "dra7_soc.h"
#include "subaru_ioc.h"
#include "subaru_touch.h"
#include "tw9990.h"

#define TYPE_SUBARU_GEN3_MACHINE MACHINE_TYPE_NAME("subaru-gen3")
OBJECT_DECLARE_SIMPLE_TYPE(SubaruGen3MachineState, SUBARU_GEN3_MACHINE)

#define EMMC_BOOT_SIZE  (4 * MiB)       /* guess: the chip type is not known */

/* From the command lines of spi-master and dev-ipc in the boot image */
#define MCSPI1_BASE     0x48098000
#define MCSPI1_SPI      65              /* irq=97 of the driver's file */
#define MCSPI1_DMA      34              /* ... and DMACh_write */
#define EDMA_SPI        49              /* as on the VP4R: a guess */
#define MCSPI2_BASE     0x4809a000
#define MCSPI2_SPI      66              /* irq=98 */
/*
 * Bluetooth: devc-seromap at 0x4ae2b000 is UART10. Its interrupt 181 is line 149,
 * to which the start-up code routes this source.
 */
#define UART10_BASE     0x4ae2b000
#define UART10_SOURCE   221
#define BT_RESET_GPIO   113             /* gpio.conf: BtReset, BtCTS */
#define BT_CTS_GPIO     101
#define IPC_REQ_GPIO    159             /* -I1159,1128 */
#define IPC_ACK_GPIO    128
/* Read by librvcplatformdra7xx.so; RvcApp takes 0 for "reverse gear engaged" */
#define REVERSE_N_GPIO  198
/* graphics.conf: tp_intr=1105, i2c_dev_name=/dev/i2c2, reset_gpio_pin=30 of
 * reset_gpio_base_addr=0x48057000 (GPIO3) */
#define TOUCH_IRQ_GPIO  105
#define TOUCH_RST_GPIO  94
/* RvcCmdLineArg.cfg: /dev/i2c0, 0x45; gpio.conf: TW9990_RST */
#define DECODER_ADDRESS 0x45
#define DECODER_RST_GPIO 157

/* What the boot ROM hands over: r0 points to this block */
#define ROM_PARAMS      0x4037e000
#define ROM_DEV_SD      5               /* MMC1 */
#define ROM_DEV_EMMC_BT 6               /* MMC2, boot partition */
#define ROM_DEV_EMMC    7               /* MMC2, user area; all as the MLO reads them */
#define ROM_DEV_UART    0x43            /* UART3 */
/* A boot image: configuration header, then size and load address, then code */
#define CH_SIZE         0x200
#define CH_MAGIC_OFFSET 0x14
#define CH_MAGIC        "CHSETTINGS"
#define MLO_MAX         (512 * KiB)

struct SubaruGen3MachineState {
    MachineState parent_obj;
    Dra7Soc soc;
    BlockBackend *emmc, *sd;
    DeviceState *emmc_card;
    char *emmc_nv;              /* file with the eMMC's non-volatile EXT_CSD */
    char *uart_boot;
    bool uart_first;
    Chardev *bluetooth;
    bool telephone;             /* one that can be paired is in the car */
    char *audio;                /* directory for what the McASPs send */
};

/* Frame rates of the McASPs, from the command lines of io-audio */
static const uint32_t subaru_mcasp_rate[DRA7_MCASPS] = {
    48000, 48000, 48000, 8000, 44100, 48000, 48000, 48000,
};

/* Check a boot image and copy it to where its header says. */
static bool rom_load(const uint8_t *image, size_t length, uint32_t *entry)
{
    uint32_t size, load;

    if (length < CH_SIZE + 8 ||
        memcmp(image + CH_MAGIC_OFFSET, CH_MAGIC, strlen(CH_MAGIC))) {
        return false;
    }
    size = ldl_le_p(image + CH_SIZE);
    load = ldl_le_p(image + CH_SIZE + 4);
    if (!size || size > length - CH_SIZE - 8 || load < DRA7_OCMC_BASE ||
        load >= ROM_PARAMS || size > ROM_PARAMS - load) {
        warn_report("boot ROM: header with size 0x%x, address 0x%x refused",
                    size, load);
        return false;
    }
    address_space_write(&address_space_memory, load, MEMTXATTRS_UNSPECIFIED,
                        image + CH_SIZE + 8, size);
    *entry = load;
    return true;
}

static bool rom_load_block(BlockBackend *blk, int64_t offset, uint32_t *entry)
{
    g_autofree uint8_t *image = g_malloc(MLO_MAX);

    return blk_pread(blk, offset, MLO_MAX, image, 0) >= 0 &&
           rom_load(image, MLO_MAX, entry);
}

/* Raw mode of the ROM: one of four places on the card. */
static bool rom_load_raw(BlockBackend *blk, int64_t base, uint32_t *entry)
{
    for (int i = 0; i < 4; i++) {
        if (rom_load_block(blk, base + i * 128 * KiB, entry)) {
            return true;
        }
    }
    return false;
}

/*
 * File system mode of the ROM: the file MLO in the root directory of the active
 * FAT partition. Enough of FAT12 and FAT16 for what the firmware formats.
 */
static bool rom_load_fat(BlockBackend *blk, int64_t base, uint32_t *entry)
{
    uint8_t sector[512], dirent[32];
    g_autofree uint8_t *fat = NULL, *image = NULL;
    uint32_t cluster_size, clusters, reserved, fat_size, root_entries, sectors;
    uint32_t cluster, size, done = 0;
    int64_t root, data;
    int part;

    if (blk_pread(blk, base, 512, sector, 0) < 0 ||
        lduw_le_p(sector + 510) != 0xaa55) {
        return false;
    }
    for (part = 446; part < 510 && sector[part] != 0x80; part += 16) {
    }
    if (part >= 510) {
        return false;
    }
    base += ldl_le_p(sector + part + 8) * 512LL;
    if (blk_pread(blk, base, 512, sector, 0) < 0 ||
        lduw_le_p(sector + 510) != 0xaa55 || lduw_le_p(sector + 11) != 512) {
        return false;
    }
    cluster_size = sector[13] * 512;
    reserved = lduw_le_p(sector + 14);
    root_entries = lduw_le_p(sector + 17);
    sectors = lduw_le_p(sector + 19) ?: ldl_le_p(sector + 32);
    fat_size = lduw_le_p(sector + 22) * 512;
    root = base + reserved * 512LL + (int64_t)sector[16] * fat_size;
    data = root + ROUND_UP(root_entries * 32, 512);
    if (!cluster_size || !fat_size || !root_entries ||
        data - base >= sectors * 512LL) {
        return false;                   /* FAT32 has neither of the two */
    }
    clusters = (sectors * 512LL - (data - base)) / cluster_size;
    fat = g_malloc0(fat_size + 2);
    if (blk_pread(blk, base + reserved * 512LL, fat_size, fat, 0) < 0) {
        return false;
    }

    for (uint32_t i = 0; ; i++) {
        if (i == root_entries ||
            blk_pread(blk, root + i * 32, 32, dirent, 0) < 0 || !dirent[0]) {
            return false;
        }
        if (!memcmp(dirent, "MLO        ", 11) && !(dirent[11] & 0x18)) {
            break;
        }
    }
    cluster = lduw_le_p(dirent + 26);
    size = ldl_le_p(dirent + 28);
    if (size > MLO_MAX) {
        return false;
    }
    image = g_malloc0(size + cluster_size);
    while (done < size) {
        uint32_t at = clusters < 4085 ? cluster * 3 / 2 : cluster * 2;

        if (cluster < 2 || cluster >= clusters + 2 || at >= fat_size ||
            blk_pread(blk, data + (cluster - 2) * (int64_t)cluster_size,
                      cluster_size, image + done, 0) < 0) {
            return false;
        }
        done += cluster_size;
        at = lduw_le_p(fat + at);
        cluster = clusters >= 4085 ? at : cluster & 1 ? at >> 4 : at & 0xfff;
    }
    return rom_load(image, size, entry);
}

/*
 * Guess: the order of devices. The real one is set by the SYSBOOT pins, which
 * are not known. The installer writes its boot loader to the eMMC's boot
 * partitions and as a file into the active partition, but it does not enable
 * the former in the eMMC. So a unit may start either way.
 */
static void rom_boot(SubaruGen3MachineState *s)
{
    uint32_t entry = 0, words[3] = { 0 };
    uint8_t device = 0;

    if (s->emmc && !s->uart_first) {
        unsigned config = object_property_get_uint(OBJECT(s->emmc_card),
                                                   "boot-config", &error_abort);
        unsigned enabled = extract32(config, 3, 3);     /* 1, 2: boot area */

        if ((enabled == 1 || enabled == 2) &&
            rom_load_block(s->emmc, (enabled - 1) * EMMC_BOOT_SIZE, &entry)) {
            device = ROM_DEV_EMMC_BT;
        } else if (rom_load_raw(s->emmc, 2 * EMMC_BOOT_SIZE, &entry) ||
                   rom_load_fat(s->emmc, 2 * EMMC_BOOT_SIZE, &entry)) {
            device = ROM_DEV_EMMC;
        }
    }
    if (s->sd && !s->uart_first && !device && rom_load_raw(s->sd, 0, &entry)) {
        device = ROM_DEV_SD;
    }
    if (!device && s->uart_boot) {
        g_autofree char *image = NULL;
        g_autoptr(GError) err = NULL;
        gsize length;

        if (!g_file_get_contents(s->uart_boot, &image, &length, &err)) {
            warn_report("boot ROM: %s", err->message);
        } else if (rom_load((uint8_t *)image, length, &entry)) {
            device = ROM_DEV_UART;
        }
    }
    if (device) {
        info_report("boot ROM: image found, boot device %u", device);
        words[2] = cpu_to_le32(device);
        address_space_write(&address_space_memory, ROM_PARAMS,
                            MEMTXATTRS_UNSPECIFIED, words, sizeof(words));
    } else {
        warn_report("boot ROM: no boot image found");
    }
    dra7_soc_set_boot(&s->soc, entry, ROM_PARAMS);
}

static void subaru_reset(MachineState *machine, ResetType type)
{
    bcm4339_bt_reset(SUBARU_GEN3_MACHINE(machine)->bluetooth);
    qemu_devices_reset(type);
    rom_boot(SUBARU_GEN3_MACHINE(machine));
}

static DeviceState *subaru_card(Dra7Soc *soc, int slot, const char *type,
                                BlockBackend *blk, const char *nv)
{
    DeviceState *card = qdev_new(type);

    qdev_prop_set_drive_err(card, "drive", blk, &error_fatal);
    if (!strcmp(type, TYPE_EMMC)) {
        qdev_prop_set_uint64(card, "boot-partition-size", EMMC_BOOT_SIZE);
        if (nv) {
            qdev_prop_set_string(card, "nv-file", nv);
        }
    }
    qdev_realize_and_unref(card, qdev_get_child_bus(soc->mmc[slot], "sd-bus"),
                           &error_fatal);
    return card;
}

static qemu_irq subaru_gpio(Dra7Soc *soc, unsigned number)
{
    return qdev_get_gpio_in(soc->gpio[number / 32], number % 32);
}

/* The RH850 is an SPI slave of McSPI2; -chardev ...,id=ioc is its program. */
static void subaru_create_ioc(Dra7Soc *soc)
{
    DeviceState *spi = dra7_soc_create(TYPE_DRA7_MCSPI, MCSPI2_BASE,
                                       qdev_get_gpio_in(soc->gic, MCSPI2_SPI));
    SSIBus *bus = (SSIBus *)qdev_get_child_bus(spi, "spi");
    DeviceState *ioc = qdev_new(TYPE_SUBARU_IOC);
    Chardev *chr = qemu_chr_find("ioc");

    if (chr) {
        qdev_prop_set_chr(ioc, "chardev", chr);
    }
    ssi_realize_and_unref(ioc, bus, &error_fatal);
    qdev_connect_gpio_out(spi, 0,
                          qdev_get_gpio_in_named(ioc, SSI_GPIO_CS, 0));
    qdev_connect_gpio_out_named(ioc, SUBARU_IOC_REQ, 0,
                                subaru_gpio(soc, IPC_REQ_GPIO));
    qdev_connect_gpio_out_named(ioc, SUBARU_IOC_ACK, 0,
                                subaru_gpio(soc, IPC_ACK_GPIO));
}

/*
 * The three tuners on McSPI1, with their chip selects and reset pins; -chardev
 * ...,id=tuner0 to tuner2 are their programs.
 */
static void subaru_create_tuners(Dra7Soc *soc, DeviceState *edma)
{
    static const struct {
        unsigned cs, reset;
    } tuners[] = {
        { 0, 158 },                     /* main, "DSPReset" */
        { 1, 140 },                     /* phase diversity, "PDTunerReset" */
        { 3, 92 },                      /* background, "BGTunerReset" */
    };
    DeviceState *spi = qdev_new(TYPE_DRA7_MCSPI);

    object_property_set_link(OBJECT(spi), "edma", OBJECT(edma), &error_fatal);
    qdev_prop_set_uint32(spi, "first-dma", MCSPI1_DMA);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(spi), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(spi), 0, MCSPI1_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(spi), 0,
                       qdev_get_gpio_in(soc->gic, MCSPI1_SPI));
    for (unsigned i = 0; i < ARRAY_SIZE(tuners); i++) {
        g_autofree char *id = g_strdup_printf("tuner%u", i);
        Chardev *chr = qemu_chr_find(id);
        DeviceState *dev = qdev_new(TYPE_SI479XX);
        unsigned reset = tuners[i].reset;

        qdev_prop_set_uint8(dev, "cs", tuners[i].cs);
        if (chr) {
            qdev_prop_set_chr(dev, "chardev", chr);
        }
        ssi_realize_and_unref(dev, (SSIBus *)qdev_get_child_bus(spi, "spi"),
                              &error_fatal);
        qdev_connect_gpio_out(spi, tuners[i].cs,
                              qdev_get_gpio_in_named(dev, SSI_GPIO_CS, 0));
        qdev_connect_gpio_out_named(soc->gpio[reset / 32], DRA7_GPIO_PINS,
                                    reset % 32, qdev_get_gpio_in(dev, 0));
    }
}

static void subaru_create_bluetooth(SubaruGen3MachineState *s)
{
    static const unsigned gpio[BCM4339_BT_PINS] = {
        [BCM4339_BT_ON] = BT_RESET_GPIO, [BCM4339_BT_CTS] = BT_CTS_GPIO,
    };
    Dra7Soc *soc = &s->soc;
    DeviceState *uart = qdev_new(TYPE_DRA7_UART);
    qemu_irq pins[BCM4339_BT_PINS];

    s->bluetooth = bcm4339_bt_create("bluetooth", s->telephone, pins);
    for (int i = 0; i < BCM4339_BT_PINS; i++) {
        qdev_connect_gpio_out_named(soc->gpio[gpio[i] / 32], DRA7_GPIO_PINS,
                                    gpio[i] % 32, pins[i]);
    }
    qdev_prop_set_chr(uart, "chardev", s->bluetooth);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, UART10_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                       qdev_get_gpio_in(soc->xbar, UART10_SOURCE));
}

static void subaru_create_touch(Dra7Soc *soc)
{
    I2CBus *bus = I2C_BUS(qdev_get_child_bus(soc->i2c[DRA7_I2C3], "i2c"));
    DeviceState *touch = subaru_touch_create(bus,
                                             subaru_gpio(soc, TOUCH_IRQ_GPIO));

    qdev_connect_gpio_out_named(soc->gpio[TOUCH_RST_GPIO / 32], DRA7_GPIO_PINS,
                                TOUCH_RST_GPIO % 32,
                                qdev_get_gpio_in_named(touch,
                                                       SUBARU_TOUCH_RESET, 0));
}

static void subaru_create_camera_decoder(Dra7Soc *soc)
{
    I2CBus *bus = I2C_BUS(qdev_get_child_bus(soc->i2c[DRA7_I2C1], "i2c"));

    qdev_connect_gpio_out_named(soc->gpio[DECODER_RST_GPIO / 32],
                                DRA7_GPIO_PINS, DECODER_RST_GPIO % 32,
                                qdev_get_gpio_in(tw9990_create(bus,
                                                     DECODER_ADDRESS), 0));
}

static void subaru_init(MachineState *machine)
{
    SubaruGen3MachineState *s = SUBARU_GEN3_MACHINE(machine);
    Dra7Soc *soc = &s->soc;
    Dra7SocConfig config = { .ipu2 = true };
    DeviceState *edma;
    DriveInfo *emmc = drive_get(IF_SD, 0, 0), *sd = drive_get(IF_SD, 0, 1);

    if (machine->ram_size != 2 * GiB) {
        error_report("the boot loader of this unit expects 2 GiB of RAM");
        exit(1);
    }
    for (int i = 0; i < DRA7_UARTS; i++) {
        config.uart[i] = serial_hd(i);
    }
    dra7_soc_init(soc, machine, &config);
    dra7_pmic_create(I2C_BUS(qdev_get_child_bus(soc->i2c[DRA7_I2C1], "i2c")));
    subaru_create_camera_decoder(soc);
    if (emmc) {
        s->emmc = blk_by_legacy_dinfo(emmc);
        s->emmc_card = subaru_card(soc, DRA7_MMC2, TYPE_EMMC, s->emmc,
                                   s->emmc_nv);
    }
    if (sd) {
        s->sd = blk_by_legacy_dinfo(sd);
        subaru_card(soc, DRA7_MMC1, TYPE_SD_CARD, s->sd, NULL);
    }
    subaru_create_ioc(soc);
    edma = dra7_edma_create(qdev_get_gpio_in(soc->gic, EDMA_SPI));
    subaru_create_tuners(soc, edma);
    for (int i = 0; i < DRA7_MCASPS; i++) {
        dra7_mcasp_create(i, edma, soc->xbar, subaru_mcasp_rate[i], s->audio);
    }
    subaru_create_touch(soc);
    subaru_create_bluetooth(s);
    qemu_irq_raise(subaru_gpio(soc, REVERSE_N_GPIO));
    dra7_soc_create_display(soc, true);
}

static char *subaru_get_emmc_nv(Object *obj, Error **errp)
{
    return g_strdup(SUBARU_GEN3_MACHINE(obj)->emmc_nv);
}

static void subaru_set_emmc_nv(Object *obj, const char *value, Error **errp)
{
    SUBARU_GEN3_MACHINE(obj)->emmc_nv = g_strdup(value);
}

static char *subaru_get_uart_boot(Object *obj, Error **errp)
{
    return g_strdup(SUBARU_GEN3_MACHINE(obj)->uart_boot);
}

static void subaru_set_uart_boot(Object *obj, const char *value, Error **errp)
{
    SUBARU_GEN3_MACHINE(obj)->uart_boot = g_strdup(value);
}

static bool subaru_get_uart_first(Object *obj, Error **errp)
{
    return SUBARU_GEN3_MACHINE(obj)->uart_first;
}

static void subaru_set_uart_first(Object *obj, bool value, Error **errp)
{
    SUBARU_GEN3_MACHINE(obj)->uart_first = value;
}

static bool subaru_get_telephone(Object *obj, Error **errp)
{
    return SUBARU_GEN3_MACHINE(obj)->telephone;
}

static void subaru_set_telephone(Object *obj, bool value, Error **errp)
{
    SUBARU_GEN3_MACHINE(obj)->telephone = value;
}

static char *subaru_get_audio(Object *obj, Error **errp)
{
    return g_strdup(SUBARU_GEN3_MACHINE(obj)->audio);
}

static void subaru_set_audio(Object *obj, const char *value, Error **errp)
{
    SUBARU_GEN3_MACHINE(obj)->audio = g_strdup(value);
}

static void subaru_instance_init(Object *obj)
{
    dra7_soc_machine_init_ipu2(MACHINE(obj));
}

static void subaru_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Harman/Subaru Starlink Gen 3.0 High head unit (TI DRA74x)";
    mc->init = subaru_init;
    mc->reset = subaru_reset;
    dra7_soc_machine_class_init(mc);
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "subaru.ram";
    object_class_property_add_str(oc, "emmc-nv", subaru_get_emmc_nv,
                                  subaru_set_emmc_nv);
    object_class_property_set_description(oc, "emmc-nv",
        "file that keeps the eMMC's boot partition setting between runs");
    object_class_property_add_str(oc, "uart-boot", subaru_get_uart_boot,
                                  subaru_set_uart_boot);
    object_class_property_set_description(oc, "uart-boot",
        "boot image that arrives over UART3 when no medium has one");
    object_class_property_add_bool(oc, "uart-first", subaru_get_uart_first,
                                   subaru_set_uart_first);
    object_class_property_set_description(oc, "uart-first",
        "look for the boot image on UART3 only");
    object_class_property_add_bool(oc, "telephone", subaru_get_telephone,
                                   subaru_set_telephone);
    object_class_property_set_description(oc, "telephone",
        "an invented telephone that the car can find and pair with");
    object_class_property_add_str(oc, "audio", subaru_get_audio,
                                  subaru_set_audio);
    object_class_property_set_description(oc, "audio",
        "directory for WAV files of what the serial audio ports send");
}

static const TypeInfo subaru_machine_type = {
    .name = TYPE_SUBARU_GEN3_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(SubaruGen3MachineState),
    .instance_init = subaru_instance_init,
    .class_init = subaru_class_init,
};

static void subaru_register_types(void)
{
    type_register_static(&subaru_machine_type);
}

type_init(subaru_register_types)
