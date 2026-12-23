/*
 * Raw NAND flash chip with an 8-bit ONFI interface.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MAZDA_NAND_ONFI_H
#define MAZDA_NAND_ONFI_H

#include "hw/qdev-core.h"
#include "qom/object.h"

#define TYPE_NAND_ONFI "nand-onfi"
OBJECT_DECLARE_SIMPLE_TYPE(NandOnfiState, NAND_ONFI)

void nand_onfi_command(NandOnfiState *s, uint8_t cmd);
void nand_onfi_address(NandOnfiState *s, uint8_t addr);
void nand_onfi_write(NandOnfiState *s, const uint8_t *buf, uint32_t len);
void nand_onfi_read(NandOnfiState *s, uint8_t *buf, uint32_t len);
uint32_t nand_onfi_row(NandOnfiState *s);

#endif
