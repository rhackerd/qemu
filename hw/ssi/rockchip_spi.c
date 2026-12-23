/*
 * Rockchip SPI controller (host mode, without DMA requests)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/ssi/rockchip_spi.h"
#include "migration/vmstate.h"
#include "trace.h"

#define R_CTRLR0        (0x00 / 4)
#define   CTRLR0_DFS_16BIT  2
#define   CTRLR0_XFM_TO     1
#define   CTRLR0_XFM_RO     2
#define R_CTRLR1        (0x04 / 4)
#define R_SSIENR        (0x08 / 4)
#define R_SER           (0x0c / 4)
#define R_BAUDR         (0x10 / 4)
#define R_TXFTLR        (0x14 / 4)
#define R_RXFTLR        (0x18 / 4)
#define R_TXFLR         (0x1c / 4)
#define R_RXFLR         (0x20 / 4)
#define R_SR            (0x24 / 4)
#define   SR_TF_FULL        (1 << 1)
#define   SR_TF_EMPTY       (1 << 2)
#define   SR_RF_EMPTY       (1 << 3)
#define   SR_RF_FULL        (1 << 4)
#define R_IPR           (0x28 / 4)
#define R_IMR           (0x2c / 4)
#define R_ISR           (0x30 / 4)
#define R_RISR          (0x34 / 4)
#define   INT_TF_EMPTY      (1 << 0)
#define   INT_RF_FULL       (1 << 4)
#define   INT_STICKY        0x4e
#define   INT_TF_OVERFLOW   (1 << 1)
#define   INT_RF_UNDERFLOW  (1 << 2)
#define R_ICR           (0x38 / 4)
#define R_VERSION       (0x48 / 4)

#define SPI_VERSION     0x00110002

#define TXDR_FIRST      0x400
#define RXDR_FIRST      0x800
#define ROCKCHIP_SPI_SIZE   0x1000

static uint32_t rockchip_spi_risr(RockchipSpiState *s)
{
    /* The sticky bits are kept in the backing store of RISR. */
    uint32_t risr = s->regs[R_RISR] & INT_STICKY;

    if (fifo32_num_used(&s->tx_fifo) <= s->regs[R_TXFTLR]) {
        risr |= INT_TF_EMPTY;
    }
    if (fifo32_num_used(&s->rx_fifo) > s->regs[R_RXFTLR]) {
        risr |= INT_RF_FULL;
    }
    return risr;
}

static void rockchip_spi_update_irq(RockchipSpiState *s)
{
    qemu_set_irq(s->irq, !!(rockchip_spi_risr(s) & s->regs[R_IMR]));
}

static void rockchip_spi_update_cs(RockchipSpiState *s)
{
    for (int i = 0; i < ROCKCHIP_SPI_NUM_CS; i++) {
        qemu_set_irq(s->cs[i], !extract32(s->regs[R_SER], i, 1));
    }
}

static void rockchip_spi_run(RockchipSpiState *s)
{
    uint32_t mode = extract32(s->regs[R_CTRLR0], 18, 2);
    uint32_t mask = extract32(s->regs[R_CTRLR0], 0, 2) == CTRLR0_DFS_16BIT ?
                    0xffff : 0xff;

    if (!(s->regs[R_SSIENR] & 1)) {
        return;
    }

    if (mode == CTRLR0_XFM_RO) {
        while (s->rx_remaining && !fifo32_is_full(&s->rx_fifo)) {
            fifo32_push(&s->rx_fifo, ssi_transfer(s->bus, 0) & mask);
            s->rx_remaining--;
        }
        return;
    }

    while (!fifo32_is_empty(&s->tx_fifo) &&
           (mode == CTRLR0_XFM_TO || !fifo32_is_full(&s->rx_fifo))) {
        uint32_t rx = ssi_transfer(s->bus, fifo32_pop(&s->tx_fifo) & mask);

        if (mode != CTRLR0_XFM_TO) {
            fifo32_push(&s->rx_fifo, rx & mask);
        }
    }
}

static uint64_t rockchip_spi_read(void *opaque, hwaddr offset, unsigned size)
{
    RockchipSpiState *s = opaque;
    uint32_t val = 0;

    if (offset >= RXDR_FIRST) {
        if (fifo32_is_empty(&s->rx_fifo)) {
            s->regs[R_RISR] |= INT_RF_UNDERFLOW;
        } else {
            val = fifo32_pop(&s->rx_fifo);
            rockchip_spi_run(s);
        }
        rockchip_spi_update_irq(s);
        return val;
    }

    if (offset / 4 >= ROCKCHIP_SPI_NUM_REGS) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%" HWADDR_PRIx "\n",
                      __func__, offset);
        return 0;
    }

    switch (offset / 4) {
    case R_TXFLR:
        val = fifo32_num_used(&s->tx_fifo);
        break;
    case R_RXFLR:
        val = fifo32_num_used(&s->rx_fifo);
        break;
    case R_SR:
        /* Transfers complete at once, so the controller is never busy. */
        val |= fifo32_is_full(&s->tx_fifo) ? SR_TF_FULL : 0;
        val |= fifo32_is_empty(&s->tx_fifo) ? SR_TF_EMPTY : 0;
        val |= fifo32_is_empty(&s->rx_fifo) ? SR_RF_EMPTY : 0;
        val |= fifo32_is_full(&s->rx_fifo) ? SR_RF_FULL : 0;
        break;
    case R_ISR:
        val = rockchip_spi_risr(s) & s->regs[R_IMR];
        break;
    case R_RISR:
        val = rockchip_spi_risr(s);
        break;
    case R_VERSION:
        val = SPI_VERSION;
        break;
    default:
        val = s->regs[offset / 4];
        break;
    }

    trace_rockchip_spi_read(offset, val);
    return val;
}

