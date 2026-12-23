/*
 * Checks how a guest uses the RK3588 and explains its mistakes
 *
 * The device models work whatever the state of their clocks, resets and power
 * domains is. Real hardware is not that forgiving, and usually just hangs. This
 * code sits in front of the devices, makes accesses fail that would fail on
 * hardware, and reports in plain language what is wrong and how to fix it. It
 * explains exceptions that the guest's kernel causes as well.
 *
 * All problems are reported only once per device and cause.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "accel/tcg/cpu-loop.h"
#include "disas/disas.h"
#include "elf.h"
#include "exec/target_page.h"
#include "exec/translation-block.h"
#include "hw/arm/rk3588_guard.h"
#include "hw/misc/unimp.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/system.h"
#include "system/tcg.h"
#include "target/arm/cpu.h"
#include "target/arm/internals.h"
#include "target/arm/syndrome.h"
#include "tcg/insn-start-words.h"

#define CRU_BASE            0xfd7c0000
#define PMU_BASE            0xfd8d8000
#define IO_BASE             0xf0000000
#define IO_SIZE             0x10000000
/* Bus priorities, which have no effect in an emulator */
#define QOS_BASE            0xfdf30000
#define QOS_SIZE            0x60000

#define CRU_GLB_FIRST       0xc00
#define CRU_GLB_LAST        0xc4f
/* Offset of the first GPIO register without a write mask */
#define GPIO_FIRST_PLAIN    0x48
#define PMU1GRF_OS_REG      0x200

/* A bit in the CRU, set when the clock is off or the reset is asserted */
typedef struct GuardBit {
    const char *name;
    uint32_t offset;
    uint8_t bit;
    /* Needed for register accesses, not just for the device's function */
    bool bus;
} GuardBit;

typedef struct GuardInfo {
    const char *name;
    const char *kind;
    hwaddr addr;
    uint64_t size;
    const char *domain;
    GuardBit clocks[12];
    GuardBit resets[10];
} GuardInfo;

static const GuardInfo guard_infos[] = {
#include "rk3588_guard_table.c.inc"
};

/* Status bits which stay clear while certain resets of a PHY are asserted */
static const struct {
    hwaddr addr;
    uint32_t mask;
    const char *phy;
    const char *what;
    const char *resets[3];
} guard_locks[] = {
    { 0xfed88350, 0xc0, "USBDP_PHY0", "the LCPLL lock",
      { "SRST_USBDP_COMBO_PHY0_INIT", "SRST_USBDP_COMBO_PHY0_CMN" } },
    { 0xfed88354, 0x03, "USBDP_PHY0", "the ROPLL lock",
      { "SRST_USBDP_COMBO_PHY0_INIT", "SRST_USBDP_COMBO_PHY0_CMN" } },
    { 0xfed98350, 0xc0, "USBDP_PHY1", "the LCPLL lock",
      { "SRST_USBDP_COMBO_PHY1_INIT", "SRST_USBDP_COMBO_PHY1_CMN" } },
    { 0xfed98354, 0x03, "USBDP_PHY1", "the ROPLL lock",
      { "SRST_USBDP_COMBO_PHY1_INIT", "SRST_USBDP_COMBO_PHY1_CMN" } },
    { 0xfd5e0080, 0x0c, "HDPTXPHY0", "the PLL lock",
      { "SRST_HDPTX0_INIT", "SRST_HDPTX0_CMN" } },
    { 0xfd5e0080, 0x02, "HDPTXPHY0", "the ready state",
      { "SRST_HDPTX0_LANE" } },
    { 0xfd5e4080, 0x0c, "HDPTXPHY1", "the PLL lock",
      { "SRST_HDPTX1_INIT", "SRST_HDPTX1_CMN" } },
    { 0xfd5e4080, 0x02, "HDPTXPHY1", "the ready state",
      { "SRST_HDPTX1_LANE" } },
    { 0xfd5b8904, 0x01, "PCIE30PHY", "the ready state",
      { "SRST_PCIE30_PHY" } },
    { 0xfd5b8a04, 0x01, "PCIE30PHY", "the ready state",
      { "SRST_PCIE30_PHY" } },
};

/* This many reads of a status in vain are a sign of an endless loop */
#define LOCK_MAX_READS      100

/* PLLs which always have something important running from them */
static const char * const guard_important_plls[] = {
    "CPLL", "GPLL", "B0PLL", "B1PLL", "LPLL",
};

/* Causes, as bits of GuardDevice.reported behind those of clocks and resets */
enum {
    CAUSE_RESET = 12,
    CAUSE_POWER = CAUSE_RESET + 10,
    CAUSE_IDLE,
    CAUSE_MISSING,
    CAUSE_REFUSED,
    CAUSE_MASK,
};

/* A part of a device's address range, before the guard was put in front */
typedef struct GuardSection {
    MemoryRegion *mr;
    hwaddr offset;
    hwaddr start;
    uint64_t size;
} GuardSection;

typedef struct GuardDevice {
    const GuardInfo *info;
    MemoryRegion iomem;
    GArray *sections;
    uint32_t reported;
} GuardDevice;

typedef struct GuardSymbol {
    uint64_t addr;
    uint64_t size;
    char *name;
} GuardSymbol;

/* Where a part of the guest is before it turns on the MMU */
typedef struct GuardSegment {
    uint64_t paddr;
    uint64_t vaddr;
    uint64_t size;
} GuardSegment;

typedef struct GuardCrash {
    uint64_t pc;
    uint64_t esr;
    unsigned count;
} GuardCrash;

