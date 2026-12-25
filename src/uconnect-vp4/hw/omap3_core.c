/*
 * OMAP3730 core blocks: interrupt controller, GP timers, UART, PRCM, GPIO and a
 * store-what-you-write stub for blocks that are not modelled.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/fifo8.h"
#include "qapi/error.h"
#include "chardev/char-fe.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "system/runstate.h"
#include "omap3.h"

const VMStateDescription cmc_no_vmstate = {
    .name = "harman-cmc",
#ifndef CMC_TEST_SNAPSHOT       /* for tests/test_otg.py: the devices that do describe their state are restored */
    .unmigratable = 1,
#endif
    .fields = (const VMStateField[]) { VMSTATE_END_OF_LIST() },
};

/* ------------------------------------------------------------------ INTC */

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Intc, OMAP3_INTC)
struct Omap3Intc {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq, fiq;
    uint32_t level[3], soft[3], mir[3];
    uint32_t ilr[OMAP3_NUM_IRQ];
    uint32_t threshold, sysconfig, idle;
    int cur[2];                 /* IRQ, FIQ: number latched by a read of SIR or PRIORITY, -1 if none */
};

static int intc_best(Omap3Intc *s, bool fiq)
{
    int best = -1, prio = 0x3f;         /* of equal ones the highest number wins */
    uint32_t threshold = MAX(s->threshold, 1);          /* never masks priority 0 */

    for (int w = 0; w < OMAP3_NUM_IRQ / 32; w++) {
        uint32_t pend = (s->level[w] | s->soft[w]) & ~s->mir[w];
        for (; pend; pend &= pend - 1) {
            int n = w * 32 + ctz32(pend);
            int p = (s->ilr[n] >> 2) & 0x3f;
            if ((s->ilr[n] & 1) == fiq && (threshold == 0xff || p < threshold) && p <= prio) {
                prio = p;
                best = n;
            }
        }
    }
    return best;
}

static void intc_update(Omap3Intc *s)
{
    /* After SIR or PRIORITY is read the output stays as it is until NEWIRQAGR or NEWFIQAGR. */
    if (s->cur[0] < 0) {
        qemu_set_irq(s->irq, intc_best(s, false) >= 0);
    }
    if (s->cur[1] < 0) {
        qemu_set_irq(s->fiq, intc_best(s, true) >= 0);
    }
}

static void intc_set(void *opaque, int n, int level)
{
    Omap3Intc *s = opaque;
    uint32_t v = deposit32(s->level[n / 32], n & 31, 1, !!level);
    if (v == s->level[n / 32]) {
        return;
    }
    s->level[n / 32] = v;
    intc_update(s);
}

/*
 * The active interrupt, -1 if there is none. The hardware sorts when an interrupt comes and keeps the result until
 * the new agreement. A handler may read the priority first, write it to THRESHOLD, which would mask this same
 * interrupt, and read the number then (TRM 12.5.3).
 */
static int intc_active(Omap3Intc *s, bool fiq)
{
    if (s->cur[fiq] < 0) {
        s->cur[fiq] = intc_best(s, fiq);
    }
    return s->cur[fiq];
}

static uint64_t intc_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Intc *s = opaque;
    int n;

    if (a >= 0x80 && a < 0xe0) {
        int b = (a - 0x80) / 0x20;
        uint32_t raw = s->level[b] | s->soft[b], fiq = 0;
        switch (a & 0x1c) {
        case 0x00: return raw;
        case 0x04: return s->mir[b];
        case 0x10: return s->soft[b];
        case 0x18:
        case 0x1c:
            for (n = 0; n < 32; n++) {
                fiq |= (s->ilr[b * 32 + n] & 1) << n;
            }
            return raw & ~s->mir[b] & ((a & 4) ? fiq : ~fiq);
        }
        return 0;
    }
    if (a >= 0x100 && a < 0x100 + 4 * OMAP3_NUM_IRQ) {
        return s->ilr[(a - 0x100) / 4];
    }
    switch (a) {
    case 0x00: return 0x40;
    case 0x10: return s->sysconfig;
    case 0x14: return 1;
    case 0x40:
    case 0x44:
        n = intc_active(s, a == 0x44);
        return n >= 0 ? n : 0xffffff80;         /* spurious */
    case 0x50: return s->idle;
    case 0x60:
    case 0x64:
        n = intc_active(s, a == 0x64);
        return n >= 0 ? (s->ilr[n] >> 2) & 0x3f : 0xffffffc0;
    case 0x68: return s->threshold;
    }
    return 0;
}

static void intc_reset(DeviceState *dev)
{
    Omap3Intc *s = OMAP3_INTC(dev);
    memset(s->mir, 0xff, sizeof(s->mir));
    memset(s->soft, 0, sizeof(s->soft));
    memset(s->ilr, 0, sizeof(s->ilr));
    s->threshold = 0xff;
    s->cur[0] = s->cur[1] = -1;
}

