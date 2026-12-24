/*
 * McSPI of the DRA74x as SPI master.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_MCSPI_H
#define HW_ARM_DRA7_MCSPI_H

#define TYPE_DRA7_MCSPI "dra7-mcspi"
#define DRA7_MCSPI_CHANNELS 4
/*
 * Child bus "spi"; GPIO outputs: chip selects, active low. For DMA: link "edma"
 * and "first-dma", the EDMA channel of channel 0's transmit request.
 */

#endif
