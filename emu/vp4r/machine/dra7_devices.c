/*
 * TI DRA74x peripherals as used by the VP4R firmware: a catch-all register
 * file, UART, GPIO, I2C, HSMMC wrapper and general purpose timer.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/fifo8.h"
#include "qapi/error.h"
#include "hw/core/cpu.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "hw/i2c/i2c.h"
#include "hw/sd/sdhci.h"
#include "chardev/char-fe.h"
#include "system/runstate.h"
#include "cpu.h"
#include "dra7_devices.h"

/* ------------------------------------------------------------------------
 * Register file: every SoC register without a model of its own. Reads return
 * the last value written (or the preset), which satisfies clock, pad and power
 * configuration code. The first access to each register is logged (-d unimp).
 */
#define DRA7_REGFILE_BASE 0x40000000u
#define DRA7_REGFILE_SIZE 0x20000000u
#define REGFILE_WORDS     (1u << 18)    /* the guests use some thousands */

OBJECT_DECLARE_SIMPLE_TYPE(Dra7RegfileState, DRA7_REGFILE)

struct Dra7RegfileState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    GHashTable *values;   /* word address -> value */
    GHashTable *presets;
    GHashTable *seen;     /* word address | is_write -> logged */
    /* "values" flattened, only while saving or loading a VM snapshot */
    uint32_t count, *addresses, *words;
    bool full;            /* said so in the log */
    qemu_irq ipu2_reset[DRA7_REGFILE_IPU2_RESETS];
    qemu_irq iva_reset[DRA7_REGFILE_IVA_RESETS];
    bool (*iva_standby)(DeviceState *iva);
    DeviceState *iva;           /* NULL: no model */
};

/* CM_IDLEST_DPLL_x; CM_CLKMODE_DPLL_x is the word before each of them. */
static const uint32_t dpll_idlest[] = {
    0x4a005124, 0x4a005164, 0x4a0051a4, 0x4a0051e4, 0x4a005214, 0x4a005238,
    0x4a005288, 0x4a0052ac, 0x4a0052dc, 0x4a008144, 0x4a008184, 0x4a008204,
};

/* CM_x_CLKSTCTRL: bits 31:8 report which clocks of the domain are running. */
static const uint32_t clkstctrl[] = {
    0x4a005300, 0x4a005400, 0x4a005500, 0x4a005540, 0x4a005600, 0x4a005640,
    0x4a005680, 0x4a005740, 0x4a005760, 0x4a008600, 0x4a008700, 0x4a008900,
    0x4a008a00, 0x4a008b00, 0x4a008c20, 0x4a008d00, 0x4a008e00, 0x4a008f00,
    0x4a009000, 0x4a009100, 0x4a009200, 0x4a009300, 0x4a0093a0, 0x4a0093c0,
    0x4a009600, 0x4a009700, 0x4a009880, 0x4a0098fc, 0x4a009910, 0x4ae07800,
};
#define CLKTRCTRL_SW_SLEEP 1

/*
 * MAILBOX1..13: the soft reset bit of SYSCONFIG clears itself. A driver spins
 * on it without a timeout, so leaving it set costs a whole CPU for ever.
 */
static const uint32_t mailbox[] = {
    0x4a0f4000, 0x4883a000, 0x4883c000, 0x4883e000, 0x48840000, 0x48842000,
    0x48844000, 0x48846000, 0x4885e000, 0x48860000, 0x48862000, 0x48864000,
    0x48802000,
};
#define MAILBOX_SYSCONFIG 0x10
#define MCSPI_SYSCONFIG_RESET 0x15

/* Command bits that the hardware clears when it has done the job: at once. */
static const struct { uint32_t addr, bits; } self_clearing[] = {
    { 0x4844a00c, 0x3 },        /* IODELAY CFG_REG_0: calibrate, read ROM */
};

/*
 * RM_x_RSTCTRL of the cores beside the MPU, RM_x_RSTST is the next word. A core
 * that is let out of reset reports so in RSTST, where a written 1 clears it. The
 * loader of their firmware waits for that. Only IPU2 and IVA can have a model.
 */
#define IPU2_RSTCTRL 0x4ae06910
#define IVA_RSTCTRL  0x4ae06f10
static const struct { uint32_t addr, resets; const char *missing; }
core_reset[] = {
    { 0x4ae06410, 0x3, "DSP1" },
    { 0x4ae07b10, 0x3, "DSP2" },
    { 0x4ae06510, 0x7, "IPU1" },
    { IPU2_RSTCTRL, 0x7 },
    { IVA_RSTCTRL, 0x7 },
};

/* CM_IVA_IVA_CLKCTRL and CM_IVA_SL2_CLKCTRL */
#define IVA_CLKCTRL  0x4a008f20
#define SL2_CLKCTRL  0x4a008f28
#define CLKCTRL_STBYST   (1u << 18)
#define CLKCTRL_TRANSIT  (1u << 16)     /* IDLEST */
#define CLKCTRL_DISABLED (3u << 16)

static uint32_t regfile_get(Dra7RegfileState *s, uint32_t addr)
{
    void *v;

    if (g_hash_table_lookup_extended(s->values, GUINT_TO_POINTER(addr),
                                     NULL, &v) ||
        g_hash_table_lookup_extended(s->presets, GUINT_TO_POINTER(addr),
                                     NULL, &v)) {
        return GPOINTER_TO_UINT(v);
    }
    return 0;
}

/* Keep a value. Too many are the guest's fault: it must not take our memory. */
static void regfile_set(Dra7RegfileState *s, uint32_t addr, uint32_t value)
{
    if (g_hash_table_size(s->values) >= REGFILE_WORDS &&
        !g_hash_table_contains(s->values, GUINT_TO_POINTER(addr))) {
        if (!s->full) {
            s->full = true;
            qemu_log_mask(LOG_GUEST_ERROR, "dra7: %u registers without a model "
                          "written, further ones are not kept (0x%08x)\n",
                          REGFILE_WORDS, addr);
        }
        return;
    }
    g_hash_table_insert(s->values, GUINT_TO_POINTER(addr),
                        GUINT_TO_POINTER(value));
}

static void regfile_log(Dra7RegfileState *s, uint32_t addr, bool write,
                        uint32_t value)
{
    void *key = GUINT_TO_POINTER(addr | write);

    if (!qemu_loglevel_mask(LOG_UNIMP) || g_hash_table_contains(s->seen, key) ||
        g_hash_table_size(s->seen) >= REGFILE_WORDS) {
        return;
    }
    g_hash_table_add(s->seen, key);
    qemu_log("dra7: %s 0x%08x %s 0x%08x (cpu%d pc 0x%08x)\n",
             write ? "write" : "read ", addr, write ? "<-" : "->", value,
             current_cpu ? current_cpu->cpu_index : -1,
             current_cpu ? (uint32_t)ARM_CPU(current_cpu)->env.regs[15] : 0);
}

