/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "framebuffer.h"
#include "mirror.h"
#include "ftp/panel.h"
#include "ftp/volumes.h"
#include "display.h"
#include "display_gm965.h"
#include "render_gen8.h"
#include "render_universal.h"
#include "render_virgl.h"
#include "gpu3d.h"
#include "render.h"
#include "acpi.h"
#include "config_save.h"
#include "cpu_profile.h"
#include "edid.h"
#include "ehci.h"
#include "ethernet.h"
#include "hid_keymap.h"
#include "host_audio.h"
#include "ide.h"
#include "x86.h"
#include "x86_translate.h"
#include "media.h"
#include "ne2000.h"
#include "floppy_host.h"
#include "laptop/service.h"
#include "laptop/events.h"
#include "laptop/suspend.h"
#include "ohci.h"
#include "osd.h"
#include "payload.h"
#include "pc.h"
#include "settingsui.h"
#include "usb_images.h"
#include "settings.h"
#include "smp.h"
#include "storage_pci.h"
#include "ata.h"
#include "volume.h"
#include "emmc.h"
#include "computer_info.h"
#include "cpu_backend.h"
#include "debug_host.h"
#include "uikeys.h"
#include "uhci.h"
#include "xhci.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SURFACE_WIDTH = 1024, SURFACE_HEIGHT = 768,
    VOODOO_FRAME_PIXELS = 1920 * 1200,
    PCM_CLOCK_GRACE_US = 100000
};
static uint32_t surface[SURFACE_WIDTH * SURFACE_HEIGHT];
static uint32_t *voodoo_frame;
static Voodoo2State *voodoo_helper;
static bool voodoo_helper_worked;
static bool testing_pc;
static int surface_width = SURFACE_WIDTH;
static int surface_height = SURFACE_HEIGHT;
static BareSpan rom;
static BareSpan video_rom;
bool g_bare_vga_worker;
static bool boot_server, skip_server, boot_input_ready, startup_error, restart_requested;
static unsigned boot_enter;
static bool guest_paused;
static bool guest_powered_off;
static uint64_t pause_started, paused_time;
static uint64_t paced_host_origin, paced_guest_eighths;
static bool paced_clock, paced_wall_rate;

enum {
    MENU_RESUME, MENU_RESET, MENU_FLOPPY, MENU_CD,
    MENU_BOOT_FLOPPY, MENU_BOOT_DISK, MENU_BOOT_CD, MENU_POWER, MENU_FLOPPY_B, MENU_IDE1, MENU_IDE3, MENU_HOST_OFF, MENU_ROWS, MENU_SETTINGS
};
static unsigned menu_row;
static bool stopped_menu;
static uint16_t next_boot_order;
static uint32_t *menu_surface;
static const BareFramebuffer *menu_framebuffer;
static const char *menu_status;

void wyse_log_write(const char *text, size_t size)
{
    char line[129];
    while (size) {
        size_t part = size < sizeof(line) - 1 ? size : sizeof(line) - 1;
        memcpy(line, text, part);
        line[part] = 0;
        bare_serial(line);
        size -= part;
        text += part;
    }
}

_Noreturn void wyse_fatal(const char *message)
{
    bool visible = bare_start_error(message, "Run Hardware test from the installer USB to check the disk.");
    bare_serial("Fenix86 fatal: ");
    bare_serial(message);
    bare_serial("\n");
    if (visible) bare_failed_boot_wait();
    bare_halt();
}

static bool guest_clock_lock;

static void guest_clock_acquire(void)
{
    while (__atomic_test_and_set(&guest_clock_lock, __ATOMIC_ACQUIRE))
        cpu_pause();
}

static void guest_clock_release(void)
{
    __atomic_clear(&guest_clock_lock, __ATOMIC_RELEASE);
}

uint64_t time_us_64(void)
{
    guest_clock_acquire();
    const uint64_t elapsed = (guest_paused ? pause_started : bare_time_us()) - paused_time;
    uint64_t result = elapsed;
    if (paced_clock && elapsed >= paced_host_origin) {
        const uint64_t delta = elapsed - paced_host_origin;
        result = (paced_guest_eighths + (paced_wall_rate ? delta << 3 : delta)) >> 3;
    }
    guest_clock_release();
    return result;
}

uint32_t time_us_32(void) { return (uint32_t)time_us_64(); }
uint32_t get_uticks(void) { return time_us_32(); }
int get_core_num(void) { return (int)bare_cpu_slot(); }
uint32_t get_uticks_fast(void) { return get_uticks(); }

/* The optional 3D accelerator uses its portable renderer on Fenix86. */
void *voodoo2_platform_alloc_exec(size_t size) { (void)size; return NULL; }
void voodoo2_platform_free_exec(void *pointer, size_t size) { (void)pointer; (void)size; }

void sleep_us(uint32_t us)
{
    uint64_t deadline = bare_time_us() + us;
    while (bare_time_us() < deadline)
        cpu_pause();
}

void sleep_ms(uint32_t ms)
{
    while (ms--)
        sleep_us(1000);
}

void wyse_udelay(uint32_t us) { sleep_us(us); }
int32_t __fast_mul(int32_t a, int32_t b) { return (int32_t)((int64_t)a * b); }

uint64_t wyse_epoch_seconds(void)
{
    return 946684800 + time_us_64() / 1000000;
}

int load_rom(void *memory, const char *filename, uword address, int backward)
{
    BareSpan image = strcmp(filename, "bios.bin") == 0 ? rom : video_rom;
    if (!image.size || (backward && image.size > address) ||
        (!backward && image.size > 0x100000u - address))
        return 0;
    if (backward)
        address -= (uword)image.size;
    memcpy((uint8_t *)memory + address, (const void *)(uintptr_t)image.base, (size_t)image.size);
    return (int)image.size;
}

/* A BSP copy avoids rewriting unchanged pixels through the device aperture.
 * The display worker keeps its existing path and never touches this shadow. */
typedef struct {
    const BareFramebuffer *framebuffer;
    uint32_t pixels[SURFACE_WIDTH * SURFACE_HEIGHT];
    uint8_t valid[SURFACE_WIDTH * SURFACE_HEIGHT / 8];
} BareFramebufferShadow;

static BareFramebufferShadow *framebuffer_shadow;

static bool framebuffer_pixel_changed(BareFramebufferShadow *shadow, unsigned position, uint32_t pixel)
{
    const unsigned mask = 1u << (position & 7);
    uint8_t *valid = &shadow->valid[position >> 3];
    if ((*valid & mask) && shadow->pixels[position] == pixel)
        return false;
    shadow->pixels[position] = pixel;
    *valid |= (uint8_t)mask;
    return true;
}

/* Scale the active guest rectangle, excluding the padding that VGA and
 * Voodoo put around it. Cache the inverse edges across dirty rectangles. */
static VGAState *display_vga;
static int voodoo_w, voodoo_h;
static unsigned edge_x[SURFACE_WIDTH+1], edge_y[SURFACE_HEIGHT+1];
static int cached_w, cached_h, cached_mode;
static void clear_framebuffer(const BareFramebuffer *fb);

/* Single display owner. Mirrored outputs use the same geometry. */
enum { SCALE_ROW_PIXELS = 4096 };
static uint16_t scale_column[SCALE_ROW_PIXELS];
static uint32_t scale_row[SCALE_ROW_PIXELS];

static void present_scaled(const BareFramebuffer *fb, const uint32_t *pixels,
                           int x, int y, int width, int height)
{
    int sx = 0, sy = 0, sw = surface_width, sh = surface_height;
    int mode = testing_pc ? PICTURE_4_3 : g_picture;
    if (pixels == surface && !testing_pc && voodoo_w && voodoo_h) {
        sw = voodoo_w; sh = voodoo_h;
        sx = (surface_width - sw)/2;
        sy = (surface_height - sh)/2;
    } else if (pixels == surface && !testing_pc && display_vga && display_vga->graphic_mode &&
               display_vga->last_draw_w > 0 && display_vga->last_draw_h > 0 &&
               display_vga->last_draw_w <= surface_width && display_vga->last_draw_h <= surface_height &&
               display_vga->last_draw_x >= 0 && display_vga->last_draw_y >= 0 &&
               display_vga->last_draw_x <= surface_width - display_vga->last_draw_w &&
               display_vga->last_draw_y <= surface_height - display_vga->last_draw_h) {
        sw = display_vga->last_draw_w; sh = display_vga->last_draw_h;
        sx = display_vga->last_draw_x; sy = display_vga->last_draw_y;
    }
    const bool changed = cached_w != sw || cached_h != sh || cached_mode != mode;
    if (changed) {
        unsigned w = fb->width, h = fb->height;
        if (mode == PICTURE_4_3) {
            if (w*3 > h*4) w = h*4/3;
            else h = w*3/4;
        }
        for (int i = 0; i <= sw; ++i)
            edge_x[i] = (fb->width-w)/2 + (i*w + sw-1)/sw;
        for (int i = 0; i <= sh; ++i)
            edge_y[i] = (fb->height-h)/2 + (i*h + sh-1)/sh;
        if (edge_x[sw] <= SCALE_ROW_PIXELS)
            for (int i = 0; i < sw; ++i)
                for (unsigned col = edge_x[i]; col < edge_x[i+1]; ++col)
                    scale_column[col] = (uint16_t)i;
        cached_w = sw; cached_h = sh; cached_mode = mode;
        x = sx; y = sy; width = sw; height = sh;
    } else {
        int right = x+width < sx+sw ? x+width : sx+sw;
        int bottom = y+height < sy+sh ? y+height : sy+sh;
        if (x < sx) x = sx;
        if (y < sy) y = sy;
        if (x >= right || y >= bottom) return;
        width = right-x; height = bottom-y;
    }
    BareFramebufferShadow *shadow = framebuffer_shadow;
    if (shadow && shadow->framebuffer != fb)
        shadow = NULL;
    if (changed && shadow) memset(shadow->valid, 0, sizeof(shadow->valid));
    /* With a dedicated display worker the destination is write-combined.
     * Expand to a packed scanline once, then stream complete runs of pixels.
     * The mapping uses the same rounded edges as the scalar path. */
    if (!shadow && fb->format == BARE_PIXELS_BGRX && edge_x[sw] <= SCALE_ROW_PIXELS) {
        const unsigned begin = edge_x[x-sx], end = edge_x[x+width-sx];
        if (begin >= end) return;
        for (int j = y; j < y + height; ++j) {
            unsigned top = edge_y[j-sy], bottom = edge_y[j-sy+1];
            if (top == bottom) continue;
            const uint32_t *src = pixels + j * surface_width + sx;
            for (unsigned col = begin; col < end; ++col)
                scale_row[col] = src[scale_column[col]];
            for (; top < bottom; ++top) {
                uint32_t *dst = (void *)(uintptr_t)
                    (fb->span.base + (uint64_t)top * fb->stride_bytes + begin * 4u);
                const uint32_t *line = scale_row + begin;
                size_t count = end - begin;
                __asm__ volatile("rep movsl" : "+D"(dst), "+S"(line), "+c"(count) :: "memory");
            }
        }
        return;
    }
    const unsigned bytes = bare_pixel_bytes(fb->format);
    for (int j = y; j < y + height; ++j) {
        unsigned pos = j * surface_width + x;
        for (int i = x; i < x + width; ++i, ++pos) {
            uint32_t pixel = pixels[pos];
            if (shadow && !framebuffer_pixel_changed(shadow, pos, pixel))
                continue;
            uint32_t color = bare_pack_color(fb->format, pixel);
            for (unsigned row = edge_y[j-sy]; row < edge_y[j-sy+1]; ++row) {
                volatile uint8_t *dst = (void *)(uintptr_t)
                    (fb->span.base + (uint64_t)row * fb->stride_bytes);
                for (unsigned col = edge_x[i-sx]; col < edge_x[i-sx+1]; ++col)
                    bare_store_pixel(dst, col, bytes, color);
            }
        }
    }
}

static void present_one(const BareFramebuffer *fb, const uint32_t *pixels,
                            int x, int y, int width, int height)
{
    if (x < 0 || y < 0 || width <= 0 || height <= 0 ||
        x >= surface_width || y >= surface_height ||
        (unsigned)x >= fb->width || (unsigned)y >= fb->height)
        return;
    if (width > surface_width - x)
        width = surface_width - x;
    if (height > surface_height - y)
        height = surface_height - y;
    if ((unsigned)width > fb->width - (unsigned)x)
        width = (int)(fb->width - (unsigned)x);
    if ((unsigned)height > fb->height - (unsigned)y)
        height = (int)(fb->height - (unsigned)y);

    if (!boot_server && ((testing_pc && (pixels == surface || pixels == menu_surface)) ||
        ((pixels == surface || pixels == menu_surface) && bare_settings_machine() &&
         g_picture != PICTURE_SHARP_2X))) {
        present_scaled(fb, pixels, x, y, width, height);
        return;
    }
    /* A menu or a native-pixel frame invalidates the source-space cache. */
    if (cached_w) {
        cached_w = 0;
        if (framebuffer_shadow) memset(framebuffer_shadow->valid, 0, sizeof(framebuffer_shadow->valid));
    }
    BareFramebufferShadow *shadow = framebuffer_shadow;
    if (shadow && shadow->framebuffer != fb)
        shadow = NULL;
    unsigned position = (unsigned)(y * surface_width + x);
    const uint32_t *source = pixels + position;
    if (bare_pixel_bytes(fb->format) == 2) {
        volatile uint16_t *target =
            (void *)(uintptr_t)(fb->span.base + (uint64_t)y * fb->stride_bytes + (unsigned)x * 2);
        for (int row = 0; row < height; ++row) {
            for (int column = 0; column < width; ++column) {
                const uint32_t color = bare_pack_color(fb->format, source[column]);
                if (!shadow || framebuffer_pixel_changed(shadow, position + (unsigned)column, color))
                    target[column] = (uint16_t)color;
            }
            position += (unsigned)surface_width;
            source += surface_width;
            target += fb->stride_bytes / 2;
        }
        return;
    }
    volatile uint32_t *target =
        (void *)(uintptr_t)(fb->span.base + (uint64_t)y * fb->stride_bytes + (unsigned)x * 4);
    for (int row = 0; row < height; ++row) {
        for (int column = 0; column < width; ++column) {
            uint32_t color = source[column];
            if (fb->format == BARE_PIXELS_RGBX)
                color = (color & 0xff00) | ((color >> 16) & 255) | ((color & 255) << 16);
            if (!shadow || framebuffer_pixel_changed(shadow, position + (unsigned)column, color))
                target[column] = color;
        }
        position += (unsigned)surface_width;
        source += surface_width;
        target += fb->stride_bytes / 4;
    }
}

