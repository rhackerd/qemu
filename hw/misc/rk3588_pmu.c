/*
 * Rockchip RK3588 Power Management Unit
 *
 * Models the power domain handshake: software requests a power or bus idle
 * state and the status, acknowledge and memory repair registers follow.
 * Devices keep working regardless of the state of their domain.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/module.h"
#include "hw/misc/rk3588_sysctl.h"
#include "migration/vmstate.h"
#include "trace.h"

#define PMU_BUS_IDLE_REQ0       0x10c
#define PMU_BUS_IDLE_ACK        0x118
#define PMU_BUS_IDLE_ST         0x120
#define PMU_PWR_GATE_CON0       0x14c
#define PMU_PWR_GATE_ST         0x180
#define PMU_MEM_PWR_GATE_CON0   0x1a0
#define PMU_MEM_CHAIN_ST0       0x1f0
#define PMU_MEM_PWR_GATE_ST0    0x1f8
#define PMU_BISR_ST             0x290

typedef struct RK3588PowerDomain {
    const char *name;
    uint32_t pwr_offset;    /* register offset of the power request */
    uint32_t pwr;           /* power request, 1: off */
    uint32_t status;        /* gate status, 1: off */
    uint32_t mem_offset;    /* register offset of the memory status */
    uint32_t mem_status;    /* memory gate and chain status */
    uint32_t repair_status; /* memory repair done, 1: on */
    uint32_t req_offset;    /* register offset of the idle request */
    uint32_t req;           /* bus idle request */
    uint32_t idle;          /* bus idle status and acknowledge */
} RK3588PowerDomain;

static const RK3588PowerDomain rk3588_domains[] = {
    { "gpu",     0, BIT(0),  0,       0, 0,       BIT(1),  0, BIT(0),  BIT(0) },
    { "npu",     0, BIT(1),  BIT(1),  0, 0,       0,       0, 0,       0 },
    { "vcodec",  0, BIT(2),  BIT(2),  0, 0,       0,       0, 0,       0 },
    { "nputop",  0, BIT(3),  0,       0, BIT(11), BIT(2),  0, BIT(1),  BIT(1) },
    { "npu1",    0, BIT(4),  0,       0, BIT(12), BIT(3),  0, BIT(2),  BIT(2) },
    { "npu2",    0, BIT(5),  0,       0, BIT(13), BIT(4),  0, BIT(3),  BIT(3) },
    { "venc0",   0, BIT(6),  0,       0, BIT(14), BIT(5),  0, BIT(4),  BIT(4) },
    { "venc1",   0, BIT(7),  0,       0, BIT(15), BIT(6),  0, BIT(5),  BIT(5) },
    { "rkvdec0", 0, BIT(8),  0,       0, BIT(16), BIT(7),  0, BIT(6),  BIT(6) },
    { "rkvdec1", 0, BIT(9),  0,       0, BIT(17), BIT(8),  0, BIT(7),  BIT(7) },
    { "vdpu",    0, BIT(10), 0,       0, BIT(18), BIT(9),  0, BIT(8),  BIT(8) },
    { "rga30",   0, BIT(11), 0,       0, BIT(19), BIT(10), 0, 0,       0 },
    { "av1",     0, BIT(12), 0,       0, BIT(20), BIT(11), 0, BIT(9),  BIT(9) },
    { "vi",      0, BIT(13), 0,       0, BIT(21), BIT(12), 0, BIT(10), BIT(10) },
    { "fec",     0, BIT(14), 0,       0, BIT(22), BIT(13), 0, 0,       0 },
    { "isp1",    0, BIT(15), 0,       0, BIT(23), BIT(14), 0, BIT(11), BIT(11) },
    { "rga31",   4, BIT(0),  0,       0, BIT(24), BIT(15), 0, BIT(12), BIT(12) },
    { "vop",     4, BIT(1),  0,       0, BIT(25), BIT(16), 0, 0x6000,  0x6000 },
    { "vo0",     4, BIT(2),  0,       0, BIT(26), BIT(17), 0, BIT(15), BIT(15) },
    { "vo1",     4, BIT(3),  0,       0, BIT(27), BIT(18), 4, BIT(0),  BIT(16) },
    { "audio",   4, BIT(4),  0,       0, BIT(28), BIT(19), 4, BIT(1),  BIT(17) },
    { "php",     4, BIT(5),  0,       0, BIT(29), BIT(20), 4, BIT(5),  BIT(21) },
    { "gmac",    4, BIT(6),  0,       0, BIT(30), BIT(21), 0, 0,       0 },
    { "pcie",    4, BIT(7),  0,       0, BIT(31), BIT(22), 0, 0,       0 },
    { "nvm",     4, BIT(8),  BIT(24), 4, 0,       0,       4, BIT(2),  BIT(18) },
    { "nvm0",    4, BIT(9),  0,       4, BIT(1),  BIT(23), 0, 0,       0 },
    { "sdio",    4, BIT(10), 0,       4, BIT(2),  BIT(24), 4, BIT(3),  BIT(19) },
    { "usb",     4, BIT(11), 0,       4, BIT(3),  BIT(25), 4, BIT(4),  BIT(20) },
    { "sdmmc",   4, BIT(13), 0,       4, BIT(5),  BIT(26), 0, 0,       0 },
};