static struct {
    RK3588State *soc;
    FILE *log;
    unsigned problems;
    unsigned notes;
    GuardDevice *devices;
    GuardDevice cru;
    GuardDevice pmu;
    GuardDevice other;
    GArray *symbols;
    GArray *segments;
    /* Addresses of the instructions whose exceptions were reported */
    GHashTable *crash_pcs;
    GHashTable *other_addrs;
    unsigned lock_reads[ARRAY_SIZE(guard_locks)];
    uint32_t pll_reported;
    uint32_t domain_reported;
    GuardCrash last_crash[RK3588_NUM_CPUS];
    bool stuck_reported[RK3588_NUM_CPUS];
    Notifier exit;
} guard;

static const GuardInfo guard_cru_info = {
    "CRU", "clock and reset unit", CRU_BASE, RK3588_CRU_SIZE,
};

static const GuardInfo guard_pmu_info = {
    "PMU", "power management unit", PMU_BASE, RK3588_PMU_SIZE,
};

/* Messages */

static gint guard_symbol_cmp(gconstpointer a, gconstpointer b)
{
    const GuardSymbol *sa = a, *sb = b;

    return sa->addr < sb->addr ? -1 : sa->addr > sb->addr;
}

static const GuardSymbol *guard_find_symbol(uint64_t addr)
{
    unsigned lo = 0, hi = guard.symbols->len;
    const GuardSymbol *s;

    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;

        if (g_array_index(guard.symbols, GuardSymbol, mid).addr <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (!lo) {
        return NULL;
    }
    s = &g_array_index(guard.symbols, GuardSymbol, lo - 1);
    /* Assembly symbols often have no size */
    return addr - s->addr < (s->size ?: 64 * KiB) ? s : NULL;
}

static char *guard_describe_code(uint64_t pc)
{
    const char *name;

    if (guard.symbols) {
        const GuardSymbol *s = guard_find_symbol(pc);
        uint64_t addr = pc;

        for (int i = 0; !s && i < guard.segments->len; i++) {
            GuardSegment *seg = &g_array_index(guard.segments, GuardSegment, i);

            if (pc >= seg->paddr && pc - seg->paddr < seg->size) {
                addr = pc - seg->paddr + seg->vaddr;
                s = guard_find_symbol(addr);
            }
        }
        if (s) {
            return g_strdup_printf("0x%" PRIx64 ", in %s + 0x%" PRIx64, pc,
                                   s->name, addr - s->addr);
        }
    }
    name = lookup_symbol(pc);
    if (name && *name) {
        return g_strdup_printf("0x%" PRIx64 ", in %s", pc, name);
    }
    return g_strdup_printf("0x%" PRIx64, pc);
}

static void G_GNUC_PRINTF(1, 2) guard_problem(const char *fmt, ...)
{
    va_list ap;

    fprintf(guard.log, "\n[opi5+] PROBLEM %u: ", ++guard.problems);
    va_start(ap, fmt);
    vfprintf(guard.log, fmt, ap);
    va_end(ap);
    fputc('\n', guard.log);
}

/* Something that is not the guest's fault */
static void G_GNUC_PRINTF(1, 2) guard_note(const char *fmt, ...)
{
    va_list ap;

    guard.notes++;
    fprintf(guard.log, "\n[opi5+] NOTE: ");
    va_start(ap, fmt);
    vfprintf(guard.log, fmt, ap);
    va_end(ap);
    fputc('\n', guard.log);
}

static void G_GNUC_PRINTF(2, 3) guard_line(const char *title, const char *fmt,
                                           ...)
{
    va_list ap;

    fprintf(guard.log, "    %-11s ", title);
    va_start(ap, fmt);
    vfprintf(guard.log, fmt, ap);
    va_end(ap);
    fputc('\n', guard.log);
    fflush(guard.log);
}

/* The guest instruction which is accessing a device */
static bool guard_current_pc(uint64_t *pc)
{
    CPUState *cs = current_cpu;
    uint64_t data[INSN_START_WORDS];

    if (!cs || !tcg_enabled() || !is_a64(&ARM_CPU(cs)->env)) {
        return false;
    }
    if (!cpu_unwind_state_data(cs, cs->mem_io_pc, data)) {
        return false;
    }
    *pc = data[0];
    if (tcg_cflags_has(cs, CF_PCREL)) {
        *pc |= ARM_CPU(cs)->env.pc & TARGET_PAGE_MASK;
    }
    return true;
}

static void guard_where(void)
{
    uint64_t pc;

    if (guard_current_pc(&pc)) {
        g_autofree char *code = guard_describe_code(pc);
        g_autofree char *caller =
            guard_describe_code(ARM_CPU(current_cpu)->env.xregs[30]);

        guard_line("Where:", "CPU %d, code at %s", current_cpu->cpu_index,
                   code);
        guard_line("Return to:", "%s (register x30)", caller);
    } else {
        guard_line("Where:", "not a CPU instruction, probably DMA");
    }
}

typedef struct GuardAccess {
    hwaddr addr;
    uint64_t value;
    unsigned size;
    bool write;
} GuardAccess;

static void guard_access(GuardDevice *d, const GuardAccess *a)
{
    g_autofree char *target = NULL;

    if (d->info) {
        target = g_strdup_printf(" (%s + 0x%" PRIx64 ")", d->info->name,
                                 a->addr - d->info->addr);
    }
    if (a->write) {
        guard_line("Access:", "%u-bit write of 0x%" PRIx64 " to 0x%"
                   HWADDR_PRIx "%s", a->size * 8, a->value, a->addr,
                   target ?: "");
    } else {
        guard_line("Access:", "%u-bit read from 0x%" HWADDR_PRIx "%s",
                   a->size * 8, a->addr, target ?: "");
    }
    guard_where();
}

/* Returns true if the cause is new. Forgets it when it is gone. */
static bool guard_new(GuardDevice *d, unsigned cause, bool active)
{
    bool reported = d->reported & BIT(cause);

    d->reported = deposit32(d->reported, cause, 1, active);
    return active && !reported;
}

/* Checks */

static bool guard_cru_bit(const GuardBit *b)
{
    return guard.soc->cru.regs[b->offset / 4] & BIT(b->bit);
}

static void guard_fix_cru(const GuardBit *b, const char *what)
{
    guard_line("Fix:", "write 0x%08x to 0x%x first, this %s (bit %u, the "
               "upper half of the value is the write mask)",
               1u << (b->bit + 16), CRU_BASE + b->offset, what, b->bit);
}

/*
 * Report everything that keeps the device from working. Returns false if its
 * registers cannot be accessed.
 */
static bool guard_check(GuardDevice *d, const GuardAccess *a)
{
    const GuardInfo *info = d->info;
    bool ok = true;

    if (info->domain) {
        uint32_t reg, bit;
        bool off = rk3588_pmu_domain_is_off(&guard.soc->pmu, info->domain,
                                            &reg, &bit);
        bool idle = !off &&
                    rk3588_pmu_domain_is_idle(&guard.soc->pmu, info->domain);

        if (guard_new(d, CAUSE_POWER, off)) {
            guard_problem("%s (%s) is used while its power is off",
                          info->name, info->kind);
            guard_access(d, a);
            guard_line("Real board:", "the CPU hangs or gets an SError here");
            guard_line("Fix:", "turn on the power domain \"%s\": write 0x%08x "
                       "to 0x%x and wait until it is on", info->domain,
                       bit << 16, PMU_BASE + reg);
        }
        if (guard_new(d, CAUSE_IDLE, idle)) {
            guard_problem("%s (%s) is used while its bus is stopped",
                          info->name, info->kind);
            guard_access(d, a);
            guard_line("Real board:", "the CPU hangs or gets an SError here");
            guard_line("Fix:", "the power domain \"%s\" is on, but its bus was "
                       "told to be idle: clear its idle request in the PMU "
                       "(0x%x or 0x%x)", info->domain, PMU_BASE + 0x10c,
                       PMU_BASE + 0x110);
        }
        ok = !off && !idle;
    }

    for (int i = 0; i < ARRAY_SIZE(info->clocks) && info->clocks[i].name; i++) {
        const GuardBit *b = &info->clocks[i];
        bool off = guard_cru_bit(b);

        /*
         * Whether a device needs its function clock depends on what it is
         * asked to do. Only serial ports always need it.
         */
        if (!b->bus && !g_str_has_prefix(info->name, "UART")) {
            continue;
        }
        if (guard_new(d, i, off)) {
            guard_problem("%s (%s) is used while its clock %s is off",
                          info->name, info->kind, b->name);
            guard_access(d, a);
            guard_line("Real board:", b->bus ?
                       "the CPU hangs here, without any message" :
                       "the registers work, but no data is sent or received");
            guard_fix_cru(b, "turns the clock on");
        }
        ok &= !off || !b->bus;
    }

    for (int i = 0; i < ARRAY_SIZE(info->resets) && info->resets[i].name; i++) {
        const GuardBit *b = &info->resets[i];
        bool active = b->bus && guard_cru_bit(b);

        if (guard_new(d, CAUSE_RESET + i, active)) {
            guard_problem("%s (%s) is used while it is held in reset by %s",
                          info->name, info->kind, b->name);
            guard_access(d, a);
            guard_line("Real board:", "reads give wrong values, writes are "
                       "lost, or the CPU hangs");
            guard_fix_cru(b, "releases the reset");
        }
        ok &= !active;
    }
    return ok;
}

/* Registers whose upper half selects the bits that a write changes */
static bool guard_has_write_mask(const GuardInfo *info, hwaddr offset)
{
    if (info == &guard_cru_info) {
        return offset < CRU_GLB_FIRST || offset > CRU_GLB_LAST;
    }
    if (info == &guard_pmu_info) {
        return (offset >= 0x10c && offset < 0x114) ||
               (offset >= 0x14c && offset < 0x154) ||
               (offset >= 0x1a0 && offset < 0x1a8);
    }
    if (!strcmp(info->name, "PMU1GRF")) {
        return offset < PMU1GRF_OS_REG;
    }
    if (g_str_has_prefix(info->name, "GPIO")) {
        return offset < GPIO_FIRST_PLAIN;
    }
    return g_str_has_suffix(info->name, "GRF") || !strcmp(info->name, "IOC");
}

static void guard_check_mask(GuardDevice *d, const GuardAccess *a)
{
    if (a->write && a->value && a->size == 4 && !(a->value >> 16) &&
        guard_has_write_mask(d->info, a->addr - d->info->addr) &&
        guard_new(d, CAUSE_MASK, true)) {
        guard_problem("this write to %s (%s) changes nothing", d->info->name,
                      d->info->kind);
        guard_access(d, a);
        guard_line("Why:", "bits 31 to 16 of the value select which of the "
                   "bits 15 to 0 are changed, and none is selected");
        guard_line("Fix:", "to set exactly these bits, write 0x%08" PRIx64,
                   a->value << 16 | a->value);
    }
}

static const GuardBit *guard_find_reset(const char *device, const char *name)
{
    for (int i = 0; i < ARRAY_SIZE(guard_infos); i++) {
        const GuardInfo *info = &guard_infos[i];

        if (strcmp(info->name, device)) {
            continue;
        }
        for (int j = 0; j < ARRAY_SIZE(info->resets) && info->resets[j].name;
             j++) {
            if (!strcmp(info->resets[j].name, name)) {
                return &info->resets[j];
            }
        }
    }
    g_assert_not_reached();
}

static uint64_t guard_check_lock(GuardDevice *d, const GuardAccess *a,
                                 uint64_t value)
{
    for (int i = 0; i < ARRAY_SIZE(guard_locks); i++) {
        const GuardBit *b = NULL;

        if (guard_locks[i].addr != a->addr) {
            continue;
        }
        for (int j = 0; j < ARRAY_SIZE(guard_locks[i].resets) &&
                        guard_locks[i].resets[j]; j++) {
            const GuardBit *r = guard_find_reset(guard_locks[i].phy,
                                                 guard_locks[i].resets[j]);

            if (guard_cru_bit(r)) {
                b = r;
                break;
            }
        }
        if (!b) {
            guard.lock_reads[i] = 0;
            continue;
        }
        value &= ~(uint64_t)guard_locks[i].mask;
        if (++guard.lock_reads[i] == LOCK_MAX_READS) {
            guard_problem("waiting for %s of %s, which is held in reset by %s",
                          guard_locks[i].what, guard_locks[i].phy, b->name);
            guard_access(d, a);
            guard_line("Real board:", "this never happens, so the wait times "
                       "out or never ends");
            guard_fix_cru(b, "releases the reset");
        }
    }
    return value;
}

static bool guard_pll_is_important(const char *name)
{
    for (int i = 0; i < ARRAY_SIZE(guard_important_plls); i++) {
        if (!strcmp(name, guard_important_plls[i])) {
            return true;
        }
    }
    return false;
}

static void guard_check_pll(const GuardAccess *a)
{
    RK3588PllInfo pll;

    for (int i = 0; rk3588_cru_get_pll(&guard.soc->cru, i, &pll); i++) {
        hwaddr offset = a->addr - CRU_BASE;
        const char *cause = NULL;

        if (offset < pll.offset || offset >= pll.offset + 8) {
            continue;
        }
        if (!pll.powered && pll.selected &&
            guard_pll_is_important(pll.name)) {
            cause = "is turned off while other clocks still run from it";
        } else if (pll.powered && !pll.valid) {
            cause = "has settings it cannot lock with";
        }
        if (!cause) {
            guard.pll_reported &= ~BIT(i);
            continue;
        }
        if (guard.pll_reported & BIT(i)) {
            continue;
        }
        guard.pll_reported |= BIT(i);
        guard_problem("the PLL %s %s", pll.name, cause);
        guard_access(&guard.cru, a);
        if (pll.powered) {
            guard_line("Why:", "24 MHz * m / p has to be between 2250 and "
                       "about 4500 MHz, but m = %u and p = %u give %u MHz",
                       pll.m, pll.p, pll.vco_mhz);
        } else {
            guard_line("Real board:", "everything that runs from the PLL "
                       "stops, possibly including the CPU");
            guard_line("Fix:", "switch to the 24 MHz crystal in the mode "
                       "register (0x%x) first", CRU_BASE + pll.mode_offset);
        }
    }
}

static void guard_check_domain(const GuardAccess *a)
{
    const char *name = rk3588_pmu_domain_off_without_idle(&guard.soc->pmu);

    if (!name) {
        guard.domain_reported = 0;
    } else if (!guard.domain_reported) {
        guard.domain_reported = 1;
        guard_problem("the power domain \"%s\" is turned off while its bus is "
                      "active", name);
        guard_access(&guard.pmu, a);
        guard_line("Real board:", "an access that is still running can block "
                   "the bus for the whole chip");
        guard_line("Fix:", "request the bus to become idle (0x%x or 0x%x) and "
                   "wait for it before turning off the power",
                   PMU_BASE + 0x10c, PMU_BASE + 0x110);
    }
}

/* Accesses */

static MemTxResult guard_forward(GuardDevice *d, GuardAccess *a,
                                 MemTxAttrs attrs)
{
    for (int i = 0; i < d->sections->len; i++) {
        GuardSection *s = &g_array_index(d->sections, GuardSection, i);
        hwaddr offset = a->addr - s->start + s->offset;
        MemOp op = size_memop(a->size) | MO_LE;

        if (a->addr < s->start || a->addr - s->start >= s->size) {
            continue;
        }
        if (object_dynamic_cast(memory_region_owner(s->mr),
                                TYPE_UNIMPLEMENTED_DEVICE) &&
            guard_new(d, CAUSE_MISSING, true)) {
            guard_note("%s (%s) %s emulated", d->info->name, d->info->kind,
                       d->sections->len > 1 ? "is only partly" : "is not");
            guard_access(d, a);
            guard_line("Meaning:", "this is not a mistake in your code. Reads "
                       "give 0 and writes are ignored, test this part on the "
                       "real board");
        }
        if (a->write) {
            return memory_region_dispatch_write(s->mr, offset, a->value, op,
                                                attrs);
        }
        return memory_region_dispatch_read(s->mr, offset, &a->value, op, attrs);
    }
    return MEMTX_DECODE_ERROR;
}

static MemTxResult guard_do_access(GuardDevice *d, GuardAccess *a,
                                   MemTxAttrs attrs)
{
    MemTxResult r;

    if (!guard_check(d, a)) {
        a->value = 0;
        return MEMTX_OK;
    }
    guard_check_mask(d, a);

    r = guard_forward(d, a, attrs);
    if (r != MEMTX_OK && guard_new(d, CAUSE_REFUSED, true)) {
        guard_problem("%s (%s) does not accept this kind of access",
                      d->info->name, d->info->kind);
        guard_access(d, a);
        guard_line("Why:", "%s", a->addr % a->size ?
                   "the address is not a multiple of the access size" :
                   a->size != 4 ? "its registers are 32 bits wide" :
                   "there is no register at this address");
    }
    if (d == &guard.cru && a->write) {
        guard_check_pll(a);
    } else if (d == &guard.pmu && a->write) {
        guard_check_domain(a);
    } else if (!a->write && a->size == 4) {
        a->value = guard_check_lock(d, a, a->value);
    }
    return r;
}

static MemTxResult guard_read(void *opaque, hwaddr offset, uint64_t *value,
                              unsigned size, MemTxAttrs attrs)
{
    GuardDevice *d = opaque;
    GuardAccess a = { .addr = d->info->addr + offset, .size = size };
    MemTxResult r = guard_do_access(d, &a, attrs);

    *value = a.value;
    return r;
}

static MemTxResult guard_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size, MemTxAttrs attrs)
{
    GuardDevice *d = opaque;
    GuardAccess a = {
        .addr = d->info->addr + offset,
        .size = size,
        .value = value,
        .write = true,
    };

    return guard_do_access(d, &a, attrs);
}

