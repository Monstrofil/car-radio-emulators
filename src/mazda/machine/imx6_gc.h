/* Vivante GPU cores of the i.MX6 Quad: GC2000, GC320, GC355 */
#ifndef HW_ARM_MAZDA_IMX6_GC_H
#define HW_ARM_MAZDA_IMX6_GC_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_IMX6_GC "imx6-gc"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6GcState, IMX6_GC)

struct Imx6GcState {
    SysBusDevice parent_obj;

    uint32_t model;             /* 0x2000, 0x320 or 0x355 */
    const struct GcIdentity *id;
    MemoryRegion io;
    qemu_irq irq;
    QEMUTimer *fe_timer;

    uint32_t hi[0x800 / 4];     /* host interface registers */
    uint32_t state[0x10000];    /* states, by word number */
    uint32_t pending;           /* events not yet acknowledged */
    bool running;               /* the front end executes commands */
    uint32_t fe_addr;           /* GPU address of the next command */
    uint32_t wait_addr;         /* the last WAIT, and how often in a row */
    uint32_t wait_count;
    uint32_t call_return;
};

/* Translate and access memory as the GPU does; false: address not mapped */
bool gc_read(Imx6GcState *s, uint32_t addr, void *buf, uint32_t len);
bool gc_write(Imx6GcState *s, uint32_t addr, const void *buf, uint32_t len);

/* The 2D engine of the GC320 (imx6_gc2d.c). rects: x,y pairs, 2 words each */
void gc2d_draw(Imx6GcState *s, const uint32_t *rects, unsigned nrects,
               const uint32_t *data, unsigned ndata);
void gc2d_write_state(Imx6GcState *s, unsigned state, uint32_t value);

#endif
