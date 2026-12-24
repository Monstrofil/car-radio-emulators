/*
 * OMAP3730 GPMC with one raw NAND chip (data + spare in one backing image), the prefetch
 * engine and the Hamming / BCH ECC generators.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "system/block-backend.h"
#include "omap3.h"

#define PAGE_DATA   2048
#define PAGE_SPARE  64
#define PAGE_RAW    (PAGE_DATA + PAGE_SPARE)
#define PAGES_BLOCK 64
#define BLOCKS      2048
#define NAND_RAW    ((int64_t)PAGE_RAW * PAGES_BLOCK * BLOCKS)

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Gpmc, OMAP3_GPMC)
struct Omap3Gpmc {
    SysBusDevice parent_obj;
    MemoryRegion mmio, window;
    BlockBackend *blk;
    qemu_irq irq, drq;
    uint32_t regs[0x400 / 4];
    uint32_t id;                /* maker | device << 8 | ... */
    uint32_t nand_cs;
    /* chip */
    uint8_t cmd, status, addr[5];
    int naddr, idpos;
    uint8_t page[PAGE_RAW];
    uint32_t row, col;
    uint32_t next_row;          /* page the next cache read (31h/3Fh) puts out */
    enum { OUT_NONE, OUT_ID, OUT_STATUS, OUT_PAGE } out;
    /* prefetch */
    bool pf_run;
    uint32_t pf_left, pf_fifo;
    /* ECC */
    uint64_t bch_lo[8];         /* remainder, up to 104 bits for BCH8 */
    uint64_t bch_hi[8];
    uint32_t ham[9];
    uint32_t ecc_nib;           /* nibbles seen since the engine was enabled */
};

/* ---- chip ---- */

static void nand_load(Omap3Gpmc *s)
{
    memset(s->page, 0xff, sizeof(s->page));
    if (s->blk && s->row < PAGES_BLOCK * BLOCKS) {
        if (blk_pread(s->blk, (int64_t)s->row * PAGE_RAW, PAGE_RAW, s->page, 0) < 0) {
            qemu_log_mask(LOG_GUEST_ERROR, "nand: cannot read page %u\n", s->row);
        }
    }
}

static void nand_program(Omap3Gpmc *s)
{
    uint8_t old[PAGE_RAW];
    qemu_log_mask(LOG_UNIMP, "nand: program page %u, %02x %02x .. %02x %02x\n", s->row, s->page[0],
                  s->page[1], s->page[2048], s->page[2049]);
    if (!s->blk || s->row >= PAGES_BLOCK * BLOCKS ||
        blk_pread(s->blk, (int64_t)s->row * PAGE_RAW, PAGE_RAW, old, 0) < 0) {
        s->status |= 1;
        return;
    }
    for (int i = 0; i < PAGE_RAW; i++) {
        old[i] &= s->page[i];
    }
    if (blk_pwrite(s->blk, (int64_t)s->row * PAGE_RAW, PAGE_RAW, old, 0) < 0) {
        s->status |= 1;
    }
}

static void nand_erase(Omap3Gpmc *s)
{
    g_autofree uint8_t *ff = g_malloc(PAGE_RAW * PAGES_BLOCK);
    uint32_t block = s->row / PAGES_BLOCK;
    qemu_log_mask(LOG_UNIMP, "nand: erase block %u\n", block);
    memset(ff, 0xff, PAGE_RAW * PAGES_BLOCK);
    if (!s->blk || block >= BLOCKS ||
        blk_pwrite(s->blk, (int64_t)block * PAGES_BLOCK * PAGE_RAW,
                   PAGE_RAW * PAGES_BLOCK, ff, 0) < 0) {
        s->status |= 1;
    }
}

static bool nand_is16(Omap3Gpmc *s)
{
    return ((s->regs[(0x60 + 0x30 * s->nand_cs) / 4] >> 12) & 3) == 1;
}

static void nand_address(Omap3Gpmc *s, uint8_t v)
{
    if (s->naddr < 5) {
        s->addr[s->naddr++] = v;
    }
    if (s->cmd == 0x60) {
        s->row = s->addr[0] | s->addr[1] << 8 | s->addr[2] << 16;
    } else if (s->cmd == 0x05 || s->cmd == 0x85) {
        s->col = s->addr[0] | s->addr[1] << 8;
    } else {
        s->col = s->addr[0] | s->addr[1] << 8;
        s->row = s->addr[2] | s->addr[3] << 8 | s->addr[4] << 16;
    }
    if (nand_is16(s) && (s->cmd == 0x80 || s->cmd == 0x85)) {
        s->col *= 2;                        /* columns of a x16 part are words */
    }
}

