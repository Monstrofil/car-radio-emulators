/*
 * TI DRA74x image processing unit (IPU2): two Cortex-M4 cores, their shared
 * memory and the two stages of address translation. The program is the
 * firmware's; nothing here knows what it does.
 *
 * Every address below 0xe0000000 that a core uses goes through the attribute
 * MMU of the shared cache (AMMU: a table of regions) and then, unless it is one
 * of the subsystem's own, through the L2 MMU, whose page table the host CPU
 * writes. Both are one IOMMU region here, so QEMU's TLB does the fast path.
 *
 * Sources: the public AM572x manual for the register map, Linux' omap-iommu
 * for the L2 MMU, and the accesses of the firmware's own program. That an
 * address without an AMMU page stays as it is follows from that program: it runs
 * that way until it has set up the table. Not known, and guessed: that the AMMU
 * starts with its second small page showing the registers at 0x40000000; and that
 * an access that the L2 MMU cannot translate ends in a bus fault as well as in
 * the interrupt (the hardware may hold the core until the host has repaired the
 * table).
 * Not modelled: the cache itself, access policies, IPU_WUGEN's wake-up masks.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "exec/address-spaces.h"
#include "hw/arm/armv7m.h"
#include "hw/cpu/cluster.h"
#include "hw/irq.h"
#include "hw/qdev-clock.h"
#include "hw/qdev-properties.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "target/arm/arm-powerctl.h"
#include "dra7_ipu.h"

/* Offsets in the subsystem */
#define L2RAM_OFFSET  0x20000
#define L2RAM_SIZE    (64 * KiB)
#define LOCAL_OFFSET  0x80000           /* cache, AMMU, WUGEN */
#define LOCAL_SIZE    0x2000
#define MMU_OFFSET    0x82000
#define IPU_SIZE      0x100000

/* The cores run at half of the 425.6 MHz clock */
#define CORE_HZ       212800000

/* Cache and its MMU, from LOCAL_OFFSET */
#define R_CACHE_MAINT 0x010
#define CACHE_MAINT_BUSY 0x1f
#define R_CTM_CONTROL 0x400
#define R_CTM_COUNTER 0x580             /* 8 of them, chained in pairs */
#define R_AMMU        0x800
#define R_AMMU_MAINT  0xca8
#define R_INTERRUPT   0x1000            /* bit 0: core 0, bit 16: core 1 */
#define INTERCORE_IRQ 3                 /* exception 19 */

/* L2 MMU */
#define R_MMU_REVISION   0x00
#define R_MMU_SYSCONFIG  0x10
#define R_MMU_SYSSTATUS  0x14
#define R_MMU_IRQSTATUS  0x18
#define R_MMU_IRQENABLE  0x1c
#define R_MMU_CNTL       0x44
#define R_MMU_FAULT_AD   0x48
#define R_MMU_TTB        0x4c
#define R_MMU_LOCK       0x50
#define R_MMU_LD_TLB     0x54
#define R_MMU_CAM        0x58
#define R_MMU_RAM        0x5c
#define R_MMU_GFLUSH     0x60
#define R_MMU_FLUSH_ENTRY 0x64
#define R_MMU_READ_CAM   0x68
#define R_MMU_READ_RAM   0x6c
#define R_MMU_GP_REG     0x88
#define MMU_REGS         (0x100 / 4)
#define CNTL_MMU         2
#define CNTL_WALK        4
#define CAM_VALID        4
#define CAM_PRESERVED    8
#define FAULT_TLB_MISS   1
#define FAULT_TRANSLATION 2
#define FAULT_WALK       8
#define TLB_ENTRIES      32

#define TYPE_DRA7_IPU_MMU "dra7.ipu-mmu"

OBJECT_DECLARE_SIMPLE_TYPE(Dra7IpuState, DRA7_IPU)

