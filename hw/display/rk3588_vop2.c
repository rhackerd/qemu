/*
 * Rockchip RK3588 Video Output Processor (VOP2)
 *
 * Four video ports share eight windows (planes). Modelled: linear RGB windows
 * with nearest-neighbour scaling, layer order, alpha blending and the frame
 * interrupts. Not modelled: YUV and compressed (AFBC) windows, gamma and
 * colour correction. The refresh rate is always 60 Hz.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/rk3588_vop2.h"
#include "migration/vmstate.h"
#include "system/dma.h"
#include "trace.h"

#define REG_CFG_DONE        0x000
#define   CFG_DONE_GLOBAL       (1 << 15)
#define VERSION_INFO        0x004
#define   VERSION_RK3588        0x40176786
#define DSP_IF_EN           0x028
#define   IF_EN_HDMI0           (1 << 3)
#define SYS0_INT_EN         0x080
#define SYS1_INT_STATUS     0x098
#define VP_INT_BASE         0x0a0
#define VP_INT_END          0x0e0
#define   VP_INT_EN             0x0
#define   VP_INT_CLR            0x4
#define   VP_INT_STATUS         0x8
#define   VP_INT_RAW            0xc
#define   INT_FS                (1 << 0)
#define   INT_FS_FIELD          (1 << 5)
#define   INT_DSP_HOLD_VALID    (1 << 6)
#define OVL_LAYER_SEL       0x604
#define   LAYER_SEL_RESET       0x76543210
#define OVL_PORT_SEL        0x608
/*
 * A cluster mixes its two windows first. The first window, the only one that
 * is modelled, is the destination of that mixer.
 */
#define CLUSTER_MIX_DST(n)  (0x614 + (n) * 0x10)
#define LAYER_MIX(n)        (0x650 + (n) * 0x10)
#define VP_BASE(n)          (0xc00 + (n) * 0x100)
#define   VP_DSP_CTRL           0x00
#define     DSP_CTRL_STANDBY        (1u << 31)
#define   VP_DSP_HACT           0x4c
#define   VP_DSP_VACT           0x54

/* Window registers, relative to vop2_windows[].base */
#define CLUSTER_CTRL        0x100
#define   CLUSTER_EN            (1 << 0)
#define   CLUSTER_AFBC_EN       (1 << 1)
#define   CLUSTER_AXI_SEL       13
#define SMART_CTRL1         0x04
#define   SMART_YMIRROR         (1u << 31)
#define SMART_AXI_CTRL      0x08
#define SMART_REGION0       0x10

#define WIN_CTRL_EN         (1 << 0)
#define WIN_CTRL_RB_SWAP    (1 << 14)

enum {
    FMT_XRGB8888,
    FMT_RGB888,
    FMT_RGB565,
    FMT_XRGB2101010,
};

/* Mixer control */
#define MIX_NO_PRE_MUL      (1 << 0)
#define MIX_BLEND_GLOBAL    0
#define MIX_BLEND_PIXEL     1
#define MIX_FACTOR_GLOBAL   5
#define MIX_ALPHA_EN        (1 << 8)

#define VSYNC_PERIOD_NS     (NANOSECONDS_PER_SECOND / 60)

typedef struct Vop2Window {
    unsigned format;
    unsigned axi;
    bool rb_swap;
    bool ymirror;
    uint32_t addr;
    uint32_t stride;
    unsigned src_w, src_h;
    unsigned dst_x, dst_y, dst_w, dst_h;
} Vop2Window;

/* The windows in the order in which OVL_LAYER_SEL numbers them */
static const struct {
    uint16_t base;
    uint8_t port_shift;
    int8_t cluster;
} vop2_windows[RK3588_VOP2_NUM_WINS] = {
    { 0x1000, 16, 0 },
    { 0x1200, 18, 1 },
    { 0x1800, 24, -1 },
    { 0x1a00, 26, -1 },
    { 0x1400, 20, 2 },
    { 0x1600, 22, 3 },
    { 0x1c00, 28, -1 },
    { 0x1e00, 30, -1 },
};