static void nand_command(Omap3Gpmc *s, uint8_t v)
{
    if (nand_is16(s) && (v == 0x30 || v == 0xe0)) {
        s->col = (s->addr[0] | s->addr[1] << 8) * 2;
    }
    switch (v) {
    case 0xff:
        s->status = 0xe0;
        s->out = OUT_NONE;
        break;
    case 0x90: s->out = OUT_ID; s->idpos = 0; s->naddr = 0; break;
    case 0x70: s->out = OUT_STATUS; break;
    case 0x00:
        if (s->out == OUT_STATUS) {
            s->out = OUT_PAGE;          /* back to data output after a status read */
        }
        s->naddr = 0;
        break;
    case 0x05: s->naddr = 0; break;
    case 0x30:
        nand_load(s);
        s->next_row = s->row;
        s->out = OUT_PAGE;
        break;
    case 0x31:
    case 0x3f:
        s->row = s->next_row++;
        s->col = 0;
        nand_load(s);
        s->out = OUT_PAGE;
        break;
    case 0xe0: s->out = OUT_PAGE; break;
    case 0x80:
        s->naddr = 0;
        s->status &= ~1;
        s->out = OUT_NONE;
        memset(s->page, 0xff, sizeof(s->page));
        break;
    case 0x85: s->naddr = 0; break;
    case 0x10:
    case 0x15: nand_program(s); break;
    case 0x60: s->naddr = 0; s->status &= ~1; break;
    case 0xd0: nand_erase(s); break;
    case 0x23: case 0x24: case 0x2a: case 0x7a: break;  /* block lock commands */
    default:
        qemu_log_mask(LOG_UNIMP, "nand: command %02x\n", v);
    }
    if (v != 0x05 && v != 0x85 && v != 0x30 && v != 0xe0 && v != 0x10 && v != 0xd0) {
        s->cmd = v;
    } else if (v == 0x05 || v == 0x85) {
        s->cmd = v;
    }
}

static uint8_t nand_byte(Omap3Gpmc *s)
{
    switch (s->out) {
    case OUT_ID:
        return s->idpos < 4 ? s->id >> (8 * s->idpos++) : 0;
    case OUT_STATUS:
        return s->status;
    case OUT_PAGE:
        return s->col < PAGE_RAW ? s->page[s->col++] : 0xff;
    default:
        return 0xff;
    }
}

/* ---- ECC ---- */

/* g(x) for m = 13, primitive polynomial 0x201b; computed once, top term dropped. */
static uint64_t bch_g_lo[2], bch_g_hi[2];
static uint64_t bch_t_lo[2][16], bch_t_hi[2][16];      /* nibble * x^deg mod g */
static const int bch_deg[2] = { 52, 104 };

static void bch_setup(void)
{
    static uint16_t alog[8192], log_[8192];
    uint32_t x = 1;
    if (bch_g_lo[0]) {
        return;
    }
    for (int i = 0; i < 8191; i++) {
        alog[i] = x;
        log_[x] = i;
        x <<= 1;
        if (x & 0x2000) {
            x ^= 0x201b;
        }
    }
    for (int k = 0; k < 2; k++) {
        int t = k ? 8 : 4, deg = 0;
        uint16_t g[105] = { 1 };
        for (int j = 1; j < 2 * t; j += 2) {
            int r = j;
            do {                        /* multiply by (x + alpha^r) over a coset */
                for (int i = ++deg; i >= 0; i--) {
                    uint16_t v = i ? g[i - 1] : 0;
                    if (g[i]) {
                        v ^= alog[(log_[g[i]] + r) % 8191];
                    }
                    g[i] = v;
                }
                r = r * 2 % 8191;
            } while (r != j);
        }
        assert(deg == bch_deg[k]);
        for (int i = 0; i < deg; i++) {
            if (g[i] && i < 64) {
                bch_g_lo[k] |= 1ull << i;
            } else if (g[i]) {
                bch_g_hi[k] |= 1ull << (i - 64);
            }
        }
        for (int n = 0; n < 16; n++) {
            uint64_t lo = 0, hi = 0;
            for (int b = 3; b >= 0; b--) {
                bool top = k ? (hi >> 39) & 1 : (lo >> 51) & 1;
                hi = k ? ((hi << 1) | (lo >> 63)) & ((1ull << 40) - 1) : 0;
                lo = k ? lo << 1 : (lo << 1) & ((1ull << 52) - 1);
                if (top ^ ((n >> b) & 1)) {
                    lo ^= bch_g_lo[k];
                    hi ^= bch_g_hi[k];
                }
            }
            bch_t_lo[k][n] = lo;
            bch_t_hi[k][n] = hi;
        }
    }
}

