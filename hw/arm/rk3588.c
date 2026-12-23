/*
 * Rockchip RK3588 SoC
 *
 * Four Cortex-A55 and four Cortex-A76 cores with a GICv3. The memory map and
 * the interrupt numbers follow the device tree in the Linux kernel.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qobject/qlist.h"
#include "hw/arm/bsa.h"
#include "hw/arm/rk3588.h"
#include "hw/char/serial-mm.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/unimp.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "target/arm/kvm-consts.h"

#define RK3588_GICD_BASE        0xfe600000
#define RK3588_GICR_BASE        0xfe680000
#define RK3588_ITS_BASE         0xfe640000
#define RK3588_ITS_STRIDE       0x20000
#define RK3588_CRU_BASE         0xfd7c0000
#define RK3588_PMU_BASE         0xfd8d8000
#define RK3588_SDMMC_BASE       0xfe2c0000
#define RK3588_SDMMC_IRQ        203
#define RK3588_EMMC_BASE        0xfe2e0000
#define RK3588_EMMC_IRQ         205
#define RK3588_RNG_BASE         0xfe378000
#define RK3588_RNG_IRQ          400
#define RK3588_WDT_BASE         0xfeaf0000
#define RK3588_WDT_IRQ          315
#define RK3588_TIMER0_BASE      0xfeae0000
#define RK3588_TIMER0_IRQ       289
#define RK3588_SRAM1_BASE       0xfd600000
#define RK3588_SRAM1_SIZE       0x100000
#define RK3588_SRAM2_BASE       0xff001000
#define RK3588_SRAM2_SIZE       0xef000
#define RK3588_VOP_BASE         0xfdd90000
#define RK3588_VOP_MMU_BASE     0xfdd97e00
#define RK3588_VOP_IRQ          156
#define RK3588_HDMI0_BASE       0xfde80000
#define RK3588_HDMI0_IRQ        172
#define RK3588_HDPTX_BASE       0xfed60000
#define RK3588_HDPTX_GRF_BASE   0xfd5e0000
#define RK3588_USB2_BASE        0xfc800000
#define RK3588_USB2_STRIDE      0x80000
#define RK3588_USB2_OHCI        0x40000
#define RK3588_USB2_IRQ         215
#define RK3588_USB2_PORTS       6
#define RK3588_USB3_BASE        0xfc000000
#define RK3588_USB3_STRIDE      0x400000
#define RK3588_USB3_IRQ         220
#define RK3588_USBDP_PHY_BASE   0xfed80000
#define RK3588_IO_BASE          0xf0000000
#define RK3588_IO_SIZE          0x10000000
#define RK3588_PCIE_DBI_BASE    0xa40000000ULL
#define RK3588_PCIE_APB_BASE    0xfe150000
#define RK3588_PCIE_SMMU_BASE   0xfc900000
#define RK3588_CNTFRQ           24000000

/* SMC Calling Convention */
#define SMCCC_VERSION           0x80000000
#define SMCCC_VERSION_1_1       0x10001

/* The console of all boards, connected to the first serial port of QEMU */
#define RK3588_CONSOLE_UART     2

static const struct {
    const char *name;
    hwaddr addr;
    uint32_t size;
    uint32_t status_offset;
    uint32_t status_value;
    uint32_t status2_offset;
} rk3588_grfs[RK3588_NUM_GRFS] = {
    { "pmu1grf",        0xfd58a000, 0x2000 },
    /* SOC_STATUS1: a monitor is plugged into HDMI0 */
    { "sys-grf",        0xfd58c000, 0x1000, 0x384, 1 << 16 },
    { "vop-grf",        0xfd5a4000, 0x2000 },
    { "vo0-grf",        0xfd5a6000, 0x2000 },
    { "vo1-grf",        0xfd5a8000, 0x4000 },
    { "usb-grf",        0xfd5ac000, 0x4000 },
    { "php-grf",        0xfd5b0000, 0x1000 },
    { "pipe-phy0-grf",  0xfd5bc000, 0x1000 },
    { "pipe-phy1-grf",  0xfd5c0000, 0x1000 },
    { "pipe-phy2-grf",  0xfd5c4000, 0x1000 },
    { "usbdpphy0-grf",  0xfd5c8000, 0x4000 },
    { "usbdpphy1-grf",  0xfd5cc000, 0x4000 },
    { "usb2phy0-grf",   0xfd5d0000, 0x4000 },
    { "usb2phy1-grf",   0xfd5d4000, 0x4000 },
    { "usb2phy2-grf",   0xfd5d8000, 0x4000 },
    { "usb2phy3-grf",   0xfd5dc000, 0x4000 },
    { "ioc",            0xfd5f0000, 0x10000 },
    /* PHY0_STATUS1 and PHY1_STATUS1: the SRAM is initialized */
    { "pcie30phy-grf",  0xfd5b8000, 0x4000, 0x904, 1 << 0, 0xa04 },
};

