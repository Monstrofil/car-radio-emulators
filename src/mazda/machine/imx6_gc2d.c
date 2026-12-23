/*
 * 2D engine of the Vivante GC320.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "imx6_gc.h"

void gc2d_draw(Imx6GcState *s, const uint32_t *rects, unsigned nrects,
               const uint32_t *data, unsigned ndata)
{
    qemu_log_mask(LOG_UNIMP, "gc2d: draw, %u rectangles, %u data words\n",
                  nrects, ndata);
}

void gc2d_state_written(Imx6GcState *s, unsigned state)
{
}
