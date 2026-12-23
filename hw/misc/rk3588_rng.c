/*
 * Rockchip RK3588 true random number generator
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/misc/rk3588_rng.h"
#include "migration/vmstate.h"

#define TRNG_CTRL           0x00
#define   CTRL_RAND             1
#define   CTRL_SEED             2
#define TRNG_STAT           0x04
#define   STAT_SEEDED           (1 << 9)
#define TRNG_MODE           0x08
#define TRNG_IE             0x10
#define   IE_GLBL_EN            (1u << 31)
#define TRNG_ISTAT          0x14
#define   ISTAT_RAND_RDY        (1 << 0)
#define   ISTAT_SEED_DONE       (1 << 1)
#define TRNG_RAND0          0x20
#define TRNG_RAND7          0x3c
#define TRNG_AUTO_RQSTS     0x60
#define TRNG_VERSION        0xf0

static void rk3588_rng_update_irq(RK3588RngState *s)
{
    qemu_set_irq(s->irq, (s->ie & IE_GLBL_EN) && (s->ie & s->istat));
}

static uint64_t rk3588_rng_read(void *opaque, hwaddr offset, unsigned size)
{
    RK3588RngState *s = opaque;

    switch (offset) {
    case TRNG_STAT:
        return STAT_SEEDED;
    case TRNG_MODE:
        return s->mode;
    case TRNG_IE:
        return s->ie;
    case TRNG_ISTAT:
        return s->istat;
    case TRNG_RAND0 ... TRNG_RAND7:
        return s->rand[(offset - TRNG_RAND0) / 4];
    case TRNG_AUTO_RQSTS:
        return s->auto_rqsts;
    case TRNG_VERSION:
        return 0x46bc;
    case TRNG_CTRL:
        return 0;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented register 0x%"
                      HWADDR_PRIx "\n", __func__, offset);
        return 0;
    }
}

static void rk3588_rng_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    RK3588RngState *s = opaque;

    switch (offset) {
    case TRNG_CTRL:
        if (value == CTRL_RAND) {
            qemu_guest_getrandom_nofail(s->rand, sizeof(s->rand));
            s->istat |= ISTAT_RAND_RDY;
        } else if (value == CTRL_SEED) {
            s->istat |= ISTAT_SEED_DONE;
        }
        break;
    case TRNG_MODE:
        s->mode = value;
        break;
    case TRNG_IE:
        s->ie = value;
        break;
    case TRNG_ISTAT:
        s->istat &= ~value;
        break;
    case TRNG_AUTO_RQSTS:
        s->auto_rqsts = value;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented register 0x%"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    }
    rk3588_rng_update_irq(s);
}

static const MemoryRegionOps rk3588_rng_ops = {
    .read = rk3588_rng_read,
    .write = rk3588_rng_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
};

static void rk3588_rng_reset_enter(Object *obj, ResetType type)
{
    RK3588RngState *s = RK3588_RNG(obj);

    s->mode = 0;
    s->ie = 0;
    s->istat = 0;
    s->auto_rqsts = 0;
    memset(s->rand, 0, sizeof(s->rand));
}

static void rk3588_rng_reset_hold(Object *obj, ResetType type)
{
    rk3588_rng_update_irq(RK3588_RNG(obj));
}

static void rk3588_rng_init(Object *obj)
{
    RK3588RngState *s = RK3588_RNG(obj);

    memory_region_init_io(&s->iomem, obj, &rk3588_rng_ops, s, TYPE_RK3588_RNG,
                          RK3588_RNG_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription rk3588_rng_vmstate = {
    .name = TYPE_RK3588_RNG,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mode, RK3588RngState),
        VMSTATE_UINT32(ie, RK3588RngState),
        VMSTATE_UINT32(istat, RK3588RngState),
        VMSTATE_UINT32(auto_rqsts, RK3588RngState),
        VMSTATE_UINT32_ARRAY(rand, RK3588RngState, 8),
        VMSTATE_END_OF_LIST()
    },
};

static void rk3588_rng_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = rk3588_rng_reset_enter;
    rc->phases.hold = rk3588_rng_reset_hold;
    dc->vmsd = &rk3588_rng_vmstate;
    dc->desc = "Rockchip RK3588 random number generator";
}

static const TypeInfo rk3588_rng_types[] = {
    {
        .name = TYPE_RK3588_RNG,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RK3588RngState),
        .instance_init = rk3588_rng_init,
        .class_init = rk3588_rng_class_init,
    },
};

DEFINE_TYPES(rk3588_rng_types)
