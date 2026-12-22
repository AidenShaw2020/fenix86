/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../gpu_universal/intel_965_probe.h"
#include <assert.h>
#include <string.h>

enum { PCI = 0x2a028086u, SRC = 0x100000, DST = 0x200000, END = 0x201000 };

int main(void)
{
    uint32_t stream[24] = {0};
    const uint32_t expected[] = {
        0x54300004, 0x03f00080, 4, 0x100014, SRC + 512, 0xfff519da,
        0x02000000, 0,
        0x54f00006, 0x03cc0080, 8, 0x100018, DST + 1024, 4, 128, SRC + 512,
        0x02000000, 0, 0x10800001, 128, 42, 0
    };
    for (unsigned i = 0; i < 22; ++i)
        assert(!bare_gpu_i965_blt_probe(PCI, SRC, DST, END, 42, 4, stream, i));
    assert(!bare_gpu_i965_blt_probe(PCI + 1, SRC, DST, END, 42, 4, stream, 22));
    assert(!bare_gpu_i965_blt_probe(PCI, DST, DST, END, 42, 4, stream, 22));
    assert(!bare_gpu_i965_blt_probe(PCI, SRC, DST, DST, 42, 4, stream, 22));
    assert(!bare_gpu_i965_blt_probe(PCI, SRC + 4, DST, END, 42, 4, stream, 22));
    assert(!bare_gpu_i965_blt_probe(PCI, SRC, DST, END, 0, 4, stream, 22));
    assert(!bare_gpu_i965_blt_probe(PCI, SRC, DST, END, 42, 4, NULL, 22));
    for (unsigned i = 0; i < 24; ++i) assert(!stream[i]);
    assert(bare_gpu_i965_blt_probe(PCI, SRC, DST, END, 42, 4, stream, 22) == 22);
    assert(!memcmp(stream, expected, sizeof(expected)) && !stream[22] && !stream[23]);

    /* Decode both rectangles independently into guarded 32 x 32 surfaces. */
    uint32_t a[1024] = {0}, b[1024] = {0};
    for (unsigned i = 0; i <= 8; i += 8) {
        const uint32_t *cmd = stream + i;
        unsigned pitch = (cmd[1] & 65535) / 4;
        for (unsigned y = 0; y < (cmd[3] >> 16); ++y) {
            for (unsigned x = cmd[2]; x < (cmd[3] & 65535); ++x) {
                unsigned d = (cmd[4] % 4096) / 4 + y * pitch + x;
                assert(d < 1024);
                if (i == 0) a[d] = cmd[5];
                else {
                    unsigned s = (cmd[7] % 4096) / 4 + y * cmd[6] / 4 + cmd[5] + x - cmd[2];
                    assert(s < 1024);
                    b[d] = a[s];
                }
            }
        }
    }
    for (unsigned i = 0; i < 1024; ++i) {
        unsigned x = i % 32, y = i / 32;
        assert(a[i] == (x >= 4 && x < 20 && y >= 4 && y < 20 ? 0xfff519dau : 0));
        assert(b[i] == (x >= 8 && x < 24 && y >= 8 && y < 24 ? 0xfff519dau : 0));
    }
    static uint32_t bar[I965_BAR_BYTES/4], ring[1024], src[1024], dst[1024], hws[1024];
    I965Probe p = {.bpp = 4, .ring = 0x300000, .src = SRC, .dst = DST, .aperture = 1u << 27,
                   .sequence = 42, .table = 0x80000001u, .ring_phys = 0x400000,
                   .src_phys = 0x500000, .dst_phys = 0x600000, .hws_phys = 0x700000};
    bar[I965_PGETBL_CTL / 4] = p.table;
    bar[I965_HWS_PGA / 4] = 0x700000;
    bar[I965_GTT_OFFSET / 4 + 0x100] = 0x500001;
    bar[I965_GTT_OFFSET / 4 + 0x200] = 0x600001;
    bar[I965_GTT_OFFSET / 4 + 0x300] = 0x400001;
    hws[0] = 1;
    hws[32] = 42;
    assert(!i965_probe_prepare(&p, bar, sizeof(bar), ring, dst, dst, hws));
    bar[I965_RING_HEAD / 4] = 8;
    assert(!i965_probe_prepare(&p, bar, sizeof(bar), ring, src, dst, hws));
    assert(hws[32] == 42 && !src[0] && !dst[0]);
    bar[I965_RING_HEAD / 4] = 0;
    assert(i965_probe_prepare(&p, bar, sizeof(bar), ring, src, dst, hws));
    assert(hws[0] == 1 && !hws[32] && !memcmp(ring, expected, sizeof(expected)));
    bar[I965_RING_START / 4] = p.ring;
    bar[I965_RING_CONTROL / 4] = 1;
    bar[I965_RING_TAIL / 4] = 88;
    bar[I965_RING_HEAD / 4] = 88;
    for (unsigned i = 0; i < 1024; ++i) {
        if (a[i]) src[i] = a[i];
        if (b[i]) dst[i] = b[i];
    }
#define COMPLETE() i965_probe_complete(&p, bar, sizeof(bar), src, dst, hws)
    assert(!COMPLETE());
    hws[32] = 42;
    assert(COMPLETE());
    bar[I965_INSTPM / 4] = 8;
    assert(!COMPLETE());
    bar[I965_INSTPM / 4] = 0;
    const unsigned faults[] = {I965_RING_HEAD/4, I965_RING_TAIL/4, I965_RING_CONTROL/4,
        I965_RING_START/4, I965_EIR/4, I965_IPEIR/4, I965_PGTBL_ER/4, I965_PGETBL_CTL/4,
        I965_HWS_PGA/4, I965_GTT_OFFSET/4+0x100, I965_GTT_OFFSET/4+0x200, I965_GTT_OFFSET/4+0x300};
    for (unsigned i = 0; i < sizeof(faults)/sizeof(faults[0]); ++i) {
        bar[faults[i]] ^= 4096;
        assert(!COMPLETE());
        bar[faults[i]] ^= 4096;
    }
    for (unsigned i = 0; i < 1024; ++i) {
        src[i] ^= 1;
        assert(!COMPLETE());
        src[i] ^= 1;
        dst[i] ^= 1;
        assert(!COMPLETE());
        dst[i] ^= 1;
    }
    assert(COMPLETE());
    p.bpp = 2;
    assert(!COMPLETE());
    assert(!bare_gpu_i965_blt_probe(PCI, SRC, DST, END, 42, 3, stream, 22));
    assert(bare_gpu_i965_blt_probe(PCI, SRC, DST, END, 42, 2, stream, 22) == 22);
    assert(stream[0] == 0x54100004 && stream[1] == 0x01f00080 && stream[2] == 8);
    assert(stream[3] == 0x100028 && stream[5] == 0x19da19da);
    assert(stream[8] == 0x54d00006 && stream[9] == 0x01cc0080 && stream[10] == 16);
    assert(stream[11] == 0x100030 && stream[13] == 8);
    for (unsigned i = 0; i < 1024; ++i) {
        if (a[i]) src[i] = 0x19da19da;
        if (b[i]) dst[i] = 0x19da19da;
    }
    assert(COMPLETE());
    dst[264] ^= 0x10000;
    assert(!COMPLETE());
    /* Independent decode of the GM965 render stream. No hardware simulation. */
    bar[I965_RING_START / 4] = bar[I965_RING_CONTROL / 4] = 0;
    bar[I965_RING_HEAD / 4] = bar[I965_RING_TAIL / 4] = 0;
    p.primitive = I965_RECT;
    p.bpp = 3;
    assert(!i965_probe_prepare(&p, bar, sizeof(bar), ring, src, dst, hws));
    p.bpp = 4;
    assert(i965_probe_prepare(&p, bar, sizeof(bar), ring, src, dst, hws));
    assert(i965_tail(&p) == 248 && !hws[32]);
    assert(ring[1] == 0x61040000 && ring[2] == 0x61010004);
    assert(ring[3] == (SRC|1) && ring[4] == ring[3]);
    assert(ring[10] == 0x79050003 && ring[17] == 0x001f001f);
    assert(ring[19] == 0x78010004 && ring[24] == 448);
    assert(ring[25] == 0x78090003 && ring[30] == 0x78000005);
    assert(ring[40] == 0x60002f01 && ring[45] == 0x78080003);
    assert(ring[46] == 12 && ring[47] == SRC+640 && ring[48] == 2);
    assert(ring[50] == 0x7b003c04 && ring[51] == 3 && ring[53] == 1);
    assert(ring[56] == 0x02000000 && ring[58] == 0x10800001);
    assert(ring[59] == 128 && ring[60] == 42 && !ring[61] && !ring[62]);
    assert(src[112] == 512 && src[113] == 576);
    assert(src[129] == DST && src[145] == SRC+2048);
    assert(src[130] == ((31u<<19)|(31u<<6)) && src[131] == (127u<<3));
    assert(src[146] == ((15u<<19)|(15u<<6)) && src[147] == (63u<<3));
    assert((src[32]&~63u) == 768 && (src[48]&~63u) == 1024);
    assert(src[160] == 0x180018 && src[163] == 0x180008 && src[166] == 0x80008);
    bar[I965_RING_START / 4] = p.ring;
    bar[I965_RING_CONTROL / 4] = 1;
    bar[I965_RING_HEAD / 4] = bar[I965_RING_TAIL / 4] = 248;
    hws[32] = 42;
    assert(!COMPLETE());
    for (unsigned i = 0; i < 256; ++i)
        dst[264 + i%16 + 32*(i/16)] = src[512+i];
    assert(COMPLETE());
    for (unsigned i = 0; i < 1024; ++i) {
        dst[i] ^= 0x80;
        assert(!COMPLETE());
        dst[i] ^= 0x80;
    }
    src[512] ^= 1;
    assert(!COMPLETE());
    src[512] ^= 1;
    p.primitive = I965_TRIANGLE;
    assert(!COMPLETE());
    i965_texture_prepare(SRC, DST, 42, true, 4, false, ring, src, dst);
    assert(ring[50] == 0x7b001004);
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < y; ++x)
            dst[264 + y*32 + x] = src[512 + y*16 + x];
    assert(COMPLETE());
    dst[264] = src[512];
    assert(!COMPLETE());
    p.bpp = 2;
    i965_texture_prepare(SRC, DST, 42, true, 2, false, ring, src, dst);
    assert(((src[128] >> 18) & 511) == 256 && ((src[144] >> 18) & 511) == 256);
    assert(src[131] == (63u << 3) && src[147] == (31u << 3));
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < y; ++x) {
            unsigned off = (8+y)*16 + 4 + x/2;
            uint32_t mask = (x&1) ? 0xffff0000u : 0xffffu;
            dst[off] = (dst[off] & ~mask) | (src[512+y*8+x/2] & mask);
        }
    assert(COMPLETE());
    for (unsigned i = 0; i < 2048; ++i) {
        dst[i/2] ^= 1u << (16*(i&1));
        assert(!COMPLETE());
        dst[i/2] ^= 1u << (16*(i&1));
    }
    p.primitive = I965_FLAT_BATCH;
    for (unsigned bytes = 2; bytes <= 4; bytes += 2) {
        p.bpp = bytes;
        bar[I965_RING_START/4] = bar[I965_RING_CONTROL/4] = 0;
        bar[I965_RING_HEAD/4] = bar[I965_RING_TAIL/4] = 0;
        assert(i965_probe_prepare(&p, bar, sizeof(bar), ring, src, dst, hws));
        assert(src[192] == 0x00600040 && src[195] == 0x00694060);
        assert(src[209] == 0x20001fbc && src[211] == 0x8640c800);
        assert(ring[48] == 71);
        for (unsigned i = 0; i < 24; ++i) {
            assert(ring[50+i*8] == 0x7b001004 && ring[51+i*8] == 3);
            assert(ring[52+i*8] == 3*i && ring[56+i*8] == 0x02000000);
        }
        assert(ring[242] == 0x10800001 && ring[244] == 42 && i965_tail(&p) == 984);
        assert(ring[46] == 16 && ring[47] == SRC+0x640 && src[145] == SRC+I965_PALETTE_BASE);
        for (unsigned j = 0; j < 72; ++j) {
            float v[4];
            memcpy(v, &src[0x640/4+j*4], 16);
            assert(v[2] == (j/3%16 + 0.5f)/16 && v[3] == (j/48 + 0.5f)/16);
            assert(v[0] == 4.25f + 6*(j/6%4 + (j%6 == 0 || j%6 >= 4)));
            assert(v[1] == 7.25f + 6*(j/24 + (j%6 <= 1 || j%6 == 5)));
        }
        assert(!i965_probe_pixels(&p, src, dst));
        for (unsigned tile = 0; tile < 12; ++tile) {
            for (unsigned y = 0; y < 6; ++y) for (unsigned x = 0; x < 6; ++x) {
                unsigned k = tile*2 + (x >= y);
                unsigned pixel = (7 + tile/4*6 + y)*32 + 4 + tile%4*6 + x;
                memcpy((uint8_t*)dst + pixel*bytes, (uint8_t*)src + I965_PALETTE_BASE + k*bytes, bytes);
            }
        }
        assert(i965_probe_pixels(&p, src, dst));
        dst[7*8*bytes + bytes] ^= 1;
        assert(!i965_probe_pixels(&p, src, dst));
    }
    WgpuTextureTriangleCommand list[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        list[i].triangle.width = list[i].triangle.height = 32;
        list[i].triangle.color_pitch = 64;
        list[i].triangle.pixel_bytes = 2;
    }
#define FLAT(n) i965_batch_vertices(list, n, 32, 32, 64, 2, NULL, SRC, src, ring)
    ring[51] = 0xdead;
    assert(!FLAT(25) && !FLAT(0));
    list[1].triangle.flags = WGPU_TRIANGLE_DEPTH_TEST;
    assert(!FLAT(2));
    list[1].triangle.flags = 0;
    list[1].triangle.vertices[2].x = 513;
    assert(!FLAT(2));
    list[1].triangle.vertices[2].x = 512;
    list[1].texture.vertices[2].q = 1;
    assert(!FLAT(2) && ring[51] == 0xdead);
    list[1].texture.vertices[2].q = 0;
    assert(FLAT(2) && ring[51] == 3 && ring[60] == 3);
#undef FLAT
#undef COMPLETE
    return 0;
}
