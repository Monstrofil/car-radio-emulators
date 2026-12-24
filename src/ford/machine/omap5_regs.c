/*
 * OMAP5432 register file: every L3/L4 register without a model of its own,
 * with the behaviour of the PRCM (clocks, PLLs, power domains, voltage
 * controller) on top.
 *
 * A register without a rule returns what was last written, or 0. The first
 * access to each such register is logged (-d unimp), so that nothing the
 * firmware depends on stays hidden.
 *
 * Register addresses: Linux arch/arm/mach-omap2 cm1_54xx.h, cm2_54xx.h and
 * prm54xx.h (OMAP5 ES2.0).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "migration/vmstate.h"
#include "cpu.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(Omap5RegsState, OMAP5_REGS)

/*
 * How many different words are kept, and how many accesses are logged. The
 * firmware uses about 500 in all; more is a guest that runs wild.
 */
#define REGS_MAX              0x10000

struct Omap5RegsState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    GHashTable *values;   /* word address -> value */
    GHashTable *presets;
    GHashTable *seen;     /* word address | is_write -> logged */
    uint32_t rstst;       /* PRM_RSTST before the reset that is under way */
    DeviceState *pmic;
    void (*reboot)(uint32_t cause);
    /* "values" flattened, only while saving or loading a VM snapshot */
    uint32_t count, *addresses, *words;
};

/* CM_CLKMODE_DPLL_x; CM_IDLEST_DPLL_x is the next word. */
static const uint32_t dpll[] = {
    0x4a004120, 0x4a004160, 0x4a0041a0, 0x4a0041e0, /* CORE, MPU, IVA, ABE */
    0x4a008140, 0x4a008180, 0x4a0081c0, 0x4a008200, /* PER, USB, UNIPRO2, 1 */
};
#define DPLL_EN_LOCK          7
#define DPLL_IDLEST_LOCKED    0x001
#define DPLL_IDLEST_BYPASS    0x100

/* CM_x_CLKSTCTRL: bits 31:8 report which clocks of the domain are running. */
static const uint32_t clkstctrl[] = {
    0x4a004300, 0x4a004400, 0x4a004500,             /* MPU, DSP, ABE */
    0x4a008600, 0x4a008700, 0x4a008800, 0x4a008900, /* COREAON, L3MAIN1/2, IPU */
    0x4a008a00, 0x4a008b00, 0x4a008c00, 0x4a008d00, /* DMA, EMIF, C2C, L4CFG */
    0x4a008e00, 0x4a008f00, 0x4a009000, 0x4a009180, /* L3INSTR, MIPIEXT, L4PER/SEC */
    0x4a009200, 0x4a009300, 0x4a009400, 0x4a009500, /* IVA, CAM, DSS, GPU */
    0x4a009600, 0x4a009700, 0x4ae07900, 0x4ae07b00, /* L3INIT, CUSTEFUSE, WKUPAON, EMU */
};
#define CLKTRCTRL_SW_SLEEP    1
/*
 * The GPU domain has three clocks (L3, core, hyd); pvrsrv.so waits until the
 * register reads exactly 0x702. For the other domains all bits are set: the
 * firmware only tests single ones there.
 */
#define CM_GPU_CLKSTCTRL      0x4a009500
#define GPU_CLOCKS_ACTIVE     0x00000700

/* PM_x_PWRSTCTRL; PM_x_PWRSTST is the next word. */
static const uint32_t pwrstctrl[] = {
    0x4ae06300, 0x4ae06400, 0x4ae06500, 0x4ae06700, /* MPU, DSP, ABE, CORE */
    0x4ae07200, 0x4ae07300, 0x4ae07400, 0x4ae07500, /* IVA, CAM, DSS, GPU */
    0x4ae07600, 0x4ae07700, 0x4ae07a00,             /* L3INIT, CUSTEFUSE, EMU */
};