/*
 * The codec server on IPU2 switches IVA off and on between two codecs, and waits
 * for each step to show here.
 */
static uint32_t iva_clkctrl(Dra7RegfileState *s, uint32_t addr, uint32_t value)
{
    if (addr == IVA_CLKCTRL && s->iva_standby(s->iva)) {
        value |= CLKCTRL_STBYST;
    }
    if (!(value & 3)) {
        value |= CLKCTRL_DISABLED;
    } else if (regfile_get(s, IVA_RSTCTRL) & 4) {
        value |= CLKCTRL_TRANSIT;
    }
    return value;
}

static uint64_t regfile_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7RegfileState *s = opaque;
    uint32_t addr = DRA7_REGFILE_BASE + (offset & ~3);
    uint32_t value = regfile_get(s, addr);

    for (int i = 0; i < ARRAY_SIZE(dpll_idlest); i++) {
        if (addr == dpll_idlest[i]) {
            /* locked when the DPLL is enabled in lock mode, else bypass */
            value = (regfile_get(s, addr - 4) & 7) == 7 ? 0x1 : 0x100;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(clkstctrl); i++) {
        if (addr == clkstctrl[i] && (value & 3) != CLKTRCTRL_SW_SLEEP) {
            /* the graphics driver compares the GPU domain with 0x702 */
            value |= addr == 0x4a009200 ? 0x700 : 0xffffff00;
        }
    }
    if (s->iva && (addr == IVA_CLKCTRL || addr == SL2_CLKCTRL)) {
        value = iva_clkctrl(s, addr, value);
    }
    if (addr == 0x4ae04030 || addr == 0x4ae04010) { /* 32 kHz sync counter */
        return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 32768,
                        NANOSECONDS_PER_SECOND);
    }
    regfile_log(s, addr, false, value);
    return extract32(value, (offset & 3) * 8, size * 8);
}

static void regfile_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    Dra7RegfileState *s = opaque;
    uint32_t addr = DRA7_REGFILE_BASE + (offset & ~3);
    uint32_t word = deposit32(regfile_get(s, addr), (offset & 3) * 8, size * 8,
                              value);

    regfile_log(s, addr, true, word);
    if ((addr >= 0x4a005300 && addr < 0x4a006000) ||
        (addr >= 0x4a008600 && addr < 0x4a00a000) ||
        (addr >= 0x4ae07800 && addr < 0x4ae07900)) {
        word &= ~0x00070000;    /* CLKCTRL IDLEST/STBYST: always functional */
    }
    if (addr == 0x4ae07d00 && (word & 3)) {        /* PRM_RSTCTRL */
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    if (addr == 0x48098110 || addr == 0x4809a110 || addr == 0x480b8110 ||
        addr == 0x480ba110) {
        if (word & 2) {
            /*
             * McSPI soft reset is done: SYSCONFIG is back at its reset value.
             * The SPI driver waits for AUTOIDLE (bit 0) to show up again and
             * spins for seconds before giving up if it never does.
             */
            word = MCSPI_SYSCONFIG_RESET;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(mailbox); i++) {
        if (addr == mailbox[i] + MAILBOX_SYSCONFIG) {
            word &= ~1;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(self_clearing); i++) {
        if (addr == self_clearing[i].addr) {
            word &= ~self_clearing[i].bits;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(core_reset); i++) {
        uint32_t status = core_reset[i].addr + 4;

        if (addr == core_reset[i].addr) {
            uint32_t released = regfile_get(s, addr) & ~word &
                                core_reset[i].resets;

            regfile_set(s, status, regfile_get(s, status) | released);
            if (core_reset[i].missing && (released & 1)) {
                qemu_log_mask(LOG_UNIMP, "dra7: %s is started; it has no "
                              "model and will not answer\n",
                              core_reset[i].missing);
            }
        } else if (addr == status) {
            word = regfile_get(s, addr) & ~word;
        }
    }
    regfile_set(s, addr, word);
    for (int i = 0; addr == IPU2_RSTCTRL && i < DRA7_REGFILE_IPU2_RESETS; i++) {
        qemu_set_irq(s->ipu2_reset[i], (word >> i) & 1);
    }
    for (int i = 0; addr == IVA_RSTCTRL && i < DRA7_REGFILE_IVA_RESETS; i++) {
        qemu_set_irq(s->iva_reset[i], (word >> i) & 1);
    }
}

static const MemoryRegionOps regfile_ops = {
    .read = regfile_read,
    .write = regfile_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

void dra7_regfile_preset(DeviceState *dev, hwaddr addr, uint32_t value)
{
    g_hash_table_insert(DRA7_REGFILE(dev)->presets, GUINT_TO_POINTER(addr),
                        GUINT_TO_POINTER(value));
}

void dra7_regfile_set_iva(DeviceState *dev, bool (*standby)(DeviceState *iva),
                          DeviceState *iva)
{
    DRA7_REGFILE(dev)->iva_standby = standby;
    DRA7_REGFILE(dev)->iva = iva;
}

static int regfile_pre_save(void *opaque)
{
    Dra7RegfileState *s = opaque;
    GHashTableIter iter;
    void *key, *value;
    uint32_t i = 0;

    s->count = g_hash_table_size(s->values);
    s->addresses = g_renew(uint32_t, s->addresses, s->count);
    s->words = g_renew(uint32_t, s->words, s->count);
    g_hash_table_iter_init(&iter, s->values);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        s->addresses[i] = GPOINTER_TO_UINT(key);
        s->words[i++] = GPOINTER_TO_UINT(value);
    }
    return 0;
}

static int regfile_post_load(void *opaque, int version_id)
{
    Dra7RegfileState *s = opaque;

    g_hash_table_remove_all(s->values);
    for (uint32_t i = 0; i < s->count; i++) {
        g_hash_table_insert(s->values, GUINT_TO_POINTER(s->addresses[i]),
                            GUINT_TO_POINTER(s->words[i]));
    }
    return 0;
}

static const VMStateDescription regfile_vmstate = {
    .name = TYPE_DRA7_REGFILE,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = regfile_pre_save,
    .post_load = regfile_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(count, Dra7RegfileState),
        VMSTATE_VARRAY_UINT32_ALLOC(addresses, Dra7RegfileState, count, 0,
                                    vmstate_info_uint32, uint32_t),
        VMSTATE_VARRAY_UINT32_ALLOC(words, Dra7RegfileState, count, 0,
                                    vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    }
};

static void regfile_reset(DeviceState *dev)
{
    g_hash_table_remove_all(DRA7_REGFILE(dev)->values);
    DRA7_REGFILE(dev)->full = false;
}

static void regfile_init(Object *obj)
{
    Dra7RegfileState *s = DRA7_REGFILE(obj);

    s->values = g_hash_table_new(NULL, NULL);
    s->presets = g_hash_table_new(NULL, NULL);
    s->seen = g_hash_table_new(NULL, NULL);
    for (int i = 0; i < ARRAY_SIZE(core_reset); i++) {  /* held in reset */
        g_hash_table_insert(s->presets, GUINT_TO_POINTER(core_reset[i].addr),
                            GUINT_TO_POINTER(core_reset[i].resets));
    }
    memory_region_init_io(&s->iomem, obj, &regfile_ops, s, TYPE_DRA7_REGFILE,
                          DRA7_REGFILE_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_out_named(DEVICE(obj), s->ipu2_reset, DRA7_REGFILE_IPU2_RESET,
                             DRA7_REGFILE_IPU2_RESETS);
    qdev_init_gpio_out_named(DEVICE(obj), s->iva_reset, DRA7_REGFILE_IVA_RESET,
                             DRA7_REGFILE_IVA_RESETS);
}

static void regfile_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), regfile_reset);
    DEVICE_CLASS(klass)->vmsd = &regfile_vmstate;
}

/* ------------------------------------------------------------------------
 * UART: 16550 register set with the OMAP banked registers. There is no bit
 * rate: a byte leaves as soon as the program at the other end takes it. If that
 * does not read, the FIFO fills, as with a peer that holds CTS back.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Dra7UartState, DRA7_UART)

#define UART_FIFO_SIZE 64
#define UART_LCR_CONFIG_MODE_B 0xbf
#define UART_IER_RX  0x01
#define UART_IER_THR 0x02
#define UART_FCR_RX_CLEAR 0x02
#define UART_FCR_TX_CLEAR 0x04
#define UART_LSR_RX       0x01
#define UART_LSR_TX_EMPTY 0x60  /* the FIFO and the shift register */

struct Dra7UartState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    CharBackend chr;
    qemu_irq irq;
    Fifo8 rx, tx;
    guint watch;                /* for room at the other end */
    bool thr_pending;
    uint8_t ier, lcr, mcr, efr, spr, tcr, tlr, dll, dlh;
    uint32_t regs[0x100 / 4];
};

