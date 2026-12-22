/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_LAPTOP_LID_I945_H
#define FENIX86_LAPTOP_LID_I945_H

#include "../boot.h"

typedef struct {
    uintptr_t registers;
    BareFramebuffer firmware_framebuffer, active_framebuffer;
    uint32_t framebuffer_offset;
    uint32_t saved_pwm;
} BareI945LidBacklight;

/* The caller binds an identified mobile 945 adapter on the bootstrap CPU. */
bool bare_display_i945_lid_update(BareI945LidBacklight *backlight, bool closed);

#endif
