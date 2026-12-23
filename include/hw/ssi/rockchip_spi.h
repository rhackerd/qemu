/*
 * Rockchip SPI controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SSI_ROCKCHIP_SPI_H
#define HW_SSI_ROCKCHIP_SPI_H

#include "hw/core/sysbus.h"
#include "hw/ssi/ssi.h"
#include "qemu/fifo32.h"
#include "qom/object.h"

#define TYPE_ROCKCHIP_SPI "rockchip-spi"
OBJECT_DECLARE_SIMPLE_TYPE(RockchipSpiState, ROCKCHIP_SPI)

#define ROCKCHIP_SPI_FIFO_LEN   64
#define ROCKCHIP_SPI_NUM_CS     2
#define ROCKCHIP_SPI_NUM_REGS   (0x4c / 4)

struct RockchipSpiState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    SSIBus *bus;
    qemu_irq irq;
    qemu_irq cs[ROCKCHIP_SPI_NUM_CS];

    uint32_t regs[ROCKCHIP_SPI_NUM_REGS];
    uint32_t rx_remaining;
    Fifo32 tx_fifo;
    Fifo32 rx_fifo;
};

#endif
