/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "x86.h"
#include <string.h>

enum {
    FBC_CONTROL = 0x03208, FBC_STATUS = 0x03210,
    DPLL_B = 0x6018, FP0_B = 0x6048, FP1_B = 0x604c,
    HTOTAL_B = 0x61000, VTOTAL_B = 0x6100c, SOURCE_B = 0x6101c,
    ADPA = 0x61100, SDVO_B = 0x61140, SDVO_C = 0x61160, LVDS = 0x61180,
    PANEL_STATUS = 0x61200, PANEL_POWER = 0x61204, FITTER = 0x61230, TV_CONTROL = 0x68000,
    PIPE_A = 0x70008, PLANE_A = 0x70180, SCANLINE_B = 0x71000, PIPE_B = 0x71008,
    PLANE_B = 0x71180, ADDRESS_B = 0x71184, STRIDE_B = 0x71188,
    POSITION_B = 0x7118c, SIZE_B = 0x71190, LEGACY_VGA = 0x71400,
    PORT_PIPE_B = 1u << 30, LVDS_CLOCKS_A = 3u << 8, PANEL_TRANSITION = 3u << 28,
    PLANE_FORMAT = 15u << 26, PLANE_BGRX = 6u << 26,
    PLANE_PIPE_MASK = 3u << 24, PLANE_PIPE_B = 1u << 24,
    PLANE_SPECIAL = (1u << 22) | (1u << 20) | (1u << 15),
    FBC_BUSY = (1u << 31) | (1u << 30),
    PIPE_INTERLACE = 7u << 21,
    WINDOW_WIDTH = 800, WINDOW_HEIGHT = 600,
};
#define ENABLED (1u << 31)

typedef struct {
    uint32_t timings[6], port, power, power_control, dpll, fp0, fp1, source, pipe, fitter;
    uint32_t plane, address, stride, other, legacy_vga, fbc_control, fbc_busy;
} PanelScanout;

typedef struct {
    uint32_t position, size;
} PanelWindow;

static uint32_t panel_read(volatile uint32_t *mmio, unsigned reg)
{
    return mmio[reg / sizeof(*mmio)];
}

static void panel_write(volatile uint32_t *mmio, unsigned reg, uint32_t value)
{
    mmio[reg / sizeof(*mmio)] = value;
    (void)mmio[reg / sizeof(*mmio)];
}

static PanelScanout scanout(volatile uint32_t *mmio)
{
    PanelScanout state;
    for (unsigned i = 0; i < 6; ++i)
        state.timings[i] = panel_read(mmio, HTOTAL_B + i * 4);
    state.port = panel_read(mmio, LVDS);
    state.power = panel_read(mmio, PANEL_STATUS);
    state.power_control = panel_read(mmio, PANEL_POWER);
    state.dpll = panel_read(mmio, DPLL_B);
    state.fp0 = panel_read(mmio, FP0_B);
    state.fp1 = panel_read(mmio, FP1_B);
    state.source = panel_read(mmio, SOURCE_B);
    state.pipe = panel_read(mmio, PIPE_B);
    state.fitter = panel_read(mmio, FITTER);
    state.plane = panel_read(mmio, PLANE_B);
    state.address = panel_read(mmio, ADDRESS_B);
    state.stride = panel_read(mmio, STRIDE_B);
    state.legacy_vga = panel_read(mmio, LEGACY_VGA);
    state.fbc_control = panel_read(mmio, FBC_CONTROL);
    state.fbc_busy = panel_read(mmio, FBC_STATUS) & FBC_BUSY;
    state.other = panel_read(mmio, ADPA) | panel_read(mmio, SDVO_B) | panel_read(mmio, SDVO_C) |
                  panel_read(mmio, TV_CONTROL) | panel_read(mmio, PIPE_A) | panel_read(mmio, PLANE_A);
    return state;
}

static PanelWindow window(volatile uint32_t *mmio)
{
    return (PanelWindow){panel_read(mmio, POSITION_B), panel_read(mmio, SIZE_B)};
}