typedef struct Dra7IpuCore {
    ARMv7MState armv7m;
    MemoryRegion memory, translated;    /* what armv7m sees below its PPB */
    MemoryRegion id, pid;
    uint32_t number, pid_value;
    qemu_irq intercore;
    Dra7IpuState *ipu;
} Dra7IpuCore;

struct Dra7IpuState {
    SysBusDevice parent_obj;
    MemoryRegion subsystem, l2ram, local, mmu;
    IOMMUMemoryRegion view;
    CPUClusterState cluster;
    Dra7IpuCore core[DRA7_IPU_CORES];
    Clock *clock;
    qemu_irq mmu_irq;

    uint32_t local_regs[LOCAL_SIZE / 4], mmu_regs[MMU_REGS];
    uint32_t cam[TLB_ENTRIES], ram[TLB_ENTRIES];
    int64_t counters_since;
    bool held[DRA7_IPU_RESETS];
    bool line[DRA7_IPU_IRQS];           /* interrupt inputs, as they are now */
};

/* A core has translated nothing before it starts: its reset empties the TLB */
static void ipu_flush(Dra7IpuState *s)
{
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = {
            .target_as = &address_space_memory,
            .addr_mask = 0xffffffff,
            .perm = IOMMU_NONE,
        },
    };

    if (!s->held[0] || !s->held[1]) {
        memory_region_notify_iommu(&s->view, 0, event);
    }
}

/*
 * The AMMU has 4 large, 2 medium and 10 small pages: arrays of the virtual
 * address, the physical one and the policy, of which only bit 0 (enabled) and
 * bit 1 (size) matter here. The smallest page wins. Bit 0 of the physical
 * address: do not translate. (The firmware's program writes 0xffffffff there
 * for the page that it runs in.)
 */
static uint32_t ammu_translate(Dra7IpuState *s, uint32_t va)
{
    static const struct {
        int pages, address, physical, policy;
        uint32_t size[2];
    } kinds[] = {
        { 10, 0x120, 0x1a0, 0x220, { 4 * KiB, 16 * KiB } },
        { 2, 0x060, 0x0a0, 0x0e0, { 128 * KiB, 256 * KiB } },
        { 4, 0x000, 0x020, 0x040, { 32 * MiB, 512 * MiB } },
    };

    for (int k = 0; k < ARRAY_SIZE(kinds); k++) {
        for (int i = 0; i < kinds[k].pages; i++) {
            const uint32_t *regs = &s->local_regs[R_AMMU / 4 + i];
            uint32_t policy = regs[kinds[k].policy / 4];
            uint32_t mask = kinds[k].size[(policy >> 1) & 1] - 1;

            if ((policy & 1) &&
                !((regs[kinds[k].address / 4] ^ va) & ~mask)) {
                uint32_t physical = regs[kinds[k].physical / 4];

                return physical & 1 ? va : (physical & ~mask) | (va & mask);
            }
        }
    }
    return va;
}

static void mmu_update_irq(Dra7IpuState *s)
{
    qemu_set_irq(s->mmu_irq, (s->mmu_regs[R_MMU_IRQSTATUS / 4] &
                              s->mmu_regs[R_MMU_IRQENABLE / 4]) != 0);
}

/* Called from a core's TLB miss, without the big lock */
static void mmu_fault(Dra7IpuState *s, uint32_t va, uint32_t cause)
{
    BQL_LOCK_GUARD();
    if (!s->mmu_regs[R_MMU_IRQSTATUS / 4]) {
        qemu_log_mask(LOG_GUEST_ERROR, "dra7.ipu: MMU fault 0x%x at 0x%08x\n",
                      cause, va);
        s->mmu_regs[R_MMU_FAULT_AD / 4] = va;
    }
    s->mmu_regs[R_MMU_IRQSTATUS / 4] |= cause;
    mmu_update_irq(s);
}

static uint32_t cam_mask(uint32_t cam)
{
    static const uint32_t size[] = { 1 * MiB, 64 * KiB, 4 * KiB, 16 * MiB };

    return size[cam & 3] - 1;
}

