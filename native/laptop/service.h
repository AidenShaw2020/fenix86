/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_LAPTOP_SERVICE_H
#define FENIX86_LAPTOP_SERVICE_H

#include "../boot.h"
#include "laptop_power.h"

#ifdef FENIX86_LAPTOP_ACPI
bool bare_laptop_start(const BareBoot *boot, const BareFramebuffer *framebuffer);
struct PC;
/* Return the fresh host lid sample also delivered to guest ACPI. */
BareLid bare_laptop_event(struct PC *pc, bool before_guest_start, unsigned events);
#else
static inline bool bare_laptop_start(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    (void)boot;
    (void)framebuffer;
    return false;
}
struct PC;
static inline BareLid bare_laptop_event(struct PC *pc, bool before_guest_start, unsigned events)
{
    (void)pc;
    (void)before_guest_start;
    (void)events;
    return BARE_LID_UNKNOWN;
}
static inline void bare_laptop_power_read(BareLaptopPower *power)
{
    *power = (BareLaptopPower){0};
}
#endif

#endif