static bool wait_blank(volatile uint32_t *mmio, unsigned active, unsigned total)
{
    const uint64_t start = bare_time_us();
    unsigned previous = panel_read(mmio, SCANLINE_B) & 0xfffff;
    for (unsigned i = 0; i < 200000 && bare_time_us() - start < 60000; ++i) {
        const unsigned line = panel_read(mmio, SCANLINE_B) & 0xfffff;
        if (previous < active && line >= active && line < total)
            return true;
        previous = line;
        cpu_pause();
    }
    return false;
}

static bool owns_scanout(const PanelScanout *s, const BareFramebuffer *fb, unsigned offset)
{
    if ((s->port & (ENABLED | PORT_PIPE_B | LVDS_CLOCKS_A)) != (ENABLED | PORT_PIPE_B | LVDS_CLOCKS_A) ||
        (s->power & (ENABLED | PANEL_TRANSITION)) != ENABLED ||
        s->power_control == UINT32_MAX || !(s->power_control & 1) ||
        (s->pipe & (ENABLED | PIPE_INTERLACE)) != ENABLED || !(s->dpll & ENABLED) ||
        ((s->other | s->fitter | s->fbc_control) & ENABLED) || s->fbc_busy ||
        s->legacy_vga == UINT32_MAX || !(s->legacy_vga & ENABLED) ||
        (s->plane & (ENABLED | PLANE_FORMAT | PLANE_PIPE_MASK | PLANE_SPECIAL)) !=
        (ENABLED | PLANE_BGRX | PLANE_PIPE_B))
        return false;

    const unsigned width = (s->timings[0] & 0xffff) + 1, height = (s->timings[3] & 0xffff) + 1;
    const unsigned htotal = (s->timings[0] >> 16) + 1, vtotal = (s->timings[3] >> 16) + 1;
    return s->address == offset && !(offset & 4095) && s->stride == fb->stride_bytes &&
           !(s->stride & 63) && width == fb->width && height == fb->height &&
           s->source == ((width - 1) << 16 | (height - 1)) &&
           htotal > width && vtotal > height && htotal <= 4096 && vtotal <= 4096;
}

static bool matches(volatile uint32_t *mmio, const PanelScanout *expected)
{
    const PanelScanout current = scanout(mmio);
    return !memcmp(&current, expected, sizeof(current));
}

static bool same_window(PanelWindow a, PanelWindow b)
{
    return a.position == b.position && a.size == b.size;
}

static PanelWindow full_window(const BareFramebuffer *fb)
{
    return (PanelWindow){.size = ((fb->height - 1) << 16) | (fb->width - 1)};
}

static PanelWindow centered_window(const BareFramebuffer *fb)
{
    const unsigned x = (fb->width - WINDOW_WIDTH) / 2;
    const unsigned y = (fb->height - WINDOW_HEIGHT) / 2;
    return (PanelWindow){.position = (y << 16) | x,
                         .size = ((WINDOW_HEIGHT - 1) << 16) | (WINDOW_WIDTH - 1)};
}

static void arm_window(volatile uint32_t *mmio, PanelWindow target, uint32_t address)
{
    panel_write(mmio, POSITION_B, target.position);
    panel_write(mmio, SIZE_B, target.size);
    /* On Gen3, the plane address write arms the buffered plane registers. */
    panel_write(mmio, ADDRESS_B, address);
}

