/*
 * TI OMAP5432 peripherals used by the SYNC 3 firmware: UART, GPIO, I2C and
 * general purpose timer.
 *
 * The register layouts are those of the OMAP4/5 generation (Linux:
 * 8250_omap, gpio-omap "ti,omap4-gpio", i2c-omap "ti,omap4-i2c", timer
 * "ti,omap5430-timer"). Derived from the DRA74x models of the vp4r project.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/fifo8.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "chardev/char-fe.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "omap5.h"

/* ------------------------------------------------------------------------
 * UART: 16550 register set with the OMAP banked registers. Transmission is
 * instantaneous. A real line does not wait for its reader, so what the reader
 * (a pipe) does not take yet waits here, not in the guest's FIFO.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Omap5UartState, OMAP5_UART)

#define UART_FIFO_SIZE 64
#define UART_WAITING   MiB
#define UART_LCR_CONFIG_MODE_B 0xbf
#define UART_IER_RX  0x01
#define UART_IER_THR 0x02

struct Omap5UartState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    CharBackend chr;
    qemu_irq irq;
    Fifo8 rx;
    GByteArray *waiting;                /* sent, but not taken by the reader */
    guint watch;
    bool thr_pending;
    uint8_t ier, lcr, mcr, efr, spr, tcr, tlr, dll, dlh;
    uint32_t regs[0x100 / 4];
};

static void uart_update(Omap5UartState *s)
{
    qemu_set_irq(s->irq, ((s->ier & UART_IER_RX) && !fifo8_is_empty(&s->rx)) ||
                         ((s->ier & UART_IER_THR) && s->thr_pending));
}

static bool uart_tcr_tlr(Omap5UartState *s)
{
    return (s->efr & 0x10) && (s->mcr & 0x40);
}

static void uart_reset(DeviceState *dev);

static gboolean uart_flush(void *unused, GIOCondition condition, void *opaque)
{
    Omap5UartState *s = opaque;
    int n = 1;

    while (s->waiting->len && n > 0) {
        n = qemu_chr_fe_write(&s->chr, s->waiting->data, s->waiting->len);
        if (n > 0) {
            g_byte_array_remove_range(s->waiting, 0, n);
        }
    }
    if (s->waiting->len && n < 0 && errno == EAGAIN) {
        if (!s->watch) {
            s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                             uart_flush, s);
        }
        if (s->watch) {
            return G_SOURCE_CONTINUE;
        }
    }
    g_byte_array_set_size(s->waiting, 0);       /* no reader any more */
    s->watch = 0;
    return G_SOURCE_REMOVE;
}

/* Never waits: the caller has the emulator's main lock. */
static void uart_send(Omap5UartState *s, uint8_t ch)
{
    if (s->waiting->len >= UART_WAITING) {
        OMAP5_LIMIT("nobody reads a serial port, its output is lost after %d "
                    "bytes", (int)UART_WAITING);
        return;
    }
    g_byte_array_append(s->waiting, &ch, 1);
    if (!s->watch) {
        uart_flush(NULL, 0, s);
    }
}

/* The registers are bytes, each in a word of its own. */
static uint64_t uart_read(void *opaque, hwaddr offset, unsigned size)
{
    Omap5UartState *s = opaque;
    uint32_t ret = 0;

    if (offset & 3) {
        return 0;
    }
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
               : 0x60 | !fifo8_is_empty(&s->rx);
    case 0x18:
        return uart_tcr_tlr(s) ? s->tcr : 0xb0; /* MSR: DCD, DSR, CTS */
    case 0x1c:
        return uart_tcr_tlr(s) ? s->tlr : s->spr;
    case 0x44:                                  /* SSR: TX FIFO never full */
        return 0;
    case 0x50:
        return 0x50410602;                      /* MVR */
    case 0x58:
        return 1;                               /* SYSS: reset done */
    case 0x64:
        return fifo8_num_used(&s->rx);
    case 0x68:
        return 0;
    default:
        return s->regs[(offset & 0xff) / 4];
    }
}

