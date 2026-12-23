/*
 * Synopsys DesignWare Mobile Storage Host Controller (DW_mobile_storage)
 *
 * Supports a single SD or eMMC card with programmed I/O and the 32-bit
 * internal DMA controller. Commands and data transfers complete at once.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/sd/dw_mshc.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "trace.h"

#define R_CTRL          (0x000 / 4)
#define   CTRL_USE_IDMAC        (1 << 25)
#define   CTRL_INT_ENABLE       (1 << 4)
#define   CTRL_RESET_MASK       0x7
#define R_CLKENA        (0x010 / 4)
#define R_BLKSIZ        (0x01c / 4)
#define R_BYTCNT        (0x020 / 4)
#define R_INTMASK       (0x024 / 4)
#define R_CMDARG        (0x028 / 4)
#define R_CMD           (0x02c / 4)
#define   CMD_START             (1u << 31)
#define   CMD_VOLT_SWITCH       (1 << 28)
#define   CMD_UPD_CLK           (1 << 21)
#define   CMD_SEND_STOP         (1 << 12)
#define   CMD_DAT_WR            (1 << 10)
#define   CMD_DAT_EXP           (1 << 9)
#define   CMD_RESP_LONG         (1 << 7)
#define   CMD_RESP_EXP          (1 << 6)
#define R_RESP0         (0x030 / 4)
#define R_RESP3         (0x03c / 4)
#define R_MINTSTS       (0x040 / 4)
#define R_RINTSTS       (0x044 / 4)
#define   INT_ACD               (1 << 14)
#define   INT_VOLT_SWITCH       (1 << 10)
#define   INT_DRTO              (1 << 9)
#define   INT_RTO               (1 << 8)
#define   INT_RXDR              (1 << 5)
#define   INT_TXDR              (1 << 4)
#define   INT_DATA_OVER         (1 << 3)
#define   INT_CMD_DONE          (1 << 2)
#define R_STATUS        (0x048 / 4)
#define   STATUS_FIFO_RX_WM     (1 << 0)
#define   STATUS_FIFO_TX_WM     (1 << 1)
#define   STATUS_FIFO_EMPTY     (1 << 2)
#define   STATUS_DATA3          (1 << 8)
#define R_FIFOTH        (0x04c / 4)
#define R_CDETECT       (0x050 / 4)
#define R_WRTPRT        (0x054 / 4)
#define R_TCBCNT        (0x05c / 4)
#define R_TBBCNT        (0x060 / 4)
#define R_VERID         (0x06c / 4)
#define R_HCON          (0x070 / 4)
#define R_RST_N         (0x078 / 4)
#define R_BMOD          (0x080 / 4)
#define   BMOD_ENABLE           (1 << 7)
#define   BMOD_SWRESET          (1 << 0)
#define R_PLDMND        (0x084 / 4)
#define R_DBADDR        (0x088 / 4)
#define R_IDSTS         (0x08c / 4)
#define   IDSTS_AI              (1 << 9)
#define   IDSTS_NI              (1 << 8)
#define   IDSTS_DU              (1 << 4)
#define   IDSTS_FBE             (1 << 2)
#define   IDSTS_RI              (1 << 1)
#define   IDSTS_TI              (1 << 0)
#define   IDSTS_NORMAL          (IDSTS_RI | IDSTS_TI)
#define   IDSTS_ABNORMAL        (IDSTS_DU | IDSTS_FBE)
#define R_IDINTEN       (0x090 / 4)

#define DATA_OFFSET     0x200

#define DES0_OWN        (1u << 31)
#define DES0_ER         (1 << 5)
#define DES0_CH         (1 << 4)
#define DES0_LD         (1 << 2)

/* Bounds the work done for a malformed descriptor list */
#define MAX_DESCRIPTORS 65536

static void dw_mshc_update_irq(DwMshcState *s)
{
    bool level = false;

    if (s->regs[R_CTRL] & CTRL_INT_ENABLE) {
        level = (s->regs[R_RINTSTS] & s->regs[R_INTMASK]) ||
                (s->regs[R_IDSTS] & s->regs[R_IDINTEN] &
                 (IDSTS_NORMAL | IDSTS_ABNORMAL));
    }
    qemu_set_irq(s->irq, level);
}

