/*
 * Synopsys DesignWare HDMI QP transmitter
 *
 * Only the DDC controller does something, everything else is storage.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/display/dw_hdmi_qp.h"
#include "migration/vmstate.h"
#include "trace.h"

#define R_I2CM_INTERFACE_CONTROL0   (0xf4 / 4)
#define   I2CM_FM_WRITE                 (1 << 1)
#define   I2CM_FM_READ                  (1 << 2)
#define   I2CM_SHORT_READ               (1 << 3)
#define   I2CM_EXT_READ                 (1 << 4)
#define   I2CM_OPS                      0x1e
#define R_I2CM_INTERFACE_CONTROL1   (0xf8 / 4)
#define R_I2CM_WRDATA               (0xfc / 4)
#define R_I2CM_RDDATA               (0x10c / 4)
#define R_MAINUNIT_1_INT_STATUS     (0x3020 / 4)
#define   I2CM_OP_DONE                  (1 << 0)
#define   I2CM_NACK_RCVD                (1 << 2)
#define R_MAINUNIT_1_INT_MASK_N     (0x3024 / 4)
#define R_MAINUNIT_1_INT_CLEAR      (0x3028 / 4)

static void dw_hdmi_qp_update_irq(DwHdmiQpState *s)
{
    qemu_set_irq(s->irq, !!(s->regs[R_MAINUNIT_1_INT_STATUS] &
                            s->regs[R_MAINUNIT_1_INT_MASK_N]));
}

static bool dw_hdmi_qp_ddc(DwHdmiQpState *s, uint32_t op)
{
    uint32_t control = s->regs[R_I2CM_INTERFACE_CONTROL0];
    uint8_t slave = extract32(control, 5, 7);
    uint8_t reg = extract32(control, 12, 8);
    bool ok = false;

    if (op & I2CM_EXT_READ) {
        /* The segment pointer is a device of its own, usually absent */
        uint32_t control1 = s->regs[R_I2CM_INTERFACE_CONTROL1];

        ok = !i2c_start_send(s->bus, extract32(control1, 0, 7)) &&
             !i2c_send(s->bus, extract32(control1, 7, 8));
        if (!ok) {
            goto out;
        }
    }

    ok = !i2c_start_send(s->bus, slave) && !i2c_send(s->bus, reg);
    if (ok && (op & I2CM_FM_WRITE)) {
        ok = !i2c_send(s->bus, s->regs[R_I2CM_WRDATA]);
    } else if (ok) {
        ok = !i2c_start_recv(s->bus, slave);
        if (ok) {
            s->regs[R_I2CM_RDDATA] = i2c_recv(s->bus);
            i2c_nack(s->bus);
        }
    }

out:
    i2c_end_transfer(s->bus);
    trace_dw_hdmi_qp_ddc(slave, reg, op, ok);
    return ok;
}

static uint64_t dw_hdmi_qp_read(void *opaque, hwaddr offset, unsigned size)
{
    DwHdmiQpState *s = opaque;

    return s->regs[offset / 4];
}

static void dw_hdmi_qp_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    DwHdmiQpState *s = opaque;
    uint32_t old = s->regs[offset / 4];

    switch (offset / 4) {
    case R_MAINUNIT_1_INT_STATUS:
        return;
    case R_MAINUNIT_1_INT_CLEAR:
        s->regs[R_MAINUNIT_1_INT_STATUS] &= ~value;
        break;
    case R_I2CM_INTERFACE_CONTROL0:
        s->regs[R_I2CM_INTERFACE_CONTROL0] = value;
        if (value & ~old & I2CM_OPS) {
            /* A failed transfer reports only the missing acknowledge */
            s->regs[R_MAINUNIT_1_INT_STATUS] |=
                dw_hdmi_qp_ddc(s, value & I2CM_OPS) ? I2CM_OP_DONE :
                                                      I2CM_NACK_RCVD;
        }
        break;
    default:
        s->regs[offset / 4] = value;
        break;
    }
    dw_hdmi_qp_update_irq(s);
}

static const MemoryRegionOps dw_hdmi_qp_ops = {
    .read = dw_hdmi_qp_read,
    .write = dw_hdmi_qp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void dw_hdmi_qp_reset_enter(Object *obj, ResetType type)
{
    DwHdmiQpState *s = DW_HDMI_QP(obj);

    memset(s->regs, 0, sizeof(s->regs));
}

static void dw_hdmi_qp_reset_hold(Object *obj, ResetType type)
{
    dw_hdmi_qp_update_irq(DW_HDMI_QP(obj));
}

static void dw_hdmi_qp_realize(DeviceState *dev, Error **errp)
{
    DwHdmiQpState *s = DW_HDMI_QP(dev);

    qdev_realize(DEVICE(&s->ddc), BUS(s->bus), errp);
}

static void dw_hdmi_qp_init(Object *obj)
{
    DwHdmiQpState *s = DW_HDMI_QP(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &dw_hdmi_qp_ops, s,
                          TYPE_DW_HDMI_QP, DW_HDMI_QP_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);

    s->bus = i2c_init_bus(DEVICE(obj), "ddc");
    object_initialize_child(obj, "edid", &s->ddc, TYPE_I2CDDC);
    i2c_slave_set_address(I2C_SLAVE(&s->ddc), 0x50);
}

static const VMStateDescription dw_hdmi_qp_vmstate = {
    .name = TYPE_DW_HDMI_QP,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, DwHdmiQpState, DW_HDMI_QP_SIZE / 4),
        VMSTATE_END_OF_LIST()
    },
};

static void dw_hdmi_qp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = dw_hdmi_qp_reset_enter;
    rc->phases.hold = dw_hdmi_qp_reset_hold;
    dc->realize = dw_hdmi_qp_realize;
    dc->vmsd = &dw_hdmi_qp_vmstate;
    dc->desc = "DesignWare HDMI QP transmitter";
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo dw_hdmi_qp_types[] = {
    {
        .name = TYPE_DW_HDMI_QP,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(DwHdmiQpState),
        .instance_init = dw_hdmi_qp_init,
        .class_init = dw_hdmi_qp_class_init,
    },
};

DEFINE_TYPES(dw_hdmi_qp_types)
