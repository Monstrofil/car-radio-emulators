/*
 * i.MX6 raw NAND path: APBH DMA, GPMI and the BCH ECC unit.
 *
 * The three blocks are one device here because a NAND access is one DMA
 * chain that runs through all of them. Offsets and bits follow the i.MX6
 * Dual/Quad reference manual, chapters APBH, GPMI and BCH.
 *
 * A chain runs to its end when the guest writes the channel semaphore.
 * The BCH unit computes true parity when it writes, and corrects up to the
 * number of wrong bits of its layout when it reads. The emulated array makes no
 * errors of its own, but the dump of a real chip has them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/sysbus.h"
#include "system/dma.h"
#include "bch_ecc.h"
#include "nand_onfi.h"
#include "imx6_gpmi.h"
#include "dma_ram.h"

#define SFTRST  0x80000000u
#define CLKGATE 0x40000000u

/* Registers come in groups of four: value, set, clear, toggle */
#define REG(offset) ((offset) >> 4)

enum {
    APBH_CTRL0 = REG(0x00), APBH_CTRL1 = REG(0x10), APBH_CTRL2 = REG(0x20),
    APBH_CHANNEL = REG(0x30), APBH_DEVSEL = REG(0x40),
    APBH_VERSION = REG(0x800),
};
#define APBH_CHANNELS 16
/*
 * A chain may be a ring, so it runs in turns. One ends after so many
 * descriptors, or when the chip and its bus would have worked that long; the
 * next one begins when they would be done.
 */
#define TURN_COMMANDS   64
#define TURN_NS         1000000
#define PAUSE_NS        100000  /* at least */
#define BYTE_NS         25      /* on the bus */
/*
 * The work of the host for a page of a strong code is longer than its bus time,
 * so it counts as well: per byte, ns for each parity byte of the chunk above
 * the first 26 (the bus time covers those), and ns for 16 steps of a
 * correction.
 */
#define PARITY_FREE     26
#define PARITY_NS       1
#define CORRECT_NS      64
#define MAX_CYCLES      16      /* command and address bytes in one transfer */
#define CH_CURCMDAR 0
#define CH_NXTCMDAR 1
#define CH_CMD      2
#define CH_BAR      3
#define CH_SEMA     4

enum {
    GPMI_CTRL0 = REG(0x00), GPMI_COMPARE = REG(0x10), GPMI_ECCCTRL = REG(0x20),
    GPMI_ECCCOUNT = REG(0x30), GPMI_PAYLOAD = REG(0x40),
    GPMI_AUXILIARY = REG(0x50), GPMI_CTRL1 = REG(0x60),
    GPMI_TIMING0 = REG(0x70), GPMI_TIMING1 = REG(0x80),
    GPMI_TIMING2 = REG(0x90), GPMI_DATA = REG(0xa0), GPMI_STAT = REG(0xb0),
    GPMI_DEBUG = REG(0xc0), GPMI_VERSION = REG(0xd0),
    GPMI_READ_DDR_DLL = REG(0x100), GPMI_WRITE_DDR_DLL = REG(0x110),
};

enum {
    BCH_CTRL = REG(0x00), BCH_STATUS0 = REG(0x10), BCH_MODE = REG(0x20),
    BCH_LAYOUTSELECT = REG(0x70), BCH_LAYOUTS = REG(0x80),
    BCH_VERSION = REG(0x160),
};

struct Imx6GpmiState {
    SysBusDevice parent_obj;

    MemoryRegion apbh_io, gpmi_io, bch_io;
    qemu_irq apbh_irq, gpmi_irq, bch_irq;
    NandOnfiState *nand;

    uint32_t apbh[REG(0x810)];
    uint32_t chan[APBH_CHANNELS][5];
    uint32_t gpmi[REG(0x130)];
    uint32_t bch[REG(0x170)];
    uint32_t pending, filled;           /* transfer under way */
    unsigned spent;                     /* ns of work in this turn */
    bool told_cycles, told_count;
    unsigned told_wrong;                /* lines about chunks */
    QEMUTimer *more;                    /* a long chain goes on */
    uint32_t chains;                    /* on which channels */
    int64_t due[APBH_CHANNELS];         /* and when */
    int64_t booked;                     /* all work until now ends here */
    unsigned first;                     /* whose turn comes first */
    uint32_t held;                      /* these wait for a gate or freeze */
    uint8_t buf[0x10000];
};

