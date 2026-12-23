/*
 * The J6 side of the RH850 IPC link: McSPI1 in slave mode, fed by EDMA3.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_VP4R_RH850_SPI_H
#define HW_ARM_VP4R_RH850_SPI_H

#include "chardev/char.h"
#include "hw/sysbus.h"

#define TYPE_DRA7_EDMA        "dra7-edma"
#define TYPE_DRA7_MCSPI_SLAVE "dra7-mcspi-slave"

#define DRA7_EDMA_BASE        0x43300000
#define DRA7_MCSPI1_BASE      0x48098000

/*
 * Create the EDMA channel controller and McSPI1. The SPI master (the virtual
 * RH850) is on the other end of @master; @edma_irq is the GIC input of the
 * EDMA region completion interrupt.
 */
void vp4r_rh850_spi_create(Chardev *master, qemu_irq edma_irq);

#endif
