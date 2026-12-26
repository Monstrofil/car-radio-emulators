/*
 * TI DRA74x (Jacinto 6): what every board with this chip shares. A board file
 * (vp4r.c, subaru_gen3.c) fills in Dra7SocConfig, calls dra7_soc_init() and
 * then attaches its own parts to the buses and pins in Dra7Soc.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_SOC_H
#define HW_ARM_DRA7_SOC_H

#include "hw/boards.h"
#include "hw/cpu/a15mpcore.h"
#include "hw/sd/sd.h"
#include "chardev/char.h"
#include "qom/object.h"
#include "vp4r_usb.h"

#define DRA7_CPUS           2
#define DRA7_BOOTROM_BASE   0x40000000
#define DRA7_OCMC_BASE      0x40300000
#define DRA7_OCMC_SIZE      (2560 * KiB)
#define DRA7_RAM_BASE       0x80000000

/* Positions in the arrays below */
enum { DRA7_UART3, DRA7_UART1, DRA7_UART2, DRA7_UART4, DRA7_UART5, DRA7_UART6,
       DRA7_UART8, DRA7_UARTS };
enum { DRA7_I2C1, DRA7_I2C2, DRA7_I2C3, DRA7_I2C4, DRA7_I2C5, DRA7_I2CS };
enum { DRA7_MMC2, DRA7_MMC1, DRA7_MMC3, DRA7_MMC4, DRA7_MMCS };
#define DRA7_GPIOS          8           /* index 0 is GPIO1 */

typedef struct Dra7SocConfig {
    uint32_t boot_entry;        /* where the boot ROM sends CPU0 */
    uint32_t boot_argument;     /* and what it leaves in r0 */
    bool secure_bridge;         /* smc #1 reaches the vp4r.secure device */
    Chardev *uart[DRA7_UARTS];
    uint32_t straps[DRA7_GPIOS]; /* levels of input pins nobody drives */
    /*
     * IPU2 with its two Cortex-M4 cores, and what it shares with the MPU: the
     * interrupt crossbar, mailboxes 5 to 8, timers 5 to 8 and 12 to 16, DSP1's
     * memories (the DSP itself has no model), and the video accelerator IVA-HD,
     * which IPU2 drives. The machine needs
     * dra7_soc_machine_init_ipu2() too.
     */
    bool ipu2;
} Dra7SocConfig;

typedef struct Dra7Soc {
    /*
     * What the Cortex-A15 see: the chip's interconnect, which is QEMU's system
     * memory, and over it what belongs to them alone (interrupt controller, boot
     * ROM). Every DMA master and IPU2 see the interconnect only.
     */
    MemoryRegion mpu_memory, interconnect;
    AddressSpace mpu_space;
    A15MPPrivState mpcore;
    DeviceState *gic;           /* shared interrupts are its GPIO inputs */
    DeviceState *regs;          /* TYPE_DRA7_REGFILE */
    DeviceState *xbar, *ipu2;   /* only with Dra7SocConfig.ipu2 */
    DeviceState *gpio[DRA7_GPIOS], *i2c[DRA7_I2CS], *mmc[DRA7_MMCS];
    DeviceState *usb[VP4R_USB_HOSTS];
} Dra7Soc;

/* CPUs, memories, interrupt controller and every peripheral with a model */
void dra7_soc_init(Dra7Soc *soc, MachineState *machine,
                   const Dra7SocConfig *config);
/*
 * For machines that choose the program at reset, after the devices were reset:
 * new values of boot_entry and boot_argument. Entry 0 leaves CPU0 in the ROM.
 */
void dra7_soc_set_boot(Dra7Soc *soc, uint32_t entry, uint32_t argument);
/*
 * TILER, display controller and GPU. gpu_power_management: the firmware's PVR
 * driver was built with SUPPORT_ACTIVE_POWER_MANAGEMENT and wants to see the
 * same option in the microkernel's.
 */
void dra7_soc_create_display(Dra7Soc *soc, bool gpu_power_management);
/* A sysbus device at "base" with its first interrupt connected */
DeviceState *dra7_soc_create(const char *type, hwaddr base, qemu_irq irq);
/* Common part of a board's MachineClass */
void dra7_soc_machine_class_init(MachineClass *mc);
/* In the instance_init of a machine that sets Dra7SocConfig.ipu2 */
void dra7_soc_machine_init_ipu2(MachineState *machine);

#endif