static bool mmu_read_entry(uint32_t address, uint32_t *entry)
{
    MemTxResult result;

    *entry = address_space_ldl_le(&address_space_memory, address,
                                  MEMTXATTRS_UNSPECIFIED, &result);
    return result == MEMTX_OK;
}

static bool mmu_translate(Dra7IpuState *s, uint32_t va, uint32_t *pa)
{
    uint32_t control = s->mmu_regs[R_MMU_CNTL / 4], entry, mask;

    if (!(control & CNTL_MMU)) {
        *pa = va;
        return true;
    }
    for (int i = 0; i < TLB_ENTRIES; i++) {
        mask = cam_mask(s->cam[i]);
        if ((s->cam[i] & CAM_VALID) && !((s->cam[i] ^ va) & ~mask)) {
            *pa = (s->ram[i] & ~mask) | (va & mask);
            return true;
        }
    }
    if (!(control & CNTL_WALK)) {
        mmu_fault(s, va, FAULT_TLB_MISS);
        return false;
    }
    if (!mmu_read_entry((s->mmu_regs[R_MMU_TTB / 4] & ~0x3fff) +
                        (va >> 20) * 4, &entry)) {
        mmu_fault(s, va, FAULT_WALK);
        return false;
    }
    if ((entry & 3) == 2) {                     /* 1 MiB, or 16 MiB */
        mask = (entry & (1 << 18) ? 16 * MiB : 1 * MiB) - 1;
    } else if ((entry & 3) == 1) {
        if (!mmu_read_entry((entry & ~0x3ff) + ((va >> 12) & 0xff) * 4,
                            &entry)) {
            mmu_fault(s, va, FAULT_WALK);
            return false;
        }
        mask = entry & 2 ? 4 * KiB - 1 : entry & 1 ? 64 * KiB - 1 : 0;
    } else {
        mask = 0;
    }
    if (!mask) {
        mmu_fault(s, va, FAULT_TRANSLATION);
        return false;
    }
    *pa = (entry & ~mask) | (va & mask);
    return true;
}

static IOMMUTLBEntry ipu_translate(IOMMUMemoryRegion *view, hwaddr address,
                                   IOMMUAccessFlags flag, int index)
{
    Dra7IpuState *s = container_of(view, Dra7IpuState, view);
    uint32_t va = address & ~0xfff, pa = ammu_translate(s, va);
    bool valid = true;

    if (pa < DRA7_IPU2_BASE || pa >= DRA7_IPU2_BASE + IPU_SIZE) {
        valid = mmu_translate(s, pa, &pa);
    }
    return (IOMMUTLBEntry) {
        .target_as = &address_space_memory,
        .iova = va,
        .translated_addr = pa,
        .addr_mask = 0xfff,
        .perm = valid ? IOMMU_RW : IOMMU_NONE,
    };
}

static int ipu_attrs_to_index(IOMMUMemoryRegion *view, MemTxAttrs attrs)
{
    return 0;
}

static uint64_t local_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7IpuState *s = opaque;

    if (offset >= R_CTM_COUNTER && offset < R_CTM_COUNTER + 8 * 4) {
        uint64_t cycles = 0;

        if (s->local_regs[R_CTM_CONTROL / 4] & 1) {
            cycles = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                              s->counters_since, CORE_HZ,
                              NANOSECONDS_PER_SECOND);
        }
        return (offset & 4 ? cycles >> 32 : (uint32_t)cycles) >>
               (offset & 3) * 8;
    }
    return s->local_regs[offset / 4] >> (offset & 3) * 8;
}