/*
 * Reset lines of the DSP, IPU and IVA: RM_x_RSTCTRL, all asserted after reset.
 * RM_x_RSTST is the next word: a bit is set when its line is released, and
 * cleared by writing 1. The processors themselves are not there.
 */
static const struct {
    uint32_t addr, lines;
} rstctrl[] = {
    { 0x4ae06410, 0x3 }, { 0x4ae06910, 0x7 }, { 0x4ae07210, 0x7 },
};

/*
 * The two DSI PLLs, which make the pixel clocks: DSI_CLK_CTRL reports the
 * commanded PLL power state, and DSI_PLL_GO locks a powered PLL at once.
 */
static const uint32_t dss_pll[] = { 0x58004000, 0x58005000 };
#define DSI_CLK_CTRL          0x054         /* command 31:30, status 29:28 */
#define DSI_PLL_STATUS        0x304         /* bit 0 reset done, 1 lock */
#define DSI_PLL_GO            0x308

/*
 * Bandgap temperature sensors (MPU, GPU, CORE): software sets SOC, waits for
 * EOCZ and reads the code. 540..945 stand for -40..125 degrees Celsius (the
 * conversion table in the firmware's dvfsmgr-omap5). The machine is at 45.
 */
#define TEMP_SENSOR_MPU       0x4a00232c
#define TEMP_SENSOR_CORE      0x4a002334
#define TEMP_SOC              (1u << 12)
#define TEMP_EOCZ             (1u << 10)
#define TEMP_CODE_45C         746

#define COUNTER_32K_CR        0x4ae04030    /* "ti,omap-counter32k" */
#define PRM_IRQSTATUS_MPU_2   0x4ae06014    /* bit 7: ABB_MPU_DONE */
#define PRM_IRQSTATUS_MPU     0x4ae06010    /* bit 31: ABB_MM_DONE */
#define PRM_IRQSTATUS_IPU     0x4ae06020    /* the same events for the IPU */
#define PRM_RSTCTRL           0x4ae07c00
#define RST_GLOBAL_WARM_SW    (1u << 0)
#define RST_GLOBAL_COLD_SW    (1u << 1)
#define PRM_RSTST             0x4ae07c04
#define PRM_VC_VAL_BYPASS     0x4ae07ca0
#define VC_BYPASS_VALID       (1u << 24)
#define PRM_ABBLDO_MPU_CTRL   0x4ae07ce0
#define PRM_ABBLDO_MM_CTRL    0x4ae07ce8
#define ABB_OPP_CHANGE        (1u << 2)

/*
 * Status bits that hardware sets by itself and that software polls. They have
 * no function behind them here.
 */
static const struct {
    uint32_t addr, value;
    const char *why;
} ready[] = {
    { 0x4a080014, 0x1, "OCP2SCP1 SYSSTATUS: RESETDONE" },
    { 0x4a090014, 0x1, "OCP2SCP3 SYSSTATUS: RESETDONE" },
    { 0x4a064014, 0x5, "USB host UHH SYSSTATUS: OCP and EHCI RESETDONE" },
    { 0x4a062014, 0x1, "USB TLL SYSSTATUS: RESETDONE" },
    { 0x4a084c04, 0x2, "USB3 PHY PLL_STATUS: PLL_LOCK" },
    { 0x4a096804, 0x2, "SATA PHY PLL_STATUS: PLL_LOCK" },
    { 0x48098114, 0x1, "McSPI1 SYSSTATUS: RESETDONE" },
    { 0x4809a114, 0x1, "McSPI2 SYSSTATUS: RESETDONE" },
    { 0x480b8114, 0x1, "McSPI3 SYSSTATUS: RESETDONE" },
    { 0x480ba114, 0x1, "McSPI4 SYSSTATUS: RESETDONE" },
    { 0x4c000140, 0x3f, "EMIF1 PHY status: all delay lines locked" },
    { 0x4d000140, 0x3f, "EMIF2 PHY status: all delay lines locked" },
};