static void intc_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Intc *s = opaque;

    if (a >= 0x80 && a < 0xe0) {
        int b = (a - 0x80) / 0x20;
        switch (a & 0x1c) {
        case 0x04: s->mir[b] = v; break;
        case 0x08: s->mir[b] &= ~v; break;
        case 0x0c: s->mir[b] |= v; break;
        case 0x10: s->soft[b] |= v; break;
        case 0x14: s->soft[b] &= ~v; break;
        }
    } else if (a >= 0x100 && a < 0x100 + 4 * OMAP3_NUM_IRQ) {
        s->ilr[(a - 0x100) / 4] = v & 0xfd;
    } else {
        switch (a) {
        case 0x10:
            if (v & 2) {
                intc_reset(DEVICE(s));
            }
            s->sysconfig = v & 1;
            break;
        case 0x48:
            for (int i = 0; i < 2; i++) {
                if (v & (1 << i)) {
                    s->cur[i] = -1;
                }
            }
            break;
        case 0x50: s->idle = v; break;
        case 0x68: s->threshold = v & 0xff; break;
        }
    }
    intc_update(s);
}

static Omap3RegKind intc_kind(hwaddr a)
{
    /* not to be read for a write: SIR and PRIORITY, which latch. Then set and clear registers, new interrupt agreement */
    return (a >= 0x40 && a <= 0x48) || a == 0x60 || a == 0x64 || (a >= 0x80 && a < 0xe0 && (a & 0x1c) >= 0x08) ? OMAP3_REG_ONES : OMAP3_REG_WORD;
}

OMAP3_REG_OPS(intc);

static void intc_init(Object *obj)
{
    Omap3Intc *s = OMAP3_INTC(obj);
    memory_region_init_io(&s->mmio, obj, &intc_ops, s, TYPE_OMAP3_INTC, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->fiq);
    qdev_init_gpio_in(DEVICE(obj), intc_set, OMAP3_NUM_IRQ);
}

static void intc_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), intc_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

/* ------------------------------------------------------------------ PRCM */

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Prcm, OMAP3_PRCM)
struct Omap3Prcm {
    SysBusDevice parent_obj;
    MemoryRegion cm_mr, prm_mr;
    uint32_t cm[0x2000 / 4], prm[0x2000 / 4];
    uint32_t cause;             /* of the next reset, for PRM_RSTST */
};

bool omap3_prcm_software_reset(DeviceState *dev)
{
    return OMAP3_PRCM(dev)->cause;
}

uint32_t omap3_prcm_timer_clk(DeviceState *dev, int t)
{
    Omap3Prcm *s = OMAP3_PRCM(dev);
    bool fast;

    if (t == 1) {
        fast = s->cm[0xc40 / 4] & 1;            /* CM_CLKSEL_WKUP */
    } else if (t >= 10) {
        fast = s->cm[0xa40 / 4] & (1 << (t - 10 + 6)); /* CM_CLKSEL_CORE */
    } else {
        fast = s->cm[0x1040 / 4] & (1 << (t - 2));     /* CM_CLKSEL_PER */
    }
    if (!fast) {
        return OMAP3_32K_CLK;
    }
    /* PRM_CLKSRC_CTRL: the 26 MHz oscillator is divided by 1 or 2 */
    return ((s->prm[0x1270 / 4] >> 6) & 3) == 2 ? OMAP3_SYS_CLK / 2 : OMAP3_SYS_CLK;
}

uint32_t omap3_prcm_dss_clk(DeviceState *dev)
{
    Omap3Prcm *s = OMAP3_PRCM(dev);
    uint32_t pll = s->cm[0xd44 / 4], m4 = s->cm[0xe40 / 4] & 0x3f;      /* CM_CLKSEL2_PLL, CM_CLKSEL_DSS */
    uint32_t in = ((s->prm[0x1270 / 4] >> 6) & 3) == 2 ? OMAP3_SYS_CLK / 2 : OMAP3_SYS_CLK;

    if (s->prm[0x1270 / 4] & (1 << 8)) {        /* DPLL4_CLKINP_DIV: by 6.5 */
        in = in * 2 / 13;
    }
    return m4 ? (uint64_t)in * extract32(pll, 8, 12) / ((pll & 0x7f) + 1) / m4 : 0;
}

static uint64_t cm_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Prcm *s = opaque;
    switch (a) {
    case 0x024:         /* CM_IDLEST_PLL_IVA2 */
    case 0x924:         /* CM_IDLEST_PLL_MPU */
        return (s->cm[(a - 0x20) / 4] & 7) == 7;
    case 0xd20: {       /* CM_IDLEST_CKGEN: core and peripheral DPLL */
        bool core = (s->cm[0xd00 / 4] & 7) == 7;
        bool per = ((s->cm[0xd00 / 4] >> 16) & 7) == 7;
        return (core ? 0x0005 : 0) | (per ? 0x3f3a : 0);
    }
    case 0xd24:
        return (s->cm[0xd04 / 4] & 7) == 7 ? 0x3f : 0;
    }
    return s->cm[a / 4];
}

static void cm_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Prcm *s = opaque;
    if ((a & 0xff) == 0x20 || (a & 0xff) == 0x24 || (a & 0xff) == 0x28) {
        return;         /* status registers: 0 = module accessible */
    }
    s->cm[a / 4] = v;
}