static const MemoryRegionOps guard_ops = {
    .read_with_attrs = guard_read,
    .write_with_attrs = guard_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .valid.unaligned = true,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
    .impl.unaligned = true,
};

/* Peripheral addresses without a known device */

/* Kernels are often ported from this board */
static const struct {
    hwaddr addr;
    uint32_t size;
    const char *what;
    const char *instead;
} guard_rpi4[] = {
    { 0xfe003000, 0x1000, "the system timer",
      "use the timer of the CPU (CNTPCT_EL0), it runs at 24 MHz" },
    { 0xfe00b000, 0x1000, "the interrupt controller or the mailbox of the GPU",
      "there is no such mailbox. A framebuffer needs a driver for VOP2, at "
      "0xfdd90000" },
    { 0xfe100000, 0x1000, "the power manager and watchdog",
      "the watchdog is at 0xfeaf0000, and PSCI can reset and power off" },
    { 0xfe200000, 0x1000, "GPIO",
      "the GPIO banks are at 0xfd8a0000, 0xfec20000, 0xfec30000, 0xfec40000 "
      "and 0xfec50000, and the pin functions at 0xfd5f0000" },
    { 0xfe201000, 0x1000, "the serial port (PL011)",
      "the serial port is at 0xfeb50000 and of a different type (16550, with "
      "registers 4 bytes apart)" },
    { 0xfe215000, 0x1000, "the mini UART",
      "the serial port is at 0xfeb50000 and of a different type (16550, with "
      "registers 4 bytes apart)" },
    { 0xfe340000, 0x1000, "the SD card controller (EMMC2)",
      "the SD card is at 0xfe2c0000, with a DesignWare controller" },
    { 0xff841000, 0x3000, "the interrupt controller (GICv2)",
      "it is a GICv3, with the distributor at 0xfe600000 and the "
      "redistributors at 0xfe680000" },
};

