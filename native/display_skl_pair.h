/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Skylake eDP on pipe A and external DP SST on pipe B. Firmware trains
 * each sink individually. Preserve its timings and translation tables.
 * Only accept a known allocation with independent FIFO space for B. */
#include "mirror.h"

static uintptr_t trained_base;
static uint32_t trained_timing[6], trained_mn[4], trained_msa;
static bool panel_ready;
static uint8_t pair_receiver[6];

static uint32_t pair_reg(uintptr_t base, unsigned offset)
{
    return *(const volatile uint32_t *)(base + offset);
}

bool bare_pair_candidate(uintptr_t base, bool external)
{
    const unsigned pins = pair_reg(base, 0xc4000);
    if (pins == UINT32_MAX || !(pins & (3u << 21)) || pair_reg(base, 0x7027c) != 0x1bd0000 ||
        pair_reg(base, 0x7127c) != 0x37b01be || pair_reg(base, PLANE_CTL) != 0x84000000 ||
        pair_reg(base, PLANE_SURF) || pair_reg(base, PLANE_STRIDE) != 120 ||
        pair_reg(base, PLANE_SIZE) != 0x437077f || pair_reg(base, PLANE_CTL + PIPE_STEP) ||
        pair_reg(base, 0x46144) || (pair_reg(base, TRANS_CONF + PIPE_STEP) & (ACTIVE | ENABLE)))
        return false;
    if (!external)
        return pair_reg(base, TRANS_DDI_EDP) == 0x82210002;
    const unsigned ddi = pair_reg(base, TRANS_DDI);
    return (ddi == 0x92030006 && (pins & (1u << 21))) ||
           (ddi == 0xa2030006 && (pins & (1u << 22)));
}

enum { PAIR_B_GATE = 1u << 16, PAIR_C_GATE = 1u << 17 };

