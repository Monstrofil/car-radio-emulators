/*
 * OMAP5 McSPI: channel 0 as a slave, and as a master without a device behind it.
 *
 * On the NBT EVO, McSPI2 is a slave of the vehicle microcontroller (V850), see
 * nbtevo_v850.c. Without one no clock ever comes.
 *
 * What is modelled is what the slave's software uses: both directions, by
 * polling, by interrupt or by DMA, with and without the FIFO. What a master of
 * its own would send goes nowhere.
 *
 * Registers: OMAP4/5 TRM, McSPI (offsets there are 0x100 higher than in Linux
 * spi-omap2-mcspi.c, as here).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "nbtevo.h"

OBJECT_DECLARE_SIMPLE_TYPE(Omap5McspiState, OMAP5_MCSPI)

#define MCSPI_SIZE         0x1000
#define MCSPI_WORDS        (0x200 / 4)

#define MCSPI_SYSCONFIG    0x110
#define SYSCONFIG_RESET    (1u << 1)
#define MCSPI_SYSSTATUS    0x114
#define MCSPI_IRQSTATUS    0x118
#define IRQ_TX0_EMPTY      (1u << 0)
#define IRQ_TX0_UNDERFLOW  (1u << 1)
#define IRQ_RX0_FULL       (1u << 2)
#define MCSPI_IRQENABLE    0x11c
#define MCSPI_MODULCTRL    0x128
#define MODULCTRL_SLAVE    (1u << 2)
#define MCSPI_CH0CONF      0x12c
#define CHCONF_WL(conf)    (extract32(conf, 7, 5) + 1)
#define CHCONF_TRM(conf)   extract32(conf, 12, 2)
#define TRM_RECEIVE_ONLY   1
#define CHCONF_DMAW        (1u << 14)
#define CHCONF_DMAR        (1u << 15)
#define CHCONF_FFEW        (1u << 27)
#define CHCONF_FFER        (1u << 28)
#define MCSPI_CH0STAT      0x130
#define CHSTAT_RXS         (1u << 0)      /* there is a word to read */
#define CHSTAT_TXS         (1u << 1)      /* there is room for one to send */
#define CHSTAT_EOT         (1u << 2)
#define CHSTAT_TXFFE       (1u << 3)      /* FIFOs: empty, full */
#define CHSTAT_TXFFF       (1u << 4)
#define CHSTAT_RXFFE       (1u << 5)
#define CHSTAT_RXFFF       (1u << 6)
#define MCSPI_CH0CTRL      0x134
#define CHCTRL_EN          (1u << 0)
#define MCSPI_TX0          0x138
#define MCSPI_RX0          0x13c
#define MCSPI_XFERLEVEL    0x17c
#define XFERLEVEL_AEL(x)   extract32(x, 0, 8)
#define XFERLEVEL_AFL(x)   extract32(x, 8, 8)

#define FIFO_BYTES         64              /* one direction; half with both */

struct Omap5McspiState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq, dma_tx, dma_rx;
    void (*poll)(void *opaque);         /* the master's: see below */
    void *master;

    uint32_t regs[MCSPI_WORDS];
    /* words, the oldest at rx_first and tx_first */
    uint32_t rx[FIFO_BYTES], tx[FIFO_BYTES];
    uint32_t rx_first, rx_used, tx_first, tx_used;
    bool eot;
    bool tx_begun;                      /* there was a word since the enable */
};

static uint32_t *mcspi_reg(Omap5McspiState *s, hwaddr offset)
{
    return &s->regs[offset / 4];
}

static unsigned mcspi_word_bytes(Omap5McspiState *s)
{
    unsigned bits = CHCONF_WL(*mcspi_reg(s, MCSPI_CH0CONF));

    return bits <= 8 ? 1 : bits <= 16 ? 2 : 4;
}

/* Words that a direction holds; "enable" is its bit in CH0CONF. */
static unsigned mcspi_depth(Omap5McspiState *s, uint32_t enable)
{
    uint32_t both = CHCONF_FFER | CHCONF_FFEW;
    uint32_t conf = *mcspi_reg(s, MCSPI_CH0CONF);

    if (!(conf & enable)) {
        return 1;
    }
    return FIFO_BYTES / mcspi_word_bytes(s) / ((conf & both) == both ? 2 : 1);
}