static const struct {
    hwaddr addr;
    int irq;
} rk3588_uarts[RK3588_NUM_UARTS] = {
    { 0xfd890000, 331 },
    { 0xfeb40000, 332 },
    { 0xfeb50000, 333 },
    { 0xfeb60000, 334 },
    { 0xfeb70000, 335 },
    { 0xfeb80000, 336 },
    { 0xfeb90000, 337 },
    { 0xfeba0000, 338 },
    { 0xfebb0000, 339 },
    { 0xfebc0000, 340 },
}, rk3588_gpios[RK3588_NUM_GPIOS] = {
    { 0xfd8a0000, 277 },
    { 0xfec20000, 278 },
    { 0xfec30000, 279 },
    { 0xfec40000, 280 },
    { 0xfec50000, 281 },
}, rk3588_spis[RK3588_NUM_SPIS] = {
    { 0xfeb00000, 326 },
    { 0xfeb10000, 327 },
    { 0xfeb20000, 328 },
    { 0xfeb30000, 329 },
    { 0xfecb0000, 330 },
}, rk3588_i2cs[RK3588_NUM_I2CS] = {
    { 0xfd880000, 317 },
    { 0xfea90000, 318 },
    { 0xfeaa0000, 319 },
    { 0xfeab0000, 320 },
    { 0xfeac0000, 321 },
    { 0xfead0000, 322 },
    { 0xfec80000, 323 },
    { 0xfec90000, 324 },
    { 0xfeca0000, 325 },
};

#define RK3588_DMAC_EVENTS      16
#define RK3588_DMAC_PAGE        0x1000
#define RK3588_DMAC_REQUESTS    32

static const struct {
    hwaddr addr;
    int irq;
    int abort_irq;
    /* Receive requests of the UARTs */
    int uart_rx[4];
} rk3588_dmacs[RK3588_NUM_DMACS] = {
    { 0xfea10000, 86, 87, { 7, 9, 11, 13 } },
    { 0xfea30000, 88, 89, { 10, 12, 14, -1 } },
    { 0xfed10000, 90, 91, { 8, 10, 12, -1 } },
};

/* The parts of the EL3 firmware which QEMU's PSCI implementation lacks */
static const struct {
    const char *name;
    int intx_irq;
} rk3588_pcies[RK3588_NUM_PCIES] = {
    [RK3588_PCIE3X4]   = { "pcie3x4", 260 },
    [RK3588_PCIE3X2]   = { "pcie3x2", 255 },
    [RK3588_PCIE2X1L0] = { "pcie2x1l0", 240 },
    [RK3588_PCIE2X1L1] = { "pcie2x1l1", 245 },
    [RK3588_PCIE2X1L2] = { "pcie2x1l2", 250 },
};

/* Indexed by SMMUIrq */
static const int rk3588_pcie_smmu_irqs[] = {
    [SMMU_IRQ_EVTQ] = 369,
    [SMMU_IRQ_PRIQ] = 374,
    [SMMU_IRQ_CMD_SYNC] = 367,
    [SMMU_IRQ_GERROR] = 371,
};

static bool rk3588_firmware_call(ARMCPU *cpu, void *opaque)
{
    RK3588State *s = opaque;
    CPUARMState *env = &cpu->env;

    if (!is_a64(env)) {
        return false;
    }

    switch ((uint32_t)env->xregs[0]) {
    case QEMU_PSCI_1_0_FN_PSCI_FEATURES:
        /* Tells the guest that it may ask for the SMCCC version. */
        if ((uint32_t)env->xregs[1] != SMCCC_VERSION) {
            return false;
        }
        env->xregs[0] = 0;
        return true;
    case SMCCC_VERSION:
        env->xregs[0] = SMCCC_VERSION_1_1;
        return true;
    case RK3588_SCMI_SMC_ID:
        rk3588_scmi_process(&s->scmi);
        env->xregs[0] = 0;
        return true;
    default:
        return false;
    }
}