static void guard_other(const GuardAccess *a)
{
    if (a->addr >= QOS_BASE && a->addr < QOS_BASE + QOS_SIZE) {
        return;
    }
    if (!g_hash_table_add(guard.other_addrs,
                          GSIZE_TO_POINTER(a->addr / (4 * KiB)))) {
        return;
    }
    guard_problem("no known device is at 0x%" HWADDR_PRIx, a->addr);
    guard_access(&guard.other, a);
    for (int i = 0; i < ARRAY_SIZE(guard_rpi4); i++) {
        if (a->addr >= guard_rpi4[i].addr &&
            a->addr - guard_rpi4[i].addr < guard_rpi4[i].size) {
            guard_line("Hint:", "on the Raspberry Pi 4 this is %s. Here, %s",
                       guard_rpi4[i].what, guard_rpi4[i].instead);
        }
    }
    guard_line("Meaning:", "a wrong address, or a device that the emulator "
               "does not know. Reads give 0 and writes are ignored");
}

static uint64_t guard_other_read(void *opaque, hwaddr offset, unsigned size)
{
    GuardAccess a = { .addr = IO_BASE + offset, .size = size };

    guard_other(&a);
    return 0;
}

static void guard_other_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    GuardAccess a = {
        .addr = IO_BASE + offset,
        .size = size,
        .value = value,
        .write = true,
    };

    guard_other(&a);
}