static void local_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Dra7IpuState *s = opaque;
    uint32_t old = s->local_regs[offset / 4];

    /* The cores write the interrupt register by halfwords, one for each core */
    value = deposit32(old, (offset & 3) * 8, size * 8, value);
    offset &= ~3;
    switch (offset) {
    case R_CACHE_MAINT:                         /* done at once */
        value &= ~CACHE_MAINT_BUSY;
        break;
    case R_AMMU_MAINT:
        value = 0;
        ipu_flush(s);
        break;
    case R_CTM_CONTROL:
        if (value & ~old & 1) {
            s->counters_since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
        break;
    }
    s->local_regs[offset / 4] = value;
    if (offset >= R_AMMU && offset < R_AMMU_MAINT && value != old) {
        ipu_flush(s);
    } else if (offset == R_INTERRUPT) {
        for (int i = 0; i < DRA7_IPU_CORES; i++) {
            qemu_set_irq(s->core[i].intercore, (value >> (i * 16)) & 1);
        }
    }
}

static const MemoryRegionOps local_ops = {
    .read = local_read,
    .write = local_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void mmu_clear(Dra7IpuState *s)
{
    memset(s->mmu_regs, 0, sizeof(s->mmu_regs));
    memset(s->cam, 0, sizeof(s->cam));
    memset(s->ram, 0, sizeof(s->ram));
    s->mmu_regs[R_MMU_SYSSTATUS / 4] = 1;       /* reset done */
    mmu_update_irq(s);
    ipu_flush(s);
}

/* The entry that LOCK points to */
static int mmu_victim(Dra7IpuState *s)
{
    return (s->mmu_regs[R_MMU_LOCK / 4] >> 4) & (TLB_ENTRIES - 1);
}

static uint64_t mmu_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7IpuState *s = opaque;

    switch (offset) {
    case R_MMU_REVISION:
        return 0x21;
    case R_MMU_READ_CAM:
        return s->cam[mmu_victim(s)];
    case R_MMU_READ_RAM:
        return s->ram[mmu_victim(s)];
    }
    return s->mmu_regs[offset / 4];
}

static void mmu_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Dra7IpuState *s = opaque;
    int victim = mmu_victim(s);

    switch (offset) {
    case R_MMU_SYSCONFIG:
        if (value & 2) {
            mmu_clear(s);
        }
        s->mmu_regs[offset / 4] = value & ~2;
        break;
    case R_MMU_IRQSTATUS:
        s->mmu_regs[offset / 4] &= ~value;
        mmu_update_irq(s);
        break;
    case R_MMU_IRQENABLE:
        s->mmu_regs[offset / 4] = value;
        mmu_update_irq(s);
        break;
    case R_MMU_CNTL:
    case R_MMU_TTB:
        if (s->mmu_regs[offset / 4] != value) {
            s->mmu_regs[offset / 4] = value;
            ipu_flush(s);
        }
        break;
    case R_MMU_LD_TLB:
        if (value & 1) {
            s->cam[victim] = s->mmu_regs[R_MMU_CAM / 4];
            s->ram[victim] = s->mmu_regs[R_MMU_RAM / 4];
            ipu_flush(s);
        }
        break;
    case R_MMU_GFLUSH:
    case R_MMU_FLUSH_ENTRY:
        for (int i = 0; (value & 1) && i < TLB_ENTRIES; i++) {
            if (offset == R_MMU_GFLUSH ? !(s->cam[i] & CAM_PRESERVED) :
                !((s->cam[i] ^ s->mmu_regs[R_MMU_CAM / 4]) &
                  ~cam_mask(s->cam[i]))) {
                s->cam[i] &= ~CAM_VALID;
            }
        }
        if (value & 1) {
            ipu_flush(s);
        }
        break;
    case R_MMU_LOCK:
    case R_MMU_CAM:
    case R_MMU_RAM:
    case R_MMU_GP_REG:
        s->mmu_regs[offset / 4] = value;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "dra7.ipu: MMU write 0x%" HWADDR_PRIx
                      " <- 0x%" PRIx64 "\n", offset, value);
    }
}

static const MemoryRegionOps mmu_ops = {
    .read = mmu_read,
    .write = mmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static uint64_t id_read(void *opaque, hwaddr offset, unsigned size)
{
    return ((Dra7IpuCore *)opaque)->number;
}

static void id_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
}