static void rk3588_init(Object *obj)
{
    RK3588State *s = RK3588(obj);
    int i;

    object_initialize_child(obj, "little-cluster", &s->little_cluster,
                            TYPE_CPU_CLUSTER);
    qdev_prop_set_uint32(DEVICE(&s->little_cluster), "cluster-id", 0);

    object_initialize_child(obj, "gic", &s->gic, gicv3_class_name());
    for (i = 0; i < RK3588_NUM_ITS; i++) {
        g_autofree char *name = g_strdup_printf("its%d", i);

        object_initialize_child(obj, name, &s->its[i], its_class_name());
    }
    for (i = 0; i < RK3588_NUM_PCIES; i++) {
        object_initialize_child(obj, rk3588_pcies[i].name, &s->pcie[i],
                                TYPE_RK3588_PCIE_HOST);
    }
    object_initialize_child(obj, "pcie-smmu", &s->pcie_smmu, TYPE_ARM_SMMUV3);
    object_initialize_child(obj, "cru", &s->cru, TYPE_RK3588_CRU);
    object_initialize_child(obj, "pmu", &s->pmu, TYPE_RK3588_PMU);
    object_initialize_child(obj, "scmi", &s->scmi, TYPE_RK3588_SCMI);
    object_initialize_child(obj, "sdmmc", &s->sdmmc, TYPE_DW_MSHC);
    object_initialize_child(obj, "timer0", &s->timer, TYPE_ROCKCHIP_TIMER);
    object_initialize_child(obj, "emmc", &s->emmc, TYPE_ROCKCHIP_DWCMSHC);
    object_initialize_child(obj, "wdt", &s->wdt, TYPE_DW_WDT);
    object_initialize_child(obj, "rng", &s->rng, TYPE_RK3588_RNG);

    for (i = 0; i < RK3588_NUM_USB2_HOSTS; i++) {
        g_autofree char *ehci = g_strdup_printf("ehci%d", i);
        g_autofree char *ohci = g_strdup_printf("ohci%d", i);

        object_initialize_child(obj, ehci, &s->ehci[i], TYPE_PLATFORM_EHCI);
        object_initialize_child(obj, ohci, &s->ohci[i], TYPE_SYSBUS_OHCI);
    }
    for (i = 0; i < RK3588_NUM_USB3S; i++) {
        g_autofree char *name = g_strdup_printf("usb3-%d", i);
        g_autofree char *phy = g_strdup_printf("usbdp-phy%d", i);

        object_initialize_child(obj, name, &s->usb3[i], TYPE_USB_DWC3);
        object_initialize_child(obj, phy, &s->usbdp_phy[i],
                                TYPE_RK3588_USBDP_PHY);
    }
    object_initialize_child(obj, "vop", &s->vop, TYPE_RK3588_VOP2);
    object_initialize_child(obj, "vop-irq", &s->vop_irq, TYPE_OR_IRQ);
    object_initialize_child(obj, "hdmi0", &s->hdmi0, TYPE_DW_HDMI_QP);
    for (i = 0; i < RK3588_VOP2_NUM_AXI; i++) {
        g_autofree char *name = g_strdup_printf("vop-mmu%d", i);

        object_initialize_child(obj, name, &s->vop_mmu[i],
                                TYPE_ROCKCHIP_IOMMU);
    }
    for (i = 0; i < RK3588_NUM_HDPTX_PHYS; i++) {
        g_autofree char *name = g_strdup_printf("hdptx-phy%d", i);

        object_initialize_child(obj, name, &s->hdptx_phy[i],
                                TYPE_RK3588_HDPTX_PHY);
    }
    for (i = 0; i < RK3588_NUM_I2CS; i++) {
        g_autofree char *name = g_strdup_printf("i2c%d", i);

        object_initialize_child(obj, name, &s->i2c[i], TYPE_RK3X_I2C);
    }
    for (i = 0; i < RK3588_NUM_DMACS; i++) {
        g_autofree char *name = g_strdup_printf("dmac%d-irq", i);

        object_initialize_child(obj, name, &s->dmac_irq[i], TYPE_OR_IRQ);
    }

    for (i = 0; i < RK3588_NUM_GRFS; i++) {
        object_initialize_child(obj, rk3588_grfs[i].name, &s->grf[i],
                                TYPE_ROCKCHIP_GRF);
    }
    for (i = 0; i < RK3588_NUM_GPIOS; i++) {
        g_autofree char *name = g_strdup_printf("gpio%d", i);

        object_initialize_child(obj, name, &s->gpio[i], TYPE_ROCKCHIP_GPIO);
    }
    for (i = 0; i < RK3588_NUM_SPIS; i++) {
        g_autofree char *name = g_strdup_printf("spi%d", i);

        object_initialize_child(obj, name, &s->spi[i], TYPE_ROCKCHIP_SPI);
    }
}