static void rockchip_spi_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    RockchipSpiState *s = opaque;

    if (offset >= TXDR_FIRST && offset < RXDR_FIRST) {
        if (fifo32_is_full(&s->tx_fifo)) {
            s->regs[R_RISR] |= INT_TF_OVERFLOW;
        } else {
            fifo32_push(&s->tx_fifo, value);
            rockchip_spi_run(s);
        }
        rockchip_spi_update_irq(s);
        return;
    }

    if (offset / 4 >= ROCKCHIP_SPI_NUM_REGS) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bad offset 0x%" HWADDR_PRIx "\n",
                      __func__, offset);
        return;
    }

    trace_rockchip_spi_write(offset, value);

    switch (offset / 4) {
    case R_SSIENR:
        if (!(value & 1)) {
            fifo32_reset(&s->tx_fifo);
            fifo32_reset(&s->rx_fifo);
        } else if (!(s->regs[R_SSIENR] & 1)) {
            s->rx_remaining = extract32(s->regs[R_CTRLR1], 0, 16) + 1;
        }
        s->regs[R_SSIENR] = value & 1;
        rockchip_spi_run(s);
        break;
    case R_SER:
        s->regs[R_SER] = value;
        rockchip_spi_update_cs(s);
        break;
    case R_ICR:
        if (value & 1) {
            s->regs[R_RISR] = 0;
        } else {
            s->regs[R_RISR] &= ~value;
        }
        break;
    case R_TXFLR:
    case R_RXFLR:
    case R_SR:
    case R_ISR:
    case R_RISR:
    case R_VERSION:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    default:
        s->regs[offset / 4] = value;
        break;
    }
    rockchip_spi_update_irq(s);
}

static const MemoryRegionOps rockchip_spi_ops = {
    .read = rockchip_spi_read,
    .write = rockchip_spi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void rockchip_spi_reset_enter(Object *obj, ResetType type)
{
    RockchipSpiState *s = ROCKCHIP_SPI(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->rx_remaining = 0;
    fifo32_reset(&s->tx_fifo);
    fifo32_reset(&s->rx_fifo);
}

static void rockchip_spi_reset_hold(Object *obj, ResetType type)
{
    RockchipSpiState *s = ROCKCHIP_SPI(obj);

    rockchip_spi_update_cs(s);
    qemu_set_irq(s->irq, 0);
}

static void rockchip_spi_init(Object *obj)
{
    RockchipSpiState *s = ROCKCHIP_SPI(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &rockchip_spi_ops, s,
                          TYPE_ROCKCHIP_SPI, ROCKCHIP_SPI_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), s->cs, "cs", ROCKCHIP_SPI_NUM_CS);
    s->bus = ssi_create_bus(DEVICE(obj), "spi");
    fifo32_create(&s->tx_fifo, ROCKCHIP_SPI_FIFO_LEN);
    fifo32_create(&s->rx_fifo, ROCKCHIP_SPI_FIFO_LEN);
}

static void rockchip_spi_finalize(Object *obj)
{
    RockchipSpiState *s = ROCKCHIP_SPI(obj);

    fifo32_destroy(&s->tx_fifo);
    fifo32_destroy(&s->rx_fifo);
}

static const VMStateDescription rockchip_spi_vmstate = {
    .name = TYPE_ROCKCHIP_SPI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RockchipSpiState, ROCKCHIP_SPI_NUM_REGS),
        VMSTATE_UINT32(rx_remaining, RockchipSpiState),
        VMSTATE_FIFO32(tx_fifo, RockchipSpiState),
        VMSTATE_FIFO32(rx_fifo, RockchipSpiState),
        VMSTATE_END_OF_LIST()
    },
};

static void rockchip_spi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = rockchip_spi_reset_enter;
    rc->phases.hold = rockchip_spi_reset_hold;
    dc->vmsd = &rockchip_spi_vmstate;
    dc->desc = "Rockchip SPI controller";
}

static const TypeInfo rockchip_spi_types[] = {
    {
        .name = TYPE_ROCKCHIP_SPI,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RockchipSpiState),
        .instance_init = rockchip_spi_init,
        .instance_finalize = rockchip_spi_finalize,
        .class_init = rockchip_spi_class_init,
    },
};

DEFINE_TYPES(rockchip_spi_types)
