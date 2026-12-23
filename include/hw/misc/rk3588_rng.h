/*
 * Rockchip RK3588 true random number generator
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RK3588_RNG_H
#define HW_MISC_RK3588_RNG_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_RK3588_RNG "rk3588-rng"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588RngState, RK3588_RNG)

#define RK3588_RNG_SIZE     0x200

struct RK3588RngState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t mode;
    uint32_t ie;
    uint32_t istat;
    uint32_t auto_rqsts;
    uint32_t rand[8];
};

#endif
