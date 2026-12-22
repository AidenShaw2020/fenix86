/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "guest_power.h"
#include "laptop_power.h"
#include <uacpi/namespace.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include "events.h"

static AcpiPower snapshot;

static bool battery_package(uacpi_namespace_node *node, const char *name,
                            const uint8_t *indices, uint32_t *output, unsigned count)
{
    uacpi_object *result;
    if (uacpi_eval_package(node, name, NULL, &result) != UACPI_STATUS_OK)
        return false;
    uacpi_object_array values;
    const bool unpacked = uacpi_object_get_package(result, &values) == UACPI_STATUS_OK;
    if (unpacked) {
        for (unsigned i = 0; i < count; ++i) {
            uacpi_u64 value;
            output[i] = indices[i] < values.count &&
                        uacpi_object_get_integer(values.objects[indices[i]], &value) == UACPI_STATUS_OK &&
                        value <= INT32_MAX ? (uint32_t)value : UINT32_MAX;
        }
    }
    uacpi_object_unref(result);
    return unpacked;
}

static uint32_t convert_charge_units(uint32_t value, uint32_t millivolts)
{
    if (value == UINT32_MAX || millivolts == UINT32_MAX || !millivolts)
        return UINT32_MAX;
    uint64_t converted = ((uint64_t)value * millivolts + 500) / 1000;
    return converted <= INT32_MAX ? (uint32_t)converted : UINT32_MAX;
}

/* Cache raw units per bay. Converted guest values cannot be used to
 * interpret a later _BST charge sample. Never cache an unknown unit. */
typedef struct {
    uacpi_namespace_node *owner;
    uint32_t info[BARE_BATTERY_INFO_COUNT];
} PackInfo;

static PackInfo packs[ACPI_BATTERY_COUNT];

static void sample_bay(uacpi_namespace_node *node, AcpiBattery *battery, BareLaptopPower *osd,
                       PackInfo *pack_info, bool invalidate)
{
    uint32_t status;
    if (invalidate || pack_info->owner != node)
        pack_info->owner = NULL;
    if (uacpi_eval_sta(node, &status) != UACPI_STATUS_OK) {
        pack_info->owner = NULL;
        return;
    }
    if (!(status & 0x10)) {
        pack_info->owner = NULL;
        /* ACPI reports the bay itself as present even when its pack is out. */
        *battery = (AcpiBattery){.value = {[ACPI_BAT_STATUS] = 0x0f}};
        return;
    }

    static const uint8_t bst_indices[] = {0, 1, 2, 3};
    _Static_assert((int)BARE_BATTERY_INFO_COUNT == (int)ACPI_BAT_STATE, "battery static field order");
    uint32_t *info = pack_info->info;
    if (!pack_info->owner) {
        bare_laptop_battery_static(node, info);
        if (info[BARE_BATTERY_INFO_UNIT] <= 1)
            pack_info->owner = node;
    }
    AcpiBattery current = {.value = {[ACPI_BAT_STATUS] = 0x1f}};
    for (unsigned i = ACPI_BAT_DESIGN; i < ACPI_BAT_FIELDS; ++i)
        current.value[i] = UINT32_MAX;
    for (unsigned i = ACPI_BAT_DESIGN; i < ACPI_BAT_STATE; ++i)
        current.value[i] = info[i] <= INT32_MAX ? info[i] : UINT32_MAX;
    battery_package(node, "_BST", bst_indices, &current.value[ACPI_BAT_STATE], sizeof(bst_indices));

    /* The OSD and the guest share one firmware reading. Compute the
     * percentage before charge-to-energy conversion and rounding. */
    BareBattery *pack = &osd->battery[osd->battery_count++];
    uint32_t state = current.value[ACPI_BAT_STATE];
    uint32_t full = current.value[ACPI_BAT_FULL], remaining = current.value[ACPI_BAT_REMAINING];
    *pack = (BareBattery){.percent = BARE_BATTERY_UNKNOWN_PERCENT};
    if (state != UINT32_MAX) {
        pack->state_known = true;
        pack->discharging = (state & 1) != 0;
        pack->charging = (state & 2) != 0;
        pack->critical = (state & 4) != 0;
    }
    if (full && full != UINT32_MAX && remaining != UINT32_MAX)
        pack->percent = remaining >= full ? 100 : (uint8_t)(((uint64_t)remaining * 100 + full / 2) / full);

    /* A guest can combine multiple packs only when they use the same units. */
    const uint32_t unit = info[BARE_BATTERY_INFO_UNIT];
    if (unit != 0) {
        const uint32_t nominal = unit == 1 ? current.value[ACPI_BAT_DESIGN_VOLTAGE] : UINT32_MAX;
        current.value[ACPI_BAT_DESIGN] = convert_charge_units(current.value[ACPI_BAT_DESIGN], nominal);
        current.value[ACPI_BAT_FULL] = convert_charge_units(current.value[ACPI_BAT_FULL], nominal);
        for (unsigned i = ACPI_BAT_WARNING; i <= ACPI_BAT_GRANULARITY2; ++i)
            current.value[i] = convert_charge_units(current.value[i], nominal);
        current.value[ACPI_BAT_REMAINING] = convert_charge_units(current.value[ACPI_BAT_REMAINING], nominal);
        current.value[ACPI_BAT_RATE] = convert_charge_units(current.value[ACPI_BAT_RATE],
            unit == 1 ? current.value[ACPI_BAT_VOLTAGE] : UINT32_MAX);
    }
    if (current.value[ACPI_BAT_TECH] > 1)
        current.value[ACPI_BAT_TECH] = 0;
    if (current.value[ACPI_BAT_STATE] != UINT32_MAX)
        current.value[ACPI_BAT_STATE] &= 7;
    *battery = current;
}

const AcpiPower *bare_guest_power_sample(BareLaptopPower *osd, unsigned events)
{
    _Static_assert((int)EVENT_DEVICE_LIMIT <= (int)ACPI_BATTERY_COUNT &&
                   (int)EVENT_DEVICE_LIMIT <= (int)BARE_LAPTOP_MAX_BATTERIES, "battery array bounds");
    if (events & EVENT_AC) {
        osd->ac = bare_laptop_ac_read();
        if (osd->ac != BARE_AC_UNKNOWN)
            snapshot.adapter = osd->ac == BARE_AC_ONLINE ? ACPI_ADAPTER_ONLINE : ACPI_ADAPTER_OFFLINE;
    }
    if (events & EVENT_BATTERY) {
        osd->battery_count = 0;
        osd->battery_list_incomplete = bare_event_overflow(EVENT_BATTERY);
        for (unsigned i = 0; i < ACPI_BATTERY_COUNT; ++i) {
            uacpi_namespace_node *node = bare_event_node(EVENT_BATTERY, i);
            if (!node)
                break;
            sample_bay(node, &snapshot.battery[i], osd, &packs[i], events & EVENT_BATTERY_INFO);
        }
    }
    return &snapshot;
}