static bool vop2_vp_running(RK3588Vop2State *s, int vp)
{
    return !(s->regs[(VP_BASE(vp) + VP_DSP_CTRL) / 4] & DSP_CTRL_STANDBY);
}

static bool vop2_any_running(RK3588Vop2State *s)
{
    for (int i = 0; i < RK3588_VOP2_NUM_VPS; i++) {
        if (vop2_vp_running(s, i)) {
            return true;
        }
    }
    return false;
}

static void vop2_update_irq(RK3588Vop2State *s)
{
    uint32_t level = 0;

    for (int i = 0; i < RK3588_VOP2_NUM_VPS; i++) {
        level |= s->int_raw[i] & s->int_en[i];
    }
    qemu_set_irq(s->irq, !!level);
}

static void vop2_latch(RK3588Vop2State *s, uint32_t vps)
{
    if (s->cfg_pending & vps) {
        s->cfg_pending &= ~vps;
        memcpy(s->active, s->regs, sizeof(s->active));
    }
}

static void vop2_vsync(void *opaque)
{
    RK3588Vop2State *s = opaque;

    for (int i = 0; i < RK3588_VOP2_NUM_VPS; i++) {
        if (vop2_vp_running(s, i)) {
            vop2_latch(s, 1 << i);
            s->int_raw[i] |= INT_FS | INT_FS_FIELD;
        }
    }
    vop2_update_irq(s);

    if (vop2_any_running(s)) {
        timer_mod(s->vsync, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                            VSYNC_PERIOD_NS);
    }
}

/* Decode a window, returns false when there is nothing to show */
static bool vop2_window(RK3588Vop2State *s, int n, Vop2Window *w)
{
    const uint32_t *base = &s->active[vop2_windows[n].base / 4];
    const uint32_t *r;
    uint32_t act, dsp, st;

    if (vop2_windows[n].cluster >= 0) {
        uint32_t ctrl = base[CLUSTER_CTRL / 4];

        if (!(ctrl & CLUSTER_EN)) {
            return false;
        }
        if (ctrl & CLUSTER_AFBC_EN) {
            qemu_log_mask(LOG_UNIMP, "rk3588-vop2: AFBC framebuffer\n");
            return false;
        }
        w->axi = extract32(ctrl, CLUSTER_AXI_SEL, 1);
        w->ymirror = false;
        r = base;
        w->addr = r[0x10 / 4];
        w->stride = extract32(r[0x18 / 4], 0, 16) * 4;
    } else {
        w->axi = extract32(base[SMART_AXI_CTRL / 4], 1, 1);
        w->ymirror = base[SMART_CTRL1 / 4] & SMART_YMIRROR;
        r = &base[SMART_REGION0 / 4];
        w->addr = r[0x04 / 4];
        w->stride = extract32(r[0x0c / 4], 0, 16) * 4;
    }

    if (!(r[0] & WIN_CTRL_EN)) {
        return false;
    }
    w->format = extract32(r[0], 1, 5);
    w->rb_swap = r[0] & WIN_CTRL_RB_SWAP;
    if (w->format > FMT_XRGB2101010) {
        qemu_log_mask(LOG_UNIMP, "rk3588-vop2: window format %u\n", w->format);
        return false;
    }

    if (vop2_windows[n].cluster >= 0) {
        act = r[0x20 / 4];
        dsp = r[0x24 / 4];
        st = r[0x28 / 4];
    } else {
        act = r[0x10 / 4];
        dsp = r[0x14 / 4];
        st = r[0x18 / 4];
    }
    w->src_w = extract32(act, 0, 16) + 1;
    w->src_h = extract32(act, 16, 16) + 1;
    w->dst_w = extract32(dsp, 0, 16) + 1;
    w->dst_h = extract32(dsp, 16, 16) + 1;
    w->dst_x = extract32(st, 0, 13);
    w->dst_y = extract32(st, 16, 13);
    return true;
}

