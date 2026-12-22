/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "edid.h"
#include "x86.h"
#include <string.h>

enum {
    DPLL_A = 0x6014, FP0_A = 0x6040,
    TIMING_A = 0x60000, SOURCE_A = 0x6001c,
    SCANLINE_A = 0x70000, PIPE_A = 0x70008, PIPE_STRIDE = 0x1000,
    PLANE_A = 0x70180, ADDRESS_A = 0x70184, STRIDE_A = 0x70188,
    POSITION_A = 0x7018c, SIZE_A = 0x70190, PLANE_STRIDE = 0x1000,
    FBC_CONTROL = 0x03208, FBC_STATUS = 0x03210,
    LEGACY_VGA = 0x71400, ADPA = 0x61100, SDVO_B = 0x61140,
    SDVO_C = 0x61160, LVDS = 0x61180, PANEL_STATUS = 0x61200,
    PANEL_FITTER = 0x61230, TV_CONTROL = 0x68000,
    ADPA_PIPE_B = 1u << 30, ADPA_VGA_POLARITY = 1u << 15,
    ADPA_SYNC_OFF = (1u << 11) | (1u << 10), ADPA_POS_SYNC = (1u << 4) | (1u << 3),
    PIPE_SPECIAL = (1u << 30) | (7u << 21),
    PLANE_FORMAT = 15u << 26, PLANE_BGRX = 6u << 26,
    PLANE_PIPE_MASK = 3u << 24, PLANE_PIPE_B = 1u << 24,
    PLANE_SPECIAL = (1u << 22) | (1u << 20) | (1u << 15),
    FBC_BUSY = (1u << 31) | (1u << 30),
    PANEL_TRANSITION = 3u << 28,
    PLL_MODE = 3u << 26, PLL_DAC = 1u << 26, PLL_DUAL = 1u << 30,
    PLL_SYNCLOCK = 1u << 29, PLL_VGA_DISABLE = 1u << 28,
    PLL_POST_DIV2 = 3u << 24, PLL_REF = 3u << 13, PLL_RATE1 = 1u << 8,

};
enum { H_TOTAL, H_BLANK, H_SYNC, V_TOTAL, V_BLANK, V_SYNC };
#define ENABLED (1u << 31)
#define VGA_WIDTH 800
#define VGA_HEIGHT 600

typedef struct {
    unsigned timing, source, pipe, scanline, dpll, fp0;
    unsigned plane, address, stride, position, size, other_plane, other_pipe;
    uint32_t dac_select, plane_select;
} VgaRoute;

typedef struct {
    uint32_t timing[6], source, pipe, plane, size, position, address, stride, dac, dpll, fp0;
} VgaMode;

static uint32_t vga_read(volatile uint32_t *mmio, unsigned reg)
{
    return mmio[reg / sizeof(*mmio)];
}

static void vga_write(volatile uint32_t *mmio, unsigned reg, uint32_t value)
{
    mmio[reg / sizeof(*mmio)] = value;
    (void)mmio[reg / sizeof(*mmio)];
}

static VgaRoute select_route(volatile uint32_t *mmio)
{
    const bool pipe_b = (vga_read(mmio, ADPA) & ADPA_PIPE_B) != 0;
    const bool plane_b = !(vga_read(mmio, PLANE_A) & ENABLED);
    const unsigned pipe = pipe_b ? PIPE_STRIDE : 0;
    const unsigned plane = plane_b ? PLANE_STRIDE : 0;
    return (VgaRoute){
        .timing = TIMING_A + pipe, .source = SOURCE_A + pipe,
        .pipe = PIPE_A + pipe, .scanline = SCANLINE_A + pipe,
        .dpll = DPLL_A + (pipe_b ? 4 : 0), .fp0 = FP0_A + (pipe_b ? 8 : 0),
        .plane = PLANE_A + plane, .address = ADDRESS_A + plane, .stride = STRIDE_A + plane,
        .position = POSITION_A + plane, .size = SIZE_A + plane,
        .other_plane = PLANE_A + (plane_b ? 0 : PLANE_STRIDE),
        .other_pipe = PIPE_A + (pipe_b ? 0 : PIPE_STRIDE),
        .dac_select = pipe_b ? ADPA_PIPE_B : 0, .plane_select = pipe_b ? PLANE_PIPE_B : 0,
    };
}

