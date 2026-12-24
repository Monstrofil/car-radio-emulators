/*
 * Mazda Connect CMU, type CMU150: i.MX6 Quad, 1 GiB DDR3, 8 MiB SPI NOR,
 * 1 GiB raw NAND, eMMC on uSDHC3.
 *
 * Built on QEMU's fsl-imx6 SoC. What this file adds was read from the
 * firmware: the board code of the stock kernel (mx6q_cmu_board_init) and the
 * stock boot loader. See ../README.md for what is measured and what is not.
 *
 * The mask ROM is not part of any firmware package. Its job is done here in
 * C, at reset: read the image vector table at offset 0x400 of the SPI NOR
 * flash, copy the image to the address it names and jump to its entry. From
 * there on, the stock boot loader runs.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/arm/fsl-imx6.h"
#include "hw/boards.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "hw/misc/unimp.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/ssi/ssi.h"
#include "migration/blocker.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/system.h"
#include "imx6_gc.h"
#include "imx6_gpmi.h"
#include "imx6_iomuxc.h"
#include "imx6_ipu.h"
#include "cmu_panel.h"
#include "cmu_display.h"
#include "cmu_vip.h"
#include "cmu_bt.h"
#include "imx6_ssi.h"
#include "nand_onfi.h"
#include "tlv320aic310x.h"

#define TYPE_MAZDA_CMU MACHINE_TYPE_NAME("mazda-cmu")
OBJECT_DECLARE_SIMPLE_TYPE(MazdaCmuState, MAZDA_CMU)

struct MazdaCmuState {
    MachineState parent_obj;
    FslIMX6State *soc;
    BlockBackend *nor;
    DeviceState *iomuxc;
    Error *no_snapshots;
    bool started;
};

#define NOR_SIZE    (8 * MiB)
#define IVT_OFFSET  0x400

/* fsl-imx6.h names these blocks but QEMU has no model of them */
static const struct {
    const char *name;
    hwaddr base, size;
} unmodelled[] = {
    { "hdmi", FSL_IMX6_HDMI_ADDR, FSL_IMX6_HDMI_SIZE },
    { "gpv2", FSL_IMX6_GPV_2_PL301_CFG_ADDR, FSL_IMX6_GPV_2_PL301_CFG_SIZE },
    { "gpv3", FSL_IMX6_GPV_3_PL301_CFG_ADDR, FSL_IMX6_GPV_3_PL301_CFG_SIZE },
    { "gpv4", FSL_IMX6_GPV_4_PL301_CFG_ADDR, FSL_IMX6_GPV_4_PL301_CFG_SIZE },
    { "gpv0", FSL_IMX6_GPV_0_PL301_CFG_ADDR, FSL_IMX6_GPV_0_PL301_CFG_SIZE },
    { "gpv1", FSL_IMX6_GPV_1_PL301_CFG_ADDR, FSL_IMX6_GPV_1_PL301_CFG_SIZE },
    { "sata", FSL_IMX6_SATA_ADDR, FSL_IMX6_SATA_SIZE },
    { "spdif", FSL_IMX6_SPDIF_ADDR, FSL_IMX6_SPDIF_SIZE },
    { "esai", FSL_IMX6_ESAI_ADDR, FSL_IMX6_ESAI_SIZE },
    { "asrc", FSL_IMX6_ASRC_ADDR, FSL_IMX6_ASRC_SIZE },
    { "spba", FSL_IMX6_AIPS1_SPBA_ADDR, FSL_IMX6_AIPS1_SPBA_SIZE },
    { "pwm1", FSL_IMX6_PWM1_ADDR, FSL_IMX6_PWM1_SIZE },
    { "pwm2", FSL_IMX6_PWM2_ADDR, FSL_IMX6_PWM2_SIZE },
    { "pwm3", FSL_IMX6_PWM3_ADDR, FSL_IMX6_PWM3_SIZE },
    { "pwm4", FSL_IMX6_PWM4_ADDR, FSL_IMX6_PWM4_SIZE },
    { "flexcan1", FSL_IMX6_CAN1_ADDR, FSL_IMX6_CAN1_SIZE },
    { "flexcan2", FSL_IMX6_CAN2_ADDR, FSL_IMX6_CAN2_SIZE },
    { "kpp", FSL_IMX6_KPP_ADDR, FSL_IMX6_KPP_SIZE },
    { "dcic1", FSL_IMX6_DCIC1_ADDR, FSL_IMX6_DCIC1_SIZE },
    { "dcic2", FSL_IMX6_DCIC2_ADDR, FSL_IMX6_DCIC2_SIZE },
    { "coresight", FSL_IMX6_DAP_ROM_TABLE_ADDR, 0x3c000 },
    { "mlb", FSL_IMX6_MLB150_ADDR, FSL_IMX6_MLB150_SIZE },
    { "romcp", FSL_IMX6_ROMCP_ADDR, FSL_IMX6_ROMCP_SIZE },
    { "eim", FSL_IMX6_EIM_ADDR, FSL_IMX6_EIM_SIZE },
    { "csu", FSL_IMX6_CSU_ADDR, FSL_IMX6_CSU_SIZE },
    { "tzasc1", FSL_IMX6_TZASC1_ADDR, FSL_IMX6_TZASC1_SIZE },
    { "tzasc2", FSL_IMX6_TZASC2_ADDR, FSL_IMX6_TZASC2_SIZE },
    { "mipi-csi", FSL_IMX6_MIPI_CSI_ADDR, FSL_IMX6_MIPI_CSI_SIZE },
    { "mipi-dsi", FSL_IMX6_MIPI_DSI_ADDR, FSL_IMX6_MIPI_DSI_SIZE },
    { "vdoa", FSL_IMX6_VDOA_ADDR, FSL_IMX6_VDOA_SIZE },
    { "eim-mem", FSL_IMX6_EIM_MEM_ADDR, FSL_IMX6_EIM_MEM_SIZE },
    /* what the models leave open inside of their 16 KiB slots */
    { "aips1-gap", FSL_IMX6_AIPS_1_ADDR, FSL_IMX6_AIPS_1_SIZE },
    { "aips2-gap", FSL_IMX6_AIPS_2_ADDR, FSL_IMX6_AIPS_2_SIZE },
};