BareDisplayResult bare_display_i945_lvds_window(BareFramebuffer *framebuffer, uintptr_t registers,
                                                unsigned offset)
{
    if (!bare_framebuffer_valid(framebuffer) || framebuffer->format != BARE_PIXELS_BGRX ||
        framebuffer->width < WINDOW_WIDTH || framebuffer->height < WINDOW_HEIGHT ||
        (framebuffer->width == WINDOW_WIDTH && framebuffer->height == WINDOW_HEIGHT))
        return BARE_DISPLAY_UNCHANGED;

    volatile uint32_t *mmio = (void *)registers;
    const PanelScanout original = scanout(mmio);
    const PanelWindow previous = window(mmio);
    if (!owns_scanout(&original, framebuffer, offset) ||
        !same_window(previous, full_window(framebuffer))) {
        bare_serial("Fenix86: Intel 945 LVDS plane ownership unverified\n");
        return BARE_DISPLAY_UNCHANGED;
    }

    const unsigned active = framebuffer->height, total = (original.timings[3] >> 16) + 1;
    if (!wait_blank(mmio, active, total) || !matches(mmio, &original) ||
        !same_window(window(mmio), previous))
        return BARE_DISPLAY_UNCHANGED;

    const PanelWindow target = centered_window(framebuffer);
    arm_window(mmio, target, original.address);
    if (wait_blank(mmio, active, total) && matches(mmio, &original) &&
        same_window(window(mmio), target)) {
        framebuffer->width = WINDOW_WIDTH;
        framebuffer->height = WINDOW_HEIGHT;
        bare_serial("Fenix86: Intel 945 LVDS plane centered with panel timing preserved\n");
        return BARE_DISPLAY_CHANGED;
    }

    if (matches(mmio, &original) && wait_blank(mmio, active, total) && matches(mmio, &original)) {
        arm_window(mmio, previous, original.address);
        if (wait_blank(mmio, active, total) && matches(mmio, &original) &&
            same_window(window(mmio), previous)) {
            bare_serial("Fenix86: Intel 945 LVDS restored firmware plane\n");
            return BARE_DISPLAY_UNCHANGED;
        }
    }

    bare_serial("Fenix86: Intel 945 LVDS could not verify restored plane\n");
    return BARE_DISPLAY_LOST;
}

#ifdef FENIX86_LAPTOP_ACPI
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "laptop/laptop_lid_i945.h"

enum {
    PANEL_ON_DELAYS = 0x61208, PANEL_OFF_DELAYS = 0x6120c, PANEL_DIVISOR = 0x61210,
    PANEL_READY = 1u << 30, PANEL_CYCLE_DELAY = 1u << 27, PANEL_TARGET_ON = 1u,
    DPLL_VGA_DISABLE = 1u << 28, DPLL_MODE = 3u << 26, DPLL_LVDS = 2u << 26,
    PLANE_GAMMA = 1u << 30, CURSOR_A = 0x70080, CURSOR_B = 0x700c0, CURSOR_MODE = 0x27,
    I945_BACKLIGHT_PWM = 0x61254,
    I945_PWM_DUTY = 0xffff,
    I945_PWM_LEGACY = 1u << 16,
    I945_PWM_PERIOD_SHIFT = 17,
};

static bool active_window(const BareFramebuffer *fb, const BareFramebuffer *active, PanelWindow *expected)
{
    if (!bare_framebuffer_valid(fb) || fb->format != BARE_PIXELS_BGRX ||
        !bare_framebuffer_valid(active) || active->format != fb->format ||
        active->span.base != fb->span.base || active->stride_bytes != fb->stride_bytes)
        return false;
    if (active->width == fb->width && active->height == fb->height)
        *expected = full_window(fb);
    else if (active->width == WINDOW_WIDTH && active->height == WINDOW_HEIGHT &&
             fb->width >= WINDOW_WIDTH && fb->height >= WINDOW_HEIGHT)
        *expected = centered_window(fb);
    else
        return false;
    return true;
}

/* The sequencer and display FIFO settings belong to firmware. */
static const unsigned panel_configuration[] = {
    PANEL_ON_DELAYS, PANEL_OFF_DELAYS, PANEL_DIVISOR, 0x70030, 0x20d8, 0x20dc, 0x20e0,
};

/* Accessed on the bootstrap CPU before S3 and after firmware _WAK. */
static struct {
    PanelScanout route;
    PanelWindow active, firmware;
    uint32_t configuration[sizeof(panel_configuration) / sizeof(*panel_configuration)];
    uint32_t pwm;
    bool valid;
} saved_panel;

bool bare_display_i945_lvds_s3_capture(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    saved_panel.valid = false;
    PanelWindow expected;
    if (boot->display_kind != BARE_DISPLAY_I945 || !boot->display_mmio ||
        !active_window(&boot->framebuffer, framebuffer, &expected) ||
        !bare_display_i945_gtt_capture(boot, &boot->framebuffer))
        return false;

    volatile uint32_t *mmio = (void *)(uintptr_t)boot->display_mmio;
    const PanelScanout route = scanout(mmio);
    if (!owns_scanout(&route, &boot->framebuffer, boot->display_fb_offset) ||
        !wait_blank(mmio, boot->framebuffer.height, (route.timings[3] >> 16) + 1) ||
        !same_window(window(mmio), expected) || !matches(mmio, &route) ||
        !bare_display_i945_gtt_retained(boot))
        return false;

    saved_panel.route = route;
    saved_panel.active = expected;
    saved_panel.firmware = full_window(&boot->framebuffer);
    for (unsigned i = 0; i < sizeof(panel_configuration) / sizeof(*panel_configuration); ++i)
        saved_panel.configuration[i] = panel_read(mmio, panel_configuration[i]);
    saved_panel.pwm = panel_read(mmio, I945_BACKLIGHT_PWM);
    saved_panel.valid = true;
    return true;
}