static uint64_t prm_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Prcm *s = opaque;
    return s->prm[a / 4];
}

static void prm_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Prcm *s = opaque;
    if (a == 0x1250 && (v & 6)) {               /* PRM_RSTCTRL */
        qemu_log_mask(LOG_UNIMP, "omap3-prcm: software reset\n");
        s->cause = v & 4 ? 1 : 2;               /* that of DPLL3 is a cold one */
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    if (a == 0x1258) {                          /* PRM_RSTST */
        s->prm[a / 4] &= ~v;
        return;
    }
    if ((a & 0xff) == 0x58 || (a & 0xff) == 0xb0 || (a & 0xff) == 0x18) {
        s->prm[a / 4] &= ~v;                    /* write 1 to clear */
        return;
    }
    s->prm[a / 4] = v;
}

static Omap3RegKind cm_kind(hwaddr a)
{
    return OMAP3_REG_WORD;
}

OMAP3_REG_OPS(cm);
static Omap3RegKind prm_kind(hwaddr a)
{
    /* reset status, interrupt status, wake-up status: write 1 to clear */
    return a == 0x1258 || (a & 0xff) == 0x58 || (a & 0xff) == 0xb0 || (a & 0xff) == 0x18 ?
           OMAP3_REG_ONES : OMAP3_REG_WORD;
}

OMAP3_REG_OPS(prm);

static void prcm_reset(DeviceState *dev)
{
    Omap3Prcm *s = OMAP3_PRCM(dev);
    memset(s->cm, 0, sizeof(s->cm));
    memset(s->prm, 0, sizeof(s->prm));
    s->cm[0x904 / 4] = 0x37;            /* CM_CLKEN_PLL_MPU locked */
    s->cm[0x940 / 4] = (1 << 19) | (500 << 8) | 12;     /* 26 MHz / 13 * 500 */
    s->cm[0x944 / 4] = 1;
    s->cm[0xd00 / 4] = 0x00370037;
    s->prm[0xd40 / 4] = 3;              /* PRM_CLKSEL: 26 MHz */
    s->prm[0x1270 / 4] = 0x80;          /* PRM_CLKSRC_CTRL: divide by 2 */
    s->prm[0x1258 / 4] = s->cause ?: 1; /* PRM_RSTST: global software reset, or cold */
    s->cause = 0;
}

static void prcm_init(Object *obj)
{
    Omap3Prcm *s = OMAP3_PRCM(obj);
    memory_region_init_io(&s->cm_mr, obj, &cm_ops, s, "omap3-cm", 0x2000);
    memory_region_init_io(&s->prm_mr, obj, &prm_ops, s, "omap3-prm", 0x2000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->cm_mr);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->prm_mr);
}

static void prcm_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), prcm_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

/* ------------------------------------------- 32 kHz synchronisation counter */

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Sync, OMAP3_SYNC)
struct Omap3Sync {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    int64_t start;
    uint32_t sysconfig;
};

static uint64_t sync_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Sync *s = opaque;
    switch (a) {
    case 0x00: return 0x10;
    case 0x04: return s->sysconfig;
    case 0x10:
        return 3 + muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->start, OMAP3_32K_CLK, NANOSECONDS_PER_SECOND);
    }
    return 0;
}

static void sync_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Sync *s = opaque;
    if (a == 0x04) {
        s->sysconfig = v & 0x18;
    }
}

static Omap3RegKind sync_kind(hwaddr a)
{
    return OMAP3_REG_WORD;
}

OMAP3_REG_OPS(sync);

static void sync_reset(DeviceState *dev)
{
    OMAP3_SYNC(dev)->sysconfig = 0;
}

void omap3_sync_power_up(DeviceState *dev)
{
    OMAP3_SYNC(dev)->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void sync_init(Object *obj)
{
    Omap3Sync *s = OMAP3_SYNC(obj);
    memory_region_init_io(&s->mmio, obj, &sync_ops, s, TYPE_OMAP3_SYNC, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void sync_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), sync_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

/* --------------------------------------------------------------- GP timer */

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Timer, OMAP3_TIMER)
struct Omap3Timer {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *event;           /* the next overflow or match */
    QEMUTimer *late;            /* the next one of those owed */
    DeviceState *prcm;
    uint32_t index;
    uint32_t cfg, isr, ier, wer, tclr, tldr, tmar, tsicr, tpir, tnir, towr;
    uint32_t base;              /* counter value at base_tick */
    uint64_t base_tick, from;   /* from: the first tick that isr does not cover yet */
    uint32_t rate;
    uint32_t owed;              /* overflows not yet delivered */
};

#define TIMER_MAX_OWED 5000     /* 5 s of the 1 ms tick; with 50 a busy host still cost the radio a quarter of its time */

static void timer_irq(Omap3Timer *s)
{
    qemu_set_irq(s->irq, !!(s->isr & s->ier));
}

/* Edges of the timer's clock so far. The counter follows them, so no register access costs it a part of one. */
static uint64_t timer_ticks(const Omap3Timer *s)
{
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), s->rate, NANOSECONDS_PER_SECOND);
}

static uint64_t timer_ovf_tick(const Omap3Timer *s)
{
    return s->base_tick + (0x100000000ull - s->base);
}