static VgaMode snapshot(volatile uint32_t *mmio, const VgaRoute *route)
{
    VgaMode mode;
    for (unsigned i = 0; i < 6; ++i)
        mode.timing[i] = vga_read(mmio, route->timing + i * 4);
    mode.source = vga_read(mmio, route->source);
    mode.pipe = vga_read(mmio, route->pipe);
    mode.plane = vga_read(mmio, route->plane);
    mode.size = vga_read(mmio, route->size);
    mode.position = vga_read(mmio, route->position);
    mode.address = vga_read(mmio, route->address);
    mode.stride = vga_read(mmio, route->stride);
    mode.dac = vga_read(mmio, ADPA);
    mode.dpll = vga_read(mmio, route->dpll);
    mode.fp0 = vga_read(mmio, route->fp0);
    return mode;
}

static uint32_t pair(unsigned first, unsigned last)
{
    return ((last - 1) << 16) | (first - 1);
}

static bool timing_valid(const uint32_t *timing, unsigned active)
{
    const unsigned total = (timing[0] >> 16) + 1;
    const unsigned blank_start = (timing[1] & 0xffff) + 1, blank_end = (timing[1] >> 16) + 1;
    const unsigned sync_start = (timing[2] & 0xffff) + 1, sync_end = (timing[2] >> 16) + 1;
    return (timing[0] & 0xffff) + 1 == active && total <= 4096 &&
           active <= blank_start && blank_end <= total &&
           blank_start <= sync_start && sync_start < sync_end && sync_end <= blank_end;
}

static bool exclusive_outputs(volatile uint32_t *mmio, const VgaRoute *route)
{
    const uint32_t inactive =
        vga_read(mmio, LVDS) | vga_read(mmio, SDVO_B) | vga_read(mmio, SDVO_C) |
        vga_read(mmio, TV_CONTROL) | vga_read(mmio, route->other_pipe) |
        vga_read(mmio, route->other_plane) | vga_read(mmio, PANEL_FITTER) |
        vga_read(mmio, FBC_CONTROL);
    const uint32_t panel = vga_read(mmio, PANEL_STATUS);
    const uint32_t vga = vga_read(mmio, LEGACY_VGA);
    return !(inactive & ENABLED) && !(panel & (ENABLED | PANEL_TRANSITION)) &&
           !(vga_read(mmio, FBC_STATUS) & FBC_BUSY) &&
           vga != UINT32_MAX && (vga & ENABLED);
}

static bool exclusive_route(volatile uint32_t *mmio, const VgaRoute *route)
{
    return exclusive_outputs(mmio, route) &&
           (vga_read(mmio, ADPA) & ADPA_PIPE_B) == route->dac_select;
}

static bool owns_scanout(volatile uint32_t *mmio, const VgaRoute *route, const VgaMode *mode,
                         const BareFramebuffer *fb, unsigned offset)
{
    const unsigned p1 = (mode->dpll >> 16) & 0xff;
    const unsigned n = (mode->fp0 >> 16) & 0x3f;
    const unsigned m1 = (mode->fp0 >> 8) & 0x3f, m2 = mode->fp0 & 0x3f;
    if (!exclusive_route(mmio, route) ||
        (mode->dac & (ENABLED | ADPA_PIPE_B | ADPA_SYNC_OFF)) != (ENABLED | route->dac_select) ||
        (mode->pipe & (ENABLED | PIPE_SPECIAL)) != ENABLED ||
        (mode->plane & (ENABLED | PLANE_FORMAT | PLANE_PIPE_MASK | PLANE_SPECIAL)) !=
        (ENABLED | PLANE_BGRX | route->plane_select) ||
        (mode->dpll & (ENABLED | PLL_REF | PLL_MODE | PLL_DUAL | PLL_SYNCLOCK | PLL_RATE1 |
                       PLL_POST_DIV2 | PLL_VGA_DISABLE)) != (ENABLED | PLL_DAC | PLL_VGA_DISABLE) ||
        !p1 || (p1 & (p1 - 1)) || n < 1 || n > 6 || m1 < 8 || m1 > 18 || m2 < 3 || m2 > 7)
        return false;

    return mode->address == offset && !(offset & 4095) &&
           mode->stride == fb->stride_bytes && !(mode->stride & 63) &&
           mode->source == pair(fb->height, fb->width) &&
           mode->size == pair(fb->width, fb->height) && mode->position == 0 &&
           timing_valid(mode->timing + H_TOTAL, fb->width) &&
           timing_valid(mode->timing + V_TOTAL, fb->height);
}

