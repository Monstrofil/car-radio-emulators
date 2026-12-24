/*
 * OMAP5 MMC/SD/SDIO host controller (MMCHS, Linux "ti,omap4-hsmmc").
 *
 * The register block from +0x200 follows the SDHCI layout, but OMAP differs in
 * its data path: with DMA enabled the controller is either a slave that raises
 * two DMA request lines per block, or an ADMA2 master (CON.DMA_MNS). Commands
 * complete at once; data moves as fast as the guest or a DMA takes it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "hw/sd/sd.h"
#include "migration/vmstate.h"
#include "system/dma.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(Omap5MmchsState, OMAP5_MMCHS)

#define MMCHS_BLOCK_MAX 4096
#define CARD_BLOCK      512
#define MMCHS_ADMA_CHUNK (64 * 1024)
/*
 * What ADMA does before the emulator turns to other things: the first part in
 * the write to CMD, the others from a timer. The firmware's transfers fit into
 * the first; the most that a command can ask for is 256 MiB.
 */
#define MMCHS_ADMA_STEP  (1024 * 1024)
#define MMCHS_ADMA_ENTRIES 512
#define MMCHS_ADMA_PAUSE_NS (250 * SCALE_US)

enum {
    R_HL_REV = 0x000, R_HL_HWINFO = 0x004, R_HL_SYSCONFIG = 0x010,
    R_SYSCONFIG = 0x110, R_SYSSTATUS = 0x114, R_CON = 0x12c,
    R_SDMASA = 0x200, R_BLK = 0x204, R_ARG = 0x208, R_CMD = 0x20c, R_RSP10 = 0x210,
    R_RSP76 = 0x21c, R_DATA = 0x220, R_PSTATE = 0x224, R_HCTL = 0x228,
    R_SYSCTL = 0x22c, R_STAT = 0x230, R_IE = 0x234, R_ISE = 0x238,
    R_AC12 = 0x23c, R_CAPA = 0x240, R_ADMAES = 0x254, R_ADMASAL = 0x258,
    R_REV = 0x2fc,
};

#define CON_INIT       (1u << 1)
#define CON_DMA_MNS    (1u << 20)
#define CMD_DE         (1u << 0)
#define CMD_BCE        (1u << 1)
#define CMD_ACEN(cmd)  (((cmd) >> 2) & 3)
#define CMD_DDIR       (1u << 4)        /* card to host */
#define CMD_MSBS       (1u << 5)
#define CMD_RSP(cmd)   (((cmd) >> 16) & 3)
#define CMD_DP         (1u << 21)
#define CMD_ABORT(cmd) ((((cmd) >> 22) & 3) == 3)
#define ADMAES_FETCH   1                /* error with a descriptor */
#define ADMAES_DATA    3
#define PSTATE_IDLE    0x01f70000       /* lines high, card present, writable */
#define PSTATE_DATI    (1u << 1)
#define PSTATE_DLA     (1u << 2)
#define PSTATE_WTA     (1u << 8)
#define PSTATE_RTA     (1u << 9)
#define PSTATE_BWE     (1u << 10)
#define PSTATE_BRE     (1u << 11)
#define HCTL_SDBP      (1u << 8)
#define SYSCTL_ICE     (1u << 0)
#define SYSCTL_ICS     (1u << 1)
#define SYSCTL_SRA     (1u << 24)
#define SYSCTL_SRC     (1u << 25)
#define SYSCTL_SRD     (1u << 26)
#define STAT_CC        (1u << 0)
#define STAT_TC        (1u << 1)
#define STAT_BWR       (1u << 4)
#define STAT_BRR       (1u << 5)
#define STAT_ERRI      (1u << 15)
#define STAT_CTO       (1u << 16)
#define STAT_DTO       (1u << 20)
#define STAT_ADMAE     (1u << 25)

struct Omap5MmchsState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    SDBus sdbus;
    qemu_irq irq, dma_tx, dma_rx;
    uint32_t regs[0x300 / 4];
    uint8_t buffer[MMCHS_BLOCK_MAX];
    uint32_t pos, block_size, blocks_left;  /* of the PIO or slave DMA block */
    bool endless;                           /* no block count (CMD.BCE clear) */
    bool active;
    uint32_t data_cmd;                      /* the one that the data is for */
    QEMUTimer *adma;                        /* pending: more is to be done */
    uint64_t adma_left;
    uint32_t adma_entry;
    const Omap5SdioOps *sdio;               /* instead of a card on the bus */
    void *sdio_opaque;
};