static void update_irq(Imx6GpmiState *s)
{
    uint32_t c1 = s->apbh[APBH_CTRL1], b = s->bch[BCH_CTRL];

    qemu_set_irq(s->apbh_irq, (c1 & c1 >> 16 & 0xffff) != 0);
    qemu_set_irq(s->bch_irq, (b & 1) && (b & 0x100));
    qemu_set_irq(s->gpmi_irq, 0);
}

/* The new value of a register group after a write to one of its words */
static uint32_t sct(uint32_t old, hwaddr offset, uint32_t value)
{
    switch (offset & 0xc) {
    case 0x0:
        return value;
    case 0x4:
        return old | value;
    case 0x8:
        return old & ~value;
    default:
        return old ^ value;
    }
}

static void copy_bits(uint8_t *dst, size_t dbit, const uint8_t *src,
                      size_t sbit, size_t n)
{
    if (!(dbit % 8) && !(sbit % 8) && !(n % 8)) {
        memcpy(dst + dbit / 8, src + sbit / 8, n / 8);
        return;
    }
    while (n) {
        unsigned step = 1, value = src[sbit / 8] >> (sbit % 8);

        if (n >= 8 && !(dbit % 8)) {    /* a whole byte at once */
            step = 8;
            if (sbit % 8) {
                value |= src[sbit / 8 + 1] << (8 - sbit % 8);
            }
            dst[dbit / 8] = value;
        } else {
            dst[dbit / 8] = (dst[dbit / 8] & ~(1u << dbit % 8)) |
                            (value & 1) << dbit % 8;
        }
        dbit += step;
        sbit += step;
        n -= step;
    }
}

typedef struct {
    unsigned chunks, meta, page;        /* chunks counts chunk 0 */
    unsigned size0, sizen;              /* data bytes */
    unsigned ecc0, eccn, m0, mn;
} Layout;

static Layout get_layout(Imx6GpmiState *s, unsigned cs)
{
    unsigned sel = s->bch[BCH_LAYOUTSELECT] >> (cs * 2) & 3;
    uint32_t l0 = s->bch[BCH_LAYOUTS + sel * 2];
    uint32_t l1 = s->bch[BCH_LAYOUTS + sel * 2 + 1];

    return (Layout) {
        .chunks = (l0 >> 24) + 1,
        .meta = l0 >> 16 & 0xff,
        .ecc0 = (l0 >> 11 & 0x1f) * 2,
        .m0 = l0 & 0x400 ? 14 : 13,
        .size0 = (l0 & 0x3ff) * 4,
        .page = l1 >> 16,
        .eccn = (l1 >> 11 & 0x1f) * 2,
        .mn = l1 & 0x400 ? 14 : 13,
        .sizen = (l1 & 0x3ff) * 4,
    };
}

static bool layout_ok(const Layout *l)
{
    if (l->ecc0 <= 40 && l->eccn <= 40 && l->page <= 0x4000 &&
        l->size0 <= 2048 && l->sizen <= 2048 &&
        l->meta + l->size0 + (l->chunks - 1) * l->sizen <= l->page) {
        return true;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "bch: page layout out of range\n");
    return false;
}

static unsigned zero_bits(const uint8_t *p, unsigned bits, unsigned enough)
{
    unsigned zeros = 0;

    for (unsigned i = 0; i < bits && zeros < enough; i += 8) {
        unsigned mask = bits - i < 8 ? (1u << (bits - i)) - 1 : 0xff;

        zeros += ctpop8(~p[i / 8] & mask);
    }
    return zeros;
}

/*
 * One page through the BCH unit; returns the time to charge for it.
 *
 * STATUS0 describes the last page only. An erased chunk is one with no more
 * zero bits, parity included, than BCH_MODE allows. It is not decoded and
 * goes to memory as it was read, as an uncorrectable one does.
 */