static unsigned vop2_bytes_per_pixel(unsigned format)
{
    return format == FMT_RGB888 ? 3 : format == FMT_RGB565 ? 2 : 4;
}

/* Convert one line to 8 bits per channel ARGB */
static void vop2_convert(const Vop2Window *w, const uint8_t *src,
                         uint32_t *dst)
{
    for (unsigned x = 0; x < w->src_w; x++) {
        uint32_t v, a = 0xff, r, g, b;

        switch (w->format) {
        case FMT_RGB888:
            b = src[x * 3];
            g = src[x * 3 + 1];
            r = src[x * 3 + 2];
            break;
        case FMT_RGB565:
            v = lduw_le_p(src + x * 2);
            r = extract32(v, 11, 5) * 255 / 31;
            g = extract32(v, 5, 6) * 255 / 63;
            b = extract32(v, 0, 5) * 255 / 31;
            break;
        case FMT_XRGB2101010:
            v = ldl_le_p(src + x * 4);
            a = extract32(v, 30, 2) * 0x55;
            r = extract32(v, 22, 8);
            g = extract32(v, 12, 8);
            b = extract32(v, 2, 8);
            break;
        default:
            v = ldl_le_p(src + x * 4);
            a = extract32(v, 24, 8);
            r = extract32(v, 16, 8);
            g = extract32(v, 8, 8);
            b = extract32(v, 0, 8);
            break;
        }
        if (w->rb_swap) {
            uint32_t tmp = r;

            r = b;
            b = tmp;
        }
        dst[x] = a << 24 | r << 16 | g << 8 | b;
    }
}

static uint32_t vop2_scale_color(uint32_t pixel, unsigned factor)
{
    uint32_t r = extract32(pixel, 16, 8) * factor / 255;
    uint32_t g = extract32(pixel, 8, 8) * factor / 255;
    uint32_t b = extract32(pixel, 0, 8) * factor / 255;

    return (pixel & 0xff000000) | r << 16 | g << 8 | b;
}

/*
 * Apply the source half of a mixer: afterwards the colour is premultiplied
 * and the alpha is the one to blend with.
 */
static uint32_t vop2_mix_source(uint32_t pixel, uint32_t ctrl)
{
    unsigned alpha = pixel >> 24;
    unsigned global = extract32(ctrl, 16, 8);
    unsigned blend = extract32(ctrl, 2, 2);

    if (!(ctrl & MIX_ALPHA_EN)) {
        return pixel | 0xff000000;
    }
    if (blend != MIX_BLEND_GLOBAL && (ctrl & MIX_NO_PRE_MUL)) {
        pixel = vop2_scale_color(pixel, alpha);
    }
    if (extract32(ctrl, 5, 3) == MIX_FACTOR_GLOBAL) {
        pixel = vop2_scale_color(pixel, global);
    }
    if (blend == MIX_BLEND_GLOBAL) {
        alpha = global;
    } else if (blend != MIX_BLEND_PIXEL) {
        alpha = alpha * global / 255;
    }
    return deposit32(pixel, 24, 8, alpha);
}

static uint32_t vop2_blend(uint32_t src, uint32_t dst)
{
    unsigned inverse = 255 - (src >> 24);
    uint32_t result = 0;

    if (!inverse) {
        return src;
    }
    dst = vop2_scale_color(dst, inverse);
    for (int shift = 0; shift < 24; shift += 8) {
        result |= MIN(extract32(src, shift, 8) + extract32(dst, shift, 8),
                      255) << shift;
    }
    return result;
}

