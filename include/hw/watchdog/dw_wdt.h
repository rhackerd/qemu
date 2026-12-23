/*
 * Synopsys DesignWare watchdog timer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_WATCHDOG_DW_WDT_H
#define HW_WATCHDOG_DW_WDT_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_DW_WDT "dw-wdt"
OBJECT_DECLARE_SIMPLE_TYPE(DwWdtState, DW_WDT)

struct DwWdtState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer timer;

    uint32_t clock_frequency;

    uint32_t control;
    uint32_t timeout_range;
    uint32_t int_status;
    int64_t expires_ns;
};

#endif