static bool panel_configuration_retained(volatile uint32_t *mmio)
{
    const uint32_t on_delays = saved_panel.configuration[0];
    const uint32_t divisor = saved_panel.configuration[2];
    if ((on_delays >> 30) || !(on_delays & 0x1fff0000) || !(divisor >> 8))
        return false;
    for (unsigned i = 0; i < sizeof(panel_configuration) / sizeof(*panel_configuration); ++i)
        if (saved_panel.configuration[i] == UINT32_MAX ||
            panel_read(mmio, panel_configuration[i]) != saved_panel.configuration[i])
            return false;
    return true;
}

static bool wait_panel(volatile uint32_t *mmio, uint32_t mask, uint32_t wanted)
{
    const uint64_t start = bare_time_us();
    for (unsigned i = 0; i < 2000000 && bare_time_us() - start < 1000000; ++i) {
        const uint32_t status = panel_read(mmio, PANEL_STATUS);
        if (status == UINT32_MAX)
            break;
        if ((status & mask) == wanted)
            return true;
        cpu_pause();
    }
    return false;
}

static bool panel_delay(unsigned usec)
{
    const uint64_t start = bare_time_us();
    for (unsigned i = 0; i < 100000; ++i) {
        if (bare_time_us() - start >= usec)
            return true;
        cpu_pause();
    }
    return false;
}

static bool valid_timings(const uint32_t *timings)
{
    const unsigned active = (timings[0] & 0xffff) + 1, total = (timings[0] >> 16) + 1;
    const unsigned blank_start = (timings[1] & 0xffff) + 1, blank_end = (timings[1] >> 16) + 1;
    const unsigned sync_start = (timings[2] & 0xffff) + 1, sync_end = (timings[2] >> 16) + 1;
    return active <= blank_start && blank_start <= sync_start && sync_start < sync_end &&
           sync_end <= blank_end && blank_end <= total;
}

static bool stopped_panel(volatile uint32_t *mmio, const PanelScanout *current, const PanelScanout *route)
{
    return !((current->port | current->pipe | current->plane | current->dpll |
              current->other | current->fitter | current->fbc_control) & ENABLED) &&
           current->other == route->other && current->legacy_vga == route->legacy_vga &&
           !current->fbc_busy && !((panel_read(mmio, CURSOR_A) | panel_read(mmio, CURSOR_B)) & CURSOR_MODE) &&
           !(route->plane & PLANE_GAMMA) &&
           (route->dpll & (DPLL_MODE | DPLL_VGA_DISABLE)) == (DPLL_LVDS | DPLL_VGA_DISABLE) &&
           valid_timings(route->timings) && valid_timings(route->timings + 3);
}

static bool restart_panel_pipe(volatile uint32_t *mmio, const PanelScanout *route)
{
    const unsigned active = (route->timings[3] & 0xffff) + 1;
    const unsigned total = (route->timings[3] >> 16) + 1;
    for (unsigned i = 0; i < 6; ++i)
        panel_write(mmio, HTOTAL_B + i * 4, route->timings[i]);
    panel_write(mmio, SOURCE_B, route->source);
    /* Gen3 selects the LVDS lanes before starting the PLL. Panel power is still off. */
    panel_write(mmio, LVDS, route->port);
    if (panel_read(mmio, LVDS) != route->port)
        return false;
    panel_write(mmio, FP0_B, route->fp0);
    panel_write(mmio, FP1_B, route->fp1);
    panel_write(mmio, DPLL_B, route->dpll & ~(uint32_t)DPLL_VGA_DISABLE);
    for (unsigned i = 0; i < 4; ++i) {
        panel_write(mmio, DPLL_B, route->dpll);
        if (!panel_delay(150))
            return false;
    }
    if (panel_read(mmio, DPLL_B) != route->dpll || panel_read(mmio, FP0_B) != route->fp0 ||
        panel_read(mmio, FP1_B) != route->fp1)
        return false;
    panel_write(mmio, FITTER, route->fitter);
    panel_write(mmio, PIPE_B, route->pipe);
    if (!wait_blank(mmio, active, total))
        return false;
    panel_write(mmio, STRIDE_B, route->stride);
    panel_write(mmio, PLANE_B, route->plane);
    return true;
}

