/*
 * TI DRA74x video accelerator (IVA-HD): two ARM968E-S cores, called ICONT, that
 * run a program of the firmware's codec, and the blocks that they drive.
 *
 * What is modelled as the hardware does it: the cores with their memories, the
 * shared memory SL2, system control, the mailbox, the vDMA engine, and of each
 * core its interrupt controller, its data mover and its SyncBox handler; and the
 * SyncBoxes, the message network by which all blocks start each other's tasks.
 *
 * What is NOT modelled block by block is the way of a macroblock through the
 * accelerators: ECD3 (entropy decoding), CALC3 (transform), MC3 (prediction) and
 * iLF3 (deblocking). They are one functional block here, dra7_iva_h264.c, which
 * starts where the firmware's program starts ECD3, and answers with ECD3's
 * position, errors and interrupts and with the messages of ECD3 and iLF3. It
 * writes its pictures straight into the output buffer. So these parts of the
 * program have nothing to do and do not run: task 1 of ICONT1 and tasks 1 and 2
 * of ICONT2 (fetches for motion compensation). And vDMA transfers of pixels
 * (rectangles) and of macroblock information to SDRAM are not made.
 *
 * Sources: the public OMAP4430 and AM572x manuals and TI's BSD licensed chip
 * support library for the memory map, SYSCTRL, mailbox and vDMA register names.
 * Everything about SyncBox, the ICONT's own registers, the vDMA descriptors and
 * ECD3 is concluded from what the firmware's program does with them, because no
 * public document describes them.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "exec/address-spaces.h"
#include "hw/cpu/cluster.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "target/arm/arm-powerctl.h"
#include "dra7_iva.h"
#include "dra7_iva_h264.h"
#include "dra7_mailbox.h"

/*
 * The inner address space of 1 MiB. An ICONT sees it at 0x00800000 and at more
 * places, the other CPUs see its upper half at DRA7_IVA_BASE.
 */
#define FABRIC_SIZE    0x100000
#define SL2_SIZE       0x40000
#define CONFIG_OFFSET  0x80000          /* where the other CPUs' view starts */
#define DTCM_OFFSET(n) (0x80000 + (n) * 0x10000)
#define ITCM_OFFSET(n) (0x88000 + (n) * 0x10000)
#define DTCM_SIZE      0x4000
#define ITCM_SIZE      0x8000
#define BUFFERS_OFFSET 0xa0000          /* memories of ECD3, CALC3, MC3, iPE3 */
#define BUFFERS_SIZE   0x20000
#define REGS_OFFSET    0xc0000
#define REGS_SIZE      0x40000
#define IME3_PROGRAM   0xd6000          /* the firmware keeps code there */
#define IME3_PROGRAM_SIZE 0x2000

/*
 * An ICONT's own view. It seems that only the lower 20 bits of an address count
 * outside its own memories. These are the places that the program uses; the last
 * is IPU2's address of SL2, which IPU2's part of the codec leaves in a structure.
 */
#define ICONT_DTCM     0x00400000
static const uint32_t icont_fabric[] = {
    0x00800000, 0x00a00000, 0x10000000, 0x7b000000,
};

/* Registers, by their place in the inner address space */
#define VDMA           0xd0000
#define VDMA_SYSCONFIG 0xd0010
#define VDMA_RAW       0xd0024          /* finished groups */
#define VDMA_STATUS(line) (0xd0028 + (line) * 0x10)
#define VDMA_TRIGGER   0xd0068
#define VDMA_GROUPS    0xd00f8
#define VDMA_PORT      0xd0178
#define VDMA_COUNTERS  0xd0800
#define VDMA_TABLE     0xd1000
#define VDMA_ENTRIES   128
#define IME3_SL2       0xd4090
#define IME3_STATUS    0xd4430
#define IME3_COMMAND   0xd5ffc
#define CALC3_IPGW     0xd8408
#define IPE3_IPGW      0xd8c08
#define MC3_CONFIG     0xd900c
#define MC3_IPGW       0xd9408
#define ECD3           0xd9800
#define ECD3_COMMAND   (ECD3 + 0x10)
#define ECD3_STATUS    (ECD3 + 0x14)
#define ECD3_BUFFER    (ECD3 + 0x18)
#define ECD3_POSITION  (ECD3 + 0x1c)
#define ECD3_SIZE      (ECD3 + 0x40)
#define ECD3_XY        (ECD3 + 0x54)
#define ECD3_MB        (ECD3 + 0x58)
#define ECD3_SLICE     (ECD3 + 0x5c)
#define ECD3_IPGW      (ECD3 + 0x408)
#define ECD3_EOI       (ECD3 + 0x40c)
#define SYSCTRL_CLKCTRL 0xda450
#define SYSCTRL_CLKST  0xda454
#define SYSCTRL_STDBYST 0xda458
#define SYSCTRL_BLOCKS 0x7ff
#define MAILBOX        0xda800
#define MAILBOX_SIZE   0x140
#define MAILBOX_EOI    0xda940
#define SYNCBOX        0xe0000
#define SYNCBOX_SIZE   0x800
#define ICONT_REGS     0xf0000
#define ICONT_OWN      0xf2000          /* the same again */

/* In an ICONT's registers */
#define ICONT_IRQ_EOI     0x420
#define ICONT_IRQ_STATUS  0x424
#define ICONT_IRQ_CLEAR   0x428
#define ICONT_IRQ_ENABLE  0x42c
#define ICONT_IRQ_DISABLE 0x430
#define ICONT_MOVER       0x820         /* 4 channels of 0x20 */
#define ICONT_TASK_BEGIN  0xc08
#define ICONT_TASK_END    0xc0c
#define ICONT_TASK_CONFIG 0xc50
#define ICONT_TASK_COUNT  0xc90
#define IRQ_MAILBOX       (1u << 11)
#define IRQ_ECD3_ERROR    (1u << 12)
#define IRQ_ECD3_SLICE    (1u << 14)
#define IRQ_ECD3_HALF     (1u << 15)
#define IRQ_TASK(task)    (0x10000u << (task))

/* In a SyncBox */
#define SB_CONTROL     0x010
#define SB_INJECT      0x040
#define SB_TASK(task)  (0x100 + (task) * 0x80)
#define SB_TARGETS     0x00             /* 4 words */
#define SB_SOURCES     0x10
#define SB_PROGRESS    0x14
#define TASKS          8