static void uart_update(Dra7UartState *s)
{
    qemu_set_irq(s->irq, ((s->ier & UART_IER_RX) && !fifo8_is_empty(&s->rx)) ||
                         ((s->ier & UART_IER_THR) && s->thr_pending));
}

static gboolean uart_room(void *do_not_use, GIOCondition condition,
                          void *opaque);

/* Never waits: this runs under the main lock, which the reader may need. */
static void uart_transmit(Dra7UartState *s)
{
    while (!fifo8_is_empty(&s->tx)) {
        uint32_t length;
        const uint8_t *data = fifo8_peek_bufptr(&s->tx, fifo8_num_used(&s->tx),
                                                &length);
        int written = qemu_chr_fe_write(&s->chr, data, length);

        if (written > 0) {
            fifo8_drop(&s->tx, written);
            continue;
        }
        if (written < 0 && errno != EAGAIN) {   /* the reader has gone */
            fifo8_reset(&s->tx);
            break;
        }
        if (!s->watch) {
            s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                             uart_room, s);
        }
        if (s->watch) {
            return;
        }
        fifo8_reset(&s->tx);                    /* nothing is connected */
    }
    s->thr_pending = true;
}

static gboolean uart_room(void *do_not_use, GIOCondition condition, void *opaque)
{
    Dra7UartState *s = opaque;

    s->watch = 0;
    uart_transmit(s);
    uart_update(s);
    return G_SOURCE_REMOVE;
}

static void uart_clear_tx(Dra7UartState *s)
{
    fifo8_reset(&s->tx);
    g_clear_handle_id(&s->watch, g_source_remove);
}

static bool uart_tcr_tlr(Dra7UartState *s)
{
    return (s->efr & 0x10) && (s->mcr & 0x40);
}

static uint64_t uart_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7UartState *s = opaque;
    uint32_t ret = 0;

    switch (offset) {
    case 0x00:
        if (s->lcr & 0x80) {
            return s->dll;
        }
        if (!fifo8_is_empty(&s->rx)) {
            ret = fifo8_pop(&s->rx);
            qemu_chr_fe_accept_input(&s->chr);
            uart_update(s);
        }
        return ret;
    case 0x04:
        return s->lcr & 0x80 ? s->dlh : s->ier;
    case 0x08:
        if (s->lcr == UART_LCR_CONFIG_MODE_B) {
            return s->efr;
        }
        if ((s->ier & UART_IER_RX) && !fifo8_is_empty(&s->rx)) {
            return 0xc4;
        }
        if ((s->ier & UART_IER_THR) && s->thr_pending) {
            s->thr_pending = false;
            uart_update(s);
            return 0xc2;
        }
        return 0xc1;
    case 0x0c:
        return s->lcr;
    case 0x10:
        return s->lcr == UART_LCR_CONFIG_MODE_B ? 0 : s->mcr;
    case 0x14:
        return s->lcr == UART_LCR_CONFIG_MODE_B ? 0
               : (fifo8_is_empty(&s->tx) ? UART_LSR_TX_EMPTY : 0) |
                 (fifo8_is_empty(&s->rx) ? 0 : UART_LSR_RX);
    case 0x18:
        return uart_tcr_tlr(s) ? s->tcr : 0xb0; /* MSR: DCD, DSR, CTS */
    case 0x1c:
        return uart_tcr_tlr(s) ? s->tlr : s->spr;
    case 0x44:                                  /* SSR: TX FIFO full */
        return fifo8_is_full(&s->tx);
    case 0x50:
        return 0x50410602;                      /* MVR */
    case 0x58:
        return 1;                               /* SYSS: reset done */
    case 0x64:
        return fifo8_num_used(&s->rx);
    case 0x68:
        return fifo8_num_used(&s->tx);
    default:
        return s->regs[(offset & 0xff) / 4];
    }
}

static void uart_reset(DeviceState *dev)
{
    Dra7UartState *s = DRA7_UART(dev);

    fifo8_reset(&s->rx);
    uart_clear_tx(s);
    s->thr_pending = false;
    s->ier = s->lcr = s->mcr = s->efr = s->spr = s->tcr = s->tlr = 0;
    s->dll = s->dlh = 0;
    memset(s->regs, 0, sizeof(s->regs));
    uart_update(s);
}

