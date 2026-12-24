/*
 * i.MX6 CAAM (crypto accelerator): two job rings and the random number
 * generator. QEMU's SoC model has the secure memory, as plain RAM.
 *
 * Ciphers and hashes are not modelled. A descriptor that needs them ends with
 * a DECO error and is logged; the kernel's self test then rejects the CAAM
 * version of the algorithm and uses its software version.
 *
 * Source: the CAAM driver in Freescale's GPL kernel 3.0.35.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "qom/object.h"
#include "dma_ram.h"

#define TYPE_IMX6_CAAM "imx6-caam"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6CaamState, IMX6_CAAM)

#define RINGS 2

enum {      /* of a job ring page */
    IRBA_LO = 0x04 / 4, IRS = 0x0c / 4, IRSA = 0x14 / 4, IRJA = 0x1c / 4,
    ORBA_LO = 0x24 / 4, ORS = 0x2c / 4, ORJR = 0x34 / 4, ORSF = 0x3c / 4,
    JRINT = 0x4c / 4, JRCFG_HI = 0x50 / 4, JRCFG_LO = 0x54 / 4,
    IRRI = 0x5c / 4, ORWI = 0x64 / 4, JRCR = 0x6c / 4, RING_REGS = 0x70 / 4,
};

typedef struct CaamRing {
    uint32_t regs[RING_REGS];
    uint32_t waiting;                   /* jobs added and not yet taken */
    QEMUTimer *more;
    qemu_irq irq;
} CaamRing;

struct Imx6CaamState {
    SysBusDevice parent_obj;
    MemoryRegion io;
    uint32_t mcr;
    uint32_t rng[0x100 / 4];
    CaamRing ring[RINGS];
};

#define RING_SIZE_MASK  0x3ff           /* the size registers have 10 bits */
#define MCR_RESETS      0x90000000      /* SWRST, DMA_RST: clear themselves */

/* what is done before the main loop gets a turn, and the break after it */
#define TURN_JOBS       16
#define TURN_BYTES      (1 << 20)
#define TURN_NS         100000

#define STATUS_DECO_INVALID_COMMAND 0x40000004

/* ---- descriptors ---- */

typedef struct CaamJob {
    uint32_t desc[64];
    unsigned len;
    uint32_t seq_out, seq_out_len;
    bool rng;                           /* class 1 operation is the RNG */
    uint32_t *bytes;                    /* counts what has been written */
} CaamJob;

static void read_words(uint32_t addr, uint32_t *w, unsigned n)
{
    ram_read(addr, w, n * 4);
    for (unsigned i = 0; i < n; i++) {
        w[i] = le32_to_cpu(w[i]);
    }
}

static uint32_t unsupported(uint32_t cmd, unsigned at)
{
    qemu_log_mask(LOG_UNIMP, "caam: descriptor command 0x%08x\n", cmd);
    return STATUS_DECO_INVALID_COMMAND | at << 8;
}

static void store_random(uint32_t addr, uint32_t len)
{
    uint8_t buf[256];

    while (len) {
        uint32_t n = MIN(len, sizeof(buf));

        qemu_guest_getrandom_nofail(buf, n);
        ram_write(addr, buf, n);
        addr += n;
        len -= n;
    }
}

/* Runs the commands behind the header. 0, or the error status of the job */
static uint32_t run_commands(CaamJob *job, const uint32_t *d, unsigned i,
                             unsigned len)
{
    while (i < len) {
        unsigned at = i;
        uint32_t cmd = d[i++], n;

        switch (cmd >> 27) {
        case 0x02: /* LOAD */
            /* immediate data for a control register: no effect here */
            if (((cmd >> 25) & 3) == 3 && ((cmd >> 16) & 0x7f) == 6) {
                break;                  /* DECO control carries no data */
            }
            if (!(cmd & (1u << 23))) {
                return unsupported(cmd, at);
            }
            i += DIV_ROUND_UP(cmd & 0xff, 4);
            break;
        case 0x0d: /* SEQ FIFO STORE */
            n = cmd & 0xffff;
            if (((cmd >> 16) & 0x3f) != 0x34 || !job->rng ||
                (cmd & (1u << 22)) || n > job->seq_out_len) {
                return unsupported(cmd, at);
            }
            store_random(job->seq_out, n);
            *job->bytes += n;
            job->seq_out += n;
            job->seq_out_len -= n;
            break;
        case 0x10: /* OPERATION */
            if (((cmd >> 24) & 7) != 2 || ((cmd >> 16) & 0xff) != 0x50) {
                return unsupported(cmd, at);
            }
            job->rng = true;
            break;
        case 0x14: /* JUMP: wait for class 1, then go to the next command */
            if ((cmd & 0x01ffffff) != 1) {
                return unsupported(cmd, at);
            }
            break;
        case 0x1f: /* SEQ OUT PTR */
            if (cmd & 0x01e00000) {
                return unsupported(cmd, at);
            }
            if (i == len) {
                return unsupported(cmd, at);    /* the address is missing */
            }
            job->seq_out = d[i++];
            job->seq_out_len = cmd & 0xffff;
            break;
        default:
            return unsupported(cmd, at);
        }
    }
    return 0;
}