#define REG(s, r) ((s)->regs[(r) / 4])

static void mmchs_update(Omap5MmchsState *s)
{
    uint32_t stat = REG(s, R_STAT);
    bool dma = s->active && (s->data_cmd & CMD_DE) && !timer_pending(s->adma);
    bool rx = s->data_cmd & CMD_DDIR;

    qemu_set_irq(s->irq, (stat & REG(s, R_ISE)) != 0);
    qemu_set_irq(s->dma_rx, dma && rx);
    qemu_set_irq(s->dma_tx, dma && !rx);
}

/* ---- the card: on the SD bus, or an SDIO device ---- */

static size_t mmchs_card_command(Omap5MmchsState *s, SDRequest *request,
                                 uint8_t *response)
{
    if (s->sdio) {
        return s->sdio->command(s->sdio_opaque, request->cmd, request->arg,
                                response);
    }
    return sdbus_do_command(&s->sdbus, request, response, 16);
}

/*
 * Data from or to the card; "left" is what the transfer still needs. Returns
 * how much there was: less than "len" when the card does not take part, since
 * it was not told to or has ended.
 */
static size_t mmchs_card_data(Omap5MmchsState *s, uint8_t *buf, size_t len,
                              uint64_t left, bool read)
{
    size_t done = 0;

    if (s->sdio) {
        if (read) {
            s->sdio->read(s->sdio_opaque, buf, len);
        } else {
            s->sdio->write(s->sdio_opaque, buf, len);
        }
        return len;
    }
    while (done < len && (read ? sdbus_data_ready(&s->sdbus)
                               : sdbus_receive_ready(&s->sdbus))) {
        /* to the end of a block at most: there the card may end */
        uint32_t rest = (left - done) % s->block_size ?: s->block_size;
        size_t n = MIN(MIN(len - done, CARD_BLOCK), rest);

        if (read) {
            sdbus_read_data(&s->sdbus, buf + done, n);
        } else {
            sdbus_write_data(&s->sdbus, buf + done, n);
        }
        done += n;
    }
    return done;
}

void omap5_mmchs_set_sdio(DeviceState *mmchs, const Omap5SdioOps *ops,
                          void *opaque)
{
    Omap5MmchsState *s = OMAP5_MMCHS(mmchs);

    s->sdio = ops;
    s->sdio_opaque = opaque;
}

/* A status bit is only recorded when its bit in IE is set. */
static void mmchs_raise(Omap5MmchsState *s, uint32_t bits)
{
    bits &= REG(s, R_IE);
    if (bits & 0xffff0000) {
        bits |= STAT_ERRI;
    }
    REG(s, R_STAT) |= bits;
}

static void mmchs_stop(Omap5MmchsState *s)
{
    SDRequest request = { .cmd = 12 };
    uint8_t response[16];

    if (mmchs_card_command(s, &request, response) == 4) {
        REG(s, R_RSP76) = ldl_be_p(response);
    }
}

/* The controller waits for data and gives up; here at once. */
static void mmchs_timeout(Omap5MmchsState *s)
{
    qemu_log_mask(LOG_GUEST_ERROR, "mmchs: the card has no part in the data of "
                  "command %d\n", (s->data_cmd >> 24) & 0x3f);
    s->active = false;
    mmchs_raise(s, STAT_DTO);
}

static void mmchs_finish(Omap5MmchsState *s)
{
    s->active = false;
    if (CMD_ACEN(s->data_cmd) == 1) {
        mmchs_stop(s);
    }
    mmchs_raise(s, STAT_TC);
}

