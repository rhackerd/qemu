/*
 * Rockchip RK3x I2C controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_I2C_RK3X_I2C_H
#define HW_I2C_RK3X_I2C_H

#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_RK3X_I2C "rk3x-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(Rk3xI2CState, RK3X_I2C)

#define RK3X_I2C_BUF_WORDS  8

struct Rk3xI2CState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    I2CBus *bus;
    qemu_irq irq;

    uint32_t con;
    uint32_t clkdiv;
    uint32_t mrxaddr;
    uint32_t mrxraddr;
    uint32_t mtxcnt;
    uint32_t mrxcnt;
    uint32_t ien;
    uint32_t ipd;
    uint32_t fcnt;
    uint32_t txdata[RK3X_I2C_BUF_WORDS];
    uint32_t rxdata[RK3X_I2C_BUF_WORDS];
    /* The target was addressed since the last start condition */
    bool addressed;
};

#endif