/* When the comparison succeeds next, UINT64_MAX for never */
static uint64_t timer_match_tick(const Omap3Timer *s)
{
    uint64_t at = s->base_tick + s->tmar - s->base;

    if (!(s->tclr & 0x40)) {
        return UINT64_MAX;
    }
    if (s->tmar >= s->base && at >= s->from) {
        return at;
    }
    /* not in this period, but in the next one, if that comes and reaches the value */
    return (s->tclr & 2) && s->tmar >= s->tldr ? timer_ovf_tick(s) + s->tmar - s->tldr : UINT64_MAX;
}

static void timer_arm(Omap3Timer *s)
{
    if (s->tclr & 1) {
        uint64_t next = MIN(timer_ovf_tick(s), timer_match_tick(s));
        timer_mod(s->event, muldiv64_round_up(next, NANOSECONDS_PER_SECOND, s->rate));
    } else {
        timer_del(s->event);
    }
}

/*
 * Bring the counter and the status up to date. Every register access does this: the callback below may be late,
 * and the guest must not see a counter behind its overflow. Returns the present value of the counter.
 */
static uint32_t timer_sync(Omap3Timer *s)
{
    uint64_t now, ovf;
    bool match;

    if (!(s->tclr & 1)) {
        return s->base;
    }
    now = timer_ticks(s);
    match = timer_match_tick(s) <= now;
    if (match) {
        s->isr |= 1;
    }
    ovf = timer_ovf_tick(s);
    s->from = now + 1;
    if (now >= ovf) {
        if (s->tclr & 2) {
            uint64_t period = 0x100000000ull - s->tldr, more = (now - ovf) / period;

            /*
             * The hardware would have interrupted the guest for each of them. It gets the late ones one by one, or
             * its clock, which counts them, would lose time whenever the host does.
             */
            if (s->ier & 2) {
                s->owed = MIN(s->owed + more + !!(s->isr & 2), TIMER_MAX_OWED);
            }
            s->base = s->tldr;
            s->base_tick = ovf + more * period;
        } else {
            s->tclr &= ~1;
            s->base = 0;
        }
        s->isr |= 2;
    }
    if (match || now >= ovf) {
        timer_arm(s);
        timer_irq(s);
    }
    return s->tclr & 1 ? s->base + (now - s->base_tick) : s->base;
}

static void timer_event(void *opaque)
{
    timer_sync(opaque);
    timer_arm(opaque);
}

/*
 * The next late overflow comes a quarter of a period after the acknowledgement of the one before. At once, they would
 * keep every interrupt behind this one and all threads waiting, while the time that these measure flies.
 */
static void timer_pace(Omap3Timer *s)
{
    if (s->owed && !timer_pending(s->late)) {
        timer_mod(s->late, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  muldiv64(0x100000000ull - s->tldr, NANOSECONDS_PER_SECOND / 4, s->rate));
    }
}

static void timer_late(void *opaque)
{
    Omap3Timer *s = opaque;

    timer_sync(s);
    if (s->owed && !(s->isr & 2)) {
        s->owed--;
        s->isr |= 2;
        timer_irq(s);
    }
}

static void timer_drop_late(Omap3Timer *s)
{
    s->owed = 0;
    timer_del(s->late);
}

static uint32_t timer_rate(const Omap3Timer *s)
{
    uint32_t rate = omap3_prcm_timer_clk(s->prcm, s->index);

    if (s->tclr & 0x20) {
        rate >>= ((s->tclr >> 2) & 7) + 1;
    }
    return MAX(rate, 1);
}

static void timer_load(Omap3Timer *s, uint32_t value)
{
    s->rate = timer_rate(s);
    s->base = value;
    s->base_tick = s->from = timer_ticks(s);
    timer_arm(s);
}

static uint64_t timer_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Timer *s = opaque;
    uint32_t now = timer_sync(s);

    switch (a) {
    case 0x00: return 0x13;
    case 0x10: return s->cfg;
    case 0x14: return 1;
    case 0x18: return s->isr;
    case 0x1c: return s->ier;
    case 0x20: return s->wer;
    case 0x24: return s->tclr;
    case 0x28: return now;
    case 0x2c: return s->tldr;
    case 0x30: return 0xffffffff;
    case 0x34: return 0;        /* no posted write pending */
    case 0x38: return s->tmar;
    case 0x40: return s->tsicr;
    case 0x48: return s->tpir;
    case 0x4c: return s->tnir;
    case 0x58: return s->towr;
    }
    return 0;
}