static uint64_t pid_read(void *opaque, hwaddr offset, unsigned size)
{
    return ((Dra7IpuCore *)opaque)->pid_value;
}

static void pid_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    ((Dra7IpuCore *)opaque)->pid_value = value;
}

static const MemoryRegionOps id_ops = {
    .read = id_read,
    .write = id_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
}, pid_ops = {
    .read = pid_read,
    .write = pid_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* What the reset of everything but the cores does */
static void subsystem_clear(Dra7IpuState *s)
{
    uint32_t *ammu = &s->local_regs[R_AMMU / 4];

    memset(s->local_regs, 0, sizeof(s->local_regs));
    ammu[0x124 / 4] = 0x40000000;
    ammu[0x1a4 / 4] = DRA7_IPU2_BASE + LOCAL_OFFSET;
    ammu[0x224 / 4] = 3;                        /* 16 KiB */
    for (int i = 0; i < DRA7_IPU_CORES; i++) {
        qemu_set_irq(s->core[i].intercore, 0);
    }
    mmu_clear(s);
}

static bool core_released(Dra7IpuCore *core)
{
    return !core->ipu->held[core->number] && !core->ipu->held[2];
}

/*
 * These run in the core's own thread, in the order in which they were asked for:
 * so a core whose reset is on and off again at once still starts.
 */
static void core_stop_work(CPUState *cs, run_on_cpu_data data)
{
    Dra7IpuCore *core = data.host_ptr;

    core->armv7m.cpu->power_state = PSCI_OFF;
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
}

static void core_start_work(CPUState *cs, run_on_cpu_data data)
{
    Dra7IpuCore *core = data.host_ptr;

    if (core_released(core)) {          /* no machine reset in between */
        /*
         * What came while the reset was held is not remembered, but a line that
         * is active now counts.
         */
        device_cold_reset(DEVICE(&core->armv7m.nvic));
        device_cold_reset(DEVICE(&core->armv7m.systick[M_REG_NS]));
        cpu_reset(cs);
        for (int i = 16; i < DRA7_IPU_IRQS; i++) {
            if (core->ipu->line[i]) {
                qemu_set_irq(qdev_get_gpio_in(DEVICE(&core->armv7m), i - 16), 1);
            }
        }
        if (core->ipu->local_regs[R_INTERRUPT / 4] >> (core->number * 16) & 1) {
            qemu_set_irq(core->intercore, 1);
        }
        cs->halted = 0;
        core->armv7m.cpu->power_state = PSCI_ON;
    }
}

static void core_stop(Dra7IpuCore *core)
{
    async_run_on_cpu(CPU(core->armv7m.cpu), core_stop_work,
                     RUN_ON_CPU_HOST_PTR(core));
}

static void core_start(Dra7IpuCore *core)
{
    async_run_on_cpu(CPU(core->armv7m.cpu), core_start_work,
                     RUN_ON_CPU_HOST_PTR(core));
}

/*
 * SYSRESETREQ of a core. How far it reaches in the chip is not known; here that
 * core begins again, and not, as QEMU would have it, the whole machine.
 */
static void core_system_reset(void *opaque, int n, int level)
{
    Dra7IpuCore *core = opaque;

    if (level && core_released(core)) {
        qemu_log_mask(LOG_UNIMP, "dra7.ipu: core %u resets itself\n",
                      core->number);
        core_stop(core);
        core_start(core);
    }
}

static void ipu_set_reset(void *opaque, int n, int level)
{
    Dra7IpuState *s = opaque;
    bool ran[DRA7_IPU_CORES], held = level;

    if (s->held[n] == held) {
        return;
    }
    for (int i = 0; i < DRA7_IPU_CORES; i++) {
        ran[i] = core_released(&s->core[i]);
    }
    s->held[n] = held;
    if (n == 2 && held) {
        subsystem_clear(s);
    }
    for (int i = 0; i < DRA7_IPU_CORES; i++) {
        bool runs = core_released(&s->core[i]);

        if (runs && !ran[i]) {
            qemu_log_mask(LOG_UNIMP, "dra7.ipu: core %d starts\n", i);
            core_start(&s->core[i]);
        } else if (ran[i] && !runs) {
            qemu_log_mask(LOG_UNIMP, "dra7.ipu: core %d stops\n", i);
            core_stop(&s->core[i]);
        }
    }
}

/* Both cores have an interrupt controller of their own on the same lines */
static void ipu_set_irq(void *opaque, int exception, int level)
{
    Dra7IpuState *s = opaque;

    s->line[exception] = level;
    for (int i = 0; i < DRA7_IPU_CORES && exception >= 16; i++) {
        qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->core[i].armv7m),
                                      exception - 16), level);
    }
}