/* Registers that software expects to read back as written */
static const struct {
    const char *name;
    hwaddr base, size;
} storage[] = {
    { "aipstz1", FSL_IMX6_AIPS1_CFG_ADDR, FSL_IMX6_AIPS1_CFG_SIZE },
    { "aipstz2", FSL_IMX6_AIPS2_CFG_ADDR, FSL_IMX6_AIPS2_CFG_SIZE },
    { "mmdc0", FSL_IMX6_MMDC0_ADDR, FSL_IMX6_MMDC0_SIZE },
    { "mmdc1", FSL_IMX6_MMDC1_ADDR, FSL_IMX6_MMDC1_SIZE },
    { "usb-non-core", FSL_IMX6_USBOH3_USB_ADDR + 0x800, 0x200 },
};

static BlockBackend *flash_drive(int unit)
{
    DriveInfo *dinfo = drive_get(IF_MTD, 0, unit);

    return dinfo ? blk_by_legacy_dinfo(dinfo) : NULL;
}

static void create_nor(MazdaCmuState *m)
{
    FslIMX6State *soc = m->soc;
    DeviceState *mux = m->iomuxc = qdev_new(TYPE_IMX6_IOMUXC);
    DeviceState *flash = qdev_new("s25sl064p");
    BusState *bus = qdev_get_child_bus(DEVICE(&soc->spi[0]), "spi");

    sysbus_realize_and_unref(SYS_BUS_DEVICE(mux), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(mux), 0, FSL_IMX6_IOMUXC_ADDR);

    m->nor = flash_drive(0);
    if (m->nor) {
        qdev_prop_set_drive_err(flash, "drive", m->nor, &error_fatal);
    }
    /* one dummy byte in a fast read: the ECSPI sends it as it is */
    qdev_prop_set_uint8(flash, "spansion-cr2nv", 1);
    qdev_realize_and_unref(flash, bus, &error_fatal);
    qdev_connect_gpio_out(mux, 0,
                          qdev_get_gpio_in_named(flash, SSI_GPIO_CS, 0));
    qdev_connect_gpio_out(DEVICE(&soc->gpio[1]), 30, qdev_get_gpio_in(mux, 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(&soc->spi[0]), 1,
                       qdev_get_gpio_in(mux, 1));
}

/* the vehicle interface processor, on ECSPI2 */
static void create_vip(MazdaCmuState *m)
{
    FslIMX6State *soc = m->soc;
    DeviceState *gpio2 = DEVICE(&soc->gpio[1]);
    DeviceState *vip = qdev_new(TYPE_CMU_VIP);

    qdev_realize_and_unref(vip, qdev_get_child_bus(DEVICE(&soc->spi[1]), "spi"),
                           &error_fatal);
    qdev_connect_gpio_out(gpio2, 26,
                          qdev_get_gpio_in_named(vip, SSI_GPIO_CS, 0));
    qdev_connect_gpio_out(vip, 0, qdev_get_gpio_in(gpio2, 10));
}

static void create_nand(MazdaCmuState *m)
{
    DeviceState *gic = DEVICE(&m->soc->a9mpcore);
    DeviceState *nand = qdev_new(TYPE_NAND_ONFI);
    DeviceState *gpmi = qdev_new(TYPE_IMX6_GPMI);
    SysBusDevice *sbd = SYS_BUS_DEVICE(gpmi);
    BlockBackend *blk = flash_drive(1);

    if (blk) {
        qdev_prop_set_drive_err(nand, "drive", blk, &error_fatal);
    }
    object_property_add_child(OBJECT(m), "nand", OBJECT(nand));
    qdev_realize_and_unref(nand, NULL, &error_fatal);
    object_property_set_link(OBJECT(gpmi), "nand", OBJECT(nand), &error_fatal);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FSL_IMX6_APBH_BRIDGE_DMA_ADDR);
    sysbus_mmio_map(sbd, 1, FSL_IMX6_GPMI_ADDR);
    sysbus_mmio_map(sbd, 2, FSL_IMX6_BCH_ADDR);
    sysbus_connect_irq(sbd, 0,
                       qdev_get_gpio_in(gic, FSL_IMX6_APBH_BRIDGE_DMA_IRQ));
    sysbus_connect_irq(sbd, 1, qdev_get_gpio_in(gic, FSL_IMX6_GPMI_IRQ));
    sysbus_connect_irq(sbd, 2, qdev_get_gpio_in(gic, FSL_IMX6_BCH_IRQ));
}