static bool rk3588_realize_cpus(RK3588State *s, unsigned num_cpus,
                                Error **errp)
{
    /* A cluster without CPUs can not be realized, so only create it on demand */
    if (num_cpus > RK3588_NUM_LITTLE_CPUS) {
        object_initialize_child(OBJECT(s), "big-cluster", &s->big_cluster,
                                TYPE_CPU_CLUSTER);
        qdev_prop_set_uint32(DEVICE(&s->big_cluster), "cluster-id", 1);
    }

    for (int i = 0; i < num_cpus; i++) {
        bool big = i >= RK3588_NUM_LITTLE_CPUS;
        CPUClusterState *cluster = big ? &s->big_cluster : &s->little_cluster;
        g_autofree char *name = g_strdup_printf("cpu%d", i);
        Object *cpu = OBJECT(&s->cpu[i]);

        object_initialize_child(OBJECT(cluster), name, &s->cpu[i],
                                big ? ARM_CPU_TYPE_NAME("cortex-a76") :
                                      ARM_CPU_TYPE_NAME("cortex-a55"));

        /* DynamIQ: all cores share one cluster and differ in Aff1 */
        object_property_set_int(cpu, "mp-affinity", i << ARM_AFF1_SHIFT,
                                &error_abort);
        object_property_set_int(cpu, "cntfrq", RK3588_CNTFRQ, &error_abort);
        object_property_set_int(cpu, "reset-cbar", RK3588_GICD_BASE,
                                &error_abort);
        if (i) {
            object_property_set_bool(cpu, "start-powered-off", true,
                                     &error_abort);
        }
        s->cpu[i].firmware_call = rk3588_firmware_call;
        s->cpu[i].firmware_call_opaque = s;
    }

    /* The clusters look for their CPUs when they get realized. */
    if (!qdev_realize(DEVICE(&s->little_cluster), NULL, errp)) {
        return false;
    }
    if (num_cpus > RK3588_NUM_LITTLE_CPUS &&
        !qdev_realize(DEVICE(&s->big_cluster), NULL, errp)) {
        return false;
    }

    for (int i = 0; i < num_cpus; i++) {
        if (!qdev_realize(DEVICE(&s->cpu[i]), NULL, errp)) {
            return false;
        }
    }
    return true;
}

