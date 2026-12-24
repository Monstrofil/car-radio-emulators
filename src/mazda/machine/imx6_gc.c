/*
 * Vivante GPU cores of the i.MX6 Quad: host interface, address translation
 * and the command front end. The 2D engine is in imx6_gc2d.c, the 3D engine
 * in imx6_gc3d.c.
 *
 * There is no public manual. Sources: Freescale's GPL kernel driver
 * (drivers/mxc/gpu-viv, the same 4.6.9 series as in the CMU firmware) and the
 * register database of the etnaviv project (rnndb).
 *
 * Not modelled, and logged as such: the vector graphics engine of the GC355.
 * Its front end runs, so that the events of the kernel driver work.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "exec/cpu-common.h"
#include "exec/memory.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "imx6_gc.h"

struct GcIdentity {
    uint32_t model, revision, features, minor[4], specs, specs2;
};

/* Read from a real i.MX6 Quad: etna_viv, tools/data/gpus.json */
static const struct GcIdentity identities[] = {
    { 0x2000, 0x5108, 0xe0296cad, { 0xc9799eff, 0x2efbf2d9, 0, 0 },
      8 | 6 << 4 | 10 << 8 | 16 << 12 | 4 << 20 | 2 << 25 | 9u << 28, 0 },
    { 0x0320, 0x5007, 0xe02c7eca, { 0xc1399eff, 0x020fb2db, 0, 0 },
      1 | 6 << 4 | 10 << 8 | 16 << 12 | 4 << 20 | 2 << 25 | 10u << 28,
      8 | 256 << 16 },
    { 0x0355, 0x1215, 0x1e2c7cc8, { 0x0024207f, 0, 0x00010104, 0 }, 0, 0 },
};

enum {
    HI_CLOCK_CONTROL = 0x000 / 4,
    HI_IDLE_STATE = 0x004 / 4,
    HI_AXI_CONFIG = 0x008 / 4,
    HI_AXI_STATUS = 0x00c / 4,
    HI_INTR_ACKNOWLEDGE = 0x010 / 4,
    HI_INTR_ENBL = 0x014 / 4,
    HI_CHIP_IDENTITY = 0x018 / 4,
    HI_CHIP_FEATURE = 0x01c / 4,
    HI_CHIP_MODEL = 0x020 / 4,
    HI_CHIP_REV = 0x024 / 4,
    HI_CHIP_DATE = 0x028 / 4,
    HI_CHIP_TIME = 0x02c / 4,
    HI_MINOR_0 = 0x034 / 4,
    HI_MEMORY_COUNTER_RESET = 0x03c / 4,
    HI_CHIP_SPECS = 0x048 / 4,
    HI_MINOR_1 = 0x074 / 4,
    HI_CHIP_SPECS_2 = 0x080 / 4,
    HI_MINOR_2 = 0x084 / 4,
    HI_MINOR_3 = 0x088 / 4,
    HI_CHIP_SPECS_3 = 0x08c / 4,
    HI_MINOR_4 = 0x094 / 4,
    PM_POWER_CONTROLS = 0x100 / 4,
    PM_MODULE_CONTROLS = 0x104 / 4,
    PM_PULSE_EATER = 0x10c / 4,
    MC_FE_PAGE_TABLE = 0x400 / 4,
    MC_RA_PAGE_TABLE = 0x410 / 4,
    MC_DEBUG_MEMORY = 0x414 / 4,
    MC_BASE_RA = 0x418 / 4,
    MC_BASE_FE = 0x41c / 4,
    MC_BASE_PE = 0x428 / 4,
    MC_BUS_CONFIG = 0x480 / 4,
    VG_FE_ADDRESS = 0x500 / 4,
    VG_FE_COUNT = 0x504 / 4,
    FE_COMMAND_ADDRESS = 0x654 / 4,
    FE_COMMAND_CONTROL = 0x658 / 4,
    FE_DMA_STATUS = 0x65c / 4,
    FE_DMA_DEBUG_STATE = 0x660 / 4,
    FE_DMA_ADDRESS = 0x664 / 4,
    FE_DMA_LOW = 0x668 / 4,
    FE_DMA_HIGH = 0x66c / 4,
};

