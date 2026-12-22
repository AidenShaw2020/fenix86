/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "edid.h"

enum {
    HTOTAL_A = 0x60000, HBLANK_A = 0x60004, HSYNC_A = 0x60008,
    VTOTAL_A = 0x6000c, VBLANK_A = 0x60010, VSYNC_A = 0x60014, PIPE_SOURCE_A = 0x6001c,
    DPLL_B = 0x6018, FP_B0 = 0x6048, FP_B1 = 0x604c,
    DPLL_MODE = 3u << 26, DPLL_LVDS = 2u << 26, DPLL_P2 = 3u << 24,
    DPLL_P2_DUAL = 1u << 24, DPLL_REF = 3u << 13, DPLL_REF_SSC = 3u << 13,
    DPLL_RATE1 = 1u << 8, DPLL_SYNCLOCK = 1u << 29,
    LVDS_B_POWER = (3u << 4) | (3u << 2),
    PIPE_CONFIG_A = 0x70008, PIPE_DELTA = 0x1000,
    ADPA = 0x61100, SDVO_B = 0x61140, SDVO_C = 0x61160, LVDS = 0x61180,
    PANEL_STATUS = 0x61200, PANEL_FITTER = 0x61230, TV_CONTROL = 0x68000,
    PORT_PIPE_B = 1u << 30,
    VGA_SYNC_OFF = (1u << 11) | (1u << 10),
    LVDS_CLOCK_MASK = 3u << 8, PANEL_SEQUENCE = 3u << 28,
};
#define ENABLED (1u << 31)

static uint32_t read_register(volatile const uint32_t *mmio, unsigned offset)
{
    return mmio[offset / sizeof(*mmio)];
}

static void serial_number(unsigned value)
{
    char digits[11], *next = digits + sizeof(digits);
    *--next = '\0';
    do {
        *--next = '0' + value % 10;
        value /= 10;
    } while (value);
    bare_serial(next);
}

static void serial_geometry(unsigned width, unsigned height)
{
    serial_number(width);
    bare_serial("x");
    serial_number(height);
}

typedef struct {
    unsigned width, height, horizontal_total, vertical_total;
    bool source_matches;
} I945Route;

static I945Route report_route(volatile const uint32_t *mmio, const BareFramebuffer *fb,
                              uint32_t port, bool panel)
{
    bare_serial(panel ? "Fenix86: Intel 945 LVDS " : "Fenix86: Intel 945 VGA ");
    if (port == UINT32_MAX) {
        bare_serial("register unavailable\n");
        return (I945Route){0};
    }
    if (!(port & ENABLED)) {
        bare_serial("disabled\n");
        return (I945Route){0};
    }

    const bool pipe_b = (port & PORT_PIPE_B) != 0;
    const unsigned pipe = pipe_b ? PIPE_DELTA : 0;
    const uint32_t config = read_register(mmio, PIPE_CONFIG_A + pipe);
    if (config == UINT32_MAX) {
        bare_serial("pipe register unavailable\n");
        return (I945Route){0};
    }
    if (!(config & ENABLED)) {
        bare_serial("enabled with inactive pipe\n");
        return (I945Route){0};
    }

    if (panel) {
        const uint32_t power = read_register(mmio, PANEL_STATUS);
        if (power == UINT32_MAX) {
            bare_serial("power register unavailable\n");
            return (I945Route){0};
        }
        /* The 945 mobile LVDS port is routed through pipe B. */
        if (!pipe_b || (port & LVDS_CLOCK_MASK) != LVDS_CLOCK_MASK ||
            !(power & ENABLED) || (power & PANEL_SEQUENCE)) {
            bare_serial("enabled without stable panel output\n");
            return (I945Route){0};
        }
    } else if (port & VGA_SYNC_OFF) {
        bare_serial("enabled with sync muted\n");
        return (I945Route){0};
    }

    const uint32_t source = read_register(mmio, PIPE_SOURCE_A + pipe);
    const uint32_t horizontal = read_register(mmio, HTOTAL_A + pipe);
    const uint32_t vertical = read_register(mmio, VTOTAL_A + pipe);
    if (source == UINT32_MAX || horizontal == UINT32_MAX || vertical == UINT32_MAX ||
        (horizontal & 0xffff) >= (horizontal >> 16) || (vertical & 0xffff) >= (vertical >> 16)) {
        bare_serial("invalid pipe timing\n");
        return (I945Route){0};
    }

    const unsigned source_width = (source >> 16) + 1;
    const unsigned source_height = (source & 0xffff) + 1;
    bare_serial(pipe_b ? "active on pipe B, source " : "active on pipe A, source ");
    serial_geometry(source_width, source_height);
    bare_serial(", timing ");
    const I945Route route = {
        .width = (horizontal & 0xffff) + 1, .height = (vertical & 0xffff) + 1,
        .horizontal_total = (horizontal >> 16) + 1, .vertical_total = (vertical >> 16) + 1,
        .source_matches = source_width == fb->width && source_height == fb->height,
    };
    serial_geometry(route.width, route.height);
    if (panel) {
        const uint32_t fitter = read_register(mmio, PANEL_FITTER);
        if (fitter != UINT32_MAX && (fitter & ENABLED))
            bare_serial(", panel fitter enabled");
    }
    if (route.source_matches)
        bare_serial(", firmware geometry matches");
    bare_serial("\n");
    return route;
}

