/*
 * Rockchip RK3588 SoC
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_RK3588_H
#define HW_ARM_RK3588_H

#include "hw/core/sysbus.h"
#include "hw/arm/smmuv3.h"
#include "hw/cpu/cluster.h"
#include "hw/core/or-irq.h"
#include "hw/display/dw_hdmi_qp.h"
#include "hw/display/rk3588_vop2.h"
#include "hw/gpio/rockchip_gpio.h"
#include "hw/i2c/rk3x_i2c.h"
#include "hw/intc/arm_gicv3_common.h"
#include "hw/intc/arm_gicv3_its_common.h"
#include "hw/misc/rk3588_rng.h"
#include "hw/misc/rk3588_sysctl.h"
#include "hw/misc/rk3588_usbdp_phy.h"
#include "hw/pci-host/rk3588_pcie.h"
#include "hw/sd/dw_mshc.h"
#include "hw/sd/rockchip_dwcmshc.h"
#include "hw/ssi/rockchip_spi.h"
#include "hw/timer/rockchip_timer.h"
#include "hw/usb/hcd-dwc3.h"
#include "hw/usb/hcd-ehci.h"
#include "hw/usb/hcd-ohci.h"
#include "hw/watchdog/dw_wdt.h"
#include "qom/object.h"
#include "target/arm/cpu.h"

#define TYPE_RK3588 "rk3588"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588State, RK3588)

/* DRAM below the peripherals, the rest continues at 4 GiB */
#define RK3588_LOW_RAM_SIZE     0xf0000000ULL
#define RK3588_HIGH_RAM_BASE    0x100000000ULL
#define RK3588_MAX_RAM_SIZE     (32 * GiB)

enum {
    RK3588_NUM_LITTLE_CPUS = 4,
    RK3588_NUM_BIG_CPUS = 4,
    RK3588_NUM_CPUS = RK3588_NUM_LITTLE_CPUS + RK3588_NUM_BIG_CPUS,
    RK3588_NUM_DMACS = 3,
    RK3588_NUM_GPIOS = 5,
    RK3588_NUM_I2CS = 9,
    RK3588_NUM_GRFS = 18,
    RK3588_NUM_HDPTX_PHYS = 2,
    RK3588_NUM_ITS = 2,
    RK3588_NUM_PCIES = 5,
    RK3588_NUM_SPIS = 5,
    RK3588_NUM_UARTS = 10,
    RK3588_NUM_USB2_HOSTS = 2,
    RK3588_NUM_USB3S = 2,
    /* Shared peripheral interrupts */
    RK3588_NUM_SPI_IRQS = 480,
};

/* PCI Express controllers, in the order of their addresses */
enum {
    RK3588_PCIE3X4,
    RK3588_PCIE3X2,
    RK3588_PCIE2X1L0,
    RK3588_PCIE2X1L1,
    RK3588_PCIE2X1L2,
};

struct RK3588State {
    SysBusDevice parent_obj;

    CPUClusterState little_cluster;
    CPUClusterState big_cluster;
    ARMCPU cpu[RK3588_NUM_CPUS];
    GICv3State gic;
    GICv3ITSState its[RK3588_NUM_ITS];

    RK3588CruState cru;
    RK3588PmuState pmu;
    RK3588ScmiState scmi;
    RockchipGrfState grf[RK3588_NUM_GRFS];
    RockchipGpioState gpio[RK3588_NUM_GPIOS];
    RockchipSpiState spi[RK3588_NUM_SPIS];
    DwMshcState sdmmc;
    RockchipDwcmshcState emmc;
    RockchipTimerState timer;
    Rk3xI2CState i2c[RK3588_NUM_I2CS];
    DwWdtState wdt;
    RK3588RngState rng;
    RK3588Vop2State vop;
    RockchipIommuState vop_mmu[RK3588_VOP2_NUM_AXI];
    OrIRQState vop_irq;
    DwHdmiQpState hdmi0;
    RK3588HdptxPhyState hdptx_phy[RK3588_NUM_HDPTX_PHYS];
    EHCISysBusState ehci[RK3588_NUM_USB2_HOSTS];
    OHCISysBusState ohci[RK3588_NUM_USB2_HOSTS];
    USBDWC3 usb3[RK3588_NUM_USB3S];
    RK3588UsbdpPhyState usbdp_phy[RK3588_NUM_USB3S];
    RK3588PcieHostState pcie[RK3588_NUM_PCIES];
    SMMUv3State pcie_smmu;
    DeviceState *dmac[RK3588_NUM_DMACS];
    MemoryRegion dmac_id[RK3588_NUM_DMACS];
    OrIRQState dmac_irq[RK3588_NUM_DMACS];

    MemoryRegion sram1;
    MemoryRegion sram2;
};

#endif