/* Bits that start something and clear themselves when it is done: at once. */
static const struct {
    uint32_t addr, bits;
} self_clearing[] = {
    /* SYSCONFIG: soft reset */
    { 0x4a0f4010, 0x1 },                            /* mailbox */
    { 0x48098110, 0x2 }, { 0x4809a110, 0x2 },       /* McSPI1, 2 */
    { 0x480b8110, 0x2 }, { 0x480ba110, 0x2 },       /* McSPI3, 4 */
    { 0x4a064010, 0x1 }, { 0x4a062010, 0x2 },       /* USB host UHH, TLL */
    { 0x4a080010, 0x2 }, { 0x4a090010, 0x2 },       /* OCP2SCP1, 3 */
    /* EMIF1, 2: clear the PHY's status; full read and write levelling */
    { 0x4c000094, 0x1 }, { 0x4d000094, 0x1 },
    { 0x4c0000dc, 0x80000000 }, { 0x4d0000dc, 0x80000000 },
};

static bool in_table(const uint32_t *table, size_t n, uint32_t addr)
{
    for (size_t i = 0; i < n; i++) {
        if (table[i] == addr) {
            return true;
        }
    }
    return false;
}

/* CM_x_y_CLKCTRL: the words of the CM instances that hold module clocks. */
static bool is_clkctrl(uint32_t addr)
{
    if (addr & 7) {
        return false;
    }
    for (int i = 0; i < ARRAY_SIZE(clkstctrl); i++) {
        /* CLKSTCTRL and the static and dynamic dependencies come first */
        if (addr - clkstctrl[i] < 0x20) {
            return false;
        }
    }
    return (addr >= 0x4a004300 && addr < 0x4a004e00) ||
           (addr >= 0x4a008600 && addr < 0x4a009e00) ||
           (addr >= 0x4ae07900 && addr < 0x4ae07a00);
}

static uint32_t regs_get(Omap5RegsState *s, uint32_t addr)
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

static void regs_set(Omap5RegsState *s, uint32_t addr, uint32_t value)
{
    if (g_hash_table_size(s->values) >= REGS_MAX &&
        !g_hash_table_contains(s->values, GUINT_TO_POINTER(addr))) {
        OMAP5_LIMIT("register 0x%08x is not stored, there are %d others", addr,
                    REGS_MAX);
        return;
    }
    g_hash_table_insert(s->values, GUINT_TO_POINTER(addr),
                        GUINT_TO_POINTER(value));
}

static void regs_log(Omap5RegsState *s, uint32_t addr, bool write,
                     uint32_t value)
{
    void *key = GUINT_TO_POINTER(addr | write);

    if (!qemu_loglevel_mask(LOG_UNIMP) || g_hash_table_contains(s->seen, key) ||
        g_hash_table_size(s->seen) >= REGS_MAX) {
        return;
    }
    g_hash_table_add(s->seen, key);
    qemu_log("omap5: %s 0x%08x %s 0x%08x (cpu%d pc 0x%08x)\n",
             write ? "write" : "read ", addr, write ? "<-" : "->", value,
             current_cpu ? current_cpu->cpu_index : -1,
             current_cpu ? (uint32_t)ARM_CPU(current_cpu)->env.regs[15] : 0);
}

