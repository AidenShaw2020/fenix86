/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_DISPLAY_GM965_H
#define FENIX86_DISPLAY_GM965_H

#include "gpu_universal/intel_965.h"
#include "mirror.h"
#include "display.h"
#include "edid.h"
#include "pci_host.h"
#include "x86.h"

/* Firmware drives LVDS on pipe B. Retain its fitter, link and panel
 * sequencer. Pipe A may scan the same pixels using DMT 1024x768 at 60 Hz. */
static volatile uint32_t *gm965_regs;
static uint32_t gm965_pwm;
static bool gm965_present, gm965_detecting;
static uint64_t gm965_next_detect;

static uint32_t gm965_read(unsigned reg) { return gm965_regs[reg / 4]; }

static void gm965_write(unsigned reg, uint32_t value)
{
    gm965_regs[reg / 4] = value;
    (void)gm965_read(reg);
}

static void gm965_delay(unsigned us)
{
    uint64_t start = bare_time_us();
    while (bare_time_us() - start < us)
        cpu_pause();
}

static bool gm965_connected(void)
{
    const uint32_t enable = gm965_read(0x61110);
    if (enable == UINT32_MAX)
        return false;
    uint64_t now = bare_time_us();
    if (enable & 8u)
        return gm965_present && gm965_detecting && now < gm965_next_detect;
    gm965_detecting = false;
    uint32_t status = gm965_read(0x61114);
    gm965_present = status != UINT32_MAX && (status & 0x300u) == 0x300u;
    /* Do not spin waiting for the analog load detector. */
    if (now >= gm965_next_detect) {
        gm965_write(0x61110, enable | 8u);
        gm965_detecting = true;
        gm965_next_detect = now + 800000;
    }
    return gm965_present;
}

static bool gm965_start_vga(void)
{
    if ((gm965_read(0x70008) & 0xc0000000u) || (gm965_read(0x70180) & 0x80000000u) ||
        (gm965_read(0x6014) & 0x80000000u))
        return false;
    /* FP0 and DPLL A: 96 MHz reference, M=122, N=6, P=30.
     * Stabilize the clock before enabling the pipe and latching its plane. */
    gm965_write(0x6040, 0x41505);
    if (gm965_read(0x6040) != 0x41505)
        return false;
    gm965_write(0x6014, 0x84041a00);
    gm965_write(0x6014, 0x94041a00);
    gm965_delay(200);
    gm965_write(0x601c, 3);
    for (unsigned i = 0; i < 3; ++i) {
        gm965_write(0x6014, 0x94041a00);
        gm965_delay(200);
    }
    if (gm965_read(0x6014) != 0x94041a00)
        return false;
    gm965_write(0x60000, 0x53f03ff);
    gm965_write(0x60004, 0x53f03ff);
    gm965_write(0x60008, 0x49f0417);
    gm965_write(0x6000c, 0x32502ff);
    gm965_write(0x60010, 0x32502ff);
    gm965_write(0x60014, 0x3080302);
    gm965_write(0x6001c, 0x3ff02ff);
    gm965_write(0x70008, 0x80000000u);
    gm965_delay(40000);
    if ((gm965_read(0x70008) & 0xc0000000u) != 0xc0000000u)
        return false;
    gm965_write(0x70188, 4096);
    gm965_write(0x70184, 0);
    gm965_write(0x70180, 0x98000000u);
    gm965_write(0x7019c, 0);
    gm965_delay(40000);
    return true;
}

static bool gm965_route(int mode)
{
    if (mode != OUTPUT_SECONDARY && gm965_read(0x61254) == (gm965_pwm & 0xffff0000u))
        gm965_write(0x61254, gm965_pwm);
    if (mode == OUTPUT_PRIMARY) {
        if (gm965_read(0x61254) != gm965_pwm)
            return false;
        gm965_write(0x61100, 0xc00);
        return true;
    }
    I965Display scan;
    if (!gm965_connected() || !i965_display_snapshot(0x2a028086u, gm965_regs, I965_BAR_BYTES, &scan))
        return false;
    scan.vga = 0x80000000u;
    if (!i965_shared_scanout(&scan))
        return false;
    gm965_write(0x61100, scan.vga);
    if (gm965_read(0x61100) != scan.vga)
        return false;
    if (mode == OUTPUT_SECONDARY) {
        gm965_delay(35000);
        if (!gm965_connected())
            return false;
        gm965_write(0x61254, gm965_pwm & 0xffff0000u);
        if (gm965_read(0x61254) != (gm965_pwm & 0xffff0000u))
            return false;
    }
    return true;
}

