/*
 * PowerVR SGX544: registers, MMU and a stand-in for the microkernel.
 *
 * The microcode the driver loads is not executed. A kick runs the kernel
 * command queue here, on the main loop. The renderer in gpu/vk draws in a
 * thread, one command at a time, and only when that is over does the main loop
 * tell the guest: status words, sync objects, the queue's read offset, and then
 * the interrupt. So all that the command reads and writes is the guest's again
 * at that point and not before, as with the hardware. See docs/graphics.md.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/cutils.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "exec/address-spaces.h"
#include "system/cpu-timers.h"
#include "system/runstate.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "qom/object.h"
#include "vp4r_sgx.h"
#include "migration/vmstate.h"

#define SGX_SIZE              0x10000
#define SGX_BANK_MASK         0x3fff
#define CR_EVENT_KICK1        0x0ab0
#define CR_EVENT_KICK2        0x0ac0
#define CR_EVENT_KICKER       0x0ac4
#define CR_EVENT_KICK         0x0ac8
#define CR_USE_CODE_BASE_0    0x0a0c    /* 16 of them */
#define CR_BIF_DIR_LIST_BASE7 0x0c50    /* the context of the microkernel */
#define CR_EDM_TASKS0         0x0b10    /* sampled with 0x0b1c by SGXOSTimer */
#define CR_EVENT_STATUS       0x012c
#define CR_EVENT_HOST_ENABLE  0x0130
#define CR_EVENT_HOST_CLEAR   0x0134
#define CR_OCP_IRQSTATUS_2    0xfe38
#define CR_OCP_IRQENABLE_SET_2 0xfe44
#define CR_OCP_IRQENABLE_CLR_2 0xfe50
#define EVENT_SW              (1u << 14)
#define EVENT_MASTER          (1u << 31)

/* kernel data heap of the driver and the TA/3D control block in it */
#define KERNEL_HEAP           0xf4000000
#define KERNEL_HEAP_SCAN      0x00040000
#define TA3D_HOST_CTL         0x04
#define TA3D_CCB_CTL          0x08
#define TA3D_CCB              0x68
#define HOST_CTL_INIT_STATUS  0x00
#define HOST_CTL_POWER        0x04
#define POWER_IDLE_COMPLETE   (1u << 2)
#define POWER_OFF_COMPLETE    (1u << 3)
#define HOST_CTL_CLEANUP      0x08
#define CLEANUP_COMPLETE      (1u << 0)
#define CLEANUP_DONE          (1u << 2)
#define INIT_COMPLETE         1
#define CCB_MASK              255
#define MISCINFO_READY        1

/*
 * Entry points of this build's microkernel program, which the driver puts in
 * the command's first word (seen in captures).
 */
#define KICK_GETMISCINFO      0x27f
#define KICK_TRANSFER         0x101
#define KICK_TA               0x11b
#define KICK_POWER            0x0da     /* data: -, 1 off, 2 idle, 3 resume */
#define KICK_CLEANUP          0x138     /* data: type, hardware data address */
#define KICK_PROCESS_QUEUES   0x24e     /* nothing is ever left pending here */

/* SUPPORT_ACTIVE_POWER_MANAGEMENT in the build options */
#define OPTION_POWER_MANAGEMENT (1u << 15)

/* hardware render and transfer contexts */
#define CONTEXT_PD            0x08      /* physical */
#define CONTEXT_CCB           0x0c
#define CONTEXT_CCB_CTL       0x10
#define CLIENT_CCB_SIZE       0x10000

/* SGXMKIF_CMDTA and its shared part (SGXMKIF_CMDTA_SHARED) */
#define CMDTA_FLAGS           0x04
#define CMDTA_FIRST_KICK      (1u << 0) /* of the kicks of one scene */
#define CMDTA_LAST_KICK       (1u << 1)
#define CMDTA_BACKGROUND      0x08      /* PDS words of the background object */
#define CMDTA_HW_SYNC_LIST    0x3c
#define CMDTA_SHARED_OFFSET   0x50
#define CMDTA_TATQ_SYNCS      0x0c
#define CMDTA_3DTQ_SYNCS      0x1c
#define CMDTA_TA3D_SYNC       0x2c
#define CMDTA_NUM_SRC_SYNCS   0x44
#define CMDTA_TA_STATUS       0x348
#define CMDTA_3D_STATUS       0x448
#define CMDTA_3D_REGS         0x38      /* kernel address of the 3D registers */
#define CMDTA_VDM_BASE        0x4d0
/*
 * Two structures of a scene are lent to the microkernel until it is rendered.
 * The client library has three of each. It sets a word to 1 when it takes one,
 * and with none left waits in SGXKickTA until a word is 0 again: without the
 * release a client can render three times. The GPU address of the word is at:
 */
#define SYNC_LIST_ACCESS      0x00      /* sAccessDevAddr of the sync list */
#define REGS3D_ACCESS         0xf8      /* the same in the 3D registers */
#define REGS3D_PIXEL_EVENT    0x84      /* its pixel event data address */
#define REGS3D_BACKGROUND_DEPTH 0x68
/* and of SGXMKIF_TRANSFERCMD */
#define TRANSFER_WINDOW       0x18      /* its control stream is in there */
#define TRANSFER_FIRST_TILE   0x30
#define TRANSFER_LAST_TILE    0x34
#define TRANSFER_PIXEL_EVENT  0x24

