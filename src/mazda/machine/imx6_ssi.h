/*
 * i.MX6 audio ports: AUDMUX and the three SSIs.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MAZDA_IMX6_SSI_H
#define MAZDA_IMX6_SSI_H

#include "qom/object.h"

#define TYPE_IMX6_AUDIO "imx6-audio"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6AudioState, IMX6_AUDIO)

/*
 * One stereo frame for the device at an AUDMUX port (1 to 7), called at the
 * sample rate by the device that is the clock master there. The samples are
 * aligned to bit 31. False: no SSI drives the data line of this port.
 */
bool imx6_audio_frame(Imx6AudioState *s, unsigned port, int32_t sample[2]);

#endif