enum { BOX_ICONT1, BOX_ICONT2, BOX_ILF3, BOX_IME3, BOX_CALC3, BOX_IPE3,
       BOX_MC3, BOX_ECD3, BOXES };

#define MESSAGES       256
#define NOBODY         0xff             /* a message that only starts a task */
/* So much at once, then the rest of the machine goes on */
#define TURN_MESSAGES  4096
#define TURN_BYTES     (4 * MiB)
/* The chip does 1080p with 60 pictures each second: 2 us for a macroblock */
#define MB_NS          2000
#define MB_SLOW_NS     1000000          /* see ecd3_lost() */
#define TURN_NS        10000

OBJECT_DECLARE_SIMPLE_TYPE(Dra7IvaState, DRA7_IVA)

typedef struct IvaCore {
    ARMCPU cpu;
    MemoryRegion memory, itcm, dtcm, own_itcm, own_dtcm;
    MemoryRegion fabric[ARRAY_SIZE(icont_fabric)];
    uint32_t number, status, enable;
    Dra7IvaState *iva;
} IvaCore;

typedef struct IvaTask {
    uint8_t credit[4];                  /* messages of each source */
    uint8_t started;
    bool busy;
} IvaTask;

struct Dra7IvaState {
    SysBusDevice parent_obj;
    MemoryRegion fabric, sl2, sl2_view, config, buffers, io, ime3_program;
    MemoryRegion mailbox, mailbox_eoi;
    AddressSpace inner;
    CPUClusterState cluster;
    DeviceState *mail;
    IvaCore core[DRA7_IVA_CORES];
    QEMUTimer *turn;
    IvaH264 *h264;

    uint32_t regs[REGS_SIZE / 4];
    uint32_t vdma_port[8];              /* a descriptor as it comes in */
    uint32_t vdma_done;
    uint64_t vdma_bytes;                /* since deliver() began */
    IvaTask task[BOXES][TASKS];
    uint16_t messages[MESSAGES];        /* on their way: box << 8 | task */
    uint8_t message_source[MESSAGES];
    uint32_t first_message, message_count;
    bool held[DRA7_IVA_RESETS];
    bool mailbox_line;

    /* ECD3 */
    bool slice_ready;                   /* the program has set one up */
    bool slice_open;                    /* and its first macroblock was begun */
    bool wait_program;                  /* end or error: until the EOI */
    bool wait_half;                     /* until half the buffer is new */
    int64_t next_macroblock;            /* not before this time */
};

static bool warn_once(bool *said)
{
    bool first = !*said;

    *said = true;
    return first;
}

static uint32_t *reg(Dra7IvaState *s, uint32_t address)
{
    return &s->regs[(address - REGS_OFFSET) / 4];
}

static uint32_t *box_task(Dra7IvaState *s, int box, int task)
{
    return reg(s, SYNCBOX + box * SYNCBOX_SIZE + SB_TASK(task));
}

/* The programs have their handler at the FIQ vector, and at IRQ's an endless loop */
static void icont_update(IvaCore *core)
{
    qemu_set_irq(qdev_get_gpio_in(DEVICE(&core->cpu), ARM_CPU_FIQ),
                 (core->status & core->enable) != 0);
}

static void icont_raise(IvaCore *core, uint32_t bits)
{
    core->status |= bits;
    icont_update(core);
}

static void turn_soon(Dra7IvaState *s, int64_t ns)
{
    if (!timer_pending(s->turn)) {
        timer_mod(s->turn, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
    }
}

/* ------------------------------------------------------------------------
 * vDMA: 32 groups of descriptors. A transfer is done at once.
 *
 * Words of a descriptor (with the bits of the firmware's builder functions):
 * 0 and 1: how source and destination go on from one trigger to the next,
 * 5: destination, 6: source, 7: control. Addresses on the inner side are those
 * that an ICONT uses. With VD_2D, words 2 to 5 describe a rectangle; only the
 * data plane does that.
 */
#define VD_VALID     (1u << 31)
#define VD_DIRECTION(word) (((word) >> 29) & 3)
#define VD_TO_SDRAM  1
#define VD_FROM_SDRAM 2
#define VD_GROUP(word) (((word) >> 24) & 31)
#define VD_2D        (1u << 23)
#define VD_LAST      (1u << 22)
#define VD_SIZE(word) ((word) & 0xffff)

/* The memories inside, as far as a DMA master needs them; NULL if outside */
static uint8_t *inner_memory(Dra7IvaState *s, uint32_t address, uint32_t size)
{
    uint32_t offset = address & (FABRIC_SIZE - 1);
    struct { uint32_t base, size; MemoryRegion *mr; } part[] = {
        { 0, SL2_SIZE, &s->sl2 },
        { DTCM_OFFSET(0), DTCM_SIZE, &s->core[0].dtcm },
        { ITCM_OFFSET(0), ITCM_SIZE, &s->core[0].itcm },
        { DTCM_OFFSET(1), DTCM_SIZE, &s->core[1].dtcm },
        { ITCM_OFFSET(1), ITCM_SIZE, &s->core[1].itcm },
        { BUFFERS_OFFSET, BUFFERS_SIZE, &s->buffers },
        { IME3_PROGRAM, IME3_PROGRAM_SIZE, &s->ime3_program },
    };

    for (int i = 0; i < ARRAY_SIZE(part); i++) {
        if (offset >= part[i].base && offset < part[i].base + part[i].size &&
            size <= part[i].base + part[i].size - offset) {
            return (uint8_t *)memory_region_get_ram_ptr(part[i].mr) +
                   (offset - part[i].base);
        }
    }
    return NULL;
}

static void inner_write(Dra7IvaState *s, uint32_t address, const void *data,
                        uint32_t size)
{
    if (inner_memory(s, address, size)) {
        address_space_write(&s->inner, address & (FABRIC_SIZE - 1),
                            MEMTXATTRS_UNSPECIFIED, data, size);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "dra7.iva: write of 0x%x bytes to 0x%x, "
                      "where no memory is\n", size, address);
    }
}

