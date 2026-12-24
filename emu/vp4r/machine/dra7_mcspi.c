/*
 * McSPI of the DRA74x as SPI master, with chip selects that software drives.
 * Modelled is what two drivers use: QNX's spi-omap4430 (channel 0 with FIFO,
 * the word counter with its end-of-word interrupt) and Harman's dev-spi-dra7xx
 * (four channels, one at a time, short transfers by interrupt and long ones by
 * EDMA). All channels share one pair of FIFOs.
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
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "dra7_edma.h"
#include "dra7_mcspi.h"

OBJECT_DECLARE_SIMPLE_TYPE(Dra7McspiMasterState, DRA7_MCSPI)

#define SPI_SYSCONFIG   0x110
#define SPI_SYSSTATUS   0x114
#define SPI_IRQSTATUS   0x118
#define SPI_IRQENABLE   0x11c
#define SPI_CHANNEL     0x12c           /* 0x14 bytes for each channel */
#define SPI_CHCONF      0x00
#define SPI_CHSTAT      0x04
#define SPI_CHCTRL      0x08
#define SPI_TX          0x0c
#define SPI_RX          0x10
#define SPI_XFERLEVEL   0x17c

#define CHANNELS        DRA7_MCSPI_CHANNELS
#define IRQ_TX_EMPTY(n) (1u << (4 * (n)))
#define IRQ_RX_FULL(n)  (4u << (4 * (n)))
#define IRQ_EOW         (1u << 17)
#define CONF_TRM(conf)  extract32(conf, 12, 2)
#define TRM_TX_ONLY     2
#define CONF_DMAW       (1u << 14)
#define CONF_DMAR       (1u << 15)
#define CONF_FORCE      (1u << 20)      /* chip select asserted */
#define CONF_FFER       (1u << 28)
#define FIFO_BYTES      64
#define BURST_NS        1000000         /* see spi_send() */
#define DMA_ROUNDS      16384           /* see spi_dma() */
#define DMA_PAUSE_NS    1000000

struct Dra7McspiMasterState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq, cs[CHANNELS];
    DeviceState *edma;          /* channels first_dma + 2n: TX, + 1: RX */
    uint32_t first_dma;
    bool in_dma, sent;
    SSIBus *bus;
    Fifo32 tx, rx;
    QEMUTimer *timer, *dma_timer;
    uint32_t left;              /* words until end of word count */
    uint32_t channel;           /* the one that was enabled last */
    uint32_t regs[0x200 / 4];
};

static uint32_t *spi_reg(Dra7McspiMasterState *s, unsigned reg)
{
    return &s->regs[(SPI_CHANNEL + 0x14 * s->channel + reg) / 4];
}

static unsigned spi_word_bits(Dra7McspiMasterState *s)
{
    return extract32(*spi_reg(s, SPI_CHCONF), 7, 5) + 1;
}

/* Bytes in the receive FIFO that make it count as full */
static unsigned spi_rx_level(Dra7McspiMasterState *s)
{
    return *spi_reg(s, SPI_CHCONF) & CONF_FFER ?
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
    if (CONF_TRM(*spi_reg(s, SPI_CHCONF)) == TRM_TX_ONLY) {
        /* nothing is received */
    } else if (fifo32_is_full(&s->rx)) {
        qemu_log_mask(LOG_GUEST_ERROR, "mcspi: receive overrun\n");
    } else {
        fifo32_push(&s->rx, word);
        /* on reaching the level: the driver clears this before it reads */
        if (before < spi_rx_level(s) && before + bytes >= spi_rx_level(s)) {
            s->regs[SPI_IRQSTATUS / 4] |= IRQ_RX_FULL(s->channel);
        }
    }
    if (s->left && !--s->left) {
        s->regs[SPI_IRQSTATUS / 4] |= IRQ_EOW;
    }
}

static void spi_flush(void *opaque)
{
    Dra7McspiMasterState *s = opaque;

    while (!fifo32_is_empty(&s->tx)) {
        spi_word(s, fifo32_pop(&s->tx));
    }
    s->regs[SPI_IRQSTATUS / 4] |= IRQ_TX_EMPTY(s->channel);
    spi_update(s);
}