/* So much has come that software or the DMA shall take it. */
static bool mcspi_rx_ready(Omap5McspiState *s)
{
    if (!(*mcspi_reg(s, MCSPI_CH0CONF) & CHCONF_FFER)) {
        return s->rx_used;
    }
    return s->rx_used * mcspi_word_bytes(s) >
           XFERLEVEL_AFL(*mcspi_reg(s, MCSPI_XFERLEVEL));
}

/* There is so much room that software or the DMA shall fill it. */
static bool mcspi_tx_ready(Omap5McspiState *s)
{
    unsigned room = mcspi_depth(s, CHCONF_FFEW) - s->tx_used;

    if (!(*mcspi_reg(s, MCSPI_CH0CONF) & CHCONF_FFEW)) {
        return room;
    }
    return room * mcspi_word_bytes(s) >
           XFERLEVEL_AEL(*mcspi_reg(s, MCSPI_XFERLEVEL));
}

static uint32_t mcspi_status(Omap5McspiState *s)
{
    uint32_t conf = *mcspi_reg(s, MCSPI_CH0CONF);
    unsigned rx_depth = mcspi_depth(s, CHCONF_FFER);
    unsigned tx_depth = mcspi_depth(s, CHCONF_FFEW);
    uint32_t value = s->eot ? CHSTAT_EOT : 0;

    value |= s->rx_used ? CHSTAT_RXS : 0;
    value |= s->tx_used < tx_depth ? CHSTAT_TXS : 0;
    if (conf & CHCONF_FFEW) {
        value |= !s->tx_used ? CHSTAT_TXFFE : 0;
        value |= s->tx_used >= tx_depth ? CHSTAT_TXFFF : 0;
    }
    if (conf & CHCONF_FFER) {
        value |= !s->rx_used ? CHSTAT_RXFFE : 0;
        value |= s->rx_used >= rx_depth ? CHSTAT_RXFFF : 0;
    }
    return value;
}

static bool mcspi_enabled(Omap5McspiState *s)
{
    return *mcspi_reg(s, MCSPI_CH0CTRL) & CHCTRL_EN;
}

static void mcspi_update(Omap5McspiState *s)
{
    qemu_set_irq(s->irq, !!(*mcspi_reg(s, MCSPI_IRQSTATUS) &
                            *mcspi_reg(s, MCSPI_IRQENABLE)));
    qemu_set_irq(s->dma_rx, mcspi_enabled(s) && mcspi_rx_ready(s) &&
                            (*mcspi_reg(s, MCSPI_CH0CONF) & CHCONF_DMAR));
    qemu_set_irq(s->dma_tx, mcspi_enabled(s) && mcspi_tx_ready(s) &&
                            (*mcspi_reg(s, MCSPI_CH0CONF) & CHCONF_DMAW));
}

static void mcspi_flush(Omap5McspiState *s)
{
    s->rx_first = s->rx_used = s->tx_first = s->tx_used = 0;
    s->tx_begun = false;
}

static void mcspi_soft_reset(Omap5McspiState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->rx, 0, sizeof(s->rx));
    memset(s->tx, 0, sizeof(s->tx));
    mcspi_flush(s);
    s->eot = false;
    *mcspi_reg(s, MCSPI_MODULCTRL) = MODULCTRL_SLAVE;
    *mcspi_reg(s, MCSPI_CH0CONF) = 0x00060000;
}

static bool mcspi_sends(Omap5McspiState *s)
{
    return CHCONF_TRM(*mcspi_reg(s, MCSPI_CH0CONF)) != TRM_RECEIVE_ONLY;
}

/*
 * One word goes each way. A slave that has nothing to send says so, but not
 * before its first word (TRM, "TX_underflow"); what the master sees then is
 * INVENTED: 0. A channel that only receives sends nothing and misses nothing:
 * the loader of the NBT EVO writes one word all the same, gets many, and takes
 * an underflow for an error.
 */
