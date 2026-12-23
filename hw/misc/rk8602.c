/*
 * Rockchip RK8602/RK8603 I2C voltage regulator
 *
 * Registers hold what was written, the voltage has no effect.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qom/object.h"

#define TYPE_RK8602 "rk8602"
OBJECT_DECLARE_SIMPLE_TYPE(RK8602State, RK8602)

#define RK8602_ID1          0x03
#define RK8602_ID2          0x04
#define RK8602_VSEL0        0x06
#define RK8602_VSEL1        0x07
#define RK8602_NUM_REGS     0x10

struct RK8602State {
    I2CSlave parent_obj;

    uint8_t regs[RK8602_NUM_REGS];
    uint8_t reg;
    bool reg_valid;
};

static int rk8602_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        RK8602(i2c)->reg_valid = false;
    }
    return 0;
}

static int rk8602_send(I2CSlave *i2c, uint8_t data)
{
    RK8602State *s = RK8602(i2c);

    if (!s->reg_valid) {
        s->reg = data;
        s->reg_valid = true;
        return 0;
    }
    if (s->reg < RK8602_NUM_REGS && s->reg != RK8602_ID1 &&
        s->reg != RK8602_ID2) {
        s->regs[s->reg] = data;
    }
    s->reg++;
    return 0;
}

static uint8_t rk8602_recv(I2CSlave *i2c)
{
    RK8602State *s = RK8602(i2c);
    uint8_t reg = s->reg++;

    return reg < RK8602_NUM_REGS ? s->regs[reg] : 0;
}

static void rk8602_reset_enter(Object *obj, ResetType type)
{
    RK8602State *s = RK8602(obj);

    memset(s->regs, 0, sizeof(s->regs));
    /* Both regulator modes enabled */
    s->regs[0x00] = 0x80;
    s->regs[0x01] = 0x80;
    s->regs[RK8602_ID1] = 0x8a;
    /* 500 mV + 48 * 6.25 mV = 800 mV */
    s->regs[RK8602_VSEL0] = 48;
    s->regs[RK8602_VSEL1] = 48;
    s->reg = 0;
    s->reg_valid = false;
}

static const VMStateDescription rk8602_vmstate = {
    .name = TYPE_RK8602,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, RK8602State),
        VMSTATE_UINT8_ARRAY(regs, RK8602State, RK8602_NUM_REGS),
        VMSTATE_UINT8(reg, RK8602State),
        VMSTATE_BOOL(reg_valid, RK8602State),
        VMSTATE_END_OF_LIST()
    },
};

static void rk8602_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = rk8602_event;
    k->send = rk8602_send;
    k->recv = rk8602_recv;
    rc->phases.enter = rk8602_reset_enter;
    dc->vmsd = &rk8602_vmstate;
    dc->desc = "Rockchip RK8602 voltage regulator";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo rk8602_types[] = {
    {
        .name = TYPE_RK8602,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(RK8602State),
        .class_init = rk8602_class_init,
    },
};

DEFINE_TYPES(rk8602_types)
