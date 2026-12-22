/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_FRAMEBUFFER_H
#define FENIX86_FRAMEBUFFER_H

#include "boot.h"

void bare_splash(const BareFramebuffer *fb);
void bare_start_step(const char *step);
_Noreturn void bare_failed_boot_wait(void);
bool bare_start_error(const char *reason, const char *hint);

static inline unsigned bare_pixel_bytes(uint32_t format)
{
    switch (format) {
    case BARE_PIXELS_RGBX:
    case BARE_PIXELS_BGRX:
        return 4;
    case BARE_PIXELS_RGB565:
    case BARE_PIXELS_BGR565:
        return 2;
    default:
        return 0;
    }
}

static inline uint32_t bare_pack_color(uint32_t format, uint32_t rgb)
{
    const uint32_t red = (rgb >> 16) & 255;
    const uint32_t green = (rgb >> 8) & 255;
    const uint32_t blue = rgb & 255;
    switch (format) {
    case BARE_PIXELS_RGBX:
        return red | (green << 8) | (blue << 16);
    case BARE_PIXELS_RGB565:
        return ((red >> 3) << 11) | ((green >> 2) << 5) | (blue >> 3);
    case BARE_PIXELS_BGR565:
        return ((blue >> 3) << 11) | ((green >> 2) << 5) | (red >> 3);
    default:
        return rgb;
    }
}

static inline void bare_store_pixel(volatile void *line, unsigned x, unsigned bytes, uint32_t value)
{
    if (bytes == 2)
        ((volatile uint16_t *)line)[x] = (uint16_t)value;
    else
        ((volatile uint32_t *)line)[x] = value;
}

#endif
