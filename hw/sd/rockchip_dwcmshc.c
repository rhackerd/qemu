/*
 * DesignWare Cores eMMC host controller with Rockchip extensions
 *
 * A standard SDHCI with vendor registers. Command queueing is not supported.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/sd/rockchip_dwcmshc.h"
#include "migration/vmstate.h"

/* Pointers to the two vendor areas, 16 bits each */
#define DWCMSHC_VENDOR_PTRS     0xe8
#define DWCMSHC_VENDOR_AREA1    0x500
#define DWCMSHC_VENDOR_AREA2    0x180

#define EMMC_DLL_CTRL           0x800
#define   DLL_CTRL_START            (1 << 0)
#define EMMC_DLL_STATUS0        0x840
#define   DLL_STATUS0_LOCKED        (1 << 8)

/*
 * 200 MHz base clock, 8-bit bus, ADMA2 and SDMA with 32-bit addresses, high
 * speed, 3.3 V and 1.8 V, 1 MHz * 24 timeout clock, SDR50, SDR104 and DDR50
 */
#define DWCMSHC_CAPAREG         0x00000007056cc898ULL

static uint64_t dwcmshc_pointers_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    return extract32(DWCMSHC_VENDOR_AREA1 | (DWCMSHC_VENDOR_AREA2 << 16),
                     offset * 8, size * 8);
}

static void dwcmshc_pointers_write(void *opaque, hwaddr offset,
                                   uint64_t value, unsigned size)
{
    /* read-only */
}

static const MemoryRegionOps dwcmshc_pointers_ops = {
    .read = dwcmshc_pointers_read,
    .write = dwcmshc_pointers_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t dwcmshc_ext_read(void *opaque, hwaddr offset, unsigned size)
{
    RockchipDwcmshcState *s = opaque;

    switch (offset + ROCKCHIP_DWCMSHC_EXT_BASE) {
    case EMMC_DLL_STATUS0:
        return s->regs[(EMMC_DLL_CTRL - ROCKCHIP_DWCMSHC_EXT_BASE) / 4] &
               DLL_CTRL_START ? DLL_STATUS0_LOCKED : 0;
    default:
        return s->regs[offset / 4];
    }
}

static void dwcmshc_ext_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    RockchipDwcmshcState *s = opaque;

    s->regs[offset / 4] = value;
}

static const MemoryRegionOps dwcmshc_ext_ops = {
    .read = dwcmshc_ext_read,
    .write = dwcmshc_ext_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void dwcmshc_reset_hold(Object *obj, ResetType type)
{
    RockchipDwcmshcState *s = ROCKCHIP_DWCMSHC(obj);

    memset(s->regs, 0, sizeof(s->regs));
}

static void dwcmshc_realize(DeviceState *dev, Error **errp)
{
    RockchipDwcmshcState *s = ROCKCHIP_DWCMSHC(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    SysBusDevice *sdhci = SYS_BUS_DEVICE(&s->sdhci);

    qdev_prop_set_uint8(DEVICE(sdhci), "sd-spec-version", 3);
    qdev_prop_set_uint64(DEVICE(sdhci), "capareg", DWCMSHC_CAPAREG);
    if (!sysbus_realize(sdhci, errp)) {
        return;
    }

    memory_region_init(&s->container, OBJECT(s), TYPE_ROCKCHIP_DWCMSHC,
                       ROCKCHIP_DWCMSHC_SIZE);
    memory_region_add_subregion(&s->container, 0,
                                sysbus_mmio_get_region(sdhci, 0));
    memory_region_init_io(&s->pointers, OBJECT(s), &dwcmshc_pointers_ops, s,
                          "vendor-pointers", 4);
    memory_region_add_subregion_overlap(&s->container, DWCMSHC_VENDOR_PTRS,
                                        &s->pointers, 1);
    memory_region_init_io(&s->ext, OBJECT(s), &dwcmshc_ext_ops, s,
                          "vendor-registers", sizeof(s->regs));
    memory_region_add_subregion_overlap(&s->container,
                                        ROCKCHIP_DWCMSHC_EXT_BASE, &s->ext, 1);

    sysbus_init_mmio(sbd, &s->container);
    sysbus_pass_irq(sbd, sdhci);
}

static void dwcmshc_init(Object *obj)
{
    RockchipDwcmshcState *s = ROCKCHIP_DWCMSHC(obj);

    object_initialize_child(obj, "sdhci", &s->sdhci, TYPE_SYSBUS_SDHCI);
}

static const VMStateDescription dwcmshc_vmstate = {
    .name = TYPE_ROCKCHIP_DWCMSHC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RockchipDwcmshcState,
                             ROCKCHIP_DWCMSHC_EXT_REGS),
        VMSTATE_END_OF_LIST()
    },
};

static void dwcmshc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = dwcmshc_reset_hold;
    dc->realize = dwcmshc_realize;
    dc->vmsd = &dwcmshc_vmstate;
    dc->desc = "DesignWare eMMC host controller (Rockchip)";
}

static const TypeInfo dwcmshc_types[] = {
    {
        .name = TYPE_ROCKCHIP_DWCMSHC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RockchipDwcmshcState),
        .instance_init = dwcmshc_init,
        .class_init = dwcmshc_class_init,
    },
};

DEFINE_TYPES(dwcmshc_types)
