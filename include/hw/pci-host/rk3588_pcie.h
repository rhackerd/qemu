/*
 * Rockchip RK3588 PCI Express host controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_PCI_HOST_RK3588_PCIE_H
#define HW_PCI_HOST_RK3588_PCIE_H

#include "hw/core/sysbus.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_host.h"
#include "hw/pci/pcie_host.h"
#include "qom/object.h"

#define TYPE_RK3588_PCIE_ROOT_BUS "rk3588-pcie-root-bus"

#define TYPE_RK3588_PCIE_ROOT_PORT "rk3588-pcie-root-port"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588PcieRootPort, RK3588_PCIE_ROOT_PORT)

#define TYPE_RK3588_PCIE_HOST "rk3588-pcie-host"
OBJECT_DECLARE_SIMPLE_TYPE(RK3588PcieHostState, RK3588_PCIE_HOST)

#define RK3588_PCIE_DBI_SIZE        0x400000
#define RK3588_PCIE_APB_SIZE        0x10000
#define RK3588_PCIE_NUM_WINDOWS     8
#define RK3588_PCIE_ATU_NUM_REGS    9

struct RK3588PcieRootPort {
    PCIBridge parent_obj;
};

typedef struct RK3588PcieWindow {
    RK3588PcieHostState *host;
    MemoryRegion mem;
    MemoryRegion io;
    MemoryRegion cfg;
    uint32_t regs[RK3588_PCIE_ATU_NUM_REGS];
} RK3588PcieWindow;

struct RK3588PcieHostState {
    PCIHostState parent_obj;

    RK3588PcieRootPort root_port;
    /* Name of the bus below the root port, where devices are plugged in */
    char *bus_name;

    MemoryRegion dbi;
    MemoryRegion apb;
    MemoryRegion pci_mem;
    MemoryRegion pci_io;
    qemu_irq irq;

    RK3588PcieWindow outbound[RK3588_PCIE_NUM_WINDOWS];
    /* Inbound windows are only stored, all addresses pass unchanged */
    uint32_t inbound[RK3588_PCIE_NUM_WINDOWS][RK3588_PCIE_ATU_NUM_REGS];
    uint32_t client[RK3588_PCIE_APB_SIZE / 4];
    uint32_t intx_level;
};

#endif