static bool recover_panel(volatile uint32_t *mmio, const BareBoot *boot)
{
    const PanelScanout *route = &saved_panel.route;
    const unsigned active = (route->timings[3] & 0xffff) + 1;
    const unsigned total = (route->timings[3] >> 16) + 1;
    const uint32_t control_off = route->power_control & ~(uint32_t)PANEL_TARGET_ON;
    const uint32_t transition = ENABLED | PANEL_TRANSITION | PANEL_CYCLE_DELAY;
    const uint32_t pwm = saved_panel.pwm;
    const unsigned period = 2 * (pwm >> I945_PWM_PERIOD_SHIFT);
    PanelScanout current = scanout(mmio);
    if ((current.power & (ENABLED | PANEL_TRANSITION)) || current.power_control != control_off ||
        pwm == UINT32_MAX || (pwm & I945_PWM_LEGACY) || !period || (pwm & I945_PWM_DUTY) > period ||
        !panel_configuration_retained(mmio) || !wait_panel(mmio, transition, 0))
        return false;

    current = scanout(mmio);
    if (current.power_control != control_off || (current.power & transition))
        return false;
    const PanelScanout off = current;
    current.power = route->power;
    current.power_control = route->power_control;
    const bool restart = memcmp(&current, route, sizeof(current)) != 0;
    if (restart) {
        const uint32_t line = panel_read(mmio, SCANLINE_B);
        if (line == UINT32_MAX || !panel_delay(500) || line != panel_read(mmio, SCANLINE_B) ||
            !stopped_panel(mmio, &off, route))
            return false;
    } else {
        if (!wait_blank(mmio, active, total))
            return false;
        const PanelWindow observed = window(mmio);
        if (!same_window(observed, saved_panel.active) && !same_window(observed, saved_panel.firmware))
            return false;
    }
    if (!matches(mmio, &off) || !panel_configuration_retained(mmio) ||
        !bare_display_i945_gtt_retained(boot))
        return false;

    const uint32_t dark_pwm = pwm & ~(uint32_t)I945_PWM_DUTY;
    panel_write(mmio, I945_BACKLIGHT_PWM, dark_pwm);
    if (panel_read(mmio, I945_BACKLIGHT_PWM) != dark_pwm ||
        (restart && !restart_panel_pipe(mmio, route)) || !bare_display_i945_gtt_retained(boot))
        return false;

    arm_window(mmio, saved_panel.active, route->address);
    if (!wait_blank(mmio, active, total) || !same_window(window(mmio), saved_panel.active) ||
        !wait_panel(mmio, transition | PANEL_READY, PANEL_READY) ||
        !panel_configuration_retained(mmio) || !bare_display_i945_gtt_retained(boot))
        return false;
    current = scanout(mmio);
    if (current.power_control != control_off)
        return false;
    current.power = route->power;
    current.power_control = route->power_control;
    if (memcmp(&current, route, sizeof(current)))
        return false;

    panel_write(mmio, PANEL_POWER, route->power_control);
    if (wait_panel(mmio, transition | PANEL_READY, ENABLED | PANEL_READY) &&
        matches(mmio, route) && same_window(window(mmio), saved_panel.active) &&
        panel_configuration_retained(mmio) && bare_display_i945_gtt_retained(boot)) {
        panel_write(mmio, I945_BACKLIGHT_PWM, pwm);
        if (panel_read(mmio, I945_BACKLIGHT_PWM) == pwm) {
            bare_serial(restart ? "Fenix86: S3 Intel 945 LVDS pipe and power restored\n" :
                                  "Fenix86: S3 Intel 945 LVDS power restored\n");
            return true;
        }
    }
    if (bare_display_i945_gtt_retained(boot) && panel_configuration_retained(mmio)) {
        panel_write(mmio, I945_BACKLIGHT_PWM, dark_pwm);
        panel_write(mmio, PANEL_POWER, control_off);
        (void)wait_panel(mmio, ENABLED | PANEL_TRANSITION, 0);
    }
    return false;
}