static bool wait_frame(volatile uint32_t *mmio, const VgaRoute *route, unsigned total, unsigned active)
{
    const uint64_t start = bare_time_us();
    unsigned previous = vga_read(mmio, route->scanline) & 0xfffff;
    for (unsigned i = 0; i < 200000 && bare_time_us() - start < 60000; ++i) {
        const unsigned line = vga_read(mmio, route->scanline) & 0xfffff;
        if (previous >= active && previous < total && line < active)
            return true;
        previous = line;
        cpu_pause();
    }
    return false;
}

static bool delay(unsigned microseconds)
{
    const uint64_t start = bare_time_us();
    for (unsigned i = 0; i < 100000; ++i) {
        if (bare_time_us() - start >= microseconds)
            return true;
        cpu_pause();
    }
    return false;
}

static bool quiesce(volatile uint32_t *mmio, const VgaRoute *route, const VgaMode *current)
{
    if (!exclusive_route(mmio, route) || current->plane == UINT32_MAX || current->address == UINT32_MAX ||
        current->dac == UINT32_MAX || current->pipe == UINT32_MAX || current->dpll == UINT32_MAX)
        return false;
    vga_write(mmio, route->plane, current->plane & ~ENABLED);
    vga_write(mmio, route->address, current->address);
    if (vga_read(mmio, route->plane) & ENABLED)
        return false;
    /* Let a running pipe latch the plane disable, including during recovery. */
    if (current->pipe & ENABLED)
        (void)wait_frame(mmio, route, (current->timing[V_TOTAL] >> 16) + 1,
                        (current->timing[V_TOTAL] & 0xffff) + 1);

    vga_write(mmio, ADPA, current->dac & ~ENABLED);
    vga_write(mmio, route->pipe, current->pipe & ~ENABLED);
    if ((vga_read(mmio, ADPA) | vga_read(mmio, route->pipe)) & ENABLED)
        return false;

    for (unsigned attempt = 0; attempt < 120; ++attempt) {
        const uint32_t line = vga_read(mmio, route->scanline);
        if (!delay(500))
            break;
        if (line != UINT32_MAX && line == vga_read(mmio, route->scanline)) {
            vga_write(mmio, route->dpll, current->dpll & ~ENABLED);
            return !(vga_read(mmio, route->dpll) & ENABLED);
        }
    }
    return false;
}

static bool apply_mode(volatile uint32_t *mmio, const VgaRoute *route, const VgaMode *mode)
{
    if (!exclusive_route(mmio, route))
        return false;
    for (unsigned i = 0; i < 6; ++i)
        vga_write(mmio, route->timing + i * 4, mode->timing[i]);
    vga_write(mmio, route->source, mode->source);
    vga_write(mmio, route->size, mode->size);

    vga_write(mmio, route->fp0, mode->fp0);
    /* Gen3 latches the new divisors as it leaves the VGA clock mode. */
    vga_write(mmio, route->dpll, mode->dpll & ~PLL_VGA_DISABLE);
    for (unsigned i = 0; i < 4; ++i) {
        vga_write(mmio, route->dpll, mode->dpll);
        if (!delay(150))
            return false;
    }

    /* Verify the timing and clock registers while the DAC is still muted. */
    for (unsigned i = 0; i < 6; ++i)
        if (vga_read(mmio, route->timing + i * 4) != mode->timing[i])
            return false;
    if (vga_read(mmio, route->dpll) != mode->dpll || vga_read(mmio, route->fp0) != mode->fp0 ||
        vga_read(mmio, route->source) != mode->source)
        return false;
    vga_write(mmio, route->pipe, mode->pipe);
    vga_write(mmio, route->position, mode->position);
    vga_write(mmio, route->stride, mode->stride);
    vga_write(mmio, route->plane, mode->plane);
    vga_write(mmio, route->address, mode->address);
    if (!wait_frame(mmio, route, (mode->timing[V_TOTAL] >> 16) + 1,
                    (mode->timing[V_TOTAL] & 0xffff) + 1))
        return false;

    VgaMode observed = snapshot(mmio, route);
    if (!exclusive_route(mmio, route) || (observed.dac & ENABLED))
        return false;
    observed.dac = mode->dac;
    if (memcmp(mode, &observed, sizeof(observed)))
        return false;

    vga_write(mmio, ADPA, mode->dac);
    return vga_read(mmio, ADPA) == mode->dac;
}

