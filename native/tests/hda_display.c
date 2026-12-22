/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Firmware test for display audio protocol handling with a scripted codec. */
#include "hda_display.h"
#include "x86.h"
#include <stddef.h>

enum { PIN = 5, CONVERTER = 3, HDMI = 1 << 7, DP = 1 << 24 };
static uint8_t eld[32] = {
    [0] = 2 << 3, [2] = 7, [4] = 4, [5] = 1 << 4,
    [16] = 0x44, [17] = 0x22, [18] = 0x6d, [19] = 0xb8,
    [24] = 0x09, [25] = 4, [26] = 1,
};
static uint32_t sense = UINT32_C(0xc0000000);
static unsigned slot, byte, capacity = 32, short_eld;
static bool channels, digital, transmitting, disabled, reject_byte;
static uint8_t packet[32];

int memcmp(const void *first, const void *second, size_t size)
{
    const uint8_t *a = first, *b = second;
    while (size--) {
        if (*a != *b)
            return *a - *b;
        ++a;
        ++b;
    }
    return 0;
}

static bool command(unsigned node, unsigned verb, unsigned data, uint32_t *result)
{
    if (result && node == PIN) {
        if (verb == 0xf09 && !data)
            *result = sense;
        else if (verb == 0xf2e && data == 8)
            *result = short_eld ? short_eld : sizeof(eld);
        else if (verb == 0xf2e && !data)
            *result = capacity;
        else if (verb == 0xf2f && data < sizeof(eld))
            *result = UINT32_C(0x80000000) | eld[data];
        else
            return false;
        return true;
    }
    if (node == CONVERTER && disabled && data == 1) {
        if (verb == 0x72d)
            return channels = true;
        if (verb == 0x70d && channels)
            return digital = true;
    }
    if (node != PIN)
        return false;
    if (verb == 0x730 && !data)
        return true;
    if (verb == 0x732 && !data)
        return disabled = true;
    if (verb == 0x734 && digital && slot < 8 && data == ((slot < 2 ? slot : 15) << 4 | slot)) {
        ++slot;
        return true;
    }
    if (verb == 0x731 && slot == 8 && byte < sizeof(packet) && !reject_byte) {
        packet[byte++] = (uint8_t)data;
        return true;
    }
    if (verb == 0x732 && data == 0xc0 && byte == capacity)
        return transmitting = true;
    return false;
}

static void reset_writes(void)
{
    slot = byte = 0;
    channels = digital = transmitting = disabled = false;
}

static bool verify(void)
{
    const uint8_t identity[] = {0x44, 0x22, 0x6d, 0xb8};
    const uint8_t incorrect[] = {0x44, 0x22, 0x0a, 0xb8};
    const uint8_t hdmi[32] = {0x84, 1, 10, 0x70, 1};
    const uint8_t dp[32] = {0x84, 0x1b, 0x44, 1};
    if (bare_hda_display_sink(command, PIN, HDMI | DP, identity) != HDA_HDMI ||
        bare_hda_display_sink(command, PIN, HDMI | DP, incorrect) != HDA_NO_DISPLAY ||
        !bare_hda_display_setup(command, PIN, CONVERTER, HDA_HDMI) ||
        !transmitting || memcmp(packet, hdmi, sizeof(packet)))
        return false;
    reset_writes();
    eld[5] |= 1 << 2;
    if (bare_hda_display_sink(command, PIN, HDMI | DP, identity) != HDA_DISPLAYPORT ||
        bare_hda_display_sink(command, PIN, HDMI, NULL) != HDA_NO_DISPLAY ||
        !bare_hda_display_setup(command, PIN, CONVERTER, HDA_DISPLAYPORT) ||
        !transmitting || memcmp(packet, dp, sizeof(packet)))
        return false;
    eld[25] = 2;
    if (bare_hda_display_sink(command, PIN, DP, NULL) != HDA_NO_DISPLAY)
        return false;
    eld[25] = 4;
    sense = UINT32_C(0x80000000);
    if (bare_hda_display_sink(command, PIN, DP, NULL) != HDA_NO_DISPLAY)
        return false;
    sense = UINT32_C(0xc0000000);
    short_eld = 25;
    if (bare_hda_display_sink(command, PIN, DP, NULL) != HDA_NO_DISPLAY)
        return false;
    reset_writes();
    capacity = 13;
    if (bare_hda_display_setup(command, PIN, CONVERTER, HDA_DISPLAYPORT) || disabled)
        return false;
    capacity = 32;
    reject_byte = true;
    return !bare_hda_display_setup(command, PIN, CONVERTER, HDA_DISPLAYPORT) && !transmitting;
}

unsigned fixture(void)
{
    bool ok = verify();
    out8(0x3fb, 3);
    for (const char *p = ok ? "HDA display protocol OK\n" : "HDA display protocol failed\n"; *p; ++p) {
        while (!(in8(0x3fd) & 32))
            cpu_pause();
        out8(0x3f8, (uint8_t)*p);
    }
    return ok ? 0 : 1;
}