static void uart_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Dra7UartState *s = opaque;
    uint8_t ch = value;

    switch (offset) {
    case 0x00:
        if (s->lcr & 0x80) {
            s->dll = ch;
            return;
        }
        if (fifo8_is_full(&s->tx)) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: byte written to a full FIFO\n",
                          object_get_canonical_path_component(OBJECT(s)));
            break;
        }
        s->thr_pending = false;
        fifo8_push(&s->tx, ch);
        if (!s->watch) {
            uart_transmit(s);
        }
        break;
    case 0x04:
        if (s->lcr & 0x80) {
            s->dlh = ch;
            return;
        }
        if (ch & ~s->ier & UART_IER_THR && fifo8_is_empty(&s->tx)) {
            s->thr_pending = true;
        }
        s->ier = ch;
        break;
    case 0x08:
        if (s->lcr == UART_LCR_CONFIG_MODE_B) {
            s->efr = ch;
            break;
        }
        if (ch & UART_FCR_TX_CLEAR && !fifo8_is_empty(&s->tx)) {
            uart_clear_tx(s);
            s->thr_pending = true;
        }
        if (ch & UART_FCR_RX_CLEAR) {
            fifo8_reset(&s->rx);
            qemu_chr_fe_accept_input(&s->chr);
        }
        break;
    case 0x0c:
        s->lcr = ch;
        break;
    case 0x10:
        if (s->lcr != UART_LCR_CONFIG_MODE_B) {
            s->mcr = ch;
        }
        break;
    case 0x18:
        if (uart_tcr_tlr(s)) {
            s->tcr = ch;
        }
        break;
    case 0x1c:
        if (uart_tcr_tlr(s)) {
            s->tlr = ch;
        } else {
            s->spr = ch;
        }
        break;
    case 0x54:                                  /* SYSC: soft reset */
        if (value & 2) {
            uart_reset(DEVICE(s));
            qemu_chr_fe_accept_input(&s->chr);
        }
        s->regs[0x54 / 4] = value & ~2;
        break;
    default:
        s->regs[(offset & 0xff) / 4] = value;
        break;
    }
    uart_update(s);
}

