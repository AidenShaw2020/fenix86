/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "service.h"
#include "events.h"
#include "acpi_platform.h"
#include "guest_power.h"
#include "laptop_lid_i945.h"
#include "../display.h"
#include "acpi.h"
#include <uacpi/uacpi.h>

static BareI945LidBacklight lid_backlight;
static bool laptop_present;
static BareLaptopPower power;
static const AcpiPower *guest_snapshot;

void bare_laptop_power_read(BareLaptopPower *out)
{
    *out = power;
}

bool bare_laptop_start(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    if (!bare_laptop_acpi_load(boot))
        return false;
    bare_events_prepare_ec();
    bare_laptop_acpi_register_ec(boot);
    if (uacpi_namespace_initialize() != UACPI_STATUS_OK)
        goto failed;

    if (!bare_events_discover())
        goto failed;
    power.lid = bare_laptop_lid_read();
    guest_snapshot = bare_guest_power_sample(&power, EVENT_POWER);
    const bool has_bays = bare_event_node(EVENT_BATTERY, 0) != NULL;
    if (!has_bays && power.ac == BARE_AC_UNKNOWN && power.lid == BARE_LID_UNKNOWN)
        goto failed;
    if (boot->display_kind == BARE_DISPLAY_I945 && boot->display_mmio) {
        lid_backlight = (BareI945LidBacklight){.registers = boot->display_mmio,
            .firmware_framebuffer = boot->framebuffer, .active_framebuffer = *framebuffer,
            .framebuffer_offset = boot->display_fb_offset};
    }
    laptop_present = true;
    bare_serial("Fenix86: laptop power available\n");
    return true;
failed:
    bare_events_cancel_ec();
    return false;
}

BareLid bare_laptop_event(PC *pc, bool before_guest_start, unsigned events)
{
    if (!laptop_present)
        return BARE_LID_UNKNOWN;
    if ((events & EVENT_BUTTON) && acpi_guest_controls_power())
        acpi_power_button();
    if (events & EVENT_POWER)
        guest_snapshot = bare_guest_power_sample(&power, events);
    if (before_guest_start || (events & EVENT_POWER))
        acpi_set_power(pc, guest_snapshot);
    if (!before_guest_start && !(events & EVENT_LID))
        return BARE_LID_UNKNOWN;
    if (events & EVENT_LID)
        power.lid = bare_laptop_lid_read();
    const BareLid lid = power.lid;
    if (lid == BARE_LID_UNKNOWN)
        return BARE_LID_UNKNOWN;
    acpi_set_lid_state(pc, lid == BARE_LID_OPEN, before_guest_start);
    const bool closed = lid == BARE_LID_CLOSED;
    const bool changed = lid_backlight.registers
        ? bare_display_i945_lid_update(&lid_backlight, closed)
        : bare_laptop_acpi_lid_backlight(closed);
    if (changed)
        bare_serial(lid == BARE_LID_CLOSED ? "Fenix86: lid closed, panel backlight dimmed\n" :
                                             "Fenix86: lid opened, panel backlight restored\n");
    return lid;
}