static int ipu_post_load(void *opaque, int version_id)
{
    ipu_flush(opaque);
    return 0;
}

static const VMStateDescription ipu_vmstate = {
    .name = TYPE_DRA7_IPU,
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = ipu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(local_regs, Dra7IpuState, LOCAL_SIZE / 4),
        VMSTATE_UINT32_ARRAY(mmu_regs, Dra7IpuState, MMU_REGS),
        VMSTATE_UINT32_ARRAY(cam, Dra7IpuState, TLB_ENTRIES),
        VMSTATE_UINT32_ARRAY(ram, Dra7IpuState, TLB_ENTRIES),
        VMSTATE_INT64(counters_since, Dra7IpuState),
        VMSTATE_BOOL_ARRAY(held, Dra7IpuState, DRA7_IPU_RESETS),
        VMSTATE_BOOL_ARRAY(line, Dra7IpuState, DRA7_IPU_IRQS),
        VMSTATE_UINT32(core[0].pid_value, Dra7IpuState),
        VMSTATE_UINT32(core[1].pid_value, Dra7IpuState),
        VMSTATE_CLOCK(clock, Dra7IpuState),
        VMSTATE_END_OF_LIST()
    }
};

static void ipu_reset(DeviceState *dev)
{
    Dra7IpuState *s = DRA7_IPU(dev);

    for (int i = 0; i < DRA7_IPU_RESETS; i++) {
        s->held[i] = true;
    }
    for (int i = 0; i < DRA7_IPU_CORES; i++) {
        s->core[i].pid_value = 0;
        cpu_reset(CPU(s->core[i].armv7m.cpu));  /* and switches it off */
    }
    subsystem_clear(s);
}

static void core_realize(Dra7IpuState *s, int number)
{
    Dra7IpuCore *core = &s->core[number];
    DeviceState *armv7m = DEVICE(&core->armv7m);

    core->number = number;
    core->ipu = s;
    memory_region_init(&core->memory, OBJECT(s), "dra7.ipu-core", 4 * GiB);
    memory_region_init_alias(&core->translated, OBJECT(s), "dra7.ipu-view",
                             MEMORY_REGION(&s->view), 0,
                             memory_region_size(MEMORY_REGION(&s->view)));
    memory_region_add_subregion(&core->memory, 0, &core->translated);

    qdev_prop_set_string(armv7m, "cpu-type", ARM_CPU_TYPE_NAME("cortex-m4"));
    qdev_prop_set_uint32(armv7m, "num-irq", DRA7_IPU_IRQS - 16);
    qdev_prop_set_uint8(armv7m, "num-prio-bits", 4);
    qdev_prop_set_bit(armv7m, "start-powered-off", true);
    qdev_prop_set_bit(armv7m, "vfp", false);
    qdev_connect_clock_in(armv7m, "cpuclk", s->clock);
    object_property_set_link(OBJECT(armv7m), "memory", OBJECT(&core->memory),
                             &error_abort);
    sysbus_realize(SYS_BUS_DEVICE(armv7m), &error_fatal);
    core->intercore = qdev_get_gpio_in(armv7m, INTERCORE_IRQ);
    qdev_connect_gpio_out_named(armv7m, "SYSRESETREQ", 0,
                                qemu_allocate_irq(core_system_reset, core, 0));

    /* In the private peripheral space: which core is this, and a free word */
    memory_region_init_io(&core->id, OBJECT(s), &id_ops, core,
                          "dra7.ipu-core-id", 4);
    memory_region_add_subregion_overlap(&core->armv7m.container, 0xe00fffe0,
                                        &core->id, 1);
    memory_region_init_io(&core->pid, OBJECT(s), &pid_ops, core,
                          "dra7.ipu-core-pid", 4);
    memory_region_add_subregion_overlap(&core->armv7m.container, 0xe00fe000,
                                        &core->pid, 1);
}