static void vdma_transfer(Dra7IvaState *s, const uint32_t *word,
                          uint32_t to, uint32_t from)
{
    uint32_t size = VD_SIZE(word[7]);
    g_autofree uint8_t *data = NULL;
    uint8_t *inner;
    static bool said_2d;

    if (word[7] & VD_2D) {
        if (warn_once(&said_2d)) {
            qemu_log_mask(LOG_UNIMP, "dra7.iva: vDMA transfers of rectangles "
                          "are not made\n");
        }
        return;
    }
    if (VD_DIRECTION(word[7]) == VD_FROM_SDRAM) {
        data = g_malloc0(size);
        address_space_read(&address_space_memory, from,
                           (MemTxAttrs) { .memory = 1 }, data, size);
        inner_write(s, to, data, size);
    } else if (VD_DIRECTION(word[7]) == VD_TO_SDRAM) {
        /* The real blocks' macroblock information: not in SL2, see above */
        if (iva_h264_owns(s->h264, to)) {
            return;
        }
        inner = inner_memory(s, from, size);
        if (inner) {
            address_space_write(&address_space_memory, to,
                                (MemTxAttrs) { .memory = 1 }, inner, size);
        }
    } else {
        inner = inner_memory(s, from, size);
        if (inner) {
            data = g_memdup2(inner, size);
            inner_write(s, to, data, size);
        }
    }
}

/* After each trigger an address takes a small step, or after "last" a large one */
static uint32_t vdma_step(uint32_t *base, uint8_t *count, uint8_t last,
                          uint32_t small, uint32_t large)
{
    uint32_t address = *base + *count * small;

    if (*count >= last) {
        *count = 0;
        *base += large;
    } else {
        (*count)++;
    }
    return address;
}

static void vdma_trigger(Dra7IvaState *s, int group)
{
    uint32_t place = *reg(s, VDMA_GROUPS + group * 4);
    uint32_t first = (place & (VDMA_ENTRIES * 0x20 - 1)) / 0x20;

    for (uint32_t i = first; i < VDMA_ENTRIES; i++) {
        uint32_t *word = reg(s, VDMA_TABLE + i * 0x20);
        uint8_t *count = (uint8_t *)reg(s, VDMA_COUNTERS + i * 4);
        uint32_t to, from;

        if (!(word[7] & VD_VALID) || VD_GROUP(word[7]) != group) {
            qemu_log_mask(LOG_GUEST_ERROR, "dra7.iva: vDMA group %d has no "
                          "end\n", group);
            break;
        }
        from = vdma_step(&word[6], &count[0], word[0] >> 8, word[1] >> 19,
                         (word[1] >> 8) & 0x7ff);
        to = vdma_step(&word[5], &count[1], word[0],
                       word[0] >> 27 | (word[1] & 0xff) << 5,
                       (word[0] >> 16) & 0x7ff);
        vdma_transfer(s, word, to, from);
        s->vdma_bytes += VD_SIZE(word[7]);
        if (word[7] & VD_LAST) {
            break;
        }
    }
    s->vdma_done |= 1u << group;
}

/*
 * The port takes 128 bits at a time. Of a descriptor with a rectangle the upper
 * half comes first, and is not marked as valid: its last word is 0.
 */
static void vdma_port(Dra7IvaState *s)
{
    const uint32_t *word = reg(s, VDMA_PORT);

    if (!(word[3] & (3u << 29))) {
        return;
    }
    memset(s->vdma_port, 0, sizeof(s->vdma_port));
    memcpy(&s->vdma_port[4], word, 16);
    vdma_transfer(s, s->vdma_port, word[1], word[2]);
    if (word[3] & VD_LAST) {
        s->vdma_done |= 1u << VD_GROUP(word[3]);
    }
}

/* ------------------------------------------------------------------------
 * SyncBox: every block has one. A task of the block starts when each of its up
 * to four sources, tasks of other blocks, has sent a message; when it ends, its
 * box sends messages to up to four targets. Messages that come early wait.
 */
static void post(Dra7IvaState *s, int box, int task, uint8_t source)
{
    static bool said;

    if (s->message_count == MESSAGES) {
        if (warn_once(&said)) {
            qemu_log_mask(LOG_GUEST_ERROR, "dra7.iva: too many messages between "
                          "the SyncBoxes, some are lost\n");
        }
        return;
    }
    s->messages[(s->first_message + s->message_count) % MESSAGES] =
        box << 8 | task;
    s->message_source[(s->first_message + s->message_count) % MESSAGES] =
        source;
    s->message_count++;
}

/* A target is 0x100 | task << 4 | box */
static void task_end(Dra7IvaState *s, int box, int task)
{
    const uint32_t *regs = box_task(s, box, task);

    s->task[box][task].busy = false;
    for (int i = 0; i < 4; i++) {
        uint32_t target = regs[SB_TARGETS / 4 + i];

        if (target & 0x100) {
            post(s, target & 7, (target >> 4) & 7, task << 4 | box);
        }
    }
}

/*
 * The SyncBox handler of an ICONT decides whether a task needs the program:
 * bits 2:0 of its configuration are 0 for no, 1 for yes, 2 for vDMA groups that
 * are started, 5 for the program and then the groups, and 7 for a list that the
 * data mover feeds to vDMA. That the groups of 5 start when the program ends the
 * task is a conclusion: until then it sets their length, or changes 5 to 1 when
 * no data is left.
 * Bits 20:13 are a mask of eight groups, bits 11:10 say which eight. With bit 22
 * the program is only asked when the counter, chosen by bits 25:24, has run down.
 */
static bool icont_has_groups(Dra7IvaState *s, int number, int task)
{
    uint32_t mode = *reg(s, ICONT_REGS + number * 0x1000 + ICONT_TASK_CONFIG +
                         task * 4) & 7;

    /* Tasks 0 to 3 move pixels and motion data: the data plane */
    return (mode == 2 || mode == 5) && task > 3;
}

static void icont_task_end(Dra7IvaState *s, int number, int task)
{
    uint32_t config = *reg(s, ICONT_REGS + number * 0x1000 + ICONT_TASK_CONFIG +
                           task * 4);

    if (icont_has_groups(s, number, task)) {
        for (int i = 0; i < 8; i++) {
            if ((config >> (13 + i)) & 1) {
                vdma_trigger(s, ((config >> 10) & 3) * 8 + i);
            }
        }
    }
    task_end(s, number, task);
}

static void icont_task(Dra7IvaState *s, int number, int task)
{
    uint32_t base = ICONT_REGS + number * 0x1000;
    uint32_t config = *reg(s, base + ICONT_TASK_CONFIG + task * 4);
    uint32_t *count = reg(s, base + ICONT_TASK_COUNT + ((config >> 24) & 3) * 4);
    int mode = config & 7;
    bool ask = mode && mode != 2;

    if (config & (1u << 22)) {
        ask = *count == 0;
        if (*count) {
            (*count)--;
        }
    }
    if (ask) {
        icont_raise(&s->core[number], IRQ_TASK(task));
    } else {
        icont_task_end(s, number, task);
    }
}

