/*
 * Rockchip IOMMU, version 2 (40-bit physical addresses)
 *
 * Two level page tables with 1024 entries each map 32-bit addresses in 4 KiB
 * pages.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/core/irq.h"
#include "hw/display/rk3588_vop2.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "trace.h"

#define MMU_DTE_ADDR        0x00
#define MMU_STATUS          0x04
#define   STATUS_PAGING         (1 << 0)
#define   STATUS_FAULT          (1 << 1)
#define   STATUS_STALL          (1 << 2)
#define   STATUS_IDLE           (1 << 3)
#define   STATUS_REPLAY_EMPTY   (1 << 4)
#define   STATUS_FAULT_WRITE    (1 << 5)
#define MMU_COMMAND         0x08
#define   CMD_ENABLE_PAGING     0
#define   CMD_DISABLE_PAGING    1
#define   CMD_ENABLE_STALL      2
#define   CMD_DISABLE_STALL     3
#define   CMD_ZAP_CACHE         4
#define   CMD_FAULT_DONE        5
#define   CMD_FORCE_RESET       6
#define MMU_FAULT_ADDR      0x0c
#define MMU_ZAP_ONE_LINE    0x10
#define MMU_INT_RAWSTAT     0x14
#define MMU_INT_CLEAR       0x18
#define MMU_INT_MASK        0x1c
#define MMU_INT_STATUS      0x20
#define   INT_PAGE_FAULT        (1 << 0)
#define   INT_BUS_ERROR         (1 << 1)
#define MMU_AUTO_GATING     0x24

#define MMU_SIZE            0x100

#define ENTRY_VALID         (1 << 0)
#define ENTRY_READABLE      (1 << 1)
#define ENTRY_WRITABLE      (1 << 2)

/* Bits [39:32] of the address are kept, nibble swapped, in bits [11:4] */
static uint64_t rockchip_iommu_entry_addr(uint32_t entry)
{
    return (entry & 0xfffff000) |
           ((uint64_t)extract32(entry, 8, 4) << 32) |
           ((uint64_t)extract32(entry, 4, 4) << 36);
}

static void rockchip_iommu_update_irq(RockchipIommuState *s)
{
    qemu_set_irq(s->irq, !!(s->int_raw & s->int_mask));
}

static bool rockchip_iommu_load(RockchipIommuState *s, uint32_t table,
                                uint32_t index, uint32_t *entry)
{
    uint64_t addr = rockchip_iommu_entry_addr(table) + index * 4;

    if (ldl_le_dma(&address_space_memory, addr, entry,
                   MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        s->int_raw |= INT_BUS_ERROR;
        return false;
    }
    return *entry & ENTRY_VALID;
}

static IOMMUTLBEntry rockchip_iommu_translate(IOMMUMemoryRegion *iommu,
                                              hwaddr addr,
                                              IOMMUAccessFlags flag,
                                              int iommu_idx)
{
    RockchipIommuState *s = container_of(iommu, RockchipIommuState, dma);
    IOMMUTLBEntry ret = {
        .target_as = &address_space_memory,
        .iova = addr & ~0xfffULL,
        .translated_addr = addr & ~0xfffULL,
        .addr_mask = 0xfff,
        .perm = IOMMU_RW,
    };
    uint32_t dte, pte;

    if (!(s->status & STATUS_PAGING)) {
        return ret;
    }

    ret.perm = IOMMU_NONE;
    if (rockchip_iommu_load(s, s->dte_addr, extract64(addr, 22, 10), &dte) &&
        rockchip_iommu_load(s, dte, extract64(addr, 12, 10), &pte)) {
        ret.translated_addr = rockchip_iommu_entry_addr(pte);
        ret.perm = IOMMU_ACCESS_FLAG(pte & ENTRY_READABLE,
                                     pte & ENTRY_WRITABLE);
    }

    if ((flag & ~ret.perm) && !(s->status & STATUS_FAULT)) {
        trace_rockchip_iommu_fault(addr, flag);
        s->fault_addr = addr;
        s->status |= STATUS_FAULT;
        s->status = flag & IOMMU_WO ? s->status | STATUS_FAULT_WRITE :
                                      s->status & ~STATUS_FAULT_WRITE;
        s->int_raw |= INT_PAGE_FAULT;
        rockchip_iommu_update_irq(s);
    }
    return ret;
}

static void rockchip_iommu_do_reset(RockchipIommuState *s)
{
    s->dte_addr = 0;
    s->status = STATUS_IDLE | STATUS_REPLAY_EMPTY;
    s->fault_addr = 0;
    s->int_raw = 0;
    s->int_mask = 0;
    s->auto_gating = 0x3;
}

static uint64_t rockchip_iommu_read(void *opaque, hwaddr offset, unsigned size)
{
    RockchipIommuState *s = opaque;

    switch (offset) {
    case MMU_DTE_ADDR:
        return s->dte_addr;
    case MMU_STATUS:
        return s->status;
    case MMU_FAULT_ADDR:
        return s->fault_addr;
    case MMU_INT_RAWSTAT:
        return s->int_raw;
    case MMU_INT_MASK:
        return s->int_mask;
    case MMU_INT_STATUS:
        return s->int_raw & s->int_mask;
    case MMU_AUTO_GATING:
        return s->auto_gating;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%" HWADDR_PRIx "\n",
                      __func__, offset);
        return 0;
    }
}

