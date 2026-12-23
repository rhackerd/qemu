/*
 * Rockchip RK3588 SCMI server
 *
 * On real hardware the EL3 firmware (TF-A) owns a few clocks and resets and
 * offers them through the Arm System Control and Management Interface, using
 * an SMC as doorbell and shared memory for the messages. When QEMU boots a
 * kernel directly there is no such firmware, so implement it here, the same
 * way QEMU already implements PSCI.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/module.h"
#include "exec/cpu-common.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "hw/core/loader.h"
#include "hw/misc/rk3588_sysctl.h"
#include "migration/vmstate.h"
#include "trace.h"

/* Shared memory layout, in words */
enum {
    SHMEM_STATUS = 1,
    SHMEM_LENGTH = 5,
    SHMEM_HEADER = 6,
    SHMEM_PAYLOAD = 7,
    SHMEM_WORDS = RK3588_SCMI_SHMEM_SIZE / 4,
};

#define SHMEM_STATUS_FREE       1

enum {
    SCMI_SUCCESS = 0,
    SCMI_NOT_SUPPORTED = -1,
    SCMI_INVALID_PARAMETERS = -2,
    SCMI_NOT_FOUND = -4,
};

enum {
    SCMI_PROTO_BASE = 0x10,
    SCMI_PROTO_CLOCK = 0x14,
    SCMI_PROTO_RESET = 0x16,
};

enum {
    MSG_VERSION = 0x0,
    MSG_ATTRIBUTES = 0x1,
    MSG_MESSAGE_ATTRIBUTES = 0x2,
    BASE_DISCOVER_VENDOR = 0x3,
    BASE_DISCOVER_SUB_VENDOR = 0x4,
    BASE_DISCOVER_IMPL_VERSION = 0x5,
    BASE_DISCOVER_LIST_PROTOCOLS = 0x6,
    CLOCK_ATTRIBUTES = 0x3,
    CLOCK_DESCRIBE_RATES = 0x4,
    CLOCK_RATE_SET = 0x5,
    CLOCK_RATE_GET = 0x6,
    CLOCK_CONFIG_SET = 0x7,
    RESET_DOMAIN_ATTRIBUTES = 0x3,
    RESET_DOMAIN_RESET = 0x4,
};

static const struct {
    const char *name;
    uint64_t rate;
} rk3588_scmi_clocks[RK3588_SCMI_NUM_CLOCKS] = {
    { "scmi_clk_cpul",       816000000 },
    { "scmi_clk_dsu",        816000000 },
    { "scmi_clk_cpub01",     816000000 },
    { "scmi_clk_cpub23",     816000000 },
    { "scmi_clk_ddr",        2112000000 },
    { "scmi_clk_gpu",        200000000 },
    { "scmi_clk_npu",        200000000 },
    { "scmi_clk_sbus",       350000000 },
    { "scmi_pclk_sbus",      100000000 },
    { "scmi_cclk_sd",        24000000 },
    { "scmi_dclk_sd",        24000000 },
    { "scmi_aclk_sec_ns",    350000000 },
    { "scmi_hclk_sec_ns",    150000000 },
    { "scmi_tclk_wdt",       24000000 },
    { "scmi_kl_core",        350000000 },
    { "scmi_kl_rng",         175000000 },
    { "scmi_aclk_sec_s",     350000000 },
    { "scmi_hclk_sec_s",     150000000 },
    { "scmi_pclk_sec_s",     100000000 },
    { "scmi_crypto_rng",     175000000 },
    { "scmi_crypto_core",    350000000 },
    { "scmi_crypto_pka",     350000000 },
    { "scmi_spll",           702000000 },
    { "scmi_hclk_sd",        200000000 },
};

typedef struct ScmiMessage {
    const uint32_t *in;
    unsigned in_words;
    /* out[0] is the status and gets filled in by the caller */
    uint32_t *out;
    unsigned out_words;
} ScmiMessage;

static void scmi_put_string(ScmiMessage *m, const char *str)
{
    char buf[16] = { };

    pstrcpy(buf, sizeof(buf), str);
    memcpy(&m->out[m->out_words], buf, sizeof(buf));
    m->out_words += sizeof(buf) / 4;
}

static void scmi_put_word(ScmiMessage *m, uint32_t val)
{
    m->out[m->out_words++] = cpu_to_le32(val);
}

static bool scmi_message_supported(uint8_t proto, uint32_t msg)
{
    switch (proto) {
    case SCMI_PROTO_BASE:
        return msg <= BASE_DISCOVER_LIST_PROTOCOLS;
    case SCMI_PROTO_CLOCK:
        return msg <= CLOCK_CONFIG_SET;
    case SCMI_PROTO_RESET:
        return msg <= RESET_DOMAIN_RESET;
    default:
        return false;
    }
}

