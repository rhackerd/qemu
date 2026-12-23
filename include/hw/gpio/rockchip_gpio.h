/*
 * Rockchip GPIO bank, version 2
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_GPIO_ROCKCHIP_GPIO_H
#define HW_GPIO_ROCKCHIP_GPIO_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_ROCKCHIP_GPIO "rockchip-gpio"
OBJECT_DECLARE_SIMPLE_TYPE(RockchipGpioState, ROCKCHIP_GPIO)

#define ROCKCHIP_GPIO_PINS      32
#define ROCKCHIP_GPIO_SIZE      0x100

/*
 * Unnamed GPIO inputs: level driven into the pins from outside. Pins that
 * nobody drives read as high.
 * Unnamed GPIO outputs: level of the pins that are configured as outputs.
 */
struct RockchipGpioState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    qemu_irq out[ROCKCHIP_GPIO_PINS];

    uint32_t dr;
    uint32_t ddr;
    uint32_t int_en;
    uint32_t int_mask;
    uint32_t int_type;
    uint32_t int_polarity;
    uint32_t int_bothedge;
    uint32_t debounce;
    uint32_t dbclk_div_en;
    uint32_t dbclk_div_con;
    uint32_t edge_status;
    uint32_t in_level;
    uint32_t pin_level;
};

#endif
