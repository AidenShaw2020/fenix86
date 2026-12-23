/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_SHADER_H
#define FENIX_GP107_SHADER_H

/* Pascal B. Shader header is 80 bytes, entry PC must be 128-byte aligned.
 * The program region starts on a page boundary. */
enum { GP107_VP = 0x30, GP107_FP = 0x830, GP107_SP_WORDS = 36 };

static void gp107_bundle(uint32_t *dst, uint64_t ctrl, uint64_t x, uint64_t y, uint64_t z)
{
    const uint64_t data[4] = {ctrl, x, y, z};
    for (unsigned i = 0; i < 4; ++i) {
        dst[2*i] = (uint32_t)data[i];
        dst[2*i+1] = (uint32_t)(data[i] >> 32);
    }
}

static uint64_t gp107_linear(unsigned r)
{
    return 0xe000000000000000ull | (7ull << 47) | (255ull << 39) |
           ((0x80ull + 4*r) << 28) | (255ull << 20) | 0x7ff00u | r;
}

/* Source attributes 0 and 1: clip position and RGBA, both float4. */
static bool gp107_color_programs(uint32_t *page, size_t words)
{
    if (!page || words < GP107_FP/4 + GP107_SP_WORDS)
        return false;
    uint32_t *vs = page + GP107_VP/4, *ps = page + GP107_FP/4;
    for (unsigned i = 0; i < 20; ++i)
        vs[i] = ps[i] = 0;
    vs[0] = 0x20461;
    vs[4] = 0xff000;
    vs[6] = 0xff;
    vs[13] = 0xff000;
    ps[0] = 0x21462;
    ps[5] = 0x80000000;
    ps[6] = 0xff;
    ps[18] = 15;

    const uint64_t nop = 0x50b0000000070f00ull, done = 0xe30000000007000full;
    const uint64_t load = 0xefd800000007ff00ull | (3ull << 47) | (255ull << 39);
    const uint64_t store = 0xeff000000007ff00ull | (3ull << 47) | (255ull << 39);
    const uint64_t stall = 0x7efull, wr0 = 0x70full, wait0 = stall | 0x800ull;
    gp107_bundle(vs+20, wr0 | (wait0 << 21) | (wr0 << 42),
                 load | (0x80ull << 20), store | (0x70ull << 20), load | (0x90ull << 20) | 4);
    gp107_bundle(vs+28, wait0 | (stall << 21) | (stall << 42),
                 store | (0x80ull << 20) | 4, done, nop);
    gp107_bundle(ps+20, wr0 | ((wr0+32) << 21) | ((wr0+64) << 42),
                 gp107_linear(0), gp107_linear(1), gp107_linear(2));
    gp107_bundle(ps+28, (wr0+96) | ((stall | 0x7800ull) << 21) | (stall << 42),
                 gp107_linear(3), done, nop);
    return true;
}
#endif