static uint32_t mcspi_exchange(Omap5McspiState *s, uint32_t word)
{
    uint32_t out = 0;

    s->rx[(s->rx_first + s->rx_used++) % FIFO_BYTES] = word;
    s->eot = true;
    if (!mcspi_sends(s)) {
        /* what is in the transmitter stays there */
    } else if (s->tx_used) {
        out = s->tx[s->tx_first];
        s->tx_first = (s->tx_first + 1) % FIFO_BYTES;
        s->tx_used--;
    } else if (s->tx_begun) {
        *mcspi_reg(s, MCSPI_IRQSTATUS) |= IRQ_TX0_UNDERFLOW;
    }
    if (mcspi_tx_ready(s)) {
        *mcspi_reg(s, MCSPI_IRQSTATUS) |= IRQ_TX0_EMPTY;
    }
    if (mcspi_rx_ready(s)) {
        *mcspi_reg(s, MCSPI_IRQSTATUS) |= IRQ_RX0_FULL;
    }
    return out;
}

/*
 * The master clocks a word in, and one out into @out if it is not NULL. False:
 * the slave has not yet taken what came before, and the word would overwrite it;
 * or it has yet to bring the word that the master wants. The master of the real
 * link keeps a pace at which that does not happen, so the one here has to wait.
 *
 * A slave that polls reads the word first and clears the event afterwards. What
 * came in between would lose its event, so the next word waits for the clear.
 * (A slave that polls CH0STAT and never clears would wait for good.)
 */
bool omap5_mcspi_clock(DeviceState *dev, uint32_t in, uint32_t *out)
{
    Omap5McspiState *s = OMAP5_MCSPI(dev);
    uint32_t conf = *mcspi_reg(s, MCSPI_CH0CONF), word;

    if (!mcspi_enabled(s) ||
        !(*mcspi_reg(s, MCSPI_MODULCTRL) & MODULCTRL_SLAVE)) {
        if (out) {
            *out = 0;
        }
        return true;                            /* nobody listens: lost */
    }
    if (s->rx_used >= mcspi_depth(s, CHCONF_FFER) ||
        (out && mcspi_sends(s) && !s->tx_used) ||
        (!(conf & (CHCONF_FFER | CHCONF_DMAR)) &&
         (*mcspi_reg(s, MCSPI_IRQSTATUS) & IRQ_RX0_FULL))) {
        return false;
    }
    word = mcspi_exchange(s, extract32(in, 0, CHCONF_WL(conf)));
    if (out) {
        *out = word;
    }
    mcspi_update(s);
    return true;
}

/*
 * @poll is called before software sees the state of the channel: the master can
 * then clock in what is due, even if its own timer is late.
 */
void omap5_mcspi_set_master(DeviceState *dev, void (*poll)(void *opaque),
                            void *opaque)
{
    OMAP5_MCSPI(dev)->poll = poll;
    OMAP5_MCSPI(dev)->master = opaque;
}

static uint64_t mcspi_read(void *opaque, hwaddr offset, unsigned size)
{
    Omap5McspiState *s = opaque;
    uint32_t value;

    if (offset / 4 >= MCSPI_WORDS) {
        qemu_log_mask(LOG_UNIMP, "omap5-mcspi: read 0x%" HWADDR_PRIx "\n",
                      offset);
        return 0;
    }
    if (s->poll && ((offset & ~3) == MCSPI_IRQSTATUS ||
                    (offset & ~3) == MCSPI_CH0STAT)) {
        s->poll(s->master);
    }
    value = *mcspi_reg(s, offset);
    switch (offset & ~3) {
    case MCSPI_SYSSTATUS:
        value = 1;                                      /* reset is done */
        break;
    case MCSPI_CH0STAT:
        value = mcspi_status(s);
        break;
    case MCSPI_RX0:
        if (s->rx_used) {
            *mcspi_reg(s, MCSPI_RX0) = s->rx[s->rx_first];
            s->rx_first = (s->rx_first + 1) % FIFO_BYTES;
            s->rx_used--;
            mcspi_update(s);
        }
        value = *mcspi_reg(s, MCSPI_RX0);               /* or the last again */
        break;
    }
    return omap5_part(value, offset, size);
}