static bool rk3588_realize_gic(RK3588State *s, unsigned num_cpus, Error **errp)
{
    static const int timer_irqs[] = {
        [GTIMER_PHYS] = ARCH_TIMER_NS_EL1_IRQ,
        [GTIMER_VIRT] = ARCH_TIMER_VIRT_IRQ,
        [GTIMER_HYP] = ARCH_TIMER_NS_EL2_IRQ,
        [GTIMER_SEC] = ARCH_TIMER_S_EL1_IRQ,
        [GTIMER_HYPVIRT] = ARCH_TIMER_NS_EL2_VIRT_IRQ,
    };
    SysBusDevice *sbd = SYS_BUS_DEVICE(&s->gic);
    DeviceState *gic = DEVICE(&s->gic);
    QList *redist_region_count = qlist_new();

    qdev_prop_set_uint32(gic, "num-cpu", num_cpus);
    qdev_prop_set_uint32(gic, "num-irq", RK3588_NUM_SPI_IRQS + GIC_INTERNAL);
    /*
     * Besides matching the hardware, two security states keep Linux from
     * disabling its interrupts when a core enters a sleep state. Nothing
     * would wake up the core otherwise.
     */
    qdev_prop_set_bit(gic, "has-security-extensions", true);
    qdev_prop_set_bit(gic, "has-lpi", true);
    qlist_append_int(redist_region_count, num_cpus);
    qdev_prop_set_array(gic, "redist-region-count", redist_region_count);
    object_property_set_link(OBJECT(gic), "sysmem",
                             OBJECT(get_system_memory()), &error_abort);
    if (!sysbus_realize(sbd, errp)) {
        return false;
    }
    sysbus_mmio_map(sbd, 0, RK3588_GICD_BASE);
    sysbus_mmio_map(sbd, 1, RK3588_GICR_BASE);

    for (int i = 0; i < num_cpus; i++) {
        DeviceState *cpu = DEVICE(&s->cpu[i]);
        int base = RK3588_NUM_SPI_IRQS + i * GIC_INTERNAL;

        for (int j = 0; j < ARRAY_SIZE(timer_irqs); j++) {
            qdev_connect_gpio_out(cpu, j,
                                  qdev_get_gpio_in(gic, base + timer_irqs[j]));
        }
        qdev_connect_gpio_out_named(cpu, "gicv3-maintenance-interrupt", 0,
                                    qdev_get_gpio_in(gic, base +
                                                     ARCH_GIC_MAINT_IRQ));
        qdev_connect_gpio_out_named(cpu, "pmu-interrupt", 0,
                                    qdev_get_gpio_in(gic, base +
                                                     VIRTUAL_PMU_IRQ));

        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
        sysbus_connect_irq(sbd, i + num_cpus,
                           qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
        sysbus_connect_irq(sbd, i + 2 * num_cpus,
                           qdev_get_gpio_in(cpu, ARM_CPU_VIRQ));
        sysbus_connect_irq(sbd, i + 3 * num_cpus,
                           qdev_get_gpio_in(cpu, ARM_CPU_VFIQ));
    }
    return true;
}

/* Realize a device with one register block and at most one interrupt. */
static bool rk3588_realize_dev(RK3588State *s, void *dev, hwaddr addr, int irq,
                               Error **errp)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!sysbus_realize(sbd, errp)) {
        return false;
    }
    sysbus_mmio_map(sbd, 0, addr);
    if (irq >= 0) {
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(DEVICE(&s->gic), irq));
    }
    return true;
}

static bool rk3588_realize_dmac(RK3588State *s, int n, Error **errp)
{
    DeviceState *gic = DEVICE(&s->gic);
    DeviceState *dmac = qdev_new("pl330");
    DeviceState *orgate = DEVICE(&s->dmac_irq[n]);
    g_autofree char *name = g_strdup_printf("dmac%d", n);

    object_property_add_child(OBJECT(s), name, OBJECT(dmac));
    s->dmac[n] = dmac;
    object_property_set_link(OBJECT(dmac), "memory",
                             OBJECT(get_system_memory()), &error_abort);
    qdev_prop_set_uint8(dmac, "num_events", RK3588_DMAC_EVENTS);
    qdev_prop_set_uint8(dmac, "num_periph_req", RK3588_DMAC_REQUESTS);
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(dmac), errp)) {
        return false;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(dmac), 0, rk3588_dmacs[n].addr);

    /* The window is 16 KiB and the ID registers are read from its last page */
    memory_region_init_alias(&s->dmac_id[n], OBJECT(s), "dmac-id",
                             sysbus_mmio_get_region(SYS_BUS_DEVICE(dmac), 0),
                             0, RK3588_DMAC_PAGE);
    memory_region_add_subregion(get_system_memory(),
                                rk3588_dmacs[n].addr + 3 * RK3588_DMAC_PAGE,
                                &s->dmac_id[n]);

    /* All events share one interrupt */
    object_property_set_int(OBJECT(orgate), "num-lines", RK3588_DMAC_EVENTS,
                            &error_abort);
    if (!qdev_realize(orgate, NULL, errp)) {
        return false;
    }
    qdev_connect_gpio_out(orgate, 0,
                          qdev_get_gpio_in(gic, rk3588_dmacs[n].irq));
    sysbus_connect_irq(SYS_BUS_DEVICE(dmac), 0,
                       qdev_get_gpio_in(gic, rk3588_dmacs[n].abort_irq));
    for (int i = 0; i < RK3588_DMAC_EVENTS; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dmac), i + 1,
                           qdev_get_gpio_in(orgate, i));
    }
    return true;
}

