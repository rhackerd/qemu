/*
 * Rockchip RK3x I2C controller (RK3066 to RK3588)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/i2c/rk3x_i2c.h"
#include "migration/vmstate.h"
#include "trace.h"

#define REG_CON             0x00
#define   CON_EN                (1 << 0)
#define   CON_MODE_TX           0   /* transmit only */
#define   CON_MODE_REGISTER_TX  1   /* transmit register address, receive */
#define   CON_MODE_RX           2   /* receive only */
#define   CON_START             (1 << 3)
#define   CON_STOP              (1 << 4)
#define REG_CLKDIV          0x04
#define REG_MRXADDR         0x08
#define REG_MRXRADDR        0x0c
#define REG_MTXCNT          0x10
#define REG_MRXCNT          0x14
#define REG_IEN             0x18
#define REG_IPD             0x1c
#define   INT_MBTF              (1 << 2)
#define   INT_MBRF              (1 << 3)
#define   INT_START             (1 << 4)
#define   INT_STOP              (1 << 5)
#define   INT_NAKRCV            (1 << 6)
#define   INT_ALL               0x7f
#define REG_FCNT            0x20
#define REG_TXDATA0         0x100
#define REG_RXDATA0         0x200

#define ADDR_VALID(x, i)    ((x) & (1u << (24 + (i))))
#define BUF_BYTES           (RK3X_I2C_BUF_WORDS * 4)

static void rk3x_i2c_update_irq(Rk3xI2CState *s)
{
    qemu_set_irq(s->irq, !!(s->ipd & s->ien));
}

static void rk3x_i2c_end(Rk3xI2CState *s)
{
    if (s->addressed) {
        i2c_end_transfer(s->bus);
        s->addressed = false;
    }
}

static void rk3x_i2c_transmit(Rk3xI2CState *s)
{
    uint32_t count = MIN(s->mtxcnt, BUF_BYTES);

    for (uint32_t i = 0; i < count; i++) {
        uint8_t byte = extract32(s->txdata[i / 4], (i % 4) * 8, 8);
        bool nak;

        /* The first byte after a start condition is the address. */
        if (!s->addressed) {
            nak = i2c_start_transfer(s->bus, byte >> 1, byte & 1);
            s->addressed = true;
        } else {
            nak = i2c_send(s->bus, byte);
        }
        if (nak) {
            s->ipd |= INT_NAKRCV;
            s->fcnt = i;
            return;
        }
    }
    s->fcnt = count;
    s->ipd |= INT_MBTF;
}

static void rk3x_i2c_receive(Rk3xI2CState *s)
{
    uint32_t count = MIN(s->mrxcnt, BUF_BYTES);

    if (!s->addressed) {
        uint8_t addr = extract32(s->mrxaddr, 1, 7);

        s->addressed = true;
        if (s->mrxraddr >> 24) {
            if (i2c_start_send(s->bus, addr)) {
                s->ipd |= INT_NAKRCV;
                return;
            }
            for (int i = 0; i < 3; i++) {
                if (ADDR_VALID(s->mrxraddr, i) &&
                    i2c_send(s->bus, extract32(s->mrxraddr, i * 8, 8))) {
                    s->ipd |= INT_NAKRCV;
                    return;
                }
            }
        }
        if (i2c_start_recv(s->bus, addr)) {
            s->ipd |= INT_NAKRCV;
            return;
        }
    }

    for (uint32_t i = 0; i < count; i++) {
        s->rxdata[i / 4] = deposit32(s->rxdata[i / 4], (i % 4) * 8, 8,
                                     i2c_recv(s->bus));
    }
    s->fcnt = count;
    s->ipd |= INT_MBRF;
}