/* The codec's MCLK is CLKO2 (board code of the stock kernel) */
static uint32_t clko2_hz(void *opaque)
{
    uint32_t v = FSL_IMX6(opaque)->ccm.ccm[CCM_CCOSR];

    if (!(v >> 24 & 1)) {
        return 0;
    }
    if (extract32(v, 16, 5) != 14) {
        qemu_log_mask(LOG_UNIMP, "ccm: source %u of CLKO2 is not modelled\n",
                      extract32(v, 16, 5));
        return 0;
    }
    return 24000000 / (extract32(v, 21, 3) + 1);
}

/* SDMA, the SSIs and the codec at port 4 of the AUDMUX */
static void create_sound(MazdaCmuState *m)
{
    static const int irq[3] = {
        FSL_IMX6_SSI1_IRQ, FSL_IMX6_SSI2_IRQ, FSL_IMX6_SSI3_IRQ
    };
    static const hwaddr base[4] = {
        FSL_IMX6_SSI1_ADDR, FSL_IMX6_SSI2_ADDR, FSL_IMX6_SSI3_ADDR,
        FSL_IMX6_AUDMUX_ADDR
    };
    DeviceState *gic = DEVICE(&m->soc->a9mpcore);
    DeviceState *sdma = sysbus_create_simple("imx6-sdma", FSL_IMX6_SDMA_ADDR,
                                  qdev_get_gpio_in(gic, FSL_IMX6_SDMA_IRQ));
    DeviceState *audio = qdev_new(TYPE_IMX6_AUDIO);
    SysBusDevice *sbd = SYS_BUS_DEVICE(audio);

    sysbus_realize_and_unref(sbd, &error_fatal);
    for (int i = 0; i < 4; i++) {
        sysbus_mmio_map(sbd, i, base[i]);
    }
    for (int i = 0; i < 3; i++) {
        g_autofree char *name = g_strdup_printf("tx-dma%d", i + 1);

        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(gic, irq[i]));
        qdev_connect_gpio_out_named(audio, name, 0,
                                    qdev_get_gpio_in(sdma, 38 + 4 * i));
    }
    aic310x_connect(i2c_slave_create_simple(m->soc->i2c[0].bus,
                                            TYPE_TLV320AIC310X, 0x18),
                    IMX6_AUDIO(audio), 4, clko2_hz, m->soc);
}

