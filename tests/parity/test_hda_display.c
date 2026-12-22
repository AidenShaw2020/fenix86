/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Independent behavioral & negative tests for ACTIVE native/hda_display.c (IA-32 & x64). */
#include "hda_display.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

static uint8_t g_eld[64];
static unsigned g_eld_len;
static uint8_t g_dip[32];
static unsigned g_dip_idx;
static uint8_t g_dip_xmit;
static uint32_t g_pin_ctrl;
static uint32_t g_sense;
static uint32_t g_amd_speakers;
static uint32_t g_amd_desc;
static uint32_t g_amd_sink_idx;
static uint16_t g_amd_mfg, g_amd_prod;
static uint32_t g_amd_slot0, g_amd_slot1;

static bool mock_verb(unsigned nid, unsigned verb, unsigned payload, uint32_t *out)
{
    (void)nid;
    switch (verb) {
    case 0xf09: /* GET_SENSE */
        if (out) *out = g_sense;
        return true;
    case 0xf07: /* GET_PIN */
        if (out) *out = g_pin_ctrl;
        return true;
    case 0x707: /* SET_PIN */
        g_pin_ctrl = payload;
        return true;
    case 0xf2e: /* GET_DIP_SIZE */
        if (out) *out = (payload == 8) ? g_eld_len : 32;
        return true;
    case 0xf2f: /* GET_ELD */
        if (payload >= g_eld_len) return false;
        if (out) *out = (UINT32_C(1) << 31) | g_eld[payload];
        return true;
    case 0x730: /* SET_DIP_INDEX */
        g_dip_idx = payload;
        return true;
    case 0x731: /* SET_DIP_BYTE */
        if (g_dip_idx < sizeof(g_dip)) g_dip[g_dip_idx++] = (uint8_t)payload;
        return true;
    case 0x732: /* SET_DIP_XMIT */
        g_dip_xmit = (uint8_t)payload;
        return true;
    case 0xf32: /* GET_DIP_XMIT */
        if (out) *out = g_dip_xmit;
        return true;
    case 0x70d: case 0x72d: case 0x734: case 0x706: case 0x770: case 0x771: case 0x772:
    case 0x776: case 0x789:
        return true;
    case 0xf06:
        if (out) *out = 0;
        return true;
    case 0xf70: /* AMD_GET_SPEAKERS */
        if (out) *out = g_amd_speakers;
        return true;
    case 0xf76: /* AMD_GET_DESCRIPTOR */
        if (out) *out = g_amd_desc;
        return true;
    case 0xf80: /* AMD_GET_SINK_INDEX */
        if (out) *out = g_amd_sink_idx;
        return true;
    case 0x780: /* AMD_SET_SINK_INDEX */
        g_amd_sink_idx = payload;
        return true;
    case 0xf81: /* AMD_GET_SINK_DATA */
        if (out) *out = g_amd_sink_idx == 0 ? g_amd_mfg : g_amd_prod;
        return true;
    case 0x777: g_amd_slot0 = payload; return true;
    case 0x785: g_amd_slot1 = payload; return true;
    case 0x778: case 0x786: case 0x779: case 0x787: case 0x77a: case 0x788: return true;
    case 0xf77: if (out) *out = g_amd_slot0; return true;
    case 0xf85: if (out) *out = g_amd_slot1; return true;
    default:
        return false;
    }
}

static void fail(unsigned code) { ExitProcess(code); }