/* The FIFO is ready for the next block: full on a read, empty on a write. */
static void mmchs_next_block(Omap5MmchsState *s)
{
    if (!s->endless && !s->blocks_left) {
        mmchs_finish(s);
        return;
    }
    s->pos = 0;
    if (s->data_cmd & CMD_DDIR) {
        if (mmchs_card_data(s, s->buffer, s->block_size, s->block_size,
                            true) < s->block_size) {
            mmchs_timeout(s);
            return;
        }
        mmchs_raise(s, STAT_BRR);
    } else {
        mmchs_raise(s, STAT_BWR);
    }
}

static void mmchs_block_done(Omap5MmchsState *s)
{
    if (!(s->data_cmd & CMD_DDIR) &&
        mmchs_card_data(s, s->buffer, s->block_size, s->block_size, false) <
        s->block_size) {
        mmchs_timeout(s);
        return;
    }
    if (!s->endless) {
        s->blocks_left--;
    }
    mmchs_next_block(s);
}

static void mmchs_adma_error(Omap5MmchsState *s, uint32_t entry, uint32_t state)
{
    qemu_log_mask(LOG_GUEST_ERROR, "mmchs: bad ADMA descriptor at 0x%08x\n",
                  entry);
    REG(s, R_ADMAES) = state;
    /* the standard: the bad one itself, but for a data error the next */
    REG(s, R_ADMASAL) = state == ADMAES_DATA ? entry + 8 : entry;
    s->active = false;
    mmchs_raise(s, STAT_ADMAE);
}

/* ADMA2 with 32-bit addresses: length, attributes and address per entry. */
static void mmchs_adma(Omap5MmchsState *s)
{
    g_autofree uint8_t *data = g_malloc0(MMCHS_ADMA_CHUNK);
    bool read = s->data_cmd & CMD_DDIR;
    uint64_t left = s->adma_left;
    uint32_t entry = s->adma_entry, moved = 0;

    for (int entries = 0; left; entries++) {
        uint8_t desc[8];
        uint32_t attr, len, addr, done;
        MemTxResult result;

        if (entries >= MMCHS_ADMA_ENTRIES || moved >= MMCHS_ADMA_STEP) {
            s->adma_left = left;
            s->adma_entry = entry;
            timer_mod(s->adma, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                               MMCHS_ADMA_PAUSE_NS);
            return;
        }
        result = dma_memory_read(&omap5_dma_space, entry, desc, sizeof(desc),
                                 MEMTXATTRS_UNSPECIFIED);
        attr = lduw_le_p(desc);
        len = lduw_le_p(desc + 2) ?: 65536;
        addr = ldl_le_p(desc + 4);
        if (result != MEMTX_OK || !(attr & 1)) {        /* not valid */
            mmchs_adma_error(s, entry, ADMAES_FETCH);
            return;
        }
        entry += 8;
        switch (attr & 0x30) {
        case 0x20:                                      /* transfer */
            len = MIN(len, left);
            if (!read) {
                result = dma_memory_read(&omap5_dma_space, addr, data, len,
                                         MEMTXATTRS_UNSPECIFIED);
            }
            done = result == MEMTX_OK ? mmchs_card_data(s, data, len, left,
                                                        read) : 0;
            if (read) {
                result = dma_memory_write(&omap5_dma_space, addr, data, done,
                                          MEMTXATTRS_UNSPECIFIED);
            }
            if (result != MEMTX_OK) {
                mmchs_adma_error(s, entry - 8, ADMAES_DATA);
                return;
            }
            if (done < len) {
                REG(s, R_ADMASAL) = entry;
                mmchs_timeout(s);
                return;
            }
            left -= len;
            moved += len;
            break;
        case 0x30:                                      /* link */
            entry = addr;
            break;
        }
        if (attr & 2) {                                 /* end */
            break;
        }
    }
    REG(s, R_ADMASAL) = entry;
    s->blocks_left = 0;
    mmchs_finish(s);
}

static void mmchs_adma_goes_on(void *opaque)
{
    Omap5MmchsState *s = opaque;

    mmchs_adma(s);
    mmchs_update(s);
}

static void mmchs_stop_data(Omap5MmchsState *s)
{
    timer_del(s->adma);
    s->active = false;
}