static void create_sd(MazdaCmuState *m, int unit, int controller)
{
    DriveInfo *dinfo = drive_get(IF_SD, 0, unit);
    BusState *bus = qdev_get_child_bus(DEVICE(&m->soc->esdhc[controller]),
                                       "sd-bus");
    DeviceState *card;

    if (!dinfo) {
        return;
    }
    card = qdev_new("emmc");
    qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(dinfo),
                            &error_fatal);
    qdev_realize_and_unref(card, bus, &error_fatal);
}

static void create_caam(MazdaCmuState *m)
{
    DeviceState *dev = qdev_new("imx6-caam");
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FSL_IMX6_CAAM_ADDR);
    for (int i = 0; i < 2; i++) {
        sysbus_connect_irq(sbd, i,
                           qdev_get_gpio_in(DEVICE(&m->soc->a9mpcore),
                                            FSL_IMX6_CAAM0_IRQ + i));
    }
}

static void create_display(MazdaCmuState *m)
{
    static const hwaddr base[] = { FSL_IMX6_IPU_1_ADDR, FSL_IMX6_IPU_2_ADDR };
    DeviceState *panel = qdev_new(TYPE_CMU_PANEL);

    for (int i = 0; i < 2; i++) {
        DeviceState *ipu = qdev_new(TYPE_IMX6_IPU);
        SysBusDevice *sbd = SYS_BUS_DEVICE(ipu);

        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, base[i] + 0x200000);
        for (int n = 0; n < 2; n++) {   /* synchronous, error */
            sysbus_connect_irq(sbd, n,
                               qdev_get_gpio_in(DEVICE(&m->soc->a9mpcore),
                                                6 + i * 2 - n));
        }
        object_property_set_link(OBJECT(panel), i ? "ipu2" : "ipu1",
                                 OBJECT(ipu), &error_fatal);
    }
    object_property_set_link(OBJECT(panel), "iomuxc", OBJECT(m->iomuxc),
                             &error_fatal);
    qdev_realize_and_unref(panel, NULL, &error_fatal);
}