static unsigned vga_snapshot_dirty = 1;

/* The display worker is held while Settings is open. The primary alone
 * owns the shadow. Both active GOP surfaces use the same scaling geometry. */
static BareFramebuffer other_output, original_output;
static bool chv_ready, mirror_error;
static int selected_output;
static bool panel_closed;
static unsigned panel_index;
static bool (*shared_route)(int);
static bool (*shared_connected)(void);
static bool external_missing, link_retry_blocked;
static uint64_t next_link_sample;

void bare_mirror_panel(unsigned index)
{
    panel_index = index <= 2 ? index : 0;
}

void bare_mirror_register(const BareFramebuffer *primary, const BareFramebuffer *other, bool trained)
{
    if (!bare_framebuffer_valid(primary)) return;
    if (other) {
        if (!bare_framebuffer_valid(other) || primary->width != other->width ||
            primary->height != other->height ||
            (primary->span.base < other->span.base + other->span.size &&
             other->span.base < primary->span.base + primary->span.size)) return;
        other_output = *other;
    }
    if (!other) other_output = (BareFramebuffer){0};
    shared_route = NULL;
    shared_connected = NULL;
    external_missing = link_retry_blocked = false;
    next_link_sample = 0;
    panel_index = 0;
    selected_output = 0;
    panel_closed = false;
    original_output = *primary;
    chv_ready = trained;
}

void bare_mirror_shared(const BareFramebuffer *primary, bool (*route)(int), bool (*connected)(void))
{
    if (!bare_framebuffer_valid(primary) || !route || !connected) return;
    bare_mirror_register(primary, NULL, false);
    shared_route = route;
    shared_connected = connected;
    panel_index = 1;
    selected_output = OUTPUT_MIRROR;
}

bool bare_mirror_available(void)
{
    return menu_framebuffer && (chv_ready || shared_route || other_output.span.base) &&
           menu_framebuffer->span.base == original_output.span.base &&
           menu_framebuffer->width == original_output.width &&
           menu_framebuffer->height == original_output.height;
}

bool bare_mirror_failed(void) { return mirror_error; }
int bare_mirror_get(void) { return selected_output; }

const char *bare_output_label(int mode)
{
    if (!bare_mirror_available()) return "unavailable";
    if (mode == OUTPUT_MIRROR) return "mirror";
    if (mode != OUTPUT_PRIMARY && mode != OUTPUT_SECONDARY) return "unavailable";
    if (chv_ready && mode == OUTPUT_SECONDARY) return "unavailable";
    if (panel_index && (shared_route || other_output.span.base))
        return panel_index == (mode == OUTPUT_PRIMARY ? 1u : 2u) ? "LCD only" : "external only";
    return mode == OUTPUT_PRIMARY ? "primary only" : "second only";
}

const int *bare_output_options(int *count)
{
    static const int modes[] = { OUTPUT_PRIMARY, OUTPUT_MIRROR, OUTPUT_SECONDARY };
    *count = !bare_mirror_available() ? 1 : chv_ready ? 2 : 3;
    return modes;
}

/* Closing an identified panel temporarily routes the picture to the
 * external sink. Keep the requested mode for reopening and saving. */
static int active_output(void)
{
    if (shared_route && external_missing) return OUTPUT_PRIMARY;
    if (panel_closed && panel_index && (shared_route || other_output.span.base))
        return panel_index == 1 ? OUTPUT_SECONDARY : OUTPUT_PRIMARY;
    return selected_output;
}

int bare_mirror_live(void) { return active_output(); }

static void switch_outputs(int previous)
{
    const int next = active_output();
    if (next == previous) return;
    if (shared_route) {
        if (!shared_route(next)) {
            mirror_error = true;
            link_retry_blocked = true;
            external_missing = true;
            shared_route(OUTPUT_PRIMARY);
        }
        return;
    }
    if (previous == OUTPUT_SECONDARY || next == OUTPUT_SECONDARY) {
        clear_framebuffer(menu_framebuffer);
        if (framebuffer_shadow) memset(framebuffer_shadow->valid, 0, sizeof(framebuffer_shadow->valid));
    }
    clear_framebuffer(&other_output);
    cached_w = 0;
}

void bare_mirror_set(int mode)
{
    int count;
    bare_output_options(&count);
    if (mode < 0 || mode >= count || !bare_mirror_available()) return;
    mirror_error = false;
    if (shared_route && mode != OUTPUT_PRIMARY && !shared_connected()) {
        mirror_error = true;
        external_missing = true;
        shared_route(OUTPUT_PRIMARY);
        return;
    }
    if (selected_output == mode && !external_missing) return;
    const int previous = active_output();
    if (chv_ready) {
        if (mode && !chv_mirror_enable()) {
            mirror_error = true;
            return;
        }
        if (!mode) chv_mirror_disable();
    }
    if (shared_route && mode != OUTPUT_PRIMARY) external_missing = link_retry_blocked = false;
    selected_output = mode;
    if (!chv_ready) switch_outputs(previous);
}

static bool output_lid(bool closed)
{
    if (!panel_index || (!shared_route && !other_output.span.base) || !bare_mirror_available()) return false;
    const int previous = active_output();
    panel_closed = closed;
    switch_outputs(previous);
    return active_output() != previous;
}

/* Only read the graphics connector status. No AML or USB work here.
 * Recheck on reconnect, including when a Settings dialog pauses the guest. */
static void output_link_tick(uint64_t now)
{
    if (!shared_route || now < next_link_sample) return;
    next_link_sample = now + 200000;
    const bool missing = !shared_connected();
    if (missing) link_retry_blocked = false;
    if (missing == external_missing || link_retry_blocked) return;
    const int previous = active_output();
    external_missing = missing;
    mirror_error = false;
    switch_outputs(previous);

}

const BareFramebuffer *bare_mirror_target(const BareFramebuffer *primary)
{
    return active_output() == OUTPUT_MIRROR && primary == menu_framebuffer &&
           other_output.span.base ? &other_output : NULL;
}

static const BareFramebuffer *output_target(const BareFramebuffer *fb)
{
    return other_output.span.base && fb == menu_framebuffer && active_output() == OUTPUT_SECONDARY ? &other_output : fb;
}

static void present_surface(const BareFramebuffer *fb, const uint32_t *pixels,
                            int x, int y, int width, int height)
{
    const BareFramebuffer *second = bare_mirror_target(fb);
    const int old_w = cached_w, old_h = cached_h, old_mode = cached_mode;
    present_one(output_target(fb), pixels, x, y, width, height);
    if (!second) return;
    if (old_w != cached_w || old_h != cached_h || old_mode != cached_mode) {
        clear_framebuffer(second);
        x = y = 0;
        width = surface_width;
        height = surface_height;
    }
    present_one(second, pixels, x, y, width, height);
}

static void present(void *opaque, int x, int y, int width, int height)
{
    if (g_bare_vga_worker && !guest_paused && !voodoo_w && display_vga &&
        display_vga->last_draw_w == 640 && display_vga->last_draw_h == 480)
        bare_display_intel_pace(opaque);
    present_surface(opaque, surface, x, y, width, height);
    __atomic_store_n(&vga_snapshot_dirty, 1, __ATOMIC_RELEASE);
}

bool bare_voodoo_scanout(PC *pc, int *full_update)
{
    static unsigned previous_width, previous_height;
    unsigned width, height;
    bool updated;
    if (!voodoo_frame ||
        !voodoo2_frame_update(pc->voodoo2, voodoo_frame, VOODOO_FRAME_PIXELS,
                              &width, &height, *full_update || !previous_width, &updated)) {
        if (previous_width) {
            voodoo_w = voodoo_h = 0;
            previous_width = previous_height = 0;
            memset(surface, 0, (size_t)surface_width * surface_height * sizeof(*surface));
            pc->redraw(pc->redraw_data, 0, 0, surface_width, surface_height);
            *full_update = 1;
        }
        return false;
    }
    if (!updated)
        return true;

    unsigned output_width = width, output_height = height;
    if (output_width > (unsigned)surface_width) {
        output_height = height * (unsigned)surface_width / width;
        output_width = (unsigned)surface_width;
    }
    if (output_height > (unsigned)surface_height) {
        output_width = output_width * (unsigned)surface_height / output_height;
        output_height = (unsigned)surface_height;
    }
    unsigned x = ((unsigned)surface_width - output_width) / 2;
    unsigned y = ((unsigned)surface_height - output_height) / 2;
    bool resized = width != previous_width || height != previous_height;
    if (resized)
        memset(surface, 0, (size_t)surface_width * surface_height * sizeof(*surface));

    for (unsigned row = 0; row < output_height; ++row) {
        const uint32_t *source = voodoo_frame + (row * height / output_height) * width;
        uint32_t *target = surface + (y + row) * (unsigned)surface_width + x;
        if (width == output_width)
            memcpy(target, source, width * sizeof(*target));
        else
            for (unsigned col = 0; col < output_width; ++col)
                target[col] = source[col * width / output_width];
    }
    voodoo_w = (int)output_width;
    voodoo_h = (int)output_height;
    previous_width = width;
    previous_height = height;
    if (resized || *full_update)
        pc->redraw(pc->redraw_data, 0, 0, surface_width, surface_height);
    else
        pc->redraw(pc->redraw_data, (int)x, (int)y, (int)output_width, (int)output_height);
    return true;
}

/* Only publish the board to the dedicated worker after split rendering
 * and the write queue have both been configured. Return to the AP loop
 * regularly so it can observe clock and suspend requests. */
static Voodoo2State *voodoo_queue;

static void voodoo_worker(void)
{
    Voodoo2State *board = __atomic_load_n(&voodoo_queue, __ATOMIC_ACQUIRE);
    if (!board || !voodoo2_worker_poll(board))
        for (unsigned i = 0; i < 32; ++i)
            cpu_pause();
}

/* Only one consumer may own the board. The display core must never
 * wait for itself to finish an odd-line CPU fallback. */
static Voodoo2State *display_board;

static void display_idle(void)
{
    Voodoo2State *board = __atomic_load_n(&display_board, __ATOMIC_ACQUIRE);
    if (board && voodoo2_worker_poll(board)) return;
    const bool assisted = bare_render_helper();
    if (voodoo_helper && voodoo2_helper_poll(voodoo_helper))
        __atomic_store_n(&voodoo_helper_worked, true, __ATOMIC_RELEASE);
    else if (!assisted)
        cpu_pause();
}

static bool boot_medium_present(unsigned row)
{
    if (row == MENU_BOOT_FLOPPY)
        return fdd_is_inserted(0);
    if (row == MENU_BOOT_CD)
        return (ata_is_inserted(1) && ata_is_cdrom(1)) ||
               (ata_is_inserted(2) && ata_is_cdrom(2)) ||
               (ata_is_inserted(3) && ata_is_cdrom(3));
    return ata_is_inserted(0) || ata_is_inserted(1);
}

static bool menu_power_available;
static bool menu_power_open;
static bool host_suspend_available, host_suspend_pending, accelerated_cpu;
bool bare_lid_available(void) { return host_suspend_available && bare_virgl_s3_ready(); }
bool bare_cpu_speed_available(void) { return !accelerated_cpu; }
static BareLid suspend_lid = BARE_LID_UNKNOWN;
static const char *suspend_status;

static void menu_power_draw(void)
{
    BareLaptopPower power;
    bare_laptop_power_read(&power);
    osd_clear();
    const bool suspend_available = host_suspend_available && bare_virgl_s3_ready();
    osd_draw_box_titled(18, 4, 44, suspend_available ? 19 : 17, "Laptop power", OSD_ATTR_NORMAL);
    const char *ac = power.ac == BARE_AC_ONLINE ? "AC adapter: Connected" :
                     power.ac == BARE_AC_OFFLINE ? "AC adapter: Disconnected" : "AC adapter: Unknown";
    const char *lid = power.lid == BARE_LID_OPEN ? "Lid: Open" :
                      power.lid == BARE_LID_CLOSED ? "Lid: Closed" : "Lid: Unknown";
    osd_print(22, 7, ac, OSD_ATTR_VALUE);
    osd_print(22, 8, lid, OSD_ATTR_VALUE);
    if (!power.battery_count)
        osd_print(22, 10, "No battery reported", OSD_ATTR_NORMAL);
    for (unsigned i = 0; i < power.battery_count; ++i) {
        const BareBattery *battery = &power.battery[i];
        const char *state = !battery->state_known ? "state unknown" :
                            battery->critical ? "critical" :
                            battery->charging ? "charging" :
                            battery->discharging ? "discharging" : "idle";
        char line[39];
        if (battery->percent == BARE_BATTERY_UNKNOWN_PERCENT)
            snprintf(line, sizeof(line), "Battery %u: Unknown (%s)", i + 1, state);
        else
            snprintf(line, sizeof(line), "Battery %u: %u%% (%s)", i + 1, (unsigned)battery->percent, state);
        osd_print(22, 10 + (int)i, line, battery->critical ? OSD_ATTR_HIGHLIGHT : OSD_ATTR_NORMAL);
    }
    if (power.battery_list_incomplete)
        osd_print(22, 18, "More batteries detected", OSD_ATTR_HINT);
    if (suspend_available) {
        osd_print(22, 19, "Enter  Suspend host", OSD_ATTR_HINT);
        osd_print(22, 20, bare_lid_get() ? "L  Lid sleep: On     Esc  Back" :
                                                "L  Lid sleep: Off    Esc  Back", OSD_ATTR_HINT);
        if (suspend_status)
            osd_print(22, 21, suspend_status, OSD_ATTR_HINT);
    } else {
        osd_print(22, 19, "Esc   Back", OSD_ATTR_HINT);
    }
}

static bool machine_osd, image_high_mmio;
static enum { PICK_NONE, PICK_DRIVE, PICK_FILE } picker;
static unsigned pick_row;
static char image_path[512], mounted_label[IMAGE_SLOTS][37];
static bool physical[IMAGE_SLOTS];
static const unsigned drive_rows[IMAGE_SLOTS] = {
    MENU_FLOPPY, MENU_FLOPPY_B, MENU_IDE1, MENU_CD, MENU_IDE3
};
static const char *const slots[IMAGE_SLOTS] = {"FDD-0", "FDD-1", "ATA0-1", "ATA1-0", "ATA1-1"};

