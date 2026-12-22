/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "acpi_platform.h"
#include <uacpi/namespace.h>
#include <uacpi/uacpi.h>

enum { BRIGHTNESS_MAX = 100, NO_BRIGHTNESS = BRIGHTNESS_MAX + 1 };

static struct {
    uacpi_namespace_node *panel;
    bool levels[BRIGHTNESS_MAX + 1];
    unsigned minimum, saved;
    bool probed, dimmed;
} backlight = {.saved = NO_BRIGHTNESS};

static bool parent_lists_lcd(uacpi_namespace_node *node, uacpi_u64 address)
{
    uacpi_namespace_node *parent = uacpi_namespace_node_parent(node);
    uacpi_object *result;
    if (!parent || uacpi_eval_package(parent, "_DOD", NULL, &result) != UACPI_STATUS_OK)
        return false;
    bool found = false;
    uacpi_object_array entries;
    if (uacpi_object_get_package(result, &entries) == UACPI_STATUS_OK) {
        for (uacpi_size i = 0; i < entries.count; ++i) {
            uacpi_u64 id;
            if (uacpi_object_get_integer(entries.objects[i], &id) == UACPI_STATUS_OK &&
                id <= UINT32_MAX && (id & UINT32_C(0x80000f00)) == UINT32_C(0x80000400) &&
                (uint16_t)id == (uint16_t)address) {
                found = true;
                break;
            }
        }
    }
    uacpi_object_unref(result);
    return found;
}

static uacpi_iteration_decision find_panel(void *user, uacpi_namespace_node *node, uacpi_u32 depth)
{
    uacpi_namespace_node **candidate = user;
    uacpi_namespace_node *method;
    uacpi_bool is_method;
    uacpi_u64 address;
    (void)depth;
    if (uacpi_namespace_node_find(node, "_BCL", &method) != UACPI_STATUS_OK ||
        uacpi_namespace_node_find(node, "_BQC", &method) != UACPI_STATUS_OK ||
        uacpi_namespace_node_find(node, "_BCM", &method) != UACPI_STATUS_OK ||
        uacpi_namespace_node_is_one_of(method, UACPI_OBJECT_METHOD_BIT, &is_method) != UACPI_STATUS_OK ||
        !is_method || uacpi_eval_integer(node, "_ADR", NULL, &address) != UACPI_STATUS_OK ||
        address > UINT32_MAX || !parent_lists_lcd(node, address))
        return UACPI_ITERATION_DECISION_CONTINUE;

    if (*candidate) {
        *candidate = NULL;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    *candidate = node;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static void probe_backlight(void)
{
    backlight.probed = true;
    uacpi_namespace_node *panel = NULL;
    if (uacpi_namespace_for_each_child(uacpi_namespace_root(), find_panel, NULL,
                                      UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY,
                                      &panel) != UACPI_STATUS_OK || !panel)
        return;
    uacpi_object *result;
    if (uacpi_eval_package(panel, "_BCL", NULL, &result) != UACPI_STATUS_OK)
        return;
    backlight.minimum = NO_BRIGHTNESS;
    uacpi_object_array entries;
    if (uacpi_object_get_package(result, &entries) == UACPI_STATUS_OK) {
        /* The first two integers are the AC and battery defaults. */
        for (uacpi_size i = 2; i < entries.count; ++i) {
            uacpi_u64 level;
            if (uacpi_object_get_integer(entries.objects[i], &level) != UACPI_STATUS_OK ||
                level > BRIGHTNESS_MAX) {
                backlight.minimum = NO_BRIGHTNESS;
                break;
            }
            backlight.levels[level] = true;
            if (level < backlight.minimum)
                backlight.minimum = (unsigned)level;
        }
    }
    uacpi_object_unref(result);
    if (backlight.minimum < BRIGHTNESS_MAX)
        backlight.panel = panel;
}

static unsigned brightness(void)
{
    uacpi_u64 level;
    if (uacpi_eval_integer(backlight.panel, "_BQC", NULL, &level) != UACPI_STATUS_OK ||
        level > BRIGHTNESS_MAX || !backlight.levels[level])
        return NO_BRIGHTNESS;
    return (unsigned)level;
}

static bool set_brightness(unsigned level)
{
    uacpi_object *value = uacpi_object_create_integer(level);
    if (!value)
        return false;
    const uacpi_object_array args = {.objects = &value, .count = 1};
    const uacpi_status status = uacpi_execute(backlight.panel, "_BCM", &args);
    uacpi_object_unref(value);
    return status == UACPI_STATUS_OK && brightness() == level;
}

bool bare_laptop_acpi_lid_backlight(bool closed)
{
    if (!backlight.probed)
        probe_backlight();
    if (!backlight.panel)
        return false;

    if (closed) {
        if (backlight.dimmed)
            return false;
        const unsigned current = brightness();
        if (current == NO_BRIGHTNESS)
            return false;
        if (current == backlight.minimum) {
            backlight.dimmed = true;
            return backlight.saved != NO_BRIGHTNESS;
        }
        if (backlight.saved == NO_BRIGHTNESS)
            backlight.saved = current;
        backlight.dimmed = set_brightness(backlight.minimum);
        return backlight.dimmed;
    }

    backlight.dimmed = false;
    if (backlight.saved == NO_BRIGHTNESS)
        return false;
    const unsigned current = brightness();
    if (current == NO_BRIGHTNESS)
        return false;
    /* A change by firmware while closed takes precedence over our snapshot. */
    const bool restored = current == backlight.minimum && set_brightness(backlight.saved);
    if (current != backlight.minimum || restored)
        backlight.saved = NO_BRIGHTNESS;
    return restored;
}
