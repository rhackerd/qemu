/*
 * Rockchip RK3588 Clock and Reset Unit
 *
 * The clock tree itself is not modelled. Registers hold what was written, the
 * PLLs lock a moment after they are powered up with valid settings and the
 * global software reset works.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/misc/rk3588_sysctl.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "trace.h"

#define PLLCON0_M_MASK          0x3ff
#define PLLCON1_P_MASK          0x3f
#define PLLCON1_PWRDOWN         (1 << 13)
#define PLLCON6_LOCK            (1 << 15)

#define CRU_MODE_CON0           0x280
#define CRU_GLB_FIRST           0xc00
#define CRU_GLB_SRST_FST        0xc08
#define CRU_GLB_SRST_SND        0xc0c
#define CRU_GLB_LAST            0xc1f
#define GLB_SRST_FST_MAGIC      0xfdb9
#define GLB_SRST_SND_MAGIC      0xeca8

/* Range of the oscillator in a PLL which the settings used by Linux span */
#define PLL_VCO_MIN_MHZ         2250
#define PLL_VCO_MAX_MHZ         4512
/* Not the real value, but long enough to notice if nobody waits */
#define PLL_LOCK_TIME_NS        (20 * SCALE_US)

/* PLL settings as left behind by the boot loader, Fin is 24 MHz */
static const struct {
    const char *name;
    uint32_t offset;
    uint16_t m, p, s, k;
    uint32_t mode_offset;   /* register with the output selection */
    uint8_t mode_shift;     /* two bits: crystal, PLL or 32 kHz */
} rk3588_plls[RK3588_CRU_NUM_PLLS] = {
    /* 1188, 786.432, 1500, 1188, 850 and 1100 MHz */
    { "V0PLL", 0x00160, 198, 2, 1, 0,    CRU_MODE_CON0, 4 },
    { "AUPLL", 0x00180, 262, 2, 2, 9437, CRU_MODE_CON0, 6 },
    { "CPLL",  0x001a0, 250, 2, 1, 0,    CRU_MODE_CON0, 8 },
    { "GPLL",  0x001c0, 198, 2, 1, 0,    CRU_MODE_CON0, 2 },
    { "NPLL",  0x001e0, 425, 3, 2, 0,    CRU_MODE_CON0, 0 },
    { "PPLL",  0x08200, 550, 3, 2, 0,    CRU_MODE_CON0, 10 },
    /* The PLLs of the CPUs, 816 MHz */
    { "B0PLL", 0x50000, 272, 2, 2, 0,    0x50000 + CRU_MODE_CON0, 0 },
    { "B1PLL", 0x52020, 272, 2, 2, 0,    0x52000 + CRU_MODE_CON0, 0 },
    { "LPLL",  0x58040, 272, 2, 2, 0,    0x58000 + CRU_MODE_CON0, 0 },
};

bool rk3588_cru_get_pll(RK3588CruState *s, unsigned n, RK3588PllInfo *pll)
{
    uint32_t *con;

    if (n >= ARRAY_SIZE(rk3588_plls)) {
        return false;
    }
    con = &s->regs[rk3588_plls[n].offset / 4];
    pll->name = rk3588_plls[n].name;
    pll->offset = rk3588_plls[n].offset;
    pll->mode_offset = rk3588_plls[n].mode_offset;
    pll->powered = !(con[1] & PLLCON1_PWRDOWN);
    pll->selected = extract32(s->regs[rk3588_plls[n].mode_offset / 4],
                              rk3588_plls[n].mode_shift, 2) == 1;
    pll->m = con[0] & PLLCON0_M_MASK;
    pll->p = con[1] & PLLCON1_P_MASK;
    pll->vco_mhz = pll->p ? 24 * pll->m / pll->p : 0;
    pll->valid = pll->vco_mhz >= PLL_VCO_MIN_MHZ &&
                 pll->vco_mhz <= PLL_VCO_MAX_MHZ;
    return true;
}

