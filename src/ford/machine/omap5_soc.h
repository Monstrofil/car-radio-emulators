/*
 * The part of a TI OMAP5432 machine that does not depend on the board: CPUs,
 * interrupt controller, stand-in for the boot ROM, SRAM, registers, serial
 * ports, GPIO, timers, I2C, DMA and card controllers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_SYNC3_OMAP5_SOC_H
#define HW_ARM_SYNC3_OMAP5_SOC_H

#include "qemu/units.h"
#include "hw/boards.h"
#include "hw/cpu/a15mpcore.h"
#include "omap5.h"

#define OMAP5_CPUS         2
#define OMAP5_UARTS        6
#define OMAP5_GPIOS        8
#define OMAP5_TIMERS       11
#define OMAP5_I2CS         5
#define OMAP5_MMCS         5
#define OMAP5_EMMC         1            /* where the eMMC is on all boards */

#define OMAP5_SRAM_BASE    0x40300000
#define OMAP5_SRAM_SIZE    (128 * KiB)
#define OMAP5_VIEWS_BASE   0x60000000   /* DMM */
#define OMAP5_RAM_BASE     0x80000000

/* ROM boot parameters, "boot device" (U-Boot: arch-omap5/spl.h) */
#define OMAP5_BOOT_XIP     1
#define OMAP5_BOOT_MMC2    6            /* user area of the eMMC */

/* What a board has to say before the SoC is made */
typedef struct Omap5SocConfig {
    bool hypervisor;                    /* the CPUs have their mode for it */
    /* index as below; the board's NULL is a port without anything */
    Chardev *serial[OMAP5_UARTS];
    uint32_t straps[OMAP5_GPIOS];       /* levels that the board gives */
    void (*reboot)(uint32_t cause);     /* the guest asks for a reset */
} Omap5SocConfig;

typedef struct Omap5Soc {
    A15MPPrivState mpcore;
    MemoryRegion bootrom, sram;
    MemoryRegion *dma;                  /* what DMA masters see */
    DeviceState *regs, *sdma, *dmm;
    DeviceState *uart[OMAP5_UARTS];     /* UART3, 1, 2, 4, 5, 6 */
    DeviceState *gpio[OMAP5_GPIOS];     /* GPIO1 first, and so on */
    DeviceState *timer[OMAP5_TIMERS];
    DeviceState *i2c[OMAP5_I2CS];
    DeviceState *mmc[OMAP5_MMCS];
} Omap5Soc;

/* Common values of a machine class with this SoC. */
void omap5_soc_machine_class(MachineClass *mc);
void omap5_soc_init(Omap5Soc *s, MachineState *machine,
                    const Omap5SocConfig *config);
/* An interrupt line of the interrupt controller, numbered as in the TRM */
qemu_irq omap5_soc_irq(Omap5Soc *s, int spi);
/* A device with one register block and at most one interrupt line */
DeviceState *omap5_create(const char *type, hwaddr base, qemu_irq irq);
DeviceState *omap5_soc_i2c_slave(Omap5Soc *s, int controller, const char *type,
                                 uint8_t address);
/* Put a card made for "drive" into a controller. */
void omap5_soc_insert_emmc(Omap5Soc *s, BlockBackend *drive);
/* Reset everything but the board's own devices without a bus. */
void omap5_soc_reset(Omap5Soc *s, ResetType type, uint32_t cause);
/* What the boot ROM hands to the first loader, and where that begins */
void omap5_soc_set_boot(Omap5Soc *s, uint8_t device, uint32_t cause,
                        uint32_t entry);

#endif