static unsigned bch_page(Imx6GpmiState *s, bool encode)
{
    uint32_t ctrl0 = s->gpmi[GPMI_CTRL0], ecc = s->gpmi[GPMI_ECCCTRL];
    unsigned mask = ecc & 0x1ff, threshold = s->bch[BCH_MODE] & 0xff;
    unsigned count = encode ? s->gpmi[GPMI_ECCCOUNT] & 0xffff : ctrl0 & 0xffff;
    Layout l = get_layout(s, ctrl0 >> 20 & 7);
    uint32_t payload = s->gpmi[GPMI_PAYLOAD], aux = s->gpmi[GPMI_AUXILIARY];
    uint32_t status0;
    g_autofree uint8_t *raw = NULL;
    size_t bit = 0;
    unsigned done = 0, ns;
    bool all_ones = true;

    if (!layout_ok(&l)) {
        return count * BYTE_NS;
    }
    if (count != l.page && (encode || mask == 0x1ff) && !s->told_count) {
        qemu_log_mask(LOG_GUEST_ERROR, "bch: %s of %u bytes, the layout has "
                      "%u\n", encode ? "write" : "read", count, l.page);
        s->told_count = true;
    }
    /* handle and chip select; the lowest byte says what a read found */
    status0 = (ecc >> 16 & 0xfff) << 20 | (ctrl0 >> 20 & 7) << 16;
    raw = g_malloc(l.page + 16);
    memset(raw, 0xff, l.page + 16);
    if (!encode) {                      /* a shorter count: fewer chunks */
        l.page = MIN(l.page, count);
        nand_onfi_read(s->nand, raw, l.page);
    } else if (mask != 0x1ff) {
        qemu_log_mask(LOG_UNIMP, "bch: encode with buffer mask 0x%x\n", mask);
    }
    ns = l.page * BYTE_NS;

    for (unsigned i = 0; i < l.chunks; i++) {
        uint8_t msg[256 + 2048], parity[80] = { 0 };
        unsigned meta = i ? 0 : l.meta, size = i ? l.sizen : l.size0;
        unsigned t = i ? l.eccn : l.ecc0, m = i ? l.mn : l.m0;
        unsigned len = meta + size;
        const BchCode *code = t ? bch_code(m, t) : NULL;
        unsigned pbits = code ? bch_parity_bits(code) : 0;

        if (bit + len * 8 + pbits > l.page * 8) {
            if (i && !encode && mask == 0x100) {
                break;                  /* only the metadata was wanted */
            }
            qemu_log_mask(LOG_GUEST_ERROR, "bch: layout exceeds the page\n");
            break;
        }
        if (pbits / 8 > PARITY_FREE) {
            ns += (len + pbits / 8) * (pbits / 8 - PARITY_FREE) * PARITY_NS;
        }
        if (encode) {
            if (meta) {
                ram_read(aux, msg, meta);
            }
            ram_read(payload + done, msg + meta, size);
            copy_bits(raw, bit, msg, 0, len * 8);
            if (code) {
                bch_encode(code, msg, len, parity);
                copy_bits(raw, bit + len * 8, parity, 0, pbits);
            }
        } else {
            uint8_t status = 0;

            copy_bits(msg, 0, raw, bit, len * 8);
            copy_bits(parity, 0, raw, bit + len * 8, pbits);
            all_ones = all_ones && !zero_bits(msg, len * 8, 1);
            if (code && zero_bits(msg, len * 8, threshold + 1) +
                zero_bits(parity, pbits, threshold + 1) <= threshold) {
                status = 0xff;
            } else if (code) {
                unsigned steps;
                int wrong = bch_decode(code, msg, len, parity, &steps);

                ns += steps / 16 * CORRECT_NS;
                status = wrong < 0 ? 0xfe : wrong;
                if (wrong < 0) {
                    status0 |= 1u << 2;         /* UNCORRECTABLE */
                    if (s->told_wrong < 200) {
                        qemu_log_mask(LOG_GUEST_ERROR, "bch: page 0x%x chunk "
                                      "%u: more than %u wrong bits%s\n",
                                      nand_onfi_row(s->nand), i, t,
                                      ++s->told_wrong < 200 ? "" :
                                      "; no more of these lines");
                    }
                } else if (wrong) {
                    status0 |= 1u << 3;         /* CORRECTED */
                }
            }
            if (!i) {
                status0 |= status << 8;         /* STATUS_BLK0 */
            }
            if (meta) {
                ram_write(aux, msg, meta);
            }
            if (mask == 0x1ff) {
                ram_write(payload + done, msg + meta, size);
            }
            /* one status byte per chunk, after the metadata, word aligned */
            ram_write(aux + ROUND_UP(l.meta, 4) + i, &status, 1);
        }
        done += size;
        bit += len * 8 + pbits;
    }
    if (encode) {
        nand_onfi_write(s->nand, raw, l.page);
    } else if (bit && all_ones) {
        status0 |= 1u << 4;                     /* ALLONES */
    }
    s->bch[BCH_STATUS0] = status0;
    s->bch[BCH_CTRL] |= 1;              /* COMPLETE_IRQ */
    return ns;
}

