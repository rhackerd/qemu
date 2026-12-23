/*
 * Rockchip General Register File
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/rk3588_sysctl.h"
#include "migration/vmstate.h"

static uint64_t rockchip_grf_read(void *opaque, hwaddr offset, unsigned size)
{
    RockchipGrfState *s = opaque;

    if (s->status_value &&
        (offset == s->status_offset || offset == s->status2_offset)) {
        return s->status_value;
    }
    return s->regs[offset / 4];
}

static void rockchip_grf_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    RockchipGrfState *s = opaque;

    s->regs[offset / 4] = rockchip_hiword_update(s->regs[offset / 4], value);
}

static const MemoryRegionOps rockchip_grf_ops = {
    .read = rockchip_grf_read,
    .write = rockchip_grf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rockchip_grf_reset_hold(Object *obj, ResetType type)
{
    RockchipGrfState *s = ROCKCHIP_GRF(obj);

    memset(s->regs, 0, s->num_regs * sizeof(uint32_t));
}

static void rockchip_grf_realize(DeviceState *dev, Error **errp)
{
    RockchipGrfState *s = ROCKCHIP_GRF(dev);

    if (!s->status2_offset) {
        s->status2_offset = s->status_offset;
    }
    if (!s->size || s->size % 4) {
        error_setg(errp, "invalid register file size %u", s->size);
        return;
    }

    s->num_regs = s->size / 4;
    s->regs = g_new0(uint32_t, s->num_regs);
    memory_region_init_io(&s->iomem, OBJECT(dev), &rockchip_grf_ops, s,
                          TYPE_ROCKCHIP_GRF, s->size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static void rockchip_grf_finalize(Object *obj)
{
    g_free(ROCKCHIP_GRF(obj)->regs);
}

static const VMStateDescription rockchip_grf_vmstate = {
    .name = TYPE_ROCKCHIP_GRF,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_VARRAY_UINT32(regs, RockchipGrfState, num_regs, 1,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    },
};

static const Property rockchip_grf_properties[] = {
    DEFINE_PROP_UINT32("size", RockchipGrfState, size, 0x1000),
    DEFINE_PROP_UINT32("status-offset", RockchipGrfState, status_offset, 0),
    DEFINE_PROP_UINT32("status2-offset", RockchipGrfState, status2_offset, 0),
    DEFINE_PROP_UINT32("status-value", RockchipGrfState, status_value, 0),
};

static void rockchip_grf_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = rockchip_grf_reset_hold;
    dc->realize = rockchip_grf_realize;
    dc->vmsd = &rockchip_grf_vmstate;
    dc->desc = "Rockchip General Register File";
    device_class_set_props(dc, rockchip_grf_properties);
}

static const TypeInfo rockchip_grf_types[] = {
    {
        .name = TYPE_ROCKCHIP_GRF,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RockchipGrfState),
        .instance_finalize = rockchip_grf_finalize,
        .class_init = rockchip_grf_class_init,
    },
};

DEFINE_TYPES(rockchip_grf_types)