static void ecd3_go_on(Dra7IvaState *s);

static bool can_start(Dra7IvaState *s, int box, int task)
{
    const IvaTask *t = &s->task[box][task];
    uint32_t sources = box_task(s, box, task)[SB_SOURCES / 4];
    bool any = false;

    for (int i = 0; i < 4; i++) {
        if (((sources >> (i * 4)) & 0xf) != 0xf) {
            if (!t->credit[i]) {
                return false;
            }
            any = true;
        }
    }
    return any && !t->busy;
}

static void try_start(Dra7IvaState *s, int box, int task)
{
    IvaTask *t = &s->task[box][task];
    uint32_t sources = box_task(s, box, task)[SB_SOURCES / 4];

    if (!can_start(s, box, task)) {
        return;
    }
    for (int i = 0; i < 4; i++) {
        if (((sources >> (i * 4)) & 0xf) != 0xf) {
            t->credit[i]--;
        }
    }
    ecd3_go_on(s);                      /* if it waited for this task */
    t->started++;
    t->busy = true;
    switch (box) {
    case BOX_ICONT1:
    case BOX_ICONT2:
        icont_task(s, box, task);
        break;
    case BOX_ECD3:                      /* one macroblock, in iva_turn() */
        turn_soon(s, MB_NS);
        break;
    default:                            /* its work is done already */
        task_end(s, box, task);
    }
    /* More messages wait, and nobody ends the task again: deliver() goes on */
    if (can_start(s, box, task)) {
        post(s, box, task, NOBODY);
    }
}

/*
 * Which tasks take part: the inner ones of the functional block do not, nor do
 * those of the ICONTs that only prepare its fetches.
 */
static bool takes_part(int box, int task)
{
    switch (box) {
    case BOX_ICONT1:
        return task != 1;
    case BOX_ICONT2:
        return task != 1 && task != 2;
    case BOX_ECD3:
    case BOX_ILF3:
        return task == 0;
    }
    return false;
}

static void deliver(Dra7IvaState *s)
{
    s->vdma_bytes = 0;
    for (int i = 0; s->message_count; i++) {
        uint16_t to = s->messages[s->first_message];
        uint8_t source = s->message_source[s->first_message];
        int box = to >> 8, task = to & 7;
        uint32_t sources;

        /* Boxes can send in a circle */
        if (i == TURN_MESSAGES || s->vdma_bytes > TURN_BYTES) {
            turn_soon(s, TURN_NS);
            return;
        }
        s->first_message = (s->first_message + 1) % MESSAGES;
        s->message_count--;
        if (!takes_part(box, task)) {
            continue;
        }
        sources = box_task(s, box, task)[SB_SOURCES / 4];
        for (int slot = 0; slot < 4 && source != NOBODY; slot++) {
            if (((sources >> (slot * 4)) & 0xf) == (source & 0xf) &&
                ((sources >> (16 + slot * 4)) & 0xf) == source >> 4) {
                if (s->task[box][task].credit[slot] < 255) {
                    s->task[box][task].credit[slot]++;
                }
                break;
            }
        }
        try_start(s, box, task);
    }
}

/*
 * Bits 4:0 and 9:5: how many messages of the first and second source have come.
 * The program knows by them how far a picture is. Task 1 of ICONT1 does not run
 * here, and it runs with ECD3's.
 *
 * iLF3's second source is ICONT1's answer to iLF3's own messages. After an error
 * or a gap within a picture the program expects one less of them than otherwise.
 * So it seems that the real iLF3 does not finish a macroblock before the next one
 * is there, but for the picture's last, after which ECD3's number is 0. Here all
 * are finished at once.
 */
static uint32_t task_progress(Dra7IvaState *s, int box, int task)
{
    IvaTask *t = &s->task[box][task];
    int late = box == BOX_ILF3 && *reg(s, ECD3_MB);

    if (box == BOX_ICONT1 && task == 1) {
        t = &s->task[BOX_ECD3][0];
    }
    return ((t->started + t->credit[0]) & 31) |
           ((t->started + t->credit[1] - late) & 31) << 5;
}

static void box_clear(Dra7IvaState *s, int box)
{
    memset(s->task[box], 0, sizeof(s->task[box]));
}

static void box_write(Dra7IvaState *s, uint32_t address, uint32_t value)
{
    int box = (address - SYNCBOX) / SYNCBOX_SIZE;

    switch ((address - SYNCBOX) % SYNCBOX_SIZE) {
    case SB_CONTROL:
        if (value & 6) {
            box_clear(s, box);
        }
        break;
    case SB_INJECT:     /* the message as another box would send it */
        post(s, box, (value >> 8) & 7, value & 0x7f);
        deliver(s);
        break;
    }
}

/* ------------------------------------------------------------------------
 * ECD3 and the functional block behind it
 *
 * The bitstream comes in a buffer of two halves of 1 KiB in SL2. When one is
 * used up, ECD3 asks for new data in it, and goes on with the other.
 */
#define HALF 0x400

static void ecd3_reset(Dra7IvaState *s)
{
    s->slice_ready = s->slice_open = s->wait_program = s->wait_half = false;
    s->next_macroblock = 0;
}

/* Events go to two tasks of ICONT1, whose numbers the program sets in the box */
static void ecd3_event(Dra7IvaState *s, uint32_t irq, int event)
{
    uint32_t target = *reg(s, SYNCBOX + BOX_ECD3 * SYNCBOX_SIZE + 0xc0 +
                           event * 4);
    int box = target & 7, task = (target >> 4) & 7;

    icont_raise(&s->core[0], irq);
    if ((target & 0x100) && box <= BOX_ICONT2) {
        s->task[box][task].busy = true;
        icont_task(s, box, task);
    }
}

static void ecd3_half_used(Dra7IvaState *s)
{
    s->wait_half = true;
    ecd3_event(s, IRQ_ECD3_HALF, 2);
}

static void ecd3_stop(Dra7IvaState *s, uint32_t irq, int event)
{
    s->slice_ready = s->slice_open = false;
    s->wait_program = true;
    ecd3_event(s, irq, event);
}

/* The message for the next macroblock may have come already */
static void ecd3_task_end(Dra7IvaState *s)
{
    task_end(s, BOX_ECD3, 0);
    try_start(s, BOX_ECD3, 0);
}