/* All bytes of a write are there: hand them to the chip. */
static void gpmi_send(Imx6GpmiState *s)
{
    uint32_t ctrl0 = s->gpmi[GPMI_CTRL0];
    unsigned line = ctrl0 >> 17 & 3;

    if (line == 0) {
        nand_onfi_write(s->nand, s->buf, s->filled);
        return;
    }
    if (s->filled > MAX_CYCLES) {
        if (!s->told_cycles) {
            qemu_log_mask(LOG_GUEST_ERROR, "gpmi: %u command and address "
                          "bytes in one transfer: refused\n", s->filled);
            s->told_cycles = true;
        }
        return;
    }
    for (uint32_t i = 0; i < s->filled; i++) {
        if (line == 1) {
            nand_onfi_command(s->nand, s->buf[i]);
            if (ctrl0 & (1u << 16)) {           /* ADDRESS_INCREMENT */
                line = 2;
            }
        } else {
            nand_onfi_address(s->nand, s->buf[i]);
        }
    }
    /* the next transfer comes when the chip is ready again */
    s->spent += nand_onfi_ready(s->nand);
}

/* The PIO words of a DMA descriptor start a transfer, without the RUN bit. */
static void gpmi_run(Imx6GpmiState *s)
{
    uint32_t ctrl0 = s->gpmi[GPMI_CTRL0];
    unsigned mode = ctrl0 >> 24 & 3, line = ctrl0 >> 17 & 3;

    s->gpmi[GPMI_CTRL0] &= ~(1u << 29);
    s->filled = s->pending = 0;
    if ((ctrl0 >> 20 & 7) != 0) {
        qemu_log_mask(LOG_UNIMP, "gpmi: chip select %u has no chip\n",
                      ctrl0 >> 20 & 7);
        return;
    }
    switch (mode) {
    case 0:                             /* write */
    case 1:                             /* read */
        if ((s->gpmi[GPMI_ECCCTRL] & (1u << 12)) && line == 0) {
            s->spent += bch_page(s, mode == 0); /* it does its own DMA */
        } else {
            s->pending = ctrl0 & 0xffff;
        }
        break;
    case 3:                             /* wait for ready: always is */
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "gpmi: command mode %u\n", mode);
    }
}

/*
 * The DMA moves data for the transfer that is under way. The data may come
 * with the descriptor that started it, or with later ones.
 */
static void gpmi_dma(Imx6GpmiState *s, uint32_t addr, uint32_t len,
                     bool to_memory)
{
    bool reading = (s->gpmi[GPMI_CTRL0] >> 24 & 3) == 1;

    if (s->gpmi[GPMI_ECCCTRL] & (1u << 12)) {
        return;                         /* no requests: the BCH moves it */
    }
    if (len > s->pending || to_memory != reading) {
        qemu_log_mask(LOG_GUEST_ERROR, "gpmi: DMA of %u bytes, transfer has "
                      "%u left\n", len, s->pending);
        len = to_memory == reading ? s->pending : 0;
    }
    s->pending -= len;
    s->spent += len * BYTE_NS;
    if (to_memory) {
        nand_onfi_read(s->nand, s->buf, len);
        ram_write(addr, s->buf, len);
    } else {
        ram_read(addr, s->buf + s->filled, len);
        s->filled += len;
        if (!s->pending) {
            gpmi_send(s);
            s->filled = 0;
        }
    }
}

/* Reset, or its clock is off, or frozen */
static bool apbh_held(Imx6GpmiState *s, unsigned n)
{
    return s->apbh[APBH_CTRL0] & (SFTRST | CLKGATE | 1u << n) ||
           s->apbh[APBH_CHANNEL] & (1u << n);
}