bool bare_pair_capture(uintptr_t base)
{
    panel_ready = false;
    trained_base = 0;
    if (!bare_pair_candidate(base, true)) return false;
    const unsigned port = (pair_reg(base, TRANS_DDI) >> 28) & 7;
    const unsigned buf = 0x64000 + port * 0x100;
    const unsigned clocks = pair_reg(base, DPLL_CTRL2);
    /* Accept only firmware-trained four-lane SST with known clock routing. */
    if (pair_reg(base, buf) != 0x80000006 || pair_reg(base, buf + 0x40) != 0x80040300 ||
        (port == 2 ? (pair_reg(base, DPLL_CTRL1) & ~0x1000u) != 0x45u
                   : pair_reg(base, DPLL_CTRL1) != 0x443u) ||
        (port == 2 ? clocks != 0xa080c3 : (clocks & ~PAIR_C_GATE) != 0xa08019) ||
        pair_reg(base, 0x46140) != ((port + 1) << 29) ||
        pair_reg(base, 0x60410) != 0x21 || pair_reg(base, 0x6001c) != 0x77f0437 ||
        pair_reg(base, 0x60000) != 0x897077f || pair_reg(base, 0x6000c) != 0x4640437)
        return false;
    shared_port = port;
    for (unsigned i = 0; i < 6; i++)
        trained_timing[i] = pair_reg(base, 0x60000 + i * 4);
    for (unsigned i = 0; i < 2; i++) {
        trained_mn[i] = pair_reg(base, 0x60030 + i * 4);
        trained_mn[i + 2] = pair_reg(base, 0x60040 + i * 4);
    }
    trained_msa = pair_reg(base, 0x60410);
    trained_base = base;
    return true;
}
void bare_pair_panel_ready(uintptr_t base)
{
    panel_ready = base && base == trained_base && bare_pair_candidate(base, false) &&
                  (pair_reg(base, 0xc4000) & (1u << (20 + shared_port)));
}
static bool pair_begin(void *p) { return recovery_route_free(p); }
static bool pair_finish(void *p, bool ok) { return ok || recovery_disable(p); }
static unsigned pair_start(void)
{
    const bool port_c = shared_port == 2;
    const uint32_t buf = DDI_BUF + shared_port * PORT_STEP;
    const uint32_t clocks = read32(DPLL_CTRL2);
    const uint32_t pll = port_c ? 0x46040 : 0x46014;
    const uint32_t saved = read32(pll);
    const uint32_t lock = port_c ? (1u << 16) : (1u << 8);
    const uint32_t power_bits = port_c ? 0xc0 : 0x30;
    const uint32_t ctrl = read32(DPLL_CTRL1);
    if (port_c) {
        /* Warm reset may retain the rate selection while disabling DPLL2.
         * Never retune a live PLL or disturb the panel on DPLL1. */
        if (clocks != 0xa200c3 || read32(0x46014) != ENABLE || (read32(0x62400) & ENABLE) ||
            (ctrl & ~0x1000u) != 0x4c5 || saved != 0x202418 || (read32(DPLL_STATUS) & lock))
            return 1;
    } else if (read32(DPLL_CTRL1) != 0x443 || (clocks & ~PAIR_C_GATE) != 0xa10019 || saved)
        return 1;
    if (read32(0x6f400) != 0x82210002 || read32(0x60400) != 0x02030006 || read32(0x61400) != 0x30000 ||
        read32(buf) != 0x86 || read32(buf + 0x40) != 0x40300 || read32(0x7127c) != 0x37b01be ||
        read32(0x7027c) != 0x1bd0000 || read32(0x70180) != 0x84000000 || read32(0x7019c) || read32(0x71180) ||
        read32(0x6001c) != 0x77f0437 || read32(0x60000) != 0x897077f || !(read32(0xc4000) & (1u << (20 + shared_port))) ||
        !scanout_simple(0x1000))
        return 1;
    DdiRecovery st = {.port = shared_port,
                      .pipe = 1,
                      .channel = shared_port,
                      .rate = 0x14,
                      .lanes = 4,
                      .buffer = 0x80000006,
                      .transport = 0x80040300,
                      .touched = true};
    const BareDpTraining ops = {&st,        recovery_read,   recovery_write, recovery_delay,
                                pair_begin, recovery_source, pair_finish};
    unsigned power = read32(0x45404), rc = 2;
    if (power != 0x50000005 || !recovery_route_free(&st))
        return 2;
    if (port_c && !recovery_level(&st, 0)) return 2;
    write32(0x45404, power | (power_bits & 0xa0));
    if (!recovery_wait(0x45404, power_bits, power_bits))
        goto end;
    rc = 3;
    if (port_c && ctrl == 0x4c5) {
        write32(DPLL_CTRL1, 0x14c5);
        if (read32(DPLL_CTRL1) != 0x14c5) goto end;
    }
    write32(pll, saved | ENABLE);
    if (!recovery_wait(DPLL_STATUS, lock, lock))
        goto end;
    write32(DPLL_CTRL2, port_c ? (clocks & ~(PAIR_C_GATE | (3u << 7))) | (2u << 7)
                              : clocks & ~PAIR_B_GATE);
    recovery_delay(NULL, 100);
    rc = 4;
    if (dp_source_rate(shared_port) != st.rate)
        goto end;
    uint8_t on = 1, info[6];
    rc = 5;
    if (!recovery_write(&st, 0x600, &on, 1))
        goto end;
    recovery_delay(NULL, 2000);
    rc = 6;
    if (!recovery_read(&st, 0, info, sizeof(info)) || info[1] < st.rate || (info[2] & 31) < 4 || !(info[2] & 128))
        goto end;
    uint8_t params[] = {st.rate, 0x84};
    rc = 7;
    if (!recovery_write(&st, 0x100, params, 2))
        goto end;
    rc = 10 + bare_dp_retrain(&ops, st.rate, 4, true, false);
    if (rc != 11)
        goto end;
    memcpy(pair_receiver, info, sizeof(info));
    /* Same surface, separate clock, link and timings. */
    write32(0x46144, (shared_port + 1) << 29);
    for (unsigned i = 0; i < 6; i++)
        write32(0x61000 + i * 4, trained_timing[i]);
    for (unsigned i = 0; i < 2; i++) {
        write32(0x61030 + i * 4, trained_mn[i]);
        write32(0x61040 + i * 4, trained_mn[2 + i]);
    }
    write32(0x6101c, read32(0x6001c));
    for (unsigned i = 0; i < 8; i++)
        write32(0x71240 + i * 4, read32(0x70240 + i * 4));
    write32(0x71268, read32(0x70268));
    write32(0x61410, trained_msa);
    write32(0x61400, shared_ddi());
    write32(0x71008, ENABLE);
    if (!pipe_wait(0x1000, true)) {
        write32(0x71008, 0);
        if (!pipe_wait(0x1000, false))
            return 15;
        write32(0x61400, 0x30000);
        write32(0x46144, 0);
        rc = 14;
        goto end;
    }
    write32(0x71188, 120);
    write32(0x71190, 0x437077f);
    write32(0x7118c, 0);
    write32(0x711a4, 0);
    write32(0x71180, 0x84000000);
    write32(0x7119c, 0);
    recovery_delay(NULL, 55000);
    return 0;
end:
    if (read32(DDI_BUF + shared_port * PORT_STEP) & ENABLE)
        recovery_disable(&st);
    write32(DPLL_CTRL2, clocks);
    write32(pll, saved);
    if (port_c && recovery_wait(DPLL_STATUS, lock, 0))
        write32(DPLL_CTRL1, ctrl);
    write32(0x45404, power);
    return rc;
}