static void dw_mshc_auto_stop(DwMshcState *s)
{
    SDRequest req = { .cmd = 12 };
    uint8_t resp[16];

    if (s->auto_stop) {
        s->auto_stop = false;
        if (sdbus_do_command(&s->sdbus, &req, resp, sizeof(resp)) == 4) {
            s->regs[R_RESP0 + 1] = ldl_be_p(resp);
        }
        s->regs[R_RINTSTS] |= INT_ACD;
    }
}

static void dw_mshc_data_progress(DwMshcState *s, uint32_t len)
{
    s->remaining -= len;
    s->transferred += len;
    if (s->remaining == 0) {
        s->data_active = false;
        s->regs[R_RINTSTS] |= INT_DATA_OVER;
        dw_mshc_auto_stop(s);
    }
}

static bool dw_mshc_dma_buffer(DwMshcState *s, hwaddr addr, uint32_t len)
{
    uint8_t buf[4096];

    len = MIN(len, s->remaining);
    while (len) {
        uint32_t chunk = MIN(len, sizeof(buf));

        if (s->data_write) {
            if (dma_memory_read(&address_space_memory, addr, buf, chunk,
                                MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                return false;
            }
            sdbus_write_data(&s->sdbus, buf, chunk);
        } else {
            sdbus_read_data(&s->sdbus, buf, chunk);
            if (dma_memory_write(&address_space_memory, addr, buf, chunk,
                                 MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                return false;
            }
        }
        addr += chunk;
        len -= chunk;
        dw_mshc_data_progress(s, chunk);
    }
    return true;
}

static void dw_mshc_run_dma(DwMshcState *s)
{
    hwaddr addr = s->regs[R_DBADDR];

    if (!s->data_active || !(s->regs[R_CTRL] & CTRL_USE_IDMAC) ||
        !(s->regs[R_BMOD] & BMOD_ENABLE)) {
        return;
    }

    for (int i = 0; i < MAX_DESCRIPTORS && s->data_active; i++) {
        uint32_t desc[4];
        uint32_t des0, des1, size1, size2;

        if (dma_memory_read(&address_space_memory, addr, desc, sizeof(desc),
                            MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            s->regs[R_IDSTS] |= IDSTS_FBE | IDSTS_AI;
            return;
        }
        des0 = le32_to_cpu(desc[0]);
        des1 = le32_to_cpu(desc[1]);
        trace_dw_mshc_descriptor(addr, des0, des1, le32_to_cpu(desc[2]));

        if (!(des0 & DES0_OWN)) {
            /* Wait for a poll demand */
            s->regs[R_IDSTS] |= IDSTS_DU | IDSTS_AI;
            return;
        }

        size1 = extract32(des1, 0, 13);
        size2 = des0 & DES0_CH ? 0 : extract32(des1, 13, 13);
        if (!dw_mshc_dma_buffer(s, le32_to_cpu(desc[2]), size1) ||
            !dw_mshc_dma_buffer(s, le32_to_cpu(desc[3]), size2)) {
            s->regs[R_IDSTS] |= IDSTS_FBE | IDSTS_AI;
            return;
        }

        desc[0] = cpu_to_le32(des0 & ~DES0_OWN);
        dma_memory_write(&address_space_memory, addr, desc, sizeof(desc[0]),
                         MEMTXATTRS_UNSPECIFIED);

        if (des0 & DES0_LD) {
            break;
        }
        if (des0 & DES0_CH) {
            addr = le32_to_cpu(desc[3]);
        } else if (des0 & DES0_ER) {
            addr = s->regs[R_DBADDR];
        } else {
            addr += sizeof(desc);
        }
    }

    s->regs[R_IDSTS] |= IDSTS_NI | (s->data_write ? IDSTS_TI : IDSTS_RI);
}

static void dw_mshc_start_data(DwMshcState *s, uint32_t cmd)
{
    s->data_active = true;
    s->data_write = cmd & CMD_DAT_WR;
    s->auto_stop = cmd & CMD_SEND_STOP;
    s->remaining = s->regs[R_BYTCNT];
    s->transferred = 0;

    if (!s->data_write && !sdbus_data_ready(&s->sdbus)) {
        s->data_active = false;
        s->remaining = 0;
        s->regs[R_RINTSTS] |= INT_DRTO | INT_DATA_OVER;
        return;
    }
    if (s->remaining == 0) {
        dw_mshc_data_progress(s, 0);
        return;
    }

    if (s->regs[R_CTRL] & CTRL_USE_IDMAC) {
        dw_mshc_run_dma(s);
    } else if (s->data_write) {
        s->regs[R_RINTSTS] |= INT_TXDR;
    } else {
        s->regs[R_RINTSTS] |= INT_RXDR;
    }
}

static void dw_mshc_command(DwMshcState *s, uint32_t cmd)
{
    SDRequest req = {
        .cmd = extract32(cmd, 0, 6),
        .arg = s->regs[R_CMDARG],
    };
    uint8_t resp[16] = { };
    size_t len;

    if (cmd & CMD_UPD_CLK) {
        /*
         * Restarting the clock is the last step of a voltage switch, which
         * the card confirms by releasing the data lines.
         */
        if ((cmd & CMD_VOLT_SWITCH) && (s->regs[R_CLKENA] & 1)) {
            s->regs[R_RINTSTS] |= INT_VOLT_SWITCH;
        }
        return;
    }

    len = sdbus_do_command(&s->sdbus, &req, resp, sizeof(resp));
    trace_dw_mshc_command(req.cmd, req.arg, len);

    if ((cmd & CMD_RESP_EXP) && len == 0) {
        s->regs[R_RINTSTS] |= INT_RTO | INT_CMD_DONE;
        return;
    }

    if (cmd & CMD_RESP_LONG) {
        for (int i = 0; i < 4; i++) {
            s->regs[R_RESP3 - i] = ldl_be_p(&resp[i * 4]);
        }
    } else if (cmd & CMD_RESP_EXP) {
        s->regs[R_RESP0] = ldl_be_p(resp);
    }

    s->regs[R_RINTSTS] |= cmd & CMD_VOLT_SWITCH ? INT_VOLT_SWITCH :
                                                  INT_CMD_DONE;

    if (cmd & CMD_DAT_EXP) {
        dw_mshc_start_data(s, cmd);
    }
}

static uint32_t dw_mshc_fifo_count(DwMshcState *s)
{
    if (!s->data_active || s->data_write ||
        (s->regs[R_CTRL] & CTRL_USE_IDMAC)) {
        return 0;
    }
    return MIN(DIV_ROUND_UP(s->remaining, 4), s->fifo_depth);
}

static uint32_t dw_mshc_fifo_read(DwMshcState *s)
{
    uint8_t buf[4] = { };
    uint32_t len = MIN(s->remaining, 4);

    if (!s->data_active || s->data_write) {
        return 0;
    }
    sdbus_read_data(&s->sdbus, buf, len);
    dw_mshc_data_progress(s, len);
    if (s->data_active) {
        s->regs[R_RINTSTS] |= INT_RXDR;
    }
    return ldl_le_p(buf);
}

static void dw_mshc_fifo_write(DwMshcState *s, uint32_t val)
{
    uint8_t buf[4];
    uint32_t len = MIN(s->remaining, 4);

    if (!s->data_active || !s->data_write) {
        return;
    }
    stl_le_p(buf, val);
    sdbus_write_data(&s->sdbus, buf, len);
    dw_mshc_data_progress(s, len);
    if (s->data_active) {
        s->regs[R_RINTSTS] |= INT_TXDR;
    }
}

static uint64_t dw_mshc_read(void *opaque, hwaddr offset, unsigned size)
{
    DwMshcState *s = opaque;
    uint32_t val, count;

    if (offset >= DATA_OFFSET) {
        val = dw_mshc_fifo_read(s);
        dw_mshc_update_irq(s);
        return val;
    }

    val = s->regs[offset / 4];
    switch (offset / 4) {
    case R_MINTSTS:
        val = s->regs[R_RINTSTS] & s->regs[R_INTMASK];
        break;
    case R_STATUS:
        count = dw_mshc_fifo_count(s);
        val = STATUS_DATA3 | (count << 17);
        val |= count ? 0 : STATUS_FIFO_EMPTY;
        val |= count > extract32(s->regs[R_FIFOTH], 16, 12) ?
               STATUS_FIFO_RX_WM : 0;
        val |= s->data_active && s->data_write ? STATUS_FIFO_TX_WM : 0;
        break;
    case R_CDETECT:
        val = sdbus_get_inserted(&s->sdbus) ? 0 : 1;
        break;
    case R_WRTPRT:
        val = sdbus_get_readonly(&s->sdbus) ? 1 : 0;
        break;
    case R_TCBCNT:
    case R_TBBCNT:
        val = s->transferred;
        break;
    }

    trace_dw_mshc_read(offset, val);
    return val;
}

static void dw_mshc_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    DwMshcState *s = opaque;

    if (offset >= DATA_OFFSET) {
        dw_mshc_fifo_write(s, value);
        dw_mshc_update_irq(s);
        return;
    }

    trace_dw_mshc_write(offset, value);

    switch (offset / 4) {
    case R_CTRL:
        if (value & CTRL_RESET_MASK) {
            s->data_active = false;
            s->auto_stop = false;
            s->remaining = 0;
        }
        /* The reset bits clear themselves. */
        s->regs[R_CTRL] = value & ~CTRL_RESET_MASK;
        break;
    case R_CMD:
        s->regs[R_CMD] = value & ~CMD_START;
        if (value & CMD_START) {
            dw_mshc_command(s, value);
        }
        break;
    case R_RINTSTS:
        s->regs[R_RINTSTS] &= ~value;
        break;
    case R_BMOD:
        s->regs[R_BMOD] = value & ~BMOD_SWRESET;
        break;
    case R_PLDMND:
        dw_mshc_run_dma(s);
        break;
    case R_IDSTS:
        s->regs[R_IDSTS] &= ~value;
        break;
    case R_RESP0 ... R_RESP3:
    case R_MINTSTS:
    case R_STATUS:
    case R_CDETECT:
    case R_WRTPRT:
    case R_TCBCNT:
    case R_TBBCNT:
    case R_VERID:
    case R_HCON:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    default:
        s->regs[offset / 4] = value;
        break;
    }
    dw_mshc_update_irq(s);
}

static const MemoryRegionOps dw_mshc_ops = {
    .read = dw_mshc_read,
    .write = dw_mshc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
};

static void dw_mshc_reset_enter(Object *obj, ResetType type)
{
    DwMshcState *s = DW_MSHC(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[R_BLKSIZ] = 512;
    s->regs[R_BYTCNT] = 512;
    s->regs[R_FIFOTH] = (s->fifo_depth - 1) << 16;
    s->regs[R_VERID] = 0x5342270a;
    /* 32-bit bus, internal DMA with 32-bit addresses, SD/MMC */
    s->regs[R_HCON] = (1 << 7) | 1;
    s->regs[R_RST_N] = 1;
    s->remaining = 0;
    s->transferred = 0;
    s->data_active = false;
    s->data_write = false;
    s->auto_stop = false;
}

static void dw_mshc_reset_hold(Object *obj, ResetType type)
{
    qemu_set_irq(DW_MSHC(obj)->irq, 0);
}

static void dw_mshc_init(Object *obj)
{
    DwMshcState *s = DW_MSHC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &dw_mshc_ops, s, TYPE_DW_MSHC,
                          DW_MSHC_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    qbus_init(&s->sdbus, sizeof(s->sdbus), TYPE_SD_BUS, DEVICE(obj), "sd-bus");
}

static const VMStateDescription dw_mshc_vmstate = {
    .name = TYPE_DW_MSHC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, DwMshcState, DW_MSHC_NUM_REGS),
        VMSTATE_UINT32(remaining, DwMshcState),
        VMSTATE_UINT32(transferred, DwMshcState),
        VMSTATE_BOOL(data_active, DwMshcState),
        VMSTATE_BOOL(data_write, DwMshcState),
        VMSTATE_BOOL(auto_stop, DwMshcState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property dw_mshc_properties[] = {
    DEFINE_PROP_UINT32("fifo-depth", DwMshcState, fifo_depth, 0x100),
};

static void dw_mshc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = dw_mshc_reset_enter;
    rc->phases.hold = dw_mshc_reset_hold;
    dc->vmsd = &dw_mshc_vmstate;
    dc->desc = "DesignWare Mobile Storage Host Controller";
    device_class_set_props(dc, dw_mshc_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo dw_mshc_types[] = {
    {
        .name = TYPE_DW_MSHC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(DwMshcState),
        .instance_init = dw_mshc_init,
        .class_init = dw_mshc_class_init,
    },
};

DEFINE_TYPES(dw_mshc_types)
