/*
 * Xunlong Orange Pi 5 Plus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/arm/boot.h"
#include "hw/arm/rk3588.h"
#include "hw/arm/rk3588_guard.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/ssi/ssi.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/device_tree.h"
#include "system/qtest.h"

#define TYPE_ORANGEPI5_PLUS_MACHINE MACHINE_TYPE_NAME("orangepi5-plus")
OBJECT_DECLARE_SIMPLE_TYPE(OrangePi5PlusState, ORANGEPI5_PLUS_MACHINE)

struct OrangePi5PlusState {
    MachineState parent_obj;

    RK3588State soc;
    struct arm_boot_info boot_info;
    MemoryRegion ram_low;
    MemoryRegion ram_high;
    bool strict;
    char *strict_log;
    char *strict_symbols;
};

/* The firmware keeps the first 2 MiB of DRAM for itself. */
#define FIRMWARE_RAM_SIZE   (2 * MiB)

/* GPIO0_A4, active low */
#define SD_DETECT_PIN       4

/* The RK806 PMIC is on SPI2 */
#define PMIC_SPI            2

static void orangepi5_plus_modify_dtb(const struct arm_boot_info *info,
                                      void *fdt)
{
    OrangePi5PlusState *s = container_of(info, OrangePi5PlusState, boot_info);
    uint64_t ram_size = MACHINE(s)->ram_size;
    uint64_t low = MIN(ram_size, RK3588_LOW_RAM_SIZE);
    g_auto(GStrv) nodes = NULL;

    /* Describe the RAM the same way as the boot loader does. */
    nodes = qemu_fdt_node_unit_path(fdt, "memory", &error_fatal);
    for (int i = 0; nodes[i]; i++) {
        qemu_fdt_nop_node(fdt, nodes[i]);
    }
    qemu_fdt_add_subnode(fdt, "/memory");
    qemu_fdt_setprop_string(fdt, "/memory", "device_type", "memory");
    if (ram_size > low) {
        qemu_fdt_setprop_sized_cells(fdt, "/memory", "reg",
                                     2, (uint64_t)FIRMWARE_RAM_SIZE,
                                     2, low - FIRMWARE_RAM_SIZE,
                                     2, RK3588_HIGH_RAM_BASE,
                                     2, ram_size - low);
    } else {
        qemu_fdt_setprop_sized_cells(fdt, "/memory", "reg",
                                     2, (uint64_t)FIRMWARE_RAM_SIZE,
                                     2, low - FIRMWARE_RAM_SIZE);
    }
}

/*
 * The board has two Realtek RTL8125 Ethernet controllers, which are not
 * modelled. Put the configured network cards in their place.
 */
static void orangepi5_plus_create_nics(OrangePi5PlusState *s)
{
    static const int ports[] = { RK3588_PCIE2X1L2, RK3588_PCIE2X1L1 };
    MachineClass *mc = MACHINE_GET_CLASS(s);

    for (int i = 0; i < ARRAY_SIZE(ports); i++) {
        DeviceState *nic = qemu_create_nic_device(mc->default_nic, true, NULL);
        PCIBridge *port = PCI_BRIDGE(&s->soc.pcie[ports[i]].root_port);

        if (nic) {
            qdev_realize_and_unref(nic, BUS(pci_bridge_get_sec_bus(port)),
                                   &error_fatal);
        }
    }
}

