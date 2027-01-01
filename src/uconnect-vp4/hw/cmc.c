/*
 * Harman CMC board (Uconnect VP4 head unit): OMAP3730, 512 MiB RAM, raw NAND, eMMC, FRAM.
 *
 *   -bios nand-ipl-omap3730cmc.bin   start like the boot ROM: IPL in SRAM, system from NAND
 *   -kernel ifs-cmc.bin              skip the IPL: primary system image straight into RAM
 *   -drive if=mtd,index=0            NAND, 2048 blocks x 64 pages x (2048 + 64) bytes
 *   -drive if=mtd,index=1            FRAM, 8 KiB
 *   -drive if=sd,index=0             eMMC (MMC2); index=1 is a card on MMC1
 *   -serial                          1st: UART3 (console), then UART1, UART2, UART4
 *   -chardev ...,id=ioc              messages of the V850 companion controller, see cmc_ioc.c
 *   -M ...,audiodev=ID                sound behind the audio DSP, see adau144x.c; without it none
 *   -M ...,tuners=us|eu               the tuner chips on the board: Si4761 + Si4769 (default), or
 *                                     2 x Si4766 (phase diversity) + Si4769
 *   -global si476x.air=FILE           the stations they receive, see air-us.ini; without it only noise
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "hw/arm/boot.h"
#include "hw/boards.h"
#include "hw/i2c/i2c.h"
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "hw/sd/sd.h"
#include "hw/ssi/ssi.h"
#include "hw/usb/hcd-ehci.h"
#include "hw/usb/hcd-ohci.h"
#include "chardev/char.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-qom.h"
#include "omap3.h"

#define ROM_BASE  0x40000000
#define SRAM_BASE 0x40200000
#define RAM_BASE  0x80000000
#define IFS_LOAD  0x80100000

static DeviceState *intc;
static bool tuners_eu, hd_chip;
static char *otg_id, *test_chip;

static qemu_irq irqn(int n)
{
    return qdev_get_gpio_in(intc, n);
}

static DeviceState *add(const char *type, hwaddr base, int irq)
{
    DeviceState *d = qdev_new(type);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, base);
    if (irq >= 0) {
        sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(irq));
    }
    return d;
}

static void stub(const char *name, hwaddr base, uint32_t size, uint32_t sysstatus, bool quiet)
{
    DeviceState *d = qdev_new(TYPE_OMAP3_STUB);
    qdev_prop_set_string(d, "name", name);
    qdev_prop_set_uint32(d, "size", size);
    qdev_prop_set_uint32(d, "sysstatus", sysstatus);
    qdev_prop_set_bit(d, "quiet", quiet);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(d), 0, base, -10);
}

static void poke(hwaddr a, uint32_t v)
{
    address_space_stl(&address_space_memory, a, v, MEMTXATTRS_UNSPECIFIED, NULL);
}

static DeviceState *prcm, *sync32k;

static void cmc_reset(MachineState *m, ResetType type)
{
    if (!omap3_prcm_software_reset(prcm)) {     /* else the supply stays on */
        omap3_sync_power_up(sync32k);
    }
    qemu_devices_reset(type);
    cpu_reset(first_cpu);
    cpu_set_pc(first_cpu, ROM_BASE + 0x40);
    /* System control: general purpose OMAP3730, 1 GHz; SDRC with what the IPL (nand-ipl-omap3730cmc.bin) writes */
    poke(0x480022f0, 0x0000030f);
    poke(0x4800244c, 0x00000e00);
    poke(0x4830a204, 0x2b89102f);
    poke(0x6d000010, 0x10);
    poke(0x6d000014, 1);
    poke(0x6d000044, 0x100);
    poke(0x6d000060, 0x4a);
    poke(0x6d000080, 0x03690019);               /* 512 MiB: size in bits 8 to 17, 2 MiB each; 14 row, 11 column bits */
    poke(0x6d000084, 0x32);
    poke(0x6d00009c, 0x7ae1b4c6);
    poke(0x6d0000a0, 0x00021216);
    poke(0x6d0000a4, 0x0002da01);
    poke(0x6d0000b0, 0x02000000 | (128 << 8) | 0x99);
}

/*
 * What a bus master reaches through the interconnect, TRM table 9-14: these parts of the address space of the CPU
 * and nothing else. The CPU's interrupt controller, 0x48200000, is on no list.
 */