/* ATA0-0 holds the installed guest. Never expose it as a replaceable drive. */
static unsigned drive_slot(void)
{
    for (unsigned i = 0; i < IMAGE_SLOTS; ++i)
        if (menu_row == drive_rows[i]) return i;
    return IMAGE_SLOTS;
}
static bool slot_present(unsigned slot)
{
    return slot < IMAGE_IDE1 ? fdd_is_inserted(slot) : ata_is_inserted(slot-1);
}
static unsigned menu_order(unsigned *order)
{
    if (stopped_menu) {
        order[0] = MENU_RESET;
        order[1] = MENU_HOST_OFF;
        return 2;
    }
    unsigned n = 0;
    for (unsigned i = 0; i < IMAGE_SLOTS; ++i)
        if (machine_osd || i == IMAGE_A || i == IMAGE_IDE2) order[n++] = drive_rows[i];
    order[n++] = MENU_BOOT_FLOPPY;
    order[n++] = MENU_BOOT_DISK;
    order[n++] = MENU_BOOT_CD;
    return n;
}

static void short_label(char *dst, const char *src, unsigned max)
{
    size_t n = strlen(src);
    if (n > max) {
        memcpy(dst, "...", 3);
        src += n - max + 3;
    } else {
        strcpy(dst, src);
        return;
    }
    strcpy(dst + 3, src);
}

static void picker_draw(void)
{
    unsigned slot = drive_slot();
    if (slot >= IMAGE_SLOTS) return;
    bool floppy = slot < IMAGE_IDE1;
    bool present = slot_present(slot);
    const char *choices[] = {floppy ? "Internal floppy drive" : "Internal CD-ROM",
                             floppy ? "USB floppy drive" : "USB CD-ROM",
                             "Image on USB flash drive...", "Eject", "Back"};
    osd_clear();
    osd_draw_box_titled(10, 3, 60, 19, slots[slot], OSD_ATTR_NORMAL);
    char line[56];
    bool list = picker == PICK_FILE;
    short_label(line, list ? image_path : present ?
        (mounted_label[slot][0] ? mounted_label[slot] : "Physical medium inserted") :
        "Drive empty", 52);
    osd_print(14, 5, line, OSD_ATTR_VALUE);
    unsigned total = list ? bare_images_count() + 1 : 5;
    unsigned top = pick_row > 10 ? pick_row - 10 : 0;
    for (unsigned i = top; i < total && i < top + 11; ++i) {
        bool disabled = !list && ((present && i < 3) || (!present && i == 3));
        uint8_t attr = i == pick_row ? OSD_ATTR_SELECTED : disabled ? OSD_ATTR_DISABLED : OSD_ATTR_NORMAL;
        int y = 7 + (int)(i - top);
        osd_fill(13, y, 54, 1, ' ', attr);
        if (!list)
            strcpy(line, choices[i]);
        else if (!i)
            strcpy(line, image_path[1] ? ".." : "Back");
        else {
            strcpy(line, bare_image_folder(i - 1) ? "+ " : "  ");
            short_label(line + 2, bare_image_name(i - 1), 49);
        }
        osd_print(14, y, line, attr);
    }
    osd_print(14, 19, menu_status ? menu_status : list ? (floppy ? "FAT USB   Floppy changes stay in RAM" : "FAT USB   ISO or read-only hard disk image") :
              present ? "Eject before switching media" : "Select a source", OSD_ATTR_HINT);
}

static void menu_draw(void)
{
    const char *labels[MENU_ROWS] = {
        [MENU_RESET] = "Reset guest",
        [MENU_HOST_OFF] = "Power off computer",
        [MENU_BOOT_FLOPPY] = "Restart once from floppy A:",
        [MENU_BOOT_DISK] = "Restart once from hard disk",
        [MENU_BOOT_CD] = "Restart once from CD-ROM"
    };
    static const int y[MENU_ROWS] = {0,11,7,10,14,15,16,0,8,9,11,12};
    if (stopped_menu) {
        osd_clear_opaque();
        osd_draw_box_titled(7, 8, 66, 9, "Guest powered off", OSD_ATTR_NORMAL);
    } else {
        osd_clear();
        osd_draw_box_titled(7, 4, 66, 17, "Disk Manager", OSD_ATTR_NORMAL);
        osd_print(11, 6, "Slot      Type        Medium", OSD_ATTR_HIGHLIGHT);
        osd_print(11, 13, "Boot once", OSD_ATTR_HIGHLIGHT);
    }
    unsigned order[MENU_ROWS];
    unsigned n = menu_order(order);
    for (unsigned j = 0; j < n; ++j) {
        unsigned i = order[j];
        int line = y[i];
        bool unavailable = i >= MENU_BOOT_FLOPPY && i <= MENU_BOOT_CD && !boot_medium_present(i);
        uint8_t attr = i == menu_row ? OSD_ATTR_SELECTED :
                       unavailable ? OSD_ATTR_DISABLED : OSD_ATTR_NORMAL;
        osd_fill(11, line, 58, 1, ' ', attr);
        if (labels[i]) { osd_print(12, line, labels[i], attr); continue; }
        unsigned slot = machine_osd ? j : i == MENU_FLOPPY ? IMAGE_A : IMAGE_IDE2;
        bool f = slot < IMAGE_IDE1, present = slot_present(slot);
        bool has_source = machine_osd || (f ? bare_media_floppy_name() : bare_media_name(BARE_MEDIA_OPTICAL));
        char label[26];
        short_label(label, !present ? "[empty]" : mounted_label[slot][0] ?
                    mounted_label[slot] : "Physical medium", 24);
        osd_print(12, line, slots[slot], attr);
        osd_print(21, line, f ? (slot == IMAGE_A ? "Floppy A:" : "Floppy B:") :
                  !present ? "ATA" : ata_is_cdrom(slot-1) ? "CD-ROM" : "HDD (RO)", attr);
        osd_print(33, line, label, i == menu_row ? attr : OSD_ATTR_VALUE);
        osd_print(59, line, present ? "[Eject]" : has_source ? "[Select]" : "[N/A]", attr);
    }
    if (!stopped_menu && menu_status) osd_print(12, 18, menu_status, OSD_ATTR_VALUE);
    osd_print(12, stopped_menu ? 15 : 19, stopped_menu ? "Enter select" : "Enter select    Esc resume", OSD_ATTR_HINT);
}

static void picker_key(PC *pc, unsigned key)
{
    unsigned slot = drive_slot();
    if (slot >= IMAGE_SLOTS) return;
    bool floppy = slot < IMAGE_IDE1;
    bool present = slot_present(slot);
    unsigned total = picker == PICK_FILE ? bare_images_count() + 1 : 5;
    menu_status = NULL;
    if (key == 0xe048 || key == 0xe050) {
        pick_row = (pick_row + (key == 0xe048 ? total - 1 : 1)) % total;
        picker_draw();
        return;
    }
    if (key != 1 && key != 0x1c && key != 0xe01c)
        return;
    if (picker == PICK_FILE && (key == 1 || (!pick_row && !image_path[1]))) {
        picker = PICK_DRIVE;
        pick_row = 2;
        picker_draw();
        return;
    }
    if (key == 1 || (picker == PICK_DRIVE && pick_row == 4)) {
        picker = PICK_NONE;
        menu_draw();
        return;
    }
    bool eject = picker == PICK_DRIVE && pick_row == 3;
    if (present != eject) {
        menu_status = present ? "Eject current medium first" : "Drive empty";
        picker_draw();
        return;
    }
    if ((picker == PICK_DRIVE && pick_row == 2) ||
        (picker == PICK_FILE && (!pick_row || bare_image_folder(pick_row - 1)))) {
        if (picker == PICK_DRIVE)
            strcpy(image_path, "/");
        else if (!pick_row) {
            image_path[strlen(image_path)-1] = 0;
            strrchr(image_path, '/')[1] = 0;
        } else {
            const char *name = bare_image_name(pick_row - 1);
            size_t len = strlen(image_path);
            if (len + strlen(name) + 2 > sizeof(image_path)) {
                menu_status = "Path too long";
                picker_draw();
                return;
            }
            strcpy(image_path + len, name);
            strcpy(image_path + len + strlen(name), "/");
        }
        if (!bare_images_scan(image_high_mmio, floppy, image_path)) {
            picker = PICK_DRIVE;
            pick_row = 2;
            menu_status = "Cannot read USB. Check FAT16 / FAT32 drive.";
            bare_serial("Fenix86: USB image scan failed\n");
        } else {
            picker = PICK_FILE;
            pick_row = bare_images_count() ? 1 : 0;
            if (!pick_row)
                menu_status = floppy ? "No IMG, IMA or FLP files" : "No ISO or hard disk images";
            bare_serial("Fenix86: USB image browser opened\n");
        }
        picker_draw();
        return;
    }
    bool image = picker == PICK_FILE;
    unsigned drive = floppy ? slot : slot-1;
    if (!eject && !image) {
        for (unsigned i = 0; i < IMAGE_SLOTS; ++i) {
            if (physical[i] && (i < IMAGE_IDE1) == floppy) {
                menu_status = "Physical drive already in use";
                picker_draw();
                return;
            }
        }
    }
    bool optical = !floppy && (!image || bare_image_iso(pick_row-1));
    const char *name = eject ? NULL : image ? bare_media_image(slot, pick_row - 1) :
                       bare_media_drive(floppy, pick_row == 1);
    bool ok = eject ? ejectdisk(drive, floppy) : name && insertdisk(drive, floppy, optical, name);
    if (!ok) {
        if (image && name)
            bare_media_release_image(slot);
        /* OSD pauses the guest, including an outstanding ATA transfer.
         * Leave the medium attached and let the guest drain it first. */
        if (eject) {
            picker = PICK_NONE;
            menu_status = "Drive busy. Resume guest, then try Eject again.";
            bare_serial("Fenix86: OSD eject deferred, drive busy\n");
            menu_draw();
            return;
        }
        menu_status = image ? "Invalid or unreadable image" : "Drive or medium unavailable";
        picker_draw();
        return;
    }
    physical[slot] = !eject && !image;
    if (!eject && optical)
        ide_change_cd(drive < 2 ? pc->ide : pc->ide2, drive % 2, ata_get_dev(drive), 1);
    short_label(mounted_label[slot], eject ? "" : image ? bare_image_name(pick_row-1) :
                pick_row == 1 ? "USB drive" : "Internal drive", 36);
    menu_status = eject ? "Media ejected" : NULL;
    bare_serial(eject ? "Fenix86: OSD media ejected\n" : "Fenix86: OSD media inserted\n");
    picker = PICK_NONE;
    menu_draw();
}

static void menu_open(unsigned row)
{
    if (!menu_framebuffer)
        return;
    size_t bytes = (size_t)surface_width * surface_height * sizeof(*surface);
    menu_surface = malloc(bytes);
    if (!menu_surface)
        return;
    if (!bare_virgl_prepare_osd(surface_width, surface_height)) {
        free(menu_surface);
        menu_surface = NULL;
        return;
    }
    if (g_bare_vga_worker)
        pc_vga_hold(1);
    guest_clock_acquire();
    pause_started = bare_time_us();
    guest_paused = true;
    guest_clock_release();
    __atomic_store_n(&g_audio_pause, 1, __ATOMIC_RELEASE);
    memcpy(menu_surface, surface, bytes);
    stopped_menu = row == MENU_RESET && guest_powered_off;
    menu_row = row;
    menu_status = guest_powered_off ? "Guest powered off" : NULL;
    if (row == MENU_SETTINGS) {
        settingsui_open();
        bare_serial("Fenix86: settings opened\n");
    } else {
        osd_show();
        menu_draw();
    }
    bare_serial("Fenix86: OSD opened\n");
}

static void menu_close(void)
{
    picker = PICK_NONE;
    menu_power_open = false;
    if (settingsui_is_open())
        settingsui_close();
    else
        osd_hide();
    free(menu_surface);
    menu_surface = NULL;
    if (bare_settings_machine() && (menu_framebuffer->width != (unsigned)surface_width ||
        menu_framebuffer->height != (unsigned)surface_height ||
        (g_picture == PICTURE_4_3 && surface_width*3 != surface_height*4))) {
        clear_framebuffer(menu_framebuffer);
        if (bare_mirror_target(menu_framebuffer)) clear_framebuffer(&other_output);
        if (framebuffer_shadow) memset(framebuffer_shadow->valid, 0, sizeof(framebuffer_shadow->valid));
    }
    present_surface(menu_framebuffer, surface, 0, 0, surface_width, surface_height);
    bare_virgl_restore_scanout();
    __atomic_store_n(&vga_snapshot_dirty, 1, __ATOMIC_RELEASE);
    guest_clock_acquire();
    paused_time += bare_time_us() - pause_started;
    guest_paused = false;
    guest_clock_release();
    __atomic_store_n(&g_audio_pause, guest_powered_off, __ATOMIC_RELEASE);
    if (g_bare_vga_worker)
        pc_vga_hold(0);
    bare_serial("Fenix86: OSD closed\n");
}

static bool shutdown_prompt, shutdown_selected, shutdown_from_menu, shutdown_confirmed;
static const char *shutdown_error;

static void shutdown_draw(void)
{
    osd_clear_opaque();
    osd_draw_box_titled(15, 7, 50, 11, "Power off computer", OSD_ATTR_NORMAL);
    osd_print_center(10, "Turn off this computer?", OSD_ATTR_NORMAL);
    osd_print_center(12, shutdown_error ? shutdown_error : "Unsaved work will be lost.",
                     shutdown_error ? OSD_ATTR(OSD_LIGHTRED, OSD_BLUE) : OSD_ATTR_HIGHLIGHT);
    osd_print(24, 15, "   Cancel   ", shutdown_selected ? OSD_ATTR_NORMAL : OSD_ATTR_SELECTED);
    osd_print(44, 15, "  Power off  ", shutdown_selected ? OSD_ATTR_SELECTED : OSD_ATTR_NORMAL);
}

static void shutdown_open(void)
{
    if (shutdown_prompt)
        return;
    shutdown_from_menu = guest_paused;
    if (!guest_paused)
        menu_open(MENU_RESUME);
    if (!guest_paused) {
        bare_serial("Fenix86: no display for power confirmation\n");
        return;
    }
    shutdown_prompt = true;
    shutdown_selected = shutdown_confirmed = false;
    shutdown_error = NULL;
    shutdown_draw();
    bare_serial("Fenix86: host power confirmation opened\n");
}