/* SGXMKIF_TRANSFERCMD_SHARED */
#define TRANSFER_SHARED_OFFSET  0xb4
#define TRANSFER_NUM_DST_SYNCS  0xc4
#define TRANSFER_TA_SYNCS       0xe0
#define TRANSFER_3D_SYNCS       0xf0
#define TRANSFER_STATUS         0x100

#define SYNC_OBJECT_SIZE      24
#define MAX_KICKED            32        /* contexts with kicks to answer */

OBJECT_DECLARE_SIMPLE_TYPE(Vp4rSgxState, VP4R_SGX)

struct Vp4rSgxState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    QEMUBH *ukernel;
    bool power_management;      /* the driver build has this option */
    uint32_t regs[SGX_SIZE / 4];
    uint32_t pd, host_ctl, ccb, ccb_ctl, edm_tasks, captures;
    uint32_t commands;                  /* seen, for VP4R_SGX_CAPTURE_SKIP */
    /* client contexts, their kind of kick, and how many are not answered */
    uint32_t kicked[MAX_KICKED], kick_kind[MAX_KICKED], kicks[MAX_KICKED];
    uint32_t next_slot;                 /* they take turns */
    /* the command that is being drawn: its slot, or -1, and address */
    int running;
    uint32_t running_cmd;
    Vp4rSgxGpu *gpu;                    /* NULL: none, or not opened yet */
    bool gpu_tried;
    /* the renderer's scenes under way, only while a snapshot is made or read */
    void *scenes;
    uint32_t scenes_size;
};

static uint32_t ldl_phys_le(hwaddr a)
{
    return address_space_ldl_le(&address_space_memory, a,
                                MEMTXATTRS_UNSPECIFIED, NULL);
}

/*
 * {address, PTE, 4096 bytes} for every page mapped by directory pd; for a page
 * of zeros the address has bit 0 set and the bytes are left out.
 */
static void sgx_capture_space(FILE *f, uint32_t pd)
{
    g_autofree uint8_t *page = g_malloc(4096);

    for (unsigned i = 0; i < 1024; i++) {
        uint32_t pde = ldl_phys_le(pd + i * 4);

        for (unsigned j = 0; (pde & 1) && j < 1024; j++) {
            uint32_t pte = ldl_phys_le((pde & ~0xfffu) + j * 4);
            uint32_t head[2] = { i << 22 | j << 12, pte };

            if (pte & 1) {
                bool zero;

                address_space_read(&address_space_memory, pte & ~0xfffu,
                                   MEMTXATTRS_UNSPECIFIED, page, 4096);
                zero = buffer_is_zero(page, 4096);
                head[0] |= zero;        /* most pages are: no bytes follow */
                fwrite(head, 4, 2, f);
                if (!zero) {
                    fwrite(page, 1, 4096, f);
                }
            }
        }
    }
}

/*
 * With VP4R_SGX_CAPTURE=DIR, the first VP4R_SGX_CAPTURE_MAX (64) commands,
 * after VP4R_SGX_CAPTURE_SKIP (0) others, leave cmdNN.bin with its eight words,
 * the registers and the kernel address space, and for a render or transfer kick
 * cmdNN.client with the address space of the client, for offline study. They
 * hold firmware content: keep them out of the repository.
 */
static void sgx_capture(Vp4rSgxState *s, const uint32_t cmd[8],
                        uint32_t client_pd)
{
    const char *dir = getenv("VP4R_SGX_CAPTURE");
    const char *max = getenv("VP4R_SGX_CAPTURE_MAX");
    const char *skip = getenv("VP4R_SGX_CAPTURE_SKIP");
    g_autofree char *name = NULL;
    g_autofree char *client = NULL;
    FILE *f;

    if (!dir || s->commands++ < (skip ? strtoul(skip, NULL, 0) : 0) ||
        s->captures >= (max ? strtoul(max, NULL, 0) : 64)) {
        return;
    }
    name = g_strdup_printf("%s/cmd%02u.bin", dir, s->captures);
    client = g_strdup_printf("%s/cmd%02u.client", dir, s->captures++);
    f = fopen(name, "wb");
    if (!f) {
        return;
    }
    /* writing takes seconds: the guest's clock must not see them */
    cpu_disable_ticks();
    fwrite(cmd, 4, 8, f);
    fwrite(s->regs, 4, SGX_SIZE / 4, f);
    sgx_capture_space(f, s->pd);
    fclose(f);
    if (client_pd && (f = fopen(client, "wb"))) {
        sgx_capture_space(f, client_pd);
        fclose(f);
    }
    cpu_enable_ticks();
}

static uint32_t sgx_ldl(Vp4rSgxState *s, uint32_t va)
{
    uint32_t pa;

    if (!vp4r_sgx_translate(s->pd, va, &pa)) {
        qemu_log_mask(LOG_GUEST_ERROR, "sgx: read of unmapped 0x%08x\n", va);
        return 0;
    }
    return ldl_phys_le(pa);
}