/* Restore a validated panel mode only on the matching inactive LVDS path. */
static bool gm965_wait_bits(unsigned reg, uint32_t mask, uint32_t expected)
{
    uint64_t start = bare_time_us();
    for (unsigned i = 0; i < 3000000 && bare_time_us() - start < 1000000; ++i) {
        uint32_t value = gm965_read(reg);
        if (value == UINT32_MAX)
            break;
        if ((value & mask) == expected)
            return true;
        cpu_pause();
    }
    return false;
}

static bool gm965_panel_start(const I965Display *d)
{
    I965Scanout vga;
    if (!i965_scanout(d, false, &vga) || vga.pipe || vga.start || vga.width != 1024 ||
        vga.height != 768 || vga.pitch != 4096 || d->lvds != 0x42300300 || d->panel || d->power != 2 ||
        d->pipe[1].config || d->pipe[1].plane != 0x1000000 || d->pipe[1].offset || d->pipe[1].surface ||
        d->pipe[1].source != 0x27f01df || d->pipe[1].stride != 0 || gm965_read(0x61230) ||
        gm965_read(0x6018) != 0x4800c00 || gm965_read(0x6020) != 0x303 ||
        gm965_read(0x6048) != 0x31108 || gm965_read(0x604c) != 0x31108 ||
        gm965_read(0x61250) != 0xc0000000u || gm965_read(0x61208) != 0xfa09c4 ||
        gm965_read(0x6120c) != 0xfa09c4 || gm965_read(0x61210) != 0x410903)
        return false;
    static const uint32_t timing[] = {0x57f04ff, 0x57f04ff, 0x5370517, 0x333031f, 0x333031f, 0x3270323};
    uint8_t edid[256] = {0};
    unsigned bytes = bare_display_i945_edid((uintptr_t)gm965_regs, BARE_I945_LVDS, edid);
    EdidTiming t;
    if (bytes != 128 || edid[20] != 0x80 || !edid_preferred_timing(edid, bytes, &t) ||
        t.width != 1280 || t.height != 800 || t.clock_khz != 69300 || t.horizontal_total != 1408 ||
        t.vertical_total != 820 || t.horizontal_sync_start != 1304 || t.horizontal_sync_end != 1336 ||
        t.vertical_sync_start != 804 || t.vertical_sync_end != 808)
        return false;
    uint32_t old[6];
    for (unsigned i = 0; i < 6; i++)
        old[i] = gm965_read(0x61000 + i * 4);
    uint32_t dark = gm965_pwm & 0xffff0000u;
    gm965_write(0x61254, dark);
    if (gm965_read(0x61254) != dark)
        goto restore;
    /* Unlock panel registers with the sequencer off. Leave the firmware delays intact. */
    gm965_write(0x61204, 0xabcd0002u);
    gm965_write(0x6048, 0x31005);
    gm965_write(0x61180, d->lvds | 0x80008000u);
    if (gm965_read(0x61180) != (d->lvds | 0x80008000u))
        goto stop;
    gm965_write(0x6018, 0x88026a00u);
    for (unsigned i = 0; i < 4; ++i) {
        gm965_write(0x6018, 0x98026a00u);
        gm965_delay(200);
    }
    if (gm965_read(0x6018) != 0x98026a00u)
        goto stop;
    gm965_write(0x6020, 3);
    for (unsigned i = 0; i < 6; i++)
        gm965_write(0x61000 + i * 4, timing[i]);
    gm965_write(0x61250, 0xe0000000u);
    /* Scale the same 1024x768 surface to the native panel timing on pipe B. */
    gm965_write(0x6101c, 0x3ff02ff);
    gm965_write(0x61230, 0xa0000000u);
    gm965_write(0x71008, 0x80000000u);
    if (!gm965_wait_bits(0x71008, 0xc0000000u, 0xc0000000u))
        goto stop;
    gm965_write(0x71188, 4096);
    gm965_write(0x71180, 0x99000000u);
    gm965_write(0x7119c, 0);
    gm965_delay(40000);
    if (gm965_read(0x71180) != 0x99000000u || gm965_read(0x61230) != 0xa0000000u ||
        !gm965_wait_bits(0x61200, 0xf8000000u, 0x40000000u))
        goto stop;
    gm965_write(0x61204, 3);
    if (!gm965_wait_bits(0x61200, 0xf0000000u, 0xc0000000u))
        goto stop;
    gm965_write(0x61254, gm965_pwm);
    if (gm965_read(0x61254) == gm965_pwm)
        return true;
stop:
    gm965_write(0x61204, 0xabcd0002u);
    if (gm965_wait_bits(0x61200, 0xb0000000u, 0)) {
        gm965_write(0x71180, d->pipe[1].plane);
        gm965_write(0x7119c, 0);
        gm965_delay(40000);
        gm965_write(0x71008, 0);
        if (gm965_wait_bits(0x71008, 0xc0000000u, 0)) {
            gm965_write(0x61230, 0);
            gm965_write(0x6101c, d->pipe[1].source);
            gm965_write(0x71188, d->pipe[1].stride);
            gm965_write(0x6018, 0x4800c00);
            gm965_delay(200);
            gm965_write(0x61180, d->lvds);
            gm965_write(0x6048, 0x31108);
            gm965_write(0x6020, 0x303);
            gm965_write(0x61250, 0xc0000000u);
            for (unsigned i = 0; i < 6; i++)
                gm965_write(0x61000 + i * 4, old[i]);
        }
    }
    gm965_write(0x61204, d->power);
restore:
    gm965_write(0x61254, gm965_pwm);
    return false;
}