static const MemoryRegionOps guard_other_ops = {
    .read = guard_other_read,
    .write = guard_other_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
};

/* Exceptions */

static const char *guard_fault_reason(unsigned fsc)
{
    switch (fsc) {
    case 0x00 ... 0x03:
        return "the address is too large for the page table settings (TCR)";
    case 0x04 ... 0x07:
        return "the address is not mapped in the page tables";
    case 0x08 ... 0x0b:
        return "the page is mapped, but its access flag (AF, bit 10 of the "
               "page table entry) is not set";
    case 0x0c ... 0x0f:
        return "the page is mapped, but does not allow this kind of access";
    case 0x10:
        return "nothing answers at this address: no RAM and no device, or a "
               "device that does not accept this access size";
    case 0x14 ... 0x17:
        return "the page tables themselves are at an address without RAM";
    case 0x21:
        return "the address is not a multiple of the access size";
    default:
        return NULL;
    }
}

/*
 * LDTR, STTR and similar instructions access memory with the rights of a
 * program. Kernels use them on addresses which programs pass to them, so that
 * faults are expected.
 */
static bool guard_is_user_access(ARMCPU *cpu, uint64_t pc)
{
    uint32_t insn;

    if (cpu_memory_rw_debug(CPU(cpu), pc, &insn, sizeof(insn), false)) {
        return false;
    }
    return (le32_to_cpu(insn) & 0x3b200c00) == 0x38000800;
}