static void timer_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Timer *s = opaque;
    uint32_t now = timer_sync(s);

    switch (a) {
    case 0x10:
        s->cfg = v & ~2;
        if (v & 2) {
            device_cold_reset(DEVICE(s));
        }
        break;
    case 0x18:
        s->isr &= ~v;
        if (v & 2) {
            timer_pace(s);
        }
        break;
    case 0x1c:
        s->ier = v & 7;
        if (!(v & 2)) {
            timer_drop_late(s);
        }
        break;
    case 0x20: s->wer = v; break;
    case 0x24: {
        bool ran = s->tclr & 1;
        s->tclr = v;
        if ((v & 3) != 3) {
            timer_drop_late(s);                 /* a single shot has no late ones, and owes none of before */
        }
        if (!(v & 1)) {
            s->base = now;
        } else if (!ran || timer_rate(s) != s->rate) {
            timer_load(s, now);
        }
        timer_arm(s);
        break;
    }
    case 0x28:
        timer_drop_late(s);
        timer_load(s, v);
        break;
    case 0x2c:
        s->tldr = v;
        timer_arm(s);
        break;
    case 0x30:
        timer_drop_late(s);
        timer_load(s, s->tldr);
        break;
    case 0x38:
        s->tmar = v;
        s->from = timer_ticks(s);       /* the present value may be the new one */
        timer_arm(s);
        break;
    case 0x40: s->tsicr = v & 4; break;
    case 0x48: s->tpir = v; break;
    case 0x4c: s->tnir = v; break;
    case 0x58: s->towr = v; break;
    }
    timer_irq(s);
}

static Omap3RegKind timer_kind(hwaddr a)
{
    return a == 0x18 ? OMAP3_REG_ONES : OMAP3_REG_WORD;
}

OMAP3_REG_OPS(timer);

static void timer_reset(DeviceState *dev)
{
    Omap3Timer *s = OMAP3_TIMER(dev);
    s->cfg = s->isr = s->ier = s->wer = s->tclr = s->tldr = s->tmar = 0;
    s->tsicr = s->tpir = s->tnir = s->towr = s->base = s->base_tick = s->from = 0;
    timer_drop_late(s);
    s->rate = OMAP3_32K_CLK;
    timer_del(s->event);
    timer_irq(s);
}

static void timer_init_obj(Object *obj)
{
    Omap3Timer *s = OMAP3_TIMER(obj);
    memory_region_init_io(&s->mmio, obj, &timer_ops, s, TYPE_OMAP3_TIMER, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->event = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer_event, s);
    s->late = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer_late, s);
}

static const Property timer_props[] = {
    DEFINE_PROP_UINT32("index", Omap3Timer, index, 1),
    DEFINE_PROP_LINK("prcm", Omap3Timer, prcm, TYPE_DEVICE, DeviceState *),
};

static void timer_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), timer_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
    device_class_set_props(DEVICE_CLASS(oc), timer_props);
}

/* ------------------------------------------------------------------ UART */

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Uart, OMAP3_UART)
struct Omap3Uart {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    CharBackend chr;
    Fifo8 rx, tx;
    guint watch;                /* for room at the other end */
    QEMUTimer *rx_tmo;
    uint8_t ier, fcr, lcr, mcr, spr, efr, dll, dlh, mdr1, scr, sysc, wer;
    uint8_t xon[4], tcr, tlr;
    bool thr_irq, timed_out;
};

static int uart_rx_trigger(Omap3Uart *s)
{
    static const uint8_t lvl[4] = { 8, 16, 56, 60 };
    int t = (s->tlr >> 4) * 4;
    if (!(s->fcr & 1)) {
        return 1;
    }
    if (s->scr & 0x80) {
        t += s->fcr >> 6;
    } else if (!t) {
        t = lvl[s->fcr >> 6];
    }
    return MAX(t, 1);
}

static int uart_iir(Omap3Uart *s)
{
    if ((s->ier & 1) && fifo8_num_used(&s->rx) >= uart_rx_trigger(s)) {
        return 0x04;
    }
    if ((s->ier & 1) && s->timed_out && !fifo8_is_empty(&s->rx)) {
        return 0x0c;
    }
    if ((s->ier & 2) && s->thr_irq) {
        return 0x02;
    }
    return 0x01;
}

static void uart_update(Omap3Uart *s)
{
    qemu_set_irq(s->irq, uart_iir(s) != 1);
}

static gboolean uart_room(void *do_not_use, GIOCondition condition, void *opaque);

/*
 * There is no bit rate: a byte leaves as soon as the program at the other end takes it. If that does
 * not read, the FIFO stays full, as with a peer that holds CTS back. Never waits: this runs under the
 * main lock, which the reader may need.
 */
static void uart_transmit(Omap3Uart *s)
{
    while (!fifo8_is_empty(&s->tx)) {
        uint32_t length;
        const uint8_t *data = fifo8_peek_bufptr(&s->tx, fifo8_num_used(&s->tx), &length);
        int written = qemu_chr_fe_write(&s->chr, data, length);

        if (written > 0) {
            fifo8_drop(&s->tx, written);
            continue;
        }
        if (written < 0 && errno != EAGAIN) {   /* the reader has gone: the line is still there, nobody hears it */
            fifo8_reset(&s->tx);
            break;
        }
        if (!s->watch) {
            s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP, uart_room, s);
        }
        if (s->watch) {
            return;
        }
        fifo8_reset(&s->tx);                    /* nothing is connected */
    }
    s->thr_irq = true;
}

static gboolean uart_room(void *do_not_use, GIOCondition condition, void *opaque)
{
    Omap3Uart *s = opaque;

    s->watch = 0;
    uart_transmit(s);
    uart_update(s);
    return G_SOURCE_REMOVE;
}