static int scmi_base(ScmiMessage *m, uint8_t msg)
{
    static const uint8_t protocols[] = { SCMI_PROTO_CLOCK, SCMI_PROTO_RESET };

    switch (msg) {
    case MSG_VERSION:
        scmi_put_word(m, 0x20000);
        return SCMI_SUCCESS;
    case MSG_ATTRIBUTES:
        /* one agent, number of protocols besides this one */
        scmi_put_word(m, (1 << 8) | ARRAY_SIZE(protocols));
        return SCMI_SUCCESS;
    case BASE_DISCOVER_VENDOR:
        scmi_put_string(m, "rockchip");
        return SCMI_SUCCESS;
    case BASE_DISCOVER_SUB_VENDOR:
        scmi_put_string(m, "QEMU");
        return SCMI_SUCCESS;
    case BASE_DISCOVER_IMPL_VERSION:
        scmi_put_word(m, 0);
        return SCMI_SUCCESS;
    case BASE_DISCOVER_LIST_PROTOCOLS:
        if (m->in_words < 1) {
            return SCMI_INVALID_PARAMETERS;
        }
        if (le32_to_cpu(m->in[0]) == 0) {
            scmi_put_word(m, ARRAY_SIZE(protocols));
            scmi_put_word(m, protocols[0] | (protocols[1] << 8));
        } else {
            scmi_put_word(m, 0);
        }
        return SCMI_SUCCESS;
    default:
        return SCMI_NOT_SUPPORTED;
    }
}

static int scmi_clock(RK3588ScmiState *s, ScmiMessage *m, uint8_t msg)
{
    uint32_t id;

    if (msg == MSG_VERSION) {
        scmi_put_word(m, 0x10000);
        return SCMI_SUCCESS;
    }
    if (msg == MSG_ATTRIBUTES) {
        scmi_put_word(m, RK3588_SCMI_NUM_CLOCKS);
        return SCMI_SUCCESS;
    }

    /* CLOCK_RATE_SET starts with a flags word */
    if (m->in_words < (msg == CLOCK_RATE_SET ? 4 : 1)) {
        return SCMI_INVALID_PARAMETERS;
    }
    id = le32_to_cpu(m->in[msg == CLOCK_RATE_SET ? 1 : 0]);
    if (id >= RK3588_SCMI_NUM_CLOCKS) {
        return SCMI_NOT_FOUND;
    }

    switch (msg) {
    case CLOCK_ATTRIBUTES:
        scmi_put_word(m, s->enabled[id]);
        scmi_put_string(m, rk3588_scmi_clocks[id].name);
        return SCMI_SUCCESS;
    case CLOCK_DESCRIBE_RATES:
        if (m->in_words < 2) {
            return SCMI_INVALID_PARAMETERS;
        }
        /* A range of rates: minimum, maximum and step */
        scmi_put_word(m, (1 << 12) | 3);
        scmi_put_word(m, 1);
        scmi_put_word(m, 0);
        scmi_put_word(m, 3000000000u);
        scmi_put_word(m, 0);
        scmi_put_word(m, 1);
        scmi_put_word(m, 0);
        return SCMI_SUCCESS;
    case CLOCK_RATE_SET:
        s->rate[id] = le32_to_cpu(m->in[2]) |
                      ((uint64_t)le32_to_cpu(m->in[3]) << 32);
        trace_rk3588_scmi_clock_rate(rk3588_scmi_clocks[id].name, s->rate[id]);
        return SCMI_SUCCESS;
    case CLOCK_RATE_GET:
        scmi_put_word(m, s->rate[id]);
        scmi_put_word(m, s->rate[id] >> 32);
        return SCMI_SUCCESS;
    case CLOCK_CONFIG_SET:
        if (m->in_words < 2) {
            return SCMI_INVALID_PARAMETERS;
        }
        s->enabled[id] = le32_to_cpu(m->in[1]) & 1;
        return SCMI_SUCCESS;
    default:
        return SCMI_NOT_SUPPORTED;
    }
}

static int scmi_reset(ScmiMessage *m, uint8_t msg)
{
    uint32_t id;
    g_autofree char *name = NULL;

    if (msg == MSG_VERSION) {
        scmi_put_word(m, 0x10000);
        return SCMI_SUCCESS;
    }
    if (msg == MSG_ATTRIBUTES) {
        scmi_put_word(m, RK3588_SCMI_NUM_RESETS);
        return SCMI_SUCCESS;
    }

    if (m->in_words < 1) {
        return SCMI_INVALID_PARAMETERS;
    }
    id = le32_to_cpu(m->in[0]);
    if (id >= RK3588_SCMI_NUM_RESETS) {
        return SCMI_NOT_FOUND;
    }

    switch (msg) {
    case RESET_DOMAIN_ATTRIBUTES:
        name = g_strdup_printf("scmi_srst_%u", id);
        scmi_put_word(m, 0);
        scmi_put_word(m, 0xffffffff); /* latency unknown */
        scmi_put_string(m, name);
        return SCMI_SUCCESS;
    case RESET_DOMAIN_RESET:
        return SCMI_SUCCESS;
    default:
        return SCMI_NOT_SUPPORTED;
    }
}