static void vop2_draw_window(RK3588Vop2State *s, int n, int layer, bool bottom,
                             DisplaySurface *surface)
{
    unsigned width = surface_width(surface);
    unsigned height = surface_height(surface);
    int cluster = vop2_windows[n].cluster;
    unsigned cluster_alpha = 255;
    uint32_t mix = 0;
    g_autofree uint32_t *line = NULL;
    g_autofree uint8_t *raw = NULL;
    unsigned line_y = UINT_MAX;
    size_t raw_size;
    Vop2Window w;

    if (!vop2_window(s, n, &w) || w.dst_x >= width || w.dst_y >= height) {
        return;
    }

    if (cluster >= 0) {
        cluster_alpha = extract32(s->active[CLUSTER_MIX_DST(cluster) / 4],
                                  16, 8);
    }
    if (!bottom && layer > 0) {
        mix = s->active[LAYER_MIX(layer - 1) / 4];
    }

    raw_size = w.src_w * vop2_bytes_per_pixel(w.format);
    raw = g_malloc(raw_size);
    line = g_new(uint32_t, w.src_w);

    for (unsigned y = 0; y < w.dst_h && w.dst_y + y < height; y++) {
        uint32_t *out = (uint32_t *)((uint8_t *)surface_data(surface) +
                                     (w.dst_y + y) * surface_stride(surface)) +
                        w.dst_x;
        unsigned count = MIN(w.dst_w, width - w.dst_x);
        unsigned src_y = (uint64_t)y * w.src_h / w.dst_h;

        if (src_y != line_y) {
            /* With YMIRROR the address points to the last line */
            uint32_t addr = w.ymirror ? w.addr - src_y * w.stride :
                                        w.addr + src_y * w.stride;

            line_y = src_y;
            if (dma_memory_read(&s->dma_as[w.axi], addr, raw, raw_size,
                                MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                memset(raw, 0, raw_size);
            }
            vop2_convert(&w, raw, line);
            if (!bottom) {
                for (unsigned x = 0; x < w.src_w; x++) {
                    if (cluster_alpha != 255) {
                        line[x] = vop2_scale_color(line[x], cluster_alpha);
                        line[x] = deposit32(line[x], 24, 8,
                                            (line[x] >> 24) * cluster_alpha /
                                            255);
                    }
                    line[x] = vop2_mix_source(line[x], mix);
                }
            }
        }

        if (bottom && w.src_w == w.dst_w) {
            memcpy(out, line, count * sizeof(*out));
            continue;
        }
        for (unsigned x = 0; x < count; x++) {
            uint32_t pixel = line[w.src_w == w.dst_w ? x :
                                  (uint64_t)x * w.src_w / w.dst_w];

            out[x] = bottom ? pixel : vop2_blend(pixel, out[x]);
        }
    }
}

/* The size of the picture, or false if the HDMI0 output is off */
static bool vop2_output(RK3588Vop2State *s, int *vp, int *width, int *height)
{
    uint32_t if_en = s->regs[DSP_IF_EN / 4];
    uint32_t hact, vact;

    *vp = extract32(if_en, 16, 2);
    if (!(if_en & IF_EN_HDMI0) || !vop2_vp_running(s, *vp)) {
        return false;
    }
    hact = s->regs[(VP_BASE(*vp) + VP_DSP_HACT) / 4];
    vact = s->regs[(VP_BASE(*vp) + VP_DSP_VACT) / 4];
    *width = (int)extract32(hact, 0, 16) - (int)extract32(hact, 16, 16);
    *height = (int)extract32(vact, 0, 16) - (int)extract32(vact, 16, 16);
    return *width > 0 && *height > 0 && *width <= 8192 && *height <= 4320;
}

static bool vop2_gfx_update(void *opaque)
{
    RK3588Vop2State *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    int vp, width, height;
    bool bottom = true;
    uint8_t drawn = 0;

    if (!vop2_output(s, &vp, &width, &height)) {
        if (!surface_is_placeholder(surface)) {
            qemu_console_resize(s->con, 640, 480);
            surface = qemu_console_surface(s->con);
            memset(surface_data(surface), 0,
                   surface_stride(surface) * surface_height(surface));
            qemu_console_update_full(s->con);
        }
        return true;
    }

    if (surface_width(surface) != width || surface_height(surface) != height ||
        surface_is_placeholder(surface)) {
        trace_rk3588_vop2_mode(vp, width, height);
        qemu_console_resize(s->con, width, height);
        surface = qemu_console_surface(s->con);
    }

    memset(surface_data(surface), 0, surface_stride(surface) * height);
    for (int layer = 0; layer < RK3588_VOP2_NUM_WINS; layer++) {
        int n = extract32(s->active[OVL_LAYER_SEL / 4], layer * 4, 3);
        Vop2Window w;

        if (extract32(s->active[OVL_PORT_SEL / 4],
                      vop2_windows[n].port_shift, 2) != vp ||
            (drawn & (1 << n)) ||
            !vop2_window(s, n, &w)) {
            continue;
        }
        vop2_draw_window(s, n, layer, bottom, surface);
        bottom = false;
        drawn |= 1 << n;
    }
    qemu_console_update_full(s->con);
    return true;
}

static const GraphicHwOps vop2_gfx_ops = {
    .gfx_update = vop2_gfx_update,
};

static uint64_t vop2_read(void *opaque, hwaddr offset, unsigned size)
{
    RK3588Vop2State *s = opaque;
    uint32_t val;

    if (offset >= VP_INT_BASE && offset < VP_INT_END) {
        int vp = (offset - VP_INT_BASE) / 0x10;

        switch (offset & 0xc) {
        case VP_INT_EN:
            val = s->int_en[vp];
            break;
        case VP_INT_STATUS:
            val = s->int_raw[vp] & s->int_en[vp];
            break;
        case VP_INT_RAW:
            val = s->int_raw[vp];
            break;
        default:
            val = 0;
            break;
        }
    } else if (offset == REG_CFG_DONE) {
        val = CFG_DONE_GLOBAL | s->cfg_pending;
    } else if (offset == VERSION_INFO) {
        val = VERSION_RK3588;
    } else if (offset >= SYS0_INT_EN && offset <= SYS1_INT_STATUS) {
        /* Bus errors are never reported */
        val = 0;
    } else {
        val = s->regs[offset / 4];
    }
    trace_rk3588_vop2_read(offset, val);
    return val;
}

static void vop2_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    RK3588Vop2State *s = opaque;
    uint32_t old = s->regs[offset / 4];

    trace_rk3588_vop2_write(offset, value);

    if (offset >= VP_INT_BASE && offset < VP_INT_END) {
        int vp = (offset - VP_INT_BASE) / 0x10;
        uint32_t mask = extract32(value, 16, 16);

        switch (offset & 0xc) {
        case VP_INT_EN:
            s->int_en[vp] = (s->int_en[vp] & ~mask) | (value & mask);
            break;
        case VP_INT_CLR:
            s->int_raw[vp] &= ~(value & mask);
            break;
        }
        vop2_update_irq(s);
        return;
    }

    if (offset == REG_CFG_DONE) {
        /* Takes effect with the next frame, or now if there is none */
        s->cfg_pending |= extract32(value, 0, RK3588_VOP2_NUM_VPS);
        for (int i = 0; i < RK3588_VOP2_NUM_VPS; i++) {
            if (!vop2_vp_running(s, i)) {
                vop2_latch(s, 1 << i);
            }
        }
        return;
    }

    s->regs[offset / 4] = value;

    for (int i = 0; i < RK3588_VOP2_NUM_VPS; i++) {
        if (offset == VP_BASE(i) + VP_DSP_CTRL &&
            ((old ^ value) & DSP_CTRL_STANDBY)) {
            if (value & DSP_CTRL_STANDBY) {
                vop2_latch(s, 1 << i);
                s->int_raw[i] |= INT_DSP_HOLD_VALID;
                vop2_update_irq(s);
            } else if (!timer_pending(s->vsync)) {
                timer_mod(s->vsync, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                    VSYNC_PERIOD_NS);
            }
        }
    }
}