static void mmchs_command(Omap5MmchsState *s, uint32_t cmd)
{
    SDRequest request = { .cmd = (cmd >> 24) & 0x3f, .arg = REG(s, R_ARG) };
    uint8_t response[16];
    size_t len;

    REG(s, R_CMD) = cmd;
    if (REG(s, R_CON) & CON_INIT) {                     /* 80 clocks, no command */
        mmchs_raise(s, STAT_CC);
        return;
    }
    if ((cmd & CMD_DP) && CMD_ACEN(cmd) == 2) {         /* automatic CMD23 */
        SDRequest count = { .cmd = 23, .arg = REG(s, R_SDMASA) };

        mmchs_card_command(s, &count, response);
    }
    len = mmchs_card_command(s, &request, response);
    if (CMD_RSP(cmd) == 1 && len == 16) {               /* 136 bits, with CRC */
        for (int i = 0; i < 4; i++) {
            REG(s, R_RSP10 + 4 * i) = ldl_be_p(response + 12 - 4 * i);
        }
    } else if (CMD_RSP(cmd) && len == 4) {
        REG(s, R_RSP10) = ldl_be_p(response);
    } else if (CMD_RSP(cmd)) {
        mmchs_raise(s, STAT_CTO);
        return;
    }
    mmchs_raise(s, STAT_CC);
    if (request.cmd == 12 || CMD_ABORT(cmd)) {
        mmchs_stop_data(s);
    }
    if (!(cmd & CMD_DP)) {
        if (CMD_RSP(cmd) == 3) {                        /* busy is over already */
            mmchs_raise(s, STAT_TC);
        }
        return;
    }
    timer_del(s->adma);
    s->data_cmd = cmd;
    s->block_size = MIN(REG(s, R_BLK) & 0xfff, MMCHS_BLOCK_MAX);
    s->endless = (cmd & CMD_MSBS) && !(cmd & CMD_BCE);
    s->blocks_left = cmd & CMD_MSBS ? REG(s, R_BLK) >> 16 : 1;
    s->active = true;
    if ((cmd & CMD_DE) && (REG(s, R_CON) & CON_DMA_MNS)) {
        s->adma_left = (uint64_t)s->block_size * s->blocks_left;
        s->adma_entry = REG(s, R_ADMASAL);
        mmchs_adma(s);
    } else {
        mmchs_next_block(s);
    }
}

static uint32_t mmchs_data_read(Omap5MmchsState *s)
{
    uint32_t value;

    if (!s->active || timer_pending(s->adma) || !(s->data_cmd & CMD_DDIR)) {
        return 0;
    }
    value = ldl_le_p(s->buffer + s->pos);
    s->pos += 4;
    if (s->pos >= s->block_size) {
        mmchs_block_done(s);
        mmchs_update(s);
    }
    return value;
}

static void mmchs_data_write(Omap5MmchsState *s, uint32_t value)
{
    if (!s->active || timer_pending(s->adma) || (s->data_cmd & CMD_DDIR)) {
        return;
    }
    stl_le_p(s->buffer + s->pos, value);
    s->pos += 4;
    if (s->pos >= s->block_size) {
        mmchs_block_done(s);
    }
}

static uint64_t mmchs_read(void *opaque, hwaddr offset, unsigned size)
{
    Omap5MmchsState *s = opaque;
    uint32_t value;

    if (offset >= sizeof(s->regs)) {
        return 0;
    }
    switch (offset) {
    case R_HL_REV:
        return 0x50901000;
    case R_HL_HWINFO:
        return 0x1;                                     /* ADMA master */
    case R_SYSSTATUS:
        return 1;                                       /* reset done */
    case R_DATA:
        return mmchs_data_read(s);
    case R_PSTATE:
        value = PSTATE_IDLE;
        if (s->active) {
            value |= PSTATE_DLA | PSTATE_DATI;
            value |= s->data_cmd & CMD_DDIR ? PSTATE_RTA | PSTATE_BRE
                                            : PSTATE_WTA | PSTATE_BWE;
        }
        return value;
    case R_SYSCTL:
        value = REG(s, R_SYSCTL) & ~SYSCTL_ICS;
        return value & SYSCTL_ICE ? value | SYSCTL_ICS : value;
    case R_REV:
        return 0x33020000;                              /* SDHCI 3.0 */
    default:
        return REG(s, offset);
    }
}