static void uart_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Omap5UartState *s = opaque;
    uint8_t ch = value;

    if (offset & 3) {
        return;
    }
    switch (offset) {
    case 0x00:
        if (s->lcr & 0x80) {
            s->dll = ch;
            return;
        }
        uart_send(s, ch);
        s->thr_pending = true;
        break;
    case 0x04:
        if (s->lcr & 0x80) {
            s->dlh = ch;
            return;
        }
        if (ch & ~s->ier & UART_IER_THR) {
            s->thr_pending = true;
        }
        s->ier = ch;
        break;
    case 0x08:
        if (s->lcr == UART_LCR_CONFIG_MODE_B) {
            s->efr = ch;
        } else if (ch & 0x02) {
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
    return fifo8_num_free(&OMAP5_UART(opaque)->rx);
}

static void uart_receive(void *opaque, const uint8_t *buf, int size)
{
    Omap5UartState *s = opaque;

    fifo8_push_all(&s->rx, buf, size);
    uart_update(s);
}

static const VMStateDescription uart_vmstate = {
    .name = TYPE_OMAP5_UART,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO8(rx, Omap5UartState),
        VMSTATE_BOOL(thr_pending, Omap5UartState),
        VMSTATE_UINT8(ier, Omap5UartState),
        VMSTATE_UINT8(lcr, Omap5UartState),
        VMSTATE_UINT8(mcr, Omap5UartState),
        VMSTATE_UINT8(efr, Omap5UartState),
        VMSTATE_UINT8(spr, Omap5UartState),
        VMSTATE_UINT8(tcr, Omap5UartState),
        VMSTATE_UINT8(tlr, Omap5UartState),
        VMSTATE_UINT8(dll, Omap5UartState),
        VMSTATE_UINT8(dlh, Omap5UartState),
        VMSTATE_UINT32_ARRAY(regs, Omap5UartState, 0x100 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void uart_reset(DeviceState *dev)
{
    Omap5UartState *s = OMAP5_UART(dev);

    fifo8_reset(&s->rx);
    s->thr_pending = false;
    s->ier = s->lcr = s->mcr = s->efr = s->spr = s->tcr = s->tlr = 0;
    s->dll = s->dlh = 0;
    memset(s->regs, 0, sizeof(s->regs));
    uart_update(s);
    qemu_chr_fe_accept_input(&s->chr);
}

static void uart_realize(DeviceState *dev, Error **errp)
{
    Omap5UartState *s = OMAP5_UART(dev);

    fifo8_create(&s->rx, UART_FIFO_SIZE);
    s->waiting = g_byte_array_new();
    qemu_chr_fe_set_handlers(&s->chr, uart_can_receive, uart_receive, NULL,
                             NULL, s, NULL, true);
}

static void uart_init(Object *obj)
{
    Omap5UartState *s = OMAP5_UART(obj);

    memory_region_init_io(&s->iomem, obj, &uart_ops, s, TYPE_OMAP5_UART, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property uart_properties[] = {
    DEFINE_PROP_CHR("chardev", Omap5UartState, chr),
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
OBJECT_DECLARE_SIMPLE_TYPE(Omap5GpioState, OMAP5_GPIO)

struct Omap5GpioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq[2];
    uint32_t straps;
    uint32_t driven, external;      /* input lines in use and their levels */
    uint32_t oe, out, status[2], enable[2];
    uint32_t regs[0x200 / 4];
    qemu_irq pin[32];               /* output lines */
};

static uint32_t gpio_levels(Omap5GpioState *s)
{
    uint32_t in = (s->straps & ~s->driven) | s->external;

    return (in & s->oe) | (s->out & ~s->oe);
}

static void gpio_update(Omap5GpioState *s)
{
    /* level detect 0 at 0x140, level detect 1 at 0x144 */
    uint32_t level = (s->regs[0x140 / 4] & ~gpio_levels(s)) |
                     (s->regs[0x144 / 4] & gpio_levels(s));

    for (int i = 0; i < 2; i++) {
        s->status[i] |= level & s->enable[i];
        qemu_set_irq(s->irq[i], (s->status[i] & s->enable[i]) != 0);
    }
}

/* Pins that are outputs now; a floating pin counts as low. */
static void gpio_drive(Omap5GpioState *s)
{
    for (int i = 0; i < 32; i++) {
        qemu_set_irq(s->pin[i], (s->out & ~s->oe) >> i & 1);
    }
}

/* An input line moved: latch the edges the guest asked for. */
static void gpio_input(void *opaque, int pin, int level)
{
    Omap5GpioState *s = opaque;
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

static uint32_t gpio_register(Omap5GpioState *s, hwaddr offset)
{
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

static uint64_t gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    return omap5_part(gpio_register(opaque, offset & ~3), offset, size);
}

static void gpio_reset(DeviceState *dev)
{
    Omap5GpioState *s = OMAP5_GPIO(dev);

    s->oe = 0xffffffff;
    s->out = 0;
    memset(s->status, 0, sizeof(s->status));
    memset(s->enable, 0, sizeof(s->enable));
    memset(s->regs, 0, sizeof(s->regs));
    gpio_drive(s);
    gpio_update(s);
}

static void gpio_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Omap5GpioState *s = opaque;
    hwaddr reg = offset & ~3;
    /* AudioDriver writes byte by byte; the other bytes stay as they are */
    uint32_t old = reg == 0x134 ? s->oe : reg == 0x13c ? s->out :
                   (reg >= 0x24 && reg <= 0x40) || reg == 0x190 ||
                   reg == 0x194 ? 0 : s->regs[reg / 4];

    value = omap5_merge(old, offset, value, size);
    offset = reg;
    switch (offset) {
    case 0x010:                                 /* SYSCONFIG: soft reset */
        if (value & 2) {
            gpio_reset(DEVICE(s));
        }
        s->regs[0x010 / 4] = value & ~2;
        return;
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
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static const VMStateDescription gpio_vmstate = {
    .name = TYPE_OMAP5_GPIO,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(driven, Omap5GpioState),
        VMSTATE_UINT32(external, Omap5GpioState),
        VMSTATE_UINT32(oe, Omap5GpioState),
        VMSTATE_UINT32(out, Omap5GpioState),
        VMSTATE_UINT32_ARRAY(status, Omap5GpioState, 2),
        VMSTATE_UINT32_ARRAY(enable, Omap5GpioState, 2),
        VMSTATE_UINT32_ARRAY(regs, Omap5GpioState, 0x200 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void gpio_init(Object *obj)
{
    Omap5GpioState *s = OMAP5_GPIO(obj);

    memory_region_init_io(&s->iomem, obj, &gpio_ops, s, TYPE_OMAP5_GPIO, 0x200);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[0]);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[1]);
    qdev_init_gpio_in(DEVICE(obj), gpio_input, 32);
    qdev_init_gpio_out(DEVICE(obj), s->pin, 32);
}

static const Property gpio_properties[] = {
    DEFINE_PROP_UINT32("straps", Omap5GpioState, straps, 0),
};

static void gpio_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), gpio_reset);
    DEVICE_CLASS(klass)->vmsd = &gpio_vmstate;
    device_class_set_props(DEVICE_CLASS(klass), gpio_properties);
}

/* ------------------------------------------------------------------------
 * I2C controller (OMAP4+ register layout), master mode. An address without a
 * device on the QEMU bus is answered with NACK.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Omap5I2cState, OMAP5_I2C)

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

struct Omap5I2cState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    I2CBus *bus;
    qemu_irq irq;
    uint32_t stat, enable, con, sa, cnt, buf, left;
    uint32_t called;        /* address of the transfer that is active */
    bool active;
    bool nacked;            /* bus held after a NACK until the stop bit */
    uint8_t fifo[64];       /* transmit bytes written before the start */
    uint32_t filled;
    uint32_t regs[0x100 / 4];
};

static void i2c_update(Omap5I2cState *s)
{
    qemu_set_irq(s->irq, (s->stat & s->enable) != 0);
}

/* Raise the status bits for the next byte, or finish the transfer. */
static void i2c_step(Omap5I2cState *s)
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

static void i2c_start(Omap5I2cState *s)
{
    s->con &= ~I2C_CON_STT;
    s->left = s->cnt;
    if (s->active && s->called != s->sa) {
        /* a repeated start: QEMU's bus would go on with the same device */
        i2c_end_transfer(s->bus);
        s->active = false;
    }
    s->called = s->sa;
    if (i2c_start_transfer(s->bus, s->sa & 0x7f, !(s->con & I2C_CON_TRX))) {
        s->stat |= I2C_ST_NACK;
        if (s->active) {
            i2c_end_transfer(s->bus);
        }
        s->active = false;
        s->filled = 0;
        if (s->con & I2C_CON_STP) {
            s->stat |= I2C_ST_BF | I2C_ST_ARDY;
            s->con &= ~(I2C_CON_STP | I2C_CON_MST);
        } else {
            s->nacked = true;
        }
        return;
    }
    s->nacked = false;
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

static uint32_t i2c_register(Omap5I2cState *s, hwaddr offset)
{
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

static uint64_t i2c_read(void *opaque, hwaddr offset, unsigned size)
{
    if ((offset & ~3) == 0x9c && (offset & 3)) {
        return 0;                               /* the data are bytes */
    }
    return omap5_part(i2c_register(opaque, offset & ~3), offset, size);
}

static void i2c_reset(DeviceState *dev)
{
    Omap5I2cState *s = OMAP5_I2C(dev);

    if (s->active) {
        i2c_end_transfer(s->bus);
    }
    s->stat = s->enable = s->con = s->sa = s->cnt = s->buf = s->left = 0;
    s->filled = s->called = 0;
    s->active = s->nacked = false;
    memset(s->regs, 0, sizeof(s->regs));
    i2c_update(s);
}

/* What the bytes of a register that a write does not touch are, or 0 */
static uint32_t i2c_kept(Omap5I2cState *s, hwaddr offset)
{
    switch (offset) {
    case 0x28: case 0x2c: case 0x30: case 0x88: case 0x9c:
        return 0;                               /* ones do something */
    case 0x84:
        return s->enable;
    case 0x94:
        return s->buf;
    case 0x98:
        return s->cnt;
    case 0xa4:
        return s->con;
    case 0xac:
        return s->sa;
    default:
        return s->regs[(offset & 0xff) / 4];
    }
}

static void i2c_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Omap5I2cState *s = opaque;

    if ((offset & ~3) == 0x9c && (offset & 3)) {
        return;
    }
    value = omap5_merge(i2c_kept(s, offset & ~3), offset, value, size);
    offset &= ~3;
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
            s->active = s->nacked = false;
            s->stat = 0;
        } else if ((value & (I2C_CON_STT | I2C_CON_MST)) ==
                   (I2C_CON_STT | I2C_CON_MST)) {
            i2c_start(s);
        } else if ((value & I2C_CON_STP) && s->nacked) {
            s->nacked = false;
            s->stat |= I2C_ST_BF | I2C_ST_ARDY;
            s->con &= ~(I2C_CON_STP | I2C_CON_MST);
        } else if ((value & I2C_CON_STP) && s->active) {
            i2c_step(s);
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
    .name = TYPE_OMAP5_I2C,
    .version_id = 3,
    .minimum_version_id = 3,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(stat, Omap5I2cState),
        VMSTATE_UINT32(enable, Omap5I2cState),
        VMSTATE_UINT32(con, Omap5I2cState),
        VMSTATE_UINT32(sa, Omap5I2cState),
        VMSTATE_UINT32(cnt, Omap5I2cState),
        VMSTATE_UINT32(buf, Omap5I2cState),
        VMSTATE_UINT32(left, Omap5I2cState),
        VMSTATE_UINT32(called, Omap5I2cState),
        VMSTATE_BOOL(active, Omap5I2cState),
        VMSTATE_BOOL(nacked, Omap5I2cState),
        VMSTATE_UINT8_ARRAY(fifo, Omap5I2cState, 64),
        VMSTATE_UINT32(filled, Omap5I2cState),
        VMSTATE_UINT32_ARRAY(regs, Omap5I2cState, 0x100 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void i2c_init(Object *obj)
{
    Omap5I2cState *s = OMAP5_I2C(obj);

    memory_region_init_io(&s->iomem, obj, &i2c_ops, s, TYPE_OMAP5_I2C, 0x1000);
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
 * General purpose timer: up-counter with overflow interrupt and auto reload.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Omap5TimerState, OMAP5_TIMER)

#define TIMER_ST_OVF 2
#define TIMER_MAX_OWED 5000

struct Omap5TimerState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer *overflow;
    uint32_t freq;
    uint32_t tclr, tldr, count, status, enable;
    int64_t epoch;                              /* when "count" was valid */
    uint32_t owed;          /* interrupts that the guest is still to get */
    uint32_t regs[0x100 / 4];
};

static uint32_t timer_rate(Omap5TimerState *s)
{
    return s->tclr & 0x20 ? s->freq >> (((s->tclr >> 2) & 7) + 1) : s->freq;
}

/* Since "count" was valid, without a look at an overflow */
static uint64_t timer_ticks(Omap5TimerState *s)
{
    if (!(s->tclr & 1)) {
        return 0;
    }
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->epoch,
                    timer_rate(s), NANOSECONDS_PER_SECOND);
}

/* Only after timer_catch_up() */
static uint32_t timer_count(Omap5TimerState *s)
{
    return s->count + timer_ticks(s);
}

/* A period that is too short for the emulator: the overflows are counted. */
static void timer_schedule(Omap5TimerState *s)
{
    if (s->tclr & 1) {
        int64_t next = s->epoch +
                       muldiv64(0x100000000ull - s->count,
                                NANOSECONDS_PER_SECOND, timer_rate(s)) + 1;

        timer_mod(s->overflow,
                  MAX(next, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                            (s->tclr & 2 ? OMAP5_TIMER_MIN_NS : 0)));
    } else {
        timer_del(s->overflow);
    }
}

static void timer_load(Omap5TimerState *s, uint32_t count)
{
    s->count = count;
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_schedule(s);
}

static void timer_update(Omap5TimerState *s)
{
    qemu_set_irq(s->irq, (s->status & s->enable) != 0);
}

static void timer_overflow(void *opaque)
{
    Omap5TimerState *s = opaque;

    if (s->tclr & 2) {
        /*
         * Keep the period exact when this callback runs late, and queue the
         * interrupts the guest has not acknowledged, so its clock stays right.
         * The chip has one bit for them; that is all there is, too, if the
         * guest does not want the interrupt.
         */
        int64_t period = muldiv64(0x100000000ull - s->tldr,
                                  NANOSECONDS_PER_SECOND, timer_rate(s));
        int64_t start = s->epoch + muldiv64(0x100000000ull - s->count,
                                            NANOSECONDS_PER_SECOND,
                                            timer_rate(s));
        int64_t missed = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - start) /
                         period;
        int64_t wanted = s->owed + missed +
                                !!(s->status & TIMER_ST_OVF);

        if (period < OMAP5_TIMER_MIN_NS) {
            OMAP5_LIMIT("a timer with a period of %" PRId64 " ns interrupts "
                        "every %d ns", period, OMAP5_TIMER_MIN_NS);
        }
        if (!(s->enable & TIMER_ST_OVF)) {
            wanted = 0;
        } else if (wanted >= TIMER_MAX_OWED) {
            OMAP5_LIMIT("more than %d interrupts of a timer wait for the "
                        "guest, others are lost", TIMER_MAX_OWED);
        }
        s->owed = MIN(wanted, TIMER_MAX_OWED);
        s->status |= TIMER_ST_OVF;
        s->count = s->tldr;
        s->epoch = start + missed * period;
        timer_schedule(s);
    } else {
        s->status |= TIMER_ST_OVF;
        s->count = 0;
        s->tclr &= ~1;
        timer_del(s->overflow);         /* if the guest was here before it */
    }
    timer_update(s);
}

/* The guest looks: an overflow whose callback is still to come has happened. */
static void timer_catch_up(Omap5TimerState *s)
{
    if (timer_ticks(s) >= 0x100000000ull - s->count) {
        timer_overflow(s);
    }
}

static uint32_t timer_register(Omap5TimerState *s, hwaddr offset)
{
    switch (offset) {
    case 0x00:
        return 0x40000100;
    case 0x24:
        return s->status;
    case 0x28:
        return s->status & s->enable;
    case 0x2c: case 0x30:
        return s->enable;
    case 0x38:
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

static uint64_t timer_read(void *opaque, hwaddr offset, unsigned size)
{
    timer_catch_up(opaque);
    return omap5_part(timer_register(opaque, offset & ~3), offset, size);
}

static void timer_reset(DeviceState *dev)
{
    Omap5TimerState *s = OMAP5_TIMER(dev);

    timer_del(s->overflow);
    s->tclr = s->tldr = s->count = s->status = s->enable = s->owed = 0;
    memset(s->regs, 0, sizeof(s->regs));
    timer_update(s);
}

static void timer_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Omap5TimerState *s = opaque;
    uint32_t now, kept;

    timer_catch_up(s);
    /* the registers from 0x24 to 0x30 and 0x44 do something with ones */
    kept = (offset & ~3) >= 0x24 && (offset & ~3) <= 0x30 ? 0
           : timer_register(s, offset & ~3);
    value = omap5_merge(kept, offset, value, size);
    offset &= ~3;
    switch (offset) {
    case 0x10:                                  /* TIOCP_CFG: soft reset */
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
        s->enable |= value;
        break;
    case 0x30:
        s->enable &= ~value;
        if (value & TIMER_ST_OVF) {
            s->owed = 0;
        }
        break;
    case 0x38:
        now = timer_count(s);
        s->tclr = value;
        if ((value & 3) != 3) {                 /* stopped, or a single shot */
            s->owed = 0;
        }
        timer_load(s, now);
        break;
    case 0x3c:
        s->owed = 0;
        timer_load(s, value);
        break;
    case 0x40:
        s->tldr = value;
        break;
    case 0x44:                                  /* TTGR: reload now */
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
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static const VMStateDescription timer_vmstate = {
    .name = TYPE_OMAP5_TIMER,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(overflow, Omap5TimerState),
        VMSTATE_UINT32(tclr, Omap5TimerState),
        VMSTATE_UINT32(tldr, Omap5TimerState),
        VMSTATE_UINT32(count, Omap5TimerState),
        VMSTATE_UINT32(status, Omap5TimerState),
        VMSTATE_UINT32(enable, Omap5TimerState),
        VMSTATE_INT64(epoch, Omap5TimerState),
        VMSTATE_UINT32(owed, Omap5TimerState),
        VMSTATE_UINT32_ARRAY(regs, Omap5TimerState, 0x100 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void timer_init_instance(Object *obj)
{
    Omap5TimerState *s = OMAP5_TIMER(obj);

    s->overflow = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer_overflow, s);
    memory_region_init_io(&s->iomem, obj, &timer_ops, s, TYPE_OMAP5_TIMER,
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property timer_properties[] = {
    DEFINE_PROP_UINT32("freq", Omap5TimerState, freq, 19200000),
};

static void timer_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), timer_reset);
    DEVICE_CLASS(klass)->vmsd = &timer_vmstate;
    device_class_set_props(DEVICE_CLASS(klass), timer_properties);
}

static const TypeInfo omap5_periph_types[] = {
    {
        .name = TYPE_OMAP5_UART,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5UartState),
        .instance_init = uart_init,
        .class_init = uart_class_init,
    }, {
        .name = TYPE_OMAP5_GPIO,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5GpioState),
        .instance_init = gpio_init,
        .class_init = gpio_class_init,
    }, {
        .name = TYPE_OMAP5_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5I2cState),
        .instance_init = i2c_init,
        .class_init = i2c_class_init,
    }, {
        .name = TYPE_OMAP5_TIMER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5TimerState),
        .instance_init = timer_init_instance,
        .class_init = timer_class_init,
    },
};

DEFINE_TYPES(omap5_periph_types)
