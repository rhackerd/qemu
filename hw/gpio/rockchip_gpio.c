/*
 * Rockchip GPIO bank, version 2 (RK3568, RK3588)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/gpio/rockchip_gpio.h"
#include "migration/vmstate.h"
#include "trace.h"

/*
 * Configuration registers come in pairs, for the lower and the upper 16 pins.
 * The upper half word of a write is a write mask.
 */
#define GPIO_SWPORT_DR          0x00
#define GPIO_SWPORT_DDR         0x08
#define GPIO_INT_EN             0x10
#define GPIO_INT_MASK           0x18
#define GPIO_INT_TYPE           0x20
#define GPIO_INT_POLARITY       0x28
#define GPIO_INT_BOTHEDGE       0x30
#define GPIO_DEBOUNCE           0x38
#define GPIO_DBCLK_DIV_EN       0x40
#define GPIO_DBCLK_DIV_CON      0x48
#define GPIO_INT_STATUS         0x50
#define GPIO_INT_RAWSTATUS      0x58
#define GPIO_PORT_EOI           0x60
#define GPIO_EXT_PORT           0x70
#define GPIO_VER_ID             0x78

#define GPIO_VERSION            0x0101157c

static uint32_t rockchip_gpio_raw_status(RockchipGpioState *s)
{
    uint32_t level = ~(s->pin_level ^ s->int_polarity);
    /* BOTHEDGE makes a pin edge triggered whatever INT_TYPE says */
    uint32_t edge = s->int_type | s->int_bothedge;

    return ((s->edge_status & edge) | (level & ~edge)) & s->int_en;
}

static void rockchip_gpio_update(RockchipGpioState *s)
{
    uint32_t pins = (s->dr & s->ddr) | (s->in_level & ~s->ddr);
    uint32_t rising = pins & ~s->pin_level;
    uint32_t falling = ~pins & s->pin_level;

    s->edge_status |= (rising & (s->int_polarity | s->int_bothedge)) |
                      (falling & (~s->int_polarity | s->int_bothedge));
    s->pin_level = pins;

    for (int i = 0; i < ROCKCHIP_GPIO_PINS; i++) {
        if (s->ddr & (1u << i)) {
            qemu_set_irq(s->out[i], extract32(s->dr, i, 1));
        }
    }

    qemu_set_irq(s->irq, !!(rockchip_gpio_raw_status(s) & ~s->int_mask));
}

static void rockchip_gpio_set(void *opaque, int line, int level)
{
    RockchipGpioState *s = opaque;

    s->in_level = deposit32(s->in_level, line, 1, !!level);
    rockchip_gpio_update(s);
}

static uint32_t *rockchip_gpio_config(RockchipGpioState *s, hwaddr offset)
{
    switch (offset & ~4) {
    case GPIO_SWPORT_DR:
        return &s->dr;
    case GPIO_SWPORT_DDR:
        return &s->ddr;
    case GPIO_INT_EN:
        return &s->int_en;
    case GPIO_INT_MASK:
        return &s->int_mask;
    case GPIO_INT_TYPE:
        return &s->int_type;
    case GPIO_INT_POLARITY:
        return &s->int_polarity;
    case GPIO_INT_BOTHEDGE:
        return &s->int_bothedge;
    case GPIO_DEBOUNCE:
        return &s->debounce;
    case GPIO_DBCLK_DIV_EN:
        return &s->dbclk_div_en;
    default:
        return NULL;
    }
}

static uint64_t rockchip_gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    RockchipGpioState *s = opaque;
    uint32_t *config = rockchip_gpio_config(s, offset);
    uint32_t val = 0;

    if (config) {
        val = extract32(*config, offset & 4 ? 16 : 0, 16);
    } else {
        switch (offset) {
        case GPIO_DBCLK_DIV_CON:
            val = s->dbclk_div_con;
            break;
        case GPIO_INT_STATUS:
            val = rockchip_gpio_raw_status(s) & ~s->int_mask;
            break;
        case GPIO_INT_RAWSTATUS:
            val = rockchip_gpio_raw_status(s);
            break;
        case GPIO_EXT_PORT:
            val = s->pin_level;
            break;
        case GPIO_VER_ID:
            val = GPIO_VERSION;
            break;
        case GPIO_PORT_EOI:
        case GPIO_PORT_EOI + 4:
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "%s: unimplemented register 0x%"
                          HWADDR_PRIx "\n", __func__, offset);
            break;
        }
    }

    trace_rockchip_gpio_read(DEVICE(s)->canonical_path, offset, val);
    return val;
}