#define CLOCK_SOFT_RESET    (1u << 12)
#define CLOCK_IDLE_3D       (1u << 16)
#define CLOCK_IDLE_2D       (1u << 17)
#define CLOCK_IDLE_VG       (1u << 18)

#define STATE_GL_EVENT      (0x3804 / 4)

#define FE_SLICE            4096        /* commands between two breaks */
#define WAIT_NS             20000
#define WAIT_MAX_NS         500000

/* ---- memory ---- */

/* MMU version 1: below 2 GiB base + address, above it one flat page table */
static bool gc_translate(Imx6GcState *s, uint32_t addr, hwaddr *phys)
{
    uint32_t entry;

    if (!(addr & 0x80000000)) {
        *phys = (hwaddr)s->hi[MC_BASE_FE] + addr;
        return true;
    }
    cpu_physical_memory_read(s->hi[MC_FE_PAGE_TABLE] +
                             ((addr & 0x7fffffff) >> 12) * 4ull, &entry, 4);
    entry = le32_to_cpu(entry);
    *phys = (entry & ~0xfffu) | (addr & 0xfff);
    return entry != 0;
}

static bool gc_access(Imx6GcState *s, uint32_t addr, uint8_t *buf,
                      uint32_t len, bool write)
{
    while (len) {
        uint32_t n = MIN(len, 0x1000 - (addr & 0xfff));
        hwaddr phys;

        if (!gc_translate(s, addr, &phys)) {
            qemu_log_mask(LOG_GUEST_ERROR, "gc%x: %s of unmapped 0x%08x\n",
                          s->model, write ? "write" : "read", addr);
            return false;
        }
        cpu_physical_memory_rw(phys, buf, n, write);
        addr += n;
        buf += n;
        len -= n;
    }
    return true;
}

bool gc_read(Imx6GcState *s, uint32_t addr, void *buf, uint32_t len)
{
    return gc_access(s, addr, buf, len, false);
}

bool gc_write(Imx6GcState *s, uint32_t addr, const void *buf, uint32_t len)
{
    return gc_access(s, addr, (uint8_t *)buf, len, true);
}

/*
 * Host address of guest RAM, valid up to the end of the 4 KiB page. The last
 * pages are remembered; gc_fe_run() forgets them, as the page table may change.
 */
uint8_t *gc_host(Imx6GcState *s, uint32_t addr, bool write)
{
    uint32_t page = addr >> 12;
    struct GcPage *c = &s->page[write][page % ARRAY_SIZE(s->page[0])];

    if (!c->host || c->page != page) {
        hwaddr phys, xlat, len = 4096;
        MemoryRegion *mr;

        c->host = NULL;
        if (!gc_translate(s, page << 12, &phys)) {
            qemu_log_mask(LOG_GUEST_ERROR, "gc%x: %s of unmapped 0x%08x\n",
                          s->model, write ? "write" : "read", addr);
            return NULL;
        }
        RCU_READ_LOCK_GUARD();
        mr = address_space_translate(&address_space_memory, phys, &xlat, &len,
                                     write, MEMTXATTRS_UNSPECIFIED);
        if (!memory_region_is_ram(mr) || len < 4096) {
            qemu_log_mask(LOG_GUEST_ERROR, "gc%x: access to 0x%08x, which is "
                          "not memory\n", s->model, addr);
            return NULL;
        }
        if (write) {
            memory_region_set_dirty(mr, xlat, 4096);
        }
        c->page = page;
        c->host = (uint8_t *)memory_region_get_ram_ptr(mr) + xlat;
    }
    return c->host + (addr & 0xfff);
}

/* ---- events ---- */

static void gc_update_irq(Imx6GcState *s)
{
    qemu_set_irq(s->irq, (s->pending & s->hi[HI_INTR_ENBL]) != 0);
}

static void gc_event(Imx6GcState *s, unsigned id)
{
    s->pending |= 1u << (id & 31);
    gc_update_irq(s);
}

/* ---- front end ---- */

static void gc_load_state(Imx6GcState *s, unsigned state, uint32_t value)
{
    state &= 0xffff;
    if (s->model == 0x320) {
        gc2d_write_state(s, state, value);
    } else if (s->model == 0x2000) {
        gc3d_write_state(s, state, value);
    } else {
        s->state[state] = value;
    }
    if (state == STATE_GL_EVENT) {
        /* everything before it is already done, so the source is no matter */
        gc_event(s, value & 31);
    }
}