typedef struct { unsigned start, end; } I945Interval;

typedef struct {
    I945Interval horizontal_sync, vertical_sync;
    unsigned clock_khz;
} I945PanelSignal;

static I945Interval interval(uint32_t value)
{
    return (I945Interval){(value & 0xffff) + 1, (value >> 16) + 1};
}

static I945Interval panel_sync(volatile const uint32_t *mmio, unsigned blank_reg,
                              unsigned sync_reg, unsigned active, unsigned total)
{
    const I945Interval blank = interval(read_register(mmio, blank_reg + PIPE_DELTA));
    const I945Interval sync = interval(read_register(mmio, sync_reg + PIPE_DELTA));
    if (blank.start < active || blank.end > total ||
        sync.start < blank.start || sync.start >= sync.end || sync.end > blank.end)
        return (I945Interval){0};
    return sync;
}

static unsigned panel_clock(volatile const uint32_t *mmio, uint32_t port, unsigned ssc_mhz)
{
    const uint32_t dpll = read_register(mmio, DPLL_B);
    if (!(dpll & ENABLED) || (dpll & DPLL_MODE) != DPLL_LVDS || (dpll & DPLL_SYNCLOCK))
        return 0;

    const unsigned reference = dpll & DPLL_REF;
    if (reference && (reference != DPLL_REF_SSC || (ssc_mhz != 96 && ssc_mhz != 100)))
        return 0;
    const unsigned ref_khz = reference ? ssc_mhz * 1000 : 96000;

    const unsigned p1_bits = (dpll >> 16) & 0xff;
    const unsigned p2_bits = dpll & DPLL_P2;
    const unsigned link_b = port & LVDS_B_POWER;
    if (!p1_bits || (p1_bits & (p1_bits - 1)) ||
        (p2_bits && p2_bits != DPLL_P2_DUAL) ||
        link_b != (p2_bits ? LVDS_B_POWER : 0))
        return 0;

    const unsigned divisor = dpll & DPLL_RATE1 ? FP_B1 : FP_B0;
    const uint32_t fp = read_register(mmio, divisor);
    if (dpll != read_register(mmio, DPLL_B) || fp != read_register(mmio, divisor))
        return 0;

    const unsigned n = (fp >> 16) & 0x3f, m1 = (fp >> 8) & 0x3f, m2 = fp & 0x3f;
    if (n < 1 || n > 6 || m1 < 8 || m1 > 18 || m2 < 3 || m2 > 7)
        return 0;
    const unsigned m = 5 * (m1 + 2) + m2 + 2;
    if (m < 70 || m > 120)
        return 0;
    const unsigned vco = (ref_khz * m + (n + 2) / 2) / (n + 2);
    if (vco < 1400000 || vco > 2800000)
        return 0;

    const unsigned p = (1 + __builtin_ctz(p1_bits)) * (p2_bits ? 7 : 14);
    if (p > 98)
        return 0;
    const unsigned clock = (vco + p / 2) / p;
    return clock >= 20000 && clock <= 400000 ? clock : 0;
}

static void serial_interval(I945Interval value)
{
    serial_number(value.start);
    bare_serial("-");
    serial_number(value.end);
}

static I945PanelSignal read_panel_signal(volatile const uint32_t *mmio, I945Route route,
                                         uint32_t port, unsigned ssc_mhz)
{
    const I945PanelSignal signal = {
        .horizontal_sync = panel_sync(mmio, HBLANK_A, HSYNC_A, route.width, route.horizontal_total),
        .vertical_sync = panel_sync(mmio, VBLANK_A, VSYNC_A, route.height, route.vertical_total),
        .clock_khz = panel_clock(mmio, port, ssc_mhz),
    };
    bare_serial("Fenix86: Intel 945 LVDS programmed ");
    if (signal.clock_khz) {
        serial_number(signal.clock_khz);
        bare_serial(" kHz");
    } else {
        bare_serial("clock unavailable");
    }
    if (signal.horizontal_sync.start && signal.vertical_sync.start) {
        bare_serial(", sync ");
        serial_interval(signal.horizontal_sync);
        bare_serial("/");
        serial_interval(signal.vertical_sync);
    } else {
        bare_serial(", sync unavailable");
    }
    bare_serial("\n");
    return signal;
}

