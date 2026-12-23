/*
 * Rockchip RK3588 PCI Express host controller
 *
 * A Synopsys DesignWare core with "unrolled" address translation registers
 * and Rockchip's client registers next to it. Message signalled interrupts
 * are plain memory writes which end up in the GIC's ITS.
 *
 * Endpoint mode, the DMA engine and the system, power management, message and
 * error interrupts are not modelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/rk3588_sysctl.h"
#include "hw/pci-host/rk3588_pcie.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_port.h"
#include "migration/vmstate.h"

#define PCI_VENDOR_ID_ROCKCHIP      0x1d87

/* Core registers, the first 4 KiB are the root port's configuration space */
#define DBI_ATU_VIEWPORT            0x900
#define DBI_ATU_BASE                0x300000
#define   ATU_WINDOW_SHIFT              9
#define   ATU_INBOUND                   0x100
/* Windows are aligned to 64 KiB */
#define   ATU_ALIGN_MASK                0xffff

/* Registers of a translation window, as indices */
#define ATU_CTRL1                   0
#define   ATU_TYPE_MASK                 0x1f
#define   ATU_TYPE_MEM                  0
#define   ATU_TYPE_IO                   2
#define   ATU_TYPE_CFG0                 4
#define   ATU_TYPE_CFG1                 5
#define ATU_CTRL2                   1
#define   ATU_ENABLE                    BIT(31)
#define   ATU_CFG_SHIFT                 BIT(28)
#define ATU_LOWER_BASE              2
#define ATU_UPPER_BASE              3
#define ATU_LIMIT                   4
#define ATU_LOWER_TARGET            5
#define ATU_UPPER_TARGET            6
#define ATU_UPPER_LIMIT             8

/* Client registers */
#define CLIENT_GENERAL_CON          0x000
#define   CLIENT_LTSSM_ENABLE           BIT(2)
#define CLIENT_INTR_STATUS_LEGACY   0x008
#define CLIENT_INTR_MASK_LEGACY     0x01c
#define CLIENT_LTSSM_STATUS         0x300
#define   LTSSM_L0                      0x11
#define   LTSSM_LINK_UP                 (3 << 16)

static PCIBus *rk3588_pcie_downstream_bus(RK3588PcieHostState *s)
{
    return pci_bridge_get_sec_bus(PCI_BRIDGE(&s->root_port));
}

static bool rk3588_pcie_link_up(RK3588PcieHostState *s)
{
    PCIBus *bus = rk3588_pcie_downstream_bus(s);

    if (!(s->client[CLIENT_GENERAL_CON / 4] & CLIENT_LTSSM_ENABLE)) {
        return false;
    }
    for (int i = 0; i < ARRAY_SIZE(bus->devices); i++) {
        if (bus->devices[i]) {
            return true;
        }
    }
    return false;
}

static void rk3588_pcie_update_irq(RK3588PcieHostState *s)
{
    qemu_set_irq(s->irq, (s->intx_level &
                          ~s->client[CLIENT_INTR_MASK_LEGACY / 4]) != 0);
}

static void rk3588_pcie_set_intx(void *opaque, int pin, int level)
{
    RK3588PcieHostState *s = opaque;

    s->intx_level = deposit32(s->intx_level, pin, 1, !!level);
    rk3588_pcie_update_irq(s);
}

/* Configuration accesses through a translation window */

static PCIDevice *rk3588_pcie_cfg_device(RK3588PcieWindow *w, hwaddr addr)
{
    RK3588PcieHostState *s = w->host;
    uint32_t target = w->regs[ATU_LOWER_TARGET];
    uint16_t bdf;

    if (w->regs[ATU_CTRL2] & ATU_CFG_SHIFT) {
        bdf = (target >> 16) + (addr >> 12);
    } else {
        bdf = target >> 16;
    }

    if (!rk3588_pcie_link_up(s)) {
        return NULL;
    }
    return pci_find_device(PCI_HOST_BRIDGE(s)->bus, PCI_BUS_NUM(bdf),
                           PCI_BDF_TO_DEVFN(bdf));
}