/* A newly connected sink can have lost its link parameters. Only
 * retrain the dedicated second pipe while the LCD remains visible. */
static bool pair_reconnect(void)
{
    if (!pair_panel_active() || !pipe_uses_framebuffer(1) ||
        !scanout_simple(PIPE_STEP) || dp_source_rate(shared_port) != 0x14 || audio_aux[shared_port - 1] != shared_port)
        return false;
    DdiRecovery st = {
        .port = shared_port, .pipe = 1, .channel = shared_port, .rate = 0x14, .lanes = 4,
        .buffer = read32(DDI_BUF + shared_port * PORT_STEP), .transport = read32(DP_TP_CTL + shared_port * PORT_STEP),
        .pipe_conf = read32(TRANS_CONF + PIPE_STEP), .ddi = read32(TRANS_DDI + PIPE_STEP),
        .plane = read32(PLANE_CTL + PIPE_STEP), .surface = read32(PLANE_SURF + PIPE_STEP),
        .suspend_scanout = true, .reconnect = true,
    };
    if ((st.buffer & ~DDI_LEVEL_MASK) != 0x80000006 || st.transport != 0x80040300 ||
        st.ddi != shared_ddi() || !recovery_level(&st, 0))
        return false;
    uint8_t on = 1, caps[6], params[] = {0x14, 0x84};
    if (!recovery_write(&st, 0x600, &on, 1)) return false;
    recovery_delay(NULL, 2000);
    /* A dock may advertise downstream ports even in SST mode. Only
     * reuse the profile trained at boot with matching receiver caps. */
    if (!recovery_read(&st, 0, caps, sizeof(caps)) ||
        memcmp(caps, pair_receiver, sizeof(caps))) return false;
    if (caps[5] & 1) {
        uint8_t mst;
        if (caps[0] >= 0x12 && (!recovery_read(&st, 0x111, &mst, 1) || (mst & 1)))
            return false;
    } else if (!recovery_sink_supported(&st)) return false;
    if (caps[1] < st.rate || (caps[2] & 31) < 4 || !(caps[2] & 128) ||
        !recovery_write(&st, 0x100, params, 2)) return false;
    const BareDpTraining ops = {&st, recovery_read, recovery_write, recovery_delay,
                                recovery_begin, recovery_source, recovery_finish};
    const BareDpRetrain result = bare_dp_retrain(&ops, st.rate, 4, true, false);
    if (!st.scanout_touched || !scanout_resume(&st) || result != BARE_DP_RETRAIN_COMPLETE)
        return false;
    recovery_delay(NULL, 55000);
    return dp_check_lanes(shared_port, 4, 0x14, 4) == DP_LANES_READY;
}

