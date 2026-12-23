/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GP107_AUDIO_H
#define FENIX86_GP107_AUDIO_H

/* Publish only the stereo stream format used by the mixer. Require
 * a matching CTA descriptor in the firmware's active monitor EDID. */
static bool gp107_stereo_eld(const uint8_t *edid, unsigned bytes, uint8_t *eld)
{
    if (!edid || bytes < 256 || edid[0] || edid[7] || !(edid[20] & 128) || !edid[126])
        return false;
    for (unsigned i = 1; i < 7; ++i)
        if (edid[i] != 255) return false;
    for (unsigned block = 0; block < 2; ++block) {
        unsigned sum = 0;
        for (unsigned i = 0; i < 128; ++i) sum += edid[128 * block + i];
        if (sum & 255) return false;
    }
    const uint8_t *cta = edid + 128;
    if (cta[0] != 2 || cta[1] < 3 || cta[2] < 4 || cta[2] > 127) return false;
    bool stereo = false;
    for (unsigned i = 4; i < cta[2];) {
        unsigned tag = cta[i++], len = tag & 31;
        if (len > cta[2] - i) return false;
        if (tag >> 5 == 1) {
            if (!len || len % 3) return false;
            for (unsigned n = i; n < i + len; n += 3)
                if ((cta[n] >> 3) == 1 && (cta[n] & 7) && (cta[n+1] & 4) && (cta[n+2] & 1))
                    stereo = true;
        }
        i += len;
    }
    if (!stereo) return false;
    for (unsigned i = 0; i < 24; ++i) eld[i] = 0;
    eld[0] = 2 << 3;
    eld[2] = 5;
    eld[4] = 3 << 5;
    eld[5] = 1 << 4;
    eld[7] = 1;
    for (unsigned i = 0; i < 4; ++i) eld[16+i] = edid[8+i];
    eld[20] = 9;
    eld[21] = 4;
    eld[22] = 1;
    return true;
}

/* The firmware already drives HDMI. Do not guess a sink for a cloned
 * display or reconfigure a DP, DVI or inactive output. */
static bool gp107_publish_hdmi(const uint8_t *edid, unsigned bytes)
{
    uint8_t eld[24];
    if (!gp107_stereo_eld(edid, bytes, eld)) return false;
    unsigned outputs = (mmio_r32(0x612004) >> 8) & 255;
    unsigned audio = mmio_r32(0x08a15c);
    if (audio == 0xffffffffu || !outputs || outputs == 255) return false;
    if (!(audio & 0x40000000u)) {
        audio = mmio_r32(0x10ebb0);
        if (audio == 0xffffffffu) return false;
        audio >>= 8;
    }
    unsigned selected = 8, head = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (!(outputs & (1u << i))) continue;
        unsigned ctrl = mmio_r32(0x640200 + 32*i), heads = ctrl & 15;
        if (!heads) continue;
        unsigned protocol = (ctrl >> 8) & 15;
        if (selected != 8 || (heads & (heads - 1)) || !(audio & (1u << i)) ||
            (protocol != 1 && protocol != 2)) return false;
        selected = i;
        while ((heads >> head) != 1) ++head;
    }
    if (selected >= 6) return false;
    unsigned hdmi = mmio_r32(0x616798 + head*2048);
    if (hdmi == 0xffffffffu || !(hdmi & 0x40000000u)) return false;
    unsigned device = 0x616548 + head*2048;
    unsigned status = 0x10ec10 + selected*48 + head*4;
    unsigned old = mmio_r32(status), entry = mmio_r32(device);
    if ((old & 0x80000003u) || entry == 0xffffffffu) return false;
    mmio_w32(device, (entry & ~0x70u) | (head << 4));
    mmio_w32(status, old | 0x80000001u);
    for (unsigned i = 0; i < 96; ++i)
        mmio_w32(status-16, (i << 8) | (i < sizeof(eld) ? eld[i] : 0));
    mmio_w32(status, old | 0x80000003u);
    return (mmio_r32(status) & 3) == 3;
}
#endif