static bool report_panel_timing(EdidTiming timing, I945Route panel, I945PanelSignal signal,
                                const char *description, bool *native_match)
{
    bare_serial("Fenix86: Intel 945 LVDS ");
    bare_serial(description);
    serial_geometry(timing.width, timing.height);
    bare_serial(", clock ");
    serial_number(timing.clock_khz);
    bare_serial(" kHz, totals ");
    serial_geometry(timing.horizontal_total, timing.vertical_total);
    const bool match = timing.width == panel.width && timing.height == panel.height;
    bare_serial(match ? ", active area matches" : ", active area differs");
    const bool total_match = timing.horizontal_total == panel.horizontal_total &&
                             timing.vertical_total == panel.vertical_total;
    bare_serial(total_match ? ", totals match" : ", totals differ");
    const bool sync_match = signal.horizontal_sync.start && signal.vertical_sync.start &&
        signal.horizontal_sync.start == timing.horizontal_sync_start &&
        signal.horizontal_sync.end == timing.horizontal_sync_end &&
        signal.vertical_sync.start == timing.vertical_sync_start &&
        signal.vertical_sync.end == timing.vertical_sync_end;
    if (signal.horizontal_sync.start && signal.vertical_sync.start)
        bare_serial(sync_match ? ", sync matches" : ", sync differs");

    const unsigned error = signal.clock_khz > timing.clock_khz ?
                           signal.clock_khz - timing.clock_khz : timing.clock_khz - signal.clock_khz;
    const bool clock_match = signal.clock_khz && error * 200 <= timing.clock_khz;
    if (signal.clock_khz)
        bare_serial(clock_match ? ", clock within 0.5%" : ", clock differs");

    *native_match = match && total_match && sync_match && clock_match;
    bare_serial("\n");
    return match;
}

unsigned bare_display_i945_monitor(uintptr_t registers, const BareFramebuffer *framebuffer,
                                   bool read_ddc, uint8_t edid[256], BareI945Output *source,
                                   const uint8_t panel_dtd[BARE_DISPLAY_DTD_BYTES], unsigned panel_ssc_mhz,
                                   bool *native_panel)
{
    volatile const uint32_t *mmio = (const void *)registers;
    const uint32_t vga = read_register(mmio, ADPA);
    const uint32_t panel = read_register(mmio, LVDS);
    const I945Route vga_route = report_route(mmio, framebuffer, vga, false);
    const I945Route panel_route = report_route(mmio, framebuffer, panel, true);
    I945PanelSignal signal = {0};
    if (panel_route.width)
        signal = read_panel_signal(mmio, panel_route, panel, panel_ssc_mhz);
    *source = BARE_I945_NO_OUTPUT;
    *native_panel = false;
    if (!read_ddc)
        return 0;

    const uint32_t other = read_register(mmio, SDVO_B) | read_register(mmio, SDVO_C) |
                           read_register(mmio, TV_CONTROL);
    const unsigned vga_bytes = bare_display_i945_edid(registers, BARE_I945_VGA, edid);
    bare_serial(vga_bytes ? "Fenix86: Intel 945 VGA DDC EDID available\n" :
                           "Fenix86: Intel 945 VGA DDC EDID unavailable\n");
    if (vga_bytes && vga_route.source_matches && !((panel | other) & ENABLED)) {
        *source = BARE_I945_VGA;
        return vga_bytes;
    }

    /* The default mobile 945 panel bus can be read once LVDS is powered.
     * Keep the existing firmware route in charge of power and timing. */
    if (!panel_route.width)
        return 0;

    const unsigned panel_bytes = bare_display_i945_edid(registers, BARE_I945_LVDS, edid);
    bare_serial(panel_bytes ? "Fenix86: Intel 945 LVDS DDC EDID available\n" :
                             "Fenix86: Intel 945 LVDS DDC EDID unavailable\n");
    const bool panel_only = panel_route.source_matches && !((vga | other) & ENABLED);
    bool native_match;
    EdidTiming timing;
    if (panel_bytes && (edid[20] & 0x80) && edid_preferred_timing(edid, panel_bytes, &timing)) {
        const bool area_matches = report_panel_timing(timing, panel_route, signal, "preferred ",
                                                       &native_match);
        *native_panel = native_match && panel_only;
        if (area_matches && panel_only) {
            *source = BARE_I945_LVDS;
            return panel_bytes;
        }
    } else {
        if (panel_bytes)
            bare_serial("Fenix86: Intel 945 LVDS EDID lacks a valid digital preferred timing\n");
        if (edid_detailed_timing(panel_dtd, &timing)) {
            report_panel_timing(timing, panel_route, signal, "firmware VBT ", &native_match);
            *native_panel = native_match && panel_only;
        }
    }
    return 0;
}