bool bare_display_i945_lvds_s3_resume(const BareBoot *boot)
{
    if (!saved_panel.valid)
        return false;
    saved_panel.valid = false;
    if (!bare_display_i945_gtt_retained(boot)) {
        bare_serial("Fenix86: S3 Intel 945 framebuffer mapping unavailable\n");
        return false;
    }
    volatile uint32_t *mmio = (void *)(uintptr_t)boot->display_mmio;
    const PanelScanout *route = &saved_panel.route;
    if (!matches(mmio, route)) {
        if (recover_panel(mmio, boot))
            return true;
        bare_serial("Fenix86: S3 Intel 945 panel state changed\n");
        return false;
    }
    const unsigned active = (route->timings[3] & 0xffff) + 1;
    const unsigned total = (route->timings[3] >> 16) + 1;
    if (!wait_blank(mmio, active, total) || !matches(mmio, route) || !bare_display_i945_gtt_retained(boot))
        return false;
    const PanelWindow observed = window(mmio);
    if (same_window(observed, saved_panel.active)) {
        bare_serial("Fenix86: S3 Intel 945 LVDS plane retained\n");
        return true;
    }
    if (!same_window(observed, saved_panel.firmware))
        return false;

    arm_window(mmio, saved_panel.active, route->address);
    if (!wait_blank(mmio, active, total) || !matches(mmio, route) ||
        !same_window(window(mmio), saved_panel.active) || !bare_display_i945_gtt_retained(boot))
        return false;
    bare_serial("Fenix86: S3 Intel 945 LVDS plane restored\n");
    return true;
}

bool bare_display_i945_lid_update(BareI945LidBacklight *backlight, bool closed)
{
    if (!backlight->registers || closed == (backlight->saved_pwm != 0))
        return false;
    const BareFramebuffer *fb = &backlight->firmware_framebuffer;
    PanelWindow expected;
    if (!active_window(fb, &backlight->active_framebuffer, &expected))
        return false;
    volatile uint32_t *mmio = (void *)backlight->registers;
    const PanelScanout route = scanout(mmio);
    if (!owns_scanout(&route, fb, backlight->framebuffer_offset) ||
        !same_window(window(mmio), expected))
        return false;
    const uint32_t pwm = panel_read(mmio, I945_BACKLIGHT_PWM);
    const unsigned duty = pwm & I945_PWM_DUTY;
    const unsigned period = 2 * (pwm >> I945_PWM_PERIOD_SHIFT);
    if (pwm == UINT32_MAX || (pwm & I945_PWM_LEGACY) || !period || duty > period ||
        !matches(mmio, &route) || !same_window(window(mmio), expected))
        return false;
    if (closed) {
        if (!duty || panel_read(mmio, I945_BACKLIGHT_PWM) != pwm)
            return false;
        const uint32_t dimmed = pwm & ~(uint32_t)I945_PWM_DUTY;
        panel_write(mmio, I945_BACKLIGHT_PWM, dimmed);
        if (panel_read(mmio, I945_BACKLIGHT_PWM) != dimmed)
            return false;
        backlight->saved_pwm = pwm;
        return true;
    }

    const uint32_t saved = backlight->saved_pwm;
    if (pwm != (saved & ~(uint32_t)I945_PWM_DUTY)) {
        /* Firmware or another owner changed the brightness while shut. */
        backlight->saved_pwm = 0;
        return false;
    }
    if (panel_read(mmio, I945_BACKLIGHT_PWM) != pwm)
        return false;
    panel_write(mmio, I945_BACKLIGHT_PWM, saved);
    if (panel_read(mmio, I945_BACKLIGHT_PWM) != saved)
        return false;
    backlight->saved_pwm = 0;
    return true;
}
#endif