static uint32_t run_job(uint32_t addr, uint32_t *bytes)
{
    CaamJob job = { .bytes = bytes };
    uint32_t hdr, shared[64], status;
    unsigned start = 1, shlen = 0;

    read_words(addr, &hdr, 1);
    job.len = hdr & 0x7f;
    if (hdr >> 27 != 0x16 || job.len > 64) {
        return unsupported(hdr, 0);
    }
    read_words(addr, job.desc, job.len);
    if (hdr & 0x1000) {                 /* has a shared descriptor */
        read_words(job.desc[1], shared, 1);
        shlen = shared[0] & 0x3f;
        read_words(job.desc[1], shared, shlen);
        start = 2;
    } else if ((hdr >> 16) & 0x3f) {
        start = (hdr >> 16) & 0x3f;
    }
    if (shlen && !(hdr & 0x800)) {
        status = run_commands(&job, shared, 1, shlen);
        return status ?: run_commands(&job, job.desc, start, job.len);
    }
    status = run_commands(&job, job.desc, start, job.len);
    return status ?: run_commands(&job, shared, 1, shlen);
}

/* ---- job rings ---- */

static void ring_update_irq(CaamRing *r)
{
    qemu_set_irq(r->irq, (r->regs[JRINT] & 1) && !(r->regs[JRCFG_LO] & 1));
}

static void ring_run(CaamRing *r)
{
    uint32_t bytes = 0;

    for (int n = 0; r->waiting && r->regs[IRS] && r->regs[ORSF] < r->regs[ORS];
         n++) {
        uint32_t addr, out[2];

        if (n == TURN_JOBS || bytes > TURN_BYTES) {
            timer_mod(r->more,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TURN_NS);
            break;
        }
        r->waiting--;
        read_words(r->regs[IRBA_LO] + r->regs[IRRI] * 4, &addr, 1);
        r->regs[IRRI] = (r->regs[IRRI] + 1) % r->regs[IRS];
        out[0] = cpu_to_le32(addr);
        out[1] = cpu_to_le32(run_job(addr, &bytes));
        ram_write(r->regs[ORBA_LO] + r->regs[ORWI] * 8, out, 8);
        r->regs[ORWI] = (r->regs[ORWI] + 1) % r->regs[ORS];
        r->regs[ORSF]++;
        r->regs[JRINT] |= 1;
    }
    ring_update_irq(r);
}

static void ring_more(void *opaque)
{
    ring_run(opaque);
}

static void ring_reset(CaamRing *r)
{
    timer_del(r->more);
    r->waiting = 0;
    memset(r->regs, 0, sizeof(r->regs));
    ring_update_irq(r);
}

static uint64_t ring_read(CaamRing *r, unsigned reg)
{
    switch (reg) {
    case IRSA:
        return r->regs[IRS] - r->waiting;
    case JRCR:
        return 0;
    case IRBA_LO: case IRS: case ORBA_LO: case ORS: case ORSF: case JRINT:
    case JRCFG_HI: case JRCFG_LO: case IRRI: case ORWI:
        return r->regs[reg];
    default:
        qemu_log_mask(LOG_UNIMP, "caam: read of job ring 0x%x\n", reg * 4);
        return 0;
    }
}

