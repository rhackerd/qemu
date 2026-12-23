/*
 * Rockchip 64-bit down counting timer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_TIMER_ROCKCHIP_TIMER_H
#define HW_TIMER_ROCKCHIP_TIMER_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_ROCKCHIP_TIMER "rockchip-timer"
OBJECT_DECLARE_SIMPLE_TYPE(RockchipTimerState, ROCKCHIP_TIMER)

struct RockchipTimerState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer timer;

    uint64_t load;
    uint32_t control;
    uint32_t int_status;
    /* Virtual time at which the counter was at the load value */
    int64_t start_ns;
};

#endif