static void bch_nibble(Omap3Gpmc *s, int sector, unsigned nib)
{
    int k = (s->regs[0x1f4 / 4] >> 12) & 1;
    uint64_t lo = s->bch_lo[sector], hi = s->bch_hi[sector];
    unsigned top;

    if (k) {
        top = (hi >> 36 & 15) ^ nib;
        hi = ((hi << 4) | (lo >> 60)) & ((1ull << 40) - 1);
        lo <<= 4;
    } else {
        top = (lo >> 48 & 15) ^ nib;
        lo = (lo << 4) & ((1ull << 52) - 1);
    }
    s->bch_lo[sector] = lo ^ bch_t_lo[k][top];
    s->bch_hi[sector] = hi ^ bch_t_hi[k][top];
}

static void ecc_byte(Omap3Gpmc *s, uint8_t v)
{
    uint32_t cfg = s->regs[0x1f4 / 4], sz = s->regs[0x1fc / 4];
    int sectors = ((cfg >> 4) & 7) + 1, wrap = (cfg >> 8) & 15;
    uint32_t s0 = (sz >> 12) & 0xff, s1 = (sz >> 22) & 0xff;

    if (!(cfg & 1)) {
        return;
    }
    if (!(cfg & (1 << 16))) {                   /* Hamming, 512 byte sectors assumed */
        uint32_t i = s->ecc_nib / 2, sec = i / 512, o = i % 512;
        if (sec < 9) {
            for (int b = 0; b < 8; b++) {
                if ((v >> b) & 1) {
                    uint32_t pos = (o << 3) | b;
                    s->ham[sec] ^= (pos & 0xfff) << 16 | (~pos & 0xfff);
                }
            }
        }
        s->ecc_nib += 2;
        return;
    }
    for (int h = 0; h < 2; h++) {
        uint32_t n = s->ecc_nib++, sec;
        unsigned nib = h ? v & 15 : v >> 4;
        uint32_t data = sectors * 1024;
        bool use;
        if (wrap == 0) {
            /* s0 nibbles then s1 nibbles, both processed, sector after sector */
            sec = n / MAX(s0 + s1, 1);
            use = true;
        } else if (n < data) {
            sec = n / 1024;
            use = true;
        } else if (wrap == 9) {
            /* spare without protection first, then per sector a skipped nibble and the code */
            uint32_t o = n - data - s0;
            use = n >= data + s0 && o % (s1 + 1);
            sec = o / (s1 + 1);
        } else if (n - data < s0 * sectors) {
            /* modes 6 and 11: the protected spare bytes of every sector ... */
            sec = (n - data) / s0;
            use = true;
        } else {
            /*
             * ... then the stored code of every sector. Mode 11 (read) skips one padding nibble
             * and runs the 13 code nibbles through, so a good sector ends at remainder 0.
             * Mode 6 (write) leaves the code out.
             */
            uint32_t o = n - data - s0 * sectors;
            sec = o / (s1 + 1);
            use = wrap == 11 && o % (s1 + 1);
        }
        if (use && sec < sectors) {
            bch_nibble(s, sec, nib);
        }
    }
}

static uint32_t data_read(Omap3Gpmc *s, int bytes)
{
    uint32_t v = 0;
    bool wide = nand_is16(s) && s->out != OUT_PAGE;
    for (int i = 0; i < bytes; i++) {
        uint8_t b = (wide && (i & 1)) ? 0 : nand_byte(s);
        v |= (uint32_t)b << (8 * i);
        if (s->out == OUT_PAGE) {
            ecc_byte(s, b);
        }
    }
    return v;
}

static void data_write(Omap3Gpmc *s, uint32_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) {
        uint8_t b = v >> (8 * i);
        if (s->col < PAGE_RAW) {
            s->page[s->col++] = b;
        }
        ecc_byte(s, b);
    }
}

/* ---- prefetch engine ---- */