static void orangepi5_plus_init(MachineState *machine)
{
    OrangePi5PlusState *s = ORANGEPI5_PLUS_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    uint64_t low = MIN(machine->ram_size, RK3588_LOW_RAM_SIZE);
    DriveInfo *di;
    DeviceState *pmic;

    if (machine->ram_size > RK3588_MAX_RAM_SIZE) {
        error_report("at most %d GiB of RAM are supported",
                     (int)(RK3588_MAX_RAM_SIZE / GiB));
        exit(1);
    }
    if (machine->ram_size < 64 * MiB) {
        error_report("at least 64 MiB of RAM are required");
        exit(1);
    }

    memory_region_init_alias(&s->ram_low, OBJECT(machine), "ram-low",
                             machine->ram, 0, low);
    memory_region_add_subregion(sysmem, 0, &s->ram_low);
    if (machine->ram_size > low) {
        memory_region_init_alias(&s->ram_high, OBJECT(machine), "ram-high",
                                 machine->ram, low, machine->ram_size - low);
        memory_region_add_subregion(sysmem, RK3588_HIGH_RAM_BASE,
                                    &s->ram_high);
    }

    object_initialize_child(OBJECT(machine), "soc", &s->soc, TYPE_RK3588);
    sysbus_realize(SYS_BUS_DEVICE(&s->soc), &error_fatal);
    if (s->strict || s->strict_log || s->strict_symbols) {
        rk3588_guard_init(&s->soc, s->strict_log, s->strict_symbols,
                          &error_fatal);
    }

    pmic = ssi_create_peripheral(s->soc.spi[PMIC_SPI].bus, "rk806");
    qdev_connect_gpio_out_named(DEVICE(&s->soc.spi[PMIC_SPI]), "cs", 0,
                                qdev_get_gpio_in_named(pmic, SSI_GPIO_CS, 0));

    di = drive_get(IF_SD, 0, 0);
    if (di) {
        DeviceState *card = qdev_new(TYPE_SD_CARD);

        qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(di),
                                &error_fatal);
        qdev_realize_and_unref(card, BUS(&s->soc.sdmmc.sdbus), &error_fatal);
        qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->soc.gpio[0]), SD_DETECT_PIN),
                     0);
    }

    di = drive_get(IF_SD, 0, 1);
    if (di) {
        DeviceState *card = qdev_new(TYPE_EMMC);
        BusState *bus = qdev_get_child_bus(DEVICE(&s->soc.emmc.sdhci),
                                           "sd-bus");

        qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(di),
                                &error_fatal);
        qdev_realize_and_unref(card, bus, &error_fatal);
    }

    /* Voltage regulators of the big CPU clusters and the NPU, and the RTC */
    i2c_slave_create_simple(s->soc.i2c[0].bus, "rk8602", 0x42);
    i2c_slave_create_simple(s->soc.i2c[0].bus, "rk8602", 0x43);
    i2c_slave_create_simple(s->soc.i2c[1].bus, "rk8602", 0x42);
    i2c_slave_create_simple(s->soc.i2c[6].bus, "hym8563", 0x51);

    orangepi5_plus_create_nics(s);

    s->boot_info = (struct arm_boot_info) {
        .loader_start = 0,
        .board_id = -1,
        .ram_size = low,
        .psci_conduit = QEMU_PSCI_CONDUIT_SMC,
        .elf_after_firmware = true,
        .modify_dtb = orangepi5_plus_modify_dtb,
    };
    if (!qtest_enabled()) {
        arm_load_kernel(&s->soc.cpu[0], machine, &s->boot_info);
        if (machine->kernel_filename) {
            rk3588_guard_check_entry(s->boot_info.entry, FIRMWARE_RAM_SIZE);
        }
    }
}

static bool orangepi5_plus_get_strict(Object *obj, Error **errp)
{
    return ORANGEPI5_PLUS_MACHINE(obj)->strict;
}

static void orangepi5_plus_set_strict(Object *obj, bool value, Error **errp)
{
    ORANGEPI5_PLUS_MACHINE(obj)->strict = value;
}

static char *orangepi5_plus_get_strict_log(Object *obj, Error **errp)
{
    return g_strdup(ORANGEPI5_PLUS_MACHINE(obj)->strict_log);
}

static void orangepi5_plus_set_strict_log(Object *obj, const char *value,
                                          Error **errp)
{
    OrangePi5PlusState *s = ORANGEPI5_PLUS_MACHINE(obj);

    g_free(s->strict_log);
    s->strict_log = g_strdup(value);
}

static char *orangepi5_plus_get_strict_symbols(Object *obj, Error **errp)
{
    return g_strdup(ORANGEPI5_PLUS_MACHINE(obj)->strict_symbols);
}

static void orangepi5_plus_set_strict_symbols(Object *obj, const char *value,
                                              Error **errp)
{
    OrangePi5PlusState *s = ORANGEPI5_PLUS_MACHINE(obj);

    g_free(s->strict_symbols);
    s->strict_symbols = g_strdup(value);
}

static void orangepi5_plus_finalize(Object *obj)
{
    OrangePi5PlusState *s = ORANGEPI5_PLUS_MACHINE(obj);

    g_free(s->strict_log);
    g_free(s->strict_symbols);
}

static void orangepi5_plus_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Orange Pi 5 Plus (RK3588, 4x Cortex-A55 + 4x Cortex-A76)";
    mc->init = orangepi5_plus_init;
    mc->min_cpus = 1;
    mc->max_cpus = RK3588_NUM_CPUS;
    mc->default_cpus = RK3588_NUM_CPUS;
    mc->default_ram_size = 4 * GiB;
    mc->default_ram_id = "orangepi5-plus.ram";
    mc->block_default_type = IF_SD;
    mc->default_nic = "e1000e";
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;

    object_class_property_add_bool(oc, "strict", orangepi5_plus_get_strict,
                                   orangepi5_plus_set_strict);
    object_class_property_set_description(oc, "strict",
        "Let accesses fail that would fail on the real board, and explain "
        "mistakes of the guest");
    object_class_property_add_str(oc, "strict-log",
                                  orangepi5_plus_get_strict_log,
                                  orangepi5_plus_set_strict_log);
    object_class_property_set_description(oc, "strict-log",
        "Write the explanations of the strict mode to this file");
    object_class_property_add_str(oc, "strict-symbols",
                                  orangepi5_plus_get_strict_symbols,
                                  orangepi5_plus_set_strict_symbols);
    object_class_property_set_description(oc, "strict-symbols",
        "ELF file with function names for the explanations");
}

static const TypeInfo orangepi5_plus_types[] = {
    {
        .name = TYPE_ORANGEPI5_PLUS_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(OrangePi5PlusState),
        .instance_finalize = orangepi5_plus_finalize,
        .class_init = orangepi5_plus_class_init,
    },
};

DEFINE_TYPES(orangepi5_plus_types)