static void rockchip_gpio_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    RockchipGpioState *s = opaque;
    uint32_t *config = rockchip_gpio_config(s, offset);
    unsigned shift = offset & 4 ? 16 : 0;
    uint32_t mask = extract32(value, 16, 16) << shift;
    uint32_t bits = (extract32(value, 0, 16) << shift) & mask;

    trace_rockchip_gpio_write(DEVICE(s)->canonical_path, offset, value);

    if (config) {
        *config = (*config & ~mask) | bits;
        rockchip_gpio_update(s);
        return;
    }

    switch (offset) {
    case GPIO_DBCLK_DIV_CON:
        s->dbclk_div_con = value;
        break;
    case GPIO_PORT_EOI:
    case GPIO_PORT_EOI + 4:
        s->edge_status &= ~bits;
        rockchip_gpio_update(s);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented register 0x%"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    }
}

static const MemoryRegionOps rockchip_gpio_ops = {
    .read = rockchip_gpio_read,
    .write = rockchip_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rockchip_gpio_reset_enter(Object *obj, ResetType type)
{
    RockchipGpioState *s = ROCKCHIP_GPIO(obj);

    s->dr = 0;
    s->ddr = 0;
    s->int_en = 0;
    s->int_mask = 0;
    s->int_type = 0;
    s->int_polarity = 0;
    s->int_bothedge = 0;
    s->debounce = 0;
    s->dbclk_div_en = 0;
    s->dbclk_div_con = 1;
    s->edge_status = 0;
    /* in_level belongs to whoever drives the pins */
    s->pin_level = s->in_level;
}

static void rockchip_gpio_reset_hold(Object *obj, ResetType type)
{
    RockchipGpioState *s = ROCKCHIP_GPIO(obj);

    qemu_set_irq(s->irq, 0);
}

static void rockchip_gpio_init(Object *obj)
{
    RockchipGpioState *s = ROCKCHIP_GPIO(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &rockchip_gpio_ops, s,
                          TYPE_ROCKCHIP_GPIO, ROCKCHIP_GPIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_in(DEVICE(obj), rockchip_gpio_set, ROCKCHIP_GPIO_PINS);
    qdev_init_gpio_out(DEVICE(obj), s->out, ROCKCHIP_GPIO_PINS);
    s->in_level = UINT32_MAX;
}

static const VMStateDescription rockchip_gpio_vmstate = {
    .name = TYPE_ROCKCHIP_GPIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(dr, RockchipGpioState),
        VMSTATE_UINT32(ddr, RockchipGpioState),
        VMSTATE_UINT32(int_en, RockchipGpioState),
        VMSTATE_UINT32(int_mask, RockchipGpioState),
        VMSTATE_UINT32(int_type, RockchipGpioState),
        VMSTATE_UINT32(int_polarity, RockchipGpioState),
        VMSTATE_UINT32(int_bothedge, RockchipGpioState),
        VMSTATE_UINT32(debounce, RockchipGpioState),
        VMSTATE_UINT32(dbclk_div_en, RockchipGpioState),
        VMSTATE_UINT32(dbclk_div_con, RockchipGpioState),
        VMSTATE_UINT32(edge_status, RockchipGpioState),
        VMSTATE_UINT32(in_level, RockchipGpioState),
        VMSTATE_UINT32(pin_level, RockchipGpioState),
        VMSTATE_END_OF_LIST()
    },
};

static void rockchip_gpio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = rockchip_gpio_reset_enter;
    rc->phases.hold = rockchip_gpio_reset_hold;
    dc->vmsd = &rockchip_gpio_vmstate;
    dc->desc = "Rockchip GPIO bank";
}

static const TypeInfo rockchip_gpio_types[] = {
    {
        .name = TYPE_ROCKCHIP_GPIO,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RockchipGpioState),
        .instance_init = rockchip_gpio_init,
        .class_init = rockchip_gpio_class_init,
    },
};

DEFINE_TYPES(rockchip_gpio_types)