/* the timer runs for the channel that is due first */
static void apbh_arm(Imx6GpmiState *s)
{
    int64_t next = INT64_MAX;

    for (unsigned n = 0; n < APBH_CHANNELS; n++) {
        if (s->chains & (1u << n)) {
            next = MIN(next, s->due[n]);
        }
    }
    if (next == INT64_MAX) {
        timer_del(s->more);
    } else {
        timer_mod(s->more, next);
    }
}

static void apbh_wait(Imx6GpmiState *s, unsigned n, int64_t until)
{
    s->chains |= 1u << n;
    s->due[n] = until;
    apbh_arm(s);
}

/*
 * All channels share one bus and one BCH unit. What a turn of any of them did
 * is booked for the time that the hardware would take, and no turn starts more
 * than TURN_NS before the end of what is booked. A reset does not change that.
 */
static void apbh_run(Imx6GpmiState *s, unsigned n)
{
    uint32_t *ch = s->chan[n];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool more = false;

    if (n >= 8) {
        qemu_log_mask(LOG_UNIMP, "apbh: channel %u has no device\n", n);
        return;
    }
    if (apbh_held(s, n)) {
        s->held |= 1u << n;             /* goes on when that ends */
        return;
    }
    if (s->chains & (1u << n)) {        /* its next turn comes */
        return;
    }
    if (ch[CH_SEMA] >> 16 & 0xff && s->booked > now + TURN_NS) {
        apbh_wait(s, n, s->booked);
        return;
    }
    s->spent = 0;
    for (int turn = 0; ch[CH_SEMA] >> 16 & 0xff; turn++) {
        uint32_t ccw[3], cmd, pio;

        if (turn == TURN_COMMANDS || s->spent >= TURN_NS) {
            more = true;
            break;
        }
        ch[CH_CURCMDAR] = ch[CH_NXTCMDAR];
        if (!ch[CH_CURCMDAR]) {
            break;
        }
        ram_read(ch[CH_CURCMDAR], ccw, sizeof(ccw));
        ch[CH_NXTCMDAR] = le32_to_cpu(ccw[0]);
        ch[CH_CMD] = cmd = le32_to_cpu(ccw[1]);
        ch[CH_BAR] = le32_to_cpu(ccw[2]);
        for (unsigned i = 0; i < (cmd >> 12 & 0xf); i++) {
            ram_read(ch[CH_CURCMDAR] + 12 + i * 4, &pio, 4);
            if (i <= GPMI_AUXILIARY) {
                s->gpmi[i] = le32_to_cpu(pio);
            } else {
                qemu_log_mask(LOG_GUEST_ERROR, "apbh: %u PIO words\n",
                              cmd >> 12 & 0xf);
            }
        }
        if (cmd >> 12 & 0xf) {
            gpmi_run(s);
        }
        if (cmd & 3) {                  /* 1: to memory, 2: from memory */
            gpmi_dma(s, ch[CH_BAR], cmd >> 16 ? cmd >> 16 : 0x10000,
                     (cmd & 3) == 1);
        }
        if (cmd & 8) {
            s->apbh[APBH_CTRL1] |= 1u << n;
        }
        if (cmd & 0x40) {
            ch[CH_SEMA] -= 1u << 16;
        }
        if (!(cmd & 4)) {
            break;
        }
    }
    s->booked = MAX(s->booked, now) + s->spent;
    if (more) {
        s->first = (n + 1) % APBH_CHANNELS;
        apbh_wait(s, n, MAX(now + PAUSE_NS, s->booked));
    }
    update_irq(s);
}

static void apbh_more(void *opaque)
{
    Imx6GpmiState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    unsigned first = s->first;

    for (unsigned i = 0; i < APBH_CHANNELS; i++) {
        unsigned n = (first + i) % APBH_CHANNELS;

        if (s->chains & (1u << n) && s->due[n] <= now) {
            s->chains &= ~(1u << n);
            apbh_run(s, n);
        }
    }
    apbh_arm(s);
}

static uint64_t apbh_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6GpmiState *s = opaque;

    if (offset >= 0x100 && offset < 0x800) {
        unsigned n = (offset - 0x100) / 0x70, r = (offset - 0x100) % 0x70 >> 4;

        if (n < APBH_CHANNELS && r <= CH_SEMA) {
            return s->chan[n][r];
        }
    } else if (REG(offset) <= APBH_DEVSEL || REG(offset) == APBH_VERSION) {
        return s->apbh[REG(offset)];
    }
    qemu_log_mask(LOG_UNIMP, "apbh: read 0x%03" HWADDR_PRIx "\n", offset);
    return 0;
}