static void uart_clear_tx(Omap3Uart *s)
{
    fifo8_reset(&s->tx);
    g_clear_handle_id(&s->watch, g_source_remove);
}

static void uart_rx_timeout(void *opaque)
{
    Omap3Uart *s = opaque;
    s->timed_out = true;
    uart_update(s);
}

static int uart_can_rx(void *opaque)
{
    Omap3Uart *s = opaque;
    return (s->mdr1 & 7) == 7 ? 0 : fifo8_num_free(&s->rx);
}

static void uart_rx(void *opaque, const uint8_t *buf, int n)
{
    Omap3Uart *s = opaque;
    fifo8_push_all(&s->rx, buf, n);
    timer_mod(s->rx_tmo, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 350 * SCALE_US);
    uart_update(s);
}

static uint64_t uart_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Uart *s = opaque;
    bool dlab = s->lcr & 0x80, cfg_b = s->lcr == 0xbf;
    uint8_t r;

    switch (a) {
    case 0x00:
        if (dlab) {
            return s->dll;
        }
        r = fifo8_is_empty(&s->rx) ? 0 : fifo8_pop(&s->rx);
        if (fifo8_is_empty(&s->rx)) {
            s->timed_out = false;
        }
        uart_update(s);
        qemu_chr_fe_accept_input(&s->chr);
        return r;
    case 0x04: return dlab ? s->dlh : s->ier;
    case 0x08:
        if (cfg_b) {
            return s->efr;
        }
        r = uart_iir(s);
        if (r == 2) {
            s->thr_irq = false;
            uart_update(s);
        }
        return r | (s->fcr & 1 ? 0xc0 : 0);
    case 0x0c: return s->lcr;
    case 0x10: return cfg_b ? s->xon[0] : s->mcr;
    case 0x14: return cfg_b ? s->xon[1] : (fifo8_is_empty(&s->tx) ? 0x60 : 0) | !fifo8_is_empty(&s->rx);
    case 0x18:
        if ((s->efr & 0x10) && (s->mcr & 0x40)) {
            return s->tcr;
        }
        return cfg_b ? s->xon[2] : 0xb0;        /* CTS, DSR, DCD */
    case 0x1c:
        if ((s->efr & 0x10) && (s->mcr & 0x40)) {
            return s->tlr;
        }
        return cfg_b ? s->xon[3] : s->spr;
    case 0x20: return s->mdr1;
    case 0x40: return s->scr;
    case 0x44: return fifo8_is_full(&s->tx);
    case 0x50: return 0x52;
    case 0x54: return s->sysc;
    case 0x58: return 1;
    case 0x5c: return s->wer;
    case 0x64: return fifo8_num_used(&s->rx);   /* RXFIFO_LVL */
    case 0x68: return fifo8_num_used(&s->tx);   /* TXFIFO_LVL */
    }
    return 0;
}

static void uart_reset(DeviceState *dev)
{
    Omap3Uart *s = OMAP3_UART(dev);
    s->ier = s->fcr = s->lcr = s->mcr = s->spr = s->efr = s->dll = s->dlh = 0;
    s->scr = s->sysc = s->tcr = s->tlr = 0;
    s->mdr1 = 7;
    s->wer = 0xff;
    s->thr_irq = s->timed_out = false;
    fifo8_reset(&s->rx);
    uart_clear_tx(s);
    uart_update(s);
}

static void uart_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Uart *s = opaque;
    bool dlab = s->lcr & 0x80, cfg_b = s->lcr == 0xbf;
    uint8_t c = v;

    switch (a) {
    case 0x00:
        if (dlab) {
            s->dll = c;
            break;
        }
        s->thr_irq = false;
        if (fifo8_is_full(&s->tx)) {
            qemu_log_mask(LOG_GUEST_ERROR, "omap3-uart: byte written to a full FIFO\n");
            break;
        }
        fifo8_push(&s->tx, c);
        if (!s->watch) {
            uart_transmit(s);
        }
        break;
    case 0x04:
        if (dlab) {
            s->dlh = c;
            break;
        }
        if ((c & 2) && !(s->ier & 2) && fifo8_is_empty(&s->tx)) {
            s->thr_irq = true;
        }
        s->ier = c;
        break;
    case 0x08:
        if (cfg_b) {
            s->efr = c;
            break;
        }
        s->fcr = c;
        if (c & 2) {
            fifo8_reset(&s->rx);
        }
        if ((c & 4) && !fifo8_is_empty(&s->tx)) {
            uart_clear_tx(s);
            s->thr_irq = true;
        }
        break;
    case 0x0c: s->lcr = c; break;
    case 0x10: *(cfg_b ? &s->xon[0] : &s->mcr) = c; break;
    case 0x14: if (cfg_b) { s->xon[1] = c; } break;
    case 0x18:
        if ((s->efr & 0x10) && (s->mcr & 0x40)) {
            s->tcr = c;
        } else if (cfg_b) {
            s->xon[2] = c;
        }
        break;
    case 0x1c:
        if ((s->efr & 0x10) && (s->mcr & 0x40)) {
            s->tlr = c;
        } else if (cfg_b) {
            s->xon[3] = c;
        } else {
            s->spr = c;
        }
        break;
    case 0x20:
        s->mdr1 = c;
        qemu_chr_fe_accept_input(&s->chr);
        break;
    case 0x40: s->scr = c; break;
    case 0x54:
        if (c & 2) {
            uart_reset(DEVICE(s));
        }
        s->sysc = c & ~2;
        break;
    case 0x5c: s->wer = c; break;
    }
    uart_update(s);
}