static uint64_t rk3588_pcie_cfg_read(void *opaque, hwaddr addr, unsigned size)
{
    PCIDevice *dev = rk3588_pcie_cfg_device(opaque, addr);

    if (!dev) {
        return MAKE_64BIT_MASK(0, size * 8);
    }
    return pci_host_config_read_common(dev, addr & 0xfff,
                                       pci_config_size(dev), size);
}

static void rk3588_pcie_cfg_write(void *opaque, hwaddr addr, uint64_t value,
                                  unsigned size)
{
    PCIDevice *dev = rk3588_pcie_cfg_device(opaque, addr);

    if (dev) {
        pci_host_config_write_common(dev, addr & 0xfff, pci_config_size(dev),
                                     value, size);
    }
}

static const MemoryRegionOps rk3588_pcie_cfg_ops = {
    .read = rk3588_pcie_cfg_read,
    .write = rk3588_pcie_cfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void rk3588_pcie_update_window(RK3588PcieWindow *w)
{
    uint64_t base = deposit64(w->regs[ATU_LOWER_BASE], 32, 32,
                              w->regs[ATU_UPPER_BASE]);
    uint64_t target = deposit64(w->regs[ATU_LOWER_TARGET], 32, 32,
                                w->regs[ATU_UPPER_TARGET]);
    /* The upper half of the limit register is optional */
    uint64_t limit = deposit64(w->regs[ATU_LIMIT], 32, 32,
                               MAX(w->regs[ATU_UPPER_LIMIT],
                                   w->regs[ATU_UPPER_BASE]));
    MemoryRegion *mr = NULL;

    memory_region_transaction_begin();
    memory_region_set_enabled(&w->mem, false);
    memory_region_set_enabled(&w->io, false);
    memory_region_set_enabled(&w->cfg, false);

    if ((w->regs[ATU_CTRL2] & ATU_ENABLE) && limit > base) {
        switch (w->regs[ATU_CTRL1] & ATU_TYPE_MASK) {
        case ATU_TYPE_MEM:
            mr = &w->mem;
            memory_region_set_alias_offset(mr, target);
            break;
        case ATU_TYPE_IO:
            mr = &w->io;
            memory_region_set_alias_offset(mr, target);
            break;
        case ATU_TYPE_CFG0:
        case ATU_TYPE_CFG1:
            mr = &w->cfg;
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "%s: transaction type %u\n", __func__,
                          w->regs[ATU_CTRL1] & ATU_TYPE_MASK);
            break;
        }
    }
    if (mr) {
        memory_region_set_size(mr, limit - base + 1);
        memory_region_set_address(mr, base);
        memory_region_set_enabled(mr, true);
    }
    memory_region_transaction_commit();
}

/* Core registers */

static uint32_t *rk3588_pcie_atu_reg(RK3588PcieHostState *s, hwaddr offset,
                                     RK3588PcieWindow **window)
{
    unsigned n = (offset - DBI_ATU_BASE) >> ATU_WINDOW_SHIFT;
    unsigned reg = (offset & (ATU_INBOUND - 1)) / 4;

    *window = NULL;
    if (n >= RK3588_PCIE_NUM_WINDOWS || reg >= RK3588_PCIE_ATU_NUM_REGS) {
        return NULL;
    }
    if (offset & ATU_INBOUND) {
        return &s->inbound[n][reg];
    }
    *window = &s->outbound[n];
    return &s->outbound[n].regs[reg];
}

static uint64_t rk3588_pcie_dbi_read(void *opaque, hwaddr offset, unsigned size)
{
    RK3588PcieHostState *s = opaque;
    PCIDevice *port = PCI_DEVICE(&s->root_port);

    if (offset >= DBI_ATU_BASE) {
        RK3588PcieWindow *window;
        uint32_t *reg = rk3588_pcie_atu_reg(s, offset, &window);

        return reg ? extract32(*reg, (offset & 3) * 8, size * 8) : 0;
    }
    if (offset >= DBI_ATU_VIEWPORT && offset < DBI_ATU_VIEWPORT + 4) {
        /* Tells that the translation registers are not banked */
        return MAKE_64BIT_MASK(0, size * 8);
    }
    if (offset < pci_config_size(port)) {
        return pci_host_config_read_common(port, offset, pci_config_size(port),
                                           size);
    }
    return 0;
}