static void shutdown_key(unsigned key)
{
    if (key == 0xe04b || key == 0xe04d || key == 0x0f) {
        shutdown_selected = key == 0x0f ? !shutdown_selected : key == 0xe04d;
        shutdown_draw();
    } else if (key == 1 || key == 0x1c || key == 0xe01c) {
        if (key != 1 && shutdown_selected) {
            /* Perform the transition outside keyboard and USB callbacks. */
            shutdown_confirmed = true;
            return;
        }
        shutdown_prompt = shutdown_confirmed = false;
        bare_serial("Fenix86: host power cancelled\n");
        if (!shutdown_from_menu) menu_close();
        else if (menu_power_open) menu_power_draw();
        else if (settingsui_is_open()) settingsui_redraw();
        else if (picker != PICK_NONE) picker_draw();
        else menu_draw();
    }
}

static void shutdown_apply(PC *pc, const BareBoot *boot)
{
    shutdown_selected = shutdown_confirmed = false;
    if (!ide_poweroff_ready(pc->ide) || !ide_poweroff_ready(pc->ide2)) {
        shutdown_error = "Disk busy or sync failed. Resume and retry.";
    } else {
        shutdown_error = bare_host_power_off(boot);
    }
    bare_serial(shutdown_error);
    bare_serial("\n");
    shutdown_draw();
}

static void menu_key(PC *pc, unsigned key)
{
    if (menu_power_open) {
        if (key == 1) {
            menu_power_open = false;
            settingsui_redraw();
        } else if (host_suspend_available && bare_virgl_s3_ready() && (key == 0x1c || key == 0xe01c)) {
            host_suspend_pending = true;
        } else if (host_suspend_available && bare_virgl_s3_ready() && key == 0x26) { /* L */
            bare_lid_set(!bare_lid_get());
            menu_power_draw();
        }
        return;
    }
    if (settingsui_is_open()) {
        switch (key) {
        case 0xe048: key = KEY_UP; break;
        case 0xe04b: key = KEY_LEFT; break;
        case 0xe04d: key = KEY_RIGHT; break;
        case 0xe050: key = KEY_DOWN; break;
        case 0xe049: key = KEY_PAGEUP; break;
        case 0xe051: key = KEY_PAGEDOWN; break;
        case 0xe053: key = KEY_DELETE; break;
        case 0xe01c: key = KEY_ENTER; break;
        }
        if (key == KEY_ENTER) {
            switch (settingsui_action()) {
            case SETTINGS_RESUME: menu_close(); return;
            case SETTINGS_RESET: pc->reset_request = 1; menu_close(); return;
            case SETTINGS_HOST_OFF: shutdown_open(); return;
            case SETTINGS_LAPTOP:
                menu_power_open = true;
                menu_power_draw();
                bare_serial("Fenix86: power OSD opened\n");
                return;
            }
        }
        settingsui_handle_key((int)key, true);
        if (!settingsui_is_open())
            menu_close();
        return;
    }
    if (picker != PICK_NONE) {
        picker_key(pc, key);
        return;
    }
    if (key == 1) {
        menu_close();
        return;
    }
    if (key == 0xe048 || key == 0xe050) {
        unsigned order[MENU_ROWS];
        const unsigned row_count = menu_order(order);
        for (unsigned i = 0; i < row_count; ++i)
            if (menu_row == order[i]) {
                menu_row = order[(i + (key == 0xe048 ? row_count-1 : 1)) % row_count];
                break;
            }
    }
    else if (key == 0x1c || key == 0xe01c) {
        if (menu_row <= MENU_RESET) {
            if (menu_row == MENU_RESET)
                pc->reset_request = 1;
            menu_close();
            return;
        }
        if (menu_row == MENU_HOST_OFF) {
            shutdown_open();
            return;
        }
        if (menu_row >= MENU_BOOT_FLOPPY && menu_row <= MENU_BOOT_CD) {
            if (boot_medium_present(menu_row)) {
                /* SeaBIOS devices are floppy=1, disk=2, CD=3, in priority order. */
                const uint16_t order[] = {0x321, 0x312, 0x213};
                next_boot_order = order[menu_row - MENU_BOOT_FLOPPY];
                pc->reset_request = 1;
                menu_close();
                return;
            }
            menu_status = "Boot medium unavailable";
            menu_draw();
            return;
        }
        bool floppy = menu_row == MENU_FLOPPY;
        if (machine_osd) {
            picker = PICK_DRIVE;
            unsigned slot = drive_slot();
            if (slot >= IMAGE_SLOTS) return;
            pick_row = slot_present(slot) ? 3 : 2;
            menu_status = NULL;
            if (pick_row == 3) picker_key(pc, key);
            else picker_draw();
            return;
        }
        const char *name = floppy ? bare_media_floppy_name() : bare_media_name(BARE_MEDIA_OPTICAL);
        if (name) {
            uint8_t drive = floppy ? 0 : 2;
            bool present = floppy ? fdd_is_inserted(drive) : ata_is_inserted(drive);
            bool success = present ? ejectdisk(drive, floppy) :
                           insertdisk(drive, floppy, !floppy, name);
            if (success && !floppy && !present) {
                /* Generic insertion suppresses attention for boot discs.
                 * Here the guest is already running and must recheck media. */
                ide_change_cd(pc->ide2, 0, ata_get_dev(drive), 1);
            }
            menu_status = !success ? "Media operation failed" :
                          present ? "Media ejected" : "Media inserted";
            if (success)
                bare_serial(present ? "Fenix86: OSD media ejected\n" :
                                      "Fenix86: OSD media inserted\n");
        }
    } else {
        return;
    }
    menu_draw();
}

typedef enum { INPUT_PS2, INPUT_XHCI, INPUT_UHCI, INPUT_OHCI, INPUT_COUNT } InputSource;

/* The setup guest cannot request a host reset on its own. Also require
 * the confirmation sequence from the local keyboard in the test session. */
static uint64_t reset_prompt, reset_confirm;
static bool display_toggle_pending;

static void mapped_action(unsigned action)
{
    static int unmuted = 16;
    int volume = config_get_volume(), phones = config_get_mix_headphones();
    switch (action) {
    case BIND_SETTINGS: menu_open(MENU_SETTINGS); return;
    case BIND_DISKS: menu_open(MENU_FLOPPY); return;
    case BIND_DISPLAY: display_toggle_pending = !display_toggle_pending; return;
    case BIND_VOLUME_DOWN: if (volume) --volume; break;
    case BIND_VOLUME_UP: if (volume < 16) ++volume; break;
    case BIND_MUTE:
        if (volume) { unmuted = volume; volume = 0; }
        else volume = unmuted;
        break;
    case BIND_PHONES_DOWN: if (phones) --phones; break;
    case BIND_PHONES_UP: if (phones < 16) ++phones; break;
    default: return;
    }
    config_set_volume(volume);
    config_set_mix_headphones(phones);
    char summary[64];
    snprintf(summary, sizeof(summary), "Fenix86: master volume %d headphones %d\n", volume, phones);
    bare_serial(summary);
}

static uint8_t held_keys[256];

static void keyboard_event(PC *pc, unsigned key, bool make, InputSource input)
{
    if (!pc) {
        if ((key & 127) == 28) {
            unsigned mask = 1u << input;
            if (startup_error && make && !boot_enter) restart_requested = true;
            if (make) boot_enter |= mask;
            else boot_enter &= ~mask;
        }
        if (startup_error) return;
        if (make && boot_server) bare_ftp_key(key);
        else if (make && key == 0x2d) boot_server = true;
        else if (make && (key == 1 || key == 28)) skip_server = true;
        return;
    }
    unsigned source = 1u << input;
    uint8_t *held = held_keys;
    static bool forwarded[256];
    static bool shortcut_down[2];
    enum { LEFT_META = 128 | 0x5b, RIGHT_META = 128 | 0x5c };
    static bool pending_meta[2];
    unsigned slot = (key & 0x7f) | (key > 0x7f ? 128 : 0);
    if (!key)
        return;
    uint8_t previous = held[slot];
    if (make) {
        held[slot] |= source;
        if (previous && !(previous & source))
            return;
    } else {
        held[slot] &= (uint8_t)~source;
        if (held[slot] || !(previous & source))
            return;
    }
    if (testing_pc && make && !previous && !guest_paused) {
        uint64_t now = bare_time_us();
        /* Require the physical selection and confirmation as well as a
         * reset from the dedicated diagnostic guest. Ignore key repeats. */
        const unsigned scan = key & 0x7f;
        reset_confirm = scan == 0x1c && now < reset_prompt ? now + 2000000 : 0;
        reset_prompt = (scan == 0x4d || scan == 0x50) ? now + 30000000 : 0;
    }
    bool meta = held[LEFT_META] || held[RIGHT_META];
    static bool consumed[256];
    if (consumed[slot]) {
        if (!make) consumed[slot] = false;
        return;
    }
    if (shutdown_prompt && make) {
        if (!previous) {
            consumed[slot] = true;
            pending_meta[0] = pending_meta[1] = false;
            shutdown_key(key);
        }
        return;
    }
    if (machine_osd && make && !previous && slot != LEFT_META && slot != RIGHT_META) {
        bool modified = held[29] || held[157] || held[42] || held[54] || held[56] || held[184];
        if (guest_paused && settingsui_is_open() && settingsui_binding_key(slot, meta, modified)) {
            consumed[slot] = true;
            pending_meta[0] = pending_meta[1] = false;
            return;
        }
        if (!guest_paused && !modified && !(meta && (forwarded[LEFT_META] || forwarded[RIGHT_META]))) {
            unsigned binding = slot | (meta ? BIND_WIN : 0);
            for (unsigned i = 0; i < BIND_COUNT; ++i) {
                if (bare_binding(i) != binding) continue;
                if (i == BIND_DISPLAY && !bare_mirror_available()) continue;
                consumed[slot] = true;
                pending_meta[0] = pending_meta[1] = false;
                mapped_action(i);
                return;
            }
        }
    }
    if ((key == 0x57 || key == 0x58) &&
        (shortcut_down[key - 0x57] || (make && meta && menu_framebuffer))) {
        if (make && !shortcut_down[key - 0x57]) {
            pending_meta[0] = pending_meta[1] = false;
            bool toggle = guest_paused && (settingsui_is_open() == (key == 0x57));
            if (guest_paused)
                menu_close();
            if (!toggle)
                menu_open(key == 0x58 ? MENU_FLOPPY : MENU_SETTINGS);
        }
        shortcut_down[key - 0x57] = make;
        return;
    }
    if ((slot == LEFT_META || slot == RIGHT_META) && menu_framebuffer) {
        bool *pending = &pending_meta[slot - LEFT_META];
        if (make) {
            /* Keep an unused Windows key out of the guest until we know
             * whether it belongs to a host shortcut. */
            if (!previous && !guest_paused && !guest_powered_off)
                *pending = true;
            return;
        }
        if (*pending) {
            *pending = false;
            if (!guest_paused && !guest_powered_off) {
                ps2_put_keycode(pc->kbd, 1, key);
                ps2_put_keycode(pc->kbd, 0, key);
            }
            return;
        }
    }
    if (!make && forwarded[slot]) {
        forwarded[slot] = false;
        ps2_put_keycode(pc->kbd, 0, key);
    } else if (make && guest_paused) {
        menu_key(pc, key);
    } else if (make && guest_powered_off) {
        if (key == 0x1c || key == 0xe01c)
            pc->reset_request = 1;
    } else if (make) {
        for (unsigned index = LEFT_META; index <= RIGHT_META; ++index) {
            if (pending_meta[index - LEFT_META]) {
                pending_meta[index - LEFT_META] = false;
                forwarded[index] = true;
                ps2_put_keycode(pc->kbd, 1, 0xe000 | (index & 0x7f));
            }
        }
        forwarded[slot] = true;
        ps2_put_keycode(pc->kbd, 1, key);
    }
}

static void clear_framebuffer(const BareFramebuffer *fb)
{
    const unsigned bytes = bare_pixel_bytes(fb->format);
    volatile uint8_t *line = (void *)(uintptr_t)fb->span.base;
    for (unsigned y = 0; y < fb->height; ++y) {
        for (unsigned x = 0; x < fb->width; ++x)
            bare_store_pixel(line, x, bytes, 0);
        line += fb->stride_bytes;
        bare_time_us();
    }
}

static void present_text(VGAState *vga)
{
    static int previous_mode = -1;
    volatile uint16_t *target = (void *)0xb8000;
    int mode = vga_get_mode(vga);
    if (mode != 1) {
        if (mode == previous_mode)
            return;
        for (size_t cell = 0; cell < 80 * 25; ++cell)
            target[cell] = 0x0720;
        if (mode == 2) {
            const char *message = "Guest graphics require a linear host framebuffer.";
            for (size_t i = 0; message[i]; ++i)
                target[i] = 0x0700 | (uint8_t)message[i];
        }
    } else {
        unsigned columns = (unsigned)vga_get_text_cols(vga);
        unsigned scanlines = vga->cr[0x12] | ((vga->cr[7] & 2u) << 7) |
                             ((vga->cr[7] & 0x40u) << 3);
        unsigned rows = (scanlines + 1) / (unsigned)vga_get_char_height(vga);
        unsigned start = (unsigned)vga_get_start_addr(vga) * 4;
        unsigned stride = (unsigned)vga_get_line_offset(vga) * 8;
        for (unsigned y = 0; y < 25; ++y) {
            for (unsigned x = 0; x < 80; ++x) {
                uint16_t cell = 0x0720;
                if (y < rows && x < columns) {
                    unsigned offset = (start + y * stride + x * 4) & 0x1fffe;
                    cell = vga->vga_ram[offset] | (uint16_t)vga->vga_ram[offset + 1] << 8;
                }
                target[y * 80 + x] = cell;
            }
        }
    }
    previous_mode = mode;
}