static uint64_t regs_read(void *opaque, hwaddr offset, unsigned size)
{
    Omap5RegsState *s = opaque;
    uint32_t addr = OMAP5_REGS_BASE + (offset & ~3);
    uint32_t value = regs_get(s, addr);

    if (addr == COUNTER_32K_CR) {
        value = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 32768,
                         NANOSECONDS_PER_SECOND);
        return extract32(value, (offset & 3) * 8, size * 8);
    }
    if (in_table(dpll, ARRAY_SIZE(dpll), addr - 4)) {
        value = (regs_get(s, addr - 4) & 7) == DPLL_EN_LOCK ? DPLL_IDLEST_LOCKED
                                                            : DPLL_IDLEST_BYPASS;
    } else if (in_table(clkstctrl, ARRAY_SIZE(clkstctrl), addr)) {
        if ((value & 3) != CLKTRCTRL_SW_SLEEP) {
            value |= addr == CM_GPU_CLKSTCTRL ? GPU_CLOCKS_ACTIVE : 0xffffff00;
        }
    } else if (in_table(pwrstctrl, ARRAY_SIZE(pwrstctrl), addr - 4)) {
        uint32_t state = regs_get(s, addr - 4) & 3;

        /* power state reached; logic (bit 2) and memory banks follow it */
        value = state == 3 ? 0x3ff7 : state;
    }
    for (int i = 0; i < ARRAY_SIZE(dss_pll); i++) {
        uint32_t power = regs_get(s, dss_pll[i] + DSI_CLK_CTRL) >> 30;

        if (addr == dss_pll[i] + DSI_CLK_CTRL) {
            value = deposit32(value, 28, 2, power);
        } else if (addr == dss_pll[i] + DSI_PLL_STATUS) {
            value = power ? 1 | value : 0;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(ready); i++) {
        if (addr == ready[i].addr) {
            value |= ready[i].value;
        }
    }
    regs_log(s, addr, false, value);
    return extract32(value, (offset & 3) * 8, size * 8);
}