static void mmchs_soft_reset(Omap5MmchsState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    /* ADMA2, high speed, DMA, suspend; the voltages are set by software */
    REG(s, R_CAPA) = 0x00e90080;
    s->pos = s->data_cmd = 0;
    mmchs_stop_data(s);
}

static void mmchs_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Omap5MmchsState *s = opaque;

    if (offset >= sizeof(s->regs)) {
        return;
    }
    switch (offset) {
    case R_HL_SYSCONFIG:
        if (value & 1) {
            mmchs_soft_reset(s);
        }
        REG(s, offset) = value & ~1;
        break;
    case R_SYSCONFIG:
        if (value & 2) {
            mmchs_soft_reset(s);
        }
        REG(s, offset) = value & ~2;
        break;
    case R_CMD:
        mmchs_command(s, value);
        break;
    case R_DATA:
        mmchs_data_write(s, value);
        break;
    case R_SYSCTL:
        if (value & SYSCTL_SRA) {
            uint32_t capa = REG(s, R_CAPA);

            memset(&REG(s, R_BLK), 0, sizeof(s->regs) - R_BLK);
            REG(s, R_CAPA) = capa;
        }
        if (value & (SYSCTL_SRA | SYSCTL_SRD)) {
            mmchs_stop_data(s);
        }
        REG(s, offset) = value & ~(SYSCTL_SRA | SYSCTL_SRC | SYSCTL_SRD);
        break;
    case R_STAT:
        REG(s, R_STAT) &= ~value;
        if (!(REG(s, R_STAT) & 0xffff0000)) {
            REG(s, R_STAT) &= ~STAT_ERRI;
        }
        break;
    case R_RSP10 ... R_RSP76:
    case R_PSTATE:
    case R_AC12:
    case R_REV:
        break;
    default:
        REG(s, offset) = value;
        break;
    }
    mmchs_update(s);
}

static const MemoryRegionOps mmchs_ops = {
    .read = mmchs_read,
    .write = mmchs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const VMStateDescription mmchs_vmstate = {
    .name = TYPE_OMAP5_MMCHS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Omap5MmchsState, 0x300 / 4),
        VMSTATE_UINT8_ARRAY(buffer, Omap5MmchsState, MMCHS_BLOCK_MAX),
        VMSTATE_UINT32(pos, Omap5MmchsState),
        VMSTATE_UINT32(block_size, Omap5MmchsState),
        VMSTATE_UINT32(blocks_left, Omap5MmchsState),
        VMSTATE_BOOL(endless, Omap5MmchsState),
        VMSTATE_BOOL(active, Omap5MmchsState),
        VMSTATE_UINT32(data_cmd, Omap5MmchsState),
        VMSTATE_TIMER_PTR(adma, Omap5MmchsState),
        VMSTATE_UINT64(adma_left, Omap5MmchsState),
        VMSTATE_UINT32(adma_entry, Omap5MmchsState),
        VMSTATE_END_OF_LIST()
    }
};

static void mmchs_reset(DeviceState *dev)
{
    mmchs_soft_reset(OMAP5_MMCHS(dev));
    mmchs_update(OMAP5_MMCHS(dev));
}

static void mmchs_init(Object *obj)
{
    Omap5MmchsState *s = OMAP5_MMCHS(obj);

    memory_region_init_io(&s->iomem, obj, &mmchs_ops, s, TYPE_OMAP5_MMCHS,
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->dma_tx, "dma-tx", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->dma_rx, "dma-rx", 1);
    s->adma = timer_new_ns(QEMU_CLOCK_VIRTUAL, mmchs_adma_goes_on, s);
    qbus_init(&s->sdbus, sizeof(s->sdbus), TYPE_SD_BUS, DEVICE(obj), "sd-bus");
}

static void mmchs_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), mmchs_reset);
    DEVICE_CLASS(klass)->vmsd = &mmchs_vmstate;
}

static const TypeInfo omap5_mmchs_types[] = {
    {
        .name = TYPE_OMAP5_MMCHS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5MmchsState),
        .instance_init = mmchs_init,
        .class_init = mmchs_class_init,
    },
};

DEFINE_TYPES(omap5_mmchs_types)
