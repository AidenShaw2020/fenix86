/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../display_gm965.h"
#include <assert.h>

static uint32_t regs[I965_BAR_BYTES / 4];
#define R(x) regs[(x) / 4]
static bool bound, bad_edid, stall;
static unsigned board;
unsigned bare_display_i945_edid(uintptr_t base, BareI945Output output, uint8_t edid[256])
{
    assert(base == (uintptr_t)regs && output == BARE_I945_LVDS);
    const uint8_t first[] = {0, 255, 255, 255, 255, 255, 255, 0};
    const uint8_t mode[] = {0x12, 0x1b, 0, 128, 0x50, 32, 20, 0x30, 24, 32, 0x44, 0};
    for (unsigned i = 0; i < sizeof(first); i++)
        edid[i] = first[i];
    for (unsigned i = 0; i < sizeof(mode); i++)
        edid[54 + i] = mode[i];
    edid[18] = 1;
    edid[19] = 4;
    edid[20] = 128;
    for (unsigned i = 0; i < 127; i++)
        edid[127] -= edid[i];
    if (bad_edid)
        edid[127]++;
    return 128;
}
static uint64_t ticks;

uint64_t bare_time_us(void)
{
    ticks += 100;
    if (R(0x71008) == 0x80000000u && !stall)
        R(0x71008) = 0xc0000000;
    if (R(0x71008) == 0xc0000000u)
        R(0x61200) = R(0x61204) & 1 ? 0xc0000008 : 0x40000000;
    if (R(0x70008) == 0x80000000u)
        R(0x70008) |= 0x40000000u;
    R(0x61110) &= ~8u;
    return ticks;
}

uint32_t bare_pci_read(BarePci dev, unsigned offset)
{
    assert(dev.address == 0x80001000u);
    switch (offset) {
    case 0:
        return 0x2a028086u;
    case 0x2c:
        return board;
    case 4:
        return 2;
    case 0x18:
        return 0xd0000000;
    default:
        return 0;
    }
}

uintptr_t bare_pci_mmio32(BarePci dev, unsigned offset, unsigned size)
{
    assert(dev.address == 0x80001000u && offset == 16 && size == sizeof(regs));
    return (uintptr_t)regs;
}

void bare_mirror_shared(const BareFramebuffer *fb, bool (*route)(int), bool (*connected)(void))
{
    assert(fb && route == gm965_route && connected == gm965_connected);
    bound = true;
}

int main(void)
{
    BareFramebuffer fb = {.width = 1024,
                          .height = 768,
                          .stride_bytes = 4096,
                          .format = BARE_PIXELS_BGRX,
                          .span = {.base = 0xd0000000}};
    R(0x61100) = 0x40008c00;
    R(0x61180) = 0xc2308300;
    R(0x61200) = 0xc0000008;
    R(0x61204) = 3;
    R(0x61250) = 0xe0000000;
    R(0x61254) = 0x98765432;
    R(0x61000) = 0x57f04ff;
    R(0x6100c) = 0x333031f;
    R(0x71008) = 0xc0000000;
    R(0x6101c) = 0x3ff02ff;
    R(0x71180) = 0x99000000;
    R(0x71188) = 4096;
    R(0x6018) = 0x98026a00;
    R(0x6048) = 0x31005;
    R(0x7119c) = 4096;
    assert(!gm965_bind(&fb) && !bound && !R(0x6014));
    R(0x7119c) = 0;
    assert(gm965_bind(&fb) && bound);
    assert(!gm965_route(OUTPUT_SECONDARY) && R(0x61254) == 0x98765432);
    R(0x61114) = 0x300;
    bare_time_us(); /* Complete the asynchronous load detection. */
    assert(gm965_route(OUTPUT_MIRROR) && R(0x61100) == 0x80000000);
    assert(gm965_route(OUTPUT_SECONDARY) && R(0x61254) == 0x98760000);
    R(0x61114) = 0;
    assert(!gm965_connected());
    assert(gm965_route(OUTPUT_PRIMARY) && R(0x61254) == 0x98765432 && R(0x61100) == 0xc00);
    R(0x61114) = 0x300;
    R(0x7019c) = 4096;
    assert(!gm965_route(OUTPUT_SECONDARY) && R(0x61254) == 0x98765432);
    for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
        regs[i] = 0;
    bound = false;
    R(0x61100) = 0x80000000;
    R(0x61180) = 0x42300300;
    R(0x70008) = 0xc0000000;
    R(0x6001c) = 0x3ff02ff;
    R(0x70180) = 0x98000000;
    R(0x70188) = 4096;
    R(0x61204) = 2;
    R(0x71180) = 0x1000000;
    R(0x6101c) = 0x27f01df;
    R(0x6018) = 0x4800c00;
    R(0x6020) = 0x303;
    R(0x6048) = R(0x604c) = 0x31108;
    R(0x61250) = 0xc0000000;
    R(0x61254) = 0x98765432;
    R(0x61208) = R(0x6120c) = 0xfa09c4;
    R(0x61210) = 0x410903;
    assert(!gm965_bind(&fb) && !bound);
    board = 0x20b517aa;
    bad_edid = true;
    assert(!gm965_bind(&fb) && !bound && R(0x61204) == 2);
    bad_edid = false;
    stall = true;
    assert(!gm965_bind(&fb) && !bound && ticks >= 1000000);
    assert(R(0x61204) == 2 && R(0x61180) == 0x42300300 && R(0x61254) == 0x98765432 && !R(0x61000));
    stall = false;
    assert(gm965_bind(&fb) && bound && R(0x61204) == 3 && R(0x61100) == 0x80000000);
    return 0;
}