static void apbh_reset(Imx6GpmiState *s)
{
    memset(s->apbh, 0, sizeof(s->apbh));
    memset(s->chan, 0, sizeof(s->chan));
    s->chains = s->held = 0;
    timer_del(s->more);
    s->apbh[APBH_CTRL0] = 0xe0000000;
    s->apbh[APBH_VERSION] = 0x03010000;
}

static void apbh_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Imx6GpmiState *s = opaque;
    unsigned r = REG(offset);

    if (offset >= 0x100 && offset < 0x800) {
        unsigned n = (offset - 0x100) / 0x70;

        r = (offset - 0x100) % 0x70 >> 4;
        if (n < APBH_CHANNELS && r == CH_NXTCMDAR) {
            s->chan[n][r] = value;
            return;
        }
        if (n < APBH_CHANNELS && r == CH_SEMA) {
            uint32_t phore = (s->chan[n][CH_SEMA] >> 16 & 0xff) +
                             (value & 0xff);
            s->chan[n][CH_SEMA] = MIN(phore, 0xff) << 16;
            apbh_run(s, n);
            return;
        }
    } else if (r <= APBH_DEVSEL) {
        uint32_t new = sct(s->apbh[r], offset, value);

        if (r == APBH_CTRL0 && (new & ~s->apbh[r] & SFTRST)) {
            apbh_reset(s);
        } else {
            s->apbh[r] = new;
        }
        if (r == APBH_CHANNEL && new >> 16) {
            for (unsigned n = 0; n < APBH_CHANNELS; n++) {
                if (new & (1u << (16 + n))) {
                    memset(s->chan[n], 0, sizeof(s->chan[n]));
                    s->chains &= ~(1u << n);
                    s->held &= ~(1u << n);
                }
            }
            s->apbh[r] &= 0xffff;       /* RESET_CHANNEL clears itself */
        }
        for (unsigned n = 0; n < APBH_CHANNELS; n++) {
            if (s->held & (1u << n) && !apbh_held(s, n)) {
                s->held &= ~(1u << n);
                apbh_run(s, n);
            }
        }
        update_irq(s);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "apbh: write 0x%03" HWADDR_PRIx " = 0x%08x\n",
                  offset, (uint32_t)value);
}

static void gpmi_reset(Imx6GpmiState *s)
{
    memset(s->gpmi, 0, sizeof(s->gpmi));
    s->pending = s->filled = 0;
    s->gpmi[GPMI_CTRL0] = SFTRST | CLKGATE;
    s->gpmi[GPMI_CTRL1] = 4;
    s->gpmi[GPMI_TIMING0] = 0x00010203;
    s->gpmi[GPMI_STAT] = 0xff000005;    /* chips ready, FIFO empty, present */
    s->gpmi[GPMI_VERSION] = 0x05020000;
}

static uint64_t gpmi_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6GpmiState *s = opaque;

    if (REG(offset) <= GPMI_VERSION && REG(offset) != GPMI_DATA) {
        return s->gpmi[REG(offset)];
    }
    qemu_log_mask(LOG_UNIMP, "gpmi: read 0x%03" HWADDR_PRIx "\n", offset);
    return REG(offset) < ARRAY_SIZE(s->gpmi) ? s->gpmi[REG(offset)] : 0;
}

static void gpmi_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Imx6GpmiState *s = opaque;
    unsigned r = REG(offset);
    uint32_t new;

    if (r >= ARRAY_SIZE(s->gpmi) || r == GPMI_STAT || r == GPMI_VERSION) {
        qemu_log_mask(LOG_UNIMP, "gpmi: write 0x%03" HWADDR_PRIx " = 0x%08x\n",
                      offset, (uint32_t)value);
        return;
    }
    new = sct(s->gpmi[r], offset, value);
    if (r == GPMI_CTRL0) {
        if (new & ~s->gpmi[r] & SFTRST) {
            gpmi_reset(s);
            return;
        }
        if (new & (1u << 29)) {
            qemu_log_mask(LOG_UNIMP, "gpmi: PIO transfer 0x%08x\n", new);
            new &= ~(1u << 29);
        }
    }
    if (r > GPMI_TIMING2) {
        qemu_log_mask(LOG_UNIMP, "gpmi: write 0x%03" HWADDR_PRIx " = 0x%08x\n",
                      offset, (uint32_t)value);
    }
    s->gpmi[r] = new;
}