static void create_gpus(MazdaCmuState *m)
{
    static const struct { uint32_t model; hwaddr base; int irq; } core[] = {
        { 0x2000, FSL_IMX6_GPU_3D_ADDR, FSL_IMX6_GPU3D_IRQ },
        { 0x320, FSL_IMX6_GPU_2D_ADDR, 10 },
        { 0x355, FSL_IMX6_OPENVG_ADDR, 11 },
    };

    for (int i = 0; i < ARRAY_SIZE(core); i++) {
        DeviceState *dev = qdev_new(TYPE_IMX6_GC);

        qdev_prop_set_uint32(dev, "model", core[i].model);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, core[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(DEVICE(&m->soc->a9mpcore),
                                            core[i].irq));
    }
}

static void mazda_cmu_init(MachineState *machine)
{
    MazdaCmuState *m = MAZDA_CMU(machine);
    MemoryRegion *sys = get_system_memory();
    DeviceState *unit, *bt;

    if (machine->ram_size != 1 * GiB) {
        error_report("the CMU has 1 GiB of RAM");
        exit(1);
    }
    error_setg(&m->no_snapshots, "The state of the CMU's devices cannot be "
               "saved: no snapshots, no migration");
    migrate_add_blocker(&m->no_snapshots, &error_fatal);
    m->soc = FSL_IMX6(object_new(TYPE_FSL_IMX6));
    object_property_add_child(OBJECT(machine), "soc", OBJECT(m->soc));
    /* the display unit is on UART1 */
    unit = qdev_new(TYPE_CMU_DISPLAY);
    qdev_prop_set_chr(DEVICE(&m->soc->uart[0]), "chardev",
                      cmu_display_chardev(unit));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(unit), &error_fatal);
    /* the Bluetooth controller is on UART4 */
    bt = qdev_new(TYPE_CMU_BT);
    qdev_prop_set_chr(DEVICE(&m->soc->uart[3]), "chardev", cmu_bt_chardev(bt));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(bt), &error_fatal);
    qdev_realize(DEVICE(m->soc), NULL, &error_fatal);
    memory_region_add_subregion(sys, FSL_IMX6_MMDC_ADDR, machine->ram);

    for (int i = 0; i < ARRAY_SIZE(unmodelled); i++) {
        create_unimplemented_device(unmodelled[i].name, unmodelled[i].base,
                                    unmodelled[i].size);
    }
    for (int i = 0; i < ARRAY_SIZE(storage); i++) {
        cmu_regfile_create(storage[i].name, storage[i].base, storage[i].size);
    }
    sysbus_create_simple("imx6-gpc", FSL_IMX6_GPC_ADDR, NULL);
    sysbus_create_simple("imx6-ocotp", FSL_IMX6_OCOTPCTRL_ADDR, NULL);
    sysbus_create_simple("imx6-vpu", FSL_IMX6_VPU_ADDR,
                         qdev_get_gpio_in(DEVICE(&m->soc->a9mpcore),
                                          FSL_IMX6_VPU_IRQ));
    create_caam(m);
    create_gpus(m);
    create_nor(m);
    create_vip(m);
    create_display(m);
    /* power-down of the serializer: GPIO5_20; touch interrupt: GPIO6_5 */
    qdev_connect_gpio_out(DEVICE(&m->soc->gpio[4]), 20,
                          qdev_get_gpio_in(unit, 0));
    qdev_connect_gpio_out(unit, 0,
                          qdev_get_gpio_in(DEVICE(&m->soc->gpio[5]), 5));
    create_sound(m);
    i2c_slave_create_simple(m->soc->i2c[2].bus, "mfi-auth", 0x10);
    create_nand(m);
    create_sd(m, 0, 2);                 /* eMMC */
}

/*
 * Without an image to start, the mask ROM waits for one on USB. That is not
 * modelled: at power-on the emulator ends with a message, and when the guest
 * has destroyed its boot flash and restarts, the CPU just waits.
 */
static void rom_gives_up(MazdaCmuState *m, const char *why)
{
    uint32_t *loop = memory_region_get_ram_ptr(&m->soc->rom) + 0x100;

    if (!m->started) {
        error_report("%s", why);
        exit(1);
    }
    warn_report("%s: the CPU waits for ever", why);
    stl_le_p(&loop[0], 0xe320f003);     /* wfi */
    stl_le_p(&loop[1], 0xeafffffd);     /* back to it */
    cpu_set_pc(CPU(&m->soc->cpu[0]), FSL_IMX6_ROM_ADDR + 0x100);
}

