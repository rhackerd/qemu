/*
 * Rockchip RK3588 HDMI/eDP combo PHY
 *
 * Register storage, and a status register which follows the enable bits.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/display/dw_hdmi_qp.h"
#include "hw/misc/rk3588_sysctl.h"
#include "migration/vmstate.h"

#define R_GRF_CON0          (0x00 / 4)
#define   CON0_PLL_EN           (1 << 7)
#define   CON0_BIAS_EN          (1 << 6)
#define   CON0_BGR_EN           (1 << 5)
#define R_GRF_STATUS        (0x80 / 4)
#define   STATUS_PLL_LOCK       (1 << 3)
#define   STATUS_CLK_READY      (1 << 2)
#define   STATUS_PHY_READY      (1 << 1)
#define   STATUS_SB_READY       (1 << 0)

static uint64_t hdptx_phy_read(void *opaque, hwaddr offset, unsigned size)
{
    RK3588HdptxPhyState *s = opaque;

    return s->regs[offset / 4];
}

static void hdptx_phy_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    RK3588HdptxPhyState *s = opaque;

    s->regs[offset / 4] = value;
}

static const MemoryRegionOps hdptx_phy_ops = {
    .read = hdptx_phy_read,
    .write = hdptx_phy_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t hdptx_grf_read(void *opaque, hwaddr offset, unsigned size)
{
    RK3588HdptxPhyState *s = opaque;
    uint32_t con0 = s->grf[R_GRF_CON0];
    uint32_t val = 0;

    if (offset / 4 != R_GRF_STATUS) {
        return s->grf[offset / 4];
    }
    if ((con0 & CON0_BIAS_EN) && (con0 & CON0_BGR_EN)) {
        val |= STATUS_SB_READY;
        if (con0 & CON0_PLL_EN) {
            val |= STATUS_PLL_LOCK | STATUS_CLK_READY | STATUS_PHY_READY;
        }
    }
    return val;
}

static void hdptx_grf_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    RK3588HdptxPhyState *s = opaque;

    s->grf[offset / 4] = rockchip_hiword_update(s->grf[offset / 4], value);
}

static const MemoryRegionOps hdptx_grf_ops = {
    .read = hdptx_grf_read,
    .write = hdptx_grf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void hdptx_phy_reset_hold(Object *obj, ResetType type)
{
    RK3588HdptxPhyState *s = RK3588_HDPTX_PHY(obj);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->grf, 0, sizeof(s->grf));
}

static void hdptx_phy_init(Object *obj)
{
    RK3588HdptxPhyState *s = RK3588_HDPTX_PHY(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &hdptx_phy_ops, s,
                          TYPE_RK3588_HDPTX_PHY, RK3588_HDPTX_PHY_SIZE);
    memory_region_init_io(&s->grf_iomem, obj, &hdptx_grf_ops, s,
                          TYPE_RK3588_HDPTX_PHY "-grf", RK3588_HDPTX_GRF_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_mmio(sbd, &s->grf_iomem);
}

static const VMStateDescription hdptx_phy_vmstate = {
    .name = TYPE_RK3588_HDPTX_PHY,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RK3588HdptxPhyState,
                             RK3588_HDPTX_PHY_SIZE / 4),
        VMSTATE_UINT32_ARRAY(grf, RK3588HdptxPhyState,
                             RK3588_HDPTX_GRF_SIZE / 4),
        VMSTATE_END_OF_LIST()
    },
};

static void hdptx_phy_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = hdptx_phy_reset_hold;
    dc->vmsd = &hdptx_phy_vmstate;
    dc->desc = "Rockchip RK3588 HDMI/eDP PHY";
}

static const TypeInfo hdptx_phy_types[] = {
    {
        .name = TYPE_RK3588_HDPTX_PHY,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RK3588HdptxPhyState),
        .instance_init = hdptx_phy_init,
        .class_init = hdptx_phy_class_init,
    },
};

DEFINE_TYPES(hdptx_phy_types)