static void mcspi_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Omap5McspiState *s = opaque;
    uint32_t *reg, *status = mcspi_reg(s, MCSPI_IRQSTATUS);
    uint32_t old, word;

    if (offset / 4 >= MCSPI_WORDS) {
        qemu_log_mask(LOG_UNIMP, "omap5-mcspi: write 0x%" HWADDR_PRIx "\n",
                      offset);
        return;
    }
    reg = mcspi_reg(s, offset);
    old = *reg;
    word = omap5_merge(old, offset, value, size);
    switch (offset & ~3) {
    case MCSPI_SYSCONFIG:
        if (word & SYSCONFIG_RESET) {
            mcspi_soft_reset(s);
            word &= ~SYSCONFIG_RESET;
        }
        *reg = word;
        break;
    case MCSPI_IRQSTATUS:
        *reg = old & ~omap5_merge(0, offset, value, size);
        break;
    case MCSPI_SYSSTATUS:
    case MCSPI_CH0STAT:
    case MCSPI_RX0:
        return;
    case MCSPI_CH0CONF:
        *reg = word;
        if ((word ^ old) & (CHCONF_FFER | CHCONF_FFEW)) {
            mcspi_flush(s);
        }
        break;
    case MCSPI_CH0CTRL:
        *reg = word;
        if (word & ~old & CHCTRL_EN) {
            mcspi_flush(s);
            s->eot = true;
            *status |= IRQ_TX0_EMPTY;                   /* wants data */
        }
        break;
    case MCSPI_TX0:
        *reg = word;
        if (!mcspi_enabled(s)) {
            break;
        }
        if (*mcspi_reg(s, MCSPI_MODULCTRL) & MODULCTRL_SLAVE) {
            /* stays there until a master clocks it out */
            if (s->tx_used < mcspi_depth(s, CHCONF_FFEW)) {
                s->tx[(s->tx_first + s->tx_used++) % FIFO_BYTES] =
                    extract32(word, 0, CHCONF_WL(*mcspi_reg(s, MCSPI_CH0CONF)));
            }
            s->tx_begun = true;
            s->eot = false;
            break;
        }
        OMAP5_LIMIT("McSPI sends to a device that is not there");
        if (s->rx_used < mcspi_depth(s, CHCONF_FFER)) {
            mcspi_exchange(s, 0);
        }
        break;
    default:
        *reg = word;
        break;
    }
    mcspi_update(s);
}

static const MemoryRegionOps mcspi_ops = {
    .read = mcspi_read,
    .write = mcspi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void mcspi_reset_hold(Object *obj, ResetType type)
{
    mcspi_soft_reset(OMAP5_MCSPI(obj));
}

static void mcspi_reset_exit(Object *obj, ResetType type)
{
    mcspi_update(OMAP5_MCSPI(obj));
}

static int mcspi_post_load(void *opaque, int version_id)
{
    Omap5McspiState *s = opaque;

    return s->rx_first >= FIFO_BYTES || s->rx_used > FIFO_BYTES ||
           s->tx_first >= FIFO_BYTES || s->tx_used > FIFO_BYTES ? -EINVAL : 0;
}

static const VMStateDescription mcspi_vmstate = {
    .name = TYPE_OMAP5_MCSPI,
    .version_id = 3,
    .minimum_version_id = 3,
    .post_load = mcspi_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Omap5McspiState, MCSPI_WORDS),
        VMSTATE_UINT32_ARRAY(rx, Omap5McspiState, FIFO_BYTES),
        VMSTATE_UINT32_ARRAY(tx, Omap5McspiState, FIFO_BYTES),
        VMSTATE_UINT32(rx_first, Omap5McspiState),
        VMSTATE_UINT32(rx_used, Omap5McspiState),
        VMSTATE_UINT32(tx_first, Omap5McspiState),
        VMSTATE_UINT32(tx_used, Omap5McspiState),
        VMSTATE_BOOL(eot, Omap5McspiState),
        VMSTATE_BOOL(tx_begun, Omap5McspiState),
        VMSTATE_END_OF_LIST()
    }
};

static void mcspi_init(Object *obj)
{
    Omap5McspiState *s = OMAP5_MCSPI(obj);

    memory_region_init_io(&s->iomem, obj, &mcspi_ops, s, TYPE_OMAP5_MCSPI,
                          MCSPI_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->dma_tx, "dma-tx", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->dma_rx, "dma-rx", 1);
}

static void mcspi_class_init(ObjectClass *klass, void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = mcspi_reset_hold;
    rc->phases.exit = mcspi_reset_exit;
    DEVICE_CLASS(klass)->vmsd = &mcspi_vmstate;
}

static const TypeInfo omap5_mcspi_types[] = {
    {
        .name = TYPE_OMAP5_MCSPI,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5McspiState),
        .instance_init = mcspi_init,
        .class_init = mcspi_class_init,
    },
};

DEFINE_TYPES(omap5_mcspi_types)
