/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "laptop_power.h"
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include "events.h"
#include "acpi_platform.h"
#include <uacpi/acpi.h>

static bool package_integer(uacpi_object_array values, unsigned index, uacpi_u64 *value)
{
    return index < values.count &&
           uacpi_object_get_integer(values.objects[index], value) == UACPI_STATUS_OK;
}

static bool battery_information(uacpi_namespace_node *node, bool extended,
                                uint32_t info[BARE_BATTERY_INFO_COUNT], uint32_t *unit)
{
    static const uint8_t bix_indices[] = {1, 2, 3, 4, 5, 6, 7, 14, 15};
    const unsigned unit_index = extended ? 1 : 0;
    const unsigned full_index = extended ? 3 : 2;
    uacpi_object *result;
    if (uacpi_eval_package(node, extended ? "_BIX" : "_BIF", NULL, &result) != UACPI_STATUS_OK)
        return false;
    uacpi_object_array values;
    uacpi_u64 revision, power_unit, full;
    bool valid = uacpi_object_get_package(result, &values) == UACPI_STATUS_OK &&
                 (!extended || (package_integer(values, 0, &revision) && revision <= 1)) &&
                 package_integer(values, unit_index, &power_unit) && power_unit <= 1;
    if (valid) {
        *unit = (uint32_t)power_unit;
        valid = package_integer(values, full_index, &full) && full <= UINT32_MAX &&
                (!extended || full != 0);
    }
    if (valid) {
        for (unsigned i = 0; i < BARE_BATTERY_INFO_COUNT; ++i) {
            uacpi_u64 value;
            const unsigned offset = extended ? bix_indices[i] : i;
            info[i] = package_integer(values, offset, &value) && value <= UINT32_MAX ?
                      (uint32_t)value : UINT32_MAX;
        }
    }
    uacpi_object_unref(result);
    return valid;
}

void bare_laptop_battery_static(uacpi_namespace_node *node, uint32_t info[BARE_BATTERY_INFO_COUNT])
{
    uint32_t bix_unit = UINT32_MAX, bif_unit = UINT32_MAX;
    if (battery_information(node, true, info, &bix_unit))
        return;
    /* _BST shares the unit with static metadata. A recognizable _BIX unit
       rules out an incompatible _BIF even when _BIX has a malformed field. */
    if (battery_information(node, false, info, &bif_unit) &&
        (bix_unit == UINT32_MAX || bix_unit == bif_unit))
        return;
    for (unsigned i = 0; i < BARE_BATTERY_INFO_COUNT; ++i)
        info[i] = UINT32_MAX;
}

static bool available(uacpi_namespace_node *node)
{
    uacpi_u32 flags;
    return uacpi_eval_sta(node, &flags) == UACPI_STATUS_OK &&
           (flags & (ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_FUNCTIONING));
}

BareLid bare_laptop_lid_read(void)
{
    BareLid sample = BARE_LID_UNKNOWN;
    if (bare_event_overflow(EVENT_LID))
        return sample;
    for (unsigned i = 0; ; ++i) {
        uacpi_namespace_node *node = bare_event_node(EVENT_LID, i);
        if (!node)
            return sample;
        uacpi_u64 state;
        if (!available(node))
            continue;
        bare_laptop_lid_sample(true);
        uacpi_status result = uacpi_eval_integer(node, "_LID", NULL, &state);
        bare_laptop_lid_sample(false);
        if (result != UACPI_STATUS_OK)
            continue;
        BareLid lid = state ? BARE_LID_OPEN : BARE_LID_CLOSED;
        if (sample != BARE_LID_UNKNOWN && sample != lid)
            return BARE_LID_UNKNOWN;
        sample = lid;
    }
}

BareAcPower bare_laptop_ac_read(void)
{
    BareAcPower sample = BARE_AC_UNKNOWN;
    for (unsigned i = 0; ; ++i) {
        uacpi_namespace_node *node = bare_event_node(EVENT_AC, i);
        if (!node)
            return bare_event_overflow(EVENT_AC) ? BARE_AC_UNKNOWN : sample;
        uacpi_u64 state;
        if (!available(node) || uacpi_eval_integer(node, "_PSR", NULL, &state) != UACPI_STATUS_OK || state > 1)
            continue;
        if (state)
            return BARE_AC_ONLINE;
        sample = BARE_AC_OFFLINE;
    }
}