static uint32_t fixp_to_float(uint32_t v)
{
    union { float f; uint32_t u; } x = { .f = (int32_t)v / 65536.0f };

    return x.u;
}

static void gc_fe_stop(Imx6GcState *s, const char *why)
{
    if (why) {
        qemu_log_mask(LOG_GUEST_ERROR, "gc%x: front end stops at 0x%08x: %s\n",
                      s->model, s->fe_addr, why);
    }
    s->running = false;
    timer_del(s->fe_timer);
}

static void gc_fe_run(void *opaque)
{
    Imx6GcState *s = opaque;
    uint32_t buf[1024 + 2];

    memset(s->page, 0, sizeof(s->page));
    for (int n = 0; n < FE_SLICE && s->running; n++) {
        uint32_t cmd[4], at = s->fe_addr, h;

        if (!gc_read(s, at, cmd, sizeof(cmd))) {
            gc_fe_stop(s, "not mapped");
            return;
        }
        for (int i = 0; i < 4; i++) {
            cmd[i] = le32_to_cpu(cmd[i]);
        }
        h = cmd[0];
        s->hi[FE_DMA_LOW] = cmd[0];
        s->hi[FE_DMA_HIGH] = cmd[1];

        switch (h >> 27) {
        case 1: { /* LOAD_STATE */
            unsigned count = extract32(h, 16, 10) ?: 1024;
            unsigned state = extract32(h, 0, 16);

            if (!gc_read(s, at + 4, buf, count * 4)) {
                gc_fe_stop(s, "not mapped");
                return;
            }
            s->fe_addr = at + ROUND_UP(4 + count * 4, 8);
            for (unsigned i = 0; i < count; i++) {
                uint32_t v = le32_to_cpu(buf[i]);

                gc_load_state(s, state + i,
                              h & (1u << 26) ? fixp_to_float(v) : v);
            }
            break;
        }
        case 2: /* END */
            if (h & 0x100) {
                gc_event(s, h & 31);
            }
            gc_fe_stop(s, NULL);
            return;
        case 3: /* NOP */
            s->fe_addr = at + 8;
            break;
        case 4: { /* DRAW_2D */
            unsigned rects = extract32(h, 8, 8) ?: 256;
            unsigned data = extract32(h, 16, 11);
            unsigned words = rects * 2 + data;
            g_autofree uint32_t *w = g_new(uint32_t, words);

            if (!gc_read(s, at + 8, w, words * 4)) {
                gc_fe_stop(s, "not mapped");
                return;
            }
            for (unsigned i = 0; i < words; i++) {
                w[i] = le32_to_cpu(w[i]);
            }
            s->fe_addr = at + 8 + ROUND_UP(words * 4, 8);
            if (s->model == 0x320) {
                gc2d_draw(s, w, rects, w + rects * 2, data);
            } else {
                qemu_log_mask(LOG_UNIMP, "gc%x: 2D draw\n", s->model);
            }
            break;
        }
        case 5: /* DRAW_PRIMITIVES */
            s->fe_addr = at + 16;
            if (s->model == 0x2000) {
                gc3d_draw(s, false, cmd[1], cmd[2], cmd[3], 0);
            }
            break;
        case 6: /* DRAW_INDEXED_PRIMITIVES */
            s->fe_addr = at + 24;
            if (s->model == 0x2000 && gc_read(s, at + 16, buf, 4)) {
                gc3d_draw(s, true, cmd[1], cmd[2], cmd[3], le32_to_cpu(buf[0]));
            }
            break;
        case 7: /* WAIT */
            s->fe_addr = at + 8;
            /*
             * The idle queue is a WAIT and a LINK back to it. The driver puts
             * a LINK over the WAIT to start work. Look less often when that
             * has not happened for a while.
             */
            s->wait_count = at == s->wait_addr ? s->wait_count + 1 : 0;
            s->wait_addr = at;
            timer_mod(s->fe_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      (s->wait_count < 200 ? WAIT_NS : WAIT_MAX_NS));
            return;
        case 8: /* LINK */
            s->fe_addr = cmd[1];
            break;
        case 9: /* STALL: all units finish at once here */
            s->fe_addr = at + 8;
            break;
        case 10: /* CALL */
            s->call_return = cmd[3];
            s->fe_addr = cmd[1];
            break;
        case 11: /* RETURN */
            s->fe_addr = s->call_return;
            break;
        case 13: /* CHIP_SELECT */
            s->fe_addr = at + 8;
            break;
        default: {
            g_autofree char *why = g_strdup_printf("command 0x%08x", h);

            gc_fe_stop(s, why);
            return;
        }
        }
    }
    if (s->running) {
        timer_mod(s->fe_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000);
    }
}