static uint64_t rk3x_i2c_read(void *opaque, hwaddr offset, unsigned size)
{
    Rk3xI2CState *s = opaque;
    uint32_t val = 0;

    switch (offset) {
    case REG_CON:
        val = s->con;
        break;
    case REG_CLKDIV:
        val = s->clkdiv;
        break;
    case REG_MRXADDR:
        val = s->mrxaddr;
        break;
    case REG_MRXRADDR:
        val = s->mrxraddr;
        break;
    case REG_MTXCNT:
        val = s->mtxcnt;
        break;
    case REG_MRXCNT:
        val = s->mrxcnt;
        break;
    case REG_IEN:
        val = s->ien;
        break;
    case REG_IPD:
        val = s->ipd;
        break;
    case REG_FCNT:
        val = s->fcnt;
        break;
    case REG_TXDATA0 ... REG_TXDATA0 + BUF_BYTES - 1:
        val = s->txdata[(offset - REG_TXDATA0) / 4];
        break;
    case REG_RXDATA0 ... REG_RXDATA0 + BUF_BYTES - 1:
        val = s->rxdata[(offset - REG_RXDATA0) / 4];
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented register 0x%"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    }

    trace_rk3x_i2c_read(DEVICE(s)->canonical_path, offset, val);
    return val;
}

static void rk3x_i2c_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    Rk3xI2CState *s = opaque;
    uint32_t old;

    trace_rk3x_i2c_write(DEVICE(s)->canonical_path, offset, value);

    switch (offset) {
    case REG_CON:
        old = s->con;
        s->con = value;
        if (!(value & CON_EN)) {
            rk3x_i2c_end(s);
            break;
        }
        if (value & ~old & CON_START) {
            /* The address follows with the first data. */
            rk3x_i2c_end(s);
            s->ipd |= INT_START;
        }
        if (value & ~old & CON_STOP) {
            rk3x_i2c_end(s);
            s->ipd |= INT_STOP;
        }
        break;
    case REG_CLKDIV:
        s->clkdiv = value;
        break;
    case REG_MRXADDR:
        s->mrxaddr = value;
        break;
    case REG_MRXRADDR:
        s->mrxraddr = value;
        break;
    case REG_MTXCNT:
        s->mtxcnt = value & 0x3f;
        if ((s->con & CON_EN) && extract32(s->con, 1, 2) == CON_MODE_TX) {
            rk3x_i2c_transmit(s);
        }
        break;
    case REG_MRXCNT:
        s->mrxcnt = value & 0x3f;
        if ((s->con & CON_EN) && extract32(s->con, 1, 2) != CON_MODE_TX) {
            rk3x_i2c_receive(s);
        }
        break;
    case REG_IEN:
        s->ien = value & INT_ALL;
        break;
    case REG_IPD:
        s->ipd &= ~value;
        break;
    case REG_TXDATA0 ... REG_TXDATA0 + BUF_BYTES - 1:
        s->txdata[(offset - REG_TXDATA0) / 4] = value;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented register 0x%"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    }
    rk3x_i2c_update_irq(s);
}

static const MemoryRegionOps rk3x_i2c_ops = {
    .read = rk3x_i2c_read,
    .write = rk3x_i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rk3x_i2c_reset_enter(Object *obj, ResetType type)
{
    Rk3xI2CState *s = RK3X_I2C(obj);

    s->con = 0;
    s->clkdiv = 0x00060006;
    s->mrxaddr = 0;
    s->mrxraddr = 0;
    s->mtxcnt = 0;
    s->mrxcnt = 0;
    s->ien = 0;
    s->ipd = 0;
    s->fcnt = 0;
    s->addressed = false;
    memset(s->txdata, 0, sizeof(s->txdata));
    memset(s->rxdata, 0, sizeof(s->rxdata));
}

static void rk3x_i2c_reset_hold(Object *obj, ResetType type)
{
    rk3x_i2c_update_irq(RK3X_I2C(obj));
}

static void rk3x_i2c_init(Object *obj)
{
    Rk3xI2CState *s = RK3X_I2C(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &rk3x_i2c_ops, s, TYPE_RK3X_I2C,
                          0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
}

static const VMStateDescription rk3x_i2c_vmstate = {
    .name = TYPE_RK3X_I2C,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(con, Rk3xI2CState),
        VMSTATE_UINT32(clkdiv, Rk3xI2CState),
        VMSTATE_UINT32(mrxaddr, Rk3xI2CState),
        VMSTATE_UINT32(mrxraddr, Rk3xI2CState),
        VMSTATE_UINT32(mtxcnt, Rk3xI2CState),
        VMSTATE_UINT32(mrxcnt, Rk3xI2CState),
        VMSTATE_UINT32(ien, Rk3xI2CState),
        VMSTATE_UINT32(ipd, Rk3xI2CState),
        VMSTATE_UINT32(fcnt, Rk3xI2CState),
        VMSTATE_UINT32_ARRAY(txdata, Rk3xI2CState, RK3X_I2C_BUF_WORDS),
        VMSTATE_UINT32_ARRAY(rxdata, Rk3xI2CState, RK3X_I2C_BUF_WORDS),
        VMSTATE_BOOL(addressed, Rk3xI2CState),
        VMSTATE_END_OF_LIST()
    },
};

static void rk3x_i2c_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = rk3x_i2c_reset_enter;
    rc->phases.hold = rk3x_i2c_reset_hold;
    dc->vmsd = &rk3x_i2c_vmstate;
    dc->desc = "Rockchip I2C controller";
}

static const TypeInfo rk3x_i2c_types[] = {
    {
        .name = TYPE_RK3X_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Rk3xI2CState),
        .instance_init = rk3x_i2c_init,
        .class_init = rk3x_i2c_class_init,
    },
};

DEFINE_TYPES(rk3x_i2c_types)