static void rk3588_reset_exit(Object *obj, ResetType type)
{
    RK3588State *s = RK3588(obj);

    /*
     * The UART model has no DMA request lines and PL330 takes unconnected
     * requests as always active. That is fine for transmitting, but would
     * read endless garbage, so never request a receive transfer. Drivers
     * then fetch the data from the FIFO.
     */
    for (int i = 0; i < RK3588_NUM_DMACS; i++) {
        for (int j = 0; j < ARRAY_SIZE(rk3588_dmacs[i].uart_rx); j++) {
            if (rk3588_dmacs[i].uart_rx[j] >= 0) {
                qemu_irq_raise(qdev_get_gpio_in(s->dmac[i],
                                                rk3588_dmacs[i].uart_rx[j]));
            }
        }
    }
}

static bool rk3588_realize_display(RK3588State *s, Error **errp)
{
    DeviceState *orgate = DEVICE(&s->vop_irq);

    /* The video output processor and its two MMUs share one interrupt */
    object_property_set_int(OBJECT(orgate), "num-lines",
                            RK3588_VOP2_NUM_AXI + 1, &error_abort);
    if (!qdev_realize(orgate, NULL, errp)) {
        return false;
    }
    qdev_connect_gpio_out(orgate, 0,
                          qdev_get_gpio_in(DEVICE(&s->gic), RK3588_VOP_IRQ));

    for (int i = 0; i < RK3588_VOP2_NUM_AXI; i++) {
        g_autofree char *link = g_strdup_printf("dma%d", i);

        if (!rk3588_realize_dev(s, &s->vop_mmu[i],
                                RK3588_VOP_MMU_BASE + i * 0x100, -1, errp)) {
            return false;
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->vop_mmu[i]), 0,
                           qdev_get_gpio_in(orgate, i + 1));
        object_property_set_link(OBJECT(&s->vop), link,
                                 OBJECT(&s->vop_mmu[i].dma), &error_abort);
    }
    if (!rk3588_realize_dev(s, &s->vop, RK3588_VOP_BASE, -1, errp)) {
        return false;
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->vop), 0,
                       qdev_get_gpio_in(orgate, 0));

    for (int i = 0; i < RK3588_NUM_HDPTX_PHYS; i++) {
        if (!rk3588_realize_dev(s, &s->hdptx_phy[i],
                                RK3588_HDPTX_BASE + i * 0x10000, -1, errp)) {
            return false;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->hdptx_phy[i]), 1,
                        RK3588_HDPTX_GRF_BASE + i * 0x4000);
    }
    return rk3588_realize_dev(s, &s->hdmi0, RK3588_HDMI0_BASE,
                              RK3588_HDMI0_IRQ, errp);
}

static bool rk3588_realize_usb(RK3588State *s, Error **errp)
{
    DeviceState *gic = DEVICE(&s->gic);

    for (int i = 0; i < RK3588_NUM_USB2_HOSTS; i++) {
        hwaddr base = RK3588_USB2_BASE + i * RK3588_USB2_STRIDE;
        /* Each EHCI controller creates the bus its companion shares */
        g_autofree char *bus = g_strdup_printf("usb-bus.%d", i);

        object_property_set_bool(OBJECT(&s->ehci[i]), "companion-enable", true,
                                 &error_abort);
        object_property_set_str(OBJECT(&s->ohci[i]), "masterbus", bus,
                                &error_abort);
        object_property_set_uint(OBJECT(&s->ohci[i]), "num-ports",
                                 RK3588_USB2_PORTS, &error_abort);
        if (!rk3588_realize_dev(s, &s->ehci[i], base,
                                RK3588_USB2_IRQ + i * 3, errp) ||
            !rk3588_realize_dev(s, &s->ohci[i], base + RK3588_USB2_OHCI,
                                RK3588_USB2_IRQ + i * 3 + 1, errp)) {
            return false;
        }
    }

    for (int i = 0; i < RK3588_NUM_USB3S; i++) {
        DeviceState *xhci = DEVICE(&s->usb3[i].sysbus_xhci);

        /* The hardware has one port each, more avoid having to add hubs */
        qdev_prop_set_uint32(xhci, "p2", 4);
        qdev_prop_set_uint32(xhci, "p3", 4);
        qdev_prop_set_uint32(xhci, "slots", 64);
        if (!rk3588_realize_dev(s, &s->usb3[i],
                                RK3588_USB3_BASE + i * RK3588_USB3_STRIDE,
                                -1, errp) ||
            !rk3588_realize_dev(s, &s->usbdp_phy[i],
                                RK3588_USBDP_PHY_BASE + i * 0x10000,
                                -1, errp)) {
            return false;
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(xhci), 0,
                           qdev_get_gpio_in(gic, RK3588_USB3_IRQ + i));
    }
    return true;
}