static const MemoryRegionOps uart_ops = {
    .read = uart_read, .write = uart_write, .endianness = DEVICE_LITTLE_ENDIAN,
};

static void uart_realize(DeviceState *dev, Error **errp)
{
    Omap3Uart *s = OMAP3_UART(dev);
    fifo8_create(&s->rx, 64);
    fifo8_create(&s->tx, 64);
    s->rx_tmo = timer_new_ns(QEMU_CLOCK_VIRTUAL, uart_rx_timeout, s);
    qemu_chr_fe_set_handlers(&s->chr, uart_can_rx, uart_rx, NULL, NULL, s, NULL, true);
}

static void uart_init(Object *obj)
{
    Omap3Uart *s = OMAP3_UART(obj);
    memory_region_init_io(&s->mmio, obj, &uart_ops, s, TYPE_OMAP3_UART, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property uart_props[] = {
    DEFINE_PROP_CHR("chardev", Omap3Uart, chr),
};

static void uart_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = uart_realize;
    device_class_set_legacy_reset(dc, uart_reset);
    dc->vmsd = &cmc_no_vmstate;
    device_class_set_props(dc, uart_props);
}

/* ------------------------------------------------------------------ GPIO */

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Gpio, OMAP3_GPIO)
struct Omap3Gpio {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq[2], out[32];
    uint32_t in, oe, dataout, isr[2], ier[2], lvl0, lvl1, rise, fall;
    uint32_t ctrl, sysconfig, wken, deben, debt;
};

static uint32_t gpio_pins(Omap3Gpio *s)
{
    return (s->in & s->oe) | (s->dataout & ~s->oe);
}

static void gpio_update(Omap3Gpio *s)
{
    uint32_t lvl = (gpio_pins(s) & s->lvl1) | (~gpio_pins(s) & s->lvl0);
    for (int i = 0; i < 2; i++) {
        s->isr[i] |= lvl;
        qemu_set_irq(s->irq[i], !!(s->isr[i] & s->ier[i]));
    }
}

static void gpio_change(Omap3Gpio *s, uint32_t before)
{
    uint32_t now = gpio_pins(s);
    uint32_t ev = (now & ~before & s->rise) | (~now & before & s->fall);
    s->isr[0] |= ev;
    s->isr[1] |= ev;
    for (int i = 0; i < 32; i++) {
        if (((now ^ before) >> i) & 1) {
            qemu_set_irq(s->out[i], (now >> i) & 1);
        }
    }
    gpio_update(s);
}

static void gpio_in(void *opaque, int n, int level)
{
    Omap3Gpio *s = opaque;
    uint32_t before = gpio_pins(s);
    s->in = deposit32(s->in, n, 1, !!level);
    gpio_change(s, before);
}

static void gpio_reset(DeviceState *dev);

static uint64_t gpio_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Gpio *s = opaque;
    switch (a) {
    case 0x00: return 0x25;
    case 0x10: return s->sysconfig;
    case 0x14: return 1;
    case 0x18: return s->isr[0];
    case 0x28: return s->isr[1];
    case 0x1c: case 0x60: case 0x64: return s->ier[0];
    case 0x2c: case 0x70: case 0x74: return s->ier[1];
    case 0x20: case 0x80: case 0x84: return s->wken;
    case 0x30: return s->ctrl;
    case 0x34: return s->oe;
    case 0x38: return gpio_pins(s);
    case 0x3c: case 0x90: case 0x94: return s->dataout;
    case 0x40: return s->lvl0;
    case 0x44: return s->lvl1;
    case 0x48: return s->rise;
    case 0x4c: return s->fall;
    case 0x50: return s->deben;
    case 0x54: return s->debt;
    }
    return 0;
}

static void gpio_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Gpio *s = opaque;
    uint32_t before = gpio_pins(s);
    switch (a) {
    case 0x10:
        if (v & 2) {
            gpio_reset(DEVICE(s));
        }
        s->sysconfig = v & ~2;
        return;
    case 0x18: s->isr[0] &= ~v; break;
    case 0x28: s->isr[1] &= ~v; break;
    case 0x1c: s->ier[0] = v; break;
    case 0x2c: s->ier[1] = v; break;
    case 0x60: s->ier[0] &= ~v; break;
    case 0x64: s->ier[0] |= v; break;
    case 0x70: s->ier[1] &= ~v; break;
    case 0x74: s->ier[1] |= v; break;
    case 0x20: s->wken = v; break;
    case 0x80: s->wken &= ~v; break;
    case 0x84: s->wken |= v; break;
    case 0x30: s->ctrl = v; break;
    case 0x34: s->oe = v; break;
    case 0x3c: s->dataout = v; break;
    case 0x90: s->dataout &= ~v; break;
    case 0x94: s->dataout |= v; break;
    case 0x40: s->lvl0 = v; break;
    case 0x44: s->lvl1 = v; break;
    case 0x48: s->rise = v; break;
    case 0x4c: s->fall = v; break;
    case 0x50: s->deben = v; break;
    case 0x54: s->debt = v; break;
    }
    gpio_change(s, before);
}