static const MemoryRegionOps uart_ops = {
    .read = uart_read,
    .write = uart_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static int uart_can_receive(void *opaque)
{
    return fifo8_num_free(&DRA7_UART(opaque)->rx);
}

static void uart_receive(void *opaque, const uint8_t *buf, int size)
{
    Dra7UartState *s = opaque;

    fifo8_push_all(&s->rx, buf, size);
    uart_update(s);
}

/* What a snapshot has in the FIFO goes out when everything else is loaded. */
static void uart_vm_state(void *opaque, bool running, RunState state)
{
    Dra7UartState *s = opaque;

    if (running && !s->watch && !fifo8_is_empty(&s->tx)) {
        uart_transmit(s);
        uart_update(s);
    }
}

static const VMStateDescription uart_vmstate = {
    .name = TYPE_DRA7_UART,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO8(rx, Dra7UartState),
        VMSTATE_FIFO8(tx, Dra7UartState),
        VMSTATE_BOOL(thr_pending, Dra7UartState),
        VMSTATE_UINT8(ier, Dra7UartState),
        VMSTATE_UINT8(lcr, Dra7UartState),
        VMSTATE_UINT8(mcr, Dra7UartState),
        VMSTATE_UINT8(efr, Dra7UartState),
        VMSTATE_UINT8(spr, Dra7UartState),
        VMSTATE_UINT8(tcr, Dra7UartState),
        VMSTATE_UINT8(tlr, Dra7UartState),
        VMSTATE_UINT8(dll, Dra7UartState),
        VMSTATE_UINT8(dlh, Dra7UartState),
        VMSTATE_UINT32_ARRAY(regs, Dra7UartState, 0x100 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void uart_realize(DeviceState *dev, Error **errp)
{
    Dra7UartState *s = DRA7_UART(dev);

    fifo8_create(&s->rx, UART_FIFO_SIZE);
    fifo8_create(&s->tx, UART_FIFO_SIZE);
    qemu_add_vm_change_state_handler(uart_vm_state, s);
    qemu_chr_fe_set_handlers(&s->chr, uart_can_receive, uart_receive, NULL,
                             NULL, s, NULL, true);
}

static void uart_init(Object *obj)
{
    Dra7UartState *s = DRA7_UART(obj);

    memory_region_init_io(&s->iomem, obj, &uart_ops, s, TYPE_DRA7_UART, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property uart_properties[] = {
    DEFINE_PROP_CHR("chardev", Dra7UartState, chr),
};

static void uart_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = uart_realize;
    device_class_set_legacy_reset(dc, uart_reset);
    dc->vmsd = &uart_vmstate;
    device_class_set_props(dc, uart_properties);
}

/* ------------------------------------------------------------------------
 * GPIO bank. Input levels come from the "straps" property; a pin that another
 * device drives through the bank's QEMU input lines takes that level instead.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Dra7GpioState, DRA7_GPIO)

struct Dra7GpioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq[2];
    qemu_irq pins[32];
    uint32_t pin_levels;            /* as given to "pins" */
    uint32_t straps;
    uint32_t driven, external;      /* input lines in use and their levels */
    uint32_t oe, out, status[2], enable[2];
    uint32_t regs[0x200 / 4];
};

static uint32_t gpio_levels(Dra7GpioState *s)
{
    uint32_t in = (s->straps & ~s->driven) | s->external;

    return (in & s->oe) | (s->out & ~s->oe);
}

/* What the pins show to the board; one that is an input counts as pulled up. */
static void gpio_drive(Dra7GpioState *s)
{
    uint32_t levels = s->out | s->oe, changed = levels ^ s->pin_levels;

    s->pin_levels = levels;
    for (int pin = 0; changed; pin++, changed >>= 1) {
        if (changed & 1) {
            qemu_set_irq(s->pins[pin], (levels >> pin) & 1);
        }
    }
}

static void gpio_update(Dra7GpioState *s)
{
    /* level detect 0 at 0x140, level detect 1 at 0x144 */
    uint32_t level = (s->regs[0x140 / 4] & ~gpio_levels(s)) |
                     (s->regs[0x144 / 4] & gpio_levels(s));

    for (int i = 0; i < 2; i++) {
        s->status[i] |= level & s->enable[i];
        qemu_set_irq(s->irq[i], (s->status[i] & s->enable[i]) != 0);
    }
}

/* An input line moved: latch the edges the guest asked for. */
static void gpio_input(void *opaque, int pin, int level)
{
    Dra7GpioState *s = opaque;
    uint32_t bit = 1u << pin, before = gpio_levels(s), after, edges;

    s->driven |= bit;
    s->external = level ? s->external | bit : s->external & ~bit;
    after = gpio_levels(s);
    /* rising detect at 0x148, falling detect at 0x14c */
    edges = (s->regs[0x148 / 4] & after & ~before) |
            (s->regs[0x14c / 4] & before & ~after);
    s->status[0] |= edges;
    s->status[1] |= edges;
    gpio_update(s);
}

static void gpio_reset(DeviceState *dev)
{
    Dra7GpioState *s = DRA7_GPIO(dev);

    s->oe = s->pin_levels = 0xffffffff;
    s->out = 0;
    memset(s->status, 0, sizeof(s->status));
    memset(s->enable, 0, sizeof(s->enable));
    memset(s->regs, 0, sizeof(s->regs));
    gpio_update(s);
}

static uint64_t gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7GpioState *s = opaque;

    switch (offset) {
    case 0x000:
        return 0x50600801;                      /* revision */
    case 0x024: case 0x028:                     /* IRQSTATUS_RAW_0/1 */
        return s->status[(offset - 0x24) / 4];
    case 0x02c: case 0x030:                     /* IRQSTATUS_0/1 */
        return s->status[(offset - 0x2c) / 4] & s->enable[(offset - 0x2c) / 4];
    case 0x034: case 0x038:                     /* IRQSTATUS_SET_0/1 */
        return s->enable[(offset - 0x34) / 4];
    case 0x03c: case 0x040:                     /* IRQSTATUS_CLR_0/1 */
        return s->enable[(offset - 0x3c) / 4];
    case 0x114:
        return 1;                               /* SYSSTATUS: reset done */
    case 0x134:
        return s->oe;
    case 0x138:
        return gpio_levels(s);
    case 0x13c: case 0x190: case 0x194:
        return s->out;
    default:
        return s->regs[offset / 4];
    }
}

static void gpio_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Dra7GpioState *s = opaque;

    switch (offset) {
    case 0x010:                                 /* SYSCONFIG */
        if (value & 2) {
            uint32_t shown = s->pin_levels;

            gpio_reset(DEVICE(s));
            s->pin_levels = shown;              /* gpio_drive() tells them */
        }
        s->regs[offset / 4] = value & ~2;
        break;
    case 0x024: case 0x028:
        s->status[(offset - 0x24) / 4] |= value;
        break;
    case 0x02c: case 0x030:
        s->status[(offset - 0x2c) / 4] &= ~value;
        break;
    case 0x034: case 0x038:
        s->enable[(offset - 0x34) / 4] |= value;
        break;
    case 0x03c: case 0x040:
        s->enable[(offset - 0x3c) / 4] &= ~value;
        break;
    case 0x134:
        s->oe = value;
        break;
    case 0x13c:
        s->out = value;
        break;
    case 0x190:
        s->out &= ~value;
        break;
    case 0x194:
        s->out |= value;
        break;
    default:
        s->regs[offset / 4] = value;
        break;
    }
    gpio_drive(s);
    gpio_update(s);
}

static const MemoryRegionOps gpio_ops = {
    .read = gpio_read,
    .write = gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static const VMStateDescription gpio_vmstate = {
    .name = TYPE_DRA7_GPIO,
    .version_id = 3,
    .minimum_version_id = 3,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(driven, Dra7GpioState),
        VMSTATE_UINT32(external, Dra7GpioState),
        VMSTATE_UINT32(pin_levels, Dra7GpioState),
        VMSTATE_UINT32(oe, Dra7GpioState),
        VMSTATE_UINT32(out, Dra7GpioState),
        VMSTATE_UINT32_ARRAY(status, Dra7GpioState, 2),
        VMSTATE_UINT32_ARRAY(enable, Dra7GpioState, 2),
        VMSTATE_UINT32_ARRAY(regs, Dra7GpioState, 0x200 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void gpio_init(Object *obj)
{
    Dra7GpioState *s = DRA7_GPIO(obj);

    memory_region_init_io(&s->iomem, obj, &gpio_ops, s, TYPE_DRA7_GPIO, 0x200);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[0]);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[1]);
    qdev_init_gpio_in(DEVICE(obj), gpio_input, 32);
    qdev_init_gpio_out_named(DEVICE(obj), s->pins, DRA7_GPIO_PINS, 32);
}

static const Property gpio_properties[] = {
    DEFINE_PROP_UINT32("straps", Dra7GpioState, straps, 0),
};

static void gpio_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), gpio_reset);
    DEVICE_CLASS(klass)->vmsd = &gpio_vmstate;
    device_class_set_props(DEVICE_CLASS(klass), gpio_properties);
}

/* ------------------------------------------------------------------------
 * I2C controller (OMAP4+ register layout), master mode. An address without a
 * device on the QEMU bus is answered with NACK, and logged once.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Dra7I2cState, DRA7_I2C)

#define I2C_ST_NACK  0x0002
#define I2C_ST_ARDY  0x0004
#define I2C_ST_RRDY  0x0008
#define I2C_ST_XRDY  0x0010
#define I2C_ST_BF    0x0100
#define I2C_ST_BB    0x1000
#define I2C_ST_RDR   0x2000
#define I2C_ST_XDR   0x4000
#define I2C_CON_STT  0x0001
#define I2C_CON_STP  0x0002
#define I2C_CON_TRX  0x0200
#define I2C_CON_MST  0x0400
#define I2C_CON_EN   0x8000

struct Dra7I2cState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    I2CBus *bus;
    qemu_irq irq;
    uint32_t stat, enable, con, sa, cnt, buf, left;
    bool active;
    uint8_t fifo[64];       /* transmit bytes written before the start */
    uint32_t filled;
    uint32_t regs[0x100 / 4];
    DECLARE_BITMAP(unanswered, 128);            /* logged, not migrated */
};

static void i2c_update(Dra7I2cState *s)
{
    qemu_set_irq(s->irq, (s->stat & s->enable) != 0);
}

static void i2c_reset(DeviceState *dev)
{
    Dra7I2cState *s = DRA7_I2C(dev);

    if (s->active) {
        i2c_end_transfer(s->bus);       /* or the device stays selected */
    }
    s->stat = s->enable = s->con = s->sa = s->cnt = s->buf = s->left = 0;
    s->filled = 0;
    s->active = false;
    memset(s->regs, 0, sizeof(s->regs));
    i2c_update(s);
}

