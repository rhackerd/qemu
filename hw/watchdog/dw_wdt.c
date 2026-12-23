/*
 * Synopsys DesignWare watchdog timer with fixed timeout periods
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/watchdog/dw_wdt.h"
#include "migration/vmstate.h"
#include "system/watchdog.h"

#define WDT_CR              0x00
#define   CR_ENABLE             (1 << 0)
#define   CR_RESP_MODE          (1 << 1)
#define WDT_TORR            0x04
#define WDT_CCVR            0x08
#define WDT_CRR             0x0c
#define   CRR_KICK              0x76
#define WDT_STAT            0x10
#define WDT_EOI             0x14
#define WDT_COMP_VERSION    0xf8
#define WDT_COMP_TYPE       0xfc

#define DW_WDT_SIZE         0x100

static uint64_t dw_wdt_ticks_left(DwWdtState *s)
{
    int64_t left = s->expires_ns - qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!(s->control & CR_ENABLE) || left < 0) {
        return 0;
    }
    return muldiv64(left, s->clock_frequency, NANOSECONDS_PER_SECOND);
}

static void dw_wdt_restart(DwWdtState *s)
{
    uint64_t ticks = 1ULL << (16 + extract32(s->timeout_range, 0, 4));

    s->expires_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                    muldiv64(ticks, NANOSECONDS_PER_SECOND,
                             s->clock_frequency);
    timer_mod(&s->timer, s->expires_ns);
}

static void dw_wdt_expire(void *opaque)
{
    DwWdtState *s = opaque;

    if ((s->control & CR_RESP_MODE) && !s->int_status) {
        /* First timeout: interrupt, second one: reset */
        s->int_status = 1;
        qemu_set_irq(s->irq, 1);
        dw_wdt_restart(s);
        return;
    }
    watchdog_perform_action();
}

static uint64_t dw_wdt_read(void *opaque, hwaddr offset, unsigned size)
{
    DwWdtState *s = opaque;

    switch (offset) {
    case WDT_CR:
        return s->control;
    case WDT_TORR:
        return s->timeout_range;
    case WDT_CCVR:
        return dw_wdt_ticks_left(s);
    case WDT_STAT:
        return s->int_status;
    case WDT_EOI:
        s->int_status = 0;
        qemu_set_irq(s->irq, 0);
        return 0;
    case WDT_COMP_VERSION:
        return 0x3131312a;
    case WDT_COMP_TYPE:
        return 0x44570120;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented register 0x%"
                      HWADDR_PRIx "\n", __func__, offset);
        return 0;
    }
}

static void dw_wdt_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    DwWdtState *s = opaque;
    uint32_t old;

    switch (offset) {
    case WDT_CR:
        old = s->control;
        /* Once enabled, only a reset stops the watchdog. */
        s->control = (value & 0x1f) | (old & CR_ENABLE);
        if (value & ~old & CR_ENABLE) {
            dw_wdt_restart(s);
        }
        break;
    case WDT_TORR:
        s->timeout_range = value & 0xff;
        break;
    case WDT_CRR:
        if ((value & 0xff) == CRR_KICK) {
            s->int_status = 0;
            qemu_set_irq(s->irq, 0);
            if (s->control & CR_ENABLE) {
                dw_wdt_restart(s);
            }
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented register 0x%"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    }
}

static const MemoryRegionOps dw_wdt_ops = {
    .read = dw_wdt_read,
    .write = dw_wdt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void dw_wdt_reset_enter(Object *obj, ResetType type)
{
    DwWdtState *s = DW_WDT(obj);

    timer_del(&s->timer);
    s->control = 0;
    s->timeout_range = 0;
    s->int_status = 0;
    s->expires_ns = 0;
}

static void dw_wdt_reset_hold(Object *obj, ResetType type)
{
    qemu_set_irq(DW_WDT(obj)->irq, 0);
}

static void dw_wdt_init(Object *obj)
{
    DwWdtState *s = DW_WDT(obj);

    memory_region_init_io(&s->iomem, obj, &dw_wdt_ops, s, TYPE_DW_WDT,
                          DW_WDT_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    timer_init_ns(&s->timer, QEMU_CLOCK_VIRTUAL, dw_wdt_expire, s);
}

static void dw_wdt_finalize(Object *obj)
{
    timer_del(&DW_WDT(obj)->timer);
}

static const VMStateDescription dw_wdt_vmstate = {
    .name = TYPE_DW_WDT,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER(timer, DwWdtState),
        VMSTATE_UINT32(control, DwWdtState),
        VMSTATE_UINT32(timeout_range, DwWdtState),
        VMSTATE_UINT32(int_status, DwWdtState),
        VMSTATE_INT64(expires_ns, DwWdtState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property dw_wdt_properties[] = {
    DEFINE_PROP_UINT32("clock-frequency", DwWdtState, clock_frequency,
                       24000000),
};

static void dw_wdt_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = dw_wdt_reset_enter;
    rc->phases.hold = dw_wdt_reset_hold;
    dc->vmsd = &dw_wdt_vmstate;
    dc->desc = "DesignWare watchdog timer";
    device_class_set_props(dc, dw_wdt_properties);
    set_bit(DEVICE_CATEGORY_WATCHDOG, dc->categories);
}

static const TypeInfo dw_wdt_types[] = {
    {
        .name = TYPE_DW_WDT,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(DwWdtState),
        .instance_init = dw_wdt_init,
        .instance_finalize = dw_wdt_finalize,
        .class_init = dw_wdt_class_init,
    },
};

DEFINE_TYPES(dw_wdt_types)