static bool rk3588_pmu_domain_off(RK3588PmuState *s, const RK3588PowerDomain *d)
{
    return s->regs[(PMU_PWR_GATE_CON0 + d->pwr_offset) / 4] & d->pwr;
}

static bool rk3588_pmu_mem_off(RK3588PmuState *s, const RK3588PowerDomain *d)
{
    return rk3588_pmu_domain_off(s, d) ||
           (s->regs[(PMU_MEM_PWR_GATE_CON0 + d->pwr_offset) / 4] & d->pwr);
}

static bool rk3588_pmu_bus_idle(RK3588PmuState *s, const RK3588PowerDomain *d)
{
    uint32_t req = s->regs[(PMU_BUS_IDLE_REQ0 + d->req_offset) / 4];

    return d->req && (req & d->req) == d->req;
}

static const RK3588PowerDomain *rk3588_pmu_find(const char *name)
{
    for (int i = 0; i < ARRAY_SIZE(rk3588_domains); i++) {
        if (!strcmp(rk3588_domains[i].name, name)) {
            return &rk3588_domains[i];
        }
    }
    g_assert_not_reached();
}

bool rk3588_pmu_domain_is_off(RK3588PmuState *s, const char *name,
                              uint32_t *offset, uint32_t *bit)
{
    const RK3588PowerDomain *d = rk3588_pmu_find(name);

    *offset = PMU_PWR_GATE_CON0 + d->pwr_offset;
    *bit = d->pwr;
    return rk3588_pmu_domain_off(s, d);
}

bool rk3588_pmu_domain_is_idle(RK3588PmuState *s, const char *name)
{
    return rk3588_pmu_bus_idle(s, rk3588_pmu_find(name));
}

const char *rk3588_pmu_domain_off_without_idle(RK3588PmuState *s)
{
    for (int i = 0; i < ARRAY_SIZE(rk3588_domains); i++) {
        const RK3588PowerDomain *d = &rk3588_domains[i];

        if (d->req && rk3588_pmu_domain_off(s, d) &&
            !rk3588_pmu_bus_idle(s, d)) {
            return d->name;
        }
    }
    return NULL;
}