static void sgx_stl(Vp4rSgxState *s, uint32_t va, uint32_t value)
{
    uint32_t pa;

    if (!vp4r_sgx_translate(s->pd, va, &pa)) {
        qemu_log_mask(LOG_GUEST_ERROR, "sgx: write of unmapped 0x%08x\n", va);
        return;
    }
    address_space_stl_le(&address_space_memory, pa, value,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

/*
 * The structures the microkernel program would know by address. The driver
 * allocates them in the kernel data heap; the TA/3D control block there starts
 * with its own address, followed by the host control block and the CCB control.
 */
static bool sgx_find_layout(Vp4rSgxState *s)
{
    for (uint32_t va = KERNEL_HEAP; va < KERNEL_HEAP + KERNEL_HEAP_SCAN;
         va += 0x100) {
        uint32_t pa;

        if (!vp4r_sgx_translate(s->pd, va, &pa) || ldl_phys_le(pa) != va) {
            continue;
        }
        s->host_ctl = sgx_ldl(s, va + TA3D_HOST_CTL);
        s->ccb_ctl = sgx_ldl(s, va + TA3D_CCB_CTL);
        s->ccb = sgx_ldl(s, va + TA3D_CCB);
        qemu_log_mask(LOG_UNIMP, "sgx: TA3D control 0x%08x: host control "
                      "0x%08x, CCB 0x%08x, CCB control 0x%08x\n",
                      va, s->host_ctl, s->ccb, s->ccb_ctl);
        return true;
    }
    return false;
}

static void sgx_update_irq(Vp4rSgxState *s)
{
    if (s->regs[CR_EVENT_STATUS / 4] & s->regs[CR_EVENT_HOST_ENABLE / 4]) {
        s->regs[CR_OCP_IRQSTATUS_2 / 4] |= 1;
    }
    qemu_set_irq(s->irq, s->regs[CR_OCP_IRQSTATUS_2 / 4] &
                         s->regs[CR_OCP_IRQENABLE_SET_2 / 4] & 1);
}

/* The microkernel's "look at the host control block" interrupt. */
static void sgx_signal_host(Vp4rSgxState *s)
{
    s->regs[CR_EVENT_STATUS / 4] |= EVENT_SW | EVENT_MASTER;
    sgx_update_irq(s);
}

static void sgx_misc_info(Vp4rSgxState *s, uint32_t out)
{
    /*
     * PVRSRV_SGX_MISCINFO_INFO: flags, features, structure sizes. The values
     * are those of this DDK build (pvrsrvinit.so), which the driver compares.
     */
    const uint32_t reply[] = {
        0x00010105, 0x01190000,         /* core revision and ID */
        0x00010913, 2291151,            /* DDK version and build */
        0, 0,                           /* software core ID, revision: skip */
        0x10062418 | (s->power_management ? OPTION_POWER_MANAGEMENT : 0),
        0x510, 0x468, 0x518, 0x124, 0xf8, 0x3c, 0x40, 0x488, 0x58, 0x70,
        0xfc, 0x8c, 0x20,               /* sizeof of the shared structures */
    };

    for (int i = 0; i < ARRAY_SIZE(reply); i++) {
        sgx_stl(s, out + 4 + i * 4, reply[i]);
    }
    sgx_stl(s, out, sgx_ldl(s, out) | MISCINFO_READY);
}

/*
 * Tell the driver that one operation on a sync object is over. "address" is a
 * completion counter; the driver's count of queued operations is the word
 * before it. A command also carries values it only waits for (the driver did
 * not count an operation for them): completing those would push the completion
 * counter past the pending one, and whoever waits for the two to be equal
 * would wait for ever.
 */
static void sgx_complete(Vp4rSgxState *s, uint32_t address, uint32_t pending)
{
    if (address && sgx_ldl(s, address - 4) != pending) {
        sgx_stl(s, address, pending + 1);
    }
}

/*
 * A command runs only when what it depends on is over: the completion counter
 * at "address" has reached "value". Completing a command early would move a
 * counter past an operation the CPU still holds (a window system posting a
 * buffer), which the driver reports as a bad synchronisation state and the
 * window system then gives up posting.
 */
static bool sgx_reached(Vp4rSgxState *s, uint32_t address, uint32_t value)
{
    return !address || (int32_t)(sgx_ldl(s, address) - value) >= 0;
}

/* A source waits for the writes to it */
static bool sgx_sync_read_ready(Vp4rSgxState *s, uint32_t va)
{
    return sgx_reached(s, sgx_ldl(s, va + 12), sgx_ldl(s, va + 8));
}

/* a destination for the writes and both kinds of reads */
static bool sgx_sync_write_ready(Vp4rSgxState *s, uint32_t va)
{
    return sgx_sync_read_ready(s, va) &&
           sgx_reached(s, sgx_ldl(s, va + 4), sgx_ldl(s, va)) &&
           sgx_reached(s, sgx_ldl(s, va + 20), sgx_ldl(s, va + 16));
}

static bool sgx_sync_queue_ready(Vp4rSgxState *s, uint32_t va)
{
    return sgx_reached(s, sgx_ldl(s, va + 4), sgx_ldl(s, va)) &&
           sgx_reached(s, sgx_ldl(s, va + 12), sgx_ldl(s, va + 8));
}

/* {address, value} pairs the driver wants written when the work is done */
static void sgx_write_status(Vp4rSgxState *s, uint32_t va, unsigned count,
                             unsigned limit)
{
    for (unsigned i = 0; i < MIN(count, limit); i++, va += 8) {
        uint32_t address = sgx_ldl(s, va);

        if (address) {
            sgx_stl(s, address, sgx_ldl(s, va + 4));
        }
    }
}

/* Give a structure back to the client library: clear its access word. */
static void sgx_release(Vp4rSgxState *s, uint32_t address)
{
    if (address) {
        sgx_stl(s, address, 0);
    }
}

/* One PVRSRV_DEVICE_SYNC_OBJECT that was read from (source) */
static void sgx_sync_read_done(Vp4rSgxState *s, uint32_t va)
{
    sgx_complete(s, sgx_ldl(s, va + 4), sgx_ldl(s, va));
}

/* and one that was written to (destination) */
static void sgx_sync_write_done(Vp4rSgxState *s, uint32_t va)
{
    sgx_complete(s, sgx_ldl(s, va + 12), sgx_ldl(s, va + 8));
}

/* The TA-TQ and 3D-TQ pairs: {write value, address, read value, address} */
static void sgx_sync_queue_done(Vp4rSgxState *s, uint32_t va)
{
    sgx_complete(s, sgx_ldl(s, va + 4), sgx_ldl(s, va));
    sgx_complete(s, sgx_ldl(s, va + 12), sgx_ldl(s, va + 8));
}

static bool sgx_render_ready(Vp4rSgxState *s, uint32_t cmd)
{
    uint32_t shared = cmd + CMDTA_SHARED_OFFSET;
    uint32_t list = sgx_ldl(s, cmd + CMDTA_HW_SYNC_LIST);
    uint32_t sources = sgx_ldl(s, shared + CMDTA_NUM_SRC_SYNCS);

    if (!sgx_sync_queue_ready(s, shared + CMDTA_TATQ_SYNCS) ||
        !sgx_sync_queue_ready(s, shared + CMDTA_3DTQ_SYNCS) ||
        !sgx_sync_write_ready(s, shared + CMDTA_TA3D_SYNC)) {
        return false;
    }
    for (unsigned i = 0; i < MIN(sources, 32); i++) {
        if (!sgx_sync_read_ready(s, shared + CMDTA_NUM_SRC_SYNCS + 4 +
                                 i * SYNC_OBJECT_SIZE)) {
            return false;
        }
    }
    if (list) {
        uint32_t count = sgx_ldl(s, list + 4);

        for (unsigned i = 0; i < MIN(count, 8); i++) {
            if (!sgx_sync_write_ready(s, list + 8 + i * SYNC_OBJECT_SIZE)) {
                return false;
            }
        }
    }
    return true;
}

/* Opened by the first command: many runs never draw */
static Vp4rSgxGpu *sgx_gpu(Vp4rSgxState *s)
{
    if (!s->gpu_tried) {
        bool ticking = runstate_is_running();

        s->gpu_tried = true;
        /* starting Vulkan takes long: the guest's clock must not see it */
        if (ticking) {
            cpu_disable_ticks();
        }
        s->gpu = vp4r_sgx_gpu_open(s->ukernel);
        if (ticking) {
            cpu_enable_ticks();
        }
    }
    return s->gpu;
}

/* Of the 3D registers: how texels in YUV become RGB */
static const uint8_t regs3d_yuv[SGX_YUV_WORDS] = {
    0xb8, 0xbc, 0xc0, 0xc4, 0xd8, 0xe0,
};

/* What the renderer needs of a render command, */
static void sgx_render_work(Vp4rSgxState *s, uint32_t cmd, SgxRender *r)
{
    uint32_t regs3d = sgx_ldl(s, cmd + CMDTA_3D_REGS);
    uint32_t flags = sgx_ldl(s, cmd + CMDTA_FLAGS);
    uint32_t depth = sgx_ldl(s, regs3d + REGS3D_BACKGROUND_DEPTH);

    *r = (SgxRender) {
        .scene = regs3d, .first = flags & CMDTA_FIRST_KICK,
        .last = flags & CMDTA_LAST_KICK,
        .vdm = sgx_ldl(s, cmd + CMDTA_VDM_BASE),
        .pixel_event = sgx_ldl(s, regs3d + REGS3D_PIXEL_EVENT),
    };
    for (int i = 0; i < ARRAY_SIZE(r->background); i++) {
        r->background[i] = sgx_ldl(s, cmd + CMDTA_BACKGROUND + i * 4);
    }
    memcpy(&r->background_depth, &depth, 4);
    for (int i = 0; i < SGX_YUV_WORDS; i++) {
        r->yuv[i] = sgx_ldl(s, regs3d + regs3d_yuv[i]);
    }
    memcpy(r->code_base, &s->regs[CR_USE_CODE_BASE_0 / 4],
           sizeof(r->code_base));
}

/* and of a transfer command */
static void sgx_transfer_work(Vp4rSgxState *s, uint32_t cmd, SgxTransfer *t)
{
    *t = (SgxTransfer) {
        .flags = sgx_ldl(s, cmd),
        .stream_window = sgx_ldl(s, cmd + TRANSFER_WINDOW),
        .pixel_event = sgx_ldl(s, cmd + TRANSFER_PIXEL_EVENT),
        .first_tile = sgx_ldl(s, cmd + TRANSFER_FIRST_TILE),
        .last_tile = sgx_ldl(s, cmd + TRANSFER_LAST_TILE),
    };
    memcpy(t->code_base, &s->regs[CR_USE_CODE_BASE_0 / 4],
           sizeof(t->code_base));
}

/* A render command (SGXMKIF_CMDTA) is over; returns its size. */
static uint32_t sgx_render_done(Vp4rSgxState *s, uint32_t cmd)
{
    uint32_t shared = cmd + CMDTA_SHARED_OFFSET;
    uint32_t list = sgx_ldl(s, cmd + CMDTA_HW_SYNC_LIST);
    uint32_t sources = sgx_ldl(s, shared + CMDTA_NUM_SRC_SYNCS);
    uint32_t regs3d = sgx_ldl(s, cmd + CMDTA_3D_REGS);
    uint32_t flags = sgx_ldl(s, cmd + CMDTA_FLAGS);

    sgx_write_status(s, shared + CMDTA_TA_STATUS, sgx_ldl(s, shared + 4), 32);
    if (flags & CMDTA_LAST_KICK) {
        /*
         * Every kick has them, with the same values in a scene (seen): they say
         * that its 3D phase is over. The driver frees textures by them, which
         * kicks still in the queue can need.
         */
        sgx_write_status(s, shared + CMDTA_3D_STATUS, sgx_ldl(s, shared + 8),
                         4);
    }
    sgx_sync_queue_done(s, shared + CMDTA_TATQ_SYNCS);
    sgx_sync_queue_done(s, shared + CMDTA_3DTQ_SYNCS);
    sgx_sync_write_done(s, shared + CMDTA_TA3D_SYNC);
    for (unsigned i = 0; i < MIN(sources, 32); i++) {
        sgx_sync_read_done(s, shared + CMDTA_NUM_SRC_SYNCS + 4 +
                           i * SYNC_OBJECT_SIZE);
    }
    if (!(flags & CMDTA_LAST_KICK)) {
        return sgx_ldl(s, cmd);         /* more of this scene is to come */
    }
    if (list) {                 /* SGXMKIF_HWDEVICE_SYNC_LIST: destinations */
        uint32_t count = sgx_ldl(s, list + 4);

        for (unsigned i = 0; i < MIN(count, 8); i++) {
            sgx_sync_write_done(s, list + 8 + i * SYNC_OBJECT_SIZE);
        }
        sgx_release(s, sgx_ldl(s, list + SYNC_LIST_ACCESS));
    }
    if (regs3d) {
        sgx_release(s, sgx_ldl(s, regs3d + REGS3D_ACCESS));
    }
    return sgx_ldl(s, cmd);             /* ui32Size */
}

static bool sgx_transfer_ready(Vp4rSgxState *s, uint32_t cmd)
{
    uint32_t shared = cmd + TRANSFER_SHARED_OFFSET;
    uint32_t sources = sgx_ldl(s, shared);

    for (unsigned i = 0; i < MIN(sources, 8); i++) {
        if (!sgx_sync_read_ready(s, shared + 4 + i * SYNC_OBJECT_SIZE)) {
            return false;
        }
    }
    if (sgx_ldl(s, shared + TRANSFER_NUM_DST_SYNCS) &&
        !sgx_sync_write_ready(s, shared + TRANSFER_NUM_DST_SYNCS + 4)) {
        return false;
    }
    return sgx_sync_queue_ready(s, shared + TRANSFER_TA_SYNCS) &&
           sgx_sync_queue_ready(s, shared + TRANSFER_3D_SYNCS);
}

/* A transfer queue command (SGXMKIF_TRANSFERCMD) is over. */
static uint32_t sgx_transfer_done(Vp4rSgxState *s, uint32_t cmd)
{
    uint32_t shared = cmd + TRANSFER_SHARED_OFFSET;
    uint32_t sources = sgx_ldl(s, shared);
    uint32_t dests = sgx_ldl(s, shared + TRANSFER_NUM_DST_SYNCS);

    for (unsigned i = 0; i < MIN(sources, 8); i++) {
        sgx_sync_read_done(s, shared + 4 + i * SYNC_OBJECT_SIZE);
    }
    if (dests) {
        sgx_sync_write_done(s, shared + TRANSFER_NUM_DST_SYNCS + 4);
    }
    sgx_sync_queue_done(s, shared + TRANSFER_TA_SYNCS);
    sgx_sync_queue_done(s, shared + TRANSFER_3D_SYNCS);
    sgx_write_status(s, shared + TRANSFER_STATUS + 4,
                     sgx_ldl(s, shared + TRANSFER_STATUS), 4);
    return sgx_ldl(s, cmd + 4);         /* size in the client's buffer */
}

/*
 * Tell the guest that the command being drawn is over. Mostly it is; if the VM
 * is being stopped it is waited for. It is also told when nothing was drawn:
 * the chip's own recovery from a hang, after which the driver goes on with the
 * next command, looks the same from here.
 */
#define STOP_SECONDS    5       /* then it is given up */
static void sgx_finish(Vp4rSgxState *s)
{
    int slot = s->running;
    uint32_t cmd = s->running_cmd, context = s->kicked[slot];
    uint32_t ctl = sgx_ldl(s, context + CONTEXT_CCB_CTL), size;

    if (s->gpu) {
        const SgxWork *w = sgx_worker_wait(vp4r_sgx_gpu_worker(s->gpu),
                                           STOP_SECONDS);

        if (!w->transfer) {
            qemu_log_mask(LOG_UNIMP, "sgx: scene 0x%08x%s: %u draws, %u left "
                          "out, %.0f us, at %.0f ms, guest %" PRId64 " ms\n",
                          w->render.scene, w->render.last ? " done" : "",
                          w->draws, w->left_out, w->seconds * 1e6,
                          w->started * 1e3,
                          qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
        }
        if (!w->complete) {
            qemu_log_mask(LOG_UNIMP, "sgx: %s 0x%08x is not complete\n",
                          w->transfer ? "transfer" : "scene",
                          w->transfer ? w->copy.flags : w->render.scene);
        }
    }
    s->running = -1;
    s->kicks[slot]--;
    size = s->kick_kind[slot] == KICK_TRANSFER ? sgx_transfer_done(s, cmd)
                                               : sgx_render_done(s, cmd);
    if (!size || size > 0x1000) {
        qemu_log_mask(LOG_GUEST_ERROR, "sgx: bad command size 0x%x\n", size);
        sgx_stl(s, ctl + 4, sgx_ldl(s, ctl));
    } else {
        sgx_stl(s, ctl + 4,
                (sgx_ldl(s, ctl + 4) + size) & (CLIENT_CCB_SIZE - 1));
    }
    sgx_signal_host(s);
}

/*
 * Start the next command of a hardware render or transfer context, from the
 * circular buffer its client queues them in, if there is a kick for it and what
 * it waits for is over. A command is in the buffer before what it reads is: the
 * client writes a texture's data to its staging buffer after moving the write
 * offset, and then kicks. So one without a kick of its own is left alone.
 */
static bool sgx_start(Vp4rSgxState *s, int slot)
{
    uint32_t context = s->kicked[slot];
    uint32_t base = sgx_ldl(s, context + CONTEXT_CCB);
    uint32_t ctl = sgx_ldl(s, context + CONTEXT_CCB_CTL);
    uint32_t read = sgx_ldl(s, ctl + 4), cmd = base + read;
    SgxWork work = {
        .transfer = s->kick_kind[slot] == KICK_TRANSFER,
    };

    if (read == sgx_ldl(s, ctl)) {
        qemu_log_mask(LOG_GUEST_ERROR, "sgx: context 0x%08x: %u kicks without "
                      "a command\n", context, s->kicks[slot]);
        s->kicks[slot] = 0;
        return false;
    }
    if (!(work.transfer ? sgx_transfer_ready(s, cmd)
                        : sgx_render_ready(s, cmd))) {
        return false;                   /* it has to wait for another */
    }
    s->running = slot;
    s->running_cmd = cmd;
    if (!sgx_gpu(s)) {
        return true;
    }
    if (work.transfer) {
        sgx_transfer_work(s, cmd, &work.copy);
    } else {
        sgx_render_work(s, cmd, &work.render);
        work.render.context = context;
    }
    vp4r_sgx_gpu_start(s->gpu, sgx_ldl(s, context + CONTEXT_PD) & ~0xfffu,
                       &work);
    return true;
}

/*
 * Start a command of any context, if none is being drawn. The driver kicks
 * again (PROCESS_QUEUES) when the CPU has finished with something that one
 * waits for.
 */
static bool sgx_schedule(Vp4rSgxState *s)
{
    for (int i = 0; i < MAX_KICKED && s->running < 0; i++) {
        int slot = (s->next_slot + i) % MAX_KICKED;

        if (s->kicks[slot] && sgx_start(s, slot)) {
            s->next_slot = slot + 1;
            if (!s->gpu) {              /* nobody draws */
                sgx_finish(s);
                i = -1;
            }
        }
    }
    return s->running >= 0;
}

/* One more command to run for this context. False: too many contexts. */
static bool sgx_kick(Vp4rSgxState *s, uint32_t context, uint32_t kind)
{
    int slot = -1;

    for (int i = 0; i < MAX_KICKED; i++) {
        if (s->kicks[i] && s->kicked[i] == context) {
            slot = i;
            break;
        }
        if (!s->kicks[i] && slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        return false;
    }
    s->kicked[slot] = context;
    s->kick_kind[slot] = kind;
    s->kicks[slot]++;
    return true;
}

/*
 * The driver is about to free a structure the microkernel may know, and polls
 * until it is told that nothing uses it any more. All that can run has been
 * run; what a context still waits for will not come.
 */
static void sgx_cleanup(Vp4rSgxState *s, uint32_t address)
{
    for (int i = 0; i < MAX_KICKED; i++) {
        if (s->kicks[i] && s->kicked[i] == address) {
            qemu_log_mask(LOG_GUEST_ERROR, "sgx: context 0x%08x ends with %u "
                          "commands that wait\n", address, s->kicks[i]);
            s->kicks[i] = 0;
        }
    }
    if (s->gpu) {
        sgx_worker_drop(vp4r_sgx_gpu_worker(s->gpu), address);
    }
    sgx_stl(s, s->host_ctl + HOST_CTL_CLEANUP,
            sgx_ldl(s, s->host_ctl + HOST_CTL_CLEANUP) |
            CLEANUP_COMPLETE | CLEANUP_DONE);
}

/* False: it has to wait until what is being drawn is over. */
static bool sgx_command(Vp4rSgxState *s, const uint32_t cmd[8])
{
    uint32_t client_pd = 0;

    /* captures show memory with all commands before them done */
    if ((cmd[0] == KICK_CLEANUP || getenv("VP4R_SGX_CAPTURE")) &&
        sgx_schedule(s)) {
        return false;
    }

    qemu_log_mask(LOG_UNIMP, "sgx: command %08x cache %x data %08x %08x %08x "
                  "%08x %08x %08x\n", cmd[0], cmd[1], cmd[2], cmd[3], cmd[4],
                  cmd[5], cmd[6], cmd[7]);
    if (cmd[0] == KICK_TRANSFER || cmd[0] == KICK_TA) {
        client_pd = sgx_ldl(s, cmd[3] + CONTEXT_PD) & ~0xfffu;
    }
    sgx_capture(s, cmd, client_pd);
    switch (cmd[0]) {
    case KICK_GETMISCINFO:
        sgx_misc_info(s, cmd[3]);
        break;
    case KICK_TRANSFER:
    case KICK_TA:
        if (!sgx_kick(s, cmd[3], cmd[0])) {
            qemu_log_mask(LOG_UNIMP, "sgx: too many contexts\n");
        }
        break;
    case KICK_CLEANUP:
        sgx_cleanup(s, cmd[3]);
        break;
    case KICK_PROCESS_QUEUES:
        break;
    case KICK_POWER:
        if (cmd[3] == 1 || cmd[3] == 2) {
            sgx_stl(s, s->host_ctl + HOST_CTL_POWER,
                    sgx_ldl(s, s->host_ctl + HOST_CTL_POWER) |
                    (cmd[3] == 1 ? POWER_OFF_COMPLETE : POWER_IDLE_COMPLETE));
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sgx: command %08x not implemented\n",
                      cmd[0]);
        break;
    }
    return true;
}

/* A kick, or the end of a drawing. Runs on the main loop. */
static void sgx_ukernel(void *opaque)
{
    Vp4rSgxState *s = opaque;
    uint32_t pd = s->regs[CR_BIF_DIR_LIST_BASE7 / 4] & ~0xfffu;
    uint32_t read, write;
    bool worked = false;

    if (!pd || !runstate_is_running()) {
        return;                         /* sgx_vm_state() comes back to it */
    }
    if (pd != s->pd) {
        s->pd = pd;
        s->ccb = 0;
    }
    if (!s->ccb && !sgx_find_layout(s)) {
        qemu_log_mask(LOG_UNIMP, "sgx: kick, but no TA3D control block\n");
        return;
    }
    sgx_stl(s, s->host_ctl + HOST_CTL_INIT_STATUS,
            sgx_ldl(s, s->host_ctl + HOST_CTL_INIT_STATUS) | INIT_COMPLETE);
    write = sgx_ldl(s, s->ccb_ctl) & CCB_MASK;
    read = sgx_ldl(s, s->ccb_ctl + 4) & CCB_MASK;
    if (s->running >= 0 && !sgx_worker_working(vp4r_sgx_gpu_worker(s->gpu))) {
        sgx_finish(s);
    }
    while (read != write) {
        uint32_t cmd[8];

        for (int i = 0; i < 8; i++) {
            cmd[i] = sgx_ldl(s, s->ccb + read * sizeof(cmd) + i * 4);
        }
        if (!sgx_command(s, cmd)) {
            break;
        }
        read = (read + 1) & CCB_MASK;
        sgx_stl(s, s->ccb_ctl + 4, read);
        worked = true;
    }
    sgx_schedule(s);
    if (worked) {
        sgx_signal_host(s);
    }
}

static uint64_t sgx_read(void *opaque, hwaddr offset, unsigned size)
{
    Vp4rSgxState *s = opaque;

    /* the driver's watchdog: these must move while the microkernel lives */
    if (offset == CR_EDM_TASKS0) {
        return ++s->edm_tasks;
    }
    return s->regs[offset / 4];
}

static void sgx_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Vp4rSgxState *s = opaque;
    unsigned reg = offset & SGX_BANK_MASK;

    switch (offset) {
    case CR_EVENT_HOST_CLEAR:
        s->regs[CR_EVENT_STATUS / 4] &= ~value;
        sgx_update_irq(s);
        return;
    case CR_OCP_IRQSTATUS_2:            /* write 1 to clear */
        s->regs[offset / 4] &= ~value;
        sgx_update_irq(s);
        return;
    case CR_OCP_IRQENABLE_CLR_2:
        s->regs[CR_OCP_IRQENABLE_SET_2 / 4] &= ~value;
        sgx_update_irq(s);
        return;
    }
    s->regs[offset / 4] = value;
    if ((reg == CR_EVENT_KICK || reg == CR_EVENT_KICK1 ||
         reg == CR_EVENT_KICK2) && (value & 1)) {
        qemu_bh_schedule(s->ukernel);
    }
    sgx_update_irq(s);
}

static const MemoryRegionOps sgx_ops = {
    .read = sgx_read,
    .write = sgx_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * When the VM stops, a command that is being drawn is finished, and no other is
 * started: a snapshot then has none, and shows its effects in full or not at
 * all. What stopped halfway goes on when the VM does.
 */
static void sgx_vm_state(void *opaque, bool running, RunState state)
{
    Vp4rSgxState *s = opaque;

    if (running) {
        qemu_bh_schedule(s->ukernel);
    } else if (s->running >= 0) {
        sgx_finish(s);
    }
}

/* The scenes under way: their first kicks are answered, the last is to come. */
static int sgx_pre_save(void *opaque)
{
    Vp4rSgxState *s = opaque;
    size_t size = 0;

    s->scenes = s->gpu ? sgx_worker_save(vp4r_sgx_gpu_worker(s->gpu),
                                          &size) : NULL;
    s->scenes_size = size;
    if (s->gpu && !s->scenes) {
        error_report("sgx: the scenes under way cannot be saved");
        return -EIO;
    }
    return 0;
}

static int sgx_drop_scenes(void *opaque)
{
    Vp4rSgxState *s = opaque;

    free(s->scenes);
    s->scenes = NULL;
    s->scenes_size = 0;
    return 0;
}

static int sgx_post_load(void *opaque, int version_id)
{
    Vp4rSgxState *s = opaque;

    if (s->scenes_size && sgx_gpu(s)) {
        if (!sgx_worker_load(vp4r_sgx_gpu_worker(s->gpu), s->scenes,
                             s->scenes_size)) {
            warn_report("sgx: the scenes under way in the snapshot are lost");
        }
    } else if (s->gpu) {
        sgx_worker_reset(vp4r_sgx_gpu_worker(s->gpu));
    }
    return sgx_drop_scenes(s);
}

static const VMStateDescription sgx_vmstate = {
    .name = TYPE_VP4R_SGX,
    .version_id = 4,
    .minimum_version_id = 4,
    .pre_save = sgx_pre_save,
    .post_save = sgx_drop_scenes,
    .post_load = sgx_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Vp4rSgxState, SGX_SIZE / 4),
        VMSTATE_UINT32(pd, Vp4rSgxState),
        VMSTATE_UINT32(host_ctl, Vp4rSgxState),
        VMSTATE_UINT32(ccb, Vp4rSgxState),
        VMSTATE_UINT32(ccb_ctl, Vp4rSgxState),
        VMSTATE_UINT32(edm_tasks, Vp4rSgxState),
        VMSTATE_UINT32(captures, Vp4rSgxState),
        VMSTATE_UINT32_ARRAY(kicked, Vp4rSgxState, MAX_KICKED),
        VMSTATE_UINT32_ARRAY(kick_kind, Vp4rSgxState, MAX_KICKED),
        VMSTATE_UINT32_ARRAY(kicks, Vp4rSgxState, MAX_KICKED),
        VMSTATE_UINT32(next_slot, Vp4rSgxState),
        VMSTATE_UINT32(scenes_size, Vp4rSgxState),
        VMSTATE_VBUFFER_ALLOC_UINT32(scenes, Vp4rSgxState, 4, NULL,
                                     scenes_size),
        VMSTATE_END_OF_LIST()
    }
};

static void sgx_reset(DeviceState *dev)
{
    Vp4rSgxState *s = VP4R_SGX(dev);

    if (s->gpu) {
        /* what is being drawn has a second to end */
        sgx_worker_reset(vp4r_sgx_gpu_worker(s->gpu));
    }
    s->running = -1;
    memset(s->regs, 0, sizeof(s->regs));
    s->pd = s->ccb = 0;
    memset(s->kicks, 0, sizeof(s->kicks));
    qemu_set_irq(s->irq, 0);
}

static void sgx_realize(DeviceState *dev, Error **errp)
{
    Vp4rSgxState *s = VP4R_SGX(dev);

    s->running = -1;
    s->ukernel = qemu_bh_new(sgx_ukernel, s);
    qemu_add_vm_change_state_handler(sgx_vm_state, s);
}

static void sgx_init(Object *obj)
{
    Vp4rSgxState *s = VP4R_SGX(obj);

    memory_region_init_io(&s->iomem, obj, &sgx_ops, s, TYPE_VP4R_SGX,
                          SGX_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property sgx_properties[] = {
    DEFINE_PROP_BOOL("power-management", Vp4rSgxState, power_management, false),
};

static void sgx_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sgx_realize;
    device_class_set_legacy_reset(dc, sgx_reset);
    dc->vmsd = &sgx_vmstate;
    device_class_set_props(dc, sgx_properties);
}

static const TypeInfo sgx_type = {
    .name = TYPE_VP4R_SGX,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Vp4rSgxState),
    .instance_init = sgx_init,
    .class_init = sgx_class_init,
};

static void sgx_register_types(void)
{
    type_register_static(&sgx_type);
}

type_init(sgx_register_types)
