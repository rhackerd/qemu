/*
 * Rockchip RK3588 system control blocks: CRU, PMU, GRF and SCMI firmware
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RK3588_SYSCTL_H
#define HW_MISC_RK3588_SYSCTL_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

/*
 * Most Rockchip system registers are 16 bits wide. The upper half word of a
 * write selects which bits of the lower half word are updated.
 */
static inline uint32_t rockchip_hiword_update(uint32_t old, uint32_t val)
{
    uint32_t mask = val >> 16;

    return (old & ~mask) | (val & mask);
}

/* Clock and reset unit */
#define TYPE_RK3588_CRU "rk3588-cru"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588CruState, RK3588_CRU)

#define RK3588_CRU_SIZE     0x5c000

struct RK3588CruState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[RK3588_CRU_SIZE / 4];
};

/* Power management unit: power domains */
#define TYPE_RK3588_PMU "rk3588-pmu"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588PmuState, RK3588_PMU)

#define RK3588_PMU_SIZE     0x400

struct RK3588PmuState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[RK3588_PMU_SIZE / 4];
};

/* General register file: plain storage with write-mask semantics */
#define TYPE_ROCKCHIP_GRF "rockchip-grf"
OBJECT_DECLARE_SIMPLE_TYPE(RockchipGrfState, ROCKCHIP_GRF)

struct RockchipGrfState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t size;
    uint32_t num_regs;
    uint32_t *regs;
    /* One or two optional read-only registers with a fixed value */
    uint32_t status_offset;
    uint32_t status2_offset;
    uint32_t status_value;
};

/* SCMI server which on real hardware is part of the EL3 firmware */
#define TYPE_RK3588_SCMI "rk3588-scmi"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588ScmiState, RK3588_SCMI)

#define RK3588_SCMI_SMC_ID      0x82000010
#define RK3588_SCMI_SHMEM_ADDR  0x0010f000
#define RK3588_SCMI_SHMEM_SIZE  0x100
#define RK3588_SCMI_NUM_CLOCKS  24
#define RK3588_SCMI_NUM_RESETS  55

struct RK3588ScmiState {
    SysBusDevice parent_obj;

    uint64_t rate[RK3588_SCMI_NUM_CLOCKS];
    uint32_t enabled[RK3588_SCMI_NUM_CLOCKS];
};

/* Process the message which is pending in the shared memory. */
void rk3588_scmi_process(RK3588ScmiState *s);

#endif