static const MemoryRegionOps vop2_ops = {
    .read = vop2_read,
    .write = vop2_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void vop2_reset_enter(Object *obj, ResetType type)
{
    RK3588Vop2State *s = RK3588_VOP2(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[OVL_LAYER_SEL / 4] = LAYER_SEL_RESET;
    for (int i = 0; i < RK3588_VOP2_NUM_VPS; i++) {
        s->regs[(VP_BASE(i) + VP_DSP_CTRL) / 4] = DSP_CTRL_STANDBY;
        s->int_en[i] = 0;
        s->int_raw[i] = 0;
    }
    memcpy(s->active, s->regs, sizeof(s->active));
    s->cfg_pending = 0;
    timer_del(s->vsync);
}

static void vop2_reset_hold(Object *obj, ResetType type)
{
    vop2_update_irq(RK3588_VOP2(obj));
}

static void vop2_realize(DeviceState *dev, Error **errp)
{
    RK3588Vop2State *s = RK3588_VOP2(dev);

    for (int i = 0; i < RK3588_VOP2_NUM_AXI; i++) {
        g_autofree char *name = g_strdup_printf("vop2-axi%d", i);

        if (!s->dma_mr[i]) {
            error_setg(errp, "the dma%d link is not set", i);
            return;
        }
        address_space_init(&s->dma_as[i], s->dma_mr[i], name);
    }
    s->con = qemu_graphic_console_create(dev, 0, &vop2_gfx_ops, s);
}

static void vop2_init(Object *obj)
{
    RK3588Vop2State *s = RK3588_VOP2(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &vop2_ops, s, TYPE_RK3588_VOP2,
                          RK3588_VOP2_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    s->vsync = timer_new_ns(QEMU_CLOCK_VIRTUAL, vop2_vsync, s);
}

static void vop2_finalize(Object *obj)
{
    timer_free(RK3588_VOP2(obj)->vsync);
}

static const VMStateDescription vop2_vmstate = {
    .name = TYPE_RK3588_VOP2,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RK3588Vop2State, RK3588_VOP2_SIZE / 4),
        VMSTATE_UINT32_ARRAY(active, RK3588Vop2State, RK3588_VOP2_SIZE / 4),
        VMSTATE_UINT32(cfg_pending, RK3588Vop2State),
        VMSTATE_UINT32_ARRAY(int_en, RK3588Vop2State, RK3588_VOP2_NUM_VPS),
        VMSTATE_UINT32_ARRAY(int_raw, RK3588Vop2State, RK3588_VOP2_NUM_VPS),
        VMSTATE_TIMER_PTR(vsync, RK3588Vop2State),
        VMSTATE_END_OF_LIST()
    },
};

static const Property vop2_properties[] = {
    DEFINE_PROP_LINK("dma0", RK3588Vop2State, dma_mr[0],
                     TYPE_MEMORY_REGION, MemoryRegion *),
    DEFINE_PROP_LINK("dma1", RK3588Vop2State, dma_mr[1],
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static void vop2_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = vop2_reset_enter;
    rc->phases.hold = vop2_reset_hold;
    dc->realize = vop2_realize;
    dc->vmsd = &vop2_vmstate;
    dc->desc = "Rockchip RK3588 video output processor";
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_props(dc, vop2_properties);
}

static const TypeInfo vop2_types[] = {
    {
        .name = TYPE_RK3588_VOP2,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RK3588Vop2State),
        .instance_init = vop2_init,
        .instance_finalize = vop2_finalize,
        .class_init = vop2_class_init,
    },
};

DEFINE_TYPES(vop2_types)