/*
 * The counts of messages that the program reads have 5 bits. So it is assumed
 * that a sender has to wait before more than 31 are on their way. Without this
 * ECD3 runs hundreds of macroblocks ahead of the ICONTs' programs.
 */
static bool boxes_full(Dra7IvaState *s)
{
    for (int box = 0; box < BOXES; box++) {
        for (int task = 0; task < TASKS; task++) {
            uint32_t credits = ldl_he_p(s->task[box][task].credit);

            /* all four at once, this is asked for each message: a byte from 31
             * on gets its top bit from the sum, one from 128 on has it */
            if (((credits & 0x7f7f7f7f) + 0x61616161) & 0x80808080 ||
                credits & 0x80808080) {
                return true;
            }
        }
    }
    return false;
}

/* The new half comes when the task of the program ends, see icont_task() */
static bool half_on_its_way(Dra7IvaState *s)
{
    for (int number = 0; number < 2; number++) {
        for (int task = 4; task < TASKS; task++) {
            if (s->task[number][task].busy && icont_has_groups(s, number, task)) {
                return true;
            }
        }
    }
    return false;
}

static bool ecd3_can_run(Dra7IvaState *s)
{
    return s->task[BOX_ECD3][0].busy && s->slice_ready && !s->wait_program &&
           !s->wait_half && !half_on_its_way(s) && !boxes_full(s);
}

/*
 * Macroblocks are missing: the number that only counts is not that of the place.
 * Then the program watches the counts of ECD3 and the SyncBoxes until they stand,
 * compares them, resets everything and starts again. On the chip it does so while
 * ECD3 runs. Here a CPU can miss a step, while another CPU has its turn. So ECD3
 * goes slowly, and the program has time to see them.
 */
static bool ecd3_lost(Dra7IvaState *s)
{
    uint32_t width = *reg(s, ECD3_SIZE) & 0x3fff, xy = *reg(s, ECD3_XY);

    return (xy & 0x1fff) + ((xy >> 16) & 0x1fff) * width != *reg(s, ECD3_MB);
}

static void ecd3_go_on(Dra7IvaState *s)
{
    if (ecd3_can_run(s)) {
        turn_soon(s, MAX(MB_NS, s->next_macroblock -
                                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)));
    }
}

/* One macroblock; false if ECD3 has to wait now */
static bool ecd3_macroblock(Dra7IvaState *s)
{
    uint32_t *position = reg(s, ECD3_POSITION), *number = reg(s, ECD3_MB);
    uint32_t size = *reg(s, ECD3_SIZE);
    uint32_t width = size & 0x3fff, height = (size >> 16) & 0x3fff;
    uint32_t old = (*position >> 8) & (2 * HALF - 1), now;
    const uint8_t *sl2 = memory_region_get_ram_ptr(&s->sl2);
    uint32_t place;
    int result;

    if (!s->slice_open) {
        uint32_t xy = *reg(s, ECD3_XY);
        IvaH264Setup setup = {
            .width = width,
            .height = height,
            .first = (xy & 0x1fff) + ((xy >> 16) & 0x1fff) * width,
            .buffer = *reg(s, ECD3_BUFFER) & (SL2_SIZE - 1) & ~0xf,
            .position = *position,
            .weights = *reg(s, MC3_CONFIG),
        };

        if (size >> 31 || !iva_h264_start(s->h264, sl2, &setup)) {
            ecd3_stop(s, IRQ_ECD3_ERROR, 0);
            return false;
        }
        s->slice_open = true;
    }
    result = iva_h264_macroblock(s->h264, sl2, position, &place);
    now = (*position >> 8) & (2 * HALF - 1);
    *reg(s, ECD3_XY) = width ? place % width | (place / width) << 16 : 0;
    if (result != H264_ERROR) {
        /*
         * This one only counts, from what the program sets. When macroblocks are
         * missing between two slices, the program sees it by that.
         */
        ++*number;
        ecd3_task_end(s);
        /* What its task 1, CALC3 and MC3 have to say when they are done */
        post(s, BOX_ICONT1, 2, 1 << 4 | BOX_ECD3);
        post(s, BOX_ILF3, 0, 1 << 4 | BOX_CALC3);
    }
    if ((old ^ now) & HALF) {
        ecd3_half_used(s);
    }
    if (result == H264_ERROR) {
        ecd3_stop(s, IRQ_ECD3_ERROR, 0);
    } else if (result == H264_END) {
        if (*number >= width * height) {
            *number = 0;                /* so the program knows */
        }
        ecd3_stop(s, IRQ_ECD3_SLICE, 1);
    }
    return result == H264_MORE;
}

/* A row of macroblocks at most, then the rest of the machine goes on */
static void iva_turn(void *opaque)
{
    Dra7IvaState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t row = MAX(*reg(s, ECD3_SIZE) & 0x3fff, 1), done = 0;

    deliver(s);
    while (now >= s->next_macroblock && ecd3_can_run(s) && done < row) {
        done++;
        if (!ecd3_macroblock(s)) {
            break;
        }
        if (ecd3_lost(s)) {
            s->next_macroblock = now + MB_SLOW_NS;
        }
        deliver(s);
    }
    if (done) {
        iva_h264_flush(s->h264);
        deliver(s);
        s->next_macroblock = MAX(s->next_macroblock, now + done * MB_NS);
    }
    ecd3_go_on(s);
}

static void ecd3_write(Dra7IvaState *s, uint32_t address, uint32_t value)
{
    switch (address) {
    case ECD3_COMMAND:
        if (value & 0x100) {            /* the program itself has used a half */
            ecd3_half_used(s);
        }
        break;
    case ECD3_SLICE:
        s->slice_ready = true;
        s->slice_open = false;
        break;
    case ECD3_EOI:
        if (value == 6) {               /* new data in a half */
            s->wait_half = false;
        } else if (value == 5) {        /* end of a slice */
            s->wait_program = false;
            if (ecd3_lost(s)) {
                s->next_macroblock = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                     MB_SLOW_NS;
            }
        }                               /* 4: error. Only a reset ends that */
        break;
    }
    ecd3_go_on(s);
}

/* ------------------------------------------------------------------------
 * Registers
 */
static bool icont_idle(Dra7IvaState *s, int number)
{
    return CPU(&s->core[number].cpu)->halted;
}

bool dra7_iva_standby(DeviceState *dev)
{
    Dra7IvaState *s = DRA7_IVA(dev);

    return icont_idle(s, 0) && icont_idle(s, 1) && !ecd3_can_run(s);
}

