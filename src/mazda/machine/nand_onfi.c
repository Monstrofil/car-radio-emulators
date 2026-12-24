/*
 * Raw NAND flash chip with an 8-bit ONFI interface: Micron MT29F8G08ABABA,
 * 1 GiB SLC, ID 2C 38 00 26 85, pages of 4096 + 224 bytes, 128 pages per
 * block, 2048 blocks. It is one of the two IDs that the CMU's boot loader
 * accepts (2CD3 is the other); its page layout for 2C38 fits this part.
 *
 * Backing image: the raw array, page after page, each page 4096 data bytes
 * followed by 224 spare bytes, erased = 0xff. This is the order of a dump
 * made with a NAND reader.
 *
 * Programming can only clear bits, as in the real array. The array makes no
 * errors of its own and does not wear out; the bit errors and the marks of bad
 * blocks in a dump of a real chip are read as they are. The typical time of an array operation
 * is reported to the controller, which decides what to make of it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "system/block-backend.h"
#include "nand_onfi.h"

#ifndef NAND_DEBUG
#define NAND_DEBUG 0            /* 1: log every command, address and length */
#endif
#define DPRINTF(...) \
    do { \
        if (NAND_DEBUG) { \
            qemu_log("nand: " __VA_ARGS__); \
        } \
    } while (0)

#define PAGE_DATA   4096
#define PAGE_SPARE  224
#define PAGE_RAW    (PAGE_DATA + PAGE_SPARE)
#define PAGES_BLOCK 128
#define BLOCKS      2048
#define PAGES       (PAGES_BLOCK * BLOCKS)

/* typical times from the data sheet, ns; the parameter page has the maximum */
#define READ_NS     25000
#define PROGRAM_NS  230000
#define ERASE_NS    700000

#define STATUS_READY 0xe0       /* not write protected, ready, array ready */
#define STATUS_FAIL  0x01

enum output { OUT_NONE, OUT_ARRAY, OUT_STATUS, OUT_TABLE };

struct NandOnfiState {
    DeviceState parent_obj;
    BlockBackend *blk;

    uint8_t page[PAGE_RAW];     /* page register */
    uint8_t table[768];         /* ID, parameter page or feature bytes */
    uint8_t features[256][4];
    uint8_t status;
    uint8_t cmd;
    uint8_t addr[8];
    unsigned naddr;
    uint32_t column, row;
    bool cache_read;            /* a cache read has put out a page */
    unsigned busy;              /* ns, for the operation under way */
    unsigned table_len, table_pos;
    enum output out;
};

static const uint8_t nand_id[] = { 0x2c, 0x38, 0x00, 0x26, 0x85, 0, 0, 0 };

static uint16_t onfi_crc(const uint8_t *p, unsigned len)
{
    uint16_t crc = 0x4f4e;

    while (len--) {
        crc ^= *p++ << 8;
        for (int i = 0; i < 8; i++) {
            crc = (crc << 1) ^ (crc & 0x8000 ? 0x8005 : 0);
        }
    }
    return crc;
}

/* ONFI 2.x parameter page, byte offsets from the ONFI specification */
static void parameter_page(uint8_t *p)
{
    memset(p, 0, 256);
    memcpy(p, "ONFI", 4);
    stw_le_p(p + 4, 0x001e);            /* revisions 1.0 to 2.2 */
    stw_le_p(p + 6, 0x0018);            /* odd-to-even copyback, interleaved */
    stw_le_p(p + 8, 0x003f);            /* optional commands */
    memset(p + 32, ' ', 32);
    memcpy(p + 32, "MICRON", 6);
    memcpy(p + 44, "MT29F8G08ABABAWP", 16);
    p[64] = 0x2c;
    stl_le_p(p + 80, PAGE_DATA);
    stw_le_p(p + 84, PAGE_SPARE);
    stl_le_p(p + 86, 1024);
    stw_le_p(p + 90, PAGE_SPARE / 4);
    stl_le_p(p + 92, PAGES_BLOCK);
    stl_le_p(p + 96, BLOCKS);
    p[100] = 1;                         /* one LUN */
    p[101] = 0x23;                      /* 2 column, 3 row address cycles */
    p[102] = 1;                         /* bits per cell */
    stw_le_p(p + 103, 40);              /* bad blocks, at most */
    stw_le_p(p + 105, 0x0501);          /* 5 * 10^1 thousand cycles */
    p[107] = 1;
    stw_le_p(p + 108, 0);
    p[110] = 4;                         /* programs per page */
    p[112] = 8;                         /* ECC bits required */
    p[113] = 1;
    p[114] = 0x0e;
    p[128] = 10;
    stw_le_p(p + 129, 0x003f);          /* timing modes 0 to 5 */
    stw_le_p(p + 131, 0x003f);
    stw_le_p(p + 133, 700);             /* tPROG, us */
    stw_le_p(p + 135, 7000);            /* tBERS, us */
    stw_le_p(p + 137, 35);              /* tR, us */
    stw_le_p(p + 139, 100);
    stw_le_p(p + 254, onfi_crc(p, 254));
}