static uint64_t rk3588_cru_read(void *opaque, hwaddr offset, unsigned size)
{
    RK3588CruState *s = opaque;
    uint32_t val = s->regs[offset / 4];

    for (int i = 0; i < ARRAY_SIZE(rk3588_plls); i++) {
        if (offset == rk3588_plls[i].offset + 6 * 4) {
            RK3588PllInfo pll;

            rk3588_cru_get_pll(s, i, &pll);
            val &= ~PLLCON6_LOCK;
            if (pll.powered && pll.valid &&
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->pll_lock_time[i]) {
                val |= PLLCON6_LOCK;
            }
            break;
        }
    }

    trace_rk3588_cru_read(offset, val);
    return val;
}

static void rk3588_cru_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    RK3588CruState *s = opaque;
    uint32_t old;

    trace_rk3588_cru_write(offset, value);

    if (offset >= CRU_GLB_FIRST && offset <= CRU_GLB_LAST) {
        s->regs[offset / 4] = value;
        if ((offset == CRU_GLB_SRST_FST && value == GLB_SRST_FST_MAGIC) ||
            (offset == CRU_GLB_SRST_SND && value == GLB_SRST_SND_MAGIC)) {
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        }
        return;
    }

    old = s->regs[offset / 4];
    s->regs[offset / 4] = rockchip_hiword_update(old, value);

    /* New settings or power make a PLL lose its lock */
    for (int i = 0; i < ARRAY_SIZE(rk3588_plls); i++) {
        if (offset >= rk3588_plls[i].offset &&
            offset < rk3588_plls[i].offset + 8 && s->regs[offset / 4] != old) {
            s->pll_lock_time[i] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                  PLL_LOCK_TIME_NS;
        }
    }
}

static const MemoryRegionOps rk3588_cru_ops = {
    .read = rk3588_cru_read,
    .write = rk3588_cru_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rk3588_cru_reset_hold(Object *obj, ResetType type)
{
    RK3588CruState *s = RK3588_CRU(obj);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->pll_lock_time, 0, sizeof(s->pll_lock_time));

    for (int i = 0; i < ARRAY_SIZE(rk3588_plls); i++) {
        uint32_t *con = &s->regs[rk3588_plls[i].offset / 4];

        con[0] = rk3588_plls[i].m;
        con[1] = rk3588_plls[i].p | (rk3588_plls[i].s << 6);
        con[2] = rk3588_plls[i].k;
    }

    /* All PLL outputs selected instead of the 24 MHz crystal */
    s->regs[CRU_MODE_CON0 / 4] = 0x555;
    s->regs[(0x50000 + CRU_MODE_CON0) / 4] = 1;
    s->regs[(0x52000 + CRU_MODE_CON0) / 4] = 1;
    s->regs[(0x58000 + CRU_MODE_CON0) / 4] = 1;
}

static void rk3588_cru_init(Object *obj)
{
    RK3588CruState *s = RK3588_CRU(obj);

    memory_region_init_io(&s->iomem, obj, &rk3588_cru_ops, s, TYPE_RK3588_CRU,
                          RK3588_CRU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription rk3588_cru_vmstate = {
    .name = TYPE_RK3588_CRU,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RK3588CruState, RK3588_CRU_SIZE / 4),
        VMSTATE_INT64_ARRAY(pll_lock_time, RK3588CruState,
                            RK3588_CRU_NUM_PLLS),
        VMSTATE_END_OF_LIST()
    },
};

static void rk3588_cru_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = rk3588_cru_reset_hold;
    dc->vmsd = &rk3588_cru_vmstate;
    dc->desc = "Rockchip RK3588 Clock and Reset Unit";
}

static const TypeInfo rk3588_cru_types[] = {
    {
        .name = TYPE_RK3588_CRU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RK3588CruState),
        .instance_init = rk3588_cru_init,
        .class_init = rk3588_cru_class_init,
    },
};

DEFINE_TYPES(rk3588_cru_types)