static bool gm965_bind(const BareFramebuffer *fb)
{
    BarePci gpu = {0x80001000u};
    if (!fb || fb->width != 1024 || fb->height != 768 || fb->stride_bytes != 4096 ||
        fb->format != BARE_PIXELS_BGRX || bare_pci_read(gpu, 0) != 0x2a028086u ||
        !(bare_pci_read(gpu, 4) & 2) || (bare_pci_read(gpu, 0x18) & ~15u) != fb->span.base)
        return false;
    gm965_regs = (void *)bare_pci_mmio32(gpu, 0x10, I965_BAR_BYTES);
    I965Display d;
    I965Scanout panel;
    if (!i965_display_snapshot(0x2a028086u, gm965_regs, I965_BAR_BYTES, &d) ||
        ((gm965_read(0x61140) | gm965_read(0x61160) | gm965_read(0x68000)) & 0x80000000u))
        return false;
    gm965_pwm = gm965_read(0x61254);
    if (!(gm965_pwm & 0xffff) || gm965_pwm == UINT32_MAX || !(gm965_read(0x61250) & 0x80000000u) ||
        gm965_read(0x61110) == UINT32_MAX || gm965_read(0x61114) == UINT32_MAX)
        return false;
    if (d.vga == 0x80000000u) {
        /* Only the qualified board and panel combination can start from VGA alone. */
        if (bare_pci_read(gpu, 0x2c) != 0x20b517aa || !gm965_panel_start(&d))
            return false;
    } else if (!i965_scanout(&d, true, &panel) || panel.width != fb->width ||
               panel.height != fb->height || panel.pitch != fb->stride_bytes || panel.start ||
               (d.vga & ~0x18u) != 0x40008c00u || gm965_read(0x61000) != 0x57f04ffu ||
               gm965_read(0x6100c) != 0x333031fu || gm965_read(0x6018) != 0x98026a00 ||
               gm965_read(0x6048) != 0x31005 || !gm965_start_vga())
        return false;
    gm965_present = gm965_detecting = false;
    gm965_next_detect = 0;
    bare_mirror_shared(fb, gm965_route, gm965_connected);
    return true;
}
#endif