static void guard_explain_exception(ARMCPU *cpu, void *opaque)
{
    CPUARMState *env = &cpu->env;
    int cpu_index = CPU(cpu)->cpu_index;
    int el = arm_current_el(env);
    int target = env->exception.target_el;
    uint64_t esr = env->exception.syndrome;
    uint64_t far = env->exception.vaddress;
    uint64_t pc = env->pc;
    uint64_t vbar = env->cp15.vbar_el[target];
    unsigned ec = syn_get_ec(esr);
    unsigned fsc = esr & 0x3f;
    bool abort = false, in_vectors;
    bool mmu = env->cp15.sctlr_el[el] & SCTLR_M;
    GuardCrash *last = &guard.last_crash[cpu_index];
    g_autofree char *code = NULL;
    g_autofree char *caller = NULL;
    const char *what;

    switch (CPU(cpu)->exception_index) {
    case EXCP_UDEF:
    case EXCP_PREFETCH_ABORT:
    case EXCP_DATA_ABORT:
    case EXCP_BKPT:
        break;
    default:
        return;
    }
    /* Programs may crash, that is for the guest's kernel to handle */
    if (el == 0 || !is_a64(env)) {
        return;
    }

    switch (ec) {
    case EC_UNCATEGORIZED:
        what = "hit an instruction that does not exist or is not allowed here";
        break;
    case EC_ADVSIMDFPACCESSTRAP:
        what = "used a floating point or vector register while they are "
               "disabled";
        break;
    case EC_SYSTEMREGISTERTRAP:
        what = "accessed a system register that is not allowed here";
        break;
    case EC_ILLEGALSTATE:
        what = "returned from an exception to an invalid state (SPSR)";
        break;
    case EC_INSNABORT:
    case EC_INSNABORT_SAME_EL:
        what = "jumped to an address where it cannot run code";
        abort = true;
        break;
    case EC_DATAABORT:
    case EC_DATAABORT_SAME_EL:
        what = esr & BIT(6) ? "failed to write to memory" :
                              "failed to read from memory";
        abort = true;
        break;
    case EC_PCALIGNMENT:
        what = "jumped to an address that is not a multiple of 4";
        break;
    case EC_SPALIGNMENT:
        what = "used a stack pointer that is not a multiple of 16";
        break;
    case EC_AA64_BKPT:
        what = "ran into a BRK instruction, often a failed assertion";
        break;
    default:
        return;
    }

    /*
     * A kernel in the upper half of the address space that touches the lower
     * half is most likely accessing the memory of a program, where faults are
     * part of normal operation.
     */
    if (abort && fsc != 0x10 && extract64(pc, 55, 1) &&
        !extract64(far, 55, 1) &&
        (far >= 4 * KiB || guard_is_user_access(cpu, pc))) {
        return;
    }

    /* The handler crashes in turn, or returns to the faulting instruction */
    in_vectors = pc >= vbar && pc < vbar + 0x800;
    if (last->pc == pc && last->esr == esr) {
        last->count++;
    } else {
        last->pc = pc;
        last->esr = esr;
        last->count = 1;
    }
    if (last->count >= 1000 && !guard.stuck_reported[cpu_index]) {
        guard.stuck_reported[cpu_index] = true;
        code = guard_describe_code(pc);
        guard_problem("CPU %d is stuck, it runs into the same exception "
                      "forever", cpu_index);
        guard_line("Where:", "code at %s", code);
        guard_line("Why:", in_vectors ? "the exception handler itself fails" :
                   "the exception handler returns without fixing the cause");
        return;
    }

    if (!g_hash_table_add(guard.crash_pcs,
                          g_memdup2(&pc, sizeof(pc)))) {
        return;
    }

    code = guard_describe_code(pc);
    caller = guard_describe_code(env->xregs[30]);
    guard_problem("the kernel %s", what);
    if (abort) {
        guard_line("Address:", "0x%" PRIx64 "%s", far, far < 4 * KiB ?
                   ", probably a NULL pointer" : "");
        if (guard_fault_reason(fsc)) {
            guard_line("Why:", "%s", guard_fault_reason(fsc));
        }
        if (fsc == 0x21 && !mmu) {
            guard_line("Hint:", "the MMU is off, and then all memory has to be "
                       "accessed aligned. Build with -mstrict-align or turn on "
                       "the MMU first");
        }
    } else if (ec == EC_ADVSIMDFPACCESSTRAP) {
        guard_line("Fix:", "%s, or build with -mgeneral-regs-only",
                   target == 1 ? "set FPEN (bits 21 and 20) in CPACR_EL1" :
                   "clear TFP (bit 10) in CPTR_EL2, or set FPEN (bits 21 and "
                   "20) if HCR_EL2.E2H is set");
    } else if (ec == EC_AA64_BKPT) {
        guard_line("Number:", "0x%x", (unsigned)(esr & 0xffff));
    }
    guard_line("Where:", "CPU %d at EL%d, code at %s", cpu_index, el, code);
    guard_line("Return to:", "%s (register x30)", caller);
    if (vbar == 0) {
        guard_line("Next:", "the CPU continues at address 0x%x, because no "
                   "exception handlers were installed (VBAR_EL%d is 0)",
                   el == target ? 0x200 : 0x400, target);
    } else if (in_vectors) {
        guard_line("Next:", "this happened inside the exception vectors, so "
                   "the CPU will probably never get out of here");
    } else {
        guard_line("Next:", "the exception handlers at 0x%" PRIx64 " take "
                   "over. If they handle this on purpose, ignore it", vbar);
    }
    guard_line("Registers:", "ESR 0x%" PRIx64 ", SP 0x%" PRIx64, esr,
               env->xregs[31]);
}

