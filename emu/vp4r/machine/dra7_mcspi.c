/*
 * McSPI of the DRA74x as SPI master. Modelled is what QNX's spi-omap4430 uses
 * for transfers without DMA: channel 0 with FIFO, the word counter with its
 * end-of-word interrupt, and the manually driven chip select. DMA requests are
 * not raised; a driver that turns them on is logged.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/fifo32.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/module.h"
#include "hw/irq.h"
#include "hw/ssi/ssi.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "dra7_mcspi.h"

OBJECT_DECLARE_SIMPLE_TYPE(Dra7McspiMasterState, DRA7_MCSPI)

#define SPI_SYSCONFIG   0x110
#define SPI_SYSSTATUS   0x114
#define SPI_IRQSTATUS   0x118
#define SPI_IRQENABLE   0x11c
#define SPI_CH0CONF     0x12c
#define SPI_CH0STAT     0x130
#define SPI_CH0CTRL     0x134
#define SPI_TX0         0x138
#define SPI_RX0         0x13c
#define SPI_XFERLEVEL   0x17c

#define IRQ_TX0_EMPTY   (1u << 0)
#define IRQ_RX0_FULL    (1u << 2)
#define IRQ_EOW         (1u << 17)
#define CONF_DMA        (3u << 14)
#define CONF_FORCE      (1u << 20)      /* chip select asserted */
#define CONF_FFER       (1u << 28)
#define CONF_CLKG       (1u << 29)
#define FIFO_BYTES      64
#define BURST_NS        1000000         /* see spi_tick() */

struct Dra7McspiMasterState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq, cs;
    SSIBus *bus;
    Fifo32 tx, rx;
    QEMUTimer *timer;
    int64_t due;                /* when the word being sent is through */
    uint32_t left;              /* words until end of word count */
    uint32_t regs[0x200 / 4];
};

static unsigned spi_word_bits(Dra7McspiMasterState *s)
{
    return extract32(s->regs[SPI_CH0CONF / 4], 7, 5) + 1;
}

/* Time on the wire of one word, from the 48 MHz clock and the divider */
static int64_t spi_word_ns(Dra7McspiMasterState *s)
{
    uint32_t conf = s->regs[SPI_CH0CONF / 4];
    unsigned divider = extract32(conf, 2, 4);

    if (conf & CONF_CLKG) {             /* any ratio, not powers of two */
        divider = ((s->regs[SPI_CH0CTRL / 4] >> 4) & 0xff0) + divider + 1;
    } else {
        divider = 1 << divider;
    }
    return (int64_t)spi_word_bits(s) * divider * 1000 / 48;
}

/* Bytes in the receive FIFO that make it count as full */
static unsigned spi_rx_level(Dra7McspiMasterState *s)
{
    return s->regs[SPI_CH0CONF / 4] & CONF_FFER ?
           extract32(s->regs[SPI_XFERLEVEL / 4], 8, 8) + 1 : 1;
}

static void spi_update(Dra7McspiMasterState *s)
{
    qemu_set_irq(s->irq, (s->regs[SPI_IRQSTATUS / 4] &
                          s->regs[SPI_IRQENABLE / 4]) != 0);
}

static void spi_word(Dra7McspiMasterState *s, uint32_t word)
{
    unsigned bytes = DIV_ROUND_UP(spi_word_bits(s), 8);
    unsigned before = fifo32_num_used(&s->rx) * bytes;

    word = ssi_transfer(s->bus, word);
    if (fifo32_is_full(&s->rx)) {
        qemu_log_mask(LOG_GUEST_ERROR, "mcspi: receive overrun\n");
    } else {
        fifo32_push(&s->rx, word);
        /* on reaching the level: the driver clears this before it reads */
        if (before < spi_rx_level(s) && before + bytes >= spi_rx_level(s)) {
            s->regs[SPI_IRQSTATUS / 4] |= IRQ_RX0_FULL;
        }
    }
    if (s->left && !--s->left) {
        s->regs[SPI_IRQSTATUS / 4] |= IRQ_EOW;
    }
}

/*
 * Words take their time on the wire, counted from the last write to the FIFO.
 * The guest's driver depends on it: it fills the FIFO with interrupts on, and
 * would send words twice if the interrupt for received words came before it is
 * done. On the real unit the 64 us of 16 bytes at 2 MHz are plenty. Here one
 * other interrupt in between takes longer than that, so a burst that will raise
 * the interrupt lasts at least BURST_NS: a deviation from the real timing.
 */
static void spi_tick(void *opaque)
{
    Dra7McspiMasterState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), word = spi_word_ns(s);

    while (!fifo32_is_empty(&s->tx) && s->due <= now) {
        spi_word(s, fifo32_pop(&s->tx));
        s->due += word;
    }
    if (fifo32_is_empty(&s->tx)) {
        s->regs[SPI_IRQSTATUS / 4] |= IRQ_TX0_EMPTY;
    } else {
        timer_mod(s->timer, s->due + (fifo32_num_used(&s->tx) - 1) * word);
    }
    spi_update(s);
}

