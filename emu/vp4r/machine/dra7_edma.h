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

/*
 * A peripheral's DMA request, to a channel. The transfer is done on return,
 * unless software has not enabled the channel (it comes when that happens) or
 * the controller is busy.
 */
void dra7_edma_event(DeviceState *edma, unsigned channel);
/* The same from input @source of the DMA crossbar, to the channels it chooses */
void dra7_edma_request(DeviceState *edma, unsigned source);
/*
 * True while the CPU has not finished with the completion interrupt of this
 * source's last block: it is pending still, or masked. *ends: the next event
 * completes another one.
 */
bool dra7_edma_unserved(DeviceState *edma, unsigned source, bool *ends);
bool dra7_edma_busy(DeviceState *edma);

#endif
