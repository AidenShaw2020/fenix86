/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "framebuffer.h"
#include "x86.h"
#include "font8x16.h"

enum { LOGO_WIDTH = 640, LOGO_HEIGHT = 424 };

extern const uint8_t bare_logo_pixels[];

static uint32_t splash_pixel(const uint8_t *rgb, uint32_t format)
{
    return bare_pack_color(format, (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2]);
}

/* The startup console is usable before heap, OSD and USB initialization.
 * Keep its drawing path independent of the host timer and GPU driver. */
static BareFramebuffer screen;
static const char *stage = "Initializing display";

static void strip(unsigned x, unsigned y, unsigned width, unsigned height, uint32_t color)
{
    volatile uint8_t *row = (void *)(uintptr_t)screen.span.base;
    row += (size_t)y * screen.stride_bytes;
    unsigned bytes = bare_pixel_bytes(screen.format);
    uint32_t pixel = bare_pack_color(screen.format, color);
    for (unsigned j = 0; j < height; ++j) {
        for (unsigned i = 0; i < width; ++i)
            bare_store_pixel(row, x+i, bytes, pixel);
        row += screen.stride_bytes;
    }
}

static void caption(unsigned y, const char *text, uint32_t color, unsigned width)
{
    unsigned n = 0;
    while (text[n] && n < (width - 16)/8) ++n;
    unsigned x = (screen.width - n*8)/2;
    unsigned bytes = bare_pixel_bytes(screen.format);
    uint32_t pixel = bare_pack_color(screen.format, color);
    volatile uint8_t *row = (void *)(uintptr_t)screen.span.base;
    row += (size_t)y * screen.stride_bytes;
    for (unsigned j = 0; j < 16; ++j) {
        for (unsigned k = 0; k < n; ++k) {
            uint8_t glyph = font_8x16[(uint8_t)text[k]*16 + j];
            for (unsigned bit = 0; bit < 8; ++bit)
                if (glyph & (1u << bit))
                    bare_store_pixel(row, x+8*k+bit, bytes, pixel);
        }
        row += screen.stride_bytes;
    }
}

static bool status_box(const char *error, const char *hint)
{
    if (!bare_framebuffer_valid(&screen) || screen.width < 160 || screen.height < 160) return false;
    unsigned w = screen.width < 640 ? screen.width-16 : 608;
    unsigned h = error ? 126 : 94;
    unsigned x = (screen.width-w)/2, y = screen.height-h-14;
    strip(x, y, w, h, 0x71402b);
    strip(x+1, y+1, w-2, h-2, 0x281a16);
    strip(x+2, y+2, w-4, 24, 0x40251a);
    caption(y+6, error ? "STARTUP ERROR" : "Starting Fenix86", 0xffffff, w);
    caption(y+31, stage, 0xffc079, w);
    if (error) caption(y+52, error, 0xffffff, w);
    if (hint) caption(y+72, hint, 0xffcf64, w);
    if (error) {
        unsigned b = w > 192 ? 184 : w-8, left = (screen.width-b)/2;
        static const uint8_t ends[12] = {9,6,5,4,3,2,2,1,1,0,0,0};
        for (unsigned i = 0; i < 24; ++i) {
            unsigned d = ends[i < 12 ? i : 23-i];
            strip(left+d, y+95+i, b-2*d, 1, 0xad3b0d);
        }
        caption(y+99, "Restart computer", 0xffffff, w);
    }
    return true;
}

void bare_start_step(const char *step)
{
    stage = step;
    status_box(NULL, NULL);
}

bool bare_start_error(const char *reason, const char *hint)
{
    return status_box(reason, hint);
}

void bare_splash(const BareFramebuffer *fb)
{
    uint32_t width = fb->width - fb->width / 12;
    screen = *fb;
    unsigned usable = fb->height > 220 ? fb->height - 142 : fb->height;
    uint32_t height = usable - usable / 12;
    if (width > LOGO_WIDTH * 2)
        width = LOGO_WIDTH * 2;
    if (height > LOGO_HEIGHT * 2)
        height = LOGO_HEIGHT * 2;

    if (width * LOGO_HEIGHT > height * LOGO_WIDTH)
        width = height * LOGO_WIDTH / LOGO_HEIGHT;
    else
        height = width * LOGO_HEIGHT / LOGO_WIDTH;
    if (!width || !height)
        return;

    uint32_t left = (fb->width - width) / 2, top = (usable - height) / 2;
    uint32_t background = splash_pixel(bare_logo_pixels, fb->format);
    const unsigned bytes = bare_pixel_bytes(fb->format);
    volatile uint8_t *line = (void *)(uintptr_t)fb->span.base;
    for (uint32_t y = 0; y < fb->height; ++y) {
        for (uint32_t x = 0; x < fb->width; ++x)
            bare_store_pixel(line, x, bytes, background);
        if (y >= top && y - top < height) {
            unsigned row = (y - top) * LOGO_HEIGHT / height;
            const uint8_t *source = bare_logo_pixels + row * LOGO_WIDTH * 3;
            for (uint32_t x = 0; x < width; ++x) {
                unsigned column = x * LOGO_WIDTH / width;
                bare_store_pixel(line, left + x, bytes, splash_pixel(source + column * 3, fb->format));
            }
        }
        line += fb->stride_bytes;
        bare_time_us();
    }
    bare_serial("Fenix86: splash displayed\n");
    bare_start_step("Preparing hardware");
    uint64_t deadline = bare_time_us() + 900000;
    for (unsigned i = 0; i < 30000000 && bare_time_us() < deadline; ++i)
        cpu_pause();
}