static void spi_send(Dra7McspiMasterState *s, uint32_t word)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), time;
    unsigned count;

    if (!(s->regs[SPI_CH0CTRL / 4] & 1)) {
        qemu_log_mask(LOG_GUEST_ERROR, "mcspi: write to a closed channel\n");
        return;
    }
    if (fifo32_is_full(&s->tx)) {
        qemu_log_mask(LOG_GUEST_ERROR, "mcspi: transmit overrun\n");
        return;
    }
    fifo32_push(&s->tx, word);
    count = fifo32_num_used(&s->tx);
    time = spi_word_ns(s) * count;
    if (count * DIV_ROUND_UP(spi_word_bits(s), 8) >= spi_rx_level(s)) {
        time = MAX(time, BURST_NS);
    }
    s->due = now + time - (count - 1) * spi_word_ns(s);
    timer_mod(s->timer, now + time);
}

static uint64_t spi_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7McspiMasterState *s = opaque;
    uint32_t value;

    switch (offset) {
    case SPI_SYSSTATUS:
        return 1;                       /* reset done */
    case SPI_CH0STAT:                   /* TXS, EOT, TXFFE and RXS or RXFFE */
        return (fifo32_is_empty(&s->tx) ? 0x0e : 0) |
               (fifo32_is_empty(&s->rx) ? 0x20 : 0x01);
    case SPI_RX0:
        value = fifo32_is_empty(&s->rx) ? 0 : fifo32_pop(&s->rx);
        spi_update(s);
        return value;
    default:
        return s->regs[offset / 4];
    }
}

static void spi_clear(Dra7McspiMasterState *s)
{
    timer_del(s->timer);
    fifo32_reset(&s->tx);
    fifo32_reset(&s->rx);
    s->left = 0;
    memset(s->regs, 0, sizeof(s->regs));
}

static void spi_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Dra7McspiMasterState *s = opaque;
    uint32_t before = s->regs[offset / 4];

    switch (offset) {
    case SPI_SYSCONFIG:
        if (value & 2) {
            spi_clear(s);
            value &= ~2;
        }
        s->regs[offset / 4] = value;
        break;
    case SPI_IRQSTATUS:
        s->regs[offset / 4] &= ~value;
        break;
    case SPI_CH0CONF:
        s->regs[offset / 4] = value;
        if (value & ~before & CONF_DMA) {
            qemu_log_mask(LOG_UNIMP, "mcspi: DMA requests are not modelled\n");
        }
        if ((value ^ before) & CONF_FORCE) {
            qemu_set_irq(s->cs, !(value & CONF_FORCE));     /* active low */
        }
        break;
    case SPI_CH0CTRL:
        s->regs[offset / 4] = value;
        if (value & ~before & 1) {
            fifo32_reset(&s->tx);
            fifo32_reset(&s->rx);
            s->left = s->regs[SPI_XFERLEVEL / 4] >> 16;
        }
        break;
    case SPI_TX0:
        spi_send(s, value);
        break;
    default:
        s->regs[offset / 4] = value;
        break;
    }
    spi_update(s);
}

static const MemoryRegionOps spi_ops = {
    .read = spi_read,
    .write = spi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void spi_reset(DeviceState *dev)
{
    Dra7McspiMasterState *s = DRA7_MCSPI(dev);

    spi_clear(s);
    qemu_set_irq(s->irq, 0);
    qemu_set_irq(s->cs, 1);
}

static const VMStateDescription spi_vmstate = {
    .name = TYPE_DRA7_MCSPI,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO32(tx, Dra7McspiMasterState),
        VMSTATE_FIFO32(rx, Dra7McspiMasterState),
        VMSTATE_TIMER_PTR(timer, Dra7McspiMasterState),
        VMSTATE_INT64(due, Dra7McspiMasterState),
        VMSTATE_UINT32(left, Dra7McspiMasterState),
        VMSTATE_UINT32_ARRAY(regs, Dra7McspiMasterState, 0x200 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void spi_init(Object *obj)
{
    Dra7McspiMasterState *s = DRA7_MCSPI(obj);

    memory_region_init_io(&s->iomem, obj, &spi_ops, s, TYPE_DRA7_MCSPI, 0x200);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out(DEVICE(obj), &s->cs, 1);
    s->bus = ssi_create_bus(DEVICE(obj), "spi");
    fifo32_create(&s->tx, FIFO_BYTES);
    fifo32_create(&s->rx, FIFO_BYTES);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, spi_tick, s);
}

static void spi_finalize(Object *obj)
{
    Dra7McspiMasterState *s = DRA7_MCSPI(obj);

    timer_free(s->timer);
    fifo32_destroy(&s->tx);
    fifo32_destroy(&s->rx);
}

static void spi_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), spi_reset);
    DEVICE_CLASS(klass)->vmsd = &spi_vmstate;
}

static const TypeInfo spi_types[] = {
    {
        .name = TYPE_DRA7_MCSPI,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7McspiMasterState),
        .instance_init = spi_init,
        .instance_finalize = spi_finalize,
        .class_init = spi_class_init,
    },
};

DEFINE_TYPES(spi_types)