static void rk3588_pcie_dbi_write(void *opaque, hwaddr offset, uint64_t value,
                                  unsigned size)
{
    RK3588PcieHostState *s = opaque;
    PCIDevice *port = PCI_DEVICE(&s->root_port);

    if (offset >= DBI_ATU_BASE) {
        RK3588PcieWindow *window;
        uint32_t *reg = rk3588_pcie_atu_reg(s, offset, &window);

        if (!reg) {
            return;
        }
        *reg = deposit32(*reg, (offset & 3) * 8, size * 8, value);
        switch ((offset & (ATU_INBOUND - 1)) / 4) {
        case ATU_LOWER_BASE:
        case ATU_LOWER_TARGET:
            *reg &= ~ATU_ALIGN_MASK;
            break;
        case ATU_LIMIT:
            *reg |= ATU_ALIGN_MASK;
            break;
        }
        if (window) {
            rk3588_pcie_update_window(window);
        }
    } else if (offset < pci_config_size(port)) {
        pci_host_config_write_common(port, offset, pci_config_size(port),
                                     value, size);
    }
}

static const MemoryRegionOps rk3588_pcie_dbi_ops = {
    .read = rk3588_pcie_dbi_read,
    .write = rk3588_pcie_dbi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* Client registers */

static uint64_t rk3588_pcie_apb_read(void *opaque, hwaddr offset, unsigned size)
{
    RK3588PcieHostState *s = opaque;

    switch (offset) {
    case CLIENT_INTR_STATUS_LEGACY:
        return s->intx_level;
    case CLIENT_LTSSM_STATUS:
        return rk3588_pcie_link_up(s) ? LTSSM_LINK_UP | LTSSM_L0 : 0;
    default:
        return s->client[offset / 4];
    }
}

static void rk3588_pcie_apb_write(void *opaque, hwaddr offset, uint64_t value,
                                  unsigned size)
{
    RK3588PcieHostState *s = opaque;
    uint32_t *reg = &s->client[offset / 4];

    switch (offset) {
    case 0x004 ... 0x018:
        /* Interrupt status, there is nothing to clear */
        break;
    default:
        *reg = rockchip_hiword_update(*reg, value);
        break;
    }
    if (offset == CLIENT_INTR_MASK_LEGACY) {
        rk3588_pcie_update_irq(s);
    }
}

static const MemoryRegionOps rk3588_pcie_apb_ops = {
    .read = rk3588_pcie_apb_read,
    .write = rk3588_pcie_apb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* Host bridge */

static void rk3588_pcie_host_reset_hold(Object *obj, ResetType type)
{
    RK3588PcieHostState *s = RK3588_PCIE_HOST(obj);

    memset(s->client, 0, sizeof(s->client));
    memset(s->inbound, 0, sizeof(s->inbound));
    for (int i = 0; i < RK3588_PCIE_NUM_WINDOWS; i++) {
        memset(s->outbound[i].regs, 0, sizeof(s->outbound[i].regs));
        rk3588_pcie_update_window(&s->outbound[i]);
    }
}

static const char *rk3588_pcie_root_bus_path(PCIHostState *host, PCIBus *bus)
{
    return RK3588_PCIE_HOST(host)->bus_name;
}

static void rk3588_pcie_host_realize(DeviceState *dev, Error **errp)
{
    RK3588PcieHostState *s = RK3588_PCIE_HOST(dev);
    PCIHostState *pci = PCI_HOST_BRIDGE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    g_autofree char *root_name = NULL;

    if (!s->bus_name) {
        error_setg(errp, "property 'bus-name' is not set");
        return;
    }

    memory_region_init_io(&s->dbi, OBJECT(s), &rk3588_pcie_dbi_ops, s,
                          "rk3588-pcie-dbi", RK3588_PCIE_DBI_SIZE);
    sysbus_init_mmio(sbd, &s->dbi);
    memory_region_init_io(&s->apb, OBJECT(s), &rk3588_pcie_apb_ops, s,
                          "rk3588-pcie-apb", RK3588_PCIE_APB_SIZE);
    sysbus_init_mmio(sbd, &s->apb);
    sysbus_init_irq(sbd, &s->irq);

    memory_region_init(&s->pci_mem, OBJECT(s), "rk3588-pcie-mem", UINT64_MAX);
    memory_region_init(&s->pci_io, OBJECT(s), "rk3588-pcie-io", 4 * GiB);

    root_name = g_strdup_printf("%s-root", s->bus_name);
    pci->bus = pci_register_root_bus(dev, root_name, rk3588_pcie_set_intx,
                                     pci_swizzle_map_irq_fn, s, &s->pci_mem,
                                     &s->pci_io, 0, PCI_NUM_PINS,
                                     TYPE_RK3588_PCIE_ROOT_BUS);
    pci->bus->flags |= PCI_BUS_EXTENDED_CONFIG_SPACE;

    PCI_BRIDGE(&s->root_port)->bus_name = s->bus_name;
    if (!qdev_realize(DEVICE(&s->root_port), BUS(pci->bus), errp)) {
        return;
    }

    for (int i = 0; i < RK3588_PCIE_NUM_WINDOWS; i++) {
        RK3588PcieWindow *w = &s->outbound[i];
        MemoryRegion *mrs[] = { &w->mem, &w->io, &w->cfg };

        w->host = s;
        memory_region_init_alias(&w->mem, OBJECT(s), "rk3588-pcie-window-mem",
                                 &s->pci_mem, 0, 4);
        memory_region_init_alias(&w->io, OBJECT(s), "rk3588-pcie-window-io",
                                 &s->pci_io, 0, 4);
        memory_region_init_io(&w->cfg, OBJECT(s), &rk3588_pcie_cfg_ops, w,
                              "rk3588-pcie-window-cfg", 4);
        for (int j = 0; j < ARRAY_SIZE(mrs); j++) {
            memory_region_set_enabled(mrs[j], false);
            memory_region_add_subregion(get_system_memory(), 0, mrs[j]);
        }
    }
}

static void rk3588_pcie_host_init(Object *obj)
{
    RK3588PcieHostState *s = RK3588_PCIE_HOST(obj);

    object_initialize_child(obj, "root-port", &s->root_port,
                            TYPE_RK3588_PCIE_ROOT_PORT);
    qdev_prop_set_int32(DEVICE(&s->root_port), "addr", PCI_DEVFN(0, 0));
    qdev_prop_set_bit(DEVICE(&s->root_port), "multifunction", false);
}

static int rk3588_pcie_host_post_load(void *opaque, int version_id)
{
    RK3588PcieHostState *s = opaque;

    for (int i = 0; i < RK3588_PCIE_NUM_WINDOWS; i++) {
        rk3588_pcie_update_window(&s->outbound[i]);
    }
    return 0;
}

static const VMStateDescription rk3588_pcie_window_vmstate = {
    .name = "rk3588-pcie-window",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RK3588PcieWindow, RK3588_PCIE_ATU_NUM_REGS),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription rk3588_pcie_host_vmstate = {
    .name = TYPE_RK3588_PCIE_HOST,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = rk3588_pcie_host_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(outbound, RK3588PcieHostState,
                             RK3588_PCIE_NUM_WINDOWS, 1,
                             rk3588_pcie_window_vmstate, RK3588PcieWindow),
        VMSTATE_UINT32_2DARRAY(inbound, RK3588PcieHostState,
                               RK3588_PCIE_NUM_WINDOWS,
                               RK3588_PCIE_ATU_NUM_REGS),
        VMSTATE_UINT32_ARRAY(client, RK3588PcieHostState,
                             RK3588_PCIE_APB_SIZE / 4),
        VMSTATE_UINT32(intx_level, RK3588PcieHostState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property rk3588_pcie_host_properties[] = {
    DEFINE_PROP_STRING("bus-name", RK3588PcieHostState, bus_name),
};

static void rk3588_pcie_host_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    PCIHostBridgeClass *hc = PCI_HOST_BRIDGE_CLASS(klass);

    hc->root_bus_path = rk3588_pcie_root_bus_path;
    rc->phases.hold = rk3588_pcie_host_reset_hold;
    dc->realize = rk3588_pcie_host_realize;
    dc->vmsd = &rk3588_pcie_host_vmstate;
    dc->desc = "Rockchip RK3588 PCI Express host";
    dc->fw_name = "pci";
    device_class_set_props(dc, rk3588_pcie_host_properties);
}

/* Root port */

static void rk3588_pcie_root_port_realize(PCIDevice *dev, Error **errp)
{
    pci_config_set_interrupt_pin(dev->config, 1);
    pci_bridge_initfn(dev, TYPE_PCIE_BUS);
    pcie_port_init_reg(dev);
    if (pcie_cap_init(dev, 0x70, PCI_EXP_TYPE_ROOT_PORT, 0, errp) < 0) {
        pci_bridge_exitfn(dev);
    }
}

static const VMStateDescription rk3588_pcie_root_port_vmstate = {
    .name = TYPE_RK3588_PCIE_ROOT_PORT,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj.parent_obj, RK3588PcieRootPort),
        VMSTATE_END_OF_LIST()
    },
};

static void rk3588_pcie_root_port_class_init(ObjectClass *klass,
                                             const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);

    pc->vendor_id = PCI_VENDOR_ID_ROCKCHIP;
    pc->device_id = 0x3588;
    pc->revision = 1;
    pc->class_id = PCI_CLASS_BRIDGE_PCI;
    pc->realize = rk3588_pcie_root_port_realize;
    pc->exit = pci_bridge_exitfn;
    pc->config_write = pci_bridge_write_config;
    device_class_set_legacy_reset(dc, pci_bridge_reset);
    dc->vmsd = &rk3588_pcie_root_port_vmstate;
    dc->desc = "Rockchip RK3588 PCI Express root port";
    /* Part of the host controller */
    dc->user_creatable = false;
}