void rk3588_scmi_process(RK3588ScmiState *s)
{
    uint32_t shmem[SHMEM_WORDS];
    uint32_t out[SHMEM_WORDS - SHMEM_PAYLOAD] = { };
    ScmiMessage m = { .out = out, .out_words = 1 };
    uint32_t header, length;
    uint8_t proto, msg;
    int status;

    address_space_read(&address_space_memory, RK3588_SCMI_SHMEM_ADDR,
                       MEMTXATTRS_UNSPECIFIED, shmem, sizeof(shmem));

    header = le32_to_cpu(shmem[SHMEM_HEADER]);
    length = le32_to_cpu(shmem[SHMEM_LENGTH]);
    msg = extract32(header, 0, 8);
    proto = extract32(header, 10, 8);

    /* The length includes the header. */
    m.in = &shmem[SHMEM_PAYLOAD];
    if (length > 4) {
        m.in_words = MIN((length - 4) / 4, SHMEM_WORDS - SHMEM_PAYLOAD);
    }

    if (msg == MSG_MESSAGE_ATTRIBUTES) {
        if (m.in_words < 1) {
            status = SCMI_INVALID_PARAMETERS;
        } else if (scmi_message_supported(proto, le32_to_cpu(m.in[0]))) {
            scmi_put_word(&m, 0);
            status = SCMI_SUCCESS;
        } else {
            status = SCMI_NOT_FOUND;
        }
    } else {
        switch (proto) {
        case SCMI_PROTO_BASE:
            status = scmi_base(&m, msg);
            break;
        case SCMI_PROTO_CLOCK:
            status = scmi_clock(s, &m, msg);
            break;
        case SCMI_PROTO_RESET:
            status = scmi_reset(&m, msg);
            break;
        default:
            status = SCMI_NOT_SUPPORTED;
            break;
        }
    }

    trace_rk3588_scmi_message(proto, msg, status);

    out[0] = cpu_to_le32(status);
    if (status != SCMI_SUCCESS) {
        m.out_words = 1;
    }
    shmem[SHMEM_LENGTH] = cpu_to_le32(4 + m.out_words * 4);
    memcpy(&shmem[SHMEM_PAYLOAD], out, m.out_words * 4);
    shmem[SHMEM_STATUS] = cpu_to_le32(SHMEM_STATUS_FREE);

    address_space_write(&address_space_memory, RK3588_SCMI_SHMEM_ADDR,
                        MEMTXATTRS_UNSPECIFIED, shmem, sizeof(shmem));
}

static void rk3588_scmi_realize(DeviceState *dev, Error **errp)
{
    uint32_t status = cpu_to_le32(SHMEM_STATUS_FREE);

    /* The firmware marks the channel as free before it starts the OS. */
    rom_add_blob_fixed("rk3588-scmi-shmem", &status, sizeof(status),
                       RK3588_SCMI_SHMEM_ADDR + SHMEM_STATUS * 4);
}

static void rk3588_scmi_reset_hold(Object *obj, ResetType type)
{
    RK3588ScmiState *s = RK3588_SCMI(obj);

    for (int i = 0; i < RK3588_SCMI_NUM_CLOCKS; i++) {
        s->rate[i] = rk3588_scmi_clocks[i].rate;
        s->enabled[i] = 1;
    }
}

static const VMStateDescription rk3588_scmi_vmstate = {
    .name = TYPE_RK3588_SCMI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(rate, RK3588ScmiState, RK3588_SCMI_NUM_CLOCKS),
        VMSTATE_UINT32_ARRAY(enabled, RK3588ScmiState, RK3588_SCMI_NUM_CLOCKS),
        VMSTATE_END_OF_LIST()
    },
};

static void rk3588_scmi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = rk3588_scmi_reset_hold;
    dc->realize = rk3588_scmi_realize;
    dc->vmsd = &rk3588_scmi_vmstate;
    dc->desc = "Rockchip RK3588 SCMI server";
    /* Needs to be hooked up to the CPUs by the SoC */
    dc->user_creatable = false;
}

static const TypeInfo rk3588_scmi_types[] = {
    {
        .name = TYPE_RK3588_SCMI,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RK3588ScmiState),
        .class_init = rk3588_scmi_class_init,
    },
};

DEFINE_TYPES(rk3588_scmi_types)