/* Raise the status bits for the next byte, or finish the transfer. */
static void i2c_step(Dra7I2cState *s)
{
    bool tx = s->con & I2C_CON_TRX;

    if (!s->active) {
        return;
    }
    if (s->left) {
        uint32_t threshold = tx ? (s->buf & 0x3f) + 1
                                : ((s->buf >> 8) & 0x3f) + 1;

        if (s->left >= threshold) {
            s->stat |= tx ? I2C_ST_XRDY : I2C_ST_RRDY;
        } else {
            s->stat |= tx ? I2C_ST_XDR : I2C_ST_RDR;
        }
        return;
    }
    s->stat |= I2C_ST_ARDY;
    if (s->con & I2C_CON_STP) {
        i2c_end_transfer(s->bus);
        s->active = false;
        s->stat |= I2C_ST_BF;
        s->con &= ~(I2C_CON_STP | I2C_CON_MST);
    }
}

/*
 * Nobody has answered. The controller holds the bus until software asks for the
 * stop condition, with the start or, as QNX' driver does, after the NACK.
 */
static void i2c_stop_unanswered(Dra7I2cState *s)
{
    if (s->con & I2C_CON_STP) {
        s->stat |= I2C_ST_BF | I2C_ST_ARDY;
        s->con &= ~(I2C_CON_STP | I2C_CON_MST);
    }
}

static void i2c_start(Dra7I2cState *s)
{
    s->con &= ~I2C_CON_STT;
    s->left = s->cnt;
    if (i2c_start_transfer(s->bus, s->sa & 0x7f, !(s->con & I2C_CON_TRX))) {
        s->stat |= I2C_ST_NACK;
        if (!test_and_set_bit(s->sa & 0x7f, s->unanswered)) {
            qemu_log_mask(LOG_UNIMP, "i2c %08" HWADDR_PRIx ": nothing at 0x%02x"
                          " (%s, %u bytes)\n", s->iomem.addr, s->sa & 0x7f,
                          s->con & I2C_CON_TRX ? "write" : "read", s->cnt);
        }
        if (s->active) {
            i2c_end_transfer(s->bus);
        }
        s->active = false;
        s->filled = 0;
        i2c_stop_unanswered(s);
        return;
    }
    s->active = true;
    if (s->con & I2C_CON_TRX) {
        for (uint32_t i = 0; i < s->filled && s->left; i++, s->left--) {
            if (i2c_send(s->bus, s->fifo[i])) {
                s->stat |= I2C_ST_NACK;
            }
        }
        s->filled = 0;
    }
    i2c_step(s);
}

static uint64_t i2c_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7I2cState *s = opaque;
    uint32_t ret;

    switch (offset) {
    case 0x00:
        return 0x0040;
    case 0x04:
        return 0x5040;                          /* revision: OMAP4+ layout */
    case 0x24: case 0x88:
        return s->stat;
    case 0x28:
        return s->stat & s->enable;
    case 0x2c: case 0x30: case 0x84:
        return s->enable;
    case 0x90:
        return 1;                               /* SYSS: reset done */
    case 0x94:
        return s->buf;
    case 0x98:
        return s->left;
    case 0x9c:
        if (!s->active || !s->left || (s->con & I2C_CON_TRX)) {
            return 0;
        }
        ret = i2c_recv(s->bus);
        s->left--;
        if (!s->left) {
            i2c_step(s);
            i2c_update(s);
        }
        return ret;
    case 0xa4:
        return s->con;
    case 0xac:
        return s->sa;
    case 0xc0:                                  /* BUFSTAT */
        return s->active ? (0x2 << 14) | (MIN(s->left, 0x3f) << 8) |
                           MIN(s->left, 0x3f) : 0x2 << 14;
    default:
        return s->regs[(offset & 0xff) / 4];
    }
}

static void i2c_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Dra7I2cState *s = opaque;

    switch (offset) {
    case 0x10:                                  /* SYSC: soft reset */
        if (value & 2) {
            i2c_reset(DEVICE(s));
        }
        s->regs[0x10 / 4] = value & ~2;
        break;
    case 0x28: case 0x88:
        s->stat &= ~value;
        i2c_step(s);                            /* data flags are level like */
        if (!s->left) {
            s->stat &= ~(value & (I2C_ST_ARDY | I2C_ST_BF));
        }
        break;
    case 0x2c: case 0x84:
        s->enable = offset == 0x84 ? value : s->enable | value;
        break;
    case 0x30:
        s->enable &= ~value;
        break;
    case 0x94:
        s->buf = value & ~0x4040;               /* FIFO clear bits */
        if (value & 0x40) {
            s->filled = 0;
        }
        break;
    case 0x98:
        s->cnt = value & 0xffff;
        break;
    case 0x9c:
        if (s->active && s->left && (s->con & I2C_CON_TRX)) {
            if (i2c_send(s->bus, value)) {
                s->stat |= I2C_ST_NACK;
            }
            if (!--s->left) {
                i2c_step(s);
            }
        } else if (s->filled < sizeof(s->fifo)) {
            /* the guest's driver fills the FIFO, then sets the start bit */
            s->fifo[s->filled++] = value;
        }
        break;
    case 0xa4:
        s->con = value;
        if (!(value & I2C_CON_EN)) {
            if (s->active) {
                i2c_end_transfer(s->bus);
            }
            s->active = false;
            s->stat = 0;
        } else if ((value & (I2C_CON_STT | I2C_CON_MST)) ==
                   (I2C_CON_STT | I2C_CON_MST)) {
            i2c_start(s);
        } else if ((value & I2C_CON_STP) && s->active) {
            i2c_step(s);
        } else if (value & I2C_CON_MST) {
            i2c_stop_unanswered(s);
        }
        break;
    case 0xac:
        s->sa = value;
        break;
    default:
        s->regs[(offset & 0xff) / 4] = value;
        break;
    }
    i2c_update(s);
}

