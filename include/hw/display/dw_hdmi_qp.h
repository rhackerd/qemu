/*
 * Synopsys DesignWare HDMI QP transmitter and the RK3588 HDMI PHY
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_DW_HDMI_QP_H
#define HW_DISPLAY_DW_HDMI_QP_H

#include "hw/core/sysbus.h"
#include "hw/display/i2c-ddc.h"
#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_DW_HDMI_QP "dw-hdmi-qp"
OBJECT_DECLARE_SIMPLE_TYPE(DwHdmiQpState, DW_HDMI_QP)

#define DW_HDMI_QP_SIZE     0x20000

/* Register storage plus the DDC controller, which reads a monitor's EDID */
struct DwHdmiQpState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    I2CBus *bus;
    I2CDDCState ddc;
    qemu_irq irq;

    uint32_t regs[DW_HDMI_QP_SIZE / 4];
};

#define TYPE_RK3588_HDPTX_PHY "rk3588-hdptx-phy"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588HdptxPhyState, RK3588_HDPTX_PHY)

#define RK3588_HDPTX_PHY_SIZE   0x2000
#define RK3588_HDPTX_GRF_SIZE   0x100

/* MMIO region 0 is the PHY, region 1 its general register file */
struct RK3588HdptxPhyState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion grf_iomem;

    uint32_t regs[RK3588_HDPTX_PHY_SIZE / 4];
    uint32_t grf[RK3588_HDPTX_GRF_SIZE / 4];
};

#endif
