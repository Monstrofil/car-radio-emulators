/*
 * Binary BCH encoder for the i.MX6 BCH unit.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MAZDA_BCH_ECC_H
#define MAZDA_BCH_ECC_H

typedef struct BchCode BchCode;

/* The code over GF(2^m) that corrects t errors; kept for the process */
const BchCode *bch_code(unsigned m, unsigned t);
unsigned bch_parity_bits(const BchCode *c);

/* Parity of a message; the first bit on the flash is bit 0 of byte 0 */
void bch_encode(const BchCode *c, const uint8_t *msg, size_t len,
                uint8_t *parity);

#endif
