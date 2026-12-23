/*
 * Haoyu HYM8563 I2C real time clock
 *
 * The alarm and the countdown timer are not implemented.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bcd.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "system/rtc.h"

#define TYPE_HYM8563 "hym8563"
OBJECT_DECLARE_SIMPLE_TYPE(HYM8563State, HYM8563)

#define HYM8563_CTL1        0x00
#define   CTL1_STOP             (1 << 5)
#define HYM8563_SEC         0x02
#define HYM8563_MIN         0x03
#define HYM8563_HOUR        0x04
#define HYM8563_DAY         0x05
#define HYM8563_WEEKDAY     0x06
#define HYM8563_MONTH       0x07
#define   MONTH_CENTURY         (1 << 7)
#define HYM8563_YEAR        0x08
#define HYM8563_NUM_REGS    0x10

struct HYM8563State {
    I2CSlave parent_obj;

    uint8_t regs[HYM8563_NUM_REGS];
    uint8_t reg;
    bool reg_valid;
    bool time_written;
    int64_t offset;
};

static void hym8563_capture_time(HYM8563State *s)
{
    struct tm now;

    /* While the clock is stopped, the registers hold what was written. */
    if (s->regs[HYM8563_CTL1] & CTL1_STOP) {
        return;
    }
    qemu_get_timedate(&now, s->offset);
    s->regs[HYM8563_SEC] = to_bcd(now.tm_sec);
    s->regs[HYM8563_MIN] = to_bcd(now.tm_min);
    s->regs[HYM8563_HOUR] = to_bcd(now.tm_hour);
    s->regs[HYM8563_DAY] = to_bcd(now.tm_mday);
    s->regs[HYM8563_WEEKDAY] = now.tm_wday;
    s->regs[HYM8563_MONTH] = to_bcd(now.tm_mon + 1);
    s->regs[HYM8563_YEAR] = to_bcd(now.tm_year % 100);
}

static void hym8563_apply_time(HYM8563State *s)
{
    struct tm now = {
        .tm_sec = from_bcd(s->regs[HYM8563_SEC] & 0x7f),
        .tm_min = from_bcd(s->regs[HYM8563_MIN] & 0x7f),
        .tm_hour = from_bcd(s->regs[HYM8563_HOUR] & 0x3f),
        .tm_mday = from_bcd(s->regs[HYM8563_DAY] & 0x3f),
        .tm_wday = s->regs[HYM8563_WEEKDAY] & 0x07,
        .tm_mon = from_bcd(s->regs[HYM8563_MONTH] & 0x1f) - 1,
        .tm_year = from_bcd(s->regs[HYM8563_YEAR]) + 100,
    };

    s->offset = qemu_timedate_diff(&now);
}

static int hym8563_event(I2CSlave *i2c, enum i2c_event event)
{
    HYM8563State *s = HYM8563(i2c);

    switch (event) {
    case I2C_START_SEND:
        s->reg_valid = false;
        /* fall through */
    case I2C_START_RECV:
        hym8563_capture_time(s);
        break;
    case I2C_FINISH:
        if (s->time_written && !(s->regs[HYM8563_CTL1] & CTL1_STOP)) {
            hym8563_apply_time(s);
            s->time_written = false;
        }
        break;
    default:
        break;
    }
    return 0;
}

static int hym8563_send(I2CSlave *i2c, uint8_t data)
{
    HYM8563State *s = HYM8563(i2c);

    if (!s->reg_valid) {
        s->reg = data % HYM8563_NUM_REGS;
        s->reg_valid = true;
        return 0;
    }
    if (s->reg >= HYM8563_SEC && s->reg <= HYM8563_YEAR) {
        s->time_written = true;
    }
    s->regs[s->reg] = data;
    s->reg = (s->reg + 1) % HYM8563_NUM_REGS;
    return 0;
}

static uint8_t hym8563_recv(I2CSlave *i2c)
{
    HYM8563State *s = HYM8563(i2c);
    uint8_t val = s->regs[s->reg];

    s->reg = (s->reg + 1) % HYM8563_NUM_REGS;
    return val;
}

static void hym8563_reset_enter(Object *obj, ResetType type)
{
    HYM8563State *s = HYM8563(obj);

    /* The battery keeps the time, that is the offset, across resets. */
    memset(s->regs, 0, sizeof(s->regs));
    s->reg = 0;
    s->reg_valid = false;
    s->time_written = false;
}

static const VMStateDescription hym8563_vmstate = {
    .name = TYPE_HYM8563,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, HYM8563State),
        VMSTATE_UINT8_ARRAY(regs, HYM8563State, HYM8563_NUM_REGS),
        VMSTATE_UINT8(reg, HYM8563State),
        VMSTATE_BOOL(reg_valid, HYM8563State),
        VMSTATE_BOOL(time_written, HYM8563State),
        VMSTATE_INT64(offset, HYM8563State),
        VMSTATE_END_OF_LIST()
    },
};

static void hym8563_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = hym8563_event;
    k->send = hym8563_send;
    k->recv = hym8563_recv;
    rc->phases.enter = hym8563_reset_enter;
    dc->vmsd = &hym8563_vmstate;
    dc->desc = "Haoyu HYM8563 real time clock";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo hym8563_types[] = {
    {
        .name = TYPE_HYM8563,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(HYM8563State),
        .class_init = hym8563_class_init,
    },
};

DEFINE_TYPES(hym8563_types)