static bool ps2_wait(uint8_t mask, bool set)
{
    uint64_t until = bare_time_us() + 20000;
    do {
        uint8_t status = in8(0x64);
        if (status == 0xff)
            return false;
        if (((status & mask) != 0) == set)
            return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static bool ps2_write(uint16_t port, uint8_t value)
{
    if (!ps2_wait(2, false))
        return false;
    out8(port, value);
    return true;
}

static unsigned ps2_mouse_packet_size = 3;

static bool ps2_mouse_read(uint8_t *value, uint64_t timeout_us)
{
    uint64_t until = bare_time_us() + timeout_us;
    do {
        uint8_t status = in8(0x64);
        if (status == 0xff)
            return false;
        if (status & 1) {
            uint8_t data = in8(0x60);
            if (status & 0x20) {
                *value = data;
                return !(status & 0xc0);
            }
        }
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static bool ps2_mouse_command(uint8_t command)
{
    uint8_t reply;
    return ps2_write(0x64, 0xd4) && ps2_write(0x60, command) &&
           ps2_mouse_read(&reply, 20000) && reply == 0xfa;
}

static bool initialize_ps2_mouse(void)
{
    static const uint8_t wheel_rates[] = {200, 100, 80};
    uint8_t id, result;
    if (!ps2_mouse_command(0xf6))
        return false;

    bool identified = true;
    for (unsigned i = 0; i < sizeof(wheel_rates); ++i) {
        if (!ps2_mouse_command(0xf3) || !ps2_mouse_command(wheel_rates[i])) {
            identified = false;
            break;
        }
    }
    if (!identified || !ps2_mouse_command(0xf2) || !ps2_mouse_read(&id, 20000) ||
        (id != 0 && id != 3)) {
        /* Restore a known packet format before enabling reports. */
        if (!ps2_mouse_command(0xff) || !ps2_mouse_read(&result, 750000) ||
            result != 0xaa || !ps2_mouse_read(&id, 20000) || id != 0)
            return false;
    }
    if (!ps2_mouse_command(0xf4))
        return false;
    ps2_mouse_packet_size = id == 3 ? 4 : 3;
    if (id == 3)
        bare_serial("Fenix86: PS/2 mouse wheel enabled\n");
    return true;
}

/* Give embedded controllers time to finish a command before switching
 * between keyboard and auxiliary traffic. Only run during initialization. */
static void ps2_settle(unsigned us)
{
    const uint64_t deadline = bare_time_us() + us;
    while (bare_time_us() < deadline) {
        uint8_t status = in8(0x64);
        if (status == 0xff) break;
        if (status & 1) (void)in8(0x60);
        cpu_pause();
    }
}

static void ps2_enable_embedded(uint8_t config)
{
    /* Poll both interfaces, enable translation and clear both clock inhibits.
     * Firmware may have left keyboard scanning and AUX reporting disabled. */
    if (ps2_write(0x64, 0x60))
        ps2_write(0x60, (config | 0x40) & (uint8_t)~0x33u);
    ps2_write(0x64, 0xae);
    ps2_write(0x64, 0xa8);
    ps2_settle(120000);
    if (ps2_write(0x60, 0xf4) && ps2_wait(1, true))
        (void)in8(0x60);
    ps2_settle(120000);
    /* Touchpad and pointing stick share the standard three-byte stream.
     * Do not send the wheel negotiation sequence to the embedded mux. */
    ps2_mouse_packet_size = 3;
    uint8_t ack;
    if (ps2_write(0x64, 0xd4) && ps2_write(0x60, 0xf4))
        (void)ps2_mouse_read(&ack, 750000);
    ps2_settle(100000);
    ps2_write(0x64, 0xa8);
    ps2_write(0x64, 0xae);
}

static void initialize_ps2(void)
{
    if (!ps2_write(0x64, 0xad))
        return;
    ps2_write(0x64, 0xa7);
    for (unsigned i = 0; i < 32 && (in8(0x64) & 1); ++i)
        in8(0x60);

    if (ps2_write(0x64, 0x20) && ps2_wait(1, true)) {
        uint8_t config = in8(0x60);
        if (menu_power_available) {
            BareLaptopPower power;
            bare_laptop_power_read(&power);
            if (power.lid != BARE_LID_UNKNOWN) {
                ps2_enable_embedded(config);
                return;
            }
        }
        if (ps2_write(0x64, 0x60))
            ps2_write(0x60, (config | 0x40) & (uint8_t)~3u);
    }
    if (ps2_write(0x64, 0xa8) && !initialize_ps2_mouse())
        ps2_write(0x64, 0xa7);
    ps2_write(0x64, 0xae);
}

typedef struct {
    int x, y, speed;
    bool inverted;
} MouseScale;

static void mouse_event(PC *pc, InputSource source, int x, int y, int dz, int buttons)
{
    static MouseScale scales[INPUT_COUNT];
    static int held[INPUT_COUNT], forwarded;
    if (!pc->mouse_enabled) {
        memset(held, 0, sizeof(held));
        if (forwarded) ps2_mouse_event(pc->mouse, 0, 0, 0, 0);
        forwarded = 0;
        return;
    }
    held[source] = buttons;
    buttons = 0;
    for (unsigned i = 0; i < INPUT_COUNT; ++i)
        buttons |= held[i];
    if (guest_paused) {
        if ((forwarded & buttons) != forwarded) {
            forwarded &= buttons;
            ps2_mouse_event(pc->mouse, 0, 0, 0, forwarded);
        }
        return;
    }
    forwarded = buttons;
    MouseScale *scale = &scales[source];
    int speed = config_get_mouse_speed();
    bool invert = config_get_mouse_invert_y();
    if (scale->speed != speed || scale->inverted != invert)
        *scale = (MouseScale){.speed = speed, .inverted = invert};
    x = x * speed + scale->x;
    y = (invert ? -y : y) * speed + scale->y;
    scale->x = x % 100;
    scale->y = y % 100;
    ps2_mouse_event(pc->mouse, x / 100, y / 100, dz, buttons);
}

static unsigned ps2_packet_used, ps2_prefix;
static uint64_t ps2_next_poll;

static void resume_ps2(PC *pc)
{
    /* A key-up can arrive while the controller is asleep. Release only
     * the PS/2 contribution, preserving keys held by other sources. */
    for (unsigned slot = 1; slot < 256; ++slot) {
        if (held_keys[slot] & (1u << INPUT_PS2)) {
            unsigned key = slot < 128 ? slot : 0xe000 | (slot & 0x7f);
            keyboard_event(pc, key, false, INPUT_PS2);
        }
    }
    mouse_event(pc, INPUT_PS2, 0, 0, 0, 0);
    ps2_packet_used = ps2_prefix = 0;
    ps2_next_poll = 0;
    initialize_ps2();
    bare_serial("Fenix86: PS/2 reinitialized after S3\n");
}

static void mouse_byte(PC *pc, uint8_t value)
{
    static uint8_t packet[4];
    if (!ps2_packet_used && !(value & 8))
        return;
    packet[ps2_packet_used++] = value;
    if (ps2_packet_used != ps2_mouse_packet_size)
        return;
    ps2_packet_used = 0;
    int x = packet[1] - ((packet[0] & 0x10) ? 256 : 0);
    int y = packet[2] - ((packet[0] & 0x20) ? 256 : 0);
    if (packet[0] & 0xc0)
        x = y = 0;
    int dz = ps2_mouse_packet_size == 4 ? (int8_t)packet[3] : 0;
    mouse_event(pc, INPUT_PS2, x, -y, dz, packet[0] & 7);
}

static void poll_ps2(PC *pc)
{
    if (bare_timer_fast()) {
        const uint64_t now = bare_time_us();
        if (now < ps2_next_poll)
            return;
        ps2_next_poll = now + 4000;
    }
    for (unsigned i = 0; i < 16; ++i) {
        uint8_t status = in8(0x64);
        if (!(status & 1) || status == 0xff)
            return;
        uint8_t code = in8(0x60);
        if (status & 0xc0)
            continue;
        if (status & 0x20) {
            if (pc) mouse_byte(pc, code);
            continue;
        }
        if (code == 0xe0) {
            ps2_prefix = 0xe000;
        } else {
            keyboard_event(pc, ps2_prefix | (code & 0x7f), (code & 0x80) == 0, INPUT_PS2);
            ps2_prefix = 0;
        }
    }
}

static void usb_key(PC *pc, InputSource source, uint8_t usage, bool make)
{
    keyboard_event(pc, ps2_linux_to_set1(hid_to_linux_keycode(usage)), make, source);
}

static void poll_usb_keyboard(PC *pc)
{
    extern uint8_t g_kbd_typematic;
    static uint8_t held[INPUT_COUNT][BARE_USB_KEYBOARD_BYTES];
    static InputSource repeat_source;
    static uint8_t repeating;
    static uint64_t repeat_at;
    static bool (*const read_report[INPUT_COUNT])(uint8_t *) = {
        [INPUT_XHCI] = bare_xhci_keyboard,
        [INPUT_UHCI] = bare_uhci_keyboard,
        [INPUT_OHCI] = bare_ohci_keyboard,
    };
    for (InputSource source = INPUT_XHCI; source < INPUT_COUNT; ++source) {
        uint8_t report[BARE_USB_KEYBOARD_BYTES];
        if (!read_report[source](report))
            continue;
        /* ErrorRollOver and related HID status codes leave that keyboard's state intact. */
        bool valid = true;
        for (unsigned i = 2; i < sizeof(report); ++i)
            if (report[i] && report[i] < 4)
                valid = false;
        if (!valid)
            continue;
        uint8_t *previous = held[source];
        unsigned slots = sizeof(report) - 2;
        for (unsigned i = 2; i < sizeof(report); ++i) {
            if (previous[i] && !memchr(report + 2, previous[i], slots)) {
                usb_key(pc, source, previous[i], false);
                if (repeat_source == source && repeating == previous[i])
                    repeating = 0;
            }
        }
        uint8_t changed = previous[0] ^ report[0];
        for (unsigned i = 0; i < 8; ++i)
            if (changed & (1u << i))
                usb_key(pc, source, (uint8_t)(0xe0 + i), (report[0] & (1u << i)) != 0);
        for (unsigned i = 2; i < sizeof(report); ++i) {
            if (report[i] && !memchr(previous + 2, report[i], slots)) {
                usb_key(pc, source, report[i], true);
                repeat_source = source;
                repeating = report[i];
                repeat_at = bare_time_us() + (1u + ((g_kbd_typematic >> 5) & 3)) * 250000u;
            }
        }
        memcpy(previous, report, sizeof(report));
    }
    if (repeating) {
        uint64_t now = bare_time_us();
        if (now >= repeat_at) {
            usb_key(pc, repeat_source, repeating, true);
            unsigned rate = g_kbd_typematic;
            repeat_at = now + (8u + (rate & 7)) * (1u << ((rate >> 3) & 3)) * 4170u;
        }
    }
}

static void poll_boot_input(void)
{
    poll_ps2(NULL);
    bare_xhci_poll();
    bare_uhci_poll();
    bare_ohci_poll();
    poll_usb_keyboard(NULL);
}

_Noreturn void bare_failed_boot_wait(void)
{
    /* Consume pending keys before arming. Even a failed timer must leave
     * the built-in keyboard usable, without polling uninitialized USB. */
    if (boot_input_ready) poll_boot_input();
    startup_error = true;
    unsigned drain = 32;
    while (!restart_requested) {
        if (boot_input_ready) poll_boot_input();
        else {
            unsigned status = in8(0x64);
            if (status != 255 && (status & 1)) {
                unsigned code = in8(0x60);
                if (!(status & 0xe0) && (code & 127) == 28) {
                    if (!drain && !boot_enter && code == 28) restart_requested = true;
                    boot_enter = code == 28;
                }
                if (drain) --drain;
            } else drain = 0;
        }
        cpu_pause();
    }
    bare_serial("Fenix86: startup restart requested\n");
    out8(0x64, 0xfe);
    for (unsigned i = 0; i < 100000; ++i) cpu_pause();
    out8(0xcf9, 0x06);
    bare_halt();
}

static void boot_irq(void *pic, int irq, int level)
{
    (void)pic; (void)irq; (void)level;
}

static unsigned disk_rows, disk_failed_count, disk_installed;
static DiskResult disk_results[DISK_RESULTS];
static char disk_models[DISK_RESULTS][41];

static bool test_ide_read(void *ctx, uint32_t lba, unsigned count, uint8_t *out)
{
    return bare_ata_read_run(ctx, lba, count, out);
}

/* Sector numbers passed to these drivers are always in guest 512-byte units.
 * Inspect the table and private header only when they claim a Fenix86 install. */
static void test_disk(const char *bus, unsigned port, uint64_t size, unsigned bytes,
                      BareEspBlockRead read, void *disk, const char *failure, const char *model)
{
    uint8_t data[4096];
    Volume v;
    bool installed = false;
    unsigned factor = bytes / 512, reads = 0;
    if (!failure && (!read || (bytes != 512 && bytes != 4096) ||
                     size < bytes || size > BARE_GUEST_DISK_MAX || (size & (bytes-1))))
        failure = "unsupported geometry";
    if (!failure) {
        uint32_t last = (uint32_t)((size >> (bytes == 4096 ? 12 : 9)) - 1);
        if (!read(disk, 0, factor, data)) failure = "cannot read sector 0";
        else {
            ++reads;
            if (data[466] == VOLUME_TYPE && data[450] == 0xef) {
                if (!volume_layout(data, bytes, last, volume_word(data+440), &v))
                    failure = "Fenix86 layout mismatch";
                else if (!read(disk, v.start * factor, factor, data) || memcmp(&v, data, sizeof(v)))
                    failure = "Fenix86 header mismatch";
                else installed = true;
            }
        }
        if (!failure) {
            if (read(disk, (last >> 1) * factor, factor, data)) ++reads;
            else failure = "middle read failed";
        }
        if (!failure) {
            if (read(disk, last * factor, factor, data)) ++reads;
            else failure = "last read failed";
        }
    }
    char line[80];
    if (failure) {
        ++disk_failed_count;
        snprintf(line, sizeof(line), "%s %u   FAIL   %s", bus, port, failure);
    } else {
        disk_installed += installed;
        snprintf(line, sizeof(line), "%s %u   PASS   %u MiB   %u B   %s", bus, port,
                 (unsigned)(size >> 20), bytes, installed ? "Fenix86 header OK" : "read only");
    }
    bare_serial("Fenix86: native disk test ");
    bare_serial(line);
    bare_serial("\n");
    if (disk_rows < DISK_RESULTS) {
        DiskResult *r = &disk_results[disk_rows];
        if (model) snprintf(disk_models[disk_rows], 41, "%s", model);
        snprintf(r->drive, sizeof(r->drive), "%s %u", bus, port);
        r->mib = (unsigned)(size >> 20);
        r->sector = bytes;
        r->reads = reads;
        r->installed = installed;
        /* The controller reuses its error buffer on the very next probe. */
        if (failure) snprintf(r->reason, sizeof(r->reason), "%s", failure);
    }
    ++disk_rows;
}

/* Only capacities and the status of three reads leave the host. A missing
 * medium is not a successful drive test. No write handles are requested. */
static void removable_test(DiskReport *report, bool high, bool floppy)
{
    uint8_t sector[2048], *snapshot = NULL;
    BareAta ata = {0};
    unsigned failed = 0, found = 0, count = floppy ? 2 : 3;
    for (unsigned i = 0; i < count; ++i) {
        bool usb = i == count-1;
        const char *name = usb ? "USB" : floppy ? "FDC" : i ? "AHCI" : "IDE";
        DiskResult r = {0};
        snprintf(r.drive, sizeof(r.drive), "%s", name);
        r.sector = floppy ? 512 : 2048;
        unsigned blocks;
        if (floppy) blocks = usb ? bare_usb_floppy_open(high, &snapshot) : bare_fdc_open();
        else if (usb) blocks = (unsigned)(bare_usb_optical_open(high) >> 11);
        else if (i) blocks = bare_ahci_optical_open();
        else blocks = bare_atapi_open(&ata) ? (unsigned)ata.sectors : 0;
        if (blocks) {
            ++found;
            r.mib = floppy ? blocks/2 : blocks/512; /* Floppy capacities in KiB. */
            for (unsigned j = 0; j < 3; ++j) {
                unsigned lba = j == 0 ? 0 : j == 1 ? blocks/2 : blocks-1;
                bool ok;
                if (floppy) {
                    /* USB open has already read the complete disk into RAM. */
                    ok = usb ? snapshot && bare_usb_floppy_ready() : bare_fdc_read(lba, 1, sector);
                } else ok = usb ? bare_usb_optical_read(lba, sector) :
                            i ? bare_ahci_optical_read(lba, sector) : bare_atapi_read(&ata, lba, sector);
                if (!ok) {
                    snprintf(r.reason, sizeof(r.reason), "Read failed at block %u", lba);
                    ++failed;
                    break;
                }
                ++r.reads;
            }
        }
        if (floppy && !usb) bare_fdc_close();
        if (floppy && usb && snapshot) {
            bare_usb_floppy_close();
            free(snapshot);
        }
        char line[80];
        snprintf(line, sizeof(line), "Fenix86: %s test %s %s %u blocks\n", floppy ? "Floppy" : "CD-ROM",
                 name, !blocks ? "N/A" : r.reason[0] ? "FAIL" : "PASS", blocks);
        bare_serial(line);
        report->results[i] = r;
    }
    report->count = count;
    report->failed = failed;
    report->installed = found;
    __atomic_store_n(&report->state, REPORT_READY, __ATOMIC_RELEASE);
}

/* Windows D3D and Glide share this textured F86GCU packet. The setup
 * framebuffer occupies the first 640x480 bytes. Reserve fixed, disjoint
 * scratch surfaces in its unused VRAM. No caller-supplied GPU addresses. */
static unsigned test_windows_3d(PC *pc, DrawReport *report)
{
    enum { COLOR = 1 << 20, TEX = 2 << 20 };
    if (!pc->wgpu || !pc->vga || !pc->vga->vga_ram || pc->vga->vga_ram_size < TEX + 4096)
        return DRAW_ABSENT;
    uint8_t *fb = pc->vga->vga_ram;
    unsigned x = report->frame & 15u;
    WgpuTextureTriangleCommand packet = {
        .triangle = {
            .color_offset = COLOR, .color_pitch = 1280, .width = 640, .height = 480,
            .pixel_bytes = 2, .color = 0xff00ff00, .color1 = 0xff00ff00, .color2 = 0xff00ff00,
            .flags = 0x2cc0, .vertices = {{256,256,0},{1280,256,0},{256,1280,0}}
        },
        .texture = {
            .offset = TEX, .pitch = 32, .width = 16, .height = 16, .pixel_bytes = 2,
            .flags = 0x2f, .vertices = {{4096,4096,65535},{57344,4096,65535},{4096,57344,65535}}
        }
    };
    for (unsigned i = 0; i < 3; ++i)
        packet.triangle.vertices[i].x += x * 16;
    memset(fb + COLOR, 0x22, 480 * 1280);
    for (unsigned i = 0; i < 256; ++i)
        ((uint16_t *)(fb + TEX))[i] = (i ^ (i >> 4)) & 4 ? 0x0320 : 0xffff;
    const BareGpuDriverCaps *gpu = bare_gpu_driver_caps();
    unsigned cpu = bare_render_cpu_draws(), draws = gpu->hw_submissions_3d;
    unsigned done = gpu->hw_completions, resets = gpu->hw_resets;
    bool ok = wgpu_probe_texture(pc->wgpu, &packet);
    bare_render_gm965_flush();
    const volatile uint16_t *pixels = (void *)(fb + COLOR);
    if (!ok || pixels[24*640+24+x] != 0x07e0 || pixels[72*640+72+x] != 0x2222 ||
        gpu->hw_resets != resets)
        return DRAW_ERROR;
    for (unsigned j = 0; j < DRAW_ROWS; ++j)
        for (unsigned i = 0; i < DRAW_COLS; ++i)
            report->sample[j][i] = (pixels[(12+j*2)*640+8+i*2] >> 5) & 63;
    if (bare_render_cpu_draws() != cpu)
        return DRAW_SW;
    if (gpu->backend == BARE_GPU_BACKEND_VIRGL)
        return DRAW_VIRTUAL;
    return !gpu->quarantined && gpu->hw_submissions_3d != draws &&
           gpu->hw_completions != done ? DRAW_HW : DRAW_UNKNOWN;
}

static unsigned test_hw, test_virtual;
static bool test_triangle(uint8_t *lfb, const void *cmd, const void *tex)
{
    const BareGpuDriverCaps *gpu = bare_gpu_driver_caps();
    const unsigned draws = gpu->hw_submissions_3d, done = gpu->hw_completions;
    const unsigned resets = gpu->hw_resets;
    const bool ok = bare_gpu_driver_triangle(lfb, cmd, tex);
    if (ok && gpu->backend == BARE_GPU_BACKEND_VIRGL)
        __atomic_fetch_add(&test_virtual, 1u, __ATOMIC_RELAXED);
    else if (ok && !gpu->quarantined && gpu->hw_resets == resets &&
             gpu->hw_submissions_3d != draws && gpu->hw_completions != done)
        __atomic_fetch_add(&test_hw, 1u, __ATOMIC_RELAXED);
    return ok;
}

static unsigned test_draw_route(PC *pc, bool begin)
{
    static bool armed;
    static unsigned cpu, hw, virt;
    unsigned now = voodoo2_cpu_triangles(pc->voodoo2);
    if (begin) {
        cpu = now;
        hw = __atomic_load_n(&test_hw, __ATOMIC_RELAXED);
        virt = __atomic_load_n(&test_virtual, __ATOMIC_RELAXED);
        armed = true;
        return DRAW_UNKNOWN;
    }
    if (!armed)
        return DRAW_UNKNOWN;
    armed = false;
    if (cpu != now)
        return hw != __atomic_load_n(&test_hw, __ATOMIC_RELAXED) || virt != __atomic_load_n(&test_virtual, __ATOMIC_RELAXED) ? DRAW_MIXED : DRAW_SW;
    if (virt != __atomic_load_n(&test_virtual, __ATOMIC_RELAXED))
        return DRAW_VIRTUAL;
    return hw != __atomic_load_n(&test_hw, __ATOMIC_RELAXED) ? DRAW_HW : DRAW_UNKNOWN;
}

/* The test guest can only request a fixed read-only snapshot. Never use
 * guest-provided addresses, counts or disk selectors for host I/O. */
static void service_disk_test(PC *pc, bool high, const BareBoot *boot)
{
    static bool scanned;
    if (!pc->phys_mem || (size_t)pc->phys_mem_size < REPORT_ADDR + sizeof(DiskReport)) return;
    DiskReport *report = (void *)((uint8_t *)pc->phys_mem + REPORT_ADDR);
    unsigned request = __atomic_load_n(&report->state, __ATOMIC_ACQUIRE);
    if (request == REPORT_CPU_ENGINE) {
        uint32_t features[4];
        cpuid(1, 0, features);
        report->count = accelerated_cpu ? (features[2] & 32 ? 2 : 3) : 1;
        __atomic_store_n(&report->state, REPORT_READY, __ATOMIC_RELEASE);
        return;
    }
    if (request == REPORT_DRAW_BEGIN || request == REPORT_DRAW_END || request == REPORT_WIN3D) {
        report->count = request == REPORT_WIN3D ? test_windows_3d(pc, (DrawReport *)report) :
                        test_draw_route(pc, request == REPORT_DRAW_BEGIN);
        __atomic_store_n(&report->state, REPORT_READY, __ATOMIC_RELEASE);
        return;
    }
    if (request == REPORT_FLOPPY || request == REPORT_CD) {
        removable_test(report, high, request == REPORT_FLOPPY);
        return;
    }
    if (request != REPORT_REQUEST && request != REPORT_INFO) return;
    if (!scanned) {
        scanned = true;
        bare_ahci_test(test_disk);
        bare_nvme_test(high, test_disk);
        unsigned cursor = 0;
        for (unsigned i = 0;; ++i) {
            BareAta d;
            if (i < 4) {
                if (!(i ? bare_ata_open(&d, i-1) : bare_ata_open_primary_master(&d))) continue;
            } else if (!bare_ata_next_native(&d, &cursor)) break;
            test_disk("IDE", i, d.sectors * 512, 512, test_ide_read, &d, NULL, d.model);
        }
    }
    if (request == REPORT_INFO) {
        if (!info.count) {
            uint32_t features[4];
            cpuid(1, 0, features);
            const char *engine = accelerated_cpu ? (features[2] & 32 ? "Intel VT-x" : "AMD-V") :
                                                   "Software + native register blocks";
            bare_info_report(boot, engine, &info, disk_results, disk_models, disk_rows);
        }
        InfoReport *out = (void *)report;
        memcpy(out->line, info.line, sizeof(info.line));
        out->count = info.count;
        __atomic_store_n(&out->state, REPORT_READY, __ATOMIC_RELEASE);
        bare_serial("Fenix86: computer info ready\n");
        return;
    }
    report->count = disk_rows < DISK_RESULTS ? disk_rows : DISK_RESULTS;
    report->failed = disk_failed_count;
    report->installed = disk_installed;
    memcpy(report->results, disk_results, sizeof(disk_results));
    __atomic_store_n(&report->state, REPORT_READY, __ATOMIC_RELEASE);
    bare_serial("Fenix86: native disk results ready\n");
}

static void boot_extras(const BareBoot *boot, const BareFramebuffer *fb)
{
    if (!boot->setup_ftp) {
        bare_start_step("X  FTP server     Enter  Continue boot");
        bare_serial("Fenix86: FTP boot prompt\n");
        uint64_t start = bare_time_us();
        while (!skip_server && !boot_server && bare_time_us() - start < 3000000)
            poll_boot_input();
        if (!boot_server) return;
    }
    boot_server = true;
    bare_start_step("Finding installed FTP volumes");
    bare_ftp_scan(boot->firmware == BARE_UEFI);
    NE2000State *card = isa_ne2000_init(0x300, 9, NULL, boot_irq);
    bare_ethernet_bind(card, boot->firmware == BARE_UEFI);
    bare_net_card(card);
    bare_ftp_open();
    while (bare_ftp_step()) {
        poll_boot_input();
        if (osd_take_dirty()) {
            memset(surface, 0, sizeof(surface));
            osd_render((uint8_t *)surface, surface_width * 4, surface_width, surface_height);
            present_surface(fb, surface, 0, 0, surface_width, surface_height);
        }
    }
    out8(0x64, 0xfe);
    for (unsigned i = 0; i < 100000; ++i) cpu_pause();
    out8(0xcf9, 0x06);
    bare_halt();
}

_Noreturn void bare_guest(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    bool pace_pending = (boot->flags & BARE_NT5_PROFILE) != 0;
    bool have_fb = bare_framebuffer_valid(framebuffer);
    bool have_text = boot->firmware == BARE_BIOS && framebuffer->format == BARE_VGA_TEXT;
    if (have_fb) {
        if (framebuffer->width < SURFACE_WIDTH)
            surface_width = (int)framebuffer->width;
        if (framebuffer->height < SURFACE_HEIGHT)
            surface_height = (int)framebuffer->height;
    }
    /* Scale just the 640x480 diagnostic desktop, without guest letterboxing
     * it once inside a larger host surface. Preserve the 4:3 aspect. */
    testing_pc = boot->setup_test && !boot->setup_ftp;
    if (testing_pc && have_fb && surface_width >= 640 && surface_height >= 480) {
        surface_width = 640;
        surface_height = 480;
    }
    bare_start_step("Preparing guest memory");
    if (!bare_heap_init(boot->memory))
        wyse_fatal("guest heap missing");
    bare_gpu_driver_set_boot_info(boot);
    bare_start_step("Reading ACPI tables");
    menu_power_available = bare_laptop_start(boot, framebuffer);
#ifdef FENIX86_LAPTOP_ACPI
    acpi_select_laptop_profile(menu_power_available);
#endif
    bool have_voodoo = (boot->flags & BARE_VOODOO2) != 0;
    if (have_voodoo && have_fb) {
        voodoo_frame = malloc(VOODOO_FRAME_PIXELS * sizeof(*voodoo_frame));
        if (!voodoo_frame)
            wyse_fatal("Voodoo2 scanout buffer unavailable");
    }

    bare_start_step("Starting USB controllers");
    machine_osd = boot->emmc_guest || boot->local_disk || ((boot->flags & BARE_INLINE_HDD) &&
                  !boot->setup_test && !(boot->flags & (BARE_EXTERNAL_DISKS | BARE_EXTERNAL_ATAPI |
                                                        BARE_SETTINGS_DISK | BARE_PCI_GAMES)));
    image_high_mmio = boot->firmware == BARE_UEFI;
    rom = boot->rom;
    video_rom = boot->video_rom;
    if (machine_osd || (boot->flags & (BARE_USE_XHCI | BARE_ETHERNET)) || boot->usb_optical || boot->usb_floppy) {
        bool keyboard = (boot->flags & BARE_USB_KEYBOARD) != 0;
        bool mouse = (boot->flags & BARE_USB_MOUSE) != 0;
        bare_xhci_start(boot->firmware == BARE_UEFI, keyboard, mouse,
                        (machine_osd || testing_pc) ? 3 : ((boot->flags & BARE_EXTERNAL_USB) != 0) + boot->usb_optical + boot->usb_floppy,
                        machine_osd || testing_pc || boot->usb_optical || boot->usb_floppy,
                        machine_osd || testing_pc || boot->usb_floppy,
                        (boot->flags & BARE_USB_AUDIO) != 0,
                        (boot->flags & BARE_ETHERNET) != 0);
        bare_uhci_start(keyboard, mouse);
        bare_ohci_start(boot->firmware == BARE_UEFI, keyboard, mouse);
    }
    boot_input_ready = true;
    if ((boot->local_disk || boot->setup_ftp) && (boot->flags & BARE_ETHERNET) &&
        have_fb && surface_width >= OSD_COLS * OSD_CELL_W && surface_height >= OSD_ROWS * OSD_CELL_H) {
        initialize_ps2();
        boot_extras(boot, framebuffer);
    }
    if (boot->setup_ftp) wyse_fatal("FTP needs Ethernet and a graphical display");
    bare_start_step("Checking boot disk identity");
    const bool settings = (boot->flags & BARE_SETTINGS_DISK) != 0;
    if (boot->local_disk) {
        if (!boot->volume_id)
            wyse_fatal("missing boot disk signature");
        bare_ahci_local(boot->volume_id);
        bare_nvme_local(boot->volume_id);
    }
    const unsigned pci_disks = boot->local_disk || (boot->flags & BARE_PCI_GAMES) ? 2 : 1;
    const bool ahci = boot->local_disk || (boot->flags & BARE_EXTERNAL_AHCI) != 0;
    const bool nvme = boot->local_disk || (boot->flags & BARE_EXTERNAL_NVME) != 0;
    bare_start_step("Detecting SATA / AHCI devices");
    if (ahci || settings)
        bare_ahci_scan(ahci ? pci_disks : 0, settings);
    bare_start_step("Detecting NVMe devices");
    if (nvme || settings)
        bare_nvme_scan(boot->firmware == BARE_UEFI, nvme ? pci_disks : 0, settings);
    bare_start_step("Reading device settings");
    bare_settings_open(boot->local_disk ? boot->flags & ~BARE_SETTINGS_DISK : boot->flags);
    bare_start_step("Opening the guest disk");
    if (!bare_media_init(boot))
        wyse_fatal(boot->emmc_guest ? bare_emmc_error() : boot->local_disk ? bare_media_error() :
                   "configured companion guest disk missing or unsupported");
    int cpu_profile = pace_pending ? PC_CPU_PENTIUM_III : PC_CPU_PENTIUM;
    int vga_kb = bare_wgpu_workspace_mib(boot->flags) ? 8192 : 4096;
    if (machine_osd)
        bare_settings_profile(boot->guest_mib, cpu_profile, vga_kb, have_voodoo, boot->local_disk);
    bare_settings_load();
    const unsigned wgpu_workspace_mib = (unsigned)bare_settings_wgpu_get();
    PCConfig config = {
        .bios = "bios.bin",
        .vga_bios = video_rom.size ? "vgabios.bin" : NULL,
        .mem_size = (long)(machine_osd ? (unsigned)config_get_mem_size_mb() : boot->guest_mib) << 20,
        /* Leave room for textures beside 32-bit color and depth buffers. */
        .vga_mem_size = (machine_osd ? config_get_vga_mem_kb() : vga_kb) * 1024,
        .width = surface_width,
        .height = surface_height,
        .vga_force_8dm = surface_width < 720,
        .ide_bus_master = true,
        .cpu_gen = machine_osd ? config_get_cpu_gen() : cpu_profile,
        .fpu = machine_osd ? config_get_fpu() : 1,
        .wgpu_mb = wgpu_workspace_mib,
        .voodoo2 = machine_osd ? config_get_voodoo2() : have_voodoo,
        .voodoo2_mem = machine_osd ? config_get_voodoo2_mem() : 12,
        .enable_serial = 1,
    };
    config.fdd[0] = bare_media_floppy_name();
    if (!bare_media_floppy())
        config.ata[0] = bare_media_name(BARE_MEDIA_PRIMARY);
    if (testing_pc)
        config.ata[0] = bare_media_name(BARE_MEDIA_SECONDARY);
    else
        config.ata[1] = bare_media_name(BARE_MEDIA_SECONDARY);
    config.ata[2] = bare_media_name(BARE_MEDIA_OPTICAL);
    config.iscd[2] = config.ata[2] != NULL;

    bare_start_step("Starting CPU cores");
    bare_smp_init(boot);
    if (have_fb) {
        if (surface_width >= OSD_COLS * OSD_CELL_W && surface_height >= OSD_ROWS * OSD_CELL_H)
            menu_framebuffer = framebuffer;
        osd_init();
        settingsui_laptop_power(menu_power_available);
        settingsui_init();
    }
    bare_start_step("Preparing graphics");
    /* Both isolated backends share one engine and use private physical
     * buffers. They cannot use remapped addresses on IOMMU machines. */
    const bool isolated_gen8 = (boot->flags & BARE_EXPERIMENTAL_GEN8) &&
        boot->rsdp && !bare_acpi_table(boot, "DMAR") && !bare_acpi_table(boot, "IVRS") &&
        bare_gen8_configure();
    bare_virgl_configure(!have_fb);
    bare_virgl_set_scanout_size((unsigned)surface_width, (unsigned)surface_height);
    bare_start_step("Creating the virtual PC");
    PC *pc = pc_new(have_fb ? present : NULL, NULL, (void *)framebuffer,
                    (uint8_t *)surface, &config);
    if (!pc)
        wyse_fatal("could not create the guest PC");
    display_vga = pc->vga;
    pc->vga->setup_display = testing_pc;
    config_bind_pc(pc);
    if (boot->firmware == BARE_BIOS && menu_power_available && gm965_bind(menu_framebuffer)) {
        external_missing = !gm965_route(OUTPUT_MIRROR);
        if (external_missing)
            gm965_route(OUTPUT_PRIMARY);
    }
    bare_settings_restore();
    if (machine_osd && !boot->local_disk)
        config_set_picture(PICTURE_FILL);
    bare_x86_translate_enabled = (boot->flags & (BARE_X86_TRANSLATE | BARE_X86_BLOCKS)) != 0;
    bare_x86_direct_mov_enabled = true;
    bare_x86_direct_rmw_enabled = true;
    bare_x86_profile_enabled = (boot->flags & BARE_X86_TRANSLATE_PROFILE) != 0;
    load_bios_and_reset(pc);
    if (!isolated_gen8 && bare_gm965_attach_pc(boot, pc))
        bare_serial("Fenix86: isolated GM965 attached\n");
    if (pc->voodoo2 && isolated_gen8) {
        const bool attached = gpu3d_v2_attach_isolated(pc->voodoo2);
        /* Qualification may have opened the render ring even on failure.
         * Let it sleep until a guest actually submits work. */
        gpu3d_idle_release();
        bare_serial(attached ? "Fenix86: isolated Gen8 Voodoo2 enabled after first swap\n" :
                               "Fenix86: Gen8 unavailable for Voodoo2, using CPU renderer\n");
    }
    bool translate_voodoo = false;
    if (pc->voodoo2) {
        if (!bare_gpu_driver_caps()->is_probed) {
            (void)bare_virgl_prepare_direct_scanout();
            (void)bare_gpu_driver_probe(NULL, 0u);
        }
        translate_voodoo = bare_gpu_voodoo_route(bare_gpu_driver_caps(), isolated_gen8);
    }
    /* CPU choice is automatic, including for previously packaged guests. */
    const bool hardware_cpu = bare_auto_cpu(pc, boot->firmware == BARE_BIOS);
    accelerated_cpu = hardware_cpu;
    if (hardware_cpu)
        pace_pending = false;
    else
        bare_serial("Fenix86: software CPU backend\n");
    BareRenderPool *rows = NULL;
    const BareGpuDriverCaps *caps = bare_gpu_driver_caps();
    bool intel_batches = false;
    if (caps && ((caps->backend == BARE_GPU_BACKEND_NVIDIA_NATIVE && caps->pci_device == 0x1c82) ||
                 (caps->backend == BARE_GPU_BACKEND_INTEL_NATIVE && caps->pci_device == 0x3e92))) {
        uint32_t brand[13] = {0}, ext[4];
        cpuid(0x80000000u, 0, ext);
        if (ext[0] >= 0x80000004u) {
            for (unsigned i = 0; i < 3; ++i)
                cpuid(0x80000002u + i, 0, brand + i * 4);
            if (translate_voodoo)
                translate_voodoo = !bare_v2_cpu_preferred(caps, (const char *)brand, hardware_cpu, testing_pc);
#if defined(__x86_64__)
            if (have_fb && wgpu_workspace_mib && !isolated_gen8) {
                intel_batches = pc->wgpu && bare_uhd630_cpu_batches(caps, (const char *)brand,
                                                                    hardware_cpu, testing_pc);
                if (intel_batches || bare_gp107_i7_8700(caps, (const char *)brand, hardware_cpu, testing_pc))
                    rows = bare_render_row_pool();
            }
#endif
        }
    }
    if (translate_voodoo) {
        voodoo2_set_textured_w_workaround(pc->voodoo2,
            bare_gpu_needs_textured_w_workaround(bare_gpu_driver_caps()));
        voodoo2_track_buffer(pc->voodoo2, bare_gpu_v2_buffer);
        voodoo2_set_virgl_submit(pc->voodoo2, testing_pc ? test_triangle :
                                 (Voodoo2VirglSubmitFn)bare_gpu_driver_triangle);
    }
    bare_start_step("Starting audio");
    const uint32_t audio_flags = bare_settings_audio_flags();
    const BareHdaAnalogPreference hda_analog = bare_settings_hda_analog_get();
    const bool late_usb_audio = (audio_flags & BARE_HDA_AUDIO) && (boot->flags & BARE_USB_AUDIO);
    bare_gpu_prepare_display_audio(boot);
    bool audio = bare_audio_setup(pc, boot, hda_analog);
    bare_start_step("Starting Ethernet");
    if (boot->flags & BARE_ETHERNET)
        bare_ethernet_bind(pc->ne2000, boot->firmware == BARE_UEFI);
    if (testing_pc) {
        uint8_t *sector = (uint8_t *)(uintptr_t)boot->disk.base;
        sector[500] = ne2000_host_attached();
        if (boot->setup_debug && boot->disk.size == 1440*1024) {
            sector[499] = 1;
            memcpy(log_marker, sector + 1440*1024 - sizeof(log_marker), sizeof(log_marker));
        }
    }
    const bool wgpu_smp = wgpu_workspace_mib && (boot->flags & BARE_WGPU_SMP);
    if (have_voodoo && have_fb)
        voodoo_helper = pc->voodoo2;
    if (have_fb && (voodoo_helper || wgpu_smp)) {
        extern void (*volatile g_vga_core_idle)(void);
        g_vga_core_idle = display_idle;
    }
    bare_timer_retry_before_workers(boot);
    extern bool (*g_vga_core_pause)(void);
    g_vga_core_pause = bare_s3_park_requested;
    bare_start_step("Starting display and audio workers");
    /* The isolated GPU and VirGL stay on their original submission paths.
     * Reserve audio and display cores before looking for a spare core. */
    const bool batched = voodoo2_batched_renderer(voodoo_helper);
    const bool queue_voodoo = voodoo_helper && !batched && !translate_voodoo && !isolated_gen8;
    unsigned workers = bare_smp_workers(audio && bare_audio_has_worker() ? bare_audio_worker : NULL,
                                        have_fb ? pc_vga_core_run : NULL,
                                        (boot->flags & BARE_SMT_DISPLAY) != 0,
                                        wgpu_smp && isolated_gen8 ? bare_gen8_worker :
                                        queue_voodoo ? voodoo_worker : NULL, rows);
    if (intel_batches && rows && rows->assigned && !wgpu_select_cpu_batches(pc->wgpu))
        rows->assigned = 0;
    if (wgpu_smp)
        bare_render_enable_helper((workers & BARE_WORKER_DISPLAY_PHYSICAL) != 0);
    const bool pace_at_wall_rate = bare_timer_fast();
    g_bare_vga_worker = (workers & BARE_WORKER_DISPLAY) != 0;
    if (have_fb && !g_bare_vga_worker) {
        framebuffer_shadow = calloc(1, sizeof(*framebuffer_shadow));
        if (framebuffer_shadow)
            framebuffer_shadow->framebuffer = framebuffer;
    }
    if (voodoo_helper && g_bare_vga_worker) {
        if (batched && voodoo2_set_async(voodoo_helper,true)) {
            voodoo2_set_queue_busy(voodoo_helper,true);
            __atomic_store_n(&display_board,voodoo_helper,__ATOMIC_RELEASE);
        } else {
            voodoo2_set_split(voodoo_helper, true, true);
        }
        if (queue_voodoo && (workers & BARE_WORKER_RENDER) &&
            voodoo2_set_async(voodoo_helper, true)) {
            __atomic_store_n(&voodoo_queue, voodoo_helper, __ATOMIC_RELEASE);
            bare_serial("Fenix86: dedicated Voodoo2 render worker\n");
        }
        bare_serial("Fenix86: Voodoo2 shares display core\n");
    }
    bare_start_step("Starting keyboard and mouse");
    initialize_ps2();
#if FENIX86_EXPERIMENTAL_S3
    /* The profile can request Cherryview on machines where it never binds.
     * Only the isolated engine lacks a suspend and restore sequence. */
    host_suspend_available = menu_power_available && !isolated_gen8 &&
                             (!hardware_cpu || bare_vmx_s3_ready(pc)) &&
                             bare_s3_available(boot, framebuffer);
#else
    /* Until physical resume is qualified, preserve the original S3 profiles. */
    host_suspend_available = !hardware_cpu && !(boot->flags & BARE_EXPERIMENTAL_GEN8) &&
                             menu_power_available && bare_s3_available(boot, framebuffer);
#endif
    if (host_suspend_available && bare_virgl_s3_ready())
        bare_serial("Fenix86: host S3 available\n");

    uint32_t pcm_progress = pc->sb16_enabled ? sb16_dma_playback_progress(pc->sb16) : 0;
    uint64_t pcm_wall_until = 0;
    bool reported_pcm_clock = false;
    uint64_t next_text = 0;
    uint64_t next_guest_pm_edge = 0, next_profile = 0;
    const bool display_ddi = boot->display_kind == BARE_DISPLAY_INTEL_DDI;
    const bool display_recovery = display_ddi && (boot->flags & BARE_NATIVE_DISPLAY);
    uint16_t previous_boot_order = 0;
    bool boot_order_overridden = false;
    bool reported_voodoo_helper = false;
    bool reported_ide_dma = false;
    uint64_t audio_now = 0;
    bool usb_audio_clock_pending = false;
    if (have_fb) clear_framebuffer(framebuffer);
    if (menu_power_available) {
        if (boot->firmware == BARE_BIOS)
            bare_uhci_before_acpi();
        bare_events_start(hardware_cpu, hardware_cpu && bare_vmx_host_irq_ready(),
                          boot->firmware == BARE_UEFI);
        if (boot->firmware == BARE_BIOS)
            bare_uhci_after_acpi();
    }
    bool guest_started = false;
    uint64_t physical_shutdown_deadline = 0;
    uint64_t speed_anchor = 0;
    unsigned speed_budget = 0;
    for (;;) {
        bool audio_output_live = audio;
        if (workers & BARE_WORKER_AUDIO) {
            bare_audio_produce(audio_now);
        } else {
            audio_output_live = audio && bare_audio_pump(audio_now);
            if (!audio_output_live && pc->sb16_enabled && !guest_paused && !guest_powered_off)
                sb16_pump_silent(pc->sb16);
        }
        const int before_link = active_output();
        output_link_tick(audio_now);
        if (before_link != active_output() && guest_paused && !shutdown_prompt && !menu_power_open && settingsui_is_open())
            settingsui_redraw();
        /* Leave input callbacks before touching the physical display. */
        if (display_toggle_pending && !guest_paused) {
            display_toggle_pending = false;
            if (g_bare_vga_worker) pc_vga_hold(1);
            int count;
            const int *modes = bare_output_options(&count);
            bare_mirror_set(modes[(bare_mirror_get() + 1) % count]);
            present_surface(menu_framebuffer, surface, 0, 0, surface_width, surface_height);
            if (g_bare_vga_worker) pc_vga_hold(0);
        }
        const unsigned events = menu_power_available ? bare_events_take() : 0;
        const BareLid lid = events || !guest_started ?
            bare_laptop_event(pc, !guest_started, events) : BARE_LID_UNKNOWN;
        if (events & EVENT_BUTTON) {
            if (guest_powered_off || !acpi_guest_controls_power())
                shutdown_open();
            else
                physical_shutdown_deadline = bare_time_us() + 120000000;
        }
        if (lid != BARE_LID_UNKNOWN) {
            if (panel_index && bare_mirror_available()) {
                if (g_bare_vga_worker && !guest_paused) pc_vga_hold(1);
                if (output_lid(lid == BARE_LID_CLOSED)) {
                    if (guest_paused && !shutdown_prompt && !menu_power_open && settingsui_is_open())
                        settingsui_redraw();
                    present_surface(menu_framebuffer, guest_paused && menu_surface ? menu_surface : surface,
                                    0, 0, surface_width, surface_height);
                }
                if (g_bare_vga_worker && !guest_paused) pc_vga_hold(0);
            }
            host_suspend_pending |= bare_lid_get() && bare_lid_available() && suspend_lid == BARE_LID_OPEN &&
                                    lid == BARE_LID_CLOSED;
            suspend_lid = lid;
        }
        if (host_suspend_pending && !shutdown_prompt) {
            host_suspend_pending = false;
            const uint64_t started = bare_time_us();
            const bool parked = !hardware_cpu || bare_vmx_s3_park(pc);
            const bool resumed = parked && bare_s3_suspend(boot, framebuffer);
            /* A cancelled platform transition also needs a fresh VMLAUNCH. */
            if (hardware_cpu && parked && !bare_vmx_s3_restore(pc)) {
                bare_serial("Fenix86: VMX restore failed\n");
                bare_start_error("Cannot resume the virtual CPU", "Restart the computer.");
                bare_halt();
            }
            if (resumed) {
                bare_events_resume();
                usb_audio_clock_pending = audio && !workers && !bare_audio_has_worker();
                resume_ps2(pc);
                if (g_bare_vga_worker)
                    pc_vga_request(1);
                else {
                    if (framebuffer_shadow)
                        memset(framebuffer_shadow->valid, 0, sizeof(framebuffer_shadow->valid));
                    if (!pc->full_update)
                        pc->full_update = 1;
                }
                __atomic_store_n(&vga_snapshot_dirty, 1, __ATOMIC_RELEASE);
                if (!guest_paused) {
                    guest_clock_acquire();
                    paused_time += bare_time_us() - started;
                    guest_clock_release();
                }
            }
            suspend_status = resumed ? "Host resumed" : "Host suspend cancelled";
            if (menu_power_open)
                menu_power_draw();
        }
        if (testing_pc && !guest_paused) service_disk_test(pc, image_high_mmio, boot);
        poll_ps2(pc);
        if (machine_osd || boot->fdc_floppy)
            bare_fdc_poll();
        bare_xhci_poll();
        if (!guest_powered_off && !audio && late_usb_audio && bare_xhci_audio_class())
            audio = bare_audio_start(pc, boot->firmware == BARE_UEFI, BARE_HDA_AUDIO, hda_analog);
        bare_ehci_poll();
        bare_uhci_poll();
        bare_ohci_poll();
        poll_usb_keyboard(pc);
        BareUsbMouse mouse;
        if (bare_xhci_mouse(&mouse))
            mouse_event(pc, INPUT_XHCI, mouse.x, mouse.y, mouse.wheel, mouse.buttons);
        if (bare_uhci_mouse(&mouse))
            mouse_event(pc, INPUT_UHCI, mouse.x, mouse.y, mouse.wheel, mouse.buttons);
        if (bare_ohci_mouse(&mouse))
            mouse_event(pc, INPUT_OHCI, mouse.x, mouse.y, mouse.wheel, mouse.buttons);
        if (display_ddi)
            bare_display_ddi_s3_poll();
        if (guest_paused) {
            if (shutdown_confirmed)
                shutdown_apply(pc, boot);
            if (menu_power_open && events && !shutdown_prompt)
                menu_power_draw();
            if (osd_take_dirty()) {
                osd_render((uint8_t *)menu_surface, (uint32_t)surface_width * 4,
                           (uint32_t)surface_width, (uint32_t)surface_height);
                if (!bare_virgl_present_osd(menu_surface, surface_width, surface_height))
                    present_surface(menu_framebuffer, menu_surface, 0, 0, surface_width, surface_height);
            }
            audio_now = bare_time_us();
            bare_gpu_driver_load_tick(audio_now);
            cpu_pause();
            continue;
        }
        if (pc->reset_request) {
            physical_shutdown_deadline = 0;
            pc->reset_request = 0;
            if (testing_pc && bare_time_us() < reset_confirm) {
                bare_serial("Fenix86: confirmed diagnostic restart\n");
                out8(0x64, 0xfe);
                for (unsigned i = 0; i < 100000; ++i)
                    cpu_pause();
                out8(0xcf9, 0x06);
                bare_halt();
            }
            if (guest_powered_off) {
                guest_powered_off = false;
                __atomic_store_n(&g_audio_pause, 0, __ATOMIC_RELEASE);
            }
            bare_virgl_resident_release(NULL);
            __atomic_store_n(&vga_snapshot_dirty, 1, __ATOMIC_RELEASE);
            if (g_bare_vga_worker)
                pc_vga_hold(1);
            if (boot_order_overridden)
                cmos_exchange_boot_order(pc->cmos, previous_boot_order);
            boot_order_overridden = next_boot_order != 0;
            if (boot_order_overridden) {
                previous_boot_order = cmos_exchange_boot_order(pc->cmos, next_boot_order);
                next_boot_order = 0;
            }
            load_bios_and_reset(pc);
            if (hardware_cpu && !bare_vmx_reset_pc(pc))
                bare_svm_reset(pc);
            if (g_bare_vga_worker)
                pc_vga_hold(0);
        }
        if (guest_powered_off) {
            audio_now = bare_time_us();
            bare_gpu_driver_load_tick(audio_now);
            cpu_pause();
            continue;
        }
        guest_started = true;
        /* The interpreter runs at most 512 instructions per step. Limit
         * batches against wall time and never accumulate credit in the OSD. */
        if (!hardware_cpu && g_cpu_speed_mhz > 0 && !pc->cpu->halt) {
            uint64_t now = bare_time_us();
            if (now - speed_anchor >= 1000) {
                speed_anchor = now;
                speed_budget = 0;
            }
            if (speed_budget > (now-speed_anchor) * (unsigned)g_cpu_speed_mhz) {
                audio_now = now;
                cpu_pause();
                continue;
            }
            speed_budget += 512;
        } else speed_budget = 0;
        uint64_t debug_tick = bare_debug_measuring ? bare_time_us() : 0;
        pc_step(pc);
        if (bare_debug_measuring) debug_pc_us += bare_time_us() - debug_tick;
        if (testing_pc && !guest_paused && boot->setup_debug) service_debug(pc, image_high_mmio);
        if (pc->shutdown_state == 8) {
            const bool guest_s5 = pc->poweroff_s5 != 0;
            const bool guest_apm = pc->apm_writer != 0 && !guest_s5;
            pc->apm_writer = 0;
            pc->poweroff_s5 = 0;
            pc->shutdown_state = 0;
            ide_sync_idle(1);
            bool physical = physical_shutdown_deadline && bare_time_us() < physical_shutdown_deadline;
            physical_shutdown_deadline = 0;
            if (!physical && machine_osd && bare_restart_get()) {
                pc->reset_request = 1;
                continue;
            }
            guest_powered_off = true;
            __atomic_store_n(&g_audio_pause, 1, __ATOMIC_RELEASE);
            bare_serial("Fenix86: Guest powered off\n");
            menu_open(MENU_RESET);
            if (physical) {
                shutdown_open();
            } else if ((guest_s5 || guest_apm) && !testing_pc && !boot->setup_test) {
                /* PM1 S5 and SeaBIOS APM both finish an OS shutdown. Use the same
                 * disk checks and reversible host shutdown as the dialog.
                 * If firmware returns, keep the error and retry UI alive. */
                bare_serial(guest_s5 ? "Fenix86: guest S5 requested host shutdown\n" :
                                       "Fenix86: guest APM requested host shutdown\n");
                if (guest_paused) {
                    shutdown_from_menu = true;
                    shutdown_prompt = true;
                    shutdown_apply(pc, boot);
                } else {
                    bare_serial("Fenix86: host shutdown requires a usable power menu\n");
                }
            }
            continue;
        }
        if (!reported_ide_dma && g_ide_dma_completed) {
            reported_ide_dma = true;
            bare_serial("Fenix86: guest IDE DMA transfer completed\n");
        }
        if (!reported_voodoo_helper && __atomic_load_n(&voodoo_helper_worked, __ATOMIC_ACQUIRE)) {
            reported_voodoo_helper = true;
            bare_serial("Fenix86: display core rendered Voodoo2 scanlines\n");
        }
        const uint64_t now = bare_time_us();
        bare_gpu_driver_load_tick(now);
        bare_virgl_poll_front(now);
        audio_now = now;
        if (usb_audio_clock_pending && bare_xhci_audio_playing()) {
            usb_audio_clock_pending = false;
            bare_timer_retry_after_s3(boot);
        }
        const BareAudioPollResult handoff = bare_audio_poll(pc, now);
        if (handoff != BARE_AUDIO_NO_HANDOFF) {
            if (handoff == BARE_AUDIO_S3_HANDOFF && !workers)
                bare_timer_retry_after_s3(boot);
            audio = true;
            if (!(workers & BARE_WORKER_AUDIO) && bare_smp_start_late_audio(bare_audio_worker))
                workers |= BARE_WORKER_AUDIO;
        }
        if (display_recovery)
            bare_display_recovery_poll(now);
        /* A slow interpreter can spend its entire IRQ budget in NT boot
         * drawing. Begin pacing when a paged kernel starts above 2 GiB. */
        if (pace_pending && (pc->cpu->cr0 & (UINT32_C(1) << 31)) && pc->cpu->ip >= 0x80000000u) {
            guest_clock_acquire();
            paced_host_origin = bare_time_us() - paused_time;
            paced_guest_eighths = paced_host_origin << 3;
            paced_clock = true;
            guest_clock_release();
            pace_pending = false;
            bare_serial("Fenix86: NT5 paced guest clock enabled\n");
        }
        bool pcm_wall_rate = false;
        if (pace_at_wall_rate && paced_clock && pc->sb16_enabled) {
            const uint32_t progress = sb16_dma_playback_progress(pc->sb16);
            /* Active PCM advances at the output sample clock. Give the guest
             * timers the same rate across DMA refills and short IRQ gaps. */
            if (!audio_output_live)
                pcm_wall_until = 0;
            else if (progress != pcm_progress)
                pcm_wall_until = now + PCM_CLOCK_GRACE_US;
            pcm_progress = progress;
            pcm_wall_rate = now < pcm_wall_until;
        }
        const bool wall_rate = pc->cpu->halt || pcm_wall_rate;
        if (pace_at_wall_rate && paced_clock && wall_rate != paced_wall_rate) {
            /* Sample inside the lock so an AP cannot observe a newer time
             * under the previous rate before this anchor is published. */
            guest_clock_acquire();
            const uint64_t host = bare_time_us() - paused_time;
            const uint64_t delta = host - paced_host_origin;
            paced_guest_eighths += paced_wall_rate ? delta << 3 : delta;
            paced_host_origin = host;
            paced_wall_rate = wall_rate;
            guest_clock_release();
            if (pcm_wall_rate && !reported_pcm_clock) {
                reported_pcm_clock = true;
                bare_serial("Fenix86: NT5 active PCM uses wall clock\n");
            }
            static bool reported_idle_clock;
            if (pc->cpu->halt && !reported_idle_clock) {
                reported_idle_clock = true;
                bare_serial("Fenix86: NT5 idle HALT uses wall clock\n");
            }
        }
        /* Guest time never advances faster than wall time. A pause or
         * paced clock can make this deadline early. Recompute from the
         * actual guest phase, leaving register reads exact in between. */
        if (now >= next_guest_pm_edge)
            next_guest_pm_edge = now + acpi_timer_delay_us();
        if (bare_x86_profile_enabled && now >= next_profile) {
            bare_x86_profile_report(pc->cpu, now);
            next_profile = now + 1000;
        }
        static uint64_t next_vga_snapshot;
        if (now >= next_vga_snapshot && bare_virgl_legacy_requested()) {
            next_vga_snapshot = now + 16667;
            if (__atomic_load_n(&vga_snapshot_dirty, __ATOMIC_ACQUIRE)) {
                if (g_bare_vga_worker)
                    pc_vga_hold(1);
                __atomic_store_n(&vga_snapshot_dirty, 0, __ATOMIC_RELEASE);
                const bool shown = bare_virgl_present_legacy(surface, surface_width, surface_height);
                if (g_bare_vga_worker)
                    pc_vga_hold(0);
                if (!shown)
                    __atomic_store_n(&vga_snapshot_dirty, 1, __ATOMIC_RELEASE);
            }
        }
        if (have_text && now >= next_text) {
            present_text(pc->vga);
            next_text = now + 33333;
        }
    }
}