/* What the mask ROM does for SPI NOR boot, see the comment at the top */
static void boot_rom(MazdaCmuState *m)
{
    FslIMX6State *soc = m->soc;
    uint32_t ivt[8], start, len;
    g_autofree uint8_t *image = NULL;

    /* fuses: boot from serial ROM; BOOT_MODE pins 00 */
    soc->src.regs[SRC_SBMR1] = 0x30;
    soc->src.regs[SRC_SBMR2] = 0;
    soc->ccm.analog[USB_ANALOG_DIGPROG] = 0x00630002;   /* i.MX6Q TO1.2 */
    stl_le_p(memory_region_get_ram_ptr(&soc->rom) + 0x48, 0x12);

    if (!m->nor) {
        rom_gives_up(m, "no SPI NOR image: -drive if=mtd,index=0,...");
        return;
    }
    if (blk_pread(m->nor, IVT_OFFSET, sizeof(ivt), ivt, 0) < 0 ||
        (le32_to_cpu(ivt[0]) & 0xff0000ff) != 0x400000d1) {
        rom_gives_up(m, "no image vector table in the SPI NOR flash");
        return;
    }
    /* boot data: image start and length, relative to flash offset 0 */
    uint32_t bd[2], self = le32_to_cpu(ivt[5]), bdp = le32_to_cpu(ivt[4]);
    if (blk_pread(m->nor, IVT_OFFSET + (bdp - self), sizeof(bd), bd, 0) < 0) {
        rom_gives_up(m, "no boot data in the SPI NOR flash");
        return;
    }
    start = le32_to_cpu(bd[0]);
    len = le32_to_cpu(bd[1]);
    if (ivt[3] || start < FSL_IMX6_OCRAM_ADDR || len > FSL_IMX6_OCRAM_SIZE ||
        start > FSL_IMX6_OCRAM_ADDR + FSL_IMX6_OCRAM_SIZE - len) {
        rom_gives_up(m, "boot image outside of the internal RAM, or with a DCD");
        return;
    }
    image = g_malloc(len);
    if (blk_pread(m->nor, 0, len, image, 0) < 0) {
        rom_gives_up(m, "cannot read the boot image");
        return;
    }
    address_space_write(&address_space_memory, start, MEMTXATTRS_UNSPECIFIED,
                        image, len);
    cpu_set_pc(CPU(&soc->cpu[0]), le32_to_cpu(ivt[1]));
}

static void mazda_cmu_reset(MachineState *machine, ResetType type)
{
    MazdaCmuState *m = MAZDA_CMU(machine);

    qemu_devices_reset(type);
    for (int i = 0; i < machine->smp.cpus; i++) {
        cpu_reset(CPU(&m->soc->cpu[i]));
    }
    boot_rom(m);
    m->started = true;
}

static void mazda_cmu_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Mazda Connect CMU150 head unit (i.MX6 Quad)";
    mc->init = mazda_cmu_init;
    mc->reset = mazda_cmu_reset;
    mc->max_cpus = FSL_IMX6_NUM_CPUS;
    mc->default_cpus = 2;               /* the most the stock kernels start */
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "cmu.ram";
    mc->ignore_memory_transaction_failures = false;
    mc->minimum_page_bits = 12;         /* ARMv7 has no smaller pages */
}

static const TypeInfo mazda_cmu_info = {
    .name = TYPE_MAZDA_CMU,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(MazdaCmuState),
    .class_init = mazda_cmu_class_init,
};

static void mazda_cmu_register(void)
{
    type_register_static(&mazda_cmu_info);
}
type_init(mazda_cmu_register)