static void pf_update(Omap3Gpmc *s)
{
    uint32_t cfg = s->regs[0x1e0 / 4], thr = (cfg >> 8) & 0x7f;
    bool ready;

    if (s->pf_run && !(cfg & 1)) {              /* read: pull from the chip */
        while (s->pf_fifo < 64 && s->pf_left) {
            s->pf_fifo++;
            s->pf_left--;
        }
    } else if (s->pf_run) {
        s->pf_fifo = MIN(64, s->pf_left);       /* write-posting: free room */
    }
    ready = s->pf_run && s->pf_fifo && (s->pf_fifo >= thr || !s->pf_left);
    if (ready) {
        s->regs[0x18 / 4] |= 1;
    }
    qemu_set_irq(s->drq, ready && (cfg & 4));
    qemu_set_irq(s->irq, !!(s->regs[0x18 / 4] & s->regs[0x1c / 4]));
}

static uint64_t win_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Gpmc *s = opaque;
    uint32_t v = data_read(s, size);
    if (s->pf_run && !(s->regs[0x1e0 / 4] & 1)) {
        s->pf_fifo -= MIN(s->pf_fifo, size);
        if (!s->pf_fifo && !s->pf_left) {
            s->pf_run = false;
            s->regs[0x18 / 4] |= 2;             /* terminal count */
            s->regs[0x1ec / 4] &= ~1;
        }
        pf_update(s);
    }
    return v;
}

static void win_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Gpmc *s = opaque;
    data_write(s, v, size);
    if (s->pf_run && (s->regs[0x1e0 / 4] & 1)) {
        s->pf_left -= MIN(s->pf_left, size);
        if (!s->pf_left) {
            s->pf_run = false;
            s->regs[0x18 / 4] |= 2;
            s->regs[0x1ec / 4] &= ~1;
        }
        pf_update(s);
    }
}

static const MemoryRegionOps win_ops = {
    .read = win_read, .write = win_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void map_window(Omap3Gpmc *s, int cs)
{
    uint32_t c7 = s->regs[(0x78 + 0x30 * cs) / 4];
    if (cs != s->nand_cs) {
        return;
    }
    memory_region_set_enabled(&s->window, false);
    if (c7 & 0x40) {
        memory_region_set_address(&s->window, (hwaddr)(c7 & 0x3f) << 24);
        memory_region_set_enabled(&s->window, true);
    }
}

/* ---- registers ---- */

static uint64_t gpmc_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Gpmc *s = opaque;
    int cs, sec;

    if (a >= 0x60 && a < 0x60 + 0x30 * 8) {
        cs = (a - 0x60) / 0x30;
        if ((a - 0x60) % 0x30 >= 0x24) {        /* NAND_DATA */
            return cs == s->nand_cs ? data_read(s, size) : 0xffffffff >> (32 - 8 * size);
        }
    }
    if (a >= 0x240 && a < 0x2c0) {
        sec = (a - 0x240) / 0x10;
        switch (a & 0xc) {
        case 0x0: return (uint32_t)s->bch_lo[sec];
        case 0x4: return s->bch_lo[sec] >> 32;
        case 0x8: return (uint32_t)s->bch_hi[sec];
        case 0xc: return s->bch_hi[sec] >> 32;
        }
    }
    switch (a) {
    case 0x00: return 0x50;
    case 0x14: return 1;
    case 0x54: return 0xf00 | 1;                /* WAIT pins ready, write buffer empty */
    case 0x1f0:
        return (s->pf_run ? MIN(s->pf_fifo, 0x7f) << 24 | (s->pf_left & 0x3fff) : 0) |
               (s->pf_run && s->pf_fifo >= ((s->regs[0x1e0 / 4] >> 8) & 0x7f) ? 1 << 16 : 0);
    case 0x200 ... 0x220: return s->ham[(a - 0x200) / 4];
    }
    return s->regs[a / 4 & 0xff];
}

