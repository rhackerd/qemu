/*
 * Rockchip RK3588 USB 3 / DisplayPort combo PHY
 *
 * Register storage in which all PLLs and receivers are always locked.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/misc/rk3588_usbdp_phy.h"
#include "migration/vmstate.h"

#define PMA_BASE                0x8000
#define CMN_ANA_LCPLL_DONE      (PMA_BASE + 0x350)
#define   LCPLL_LOCK_AFC            (3 << 6)
#define CMN_ANA_ROPLL_DONE      (PMA_BASE + 0x354)
#define   ROPLL_LOCK_AFC            (3 << 0)
#define TRSV_LN0_RX_CDR_DONE    (PMA_BASE + 0xb84)
#define TRSV_LN2_RX_CDR_DONE    (PMA_BASE + 0x1b84)
#define   RX_CDR_LOCK               (1 << 0)

static uint64_t rk3588_usbdp_phy_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    RK3588UsbdpPhyState *s = opaque;
    uint32_t val = s->regs[offset / 4];

    switch (offset) {
    case CMN_ANA_LCPLL_DONE:
        return val | LCPLL_LOCK_AFC;
    case CMN_ANA_ROPLL_DONE:
        return val | ROPLL_LOCK_AFC;
    case TRSV_LN0_RX_CDR_DONE:
    case TRSV_LN2_RX_CDR_DONE:
        return val | RX_CDR_LOCK;
    default:
        return val;
    }
}

static void rk3588_usbdp_phy_write(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size)
{
    RK3588UsbdpPhyState *s = opaque;

    s->regs[offset / 4] = value;
}

static const MemoryRegionOps rk3588_usbdp_phy_ops = {
    .read = rk3588_usbdp_phy_read,
    .write = rk3588_usbdp_phy_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rk3588_usbdp_phy_reset_hold(Object *obj, ResetType type)
{
    RK3588UsbdpPhyState *s = RK3588_USBDP_PHY(obj);

    memset(s->regs, 0, sizeof(s->regs));
}

static void rk3588_usbdp_phy_init(Object *obj)
{
    RK3588UsbdpPhyState *s = RK3588_USBDP_PHY(obj);

    memory_region_init_io(&s->iomem, obj, &rk3588_usbdp_phy_ops, s,
                          TYPE_RK3588_USBDP_PHY, RK3588_USBDP_PHY_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription rk3588_usbdp_phy_vmstate = {
    .name = TYPE_RK3588_USBDP_PHY,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RK3588UsbdpPhyState,
                             RK3588_USBDP_PHY_SIZE / 4),
        VMSTATE_END_OF_LIST()
    },
};

static void rk3588_usbdp_phy_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = rk3588_usbdp_phy_reset_hold;
    dc->vmsd = &rk3588_usbdp_phy_vmstate;
    dc->desc = "Rockchip RK3588 USB 3 / DisplayPort PHY";
}

static const TypeInfo rk3588_usbdp_phy_types[] = {
    {
        .name = TYPE_RK3588_USBDP_PHY,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RK3588UsbdpPhyState),
        .instance_init = rk3588_usbdp_phy_init,
        .class_init = rk3588_usbdp_phy_class_init,
    },
};

DEFINE_TYPES(rk3588_usbdp_phy_types)
