/*
 * EDMA3 channel controller of the DRA74x.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_EDMA_H
#define HW_ARM_DRA7_EDMA_H

#include "hw/qdev-core.h"

#define TYPE_DRA7_EDMA  "dra7-edma"
#define DRA7_EDMA_BASE  0x43300000

/* @irq is the GIC input of the region completion interrupt. */
DeviceState *dra7_edma_create(qemu_irq irq);

/* A peripheral's DMA request; the transfer is done on return. */
void dra7_edma_event(DeviceState *edma, unsigned channel);

#endif