/* Only the BSP captures and restores the DAC route during the S3 transaction. */
static struct {
    VgaRoute route;
    VgaMode mode;
    bool valid;
} saved_vga;

static bool same_live_mode(volatile uint32_t *mmio, const VgaRoute *route, const VgaMode *mode)
{
    const unsigned active = (mode->timing[V_TOTAL] & 0xffff) + 1;
    const unsigned total = (mode->timing[V_TOTAL] >> 16) + 1;
    if (!wait_frame(mmio, route, total, active) || !exclusive_route(mmio, route))
        return false;
    const VgaMode observed = snapshot(mmio, route);
    return !memcmp(mode, &observed, sizeof(observed));
}

bool bare_display_i945_vga_s3_capture(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    saved_vga.valid = false;
    if (boot->display_kind != BARE_DISPLAY_I945 || !bare_framebuffer_valid(framebuffer) ||
        framebuffer->span.base != boot->framebuffer.span.base ||
        framebuffer->stride_bytes != boot->framebuffer.stride_bytes ||
        framebuffer->width > 4096 || framebuffer->height > 4096 ||
        !bare_display_i945_gtt_capture(boot, framebuffer))
        return false;

    volatile uint32_t *mmio = (void *)(uintptr_t)boot->display_mmio;
    const VgaRoute route = select_route(mmio);
    const VgaMode mode = snapshot(mmio, &route);
    if (!owns_scanout(mmio, &route, &mode, framebuffer, boot->display_fb_offset) ||
        !same_live_mode(mmio, &route, &mode) || !bare_display_i945_gtt_retained(boot))
        return false;

    saved_vga.route = route;
    saved_vga.mode = mode;
    saved_vga.valid = true;
    return true;
}

static bool stopped_mode(volatile uint32_t *mmio, const VgaRoute *route)
{
    return exclusive_outputs(mmio, route) &&
           !((vga_read(mmio, ADPA) | vga_read(mmio, route->pipe) |
              vga_read(mmio, route->plane) | vga_read(mmio, route->dpll)) & ENABLED);
}

bool bare_display_i945_vga_s3_resume(const BareBoot *boot)
{
    if (!saved_vga.valid)
        return false;
    saved_vga.valid = false;
    if (!bare_display_i945_gtt_retained(boot)) {
        bare_serial("Fenix86: S3 Intel 945 framebuffer mapping unavailable\n");
        return false;
    }

    volatile uint32_t *mmio = (void *)(uintptr_t)boot->display_mmio;
    const VgaRoute *route = &saved_vga.route;
    const VgaMode *mode = &saved_vga.mode;
    const VgaMode current = snapshot(mmio, route);
    if (!memcmp(&current, mode, sizeof(current)) && same_live_mode(mmio, route, mode) &&
        bare_display_i945_gtt_retained(boot)) {
        bare_serial("Fenix86: S3 Intel 945 VGA mode retained\n");
        return true;
    }

    /* A different live route belongs to firmware. Only program a stopped route. */
    const uint32_t line = vga_read(mmio, route->scanline);
    if (!stopped_mode(mmio, route) || line == UINT32_MAX || !delay(500) ||
        line != vga_read(mmio, route->scanline) || !stopped_mode(mmio, route) ||
        !bare_display_i945_gtt_retained(boot)) {
        bare_serial("Fenix86: S3 Intel 945 VGA state changed\n");
        return false;
    }

    vga_write(mmio, ADPA, mode->dac & ~ENABLED);
    if (vga_read(mmio, ADPA) == (mode->dac & ~ENABLED) &&
        apply_mode(mmio, route, mode) && same_live_mode(mmio, route, mode) &&
        bare_display_i945_gtt_retained(boot)) {
        bare_serial("Fenix86: S3 Intel 945 VGA mode restored\n");
        return true;
    }
    if (bare_display_i945_gtt_retained(boot)) {
        const VgaMode partial = snapshot(mmio, route);
        (void)quiesce(mmio, route, &partial);
    }
    bare_serial("Fenix86: S3 Intel 945 VGA restore unverified\n");
    return false;
}