static void ipu_realize(DeviceState *dev, Error **errp)
{
    Dra7IpuState *s = DRA7_IPU(dev);

    memory_region_init_ram(&s->l2ram, OBJECT(dev), "dra7.ipu-l2ram", L2RAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(&s->subsystem, L2RAM_OFFSET, &s->l2ram);
    clock_set_hz(s->clock, CORE_HZ);
    for (int i = 0; i < DRA7_IPU_CORES; i++) {
        core_realize(s, i);
    }
    /* The host's translated code must not be taken for the cores' */
    qdev_prop_set_uint32(DEVICE(&s->cluster), "cluster-id", 1);
    qdev_realize(DEVICE(&s->cluster), NULL, &error_fatal);
}

static void ipu_init(Object *obj)
{
    Dra7IpuState *s = DRA7_IPU(obj);

    memory_region_init(&s->subsystem, obj, TYPE_DRA7_IPU, IPU_SIZE);
    memory_region_init_io(&s->local, obj, &local_ops, s, "dra7.ipu-local",
                          LOCAL_SIZE);
    memory_region_add_subregion(&s->subsystem, LOCAL_OFFSET, &s->local);
    memory_region_init_io(&s->mmu, obj, &mmu_ops, s, "dra7.ipu-l2mmu",
                          MMU_REGS * 4);
    memory_region_add_subregion(&s->subsystem, MMU_OFFSET, &s->mmu);
    memory_region_init_iommu(&s->view, sizeof(s->view), TYPE_DRA7_IPU_MMU, obj,
                             "dra7.ipu-view", 0xe0000000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->subsystem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->mmu_irq);
    s->clock = clock_new(obj, "core-clock");

    object_initialize_child(obj, "cluster", &s->cluster, TYPE_CPU_CLUSTER);
    for (int i = 0; i < DRA7_IPU_CORES; i++) {
        g_autofree char *name = g_strdup_printf("core%d", i);

        object_initialize_child(OBJECT(&s->cluster), name, &s->core[i].armv7m,
                                TYPE_ARMV7M);
    }
    qdev_init_gpio_in_named(DEVICE(obj), ipu_set_reset, DRA7_IPU_RESET,
                            DRA7_IPU_RESETS);
    qdev_init_gpio_in_named(DEVICE(obj), ipu_set_irq, DRA7_IPU_IRQ,
                            DRA7_IPU_IRQS);
}

static void ipu_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), ipu_reset);
    DEVICE_CLASS(klass)->realize = ipu_realize;
    DEVICE_CLASS(klass)->vmsd = &ipu_vmstate;
    DEVICE_CLASS(klass)->user_creatable = false;
}

static void ipu_mmu_class_init(ObjectClass *klass, void *data)
{
    IOMMU_MEMORY_REGION_CLASS(klass)->translate = ipu_translate;
    IOMMU_MEMORY_REGION_CLASS(klass)->attrs_to_index = ipu_attrs_to_index;
}

static const TypeInfo ipu_types[] = {
    {
        .name = TYPE_DRA7_IPU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7IpuState),
        .instance_init = ipu_init,
        .class_init = ipu_class_init,
    }, {
        .name = TYPE_DRA7_IPU_MMU,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = ipu_mmu_class_init,
    },
};

DEFINE_TYPES(ipu_types)