static bool pair_present(void)
{
    if (!audio_regs)
        return false;
    const unsigned pins = read32(0xc4000);
    if (pins == UINT32_MAX || !(pins & (1u << (20 + shared_port)))) return false;
    /* Use the existing link monitor while DP is scanning out. A dock can
     * retain HPD while its downstream sink disappears. */
    if (read32(PLANE_CTL + PIPE_STEP) & ENABLE) {
        const AuxLink *link = &aux_links[shared_port - 1];
        if (link->answered && (link->misses >= 2 || link->lane_faults >= 2)) return false;
    }
    return true;
}
/* Only toggle the backlight enable of an already powered eDP panel.
 * Keep PWM duty and panel power unchanged. Restore only our own change. */
static bool pair_dimmed;
static void pair_backlight(bool visible)
{
    enum { CONTROL = 0xc7204, LIGHT = 4 };
    if (visible != pair_dimmed) return;
    const unsigned control = read32(CONTROL);
    if (control != (visible ? 3u : 7u)) return;
    const unsigned next = control ^ LIGHT;
    write32(CONTROL, next);
    pair_dimmed = !visible;
    (void)read32(CONTROL);
}

static bool plane_on(unsigned off, bool visible)
{
    unsigned val = read32(PLANE_CTL + off);
    if ((val & ~ENABLE) != COLOR_XRGB || read32(PLANE_SURF + off) != 0)
        return false;
    if (!!(val & ENABLE) == visible)
        return true;
    write32(PLANE_CTL + off, COLOR_XRGB | (visible ? ENABLE : 0));
    write32(PLANE_SURF + off, 0);
    return !!(read32(PLANE_CTL + off) & ENABLE) == visible;
}
static bool pair_route(int mode)
{
    if (!audio_regs || read32(TRANS_DDI_EDP) != 0x82210002)
        return false;
    if (mode != OUTPUT_SECONDARY && !plane_on(0, true))
        return false;
    if (mode != OUTPUT_SECONDARY) pair_backlight(true);
    if (mode == OUTPUT_PRIMARY)
        return plane_on(PIPE_STEP, false);
    if (!pair_present() || read32(0x61400) != shared_ddi() || !plane_on(PIPE_STEP, true))
        return false;
    const unsigned frame = read32(PIPE_FRAME + PIPE_STEP);
    if (!scanout_latched(PIPE_STEP, frame)) return false;
    if (dp_check_lanes(shared_port, 4, 0x14, 4) != DP_LANES_READY && !pair_reconnect())
        return false;
    aux_links[shared_port - 1] = (AuxLink){0};
    if (!pair_present()) return false;
    if (mode == OUTPUT_SECONDARY) {
        if (!plane_on(0, false)) return false;
        pair_backlight(false);
    }
    return true;
}

void bare_pair_bind(const BareFramebuffer *fb)
{
    if (!panel_ready || !trained_base || trained_base != audio_regs || audio_aux[shared_port - 1] != shared_port || audio_fb_offset ||
        fb->width != 1920 || fb->height != 1080 || fb->stride_bytes != 7680 ||
        fb->format != BARE_PIXELS_BGRX || !bare_pair_candidate(audio_regs, false))
        return;
    panel_ready = false;
    if (pair_start() != 0)
        return;
    shared_active = true;
    bare_mirror_shared(fb, pair_route, pair_present);
}
