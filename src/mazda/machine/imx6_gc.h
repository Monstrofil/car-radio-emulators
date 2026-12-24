/* Vivante GPU cores of the i.MX6 Quad: GC2000, GC320, GC355 */
#ifndef HW_ARM_MAZDA_IMX6_GC_H
#define HW_ARM_MAZDA_IMX6_GC_H

#include "hw/sysbus.h"
#include "qemu/thread.h"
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
    struct Coroutine *co;       /* the front end, while it has work to do */
    int64_t budget;             /* work left in this turn, see gc_spend() */
    bool abort;                 /* the work is to be given up */

    bool threaded;              /* the front end has a thread of its own */
    QemuThread thread;
    QemuMutex lock;             /* for "turns" */
    QemuCond cond;
    unsigned turns;             /* to be run by the thread, or running */
    bool at_work;               /* it found more than an idle queue */
    bool hold, held;            /* the VM is stopped; the thread waits */
    QEMUBH *irq_bh;

    uint32_t hi[0x800 / 4];     /* host interface registers */
    uint32_t state[0x10000];    /* states, by word number */
    uint32_t *known;            /* their bits that this model knows */
    uint32_t *told;             /* the other bits that were logged */
    uint32_t *initial;          /* states after a reset */
    unsigned told_lines;
    bool told_mmu;
    GHashTable *seen;           /* what gc_missing() has said */
    uint32_t pending;           /* events not yet acknowledged */
    bool running;               /* the front end executes commands */
    bool vg;                    /* they have the format of the GC355 */
    uint32_t fe_addr;           /* GPU address of the next command */
    uint32_t wait_addr;         /* the last WAIT, and how often in a row */
    uint32_t wait_count;
    uint32_t call_return;
    struct GcPage {
        uint32_t page;
        uint8_t *host;          /* from address_space_map() */
    } page[2][64];              /* used by gc_host(): for reading, writing */
};

/* Translate and access memory as the GPU does; false: address not mapped */
bool gc_read(Imx6GcState *s, uint32_t addr, void *buf, uint32_t len);
bool gc_write(Imx6GcState *s, uint32_t addr, const void *buf, uint32_t len);

/*
 * The same without a copy: len bytes in one 4 KiB page of RAM, or NULL. The
 * pointer is good until the next gc_spend().
 */
uint8_t *gc_host(Imx6GcState *s, uint32_t addr, unsigned len, bool write);

/*
 * To be called before a piece of work, with its rough size: about 2 to 4 ns of
 * the host each. When the budget of a turn is used up, QEMU's main loop runs
 * before this returns, so the guest may have changed memory. (With a thread of
 * its own for the core, it may do so at any time.) False: the core was reset or
 * stopped, return at once.
 */
bool gc_spend(Imx6GcState *s, unsigned work);

/* The same for small pieces, without a break: the next gc_spend() makes it */
static inline void gc_charge(Imx6GcState *s, unsigned work)
{
    s->budget -= work;
}

/*
 * What an engine does with its states: bits that it carries out, reports when
 * a draw needs them, or that make no difference for the picture. A state with
 * any other bit set is logged once. So a log without such lines says that
 * nothing was asked for that the engine silently ignored. By byte address; the
 * list ends with a count of 0. RESET is the value after a reset where that is
 * not 0 (rnndb); to write it again needs no line in the log.
 */
typedef struct GcKnown {
    uint32_t address, count, bits, reset;
} GcKnown;

extern const GcKnown gc2d_known[], gc3d_known[];

/* Log once what an engine cannot do; false, to be returned by the caller */
bool G_GNUC_PRINTF(2, 3) gc_missing(Imx6GcState *s, const char *fmt, ...);

/* The 2D engine of the GC320 (imx6_gc2d.c). rects: x,y pairs, 2 words each */
void gc2d_draw(Imx6GcState *s, const uint32_t *rects, unsigned nrects,
               const uint32_t *data, unsigned ndata);
void gc2d_write_state(Imx6GcState *s, unsigned state, uint32_t value);

/* The 3D engine of the GC2000 (imx6_gc3d.c) */
void gc3d_draw(Imx6GcState *s, bool indexed, unsigned type, uint32_t start,
               uint32_t prims, uint32_t base);
void gc3d_write_state(Imx6GcState *s, unsigned state, uint32_t value);

#endif