/*
 * The data mover's types, in bits 21:16 of the word that starts it: SL2 to the
 * core's data or program memory, and to vDMA's port. Type 0x1b is always part of
 * the data plane.
 */
static void mover_start(Dra7IvaState *s, int number, uint32_t *channel)
{
    uint32_t size = channel[2] & 0xffff, type = channel[2] >> 16;
    uint32_t to = channel[1];
    uint8_t *from = inner_memory(s, channel[0], size);

    if (type == 0x1b) {
        return;
    }
    if (type > 1 || !from) {
        qemu_log_mask(LOG_UNIMP, "dra7.iva: ICONT%d moves 0x%x bytes from 0x%x "
                      "to 0x%x, type %u\n", number + 1, size, channel[0], to,
                      type);
        return;
    }
    if (type == 0) {
        to = DTCM_OFFSET(number) + (to & (DTCM_SIZE - 1));
    } else {
        to = ITCM_OFFSET(number) + (to & (ITCM_SIZE - 1));
    }
    inner_write(s, to, from, size);
}

/*
 * iME3 is an encoder's block, but the program loads some of its own code into
 * that block's memory, by a short iME3 program: copy so many times 16 bytes.
 */
static void ime3_start(Dra7IvaState *s)
{
    const uint32_t *program = memory_region_get_ram_ptr(&s->ime3_program);
    uint32_t size = (le32_to_cpu(program[1]) & 0xfff) * 16;
    uint32_t from = *reg(s, IME3_SL2);
    uint8_t *data = inner_memory(s, from, size);

    if (le32_to_cpu(program[0]) != 0xe0200080 || !data) {
        qemu_log_mask(LOG_UNIMP, "dra7.iva: an iME3 program that is not "
                      "known\n");
        return;
    }
    inner_write(s, IME3_PROGRAM, data, MIN(size, IME3_PROGRAM_SIZE));
}

static uint32_t fold(uint32_t address)
{
    return address >= ICONT_OWN && address < ICONT_OWN + 0x2000 ?
           address - (ICONT_OWN - ICONT_REGS) : address;
}

static uint64_t iva_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7IvaState *s = opaque;
    uint32_t address = fold(REGS_OFFSET + (offset & ~3));
    uint32_t value = *reg(s, address);

    if (address >= ICONT_REGS && address < ICONT_OWN) {
        IvaCore *core = &s->core[(address >> 12) & 1];

        switch (address & 0xfff) {
        case ICONT_IRQ_STATUS:
            value = core->status;
            break;
        case ICONT_IRQ_ENABLE:
        case ICONT_IRQ_DISABLE:
            value = core->enable;
            break;
        }
    } else if (address >= SYNCBOX && address < SYNCBOX + BOXES * SYNCBOX_SIZE) {
        uint32_t in = (address - SYNCBOX) % SYNCBOX_SIZE;

        if (in >= SB_TASK(0) && in < SB_TASK(TASKS) &&
            (in & 0x7f) == SB_PROGRESS) {
            value = task_progress(s, (address - SYNCBOX) / SYNCBOX_SIZE,
                                  (in - SB_TASK(0)) / 0x80);
        }
    }
    switch (address) {
    case VDMA_RAW:
    case VDMA_RAW + 0x10:
        value = s->vdma_done;
        break;
    case VDMA_STATUS(0):
    case VDMA_STATUS(1):
        value = s->vdma_done & *reg(s, address + 4);
        break;
    case IME3_STATUS:                   /* idle */
        value = 0x03000000;
        break;
    case ECD3_STATUS:                   /* waits for new data in a half */
        value = s->wait_half ? 0x10 : 0;
        break;
    case SYSCTRL_CLKST:
        value = ~*reg(s, SYSCTRL_CLKCTRL) & SYSCTRL_BLOCKS;
        break;
    case SYSCTRL_STDBYST:               /* the third is vDMA */
        value = icont_idle(s, 0) | icont_idle(s, 1) << 1 | 1 << 2;
        break;
    }
    return extract32(value, (offset & 3) * 8, size * 8);
}

static void icont_write(Dra7IvaState *s, uint32_t address, uint32_t value)
{
    int number = (address >> 12) & 1;
    IvaCore *core = &s->core[number];
    uint32_t in = address & 0xfff;

    switch (in) {
    case ICONT_IRQ_CLEAR:
        core->status &= ~value;
        icont_update(core);
        break;
    case ICONT_IRQ_ENABLE:
        core->enable |= value;
        icont_update(core);
        break;
    case ICONT_IRQ_DISABLE:
        core->enable &= ~value;
        icont_update(core);
        break;
    case ICONT_TASK_END:
        for (int task = 0; task < TASKS; task++) {
            if ((value >> task) & 1 && s->task[number][task].busy) {
                icont_task_end(s, number, task);
                try_start(s, number, task);
            }
        }
        deliver(s);
        ecd3_go_on(s);
        break;
    default:
        if (in >= ICONT_MOVER && in < ICONT_MOVER + 4 * 0x20) {
            uint32_t *channel = reg(s, address & ~0x1f);

            if ((in & 0x1f) == 8) {
                mover_start(s, number, channel);
            }
            channel[3] = 0;             /* not busy */
        }
    }
}

static void iva_write(void *opaque, hwaddr offset, uint64_t data, unsigned size)
{
    Dra7IvaState *s = opaque;
    uint32_t address = fold(REGS_OFFSET + (offset & ~3));
    uint32_t value = deposit32(*reg(s, address), (offset & 3) * 8, size * 8,
                               data);

    if (address >= SYNCBOX && address < SYNCBOX + BOXES * SYNCBOX_SIZE) {
        *reg(s, address) = value;
        box_write(s, address, value);
        return;
    }
    if (address >= ICONT_REGS) {
        *reg(s, address) = value;
        icont_write(s, address, value);
        return;
    }
    switch (address) {
    case VDMA_SYSCONFIG:
        s->vdma_done = value & 1 ? 0 : s->vdma_done;
        value &= ~1;
        break;
    case VDMA_RAW:
        s->vdma_done |= value;
        break;
    case VDMA_STATUS(0):
    case VDMA_STATUS(1):
        s->vdma_done &= ~value;
        break;
    case VDMA_TRIGGER:
        for (int group = 0; group < 32; group++) {
            if ((value >> group) & 1) {
                vdma_trigger(s, group);
            }
        }
        break;
    case ECD3_IPGW:
        if (value & 1) {
            ecd3_reset(s);
        }
        /* fall through */
    case CALC3_IPGW:
    case IPE3_IPGW:
    case MC3_IPGW:
        value &= ~1;                    /* soft reset, done at once */
        break;
    }
    *reg(s, address) = value;
    if (address == VDMA_PORT + 12) {
        vdma_port(s);
    } else if (address == IME3_COMMAND && value == 1) {
        ime3_start(s);
    } else if (address >= ECD3 && address < SYSCTRL_CLKCTRL) {
        ecd3_write(s, address, value);
    }
}