void start(void)
{
    /* 1. NULL verb guards across all entrypoints */
    if (bare_hda_display_present(NULL, 5)) fail(10);
    if (bare_hda_display_enabled(NULL, 5)) fail(11);
    bare_hda_display_disable(NULL, 5);
    if (bare_hda_display_quiet(NULL, 5, 2)) fail(12);
    if (bare_hda_display_sink(NULL, 5, 1u << 7, NULL) != HDA_NO_DISPLAY) fail(13);
    if (bare_hda_display_setup(NULL, 5, 2, HDA_HDMI)) fail(14);
    if (bare_hda_amd_display_present(NULL, 5)) fail(15);
    if (bare_hda_amd_display_sink(NULL, 5, 1u << 7, NULL) != HDA_NO_DISPLAY) fail(16);
    if (bare_hda_amd_display_setup(NULL, 5, 2)) fail(17);
    if (bare_hda_amd_display_enabled(NULL, 5)) fail(18);

    /* 2. Authentic HDA ELD rev 2 HDMI sink + CEA-861-D InfoFrame checksum */
    for (unsigned i = 0; i < sizeof(g_eld); ++i) g_eld[i] = 0;
    g_sense = 0xC0000000u; /* Presence Detect + ELD Valid */
    g_eld[0] = 2u << 3;    /* ELD_Ver = 2 */
    g_eld[2] = 6;          /* Baseline_ELD_Len = 6 dwords (24 bytes -> total 28) */
    g_eld[4] = 4;          /* MNL = 4 */
    g_eld[5] = (1u << 4) | (0u << 2); /* 1 SAD, Conn_Type = HDMI (0) */
    g_eld[16] = 0x10; g_eld[17] = 0xAC; g_eld[18] = 0x34; g_eld[19] = 0x12; /* Monitor ID */
    /* SAD @ offset 20 + 4 = 24: LPCM (1<<3) | 2ch (1), 48kHz (4), 16-bit (1) */
    g_eld[24] = (1u << 3) | 1u;
    g_eld[25] = 4u;
    g_eld[26] = 1u;
    g_eld_len = 28;
    const uint8_t mon_ok[4] = {0x10, 0xAC, 0x34, 0x12};
    const uint8_t mon_bad[4] = {0x10, 0xAC, 0x34, 0x99};
    if (bare_hda_display_sink(mock_verb, 5, (1u << 7), mon_ok) != HDA_HDMI) fail(20);
    if (bare_hda_display_sink(mock_verb, 5, (1u << 7), mon_bad) != HDA_NO_DISPLAY) fail(21);
    g_eld[25] = 0; /* drop 48 kHz -> must reject */
    if (bare_hda_display_sink(mock_verb, 5, (1u << 7), mon_ok) != HDA_NO_DISPLAY) fail(22);
    g_eld[25] = 4u;
    g_eld[5] = (1u << 4) | (1u << 2); /* DisplayPort (1) */
    if (bare_hda_display_sink(mock_verb, 5, (1u << 24), mon_ok) != HDA_DISPLAYPORT) fail(23);

    /* 3. HDMI Audio InfoFrame CEA-861-D checksum verification */
    for (unsigned i = 0; i < sizeof(g_dip); ++i) g_dip[i] = 0xFF;
    g_dip_xmit = 0;
    if (!bare_hda_display_setup(mock_verb, 5, 2, HDA_HDMI)) fail(24);
    uint8_t sum = 0;
    for (unsigned i = 0; i < 14; ++i) sum += g_dip[i];
    if (g_dip[0] != 0x84 || g_dip[1] != 1 || g_dip[2] != 10 || sum != 0 || g_dip_xmit != 0xc0)
        fail(25);

    /* 4. AMD Radeon 0x1002aa01 rev 0x300 vendor verb path + sink index restore */
    if (!bare_hda_amd_display_codec(0x1002aa01u, 0x00000300u)) fail(30);
    if (bare_hda_amd_display_codec(0x1002aa01u, 0x00000200u)) fail(31);
    g_amd_speakers = 0x201u; /* DP + FL/FR */
    g_amd_desc = (1u << 16) | (4u << 8) | 1u; /* 16-bit, 48kHz, 2ch */
    g_amd_sink_idx = 7;
    g_amd_mfg = 0xAC10; g_amd_prod = 0x1234;
    if (bare_hda_amd_display_sink(mock_verb, 5, (1u << 24), mon_ok) != HDA_DISPLAYPORT) fail(32);
    if (g_amd_sink_idx != 7) fail(33); /* original sink index must be restored! */
    if (bare_hda_amd_display_sink(mock_verb, 5, (1u << 24), mon_bad) != HDA_NO_DISPLAY) fail(34);
    if (g_amd_sink_idx != 7) fail(35); /* restored even on mismatch! */
    g_pin_ctrl = 0x40;
    if (!bare_hda_amd_display_setup(mock_verb, 5, 2)) fail(36);
    if (!bare_hda_amd_display_enabled(mock_verb, 5)) fail(37);

    /* HDMI presence plus unknown impedance needs independent evidence. */
    g_sense = UINT32_MAX;
    g_amd_speakers = 0x101u;
    g_amd_desc = 0x04010401u;
    if (bare_hda_amd_display_sink(mock_verb, 3, 0x94, mon_ok) != HDA_HDMI) fail(50);
    if (bare_hda_amd_display_sink(mock_verb, 3, 0x94, mon_bad) != HDA_NO_DISPLAY) fail(51);
    g_amd_desc = UINT32_MAX;
    if (bare_hda_amd_display_present(mock_verb, 3)) fail(52);
    g_amd_desc = 0;
    if (bare_hda_amd_display_present(mock_verb, 3)) fail(53);
    g_amd_desc = 0x04010401u;
    g_amd_speakers = UINT32_MAX;
    if (bare_hda_amd_display_present(mock_verb, 3)) fail(54);
    g_amd_speakers = 0x101u;
    g_sense = 0x7fffffffu;
    if (bare_hda_amd_display_present(mock_verb, 3)) fail(55);
    g_sense = 0xc0000000u;

    static uint8_t cta[128] = {2, 3, 10, 0, 0x41, 1, 0x23, 9, 7, 7};
    if (!bare_hda_cta_stereo(cta)) fail(38);
    cta[7] = 8;
    if (bare_hda_cta_stereo(cta)) fail(39);
    cta[7] = 9; cta[8] = 3;
    if (bare_hda_cta_stereo(cta)) fail(40);
    cta[8] = 4; cta[9] = 6;
    if (bare_hda_cta_stereo(cta)) fail(41);
    cta[9] = 1; cta[2] = 9;
    if (bare_hda_cta_stereo(cta)) fail(42);
    cta[2] = 11; cta[10] = 0x3f;
    if (bare_hda_cta_stereo(cta)) fail(43);
    cta[2] = 128;
    if (bare_hda_cta_stereo(cta)) fail(44);
    ExitProcess(0);
}