/* Setup */

/*
 * Copy a symbol. The names of C++ functions, which look like _ZN3Foo3barEv,
 * become readable, but without parameters and template arguments.
 */
static char *guard_symbol_name(const char *raw, size_t len)
{
    g_autofree char *name = g_strndup(raw, len);
    g_autoptr(GString) out = g_string_new(NULL);
    const char *p = name + 2;

    if (strncmp(name, "_Z", 2)) {
        return g_steal_pointer(&name);
    }
    if (*p == 'N') {
        p++;
        /* const and volatile member functions */
        p += strspn(p, "rVK");
    }
    p += *p == 'L';
    while (g_ascii_isdigit(*p)) {
        const char *end;
        unsigned long n;

        if (qemu_strtoul(p, &end, 10, &n) || n > strlen(end)) {
            break;
        }
        if (out->len) {
            g_string_append(out, "::");
        }
        if (g_str_has_prefix(end, "_GLOBAL__N_")) {
            g_string_append(out, "(anonymous)");
        } else {
            g_string_append_len(out, end, n);
        }
        p = end + n;
        p += *p == 'L';
    }
    if (g_str_has_prefix(p, "C1") || g_str_has_prefix(p, "C2")) {
        g_string_append(out, "::constructor");
    } else if (g_str_has_prefix(p, "D1") || g_str_has_prefix(p, "D2")) {
        g_string_append(out, "::destructor");
    }
    if (!out->len || (name[2] == 'N' && !strchr("ECD", *p))) {
        /* Something more complicated, like an operator */
        return g_steal_pointer(&name);
    }
    return g_string_free(g_steal_pointer(&out), false);
}

static void guard_free_symbol(gpointer p)
{
    g_free(((GuardSymbol *)p)->name);
}

static bool guard_load_symbols(const char *filename, Error **errp)
{
    g_autofree char *buf = NULL;
    g_autoptr(GError) err = NULL;
    const Elf64_Ehdr *eh;
    uint64_t shoff;
    gsize len;

    if (!g_file_get_contents(filename, &buf, &len, &err)) {
        error_setg(errp, "%s", err->message);
        return false;
    }
    eh = (const Elf64_Ehdr *)buf;
    if (len < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_ident[EI_DATA] != ELFDATA2LSB) {
        error_setg(errp, "%s is not a 64-bit little endian ELF file", filename);
        return false;
    }
    shoff = le64_to_cpu(eh->e_shoff);
    guard.symbols = g_array_new(false, false, sizeof(GuardSymbol));
    g_array_set_clear_func(guard.symbols, guard_free_symbol);

    guard.segments = g_array_new(false, false, sizeof(GuardSegment));
    for (int i = 0; i < le16_to_cpu(eh->e_phnum); i++) {
        uint64_t phoff = le64_to_cpu(eh->e_phoff);
        Elf64_Phdr ph;
        GuardSegment seg;

        if (phoff > len || len - phoff < (i + 1) * sizeof(ph)) {
            break;
        }
        memcpy(&ph, buf + phoff + i * sizeof(ph), sizeof(ph));
        if (le32_to_cpu(ph.p_type) == PT_LOAD && ph.p_paddr != ph.p_vaddr) {
            seg.paddr = le64_to_cpu(ph.p_paddr);
            seg.vaddr = le64_to_cpu(ph.p_vaddr);
            seg.size = le64_to_cpu(ph.p_memsz);
            g_array_append_val(guard.segments, seg);
        }
    }

    for (int i = 0; i < le16_to_cpu(eh->e_shnum); i++) {
        Elf64_Shdr sh, str;
        uint64_t off, size, stroff, strsize;

        if (shoff > len || len - shoff < (i + 1) * sizeof(sh)) {
            break;
        }
        memcpy(&sh, buf + shoff + i * sizeof(sh), sizeof(sh));
        if (le32_to_cpu(sh.sh_type) != SHT_SYMTAB ||
            le32_to_cpu(sh.sh_link) >= le16_to_cpu(eh->e_shnum) ||
            len - shoff < (le32_to_cpu(sh.sh_link) + 1ULL) * sizeof(str)) {
            continue;
        }
        memcpy(&str, buf + shoff + le32_to_cpu(sh.sh_link) * sizeof(str),
               sizeof(str));
        off = le64_to_cpu(sh.sh_offset);
        size = le64_to_cpu(sh.sh_size);
        stroff = le64_to_cpu(str.sh_offset);
        strsize = le64_to_cpu(str.sh_size);
        if (off > len || size > len - off || stroff > len ||
            strsize > len - stroff) {
            continue;
        }
        for (uint64_t j = 0; j + sizeof(Elf64_Sym) <= size;
             j += sizeof(Elf64_Sym)) {
            Elf64_Sym sym;
            GuardSymbol s;
            uint32_t name;
            int type;

            memcpy(&sym, buf + off + j, sizeof(sym));
            name = le32_to_cpu(sym.st_name);
            type = ELF64_ST_TYPE(sym.st_info);
            if ((type != STT_FUNC && type != STT_NOTYPE) || !sym.st_shndx ||
                le16_to_cpu(sym.st_shndx) == SHN_ABS ||
                name >= strsize || !buf[stroff + name] ||
                buf[stroff + name] == '$') {
                continue;
            }
            s.addr = le64_to_cpu(sym.st_value);
            s.size = le64_to_cpu(sym.st_size);
            s.name = guard_symbol_name(buf + stroff + name,
                                       strnlen(buf + stroff + name,
                                               strsize - name));
            g_array_append_val(guard.symbols, s);
        }
    }
    if (!guard.symbols->len) {
        error_setg(errp, "%s has no symbols", filename);
        return false;
    }
    g_array_sort(guard.symbols, guard_symbol_cmp);
    return true;
}