static void bch_reset(Imx6GpmiState *s)
{
    memset(s->bch, 0, sizeof(s->bch));
    s->bch[BCH_CTRL] = SFTRST | CLKGATE;
    s->bch[BCH_STATUS0] = 0x10;
    s->bch[BCH_LAYOUTSELECT] = 0xe4e4e4e4;
    s->bch[BCH_VERSION] = 0x01000000;
}

static uint64_t bch_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6GpmiState *s = opaque;
    unsigned r = REG(offset);

    if (r >= ARRAY_SIZE(s->bch) || (r > BCH_LAYOUTS + 7 && r != BCH_VERSION)) {
        qemu_log_mask(LOG_UNIMP, "bch: read 0x%03" HWADDR_PRIx "\n", offset);
        return 0;
    }
    return s->bch[r];
}

static void bch_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Imx6GpmiState *s = opaque;
    unsigned r = REG(offset);
    uint32_t new;

    if (r > BCH_LAYOUTS + 7) {
        qemu_log_mask(LOG_UNIMP, "bch: write 0x%03" HWADDR_PRIx " = 0x%08x\n",
                      offset, (uint32_t)value);
        return;
    }
    new = sct(s->bch[r], offset, value);
    if (r == BCH_CTRL && (new & ~s->bch[r] & SFTRST)) {
        bch_reset(s);
    } else {
        s->bch[r] = new;
    }
    update_irq(s);
}

#define OPS(name)                                       \
    static const MemoryRegionOps name##_ops = {         \
        .read = name##_read,                            \
        .write = name##_write,                          \
        .endianness = DEVICE_LITTLE_ENDIAN,             \
        .valid = { .min_access_size = 4, .max_access_size = 4 }, \
    }
OPS(apbh);
OPS(gpmi);
OPS(bch);

static void imx6_gpmi_reset(DeviceState *dev)
{
    Imx6GpmiState *s = IMX6_GPMI(dev);

    apbh_reset(s);
    gpmi_reset(s);
    bch_reset(s);
    update_irq(s);
}

static void imx6_gpmi_realize(DeviceState *dev, Error **errp)
{
    Imx6GpmiState *s = IMX6_GPMI(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!s->nand) {
        error_setg(errp, "no NAND chip");
        return;
    }
    memory_region_init_io(&s->apbh_io, OBJECT(s), &apbh_ops, s, "apbh", 0x2000);
    memory_region_init_io(&s->gpmi_io, OBJECT(s), &gpmi_ops, s, "gpmi", 0x2000);
    memory_region_init_io(&s->bch_io, OBJECT(s), &bch_ops, s, "bch", 0x4000);
    sysbus_init_mmio(sbd, &s->apbh_io);
    sysbus_init_mmio(sbd, &s->gpmi_io);
    sysbus_init_mmio(sbd, &s->bch_io);
    sysbus_init_irq(sbd, &s->apbh_irq);
    sysbus_init_irq(sbd, &s->gpmi_irq);
    sysbus_init_irq(sbd, &s->bch_irq);
    s->more = timer_new_ns(QEMU_CLOCK_VIRTUAL, apbh_more, s);
}

static const Property imx6_gpmi_props[] = {
    DEFINE_PROP_LINK("nand", Imx6GpmiState, nand, TYPE_NAND_ONFI,
                     NandOnfiState *),
};

static void imx6_gpmi_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = imx6_gpmi_realize;
    dc->desc = "i.MX6 APBH DMA, GPMI and BCH";
    device_class_set_legacy_reset(dc, imx6_gpmi_reset);
    device_class_set_props(dc, imx6_gpmi_props);
}

static const TypeInfo imx6_gpmi_info = {
    .name = TYPE_IMX6_GPMI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Imx6GpmiState),
    .class_init = imx6_gpmi_class_init,
};

static void imx6_gpmi_register(void)
{
    type_register_static(&imx6_gpmi_info);
}
type_init(imx6_gpmi_register)