/*
 * Serve the channel's DMA requests until the EDMA takes no more. Transfers are
 * done at once, so this ends with the EDMA's parameter sets. Sets that link in a
 * circle have no end: after DMA_ROUNDS, more than the drivers' longest message
 * takes, the rest waits for a timer, so that the guest cannot hold up QEMU.
 */
static void spi_dma(Dra7McspiMasterState *s)
{
    unsigned line = s->first_dma + 2 * s->channel;
    uint32_t used, rounds = 0;
    bool more;

    if (s->in_dma || !s->edma) {
        return;
    }
    s->in_dma = true;
    do {
        more = false;
        if (!(*spi_reg(s, SPI_CHCTRL) & 1)) {
            break;
        }
        if (*spi_reg(s, SPI_CHCONF) & CONF_DMAW) {
            s->sent = false;
            dra7_edma_event(s->edma, line);
            more = s->sent;
        }
        used = fifo32_num_used(&s->rx);
        if (used && (*spi_reg(s, SPI_CHCONF) & CONF_DMAR)) {
            dra7_edma_event(s->edma, line + 1);
            more |= fifo32_num_used(&s->rx) < used;
        }
    } while (more && ++rounds < DMA_ROUNDS);
    s->in_dma = false;
    if (more) {
        timer_mod(s->dma_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + DMA_PAUSE_NS);
    }
}

static void spi_dma_tick(void *opaque)
{
    Dra7McspiMasterState *s = opaque;

    spi_dma(s);
    spi_update(s);
}

/* The EDMA served a request later than it was made: there may be a next one. */
static void spi_dma_late(Dra7McspiMasterState *s, uint32_t enable)
{
    if (!s->in_dma && s->edma && (*spi_reg(s, SPI_CHCONF) & enable)) {
        timer_mod(s->dma_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

/*
 * Words leave at once, faster than on the wire; the guest's driver waits only
 * 1 ms for a short transfer.
 *
 * The exception is the word that fills the receive FIFO to its level. The
 * driver writes a first burst with interrupts on, and if the interrupt for it
 * comes before it is done with that, it sends words twice and then hangs. On
 * the unit it has the 64 us that 16 bytes take at 2 MHz. That was not enough
 * here in 4 of 2861 messages, when another interrupt of the guest came right
 * then: the emulated processor is slower. So this word takes BURST_NS, a
 * deviation from the unit. The guest's clock has to follow the emulated
 * processor too (-icount), or a busy host breaks both limits.
 */
static void spi_send(Dra7McspiMasterState *s, uint32_t word)
{
    unsigned bytes = DIV_ROUND_UP(spi_word_bits(s), 8);

    if (!(*spi_reg(s, SPI_CHCTRL) & 1)) {
        qemu_log_mask(LOG_GUEST_ERROR, "mcspi: write to a closed channel\n");
        return;
    }
    if (fifo32_is_full(&s->tx)) {
        qemu_log_mask(LOG_GUEST_ERROR, "mcspi: transmit overrun\n");
        return;
    }
    fifo32_push(&s->tx, word);
    s->sent = true;
    spi_dma_late(s, CONF_DMAW);
    if (timer_pending(s->timer)) {
        return;
    }
    if (!s->in_dma && (*spi_reg(s, SPI_CHCONF) & CONF_FFER) &&
        (fifo32_num_used(&s->rx) + 1) * bytes == spi_rx_level(s)) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + BURST_NS);
    } else {
        spi_flush(s);
    }
}

static uint64_t spi_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7McspiMasterState *s = opaque;
    uint32_t value;

    if (offset >= SPI_CHANNEL && offset < SPI_XFERLEVEL &&
        (offset - SPI_CHANNEL) / 0x14 == s->channel) {
        offset = (offset - SPI_CHANNEL) % 0x14;
        switch (offset) {
        case SPI_CHSTAT:                /* TXS, EOT, TXFFE, RXS or RXFFE */
            return (fifo32_is_empty(&s->tx) ? 0x0e : 0) |
                   (fifo32_is_empty(&s->rx) ? 0x20 : 0x01);
        case SPI_RX:
            value = fifo32_is_empty(&s->rx) ? 0 : fifo32_pop(&s->rx);
            spi_dma_late(s, CONF_DMAR);
            spi_update(s);
            return value;
        default:
            return *spi_reg(s, offset);
        }
    }
    switch (offset) {
    case SPI_SYSSTATUS:
        return 1;                       /* reset done */
    default:
        return s->regs[offset / 4];
    }
}

