/*
 * BMW NBT EVO head unit, main board: TI OMAP5432 ES2.0, 2 CPUs, 2 to 4 GiB RAM,
 * eMMC, and a companion chip with the boot flash behind it.
 *
 * The machine stands in for the boot ROM only. The CPU starts in the serial NOR
 * flash, which the companion chip shows on the memory bus; from there on all
 * code is unmodified firmware.
 *
 * The V850 vehicle controller is a program at the other end of a character
 * device (-machine v850=ID, see nbtevo_v850.c); without one it is silent.
 *
 * Not here: the second processor (TI Jacinto), GPU, display, and what hangs on
 * the companion chip besides the flash and the request line to the V850.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "hw/boards.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/runstate.h"
#include "system/system.h"
#include "nbtevo.h"

#define TYPE_NBTEVO_MACHINE MACHINE_TYPE_NAME("nbtevo")
OBJECT_DECLARE_SIMPLE_TYPE(NbtevoMachineState, NBTEVO_MACHINE)

struct NbtevoMachineState {
    MachineState parent_obj;
    Omap5Soc soc;
    uint32_t reset_cause;               /* 0: not the guest's wish */
    char *v850;                         /* ID of a chardev */
};

#define NBTEVO_GPMC_CS0   0x08000000
#define NBTEVO_C2C        0x5c000000    /* the SoC's end of the link */
#define NBTEVO_C2C_FAR    0x5d000000    /* the other chip's */
#define NBTEVO_C2C_WINDOW 0x5e000000
#define NBTEVO_MCSPI2     0x4809a000
#define NBTEVO_MCSPI2_SPI 66            /* omap5-l4.dtsi */
#define NBTEVO_MCSPI2_TX  (NBTEVO_MCSPI2 + 0x138)
#define NBTEVO_MCSPI2_RX  (NBTEVO_MCSPI2 + 0x13c)
/* The sDMA's request lines tx0 and rx0 of McSPI2, as numbered in omap5-l4.dtsi */
#define NBTEVO_MCSPI2_DMA_TX 43
#define NBTEVO_MCSPI2_DMA_RX 44
/* Lines to the V850 on GPIO8, from the stock /etc/io-ipc-o5.cfg */
#define NBTEVO_TXDONE_PIN 4
#define NBTEVO_SACK_PIN   6

/*
 * Board number, read by the loader from pins 4, 1 and 3 of GPIO4 (bits 0, 1 and
 * 3) and pin 2 of GPIO8 (bit 2). 8 is "D1/4026" in its table: the last board
 * with the ASIC and not the FPGA.
 */
#define NBTEVO_GPIO4_D1   (1u << 3)
/* RAM size: pin 10 of GPIO8 is bit 0, pin 30 of GPIO6 bit 1; 2, 3 or 4 GiB */
#define NBTEVO_RAM_2GIB   0