static void regs_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Omap5RegsState *s = opaque;
    uint32_t addr = OMAP5_REGS_BASE + (offset & ~3);
    uint32_t old = regs_get(s, addr);
    uint32_t word = deposit32(old, (offset & 3) * 8, size * 8, value);

    regs_log(s, addr, true, word);
    if (is_clkctrl(addr)) {
        /* IDLEST: functional (0) with a MODULEMODE, else disabled (3) */
        word &= ~0x00070000;
        if (!(word & 3)) {
            word |= 0x00030000;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(self_clearing); i++) {
        if (addr == self_clearing[i].addr) {
            word &= ~self_clearing[i].bits;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(rstctrl); i++) {
        uint32_t status = regs_get(s, rstctrl[i].addr + 4);

        if (addr == rstctrl[i].addr) {
            regs_set(s, addr + 4, status | (old & ~word & rstctrl[i].lines));
        } else if (addr == rstctrl[i].addr + 4) {
            word = status & ~word;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(dss_pll); i++) {
        if (addr == dss_pll[i] + DSI_PLL_GO && (word & 1)) {
            regs_set(s, dss_pll[i] + DSI_PLL_STATUS, 2);
            word &= ~1;
        } else if (addr == dss_pll[i] + DSI_CLK_CTRL && !(word >> 30)) {
            regs_set(s, dss_pll[i] + DSI_PLL_STATUS, 0);
        }
    }
    if (addr >= TEMP_SENSOR_MPU && addr <= TEMP_SENSOR_CORE) {
        word &= ~(TEMP_EOCZ | 0x3ff);
        if (word & TEMP_SOC) {
            word |= TEMP_EOCZ | TEMP_CODE_45C;
        } else {
            word |= old & 0x3ff;                /* the last result stays */
        }
    }
    switch (addr) {
    case PRM_RSTCTRL:
        if (word & (RST_GLOBAL_WARM_SW | RST_GLOBAL_COLD_SW)) {
            s->reboot(word & RST_GLOBAL_COLD_SW ? OMAP5_RESET_COLD
                                                : OMAP5_RESET_WARM_SW);
            return;
        }
        break;
    case PRM_RSTST:
    case PRM_IRQSTATUS_MPU:
    case PRM_IRQSTATUS_MPU_2:
    case PRM_IRQSTATUS_IPU:
        word = old & ~word;                     /* write 1 to clear */
        break;
    case PRM_ABBLDO_MPU_CTRL:
    case PRM_ABBLDO_MM_CTRL:
        if (word & ABB_OPP_CHANGE) {            /* bias LDO has settled */
            if (addr == PRM_ABBLDO_MPU_CTRL) {
                regs_set(s, PRM_IRQSTATUS_MPU_2,
                         regs_get(s, PRM_IRQSTATUS_MPU_2) | 1u << 7);
            } else {
                regs_set(s, PRM_IRQSTATUS_MPU,
                         regs_get(s, PRM_IRQSTATUS_MPU) | 1u << 31);
                regs_set(s, PRM_IRQSTATUS_IPU,
                         regs_get(s, PRM_IRQSTATUS_IPU) | 1u << 31);
            }
            word &= ~ABB_OPP_CHANGE;
        }
        break;
    case PRM_VC_VAL_BYPASS:
        if (word & VC_BYPASS_VALID) {           /* slave, register, data */
            if (s->pmic && extract32(word, 0, 7) == 0x12) {
                palmas_dvs_write(s->pmic, extract32(word, 8, 8),
                                 extract32(word, 16, 8));
            }
            word &= ~VC_BYPASS_VALID;
        }
        break;
    }
    regs_set(s, addr, word);
}

static const MemoryRegionOps regs_ops = {
    .read = regs_read,
    .write = regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

void omap5_regs_preset(DeviceState *dev, uint32_t addr, uint32_t value)
{
    g_hash_table_insert(OMAP5_REGS(dev)->presets, GUINT_TO_POINTER(addr),
                        GUINT_TO_POINTER(value));
}

void omap5_regs_add_reset(DeviceState *dev, uint32_t bits)
{
    Omap5RegsState *s = OMAP5_REGS(dev);

    s->rstst = bits & OMAP5_RESET_COLD ? OMAP5_RESET_COLD : s->rstst | bits;
    regs_set(s, PRM_RSTST, s->rstst);
}

void omap5_regs_set_reboot(DeviceState *dev, void (*reboot)(uint32_t cause))
{
    OMAP5_REGS(dev)->reboot = reboot;
}

void omap5_regs_set_pmic(DeviceState *dev, DeviceState *pmic)
{
    OMAP5_REGS(dev)->pmic = pmic;
}

static int regs_pre_save(void *opaque)
{
    Omap5RegsState *s = opaque;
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

static int regs_post_load(void *opaque, int version_id)
{
    Omap5RegsState *s = opaque;

    g_hash_table_remove_all(s->values);
    for (uint32_t i = 0; i < s->count; i++) {
        regs_set(s, s->addresses[i], s->words[i]);
    }
    return 0;
}

static const VMStateDescription regs_vmstate = {
    .name = TYPE_OMAP5_REGS,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = regs_pre_save,
    .post_load = regs_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(count, Omap5RegsState),
        VMSTATE_VARRAY_UINT32_ALLOC(addresses, Omap5RegsState, count, 0,
                                    vmstate_info_uint32, uint32_t),
        VMSTATE_VARRAY_UINT32_ALLOC(words, Omap5RegsState, count, 0,
                                    vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    }
};

static void regs_reset(DeviceState *dev)
{
    Omap5RegsState *s = OMAP5_REGS(dev);

    s->rstst = regs_get(s, PRM_RSTST);          /* outlives a warm reset */
    g_hash_table_remove_all(s->values);
}

static void regs_init(Object *obj)
{
    Omap5RegsState *s = OMAP5_REGS(obj);

    s->values = g_hash_table_new(NULL, NULL);
    s->presets = g_hash_table_new(NULL, NULL);
    s->seen = g_hash_table_new(NULL, NULL);
    for (int i = 0; i < ARRAY_SIZE(rstctrl); i++) {
        omap5_regs_preset(DEVICE(obj), rstctrl[i].addr, rstctrl[i].lines);
    }
    memory_region_init_io(&s->iomem, obj, &regs_ops, s, TYPE_OMAP5_REGS,
                          OMAP5_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static void regs_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), regs_reset);
    DEVICE_CLASS(klass)->vmsd = &regs_vmstate;
}

static const TypeInfo omap5_regs_types[] = {
    {
        .name = TYPE_OMAP5_REGS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5RegsState),
        .instance_init = regs_init,
        .class_init = regs_class_init,
    },
};

DEFINE_TYPES(omap5_regs_types)
