/*
 * Rockchip RK3588 Video Output Processor (VOP2) and its IOMMU
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_RK3588_VOP2_H
#define HW_DISPLAY_RK3588_VOP2_H

#include "hw/core/sysbus.h"
#include "system/memory.h"
#include "ui/console.h"
#include "qom/object.h"

#define TYPE_ROCKCHIP_IOMMU "rockchip-iommu"
OBJECT_DECLARE_SIMPLE_TYPE(RockchipIommuState, ROCKCHIP_IOMMU)

#define TYPE_ROCKCHIP_IOMMU_MEMORY_REGION "rockchip-iommu-memory-region"

/* One MMU instance. The translated address space is the region "dma". */
struct RockchipIommuState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    IOMMUMemoryRegion dma;
    qemu_irq irq;

    uint32_t dte_addr;
    uint32_t status;
    uint32_t fault_addr;
    uint32_t int_raw;
    uint32_t int_mask;
    uint32_t auto_gating;
};

#define TYPE_RK3588_VOP2 "rk3588-vop2"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588Vop2State, RK3588_VOP2)

#define RK3588_VOP2_NUM_VPS     4
#define RK3588_VOP2_NUM_WINS    8
#define RK3588_VOP2_NUM_AXI     2
#define RK3588_VOP2_SIZE        0x4200

/*
 * Properties:
 * + "dma0", "dma1": memory regions the two AXI ports read from
 *
 * The QEMU console shows whatever video port is routed to HDMI0.
 */
struct RK3588Vop2State {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *dma_mr[RK3588_VOP2_NUM_AXI];
    AddressSpace dma_as[RK3588_VOP2_NUM_AXI];
    QEMUTimer *vsync;
    QemuConsole *con;
    qemu_irq irq;

    uint32_t regs[RK3588_VOP2_SIZE / 4];
    /* What the hardware works with: a copy taken at the start of a frame */
    uint32_t active[RK3588_VOP2_SIZE / 4];
    uint32_t cfg_pending;
    uint32_t int_en[RK3588_VOP2_NUM_VPS];
    uint32_t int_raw[RK3588_VOP2_NUM_VPS];
};

#endif
