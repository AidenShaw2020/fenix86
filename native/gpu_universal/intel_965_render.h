/* SPDX-License-Identifier: GPL-3.0-or-later */
/* GM965 render-ring qualification. Gen4 EU binaries and command layout
 * derived from IGT lib/rendercopy_gen4.c. See efi/platform/igt/COPYING.
 * The state, vertex stream and texture share one private GGTT page. */
#ifndef FENIX86_INTEL_965_RENDER_H
#define FENIX86_INTEL_965_RENDER_H
#include "../../efi/platform/igt/gen4_render.h"
#include "../../efi/platform/igt/surfaceformat.h"

static const uint32_t gen4_sf_kernel_nomask[][4] = {
	{ 0x00400031, 0x20c01fbd, 0x0069002c, 0x01110001 },
	{ 0x00600001, 0x206003be, 0x00690060, 0x00000000 },
	{ 0x00600040, 0x20e077bd, 0x00690080, 0x006940a0 },
	{ 0x00600041, 0x202077be, 0x008d00e0, 0x000000c0 },
	{ 0x00600040, 0x20e077bd, 0x006900a0, 0x00694060 },
	{ 0x00600041, 0x204077be, 0x008d00e0, 0x000000c8 },
	{ 0x00600031, 0x20001fbc, 0x008d0000, 0x8640c800 },
};

static const uint32_t gen4_ps_kernel_nomask_affine[][4] = {
	{ 0x00800040, 0x23c06d29, 0x00480028, 0x10101010 },
	{ 0x00800040, 0x23806d29, 0x0048002a, 0x11001100 },
	{ 0x00802040, 0x2100753d, 0x008d03c0, 0x00004020 },
	{ 0x00802040, 0x2140753d, 0x008d0380, 0x00004024 },
	{ 0x00802059, 0x200077bc, 0x00000060, 0x008d0100 },
	{ 0x00802048, 0x204077be, 0x00000064, 0x008d0140 },
	{ 0x00802059, 0x200077bc, 0x00000070, 0x008d0100 },
	{ 0x00802048, 0x208077be, 0x00000074, 0x008d0140 },
	{ 0x00600201, 0x20200022, 0x008d0000, 0x00000000 },
	{ 0x00000201, 0x20280062, 0x00000000, 0x00000000 },
	{ 0x01800031, 0x21801d09, 0x008d0000, 0x02580001 },
	{ 0x00600001, 0x204003be, 0x008d0180, 0x00000000 },
	{ 0x00601001, 0x20c003be, 0x008d01a0, 0x00000000 },
	{ 0x00600001, 0x206003be, 0x008d01c0, 0x00000000 },
	{ 0x00601001, 0x20e003be, 0x008d01e0, 0x00000000 },
	{ 0x00600001, 0x208003be, 0x008d0200, 0x00000000 },
	{ 0x00601001, 0x210003be, 0x008d0220, 0x00000000 },
	{ 0x00600001, 0x20a003be, 0x008d0240, 0x00000000 },
	{ 0x00601001, 0x212003be, 0x008d0260, 0x00000000 },
	{ 0x00600201, 0x202003be, 0x008d0020, 0x00000000 },
	{ 0x00800031, 0x20001d28, 0x008d0000, 0x85a04800 },
};

static inline void i965_state_write(volatile uint32_t *dst, const void *src, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i += 4) {
        uint32_t word;
        __builtin_memcpy(&word, (const uint8_t *)src + i, 4);
        dst[i / 4] = word;
    }
}

static inline uint32_t i965_texel(unsigned index, uint32_t seq)
{
    return 0xff000000u | ((index * 0x10371u + seq * 0x9367u) & 0xffffffu);
}

static inline uint32_t i965_texture_word(unsigned index, uint32_t seq, unsigned bpp)
{
    if (bpp == 4) return i965_texel(index, seq);
    return (i965_texel(index*2, seq) & 65535u) | (i965_texel(index*2+1, seq) << 16);
}

/* Caller checked the page bindings and engine ownership. Only immutable
 * commands are emitted. No guest-supplied pointers or shader code. */
