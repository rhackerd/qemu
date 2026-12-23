/*
 * Rockchip RK806 power management IC, SPI interface
 *
 * Registers hold what was written. Voltages and enables have no effect.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "system/runstate.h"
#include "trace.h"

#define TYPE_RK806 "rk806"
OBJECT_DECLARE_SIMPLE_TYPE(RK806State, RK806)

#define RK806_POWER_EN0     0x00
#define RK806_POWER_EN5     0x05
#define RK806_CHIP_NAME     0x5a
#define RK806_CHIP_VER      0x5b
#define RK806_SYS_CFG3      0x72
#define   SYS_CFG3_DEV_OFF  (1 << 0)
#define RK806_INT_STS0      0x77
#define RK806_INT_STS1      0x79
#define RK806_NUM_REGS      0x100

#define RK806_CMD_WRITE     (1 << 7)

enum {
    RK806_STATE_CMD,
    RK806_STATE_ADDR_LOW,
    RK806_STATE_ADDR_HIGH,
    RK806_STATE_DATA,
};

struct RK806State {
    SSIPeripheral parent_obj;

    uint8_t regs[RK806_NUM_REGS];
    uint8_t state;
    uint8_t cmd;
    uint16_t addr;
};

static void rk806_write_reg(RK806State *s, uint16_t addr, uint8_t val)
{
    trace_rk806_write(addr, val);

    if (addr >= RK806_NUM_REGS) {
        return;
    }

    switch (addr) {
    case RK806_POWER_EN0 ... RK806_POWER_EN5:
        /* The upper nibble is the write mask of the lower one. */
        s->regs[addr] = (s->regs[addr] & ~(val >> 4)) | (val & (val >> 4));
        break;
    case RK806_CHIP_NAME:
    case RK806_CHIP_VER:
        break;
    case RK806_SYS_CFG3:
        s->regs[addr] = val & ~SYS_CFG3_DEV_OFF;
        if (val & SYS_CFG3_DEV_OFF) {
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        }
        break;
    case RK806_INT_STS0:
    case RK806_INT_STS1:
        s->regs[addr] &= ~val;
        break;
    default:
        s->regs[addr] = val;
        break;
    }
}

static uint32_t rk806_transfer(SSIPeripheral *dev, uint32_t val)
{
    RK806State *s = RK806(dev);
    uint32_t ret = 0;

    switch (s->state) {
    case RK806_STATE_CMD:
        s->cmd = val;
        s->state = RK806_STATE_ADDR_LOW;
        break;
    case RK806_STATE_ADDR_LOW:
        s->addr = val & 0xff;
        s->state = RK806_STATE_ADDR_HIGH;
        break;
    case RK806_STATE_ADDR_HIGH:
        s->addr |= (val & 0xff) << 8;
        s->state = RK806_STATE_DATA;
        break;
    case RK806_STATE_DATA:
        if (s->cmd & RK806_CMD_WRITE) {
            rk806_write_reg(s, s->addr, val);
        } else {
            ret = s->addr < RK806_NUM_REGS ? s->regs[s->addr] : 0;
            trace_rk806_read(s->addr, ret);
        }
        s->addr++;
        break;
    }

    return ret;
}

static int rk806_set_cs(SSIPeripheral *dev, bool select)
{
    RK806State *s = RK806(dev);

    s->state = RK806_STATE_CMD;
    return 0;
}

static void rk806_reset_enter(Object *obj, ResetType type)
{
    RK806State *s = RK806(obj);

    memset(s->regs, 0, sizeof(s->regs));
    for (int i = RK806_POWER_EN0; i <= RK806_POWER_EN5; i++) {
        s->regs[i] = 0x0f;
    }
    s->regs[RK806_CHIP_NAME] = 0x80;
    s->regs[RK806_CHIP_VER] = 0x60;
    s->state = RK806_STATE_CMD;
    s->cmd = 0;
    s->addr = 0;
}

static void rk806_realize(SSIPeripheral *dev, Error **errp)
{
}

static const VMStateDescription rk806_vmstate = {
    .name = TYPE_RK806,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_SSI_PERIPHERAL(parent_obj, RK806State),
        VMSTATE_UINT8_ARRAY(regs, RK806State, RK806_NUM_REGS),
        VMSTATE_UINT8(state, RK806State),
        VMSTATE_UINT8(cmd, RK806State),
        VMSTATE_UINT16(addr, RK806State),
        VMSTATE_END_OF_LIST()
    },
};

static void rk806_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    k->realize = rk806_realize;
    k->transfer = rk806_transfer;
    k->set_cs = rk806_set_cs;
    k->cs_polarity = SSI_CS_LOW;
    rc->phases.enter = rk806_reset_enter;
    dc->vmsd = &rk806_vmstate;
    dc->desc = "Rockchip RK806 PMIC";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo rk806_types[] = {
    {
        .name = TYPE_RK806,
        .parent = TYPE_SSI_PERIPHERAL,
        .instance_size = sizeof(RK806State),
        .class_init = rk806_class_init,
    },
};

DEFINE_TYPES(rk806_types)