static void gpmc_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Gpmc *s = opaque;

    if (a >= 0x60 && a < 0x60 + 0x30 * 8) {
        int cs = (a - 0x60) / 0x30, r = (a - 0x60) % 0x30;
        if (r >= 0x1c) {
            if (cs == s->nand_cs) {
                switch (r & ~3) {
                case 0x1c: nand_command(s, v); break;
                case 0x20: nand_address(s, v); break;
                case 0x24: data_write(s, v, size); break;
                }
            }
            return;
        }
        s->regs[a / 4] = v;
        if (r == 0x18) {
            map_window(s, cs);
        }
        return;
    }
    switch (a) {
    case 0x18: s->regs[a / 4] &= ~v; break;
    case 0x1ec:
        s->regs[a / 4] = v & 1;
        s->pf_run = v & 1;
        s->pf_left = s->regs[0x1e4 / 4] & 0x3fff;
        s->pf_fifo = 0;
        break;
    case 0x1f8:                                 /* ECC_CONTROL: bit 8 clears */
        s->regs[a / 4] = v & 0xf;
        if (v & 0x100) {
            memset(s->ham, 0, sizeof(s->ham));
            memset(s->bch_lo, 0, sizeof(s->bch_lo));
            memset(s->bch_hi, 0, sizeof(s->bch_hi));
            s->ecc_nib = 0;
        }
        break;
    case 0x1f4:
        if ((v & 1) && !(s->regs[a / 4] & 1)) {
            s->ecc_nib = 0;
            int wrap = (v >> 8) & 15;
            if ((v & (1 << 16)) && wrap && wrap != 6 && wrap != 9 && wrap != 11) {
                qemu_log_mask(LOG_UNIMP, "gpmc: BCH wrap mode %d, sizes %08x\n",
                              wrap, s->regs[0x1fc / 4]);
            }
        }
        s->regs[a / 4] = v;
        break;
    default:
        if (a < 0x400) {
            s->regs[a / 4] = v;
        }
    }
    pf_update(s);
}

static Omap3RegKind gpmc_kind(hwaddr a)
{
    if (a >= 0x60 && a < 0x60 + 0x30 * 8 && (a - 0x60) % 0x30 >= 0x1c) {
        return OMAP3_REG_DATA;                  /* command, address and data of a NAND */
    }
    return a == 0x18 ? OMAP3_REG_ONES : OMAP3_REG_WORD;
}

OMAP3_REG_OPS(gpmc);

static void gpmc_reset(DeviceState *dev)
{
    Omap3Gpmc *s = OMAP3_GPMC(dev);
    memset(s->regs, 0, sizeof(s->regs));
    /* what the boot ROM leaves behind for the NAND chip select */
    s->regs[(0x60 + 0x30 * s->nand_cs) / 4] = 0x1800;
    s->regs[(0x78 + 0x30 * s->nand_cs) / 4] = 0xf48;
    map_window(s, s->nand_cs);
    s->status = 0xe0;
    s->out = OUT_NONE;
    s->pf_run = false;
    pf_update(s);
}

static void gpmc_realize(DeviceState *dev, Error **errp)
{
    Omap3Gpmc *s = OMAP3_GPMC(dev);

    bch_setup();
    if (s->blk) {
        if (blk_getlength(s->blk) < NAND_RAW) {
            error_setg(errp, "NAND image must hold %" PRId64 " bytes (data and spare)", NAND_RAW);
            return;
        }
        blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ |
                     (blk_supports_write_perm(s->blk) ? BLK_PERM_WRITE : 0),
                     BLK_PERM_ALL, errp);
    }
    memory_region_init_io(&s->window, OBJECT(s), &win_ops, s, "gpmc-nand", 16 * MiB);
    s->window.disable_reentrancy_guard = true;       /* SDMA reads it from register writes */
    memory_region_add_subregion_overlap(get_system_memory(), 0, &s->window, 1);
    memory_region_set_enabled(&s->window, false);
}

static void gpmc_init(Object *obj)
{
    Omap3Gpmc *s = OMAP3_GPMC(obj);
    memory_region_init_io(&s->mmio, obj, &gpmc_ops, s, TYPE_OMAP3_GPMC, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->drq, "dma", 1);
}

static const Property gpmc_props[] = {
    DEFINE_PROP_DRIVE("drive", Omap3Gpmc, blk),
    DEFINE_PROP_UINT32("nand-id", Omap3Gpmc, id, 0x9590ba2c),
    DEFINE_PROP_UINT32("nand-cs", Omap3Gpmc, nand_cs, 0),
};

static void gpmc_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = gpmc_realize;
    device_class_set_legacy_reset(dc, gpmc_reset);
    dc->vmsd = &cmc_no_vmstate;
    device_class_set_props(dc, gpmc_props);
}

static const TypeInfo omap3_gpmc_types[] = {
    { .name = TYPE_OMAP3_GPMC, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Gpmc), .instance_init = gpmc_init,
      .class_init = gpmc_class_init },
};
DEFINE_TYPES(omap3_gpmc_types)