static bool rk3588_realize_pcie(RK3588State *s, Error **errp)
{
    DeviceState *gic = DEVICE(&s->gic);
    SMMUState *smmu = ARM_SMMU(&s->pcie_smmu);

    for (int i = 0; i < RK3588_NUM_ITS; i++) {
        object_property_set_link(OBJECT(&s->its[i]), "parent-gicv3",
                                 OBJECT(gic), &error_abort);
        if (!rk3588_realize_dev(s, &s->its[i],
                                RK3588_ITS_BASE + i * RK3588_ITS_STRIDE,
                                -1, errp)) {
            return false;
        }
    }

    for (int i = 0; i < RK3588_NUM_PCIES; i++) {
        SysBusDevice *sbd = SYS_BUS_DEVICE(&s->pcie[i]);

        qdev_prop_set_string(DEVICE(sbd), "bus-name", rk3588_pcies[i].name);
        if (!rk3588_realize_dev(s, sbd, RK3588_PCIE_DBI_BASE +
                                i * RK3588_PCIE_DBI_SIZE,
                                rk3588_pcies[i].intx_irq, errp)) {
            return false;
        }
        sysbus_mmio_map(sbd, 1, RK3588_PCIE_APB_BASE +
                        i * RK3588_PCIE_APB_SIZE);
    }

    /* One SMMU translates for all controllers */
    object_property_set_link(OBJECT(smmu), "primary-bus",
                             OBJECT(PCI_HOST_BRIDGE(&s->pcie[0])->bus),
                             &error_abort);
    object_property_set_link(OBJECT(smmu), "memory",
                             OBJECT(get_system_memory()), &error_abort);
    if (!rk3588_realize_dev(s, smmu, RK3588_PCIE_SMMU_BASE, -1, errp)) {
        return false;
    }
    for (int i = 0; i < ARRAY_SIZE(rk3588_pcie_smmu_irqs); i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(smmu), i,
                           qdev_get_gpio_in(gic, rk3588_pcie_smmu_irqs[i]));
    }
    for (int i = 1; i < RK3588_NUM_PCIES; i++) {
        pci_setup_iommu(PCI_HOST_BRIDGE(&s->pcie[i])->bus, smmu->iommu_ops,
                        smmu);
    }
    return true;
}

