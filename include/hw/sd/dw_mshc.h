/*
 * Synopsys DesignWare Mobile Storage Host Controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SD_DW_MSHC_H
#define HW_SD_DW_MSHC_H

#include "hw/core/sysbus.h"
#include "hw/sd/sd.h"
#include "qom/object.h"

#define TYPE_DW_MSHC "dw-mshc"
OBJECT_DECLARE_SIMPLE_TYPE(DwMshcState, DW_MSHC)

#define DW_MSHC_SIZE        0x4000
#define DW_MSHC_NUM_REGS    (0x200 / 4)

struct DwMshcState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    SDBus sdbus;
    qemu_irq irq;

    uint32_t fifo_depth;

    uint32_t regs[DW_MSHC_NUM_REGS];
    /* Bytes left in the current data transfer */
    uint32_t remaining;
    uint32_t transferred;
    bool data_active;
    bool data_write;
    bool auto_stop;
};

#endif