static const MemoryRegionOps iva_ops = {
    .read = iva_read,
    .write = iva_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/*
 * The mailbox's line to the ICONTs counts when it rises, and again when it is
 * still up at the end of the interrupt: the program clears its own bit first.
 */
static void mailbox_line(void *opaque, int n, int level)
{
    Dra7IvaState *s = opaque;

    if (level && !s->mailbox_line) {
        for (int i = 0; i < DRA7_IVA_CORES; i++) {
            icont_raise(&s->core[i], IRQ_MAILBOX);
        }
    }
    s->mailbox_line = level;
}

static uint64_t mailbox_eoi_read(void *opaque, hwaddr offset, unsigned size)
{
    return 0;
}

static void mailbox_eoi_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    Dra7IvaState *s = opaque;

    if (value == 3 && s->mailbox_line) {
        for (int i = 0; i < DRA7_IVA_CORES; i++) {
            icont_raise(&s->core[i], IRQ_MAILBOX);
        }
    }
}

static const MemoryRegionOps mailbox_eoi_ops = {
    .read = mailbox_eoi_read,
    .write = mailbox_eoi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* ------------------------------------------------------------------------
 * Reset, and starting the cores
 */
static bool core_released(IvaCore *core)
{
    return !core->iva->held[core->number] && !core->iva->held[2];
}

/* These run in the core's own thread, see dra7_ipu.c */
static void core_stop_work(CPUState *cs, run_on_cpu_data data)
{
    IvaCore *core = data.host_ptr;

    core->cpu.power_state = PSCI_OFF;
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
}

static void core_start_work(CPUState *cs, run_on_cpu_data data)
{
    IvaCore *core = data.host_ptr;

    if (core_released(core)) {          /* no machine reset in between */
        cpu_reset(cs);
        cs->halted = 0;
        core->cpu.power_state = PSCI_ON;
        icont_update(core);
    }
}

/* The logic's reset; the memories keep what is in them */
static void iva_clear(Dra7IvaState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->vdma_port, 0, sizeof(s->vdma_port));
    memset(s->task, 0, sizeof(s->task));
    s->vdma_done = s->first_message = s->message_count = 0;
    ecd3_reset(s);
    timer_del(s->turn);
    iva_h264_reset(s->h264);
    for (int i = 0; i < DRA7_IVA_CORES; i++) {
        s->core[i].status = s->core[i].enable = 0;
        icont_update(&s->core[i]);
    }
    device_cold_reset(s->mail);
}

static void iva_set_reset(void *opaque, int n, int level)
{
    Dra7IvaState *s = opaque;
    bool ran[DRA7_IVA_CORES], held = level;

    if (s->held[n] == held) {
        return;
    }
    for (int i = 0; i < DRA7_IVA_CORES; i++) {
        ran[i] = core_released(&s->core[i]);
    }
    s->held[n] = held;
    if (n == 2 && held) {
        iva_clear(s);
    }
    for (int i = 0; i < DRA7_IVA_CORES; i++) {
        IvaCore *core = &s->core[i];
        bool runs = core_released(core);

        if (runs != ran[i]) {
            async_run_on_cpu(CPU(&core->cpu),
                             runs ? core_start_work : core_stop_work,
                             RUN_ON_CPU_HOST_PTR(core));
        }
    }
}

static void iva_reset(DeviceState *dev)
{
    Dra7IvaState *s = DRA7_IVA(dev);

    for (int i = 0; i < DRA7_IVA_RESETS; i++) {
        s->held[i] = true;
    }
    for (int i = 0; i < DRA7_IVA_CORES; i++) {
        cpu_reset(CPU(&s->core[i].cpu));        /* and switches it off */
    }
    iva_clear(s);
}

static const VMStateDescription core_vmstate = {
    .name = TYPE_DRA7_IVA "-core",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(status, IvaCore),
        VMSTATE_UINT32(enable, IvaCore),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription iva_vmstate = {
    .name = TYPE_DRA7_IVA,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(core, Dra7IvaState, DRA7_IVA_CORES, 1,
                             core_vmstate, IvaCore),
        VMSTATE_TIMER_PTR(turn, Dra7IvaState),
        VMSTATE_UINT32_ARRAY(regs, Dra7IvaState, REGS_SIZE / 4),
        VMSTATE_UINT32_ARRAY(vdma_port, Dra7IvaState, 8),
        VMSTATE_UINT32(vdma_done, Dra7IvaState),
        VMSTATE_BUFFER_UNSAFE(task, Dra7IvaState, 0,
                              sizeof(IvaTask) * BOXES * TASKS),
        VMSTATE_UINT16_ARRAY(messages, Dra7IvaState, MESSAGES),
        VMSTATE_UINT8_ARRAY(message_source, Dra7IvaState, MESSAGES),
        VMSTATE_UINT32(first_message, Dra7IvaState),
        VMSTATE_UINT32(message_count, Dra7IvaState),
        VMSTATE_BOOL_ARRAY(held, Dra7IvaState, DRA7_IVA_RESETS),
        VMSTATE_BOOL(mailbox_line, Dra7IvaState),
        VMSTATE_BOOL(slice_ready, Dra7IvaState),
        VMSTATE_BOOL(slice_open, Dra7IvaState),
        VMSTATE_BOOL(wait_program, Dra7IvaState),
        VMSTATE_BOOL(wait_half, Dra7IvaState),
        VMSTATE_INT64(next_macroblock, Dra7IvaState),
        VMSTATE_STRUCT_POINTER(h264, Dra7IvaState, iva_h264_vmstate, IvaH264),
        VMSTATE_END_OF_LIST()
    }
};