uint32_t nand_onfi_row(NandOnfiState *s)
{
    return s->row;
}

unsigned nand_onfi_ready(NandOnfiState *s)
{
    unsigned ns = s->busy;

    s->busy = 0;
    return ns;
}

static void load_page(NandOnfiState *s)
{
    s->busy = READ_NS;
    memset(s->page, 0xff, PAGE_RAW);
    if (s->row >= PAGES) {
        qemu_log_mask(LOG_GUEST_ERROR, "nand: page 0x%x out of range\n",
                      s->row);
        return;
    }
    if (s->blk && blk_pread(s->blk, (int64_t)s->row * PAGE_RAW, PAGE_RAW,
                            s->page, 0) < 0) {
        error_report("nand: cannot read page 0x%x", s->row);
    }
}

static void program_page(NandOnfiState *s)
{
    g_autofree uint8_t *old = g_malloc(PAGE_RAW);

    s->busy = PROGRAM_NS;
    s->status = STATUS_READY;
    if (s->row >= PAGES || !s->blk || !blk_is_writable(s->blk) ||
        blk_pread(s->blk, (int64_t)s->row * PAGE_RAW, PAGE_RAW, old, 0) < 0) {
        s->status |= STATUS_FAIL;
        return;
    }
    for (int i = 0; i < PAGE_RAW; i++) {
        old[i] &= s->page[i];
    }
    if (blk_pwrite(s->blk, (int64_t)s->row * PAGE_RAW, PAGE_RAW, old, 0) < 0) {
        s->status |= STATUS_FAIL;
    }
}

static void erase_block(NandOnfiState *s)
{
    uint32_t block = s->row / PAGES_BLOCK;
    size_t len = PAGES_BLOCK * PAGE_RAW;
    g_autofree uint8_t *ff = g_malloc(len);

    memset(ff, 0xff, len);
    s->busy = ERASE_NS;
    s->status = STATUS_READY;
    if (block >= BLOCKS || !s->blk || !blk_is_writable(s->blk) ||
        blk_pwrite(s->blk, (int64_t)block * len, len, ff, 0) < 0) {
        s->status |= STATUS_FAIL;
    }
}

static void output_table(NandOnfiState *s, unsigned len)
{
    s->table_len = len;
    s->table_pos = 0;
    s->out = OUT_TABLE;
}

void nand_onfi_command(NandOnfiState *s, uint8_t cmd)
{
    DPRINTF("command %02x\n", cmd);
    if (s->busy && cmd != 0x70 && cmd != 0x78 && cmd != 0xff) {
        qemu_log_mask(LOG_GUEST_ERROR, "nand: command 0x%02x while busy\n",
                      cmd);
        return;
    }
    switch (cmd) {
    case 0x00:                  /* read, first cycle; also back to data */
        s->naddr = 0;
        s->out = OUT_ARRAY;
        break;
    case 0x30:                  /* read, second cycle */
    case 0x35:                  /* read for copyback */
        if (s->naddr == 5) {
            s->column = s->addr[0] | s->addr[1] << 8;
            s->row = s->addr[2] | s->addr[3] << 8 | s->addr[4] << 16;
        }
        load_page(s);
        s->cache_read = false;
        s->out = OUT_ARRAY;
        s->status = STATUS_READY;
        break;
    case 0x05:                  /* change read column */
    case 0xe0:
        if (cmd == 0xe0) {
            s->column = s->addr[0] | s->addr[1] << 8;
            s->out = OUT_ARRAY;
        } else {
            s->naddr = 0;
        }
        break;
    case 0x31:                  /* read cache: put out the page that the */
    case 0x3f:                  /* array has loaded, 0x31 loads one more */
        if (s->cache_read) {
            s->row++;
            load_page(s);
        }
        s->cache_read = cmd == 0x31;
        s->column = 0;
        s->out = OUT_ARRAY;
        break;
    case 0x80:                  /* program, first cycle */
        memset(s->page, 0xff, PAGE_RAW);
        s->naddr = 0;
        s->column = 0;
        break;
    case 0x85:                  /* change write column or copyback program */
        s->naddr = 0;
        break;
    case 0x10:
    case 0x15:
        program_page(s);
        s->out = OUT_STATUS;
        break;
    case 0x60:                  /* erase, first cycle */
        s->naddr = 0;
        break;
    case 0xd0:
        s->row = s->addr[0] | s->addr[1] << 8 | s->addr[2] << 16;
        erase_block(s);
        s->out = OUT_STATUS;
        break;
    case 0x70:
    case 0x78:
        s->naddr = 0;
        s->out = OUT_STATUS;
        break;
    case 0x90:                  /* read ID */
    case 0xec:                  /* read parameter page */
    case 0xee:                  /* get features */
    case 0xef:                  /* set features */
        s->naddr = 0;
        break;
    case 0xff:
        s->status = STATUS_READY;
        s->out = OUT_STATUS;
        s->cache_read = false;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "nand: unimplemented command 0x%02x\n", cmd);
        break;
    }
    s->cmd = cmd;
}

