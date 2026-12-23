/*
 * DesignWare Cores eMMC host controller with Rockchip extensions
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SD_ROCKCHIP_DWCMSHC_H
#define HW_SD_ROCKCHIP_DWCMSHC_H

#include "hw/core/sysbus.h"
#include "hw/sd/sdhci.h"
#include "qom/object.h"

#define TYPE_ROCKCHIP_DWCMSHC "rockchip-dwcmshc"
OBJECT_DECLARE_SIMPLE_TYPE(RockchipDwcmshcState, ROCKCHIP_DWCMSHC)

#define ROCKCHIP_DWCMSHC_SIZE       0x10000
/* Vendor specific registers follow the standard ones */
#define ROCKCHIP_DWCMSHC_EXT_BASE   0x100
#define ROCKCHIP_DWCMSHC_EXT_REGS   ((0x900 - ROCKCHIP_DWCMSHC_EXT_BASE) / 4)

struct RockchipDwcmshcState {
    SysBusDevice parent_obj;

    MemoryRegion container;
    MemoryRegion pointers;
    MemoryRegion ext;
    SDHCIState sdhci;

    uint32_t regs[ROCKCHIP_DWCMSHC_EXT_REGS];
};

#endif
