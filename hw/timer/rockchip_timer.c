/*
 * Rockchip 64-bit down counting timer (RK3288 and later)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/timer/rockchip_timer.h"
#include "migration/vmstate.h"

#define TIMER_LOAD_COUNT0       0x00
#define TIMER_LOAD_COUNT1       0x04
#define TIMER_CURRENT_VALUE0    0x08
#define TIMER_CURRENT_VALUE1    0x0c
#define TIMER_CONTROL           0x10
#define   CONTROL_ENABLE            (1 << 0)
#define   CONTROL_USER_DEFINED      (1 << 1)
#define   CONTROL_INT_UNMASK        (1 << 2)
#define TIMER_INT_STATUS        0x18

#define ROCKCHIP_TIMER_SIZE     0x20
#define ROCKCHIP_TIMER_FREQ     24000000

/* Keeps a zero load value from raising interrupts back to back */
#define MIN_PERIOD_NS           1000

static int64_t rockchip_timer_period_ns(RockchipTimerState *s)
{
    uint64_t max = muldiv64(INT64_MAX / 2, ROCKCHIP_TIMER_FREQ,
                            NANOSECONDS_PER_SECOND);

    return MAX(muldiv64(MIN(s->load, max), NANOSECONDS_PER_SECOND,
                        ROCKCHIP_TIMER_FREQ), MIN_PERIOD_NS);
}

static uint64_t rockchip_timer_value(RockchipTimerState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t ticks;

    if (!(s->control & CONTROL_ENABLE)) {
        return s->load;
    }
    ticks = muldiv64(now - s->start_ns, ROCKCHIP_TIMER_FREQ,
                     NANOSECONDS_PER_SECOND);
    return ticks >= s->load ? 0 : s->load - ticks;
}

static void rockchip_timer_update_irq(RockchipTimerState *s)
{
    qemu_set_irq(s->irq, s->int_status && (s->control & CONTROL_INT_UNMASK));
}

static void rockchip_timer_start(RockchipTimerState *s, int64_t start_ns)
{
    s->start_ns = start_ns;
    timer_mod(&s->timer, start_ns + rockchip_timer_period_ns(s));
}

static void rockchip_timer_expire(void *opaque)
{
    RockchipTimerState *s = opaque;

    s->int_status = 1;
    rockchip_timer_update_irq(s);

    /* In free running mode the counter starts over. */
    if (!(s->control & CONTROL_USER_DEFINED)) {
        rockchip_timer_start(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static uint64_t rockchip_timer_read(void *opaque, hwaddr offset, unsigned size)
{
    RockchipTimerState *s = opaque;

    switch (offset) {
    case TIMER_LOAD_COUNT0:
        return extract64(s->load, 0, 32);
    case TIMER_LOAD_COUNT1:
        return extract64(s->load, 32, 32);
    case TIMER_CURRENT_VALUE0:
        return extract64(rockchip_timer_value(s), 0, 32);
    case TIMER_CURRENT_VALUE1:
        return extract64(rockchip_timer_value(s), 32, 32);
    case TIMER_CONTROL:
        return s->control;
    case TIMER_INT_STATUS:
        return s->int_status;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%" HWADDR_PRIx "\n",
                      __func__, offset);
        return 0;
    }
}

static void rockchip_timer_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    RockchipTimerState *s = opaque;
    uint32_t old;

    switch (offset) {
    case TIMER_LOAD_COUNT0:
        s->load = deposit64(s->load, 0, 32, value);
        break;
    case TIMER_LOAD_COUNT1:
        s->load = deposit64(s->load, 32, 32, value);
        break;
    case TIMER_CONTROL:
        old = s->control;
        s->control = value & 0xf;
        if (!(value & CONTROL_ENABLE)) {
            timer_del(&s->timer);
        } else if (!(old & CONTROL_ENABLE)) {
            rockchip_timer_start(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
        rockchip_timer_update_irq(s);
        break;
    case TIMER_INT_STATUS:
        if (value & 1) {
            s->int_status = 0;
            rockchip_timer_update_irq(s);
        }
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%" HWADDR_PRIx "\n",
                      __func__, offset);
        break;
    }
}

static const MemoryRegionOps rockchip_timer_ops = {
    .read = rockchip_timer_read,
    .write = rockchip_timer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rockchip_timer_reset_enter(Object *obj, ResetType type)
{
    RockchipTimerState *s = ROCKCHIP_TIMER(obj);

    timer_del(&s->timer);
    s->load = 0;
    s->control = 0;
    s->int_status = 0;
    s->start_ns = 0;
}

static void rockchip_timer_reset_hold(Object *obj, ResetType type)
{
    rockchip_timer_update_irq(ROCKCHIP_TIMER(obj));
}

static void rockchip_timer_init(Object *obj)
{
    RockchipTimerState *s = ROCKCHIP_TIMER(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &rockchip_timer_ops, s,
                          TYPE_ROCKCHIP_TIMER, ROCKCHIP_TIMER_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    timer_init_ns(&s->timer, QEMU_CLOCK_VIRTUAL, rockchip_timer_expire, s);
}

static void rockchip_timer_finalize(Object *obj)
{
    timer_del(&ROCKCHIP_TIMER(obj)->timer);
}

static const VMStateDescription rockchip_timer_vmstate = {
    .name = TYPE_ROCKCHIP_TIMER,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER(timer, RockchipTimerState),
        VMSTATE_UINT64(load, RockchipTimerState),
        VMSTATE_UINT32(control, RockchipTimerState),
        VMSTATE_UINT32(int_status, RockchipTimerState),
        VMSTATE_INT64(start_ns, RockchipTimerState),
        VMSTATE_END_OF_LIST()
    },
};

static void rockchip_timer_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = rockchip_timer_reset_enter;
    rc->phases.hold = rockchip_timer_reset_hold;
    dc->vmsd = &rockchip_timer_vmstate;
    dc->desc = "Rockchip timer";
}

static const TypeInfo rockchip_timer_types[] = {
    {
        .name = TYPE_ROCKCHIP_TIMER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RockchipTimerState),
        .instance_init = rockchip_timer_init,
        .instance_finalize = rockchip_timer_finalize,
        .class_init = rockchip_timer_class_init,
    },
};

DEFINE_TYPES(rockchip_timer_types)