static void nbtevo_reboot(uint32_t cause)
{
    NBTEVO_MACHINE(current_machine)->reset_cause = cause;
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

static void nbtevo_machine_reset(MachineState *machine, ResetType type)
{
    NbtevoMachineState *s = NBTEVO_MACHINE(machine);
    uint32_t cause = s->reset_cause ? s->reset_cause : OMAP5_RESET_COLD;

    omap5_soc_reset(&s->soc, type, cause);
    s->reset_cause = 0;
    omap5_soc_set_boot(&s->soc, OMAP5_BOOT_XIP, cause, NBTEVO_GPMC_CS0);
}

static BlockBackend *nbtevo_drive(BlockInterfaceType type, const char *what,
                                  const char *option)
{
    DriveInfo *drive = drive_get(type, 0, 0);

    if (!drive) {
        error_report("nbtevo: pass the %s image with "
                     "-drive if=%s,format=raw,file=FILE", what, option);
        exit(1);
    }
    return blk_by_legacy_dinfo(drive);
}

static DeviceState *nbtevo_create_companion(void)
{
    DeviceState *link = omap5_create(TYPE_OMAP5_C2C, NBTEVO_C2C, NULL);
    DeviceState *hub = qdev_new(TYPE_NBTEVO_IOHUB);

    sysbus_mmio_map(SYS_BUS_DEVICE(link), 1, NBTEVO_C2C_FAR);
    qdev_prop_set_drive_err(hub, "drive",
                            nbtevo_drive(IF_MTD, "boot flash", "mtd"),
                            &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(hub), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(hub), 0, NBTEVO_GPMC_CS0);
    sysbus_mmio_map(SYS_BUS_DEVICE(hub), 1, NBTEVO_C2C_WINDOW);
    qdev_connect_gpio_out_named(link, "link", 0,
                                qdev_get_gpio_in_named(hub, "link", 0));
    return hub;
}

static void nbtevo_create_v850(NbtevoMachineState *s, DeviceState *hub)
{
    Omap5Soc *soc = &s->soc;
    DeviceState *mcspi = omap5_create(TYPE_OMAP5_MCSPI, NBTEVO_MCSPI2,
                                      omap5_soc_irq(soc, NBTEVO_MCSPI2_SPI));
    DeviceState *gpio8 = soc->gpio[7], *v850;
    Chardev *program = NULL;

    omap5_sdma_add_port(soc->sdma, get_system_memory(), NBTEVO_MCSPI2_TX);
    omap5_sdma_add_port(soc->sdma, get_system_memory(), NBTEVO_MCSPI2_RX);
    qdev_connect_gpio_out_named(mcspi, "dma-tx", 0,
        qdev_get_gpio_in(soc->sdma, NBTEVO_MCSPI2_DMA_TX));
    qdev_connect_gpio_out_named(mcspi, "dma-rx", 0,
        qdev_get_gpio_in(soc->sdma, NBTEVO_MCSPI2_DMA_RX));
    if (s->v850) {
        program = qemu_chr_find(s->v850);
        if (!program) {
            error_report("nbtevo: there is no chardev with the ID '%s'", s->v850);
            exit(1);
        }
    }
    v850 = nbtevo_v850_create(program, mcspi);
    qdev_connect_gpio_out_named(hub, "request", 0,
                                qdev_get_gpio_in_named(v850, "request", 0));
    qdev_connect_gpio_out(gpio8, NBTEVO_TXDONE_PIN,
                          qdev_get_gpio_in_named(v850, "txdone", 0));
    qdev_connect_gpio_out_named(v850, "sack", 0,
                                qdev_get_gpio_in(gpio8, NBTEVO_SACK_PIN));
}

static void nbtevo_init(MachineState *machine)
{
    NbtevoMachineState *s = NBTEVO_MACHINE(machine);
    Omap5Soc *soc = &s->soc;
    Omap5SocConfig config = {
        /* the loader's command line can switch to it */
        .hypervisor = true,
        .straps[3] = NBTEVO_GPIO4_D1,
        .straps[5] = (NBTEVO_RAM_2GIB >> 1 & 1u) << 30,
        .straps[7] = (NBTEVO_RAM_2GIB & 1u) << 10,
        .reboot = nbtevo_reboot,
    };

    if (machine->ram_size != 2 * GiB) {
        /* the pins must say the same as the memory is */
        error_report("nbtevo: this machine has 2 GiB of RAM");
        exit(1);
    }
    for (int i = 0; i < OMAP5_UARTS; i++) {
        config.serial[i] = serial_hd(i);
    }
    omap5_soc_init(soc, machine, &config);
    omap5_soc_insert_emmc(soc, nbtevo_drive(IF_SD, "eMMC", "sd"));
    omap5_regs_set_pmic(soc->regs, omap5_soc_i2c_slave(soc, 0, TYPE_PALMAS, 0x48));

    /* ID_CODE once more, in the wake-up domain: the loader reads both */
    omap5_regs_preset(soc->regs, 0x4ae0c204, 0x1b99802f);
    /*
     * CTRL_CORE_STATUS bits 3:0: the SYS_BOOT pins. 0xf is the board that starts
     * from the companion chip's flash; for any other value the loader takes the
     * flash for something else. INFERRED from what the loader does with it.
     */
    omap5_regs_preset(soc->regs, 0x4a002134, 0xf);
    /*
     * The temperature sensors have a result (45 degrees Celsius, as omap5_regs.c
     * gives it). On this revision of the chip the loader reads them without a
     * start of conversion. INFERRED from that.
     */
    for (uint32_t addr = 0x4a00232c; addr <= 0x4a002334; addr += 4) {
        omap5_regs_preset(soc->regs, addr, 746);
    }

    nbtevo_create_v850(s, nbtevo_create_companion());
}

static char *nbtevo_get_v850(Object *obj, Error **errp)
{
    return g_strdup(NBTEVO_MACHINE(obj)->v850);
}

static void nbtevo_set_v850(Object *obj, const char *value, Error **errp)
{
    NbtevoMachineState *s = NBTEVO_MACHINE(obj);

    g_free(s->v850);
    s->v850 = g_strdup(value);
}

static void nbtevo_finalize(Object *obj)
{
    g_free(NBTEVO_MACHINE(obj)->v850);
}

static void nbtevo_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "BMW NBT EVO head unit, main board (TI OMAP5432)";
    mc->init = nbtevo_init;
    mc->reset = nbtevo_machine_reset;
    omap5_soc_machine_class(mc);
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "nbtevo.ram";
    object_class_property_add_str(oc, "v850", nbtevo_get_v850, nbtevo_set_v850);
    object_class_property_set_description(oc, "v850", "chardev of the program "
                                          "that speaks for the V850");
}

static const TypeInfo nbtevo_machine = {
    .name = TYPE_NBTEVO_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(NbtevoMachineState),
    .instance_finalize = nbtevo_finalize,
    .class_init = nbtevo_class_init,
};

static void nbtevo_machine_register(void)
{
    type_register_static(&nbtevo_machine);
}

type_init(nbtevo_machine_register)