static Omap3RegKind gpio_kind(hwaddr a)
{
    return a == 0x18 || a == 0x28 || a >= 0x60 ? OMAP3_REG_ONES : OMAP3_REG_WORD;
}

OMAP3_REG_OPS(gpio);

static void gpio_reset(DeviceState *dev)
{
    Omap3Gpio *s = OMAP3_GPIO(dev);
    s->oe = 0xffffffff;
    s->dataout = s->lvl0 = s->lvl1 = s->rise = s->fall = 0;
    s->ctrl = s->sysconfig = s->wken = s->deben = s->debt = 0;
    memset(s->isr, 0, sizeof(s->isr));
    memset(s->ier, 0, sizeof(s->ier));
    /*
     * Every line is an input now, with the level that the board gives it: low where nothing drives it. That holds
     * the chips with a reset line on a GPIO in reset until the radio's software lets them go.
     */
    for (int i = 0; i < 32; i++) {
        qemu_set_irq(s->out[i], (gpio_pins(s) >> i) & 1);
    }
    gpio_update(s);
}

static void gpio_init(Object *obj)
{
    Omap3Gpio *s = OMAP3_GPIO(obj);
    memory_region_init_io(&s->mmio, obj, &gpio_ops, s, TYPE_OMAP3_GPIO, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[0]);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[1]);
    qdev_init_gpio_in(DEVICE(obj), gpio_in, 32);
    qdev_init_gpio_out(DEVICE(obj), s->out, 32);
}

static void gpio_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), gpio_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

/* ------------------------------------------------------------------ stub */

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Stub, OMAP3_STUB)
struct Omap3Stub {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    char *name;
    uint32_t size, sysstatus;   /* sysstatus: offset that reads 1, ~0 if none */
    bool quiet;
    uint32_t *regs;
};

static uint64_t stub_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Stub *s = opaque;
    uint32_t v = a == s->sysstatus ? 1 : s->regs[a / 4];
    if (!s->quiet) {
        qemu_log_mask(LOG_UNIMP, "%s: read  %05" HWADDR_PRIx " = %08x\n", s->name, a, v);
    }
    return v;
}

static void stub_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Stub *s = opaque;
    if (!s->quiet) {
        qemu_log_mask(LOG_UNIMP, "%s: write %05" HWADDR_PRIx " = %08x\n",
                      s->name, a, (uint32_t)v);
    }
    s->regs[a / 4] = v;
}

static Omap3RegKind stub_kind(hwaddr a)
{
    return OMAP3_REG_WORD;
}

OMAP3_REG_OPS(stub);

static void stub_reset(DeviceState *dev)
{
    Omap3Stub *s = OMAP3_STUB(dev);
    memset(s->regs, 0, s->size);
}

static void stub_realize(DeviceState *dev, Error **errp)
{
    Omap3Stub *s = OMAP3_STUB(dev);
    s->regs = g_malloc0(s->size);
    memory_region_init_io(&s->mmio, OBJECT(s), &stub_ops, s, s->name, s->size);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static const Property stub_props[] = {
    DEFINE_PROP_STRING("name", Omap3Stub, name),
    DEFINE_PROP_UINT32("size", Omap3Stub, size, 0x1000),
    DEFINE_PROP_UINT32("sysstatus", Omap3Stub, sysstatus, ~0u),
    DEFINE_PROP_BOOL("quiet", Omap3Stub, quiet, false),
};

static void stub_class_init(ObjectClass *oc, void *data)
{
    DEVICE_CLASS(oc)->realize = stub_realize;
    device_class_set_legacy_reset(DEVICE_CLASS(oc), stub_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
    device_class_set_props(DEVICE_CLASS(oc), stub_props);
}

static const TypeInfo omap3_core_types[] = {
    { .name = TYPE_OMAP3_SYNC, .parent = TYPE_SYS_BUS_DEVICE, .instance_size = sizeof(Omap3Sync),
      .instance_init = sync_init, .class_init = sync_class_init },
    { .name = TYPE_OMAP3_INTC, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Intc), .instance_init = intc_init,
      .class_init = intc_class_init },
    { .name = TYPE_OMAP3_PRCM, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Prcm), .instance_init = prcm_init,
      .class_init = prcm_class_init },
    { .name = TYPE_OMAP3_TIMER, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Timer), .instance_init = timer_init_obj,
      .class_init = timer_class_init },
    { .name = TYPE_OMAP3_UART, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Uart), .instance_init = uart_init,
      .class_init = uart_class_init },
    { .name = TYPE_OMAP3_GPIO, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Gpio), .instance_init = gpio_init,
      .class_init = gpio_class_init },
    { .name = TYPE_OMAP3_STUB, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Stub), .class_init = stub_class_init },
};
DEFINE_TYPES(omap3_core_types)