static void guard_add(GuardDevice *d, const GuardInfo *info, int priority)
{
    MemoryRegion *sysmem = get_system_memory();
    hwaddr addr = info->addr;
    hwaddr end = info->addr + info->size;

    d->info = info;
    d->sections = g_array_new(false, false, sizeof(GuardSection));

    /* Remember what is there now */
    while (addr < end) {
        MemoryRegionSection found = memory_region_find(sysmem, addr,
                                                       end - addr);
        GuardSection s;

        if (!found.mr) {
            break;
        }
        s.mr = found.mr;
        s.offset = found.offset_within_region;
        s.start = found.offset_within_address_space;
        s.size = int128_get64(found.size);
        g_array_append_val(d->sections, s);
        addr = s.start + s.size;
    }

    memory_region_init_io(&d->iomem, OBJECT(guard.soc), &guard_ops, d,
                          "rk3588-guard", info->size);
    /* Devices may reach others through DMA while they are accessed */
    d->iomem.disable_reentrancy_guard = true;
}

static void guard_exit(Notifier *n, void *data)
{
    fprintf(guard.log, "\n[opi5+] end of the run: %u problem%s, %u note%s\n",
            guard.problems, guard.problems == 1 ? "" : "s",
            guard.notes, guard.notes == 1 ? "" : "s");
    fflush(guard.log);
}

void rk3588_guard_check_entry(hwaddr entry, hwaddr reserved)
{
    if (!guard.soc || entry >= reserved) {
        return;
    }
    guard_problem("the kernel is loaded at 0x%" HWADDR_PRIx ", in memory that "
                  "belongs to the firmware", entry);
    guard_line("Real board:", "the first %" PRIu64 " MiB of RAM are used by "
               "the firmware (TF-A). Loading a kernel there breaks it or "
               "crashes the boot", (uint64_t)(reserved / MiB));
    guard_line("Fix:", "link the kernel to 0x%" HWADDR_PRIx " or above, for "
               "example to 0x400000, and start the ELF file. QEMU always puts "
               "a flat image without the Linux arm64 header at 0x80000",
               reserved);
}

bool rk3588_guard_init(RK3588State *soc, const char *log, const char *symbols,
                       Error **errp)
{
    MemoryRegion *sysmem = get_system_memory();
    int n = ARRAY_SIZE(guard_infos);

    guard.log = stderr;
    if (log) {
        guard.log = fopen(log, "w");
        if (!guard.log) {
            error_setg_errno(errp, errno, "cannot write to %s", log);
            return false;
        }
    }
    if (symbols && !guard_load_symbols(symbols, errp)) {
        return false;
    }

    guard.soc = soc;
    guard.crash_pcs = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                            g_free, NULL);
    guard.other_addrs = g_hash_table_new(NULL, NULL);

    /* Look at everything before the first guard hides something */
    guard.devices = g_new0(GuardDevice, n);
    for (int i = 0; i < n; i++) {
        guard_add(&guard.devices[i], &guard_infos[i], i);
    }
    guard_add(&guard.cru, &guard_cru_info, n);
    guard_add(&guard.pmu, &guard_pmu_info, n);

    /* The table is sorted, devices inside of the range of others win */
    for (int i = 0; i < n; i++) {
        memory_region_add_subregion_overlap(sysmem, guard_infos[i].addr,
                                            &guard.devices[i].iomem, 1 + i);
    }
    memory_region_add_subregion_overlap(sysmem, CRU_BASE, &guard.cru.iomem,
                                        1 + n);
    memory_region_add_subregion_overlap(sysmem, PMU_BASE, &guard.pmu.iomem,
                                        1 + n);
    memory_region_init_io(&guard.other.iomem, OBJECT(soc), &guard_other_ops,
                          NULL, "rk3588-guard-other", IO_SIZE);
    /* In front of the "unimplemented device" only */
    memory_region_add_subregion_overlap(sysmem, IO_BASE, &guard.other.iomem,
                                        -999);

    for (int i = 0; i < ARRAY_SIZE(soc->cpu); i++) {
        soc->cpu[i].exception_hook = guard_explain_exception;
    }

    guard.exit.notify = guard_exit;
    qemu_add_exit_notifier(&guard.exit);
    fprintf(guard.log, "[opi5+] strict mode is on, mistakes are explained "
            "here\n");
    fflush(guard.log);
    return true;
}