void nand_onfi_address(NandOnfiState *s, uint8_t addr)
{
    DPRINTF("address %02x\n", addr);
    if (s->busy && s->cmd != 0x78) {
        return;
    }
    if (s->naddr < ARRAY_SIZE(s->addr)) {
        s->addr[s->naddr++] = addr;
    }
    switch (s->cmd) {
    case 0x90:
        if (s->naddr > 1) {             /* the chip looks at one cycle only */
            break;
        }
        memset(s->table, 0, 16);
        if (addr == 0x20) {
            memcpy(s->table, "ONFI", 4);
            output_table(s, 4);
        } else {
            memcpy(s->table, nand_id, sizeof(nand_id));
            output_table(s, sizeof(nand_id));
        }
        break;
    case 0xec:
        for (int i = 0; i < 3; i++) {
            parameter_page(s->table + i * 256);
        }
        output_table(s, 768);
        break;
    case 0xee:
        memcpy(s->table, s->features[addr], 4);
        output_table(s, 4);
        break;
    case 0x80:
    case 0x85:
        if (s->naddr == 2) {
            s->column = s->addr[0] | s->addr[1] << 8;
        } else if (s->naddr == 5) {
            s->row = s->addr[2] | s->addr[3] << 8 | s->addr[4] << 16;
        }
        break;
    }
}

void nand_onfi_write(NandOnfiState *s, const uint8_t *buf, uint32_t len)
{
    DPRINTF("write %u bytes to row 0x%x column %u\n", len, s->row, s->column);
    if (s->cmd == 0xef) {
        memcpy(s->features[s->addr[0]], buf, MIN(len, 4));
        return;
    }
    if (s->cmd != 0x80 && s->cmd != 0x85) {
        qemu_log_mask(LOG_GUEST_ERROR, "nand: data input after command "
                      "0x%02x\n", s->cmd);
        return;
    }
    while (len-- && s->column < PAGE_RAW) {
        s->page[s->column++] = *buf++;
    }
}

void nand_onfi_read(NandOnfiState *s, uint8_t *buf, uint32_t len)
{
    DPRINTF("read %u bytes of row 0x%x column %u\n", len, s->row, s->column);
    for (uint32_t i = 0; i < len; i++) {
        switch (s->out) {
        case OUT_ARRAY:
            buf[i] = s->column < PAGE_RAW ? s->page[s->column++] : 0xff;
            break;
        case OUT_TABLE:
            buf[i] = s->table_pos < s->table_len ?
                     s->table[s->table_pos++] : 0;
            break;
        case OUT_STATUS:
            buf[i] = s->status;
            break;
        default:
            buf[i] = 0xff;
        }
    }
}

/*
 * The state after power-on. The chip has no reset pin, so a reset of the board
 * that leaves the power on does not come here: an ONFI chip keeps its features
 * and what it was doing until the software sends command 0xff.
 */
static void power_on(NandOnfiState *s)
{
    s->status = STATUS_READY;
    s->out = OUT_NONE;
    s->cmd = 0xff;
    s->naddr = s->column = s->row = 0;
    s->cache_read = false;
    s->busy = 0;
    s->table_len = s->table_pos = 0;
    memset(s->page, 0xff, sizeof(s->page));
    memset(s->features, 0, sizeof(s->features));
}

static void nand_onfi_realize(DeviceState *dev, Error **errp)
{
    NandOnfiState *s = NAND_ONFI(dev);

    if (s->blk) {
        int64_t want = (int64_t)PAGES * PAGE_RAW, have;
        uint64_t perm = BLK_PERM_CONSISTENT_READ |
                        (blk_supports_write_perm(s->blk) ? BLK_PERM_WRITE : 0);

        if (blk_set_perm(s->blk, perm, BLK_PERM_ALL, errp) < 0) {
            return;
        }
        have = blk_getlength(s->blk);
        if (have < want) {
            error_setg(errp, "NAND image has %" PRId64 " bytes, need %" PRId64,
                       have, want);
            return;
        }
    }
    power_on(s);
}

static const Property nand_onfi_props[] = {
    DEFINE_PROP_DRIVE("drive", NandOnfiState, blk),
};

static void nand_onfi_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = nand_onfi_realize;
    dc->desc = "Micron MT29F8G08ABABA NAND flash";
    device_class_set_props(dc, nand_onfi_props);
}

static const TypeInfo nand_onfi_info = {
    .name = TYPE_NAND_ONFI,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(NandOnfiState),
    .class_init = nand_onfi_class_init,
};

static void nand_onfi_register(void)
{
    type_register_static(&nand_onfi_info);
}
type_init(nand_onfi_register)