static uint64_t rk3588_pmu_read(void *opaque, hwaddr offset, unsigned size)
{
    RK3588PmuState *s = opaque;
    uint32_t val = 0;
    int i;

    switch (offset) {
    case PMU_BUS_IDLE_ACK:
    case PMU_BUS_IDLE_ST:
        for (i = 0; i < ARRAY_SIZE(rk3588_domains); i++) {
            const RK3588PowerDomain *d = &rk3588_domains[i];

            if (rk3588_pmu_bus_idle(s, d)) {
                val |= d->idle;
            }
        }
        break;
    case PMU_PWR_GATE_ST:
        for (i = 0; i < ARRAY_SIZE(rk3588_domains); i++) {
            if (rk3588_pmu_domain_off(s, &rk3588_domains[i])) {
                val |= rk3588_domains[i].status;
            }
        }
        break;
    case PMU_MEM_CHAIN_ST0:
    case PMU_MEM_CHAIN_ST0 + 4:
        for (i = 0; i < ARRAY_SIZE(rk3588_domains); i++) {
            const RK3588PowerDomain *d = &rk3588_domains[i];

            if (d->mem_offset == offset - PMU_MEM_CHAIN_ST0 &&
                !rk3588_pmu_domain_off(s, d)) {
                val |= d->mem_status;
            }
        }
        break;
    case PMU_MEM_PWR_GATE_ST0:
    case PMU_MEM_PWR_GATE_ST0 + 4:
        for (i = 0; i < ARRAY_SIZE(rk3588_domains); i++) {
            const RK3588PowerDomain *d = &rk3588_domains[i];

            if (d->mem_offset == offset - PMU_MEM_PWR_GATE_ST0 &&
                rk3588_pmu_mem_off(s, d)) {
                val |= d->mem_status;
            }
        }
        break;
    case PMU_BISR_ST:
        for (i = 0; i < ARRAY_SIZE(rk3588_domains); i++) {
            if (!rk3588_pmu_domain_off(s, &rk3588_domains[i])) {
                val |= rk3588_domains[i].repair_status;
            }
        }
        break;
    default:
        val = s->regs[offset / 4];
        break;
    }

    trace_rk3588_pmu_read(offset, val);
    return val;
}

static void rk3588_pmu_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    RK3588PmuState *s = opaque;
    uint32_t old = s->regs[offset / 4];

    trace_rk3588_pmu_write(offset, value);
    s->regs[offset / 4] = rockchip_hiword_update(old, value);

    if (offset == PMU_PWR_GATE_CON0 || offset == PMU_PWR_GATE_CON0 + 4) {
        uint32_t changed = old ^ s->regs[offset / 4];

        for (int i = 0; i < ARRAY_SIZE(rk3588_domains); i++) {
            const RK3588PowerDomain *d = &rk3588_domains[i];

            if (d->pwr_offset == offset - PMU_PWR_GATE_CON0 &&
                (changed & d->pwr)) {
                trace_rk3588_pmu_domain(d->name,
                                        rk3588_pmu_domain_off(s, d) ?
                                        "off" : "on");
            }
        }
    }
}

static const MemoryRegionOps rk3588_pmu_ops = {
    .read = rk3588_pmu_read,
    .write = rk3588_pmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rk3588_pmu_reset_hold(Object *obj, ResetType type)
{
    RK3588PmuState *s = RK3588_PMU(obj);

    /* All domains are powered and none of the buses is idle. */
    memset(s->regs, 0, sizeof(s->regs));
}

static void rk3588_pmu_init(Object *obj)
{
    RK3588PmuState *s = RK3588_PMU(obj);

    memory_region_init_io(&s->iomem, obj, &rk3588_pmu_ops, s, TYPE_RK3588_PMU,
                          RK3588_PMU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription rk3588_pmu_vmstate = {
    .name = TYPE_RK3588_PMU,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RK3588PmuState, RK3588_PMU_SIZE / 4),
        VMSTATE_END_OF_LIST()
    },
};

static void rk3588_pmu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = rk3588_pmu_reset_hold;
    dc->vmsd = &rk3588_pmu_vmstate;
    dc->desc = "Rockchip RK3588 Power Management Unit";
}

static const TypeInfo rk3588_pmu_types[] = {
    {
        .name = TYPE_RK3588_PMU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RK3588PmuState),
        .instance_init = rk3588_pmu_init,
        .class_init = rk3588_pmu_class_init,
    },
};

DEFINE_TYPES(rk3588_pmu_types)