typedef struct { uint32_t base, size; } Window;
#define MEMORIES   { RAM_BASE, 0x40000000 }, { SRAM_BASE, 64 * KiB }
#define GPMC_SPACE { 0, 0x40000000 }

static MemoryRegion *master_bus(const char *name, const Window *w, int n)
{
    MemoryRegion *bus = g_new(MemoryRegion, 1);

    memory_region_init(bus, NULL, name, 4 * GiB);
    for (int i = 0; i < n; i++) {
        MemoryRegion *alias = g_new(MemoryRegion, 1);
        memory_region_init_alias(alias, NULL, name, get_system_memory(), w[i].base, w[i].size);
        memory_region_add_subregion(bus, w[i].base, alias);
    }
    return bus;
}

static DeviceState *add_master(const char *type, MemoryRegion *bus, hwaddr base, int irq)
{
    DeviceState *d = qdev_new(type);
    object_property_set_link(OBJECT(d), "memory", OBJECT(bus), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, base);
    sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(irq));
    return d;
}

static qemu_irq tuner_reset[3];
static int n_tuners;

static void tuners_reset(void *opaque, int n, int level)
{
    for (int i = 0; i < n_tuners; i++) {
        qemu_set_irq(tuner_reset[i], level);
    }
}

static void cmc_init(MachineState *m)
{
    static const struct { hwaddr base; int irq; } timers[] = {
        { 0x48318000, 37 }, { 0x49032000, 38 }, { 0x49034000, 39 }, { 0x49036000, 40 },
        { 0x49038000, 41 }, { 0x4903a000, 42 }, { 0x4903c000, 43 }, { 0x4903e000, 44 },
        { 0x49040000, 45 }, { 0x48086000, 46 }, { 0x48088000, 47 },
    };
    static const struct { hwaddr base; int irq, serial; } uarts[] = {
        { 0x49020000, 74, 0 }, { 0x4806a000, 72, 1 }, { 0x4806c000, 73, 2 },
        { 0x49042000, 80, 3 },
    };
    static const struct { hwaddr base; int irq; } gpios[] = {
        { 0x48310000, 29 }, { 0x49050000, 30 }, { 0x49052000, 31 },
        { 0x49054000, 32 }, { 0x49056000, 33 }, { 0x49058000, 34 },
    };
    static const struct { hwaddr base; int irq; } i2cs[] = {
        { 0x48070000, 56 }, { 0x48072000, 57 }, { 0x48060000, 61 },
    };
    static const struct { hwaddr base; int irq, tx, rx; } mmcs[] = {
        { 0x4809c000, 83, 61, 62 }, { 0x480b4000, 86, 47, 48 }, { 0x480ad000, 94, 77, 78 },
    };
    static const struct { int n, irq, tx, rx, fifo; hwaddr base; } mcbsps[] = {
        { 1, 16, 31, 32, 128, 0x48074000 }, { 2, 17, 33, 34, 1280, 0x49022000 },
        { 3, 22, 17, 18, 128, 0x49024000 }, { 4, 23, 19, 20, 128, 0x49026000 },
        { 5, 27, 21, 22, 128, 0x48096000 },
    };
    static const struct { hwaddr base; int irq, chans, tx[4]; } spis[] = {
        { 0x48098000, 65, 4, { 35, 37, 39, 41 } }, { 0x4809a000, 66, 2, { 43, 45 } },
        { 0x480b8000, 91, 2, { 15, 23 } }, { 0x480ba000, 48, 1, { 70 } },
    };
    static const Window ram_windows[] = { MEMORIES };
    static const Window usb_windows[] = { MEMORIES, GPMC_SPACE };
    static const Window dma_windows[] = {
        MEMORIES, GPMC_SPACE,
        { 0x48000000, 0x200000 }, { 0x48300000, 0x100000 }, { 0x49000000, 0x100000 },   /* L4 core, wake-up, peripheral */
        { 0x50000000, 0x10000 }, { 0x54000000, 0x800000 }, { 0x5c000000, 0x3000000 },   /* SGX, L4 emulation, IVA2.2 */
        { 0x6c000000, 0x3000000 },                              /* registers of the SMS, SDRC and GPMC */
    };
    uint32_t rom[] = {
        [0x00 / 4] = 0xe1b0f00e,        /* movs pc, lr */
        [0x04 / 4] = 0xe1b0f00e,
        [0x08 / 4] = 0xe1b0f00e,        /* secure monitor call: accepted, nothing to do */
        [0x40 / 4] = 0xe59f001c,        /* ldr r0, =ROM_BASE */
        [0x44 / 4] = 0xee0c0f30,        /* mcr MVBAR */
        [0x48 / 4] = 0xe59f0018,        /* ldr r0, =0x3fff */
        [0x4c / 4] = 0xee010f51,        /* mcr NSACR */
        [0x50 / 4] = 0xe3a00031,        /* mov r0, #(NS | FW | AW) */
        [0x54 / 4] = 0xee010f11,        /* mcr SCR */
        [0x58 / 4] = 0xf57ff06f,        /* isb */
        [0x5c / 4] = 0xe59fd00c,        /* ldr sp, =ROM stack */
        [0x60 / 4] = 0xe59ff004,        /* ldr pc, [entry] */
        [0x64 / 4] = ROM_BASE,
        [0x68 / 4] = 0x3fff,
        [0x6c / 4] = IFS_LOAD,
        [0x70 / 4] = SRAM_BASE + 0xfcb0,
    };
    MemoryRegion *sys = get_system_memory();
    MemoryRegion *sram = g_new(MemoryRegion, 1), *romr = g_new(MemoryRegion, 1);
    MemoryRegion *ram_bus, *usb_bus, *dma_bus;
    DeviceState *sdma, *gpmc, *d, *dsp, *mcbsp2 = NULL, *mmc[3], *i2c[3], *spi[4], *gpio[6];
    BlockBackend *blk;
    DriveInfo *di;
    AddressSpace *usb_as;
    Object *cpu;
    int i, k;

    cpu = object_new(m->cpu_type);
    qdev_realize(DEVICE(cpu), NULL, &error_fatal);

    memory_region_add_subregion(sys, RAM_BASE, m->ram);
    memory_region_init_ram(sram, NULL, "omap3.sram", 64 * KiB, &error_fatal);
    memory_region_add_subregion(sys, SRAM_BASE, sram);
    memory_region_init_rom(romr, NULL, "omap3.rom", 128 * KiB, &error_fatal);
    memory_region_add_subregion(sys, ROM_BASE, romr);
    /* the display; the GPU, which also has the GPMC in the table: left out, its thread takes only RAM */
    ram_bus = master_bus("omap3.ram-bus", ram_windows, ARRAY_SIZE(ram_windows));
    usb_bus = master_bus("omap3.usb-bus", usb_windows, ARRAY_SIZE(usb_windows));
    dma_bus = master_bus("omap3.dma-bus", dma_windows, ARRAY_SIZE(dma_windows));

    /* Anything not modelled below: registers that keep what is written. */
    stub("l4-core", 0x48000000, 0x300000, ~0u, false);
    stub("l4-wkup", 0x48300000, 0x100000, ~0u, false);
    sync32k = add(TYPE_OMAP3_SYNC, 0x48320000, -1);
    stub("l4-per", 0x49000000, 0x100000, ~0u, false);
    stub("iva2", 0x5c000000, 0x2000000, ~0u, false);
    stub("l3", 0x68000000, 0x1000000, ~0u, true);
    stub("sms", 0x6c000000, 0x10000, 0x14, true);
    stub("sdrc", 0x6d000000, 0x10000, 0x14, true);
    stub("scm", 0x48002000, 0x1000, ~0u, true);

    intc = qdev_new(TYPE_OMAP3_INTC);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(intc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(intc), 0, 0x48200000);
    sysbus_connect_irq(SYS_BUS_DEVICE(intc), 0, qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(intc), 1, qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_FIQ));

    prcm = add(TYPE_OMAP3_PRCM, 0x48004000, -1);
    sysbus_mmio_map(SYS_BUS_DEVICE(prcm), 1, 0x48306000);

    for (i = 0; i < ARRAY_SIZE(timers); i++) {
        d = qdev_new(TYPE_OMAP3_TIMER);
        qdev_prop_set_uint32(d, "index", i + 1);
        object_property_set_link(OBJECT(d), "prcm", OBJECT(prcm), &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, timers[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(timers[i].irq));
    }
    for (i = 0; i < ARRAY_SIZE(uarts); i++) {
        d = qdev_new(TYPE_OMAP3_UART);
        if (serial_hd(uarts[i].serial)) {
            qdev_prop_set_chr(d, "chardev", serial_hd(uarts[i].serial));
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, uarts[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(uarts[i].irq));
    }
    for (i = 0; i < ARRAY_SIZE(gpios); i++) {
        gpio[i] = add(TYPE_OMAP3_GPIO, gpios[i].base, gpios[i].irq);
    }

    sdma = add_master(TYPE_OMAP3_SDMA, dma_bus, 0x48056000, 12);
    for (i = 1; i < 4; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(sdma), i, irqn(12 + i));
    }

    for (i = 0; i < ARRAY_SIZE(i2cs); i++) {
        i2c[i] = add(TYPE_OMAP3_I2C, i2cs[i].base, i2cs[i].irq);
    }
    for (i = 0; i < ARRAY_SIZE(spis); i++) {
        d = spi[i] = qdev_new(TYPE_OMAP3_MCSPI);
        /* SPI3: the V850 on chip select 0, the audio DSP on 1 */
        qdev_prop_set_uint32(d, "devices", i == 2 ? 3 : 0);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, spis[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(spis[i].irq));
        for (k = 0; k < spis[i].chans; k++) {
            qdev_connect_gpio_out_named(d, "dma-tx", k, qdev_get_gpio_in(sdma, spis[i].tx[k]));
            qdev_connect_gpio_out_named(d, "dma-rx", k, qdev_get_gpio_in(sdma, spis[i].tx[k] + 1));
        }
    }

    for (i = 0; i < ARRAY_SIZE(mcbsps); i++) {
        g_autofree char *name = g_strdup_printf("mcbsp%d", mcbsps[i].n);
        d = qdev_new(TYPE_OMAP3_MCBSP);
        object_property_add_child(OBJECT(m), name, OBJECT(d));
        qdev_prop_set_uint32(d, "fifo-words", mcbsps[i].fifo);
        if (mcbsps[i].n == 2) {
            mcbsp2 = d;
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, mcbsps[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(mcbsps[i].irq));
        qdev_connect_gpio_out_named(d, "dma-tx", 0, qdev_get_gpio_in(sdma, mcbsps[i].tx));
        qdev_connect_gpio_out_named(d, "dma-rx", 0, qdev_get_gpio_in(sdma, mcbsps[i].rx));
    }

    d = qdev_new(TYPE_CMC_IOC);
    if (qemu_chr_find("ioc")) {
        qdev_prop_set_chr(d, "chardev", qemu_chr_find("ioc"));
    }
    ssi_realize_and_unref(d, (SSIBus *)qdev_get_child_bus(spi[2], "spi"), &error_fatal);
    qdev_connect_gpio_out_named(spi[2], "cs", 0, qdev_get_gpio_in_named(d, SSI_GPIO_CS, 0));
    qdev_connect_gpio_out_named(d, "req", 0, qdev_get_gpio_in(gpio[3], 11));    /* GPIO 107 */
    qdev_connect_gpio_out_named(d, "ack", 0, qdev_get_gpio_in(gpio[5], 3));     /* GPIO 163 */

    /*
     * Audio DSP. Reset is GPIO 92, its request GPIO 41 (audioCtrlSvc). The driver enables MP0 and MP1 as outputs,
     * and the program it loads drives MP0. Serial input 0 has the microphones in two of its slots. Serial input 1 is
     * the slave that takes McBSP2's eight slots, serial input 2 the stereo I2S that the mixer calls TUN. The other slots of input 0 (AUX and others) and inputs 3 and 4
     * (satellite radio) have no source here. Serial output 1 is on the clock of input 1: McBSP2's receiver.
     */
    d = dsp = qdev_new(TYPE_ADAU144X);
    object_property_add_child(OBJECT(m), "dsp", OBJECT(d));
    qdev_prop_set_uint8(d, "cs", 1);
    if (m->audiodev) {
        qdev_prop_set_string(d, "audiodev", m->audiodev);
    }
    ssi_realize_and_unref(d, (SSIBus *)qdev_get_child_bus(spi[2], "spi"), &error_fatal);
    qdev_connect_gpio_out_named(spi[2], "cs", 1, qdev_get_gpio_in_named(d, SSI_GPIO_CS, 0));
    qdev_connect_gpio_out(gpio[2], 28, qdev_get_gpio_in_named(d, "reset", 0));
    qdev_connect_gpio_out_named(d, "mp", 0, qdev_get_gpio_in(gpio[1], 9));      /* GPIO 41 */
    adau144x_set_source(d, 1, omap3_mcbsp_pull, mcbsp2, true);
    adau144x_set_sink(d, omap3_mcbsp_push, mcbsp2);
    d = qdev_new(TYPE_CMC_MIC);
    object_property_add_child(OBJECT(m), "mic", OBJECT(d));
    if (m->audiodev) {
        qdev_prop_set_string(d, "audiodev", m->audiodev);
    }
    qdev_realize_and_unref(d, NULL, &error_fatal);
    adau144x_set_source(dsp, 0, cmc_mic_slots, d, false);

    for (i = 0; i < ARRAY_SIZE(mmcs); i++) {
        mmc[i] = qdev_new(TYPE_OMAP3_HSMMC);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(mmc[i]), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(mmc[i]), 0, mmcs[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(mmc[i]), 0, irqn(mmcs[i].irq));
        qdev_connect_gpio_out_named(mmc[i], "dma-tx", 0, qdev_get_gpio_in(sdma, mmcs[i].tx));
        qdev_connect_gpio_out_named(mmc[i], "dma-rx", 0, qdev_get_gpio_in(sdma, mmcs[i].rx));
    }
    di = drive_get(IF_SD, 0, 0);
    if (di) {
        d = qdev_new(TYPE_EMMC);
        qdev_prop_set_drive_err(d, "drive", blk_by_legacy_dinfo(di), &error_fatal);
        qdev_realize_and_unref(d, qdev_get_child_bus(mmc[1], "sd-bus"), &error_fatal);
    }
    di = drive_get(IF_SD, 0, 1);
    if (di) {
        d = qdev_new(TYPE_SD_CARD);
        qdev_prop_set_drive_err(d, "drive", blk_by_legacy_dinfo(di), &error_fatal);
        qdev_realize_and_unref(d, qdev_get_child_bus(mmc[0], "sd-bus"), &error_fatal);
    }

    gpmc = qdev_new(TYPE_OMAP3_GPMC);
    di = drive_get(IF_MTD, 0, 0);
    if (di) {
        qdev_prop_set_drive_err(gpmc, "drive", blk_by_legacy_dinfo(di), &error_fatal);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gpmc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(gpmc), 0, 0x6e000000);
    sysbus_connect_irq(SYS_BUS_DEVICE(gpmc), 0, irqn(20));
    qdev_connect_gpio_out_named(gpmc, "dma", 0, qdev_get_gpio_in(sdma, 4));

    /* Tuners on I2C1. dev-tuner is told which to expect by main.lua, from the product id in the FRAM. All
     * share the reset line, GPIO 91. The HD Radio processor of a US unit (0x17) only with hd-chip=on, see below. */
    for (i = 0; i < 3; i++) {
        static const struct { uint8_t addr, us, eu; } chips[] = {
            { 0x62, 61, 66 }, { 0x60, 0, 66 }, { 0x63, 69, 69 },
        };
        uint8_t part = tuners_eu ? chips[i].eu : chips[i].us;
        if (part) {
            d = DEVICE(i2c_slave_new(TYPE_SI476X, chips[i].addr));
            qdev_prop_set_uint8(d, "part", part);
            i2c_slave_realize_and_unref(I2C_SLAVE(d), I2C_BUS(qdev_get_child_bus(i2c[0], "i2c")),
                                        &error_fatal);
            tuner_reset[n_tuners++] = qdev_get_gpio_in_named(d, "reset", 0);
            if (chips[i].addr == 0x62) {
                adau144x_set_source(dsp, 2, si476x_i2s, d, false);
            }
        }
    }
    qdev_connect_gpio_out(gpio[2], 27, qemu_allocate_irq(tuners_reset, NULL, 0));

    /* FRAM on I2C2 */
    d = DEVICE(i2c_slave_new("at24c-eeprom", 0x50));
    qdev_prop_set_uint32(d, "rom-size", 8 * KiB);
    qdev_prop_set_uint8(d, "address-size", 2);
    di = drive_get(IF_MTD, 0, 1);
    if (di) {
        blk = blk_by_legacy_dinfo(di);
        qdev_prop_set_drive_err(d, "drive", blk, &error_fatal);
    }
    i2c_slave_realize_and_unref(I2C_SLAVE(d), I2C_BUS(qdev_get_child_bus(i2c[1], "i2c")),
                                &error_fatal);

    /* The authentication chip: none, or one for tests with the user's own files */
    if (test_chip) {
        g_autofree char *key = g_strconcat(test_chip, "/test.key", NULL), *pem = g_strconcat(test_chip, "/test.pem", NULL);

        d = DEVICE(i2c_slave_new(TYPE_CMC_AUTH_CHIP, 0x10));
        qdev_prop_set_string(d, "key", key);
        qdev_prop_set_string(d, "certificate", pem);
        i2c_slave_realize_and_unref(I2C_SLAVE(d), I2C_BUS(qdev_get_child_bus(i2c[1], "i2c")), &error_fatal);
    }

    /* HD Radio processor of a US unit, for the step HD_FIRMWARE of an update (omap3_io.c). Off by default: dev-tuner
     * asks for it now and then, and what it makes of the answer was not tried */
    if (hd_chip) {
        i2c_slave_create_simple(I2C_BUS(qdev_get_child_bus(i2c[0], "i2c")), TYPE_CMC_HD_CHIP, 0x17);
    }

    /* power management chip: the IPL writes and reads back core voltage settings */
    i2c_slave_create_simple(I2C_BUS(qdev_get_child_bus(i2c[2], "i2c")), TYPE_CMC_I2C_REGS, 0x48);

    add_master(TYPE_OMAP3_SGX, ram_bus, 0x50000000, 21);
    d = qdev_new(TYPE_OMAP3_DSS);
    object_property_set_link(OBJECT(d), "memory", OBJECT(ram_bus), &error_fatal);
    object_property_set_link(OBJECT(d), "prcm", OBJECT(prcm), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, 0x48050000);
    sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(25));
    /* the OTG controller, bus otg.0. Before the EHCI: QEMU gives a device without bus= to the last bus, ehci.0 */
    d = qdev_new(TYPE_OMAP3_MUSB);
    DEVICE(d)->id = g_strdup("otg");
    object_property_add_child(OBJECT(m), "otg", OBJECT(d));
    object_property_set_link(OBJECT(d), "memory", OBJECT(usb_bus), &error_fatal);
    qdev_prop_set_string(d, "id-pin", otg_id ?: "low");
    if (qemu_chr_find("otg")) {
        qdev_prop_set_chr(d, "chardev", qemu_chr_find("otg"));
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, 0x480ab000);
    sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(92));
    sysbus_connect_irq(SYS_BUS_DEVICE(d), 1, irqn(93));
    d = qdev_new(TYPE_EXYNOS4210_EHCI);         /* same register layout as OMAP3 */
    usb_as = g_new(AddressSpace, 1);
    address_space_init(usb_as, usb_bus, "omap3-ehci");
    SYS_BUS_EHCI(d)->ehci.as = usb_as;
    /* three ports, which one OHCI has until the driver takes them: HCSPARAMS 0x1313, TRM table 22-214 */
    SYS_BUS_EHCI(d)->ehci.portnr = SYS_BUS_EHCI(d)->ehci.caps[4] = 3;
    SYS_BUS_EHCI(d)->ehci.companion_enable = true;
    DEVICE(d)->id = g_strdup("ehci");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    SYS_BUS_EHCI(d)->ehci.caps[4] |= 1 << 4;
    sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, 0x48064800);
    sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(77));
    d = qdev_new(TYPE_SYSBUS_OHCI);
    qdev_prop_set_string(d, "masterbus", "ehci.0");
    qdev_prop_set_uint32(d, "num-ports", 3);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    SYSBUS_OHCI(d)->ohci.as = usb_as;
    sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, 0x48064400);
    sysbus_connect_irq(SYS_BUS_DEVICE(d), 0, irqn(76));
    d = add(TYPE_OMAP3_USB, 0x48064000, -1);
    sysbus_mmio_map(SYS_BUS_DEVICE(d), 1, 0x48062000);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(d), 2, 0x480648a0, 1);

    if (m->firmware) {
        g_autofree char *buf = NULL;
        gsize len;
        g_autofree char *fn = qemu_find_file(QEMU_FILE_TYPE_BIOS, m->firmware);
        if (!fn || !g_file_get_contents(fn, &buf, &len, NULL) || len < 16 || len > 64 * KiB) {
            error_report("cannot load IPL %s", m->firmware);
            exit(1);
        }
        /* TI header: size, load address */
        rom[0x6c / 4] = ldl_le_p(buf + 4);
        rom_add_blob_fixed("ipl", buf + 8, len - 8, rom[0x6c / 4]);
    } else if (m->kernel_filename) {
        g_autofree char *buf = NULL;
        gsize len;
        uint32_t stored;
        if (!g_file_get_contents(m->kernel_filename, &buf, &len, NULL) || len < 0x108 ||
            ldl_le_p(buf + 8) != 0x00ff7eeb) {
            error_report("%s is not a QNX startup image", m->kernel_filename);
            exit(1);
        }
        stored = 8 + ldl_le_p(buf + 8 + 0x24);
        rom_add_blob_fixed("ifs", buf, MIN(stored, len), IFS_LOAD);
    } else {
        error_report("cmc: give -bios <NAND IPL> or -kernel <ifs-cmc.bin>");
        exit(1);
    }
    rom_add_blob_fixed("bootrom", rom, sizeof(rom), ROM_BASE);
}