/*
 * The vector graphics core has another command format ("FE 2.0"). Handled
 * are the commands of the kernel driver; the opcodes that feed the
 * tessellator are not, they stop the stream.
 */
static void vg_fe_run(Imx6GcState *s, uint32_t addr)
{
    s->running = true;
    s->fe_addr = addr & ~3u;
    for (int n = 0; n < 1000000; n++) {
        uint32_t at = s->fe_addr, cmd[2];

        if (!gc_read(s, at, cmd, sizeof(cmd))) {
            gc_fe_stop(s, "not mapped");
            return;
        }
        cmd[0] = le32_to_cpu(cmd[0]);
        cmd[1] = le32_to_cpu(cmd[1]);
        switch (cmd[0] >> 28) {
        case 0: /* END, with event */
            gc_fe_stop(s, NULL);
            gc_event(s, cmd[0] & 31);
            return;
        case 3: { /* STATE */
            unsigned count = extract32(cmd[0], 16, 12) ?: 4096;
            unsigned state = extract32(cmd[0], 0, 12);

            for (unsigned i = 0; i < count; i++) {
                uint32_t v;

                if (!gc_read(s, at + 4 + i * 4, &v, 4)) {
                    gc_fe_stop(s, "not mapped");
                    return;
                }
                gc_load_state(s, state + i, le32_to_cpu(v));
            }
            s->fe_addr = at + ROUND_UP(4 + count * 4, 8);
            break;
        }
        case 5: /* FETCH */
        case 9: /* RESTART */
            s->fe_addr = cmd[1] & ~3u;
            break;
        case 6: /* CALL */
            s->call_return = at + 8;
            s->fe_addr = cmd[1] & ~3u;
            break;
        case 7: /* RETURN */
            s->fe_addr = s->call_return;
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "gc%x: vector graphics command 0x%08x\n",
                          s->model, cmd[0]);
            gc_fe_stop(s, NULL);
            return;
        }
    }
    gc_fe_stop(s, "endless command stream");
}

static void gc_fe_start(Imx6GcState *s, uint32_t addr)
{
    s->fe_addr = addr;
    s->wait_count = 0;
    s->running = true;
    gc_fe_run(s);
}

/* ---- host interface ---- */

static void gc_core_reset(Imx6GcState *s)
{
    gc_fe_stop(s, NULL);
    memset(s->hi, 0, sizeof(s->hi));
    memset(s->state, 0, sizeof(s->state));
    s->hi[HI_CLOCK_CONTROL] = 0x900;
    s->pending = 0;
    gc_update_irq(s);
}