static void core_realize(Dra7IvaState *s, int number)
{
    IvaCore *core = &s->core[number];
    Object *obj = OBJECT(s);

    core->number = number;
    core->iva = s;
    memory_region_init_ram(&core->itcm, obj, number ? "dra7.iva-itcm2" :
                           "dra7.iva-itcm1", ITCM_SIZE, &error_fatal);
    memory_region_init_ram(&core->dtcm, obj, number ? "dra7.iva-dtcm2" :
                           "dra7.iva-dtcm1", DTCM_SIZE, &error_fatal);
    memory_region_add_subregion(&s->fabric, ITCM_OFFSET(number), &core->itcm);
    memory_region_add_subregion(&s->fabric, DTCM_OFFSET(number), &core->dtcm);

    memory_region_init(&core->memory, obj, "dra7.iva-icont", 4 * GiB);
    memory_region_init_alias(&core->own_itcm, obj, "dra7.iva-own-itcm",
                             &core->itcm, 0, ITCM_SIZE);
    memory_region_add_subregion(&core->memory, 0, &core->own_itcm);
    memory_region_init_alias(&core->own_dtcm, obj, "dra7.iva-own-dtcm",
                             &core->dtcm, 0, DTCM_SIZE);
    memory_region_add_subregion(&core->memory, ICONT_DTCM, &core->own_dtcm);
    for (int i = 0; i < ARRAY_SIZE(icont_fabric); i++) {
        memory_region_init_alias(&core->fabric[i], obj, "dra7.iva-view",
                                 &s->fabric, 0, FABRIC_SIZE);
        memory_region_add_subregion(&core->memory, icont_fabric[i],
                                    &core->fabric[i]);
    }
    object_property_set_link(OBJECT(&core->cpu), "memory",
                             OBJECT(&core->memory), &error_abort);
    qdev_prop_set_bit(DEVICE(&core->cpu), "start-powered-off", true);
    qdev_realize(DEVICE(&core->cpu), NULL, &error_fatal);
}

static void iva_realize(DeviceState *dev, Error **errp)
{
    Dra7IvaState *s = DRA7_IVA(dev);
    Object *obj = OBJECT(dev);
    SysBusDevice *mail;

    memory_region_init_ram(&s->sl2, obj, "dra7.iva-sl2", SL2_SIZE,
                           &error_fatal);
    memory_region_add_subregion(&s->fabric, 0, &s->sl2);
    memory_region_init_ram(&s->buffers, obj, "dra7.iva-buffers", BUFFERS_SIZE,
                           &error_fatal);
    memory_region_add_subregion(&s->fabric, BUFFERS_OFFSET, &s->buffers);
    memory_region_init_ram(&s->ime3_program, obj, "dra7.iva-ime3",
                           IME3_PROGRAM_SIZE, &error_fatal);
    memory_region_add_subregion_overlap(&s->fabric, IME3_PROGRAM,
                                        &s->ime3_program, 1);

    address_space_init(&s->inner, &s->fabric, TYPE_DRA7_IVA);

    s->mail = qdev_new(TYPE_DRA7_MAILBOX);
    mail = SYS_BUS_DEVICE(s->mail);
    sysbus_realize_and_unref(mail, &error_fatal);
    memory_region_init_alias(&s->mailbox, obj, "dra7.iva-mailbox",
                             sysbus_mmio_get_region(mail, 0), 0, MAILBOX_SIZE);
    memory_region_add_subregion_overlap(&s->fabric, MAILBOX, &s->mailbox, 1);
    memory_region_init_io(&s->mailbox_eoi, obj, &mailbox_eoi_ops, s,
                          "dra7.iva-mailbox-eoi", 4);
    memory_region_add_subregion_overlap(&s->fabric, MAILBOX_EOI,
                                        &s->mailbox_eoi, 1);
    for (int i = 0; i < DRA7_IVA_IRQS; i++) {
        sysbus_pass_irq(SYS_BUS_DEVICE(dev), mail);
    }
    sysbus_connect_irq(mail, DRA7_IVA_IRQS,
                       qemu_allocate_irq(mailbox_line, s, 0));

    for (int i = 0; i < DRA7_IVA_CORES; i++) {
        core_realize(s, i);
    }
    /* The other CPUs' translated code must not be taken for these */
    qdev_prop_set_uint32(DEVICE(&s->cluster), "cluster-id", 2);
    qdev_realize(DEVICE(&s->cluster), NULL, &error_fatal);
}

static void iva_init(Object *obj)
{
    Dra7IvaState *s = DRA7_IVA(obj);

    memory_region_init(&s->fabric, obj, TYPE_DRA7_IVA, FABRIC_SIZE);
    memory_region_init_io(&s->io, obj, &iva_ops, s, "dra7.iva-registers",
                          REGS_SIZE);
    memory_region_add_subregion(&s->fabric, REGS_OFFSET, &s->io);
    memory_region_init_alias(&s->config, obj, "dra7.iva-config", &s->fabric,
                             CONFIG_OFFSET, FABRIC_SIZE - CONFIG_OFFSET);
    memory_region_init_alias(&s->sl2_view, obj, "dra7.iva-sl2-view", &s->fabric,
                             0, SL2_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->config);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->sl2_view);
    s->turn = timer_new_ns(QEMU_CLOCK_VIRTUAL, iva_turn, s);
    s->h264 = iva_h264_new();

    /*
     * QEMU has no ARM968E-S. The arm946 is the same core with a protection unit
     * and caches, which the program does not touch.
     */
    object_initialize_child(obj, "cluster", &s->cluster, TYPE_CPU_CLUSTER);
    for (int i = 0; i < DRA7_IVA_CORES; i++) {
        g_autofree char *name = g_strdup_printf("icont%d", i + 1);

        object_initialize_child(OBJECT(&s->cluster), name, &s->core[i].cpu,
                                ARM_CPU_TYPE_NAME("arm946"));
    }
    qdev_init_gpio_in_named(DEVICE(obj), iva_set_reset, DRA7_IVA_RESET,
                            DRA7_IVA_RESETS);
}

static void iva_finalize(Object *obj)
{
    timer_free(DRA7_IVA(obj)->turn);
    iva_h264_free(DRA7_IVA(obj)->h264);
}

static void iva_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), iva_reset);
    DEVICE_CLASS(klass)->realize = iva_realize;
    DEVICE_CLASS(klass)->vmsd = &iva_vmstate;
    DEVICE_CLASS(klass)->user_creatable = false;
}

static const TypeInfo iva_types[] = {
    {
        .name = TYPE_DRA7_IVA,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7IvaState),
        .instance_init = iva_init,
        .instance_finalize = iva_finalize,
        .class_init = iva_class_init,
    },
};

DEFINE_TYPES(iva_types)