static const MemoryRegionOps i2c_ops = {
    .read = i2c_read,
    .write = i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static const VMStateDescription i2c_vmstate = {
    .name = TYPE_DRA7_I2C,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(stat, Dra7I2cState),
        VMSTATE_UINT32(enable, Dra7I2cState),
        VMSTATE_UINT32(con, Dra7I2cState),
        VMSTATE_UINT32(sa, Dra7I2cState),
        VMSTATE_UINT32(cnt, Dra7I2cState),
        VMSTATE_UINT32(buf, Dra7I2cState),
        VMSTATE_UINT32(left, Dra7I2cState),
        VMSTATE_BOOL(active, Dra7I2cState),
        VMSTATE_UINT8_ARRAY(fifo, Dra7I2cState, 64),
        VMSTATE_UINT32(filled, Dra7I2cState),
        VMSTATE_UINT32_ARRAY(regs, Dra7I2cState, 0x100 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void i2c_init(Object *obj)
{
    Dra7I2cState *s = DRA7_I2C(obj);

    memory_region_init_io(&s->iomem, obj, &i2c_ops, s, TYPE_DRA7_I2C, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
}

static void i2c_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), i2c_reset);
    DEVICE_CLASS(klass)->vmsd = &i2c_vmstate;
}

/* ------------------------------------------------------------------------
 * HSMMC: OMAP header registers, with a standard SDHCI block at +0x200.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Dra7HsmmcState, DRA7_HSMMC)

struct Dra7HsmmcState {
    SysBusDevice parent_obj;
    MemoryRegion container;
    MemoryRegion iomem;
    MemoryRegion response;
    SDHCIState sdhci;
    uint32_t regs[0x200 / 4];
};

static uint64_t hsmmc_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7HsmmcState *s = opaque;

    switch (offset) {
    case 0x000:
        return 0x50901000;                      /* HL_REV */
    case 0x004:
        return 0x1;                             /* HL_HWINFO: ADMA */
    case 0x114:
        return 1;                               /* SYSSTATUS: reset done */
    default:
        return offset < 0x200 ? s->regs[offset / 4] : 0;
    }
}

static void hsmmc_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Dra7HsmmcState *s = opaque;

    if ((offset == 0x010 && (value & 1)) ||     /* HL_SYSCONFIG, SYSCONFIG */
        (offset == 0x110 && (value & 2))) {
        memset(s->regs, 0, sizeof(s->regs));
        /* SWRST_ALL; a reset of the device would also reset the card */
        memory_region_dispatch_write(&s->sdhci.iomem, 0x2c, 1 << 24,
                                     MO_32 | MO_LE, MEMTXATTRS_UNSPECIFIED);
        value &= offset == 0x010 ? ~1 : ~2;
    }
    if (offset < 0x200) {
        s->regs[offset / 4] = value;
    }
}

static const MemoryRegionOps hsmmc_ops = {
    .read = hsmmc_read,
    .write = hsmmc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * MMCHS_RSP10..RSP76. For a 136-bit response the OMAP controller returns bits
 * 127:0 including the CRC byte; the SDHCI standard returns bits 127:8.
 */
static uint64_t hsmmc_response_read(void *opaque, hwaddr offset, unsigned size)
{
    SDHCIState *sdhci = &DRA7_HSMMC(opaque)->sdhci;
    unsigned i = offset / 4;

    if ((sdhci->cmdreg & 3) != 1) {             /* RSP_TYPE: 136 bits */
        return sdhci->rspreg[i];
    }
    return sdhci->rspreg[i] << 8 | (i ? sdhci->rspreg[i - 1] >> 24 : 0);
}

static void hsmmc_response_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
}

static const MemoryRegionOps hsmmc_response_ops = {
    .read = hsmmc_response_read,
    .write = hsmmc_response_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static const VMStateDescription hsmmc_vmstate = {
    .name = TYPE_DRA7_HSMMC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Dra7HsmmcState, 0x200 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void hsmmc_reset(DeviceState *dev)
{
    memset(DRA7_HSMMC(dev)->regs, 0, sizeof(DRA7_HSMMC(dev)->regs));
}

static void hsmmc_realize(DeviceState *dev, Error **errp)
{
    Dra7HsmmcState *s = DRA7_HSMMC(dev);
    SysBusDevice *host = SYS_BUS_DEVICE(&s->sdhci);

    /* 3.3 V, 3.0 V, 1.8 V, high speed, ADMA2, 1024 byte blocks, 48 MHz */
    object_property_set_uint(OBJECT(host), "capareg", 0x07690080, &error_abort);
    object_property_set_uint(OBJECT(host), "sd-spec-version", 3, &error_abort);
    if (!sysbus_realize(host, errp)) {
        return;
    }
    memory_region_add_subregion(&s->container, 0x200,
                                sysbus_mmio_get_region(host, 0));
    memory_region_add_subregion_overlap(&s->container, 0x210, &s->response, 1);
    sysbus_pass_irq(SYS_BUS_DEVICE(dev), host);
    object_property_add_alias(OBJECT(dev), "sd-bus", OBJECT(host), "sd-bus");
}

static void hsmmc_init(Object *obj)
{
    Dra7HsmmcState *s = DRA7_HSMMC(obj);

    memory_region_init(&s->container, obj, "dra7-hsmmc-container", 0x1000);
    memory_region_init_io(&s->iomem, obj, &hsmmc_ops, s, TYPE_DRA7_HSMMC,
                          0x1000);
    memory_region_init_io(&s->response, obj, &hsmmc_response_ops, s,
                          "dra7-hsmmc-response", 0x10);
    memory_region_add_subregion_overlap(&s->container, 0, &s->iomem, -1);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->container);
    object_initialize_child(obj, "sdhci", &s->sdhci, TYPE_SYSBUS_SDHCI);
}

static void hsmmc_class_init(ObjectClass *klass, void *data)
{
    DEVICE_CLASS(klass)->realize = hsmmc_realize;
    DEVICE_CLASS(klass)->vmsd = &hsmmc_vmstate;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), hsmmc_reset);
}

/* ------------------------------------------------------------------------
 * General purpose timer: up-counter with overflow interrupt and auto reload.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Dra7TimerState, DRA7_TIMER)

#define TIMER_ST_OVF 2
#define TIMER_MAX_OWED 5000

struct Dra7TimerState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer *overflow;
    uint32_t freq;
    uint32_t tclr, tldr, count, status, enable;
    int64_t epoch;                              /* when "count" was valid */
    uint32_t owed;                              /* overflows not yet delivered */
    uint32_t regs[0x100 / 4];
};

static uint32_t timer_rate(Dra7TimerState *s)
{
    return s->tclr & 0x20 ? s->freq >> (((s->tclr >> 2) & 7) + 1) : s->freq;
}

static uint32_t timer_count(Dra7TimerState *s)
{
    uint64_t count = s->count;

    if (s->tclr & 1) {
        count += muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->epoch,
                          timer_rate(s), NANOSECONDS_PER_SECOND);
        if (count >> 32) {              /* timer_overflow() has yet to run */
            count = s->tclr & 2 ? s->tldr + (count - (1ull << 32)) %
                                  ((1ull << 32) - s->tldr) : 0;
        }
    }
    return count;
}

static void timer_schedule(Dra7TimerState *s)
{
    if (s->tclr & 1) {
        timer_mod(s->overflow, s->epoch +
                  muldiv64(0x100000000ull - s->count, NANOSECONDS_PER_SECOND,
                           timer_rate(s)) + 1);
    } else {
        timer_del(s->overflow);
    }
}