BareDisplayResult bare_display_i945_vga_mode(BareFramebuffer *framebuffer, uintptr_t registers,
                                             unsigned offset, const uint8_t *edid, unsigned edid_bytes)
{
    /* Established Timing I bit 0 is standard 800x600 at 60 Hz. */
    if (!edid_valid_bytes(edid, edid_bytes) || edid[18] != 1 || (edid[20] & 0x80) ||
        !(edid[35] & 1))
        return BARE_DISPLAY_UNCHANGED;
    if (!bare_framebuffer_valid(framebuffer) || framebuffer->format != BARE_PIXELS_BGRX ||
        framebuffer->width < VGA_WIDTH || framebuffer->height < VGA_HEIGHT ||
        framebuffer->width > 4096 || framebuffer->height > 4096)
        return BARE_DISPLAY_UNCHANGED;

    volatile uint32_t *mmio = (void *)registers;
    const VgaRoute selected = select_route(mmio);
    const VgaRoute *route = &selected;
    const VgaMode original = snapshot(mmio, route);
    if (!owns_scanout(mmio, route, &original, framebuffer, offset)) {
        bare_serial("Fenix86: Intel 945 VGA scanout ownership unverified\n");
        return BARE_DISPLAY_UNCHANGED;
    }

    VgaMode target = original;
    target.timing[H_TOTAL] = pair(800, 1056);
    target.timing[H_BLANK] = pair(800, 1056);
    target.timing[H_SYNC] = pair(840, 968);
    target.timing[V_TOTAL] = pair(600, 628);
    target.timing[V_BLANK] = pair(600, 628);
    target.timing[V_SYNC] = pair(601, 605);
    target.source = pair(VGA_HEIGHT, VGA_WIDTH);
    target.size = pair(VGA_WIDTH, VGA_HEIGHT);
    target.dac = (target.dac & ~ADPA_VGA_POLARITY) | ADPA_POS_SYNC;
    /* 96 MHz * (5*14 + 5) / (3*6*10) = 40 MHz. */
    target.dpll = ENABLED | PLL_VGA_DISABLE | PLL_DAC | (1u << 21);
    target.fp0 = (1u << 16) | (12u << 8) | 3u;
    if (!memcmp(&original, &target, sizeof(target)))
        return BARE_DISPLAY_UNCHANGED;

    if (!wait_frame(mmio, route, (original.timing[V_TOTAL] >> 16) + 1, framebuffer->height))
        return BARE_DISPLAY_UNCHANGED;
    const VgaMode checked = snapshot(mmio, route);
    if (memcmp(&original, &checked, sizeof(original)) ||
        !owns_scanout(mmio, route, &checked, framebuffer, offset))
        return BARE_DISPLAY_UNCHANGED;

    if (quiesce(mmio, route, &original) && apply_mode(mmio, route, &target)) {
        framebuffer->width = VGA_WIDTH;
        framebuffer->height = VGA_HEIGHT;
        bare_serial(route->dac_select ? "Fenix86: Intel 945 native VGA programmed at 40 MHz on pipe B\n" :
                                        "Fenix86: Intel 945 native VGA programmed at 40 MHz on pipe A\n");
        return BARE_DISPLAY_CHANGED;
    }

    const VgaMode partial = snapshot(mmio, route);
    if (quiesce(mmio, route, &partial) && apply_mode(mmio, route, &original)) {
        bare_serial("Fenix86: Intel 945 VGA restored firmware mode\n");
        return BARE_DISPLAY_UNCHANGED;
    }
    bare_serial("Fenix86: Intel 945 VGA could not verify restored mode\n");
    return BARE_DISPLAY_LOST;
}