/* Root bus */

/*
 * All controllers share one PCI domain. Requester IDs, which the SMMU and the
 * ITS look at, contain the bus number that software gave to the root bus.
 */
static int rk3588_pcie_root_bus_num(PCIBus *bus)
{
    PCIDevice *port = bus->devices[0];

    return port ? port->config[PCI_PRIMARY_BUS] : 0;
}

static void rk3588_pcie_root_bus_class_init(ObjectClass *klass,
                                            const void *data)
{
    BusClass *bc = BUS_CLASS(klass);
    PCIBusClass *pbc = PCI_BUS_CLASS(klass);

    /* Only the root port */
    bc->max_dev = 1;
    pbc->bus_num = rk3588_pcie_root_bus_num;
}

static const TypeInfo rk3588_pcie_types[] = {
    {
        .name = TYPE_RK3588_PCIE_ROOT_BUS,
        .parent = TYPE_PCIE_BUS,
        .class_init = rk3588_pcie_root_bus_class_init,
    }, {
        .name = TYPE_RK3588_PCIE_ROOT_PORT,
        .parent = TYPE_PCI_BRIDGE,
        .instance_size = sizeof(RK3588PcieRootPort),
        .class_init = rk3588_pcie_root_port_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_PCIE_DEVICE },
            { }
        },
    }, {
        .name = TYPE_RK3588_PCIE_HOST,
        .parent = TYPE_PCI_HOST_BRIDGE,
        .instance_size = sizeof(RK3588PcieHostState),
        .instance_init = rk3588_pcie_host_init,
        .class_init = rk3588_pcie_host_class_init,
    },
};

DEFINE_TYPES(rk3588_pcie_types)