static void spi_clear(Dra7McspiMasterState *s)
{
    timer_del(s->timer);
    timer_del(s->dma_timer);
    fifo32_reset(&s->tx);
    fifo32_reset(&s->rx);
    s->left = s->channel = 0;
    memset(s->regs, 0, sizeof(s->regs));
    for (unsigned n = 0; n < CHANNELS; n++) {
        qemu_set_irq(s->cs[n], 1);
    }
}

static void spi_write_channel(Dra7McspiMasterState *s, unsigned n,
                              unsigned reg, uint32_t value)
{
    uint32_t *now = &s->regs[(SPI_CHANNEL + 0x14 * n + reg) / 4];
    uint32_t before = *now;

    if (reg == SPI_TX) {
        if (n == s->channel) {
            spi_send(s, value);
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "mcspi: write to a closed channel\n");
        }
        return;
    }
    *now = value;
    if (reg == SPI_CHCONF && ((value ^ before) & CONF_FORCE)) {
        qemu_set_irq(s->cs[n], !(value & CONF_FORCE));          /* active low */
    }
    if (reg == SPI_CHCTRL && (value & ~before & 1)) {
        s->channel = n;
        fifo32_reset(&s->tx);
        fifo32_reset(&s->rx);
        s->left = s->regs[SPI_XFERLEVEL / 4] >> 16;
    }
    if (n == s->channel) {
        spi_dma(s);
    }
}

static void spi_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Dra7McspiMasterState *s = opaque;

    if (offset >= SPI_CHANNEL && offset < SPI_XFERLEVEL) {
        spi_write_channel(s, (offset - SPI_CHANNEL) / 0x14,
                          (offset - SPI_CHANNEL) % 0x14, value);
        spi_update(s);
        return;
    }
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
}

static const VMStateDescription spi_vmstate = {
    .name = TYPE_DRA7_MCSPI,
    .version_id = 4,
    .minimum_version_id = 4,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO32(tx, Dra7McspiMasterState),
        VMSTATE_FIFO32(rx, Dra7McspiMasterState),
        VMSTATE_TIMER_PTR(timer, Dra7McspiMasterState),
        VMSTATE_TIMER_PTR(dma_timer, Dra7McspiMasterState),
        VMSTATE_UINT32(left, Dra7McspiMasterState),
        VMSTATE_UINT32(channel, Dra7McspiMasterState),
        VMSTATE_UINT32_ARRAY(regs, Dra7McspiMasterState, 0x200 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void spi_init(Object *obj)
{
    Dra7McspiMasterState *s = DRA7_MCSPI(obj);

    memory_region_init_io(&s->iomem, obj, &spi_ops, s, TYPE_DRA7_MCSPI, 0x200);
    /* the EDMA accesses the data registers during an access of the CPU */
    s->iomem.disable_reentrancy_guard = true;
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out(DEVICE(obj), s->cs, CHANNELS);
    s->bus = ssi_create_bus(DEVICE(obj), "spi");
    fifo32_create(&s->tx, FIFO_BYTES);
    fifo32_create(&s->rx, FIFO_BYTES);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, spi_flush, s);
    s->dma_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, spi_dma_tick, s);
}

static void spi_finalize(Object *obj)
{
    Dra7McspiMasterState *s = DRA7_MCSPI(obj);

    timer_free(s->timer);
    timer_free(s->dma_timer);
    fifo32_destroy(&s->tx);
    fifo32_destroy(&s->rx);
}

static const Property spi_properties[] = {
    DEFINE_PROP_LINK("edma", Dra7McspiMasterState, edma, TYPE_DRA7_EDMA,
                     DeviceState *),
    DEFINE_PROP_UINT32("first-dma", Dra7McspiMasterState, first_dma, 0),
};

static void spi_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), spi_reset);
    DEVICE_CLASS(klass)->vmsd = &spi_vmstate;
    device_class_set_props(DEVICE_CLASS(klass), spi_properties);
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