static void rockchip_iommu_command(RockchipIommuState *s, uint32_t command)
{
    switch (command) {
    case CMD_ENABLE_PAGING:
        s->status |= STATUS_PAGING;
        break;
    case CMD_DISABLE_PAGING:
        s->status &= ~STATUS_PAGING;
        break;
    case CMD_ENABLE_STALL:
        s->status |= STATUS_STALL;
        break;
    case CMD_DISABLE_STALL:
        s->status &= ~STATUS_STALL;
        break;
    case CMD_ZAP_CACHE:
        /* Nothing is cached */
        break;
    case CMD_FAULT_DONE:
        s->status &= ~STATUS_FAULT;
        break;
    case CMD_FORCE_RESET:
        rockchip_iommu_do_reset(s);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad command %u\n",
                      __func__, command);
        break;
    }
}

static void rockchip_iommu_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    RockchipIommuState *s = opaque;

    switch (offset) {
    case MMU_DTE_ADDR:
        s->dte_addr = value;
        break;
    case MMU_COMMAND:
        rockchip_iommu_command(s, value);
        break;
    case MMU_ZAP_ONE_LINE:
        break;
    case MMU_INT_CLEAR:
        s->int_raw &= ~value;
        break;
    case MMU_INT_MASK:
        s->int_mask = value & (INT_PAGE_FAULT | INT_BUS_ERROR);
        break;
    case MMU_AUTO_GATING:
        s->auto_gating = value;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%" HWADDR_PRIx "\n",
                      __func__, offset);
        break;
    }
    rockchip_iommu_update_irq(s);
}

static const MemoryRegionOps rockchip_iommu_ops = {
    .read = rockchip_iommu_read,
    .write = rockchip_iommu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rockchip_iommu_reset_enter(Object *obj, ResetType type)
{
    rockchip_iommu_do_reset(ROCKCHIP_IOMMU(obj));
}

static void rockchip_iommu_reset_hold(Object *obj, ResetType type)
{
    rockchip_iommu_update_irq(ROCKCHIP_IOMMU(obj));
}

static void rockchip_iommu_init(Object *obj)
{
    RockchipIommuState *s = ROCKCHIP_IOMMU(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &rockchip_iommu_ops, s,
                          TYPE_ROCKCHIP_IOMMU, MMU_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    memory_region_init_iommu(&s->dma, sizeof(s->dma),
                             TYPE_ROCKCHIP_IOMMU_MEMORY_REGION, obj,
                             "rockchip-iommu-dma", 4 * GiB);
}

static const VMStateDescription rockchip_iommu_vmstate = {
    .name = TYPE_ROCKCHIP_IOMMU,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(dte_addr, RockchipIommuState),
        VMSTATE_UINT32(status, RockchipIommuState),
        VMSTATE_UINT32(fault_addr, RockchipIommuState),
        VMSTATE_UINT32(int_raw, RockchipIommuState),
        VMSTATE_UINT32(int_mask, RockchipIommuState),
        VMSTATE_UINT32(auto_gating, RockchipIommuState),
        VMSTATE_END_OF_LIST()
    },
};

static void rockchip_iommu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = rockchip_iommu_reset_enter;
    rc->phases.hold = rockchip_iommu_reset_hold;
    dc->vmsd = &rockchip_iommu_vmstate;
    dc->desc = "Rockchip IOMMU";
}

static void rockchip_iommu_mr_class_init(ObjectClass *klass, const void *data)
{
    IOMMU_MEMORY_REGION_CLASS(klass)->translate = rockchip_iommu_translate;
}

static const TypeInfo rockchip_iommu_types[] = {
    {
        .name = TYPE_ROCKCHIP_IOMMU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RockchipIommuState),
        .instance_init = rockchip_iommu_init,
        .class_init = rockchip_iommu_class_init,
    }, {
        .name = TYPE_ROCKCHIP_IOMMU_MEMORY_REGION,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = rockchip_iommu_mr_class_init,
    },
};

DEFINE_TYPES(rockchip_iommu_types)