static void timer_load(Dra7TimerState *s, uint32_t count)
{
    s->count = count;
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_schedule(s);
}

static void timer_update(Dra7TimerState *s)
{
    qemu_set_irq(s->irq, (s->status & s->enable) != 0);
}

static void timer_reset(DeviceState *dev)
{
    Dra7TimerState *s = DRA7_TIMER(dev);

    timer_del(s->overflow);
    s->tclr = s->tldr = s->count = s->status = s->enable = s->owed = 0;
    memset(s->regs, 0, sizeof(s->regs));
    timer_update(s);
}

static void timer_overflow(void *opaque)
{
    Dra7TimerState *s = opaque;

    if (s->tclr & 2) {
        /*
         * Keep the period exact when this callback runs late, and queue the
         * overflows the guest has not acknowledged, so its clock stays right.
         */
        int64_t period = muldiv64(0x100000000ull - s->tldr,
                                  NANOSECONDS_PER_SECOND, timer_rate(s));
        int64_t start = s->epoch + muldiv64(0x100000000ull - s->count,
                                            NANOSECONDS_PER_SECOND,
                                            timer_rate(s));
        int64_t missed = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - start) /
                         period;

        if (s->enable & TIMER_ST_OVF) {
            s->owed = MIN(s->owed + missed + !!(s->status & TIMER_ST_OVF),
                          TIMER_MAX_OWED);
        }
        s->status |= TIMER_ST_OVF;
        s->count = s->tldr;
        s->epoch = start + missed * period;
        timer_schedule(s);
    } else {
        s->status |= TIMER_ST_OVF;
        s->count = 0;
        s->tclr &= ~1;
    }
    timer_update(s);
}

/* The overflow that is due although the main loop had no turn for it yet */
static void timer_catch_up(Dra7TimerState *s)
{
    if (timer_pending(s->overflow) &&
        timer_expired(s->overflow, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL))) {
        timer_del(s->overflow);
        timer_overflow(s);
    }
}

static uint64_t timer_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7TimerState *s = opaque;

    switch (offset) {
    case 0x00:
        return 0x40000100;
    case 0x24:
        timer_catch_up(s);
        return s->status;
    case 0x28:
        timer_catch_up(s);
        return s->status & s->enable;
    case 0x2c: case 0x30:
        return s->enable;
    case 0x38:
        timer_catch_up(s);              /* a single shot clears its start bit */
        return s->tclr;
    case 0x3c:
        return timer_count(s);
    case 0x40:
        return s->tldr;
    case 0x48:                                  /* TWPS: nothing pending */
        return 0;
    default:
        return s->regs[(offset & 0xff) / 4];
    }
}

static void timer_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Dra7TimerState *s = opaque;
    uint32_t now;

    switch (offset) {
    case 0x10:                                  /* TIOCP_CFG soft reset */
        if (value & 1) {
            timer_reset(DEVICE(s));
        }
        s->regs[0x10 / 4] = value & ~1;
        break;
    case 0x24:
        s->status |= value;
        break;
    case 0x28:
        s->status &= ~value;
        if ((value & TIMER_ST_OVF) && s->owed) {
            s->owed--;
            s->status |= TIMER_ST_OVF;
        }
        break;
    case 0x2c:
        timer_catch_up(s);
        s->enable |= value;
        break;
    case 0x30:
        timer_catch_up(s);
        s->enable &= ~value;
        if (value & TIMER_ST_OVF) {
            s->owed = 0;
        }
        break;
    case 0x38:
        timer_catch_up(s);
        now = timer_count(s);
        s->tclr = value;
        if ((value & 3) != 3) {
            s->owed = 0;                        /* late ones of this run */
        }
        timer_load(s, now);
        break;
    case 0x3c:
        timer_catch_up(s);
        s->owed = 0;
        timer_load(s, value);
        break;
    case 0x40:
        timer_catch_up(s);              /* what is due still takes the old value */
        s->tldr = value;
        break;
    case 0x44:                                  /* TTGR: reload now */
        timer_catch_up(s);
        s->owed = 0;
        timer_load(s, s->tldr);
        break;
    default:
        s->regs[(offset & 0xff) / 4] = value;
        break;
    }
    timer_update(s);
}

static const MemoryRegionOps timer_ops = {
    .read = timer_read,
    .write = timer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static const VMStateDescription timer_vmstate = {
    .name = TYPE_DRA7_TIMER,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(overflow, Dra7TimerState),
        VMSTATE_UINT32(tclr, Dra7TimerState),
        VMSTATE_UINT32(tldr, Dra7TimerState),
        VMSTATE_UINT32(count, Dra7TimerState),
        VMSTATE_UINT32(status, Dra7TimerState),
        VMSTATE_UINT32(enable, Dra7TimerState),
        VMSTATE_INT64(epoch, Dra7TimerState),
        VMSTATE_UINT32(owed, Dra7TimerState),
        VMSTATE_UINT32_ARRAY(regs, Dra7TimerState, 0x100 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void timer_init_instance(Object *obj)
{
    Dra7TimerState *s = DRA7_TIMER(obj);

    s->overflow = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer_overflow, s);
    memory_region_init_io(&s->iomem, obj, &timer_ops, s, TYPE_DRA7_TIMER,
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property timer_properties[] = {
    DEFINE_PROP_UINT32("freq", Dra7TimerState, freq, 19200000),
};

static void timer_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), timer_reset);
    DEVICE_CLASS(klass)->vmsd = &timer_vmstate;
    device_class_set_props(DEVICE_CLASS(klass), timer_properties);
}

static const TypeInfo dra7_types[] = {
    {
        .name = TYPE_DRA7_REGFILE,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7RegfileState),
        .instance_init = regfile_init,
        .class_init = regfile_class_init,
    }, {
        .name = TYPE_DRA7_UART,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7UartState),
        .instance_init = uart_init,
        .class_init = uart_class_init,
    }, {
        .name = TYPE_DRA7_GPIO,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7GpioState),
        .instance_init = gpio_init,
        .class_init = gpio_class_init,
    }, {
        .name = TYPE_DRA7_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7I2cState),
        .instance_init = i2c_init,
        .class_init = i2c_class_init,
    }, {
        .name = TYPE_DRA7_HSMMC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7HsmmcState),
        .instance_init = hsmmc_init,
        .class_init = hsmmc_class_init,
    }, {
        .name = TYPE_DRA7_TIMER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7TimerState),
        .instance_init = timer_init_instance,
        .class_init = timer_class_init,
    },
};

DEFINE_TYPES(dra7_types)