static void rk3588_realize(DeviceState *dev, Error **errp)
{
    RK3588State *s = RK3588(dev);
    MachineState *ms = MACHINE(qdev_get_machine());
    MemoryRegion *sysmem = get_system_memory();
    int i, port = 0;

    if (ms->smp.cpus > RK3588_NUM_CPUS) {
        error_setg(errp, "%s: at most %d CPUs are supported", TYPE_RK3588,
                   RK3588_NUM_CPUS);
        return;
    }

    if (!rk3588_realize_cpus(s, ms->smp.cpus, errp) ||
        !rk3588_realize_gic(s, ms->smp.cpus, errp)) {
        return;
    }

    /* Everything that is not modelled reads as zero */
    create_unimplemented_device("rk3588-io", RK3588_IO_BASE, RK3588_IO_SIZE);

    if (!memory_region_init_ram(&s->sram1, OBJECT(dev), "rk3588.sram1",
                                RK3588_SRAM1_SIZE, errp) ||
        !memory_region_init_ram(&s->sram2, OBJECT(dev), "rk3588.sram2",
                                RK3588_SRAM2_SIZE, errp)) {
        return;
    }
    memory_region_add_subregion(sysmem, RK3588_SRAM1_BASE, &s->sram1);
    memory_region_add_subregion(sysmem, RK3588_SRAM2_BASE, &s->sram2);

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->scmi), errp) ||
        !rk3588_realize_dev(s, &s->cru, RK3588_CRU_BASE, -1, errp) ||
        !rk3588_realize_dev(s, &s->pmu, RK3588_PMU_BASE, -1, errp) ||
        !rk3588_realize_dev(s, &s->sdmmc, RK3588_SDMMC_BASE, RK3588_SDMMC_IRQ,
                            errp) ||
        !rk3588_realize_dev(s, &s->timer, RK3588_TIMER0_BASE,
                            RK3588_TIMER0_IRQ, errp) ||
        !rk3588_realize_dev(s, &s->emmc, RK3588_EMMC_BASE, RK3588_EMMC_IRQ,
                            errp) ||
        !rk3588_realize_dev(s, &s->wdt, RK3588_WDT_BASE, RK3588_WDT_IRQ,
                            errp) ||
        !rk3588_realize_dev(s, &s->rng, RK3588_RNG_BASE, RK3588_RNG_IRQ,
                            errp)) {
        return;
    }

    if (!rk3588_realize_display(s, errp) || !rk3588_realize_usb(s, errp) ||
        !rk3588_realize_pcie(s, errp)) {
        return;
    }
    for (i = 0; i < RK3588_NUM_DMACS; i++) {
        if (!rk3588_realize_dmac(s, i, errp)) {
            return;
        }
    }
    for (i = 0; i < RK3588_NUM_I2CS; i++) {
        if (!rk3588_realize_dev(s, &s->i2c[i], rk3588_i2cs[i].addr,
                                rk3588_i2cs[i].irq, errp)) {
            return;
        }
    }

    for (i = 0; i < RK3588_NUM_GRFS; i++) {
        qdev_prop_set_uint32(DEVICE(&s->grf[i]), "size", rk3588_grfs[i].size);
        qdev_prop_set_uint32(DEVICE(&s->grf[i]), "status-offset",
                             rk3588_grfs[i].status_offset);
        qdev_prop_set_uint32(DEVICE(&s->grf[i]), "status-value",
                             rk3588_grfs[i].status_value);
        qdev_prop_set_uint32(DEVICE(&s->grf[i]), "status2-offset",
                             rk3588_grfs[i].status2_offset);
        if (!rk3588_realize_dev(s, &s->grf[i], rk3588_grfs[i].addr, -1,
                                errp)) {
            return;
        }
    }
    for (i = 0; i < RK3588_NUM_GPIOS; i++) {
        if (!rk3588_realize_dev(s, &s->gpio[i], rk3588_gpios[i].addr,
                                rk3588_gpios[i].irq, errp)) {
            return;
        }
    }
    for (i = 0; i < RK3588_NUM_SPIS; i++) {
        if (!rk3588_realize_dev(s, &s->spi[i], rk3588_spis[i].addr,
                                rk3588_spis[i].irq, errp)) {
            return;
        }
    }

    /* The console comes first, followed by the other ports in order. */
    for (i = -1; i < RK3588_NUM_UARTS; i++) {
        int uart = i < 0 ? RK3588_CONSOLE_UART : i;

        if (i == RK3588_CONSOLE_UART) {
            continue;
        }
        serial_mm_init(sysmem, rk3588_uarts[uart].addr, 2,
                       qdev_get_gpio_in(DEVICE(&s->gic),
                                        rk3588_uarts[uart].irq),
                       24000000 / 16, serial_hd(port++), DEVICE_LITTLE_ENDIAN);
    }
}

static void rk3588_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.exit = rk3588_reset_exit;
    dc->realize = rk3588_realize;
    dc->desc = "Rockchip RK3588 SoC";
    /* Uses serial_hd() and the machine's CPU topology */
    dc->user_creatable = false;
}

static const TypeInfo rk3588_types[] = {
    {
        .name = TYPE_RK3588,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RK3588State),
        .instance_init = rk3588_init,
        .class_init = rk3588_class_init,
    },
};

DEFINE_TYPES(rk3588_types)
