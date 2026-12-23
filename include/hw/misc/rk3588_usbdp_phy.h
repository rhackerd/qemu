/*
 * Rockchip RK3588 USB 3 / DisplayPort combo PHY
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RK3588_USBDP_PHY_H
#define HW_MISC_RK3588_USBDP_PHY_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_RK3588_USBDP_PHY "rk3588-usbdp-phy"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588UsbdpPhyState, RK3588_USBDP_PHY)

#define RK3588_USBDP_PHY_SIZE   0x10000

struct RK3588UsbdpPhyState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[RK3588_USBDP_PHY_SIZE / 4];
};

#endif