static void ring_write(CaamRing *r, unsigned reg, uint32_t v)
{
    switch (reg) {
    case IRJA:
        r->waiting = MIN((uint64_t)r->waiting + v, r->regs[IRS]);
        ring_run(r);
        break;
    case ORJR:
        r->regs[ORSF] -= MIN(v, r->regs[ORSF]);
        ring_run(r);                    /* there is room again */
        break;
    case JRINT:
        r->regs[JRINT] &= ~v;
        ring_update_irq(r);
        break;
    case JRCR:
        if (v & 1) {
            /* the first write flushes, the second one resets */
            if ((r->regs[JRINT] & 0xc) == 0x8) {
                r->regs[JRINT] = 0;
                r->regs[IRRI] = r->regs[ORWI] = r->regs[ORSF] = 0;
                r->waiting = 0;
            } else {
                r->regs[JRINT] = 0x8;
            }
            ring_update_irq(r);
        }
        break;
    case JRCFG_LO:
        r->regs[reg] = v;
        ring_update_irq(r);
        break;
    case IRS: case ORS:
        r->regs[reg] = v & RING_SIZE_MASK;
        r->waiting = MIN(r->waiting, r->regs[IRS]);
        break;
    case IRBA_LO: case ORBA_LO: case JRCFG_HI:
        r->regs[reg] = v;
        break;
    case IRBA_LO - 1: case ORBA_LO - 1:
        if (!v) {
            break;                      /* upper address half */
        }
        /* fall through */
    default:
        qemu_log_mask(LOG_UNIMP, "caam: write of job ring 0x%x = 0x%08x\n",
                      reg * 4, v);
    }
}

/* ---- registers ---- */

static uint64_t caam_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6CaamState *s = opaque;
    unsigned page = offset >> 12, reg = (offset & 0xfff) / 4;

    if ((offset & 0xfff) >= 0xf00) {    /* the same in all pages */
        switch (offset & 0xfff) {
        case 0xfa0: case 0xfa4:
        case 0xfa8: case 0xfac:         /* CTPR: no queue interface */
            return 0;
        case 0xfe8:
            return 0;
        case 0xfec:                     /* CHAVID: RNG 4, MD up to SHA-256 */
            return 4 << 16 | 0 << 12 | 1 << 4 | 3;
        case 0xff0:                     /* CHANUM: one DECO */
            return 1 << 24;
        case 0xff4:                     /* one RNG, MD, ARC4, DES and AES */
            return 0x11111;
        case 0xff8:                     /* CAAMVID, as i.MX6Q boot logs say */
            return 0x0a160100;
        case 0xffc:
            return 0x00000100;
        }
    } else if (page >= 1 && page <= RINGS && reg < RING_REGS) {
        return ring_read(&s->ring[page - 1], reg);
    } else if (offset == 0x004) {
        return s->mcr;
    } else if (offset >= 0x600 && offset < 0x700) {
        return s->rng[(offset - 0x600) / 4];
    }
    qemu_log_mask(LOG_UNIMP, "caam: read 0x%04" HWADDR_PRIx "\n", offset);
    return 0;
}

static void caam_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Imx6CaamState *s = opaque;
    unsigned page = offset >> 12, reg = (offset & 0xfff) / 4;

    if (page >= 1 && page <= RINGS && reg < RING_REGS) {
        ring_write(&s->ring[page - 1], reg, value);
    } else if (offset == 0x004) {
        s->mcr = value & ~MCR_RESETS;
        for (int i = 0; (value & MCR_RESETS) && i < RINGS; i++) {
            ring_reset(&s->ring[i]);
        }
    } else if (offset >= 0x600 && offset < 0x700) {
        s->rng[(offset - 0x600) / 4] = value;   /* RNG self test limits */
    } else {
        qemu_log_mask(LOG_UNIMP, "caam: write 0x%04" HWADDR_PRIx " = 0x%08x\n",
                      offset, (uint32_t)value);
    }
}

static const MemoryRegionOps caam_ops = {
    .read = caam_read,
    .write = caam_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void caam_reset(DeviceState *dev)
{
    Imx6CaamState *s = IMX6_CAAM(dev);

    s->mcr = 0;
    memset(s->rng, 0, sizeof(s->rng));
    for (int i = 0; i < RINGS; i++) {
        ring_reset(&s->ring[i]);
    }
}

static void caam_realize(DeviceState *dev, Error **errp)
{
    Imx6CaamState *s = IMX6_CAAM(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->io, OBJECT(s), &caam_ops, s, "caam", 0x10000);
    sysbus_init_mmio(sbd, &s->io);
    for (int i = 0; i < RINGS; i++) {
        sysbus_init_irq(sbd, &s->ring[i].irq);
        s->ring[i].more = timer_new_ns(QEMU_CLOCK_VIRTUAL, ring_more,
                                       &s->ring[i]);
    }
}

static void caam_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "i.MX6 crypto accelerator (random numbers only)";
    dc->realize = caam_realize;
    device_class_set_legacy_reset(dc, caam_reset);
}

static const TypeInfo caam_info = {
    .name = TYPE_IMX6_CAAM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Imx6CaamState),
    .class_init = caam_class_init,
};

static void caam_register(void)
{
    type_register_static(&caam_info);
}
type_init(caam_register)