static inline void i965_texture_prepare(uint32_t state, uint32_t target, uint32_t seq, bool triangle,
                                        unsigned bpp, bool preserve_target,
                                        volatile uint32_t *ring, volatile uint32_t *s,
                                        volatile uint32_t *dst)
{
    enum { VS = 64, SF = 128, WM = 192, CC = 256, VP = 320, SAMPLER = 384,
           BT = 448, RT = 512, TEX = 576, VERT = 640, SETUP = 768, PIXEL = 1024,
           IMAGE = 2048 };
    for (unsigned i = 0; i < 1024; ++i) {
        ring[i] = 0;
        s[i] = 0;
        if (!preserve_target) dst[i] = 0xcea55a3cu;
    }
    if (!preserve_target) {
        for (unsigned i = 0; i < 64*bpp; ++i)
            s[IMAGE / 4 + i] = i965_texture_word(i, seq, bpp);
    }

    struct gen4_vs_state vs = {0};
    vs.vs4.nr_urb_entries = 32;
    vs.vs6.vert_cache_disable = 1;
    struct gen4_sf_state sf = {0};
    sf.sf0.kernel_start_pointer = SETUP / 64;
    sf.sf3.urb_entry_read_length = 1;
    sf.sf3.urb_entry_read_offset = 1;
    sf.sf3.dispatch_grf_start_reg = 3;
    sf.sf4.max_threads = 23;
    sf.sf4.urb_entry_allocation_size = 1;
    sf.sf4.nr_urb_entries = 64;
    sf.sf6.cull_mode = GEN4_CULLMODE_NONE;
    sf.sf6.dest_org_vbias = sf.sf6.dest_org_hbias = 8;
    struct gen4_wm_state wm = {0};
    wm.wm0.kernel_start_pointer = PIXEL / 64;
    wm.wm0.grf_reg_count = 1;
    wm.wm1.binding_table_entry_count = 2;
    wm.wm3.dispatch_grf_start_reg = 3;
    wm.wm3.urb_entry_read_length = 2;
    wm.wm4.sampler_state_pointer = SAMPLER / 32;
    wm.wm4.sampler_count = 1;
    wm.wm5.max_threads = 31;
    wm.wm5.thread_dispatch_enable = 1;
    wm.wm5.enable_16_pix = 1;
    wm.wm5.early_depth_test = 1;
    struct gen4_sampler_state sampler = {0};
    sampler.ss0.lod_preclamp = GEN4_LOD_PRECLAMP_OGL;
    sampler.ss0.border_color_mode = GEN4_BORDER_COLOR_MODE_LEGACY;
    sampler.ss1.s_wrap_mode = sampler.ss1.t_wrap_mode = sampler.ss1.r_wrap_mode = GEN4_TEXCOORDMODE_CLAMP_BORDER;
    struct gen4_color_calc_state cc = {0};
    cc.cc4.cc_viewport_state_offset = VP / 32;
    s[VP/4] = 0xff7fffffu;
    s[VP/4+1] = 0x7f7fffffu;
    s[BT/4] = RT;
    s[BT/4+1] = TEX;
    for (unsigned i = 0; i < 2; ++i) {
        struct gen4_surface_state surf = {0};
        surf.ss0.surface_type = SURFACE_2D;
        surf.ss0.surface_format = bpp == 4 ? SURFACEFORMAT_B8G8R8A8_UNORM :
                                              SURFACEFORMAT_B5G6R5_UNORM;
        surf.ss0.color_blend = 1;
        surf.ss1.base_addr = i ? state + IMAGE : target;
        surf.ss2.width = surf.ss2.height = i ? 15 : 31;
        surf.ss3.pitch = (i ? 16 : 32) * bpp - 1;
        i965_state_write(s + (i ? TEX : RT)/4, &surf, sizeof(surf));
    }
    const uint32_t vertices[] = {
        0x00180018, 0x3f800000, 0x3f800000,
        0x00180008, 0, 0x3f800000,
        0x00080008, 0, 0
    };
#define I965_STATE(at, obj) i965_state_write(s + (at)/4, &(obj), sizeof(obj))
    I965_STATE(VS, vs);
    I965_STATE(SF, sf);
    I965_STATE(WM, wm);
    I965_STATE(CC, cc);
    I965_STATE(SAMPLER, sampler);
    I965_STATE(VERT, vertices);
    I965_STATE(SETUP, gen4_sf_kernel_nomask);
    I965_STATE(PIXEL, gen4_ps_kernel_nomask_affine);
#undef I965_STATE
    const uint32_t cmd[] = {
        4u << 23, GEN4_PIPELINE_SELECT, /* MI_FLUSH (bit 0 MBZ on Gen4/965) */
        GEN4_STATE_BASE_ADDRESS | 4, state | 1, state | 1, 0, 1, 0,
        GEN4_STATE_SIP, 0,
        GEN4_3DSTATE_DEPTH_BUFFER | 3, (7u << 29) | (1u << 18), 0, 0, 0,
        GEN4_3DSTATE_DRAWING_RECTANGLE | 2, 0, 0x001f001f, 0,
        GEN4_3DSTATE_BINDING_TABLE_POINTERS | 4, 0, 0, 0, 0, BT,
        GEN4_3DSTATE_VERTEX_ELEMENTS | 3,
        GEN4_VE0_VALID | (SURFACEFORMAT_R16G16_SSCALED << 16), 0x11330004,
        GEN4_VE0_VALID | (SURFACEFORMAT_R32G32_FLOAT << 16) | 4, 0x11220008,
        GEN4_3DSTATE_PIPELINED_POINTERS | 5, VS, 0, 0, SF, WM, CC,
        0, 0, 0, /* align URB fence */
        GEN4_URB_FENCE | UF0_CS_REALLOC | UF0_SF_REALLOC | UF0_CLIP_REALLOC |
            UF0_GS_REALLOC | UF0_VS_REALLOC | 1,
        (32u << 20) | (32u << 10) | 32u, (160u << 20) | 160u,
        GEN4_CS_URB_STATE, 0,
        GEN4_3DSTATE_VERTEX_BUFFERS | 3, 12, state + VERT, 2, 0,
        GEN4_3DPRIMITIVE | ((triangle ? _3DPRIM_TRILIST : _3DPRIM_RECTLIST) << 10) | 4, 3, 0, 1, 0, 0,
        4u << 23, 0, (0x21u << 23) | 1, 128, seq, 0 /* MI_FLUSH */
    };
    _Static_assert(sizeof(cmd) == 62 * 4, "GM965 render ring length");
    i965_state_write(ring, cmd, sizeof(cmd));
}
#endif
