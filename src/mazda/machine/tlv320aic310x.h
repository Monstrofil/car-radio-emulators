/*
 * TI TLV320AIC310x audio codec.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MAZDA_TLV320AIC310X_H
#define MAZDA_TLV320AIC310X_H

#include "hw/i2c/i2c.h"
#include "imx6_ssi.h"

#define TYPE_TLV320AIC310X "tlv320aic310x"

/* The codec's serial port is at this port of the AUDMUX; mclk() gives the
 * master clock in Hz, 0 while it is off */
void aic310x_connect(I2CSlave *codec, Imx6AudioState *audio, unsigned port,
                     uint32_t (*mclk)(void *opaque), void *opaque);

#endif