static char *get_tuners(Object *obj, Error **errp)
{
    return g_strdup(tuners_eu ? "eu" : "us");
}

static void set_tuners(Object *obj, const char *v, Error **errp)
{
    if (strcmp(v, "us") && strcmp(v, "eu")) {
        error_setg(errp, "tuners: us or eu, not %s", v);
        return;
    }
    tuners_eu = !strcmp(v, "eu");
}

/* The level at the ID pin of the OTG port: not known of the real board. At run time: qom-set /machine/otg id-pin */
static char *get_otg_id(Object *obj, Error **errp)
{
    return g_strdup(otg_id ?: "low");
}

static void set_otg_id(Object *obj, const char *v, Error **errp)
{
    if (strcmp(v, "low") && strcmp(v, "high") && strcmp(v, "open")) {
        error_setg(errp, "otg-id: low, high or open, not %s", v);
        return;
    }
    g_free(otg_id);
    otg_id = g_strdup(v);
}

static char *get_test_chip(Object *obj, Error **errp) { return g_strdup(test_chip); }

static void set_test_chip(Object *obj, const char *v, Error **errp)
{
    g_free(test_chip);
    test_chip = *v ? g_strdup(v) : NULL;
}

static bool get_hd_chip(Object *obj, Error **errp) { return hd_chip; }
static void set_hd_chip(Object *obj, bool v, Error **errp) { hd_chip = v; }

static void cmc_machine_init(MachineClass *mc)
{
    static const char * const cpus[] = { ARM_CPU_TYPE_NAME("cortex-a8"), NULL };
    mc->desc = "Harman CMC, Uconnect VP4 (OMAP3730)";
    mc->init = cmc_init;
    mc->reset = cmc_reset;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a8");
    mc->valid_cpu_types = cpus;
    mc->default_ram_size = 512 * MiB;
    mc->default_ram_id = "cmc.ram";
    mc->block_default_type = IF_SD;
    mc->max_cpus = 1;
    mc->minimum_page_bits = 12;     /* else QEMU takes 1 KiB, and every page of the guest for a large one */
    machine_add_audiodev_property(mc);
    object_class_property_add_str(OBJECT_CLASS(mc), "tuners", get_tuners, set_tuners);
    object_class_property_add_str(OBJECT_CLASS(mc), "otg-id", get_otg_id, set_otg_id);
    object_class_property_add_str(OBJECT_CLASS(mc), "test-chip", get_test_chip, set_test_chip);
    object_class_property_add_bool(OBJECT_CLASS(mc), "hd-chip", get_hd_chip, set_hd_chip);
}

DEFINE_MACHINE("harman-cmc", cmc_machine_init)