static uint64_t gc_io_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6GcState *s = opaque;
    const struct GcIdentity *id = s->id;
    unsigned r = offset / 4;
    uint32_t v;

    switch (r) {
    case HI_CLOCK_CONTROL:
        return s->hi[r] | CLOCK_IDLE_3D | CLOCK_IDLE_2D | CLOCK_IDLE_VG;
    case HI_IDLE_STATE:
        /* a front end that polls the idle queue is not idle, the rest is */
        return s->running ? 0x7ffffffe : 0x7fffffff;
    case HI_INTR_ACKNOWLEDGE:
        v = s->pending;
        s->pending = 0;
        gc_update_irq(s);
        return v;
    case HI_CHIP_IDENTITY:
        return 0;                       /* not one of the oldest cores */
    case HI_CHIP_FEATURE:
        return id->features;
    case HI_CHIP_MODEL:
        return id->model;
    case HI_CHIP_REV:
        return id->revision;
    case HI_MINOR_0:
        return id->minor[0];
    case HI_MINOR_1:
        return id->minor[1];
    case HI_MINOR_2:
        return id->minor[2];
    case HI_MINOR_3:
        return id->minor[3];
    case HI_CHIP_SPECS:
        return id->specs;
    case HI_CHIP_SPECS_2:
        return id->specs2;
    case HI_CHIP_SPECS_3:
    case HI_MINOR_4:
        return 0;
    case FE_DMA_ADDRESS:
        return s->fe_addr;
    case HI_AXI_CONFIG:
    case HI_INTR_ENBL:
    case PM_POWER_CONTROLS:
    case PM_MODULE_CONTROLS:
    case PM_PULSE_EATER:
    case MC_FE_PAGE_TABLE ... MC_RA_PAGE_TABLE:
    case MC_DEBUG_MEMORY:
    case MC_BASE_RA ... MC_BASE_PE:
    case MC_BUS_CONFIG:
    case FE_COMMAND_ADDRESS:
    case FE_DMA_LOW:
    case FE_DMA_HIGH:
        return s->hi[r];
    default:
        qemu_log_mask(LOG_UNIMP, "gc%x: read 0x%04" HWADDR_PRIx "\n",
                      s->model, offset);
        return r < ARRAY_SIZE(s->hi) ? s->hi[r] : s->state[r];
    }
}

static void gc_io_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Imx6GcState *s = opaque;
    unsigned r = offset / 4;

    switch (r) {
    case HI_CLOCK_CONTROL:
        if (value & CLOCK_SOFT_RESET) {
            gc_core_reset(s);
        }
        s->hi[r] = value;
        break;
    case HI_INTR_ENBL:
        s->hi[r] = value;
        gc_update_irq(s);
        break;
    case FE_COMMAND_CONTROL:
        s->hi[r] = value;
        if (value & (1u << 16)) {
            gc_fe_start(s, s->hi[FE_COMMAND_ADDRESS]);
        } else {
            gc_fe_stop(s, NULL);
        }
        break;
    case VG_FE_COUNT:
        s->hi[r] = value;
        vg_fe_run(s, s->hi[VG_FE_ADDRESS]);
        break;
    case HI_AXI_CONFIG:
    case HI_MEMORY_COUNTER_RESET:
    case PM_POWER_CONTROLS:
    case PM_MODULE_CONTROLS:
    case PM_PULSE_EATER:
    case MC_FE_PAGE_TABLE ... MC_RA_PAGE_TABLE:
    case MC_DEBUG_MEMORY:
    case MC_BASE_RA ... MC_BASE_PE:
    case MC_BUS_CONFIG:
    case VG_FE_ADDRESS:
    case FE_COMMAND_ADDRESS:
        s->hi[r] = value;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "gc%x: write 0x%04" HWADDR_PRIx " = 0x%08x\n",
                      s->model, offset, (uint32_t)value);
        if (r < ARRAY_SIZE(s->hi)) {
            s->hi[r] = value;
        } else {
            s->state[r] = value;
        }
    }
}

static const MemoryRegionOps gc_io_ops = {
    .read = gc_io_read,
    .write = gc_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void gc_reset(DeviceState *dev)
{
    gc_core_reset(IMX6_GC(dev));
}

static void gc_realize(DeviceState *dev, Error **errp)
{
    Imx6GcState *s = IMX6_GC(dev);

    for (int i = 0; i < ARRAY_SIZE(identities); i++) {
        if (identities[i].model == s->model) {
            s->id = &identities[i];
        }
    }
    if (!s->id) {
        error_setg(errp, "no GPU core 0x%x", s->model);
        return;
    }
    memory_region_init_io(&s->io, OBJECT(s), &gc_io_ops, s, "vivante-gc",
                          0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->io);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
    s->fe_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gc_fe_run, s);
}

static const Property gc_props[] = {
    DEFINE_PROP_UINT32("model", Imx6GcState, model, 0),
};

static void gc_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Vivante GPU core";
    dc->realize = gc_realize;
    device_class_set_legacy_reset(dc, gc_reset);
    device_class_set_props(dc, gc_props);
}

static const TypeInfo gc_info = {
    .name = TYPE_IMX6_GC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Imx6GcState),
    .class_init = gc_class_init,
};

static void gc_register(void)
{
    type_register_static(&gc_info);
}
type_init(gc_register)
