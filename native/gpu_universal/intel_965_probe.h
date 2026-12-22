/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INTEL_965_PROBE_H
#define FENIX86_INTEL_965_PROBE_H

#include "gpu_arch.h"
#include "intel_965.h"
#include "intel_965_batch.h"

enum {
    I965_PROBE_DWORDS = 22,
    I965_MAX_TARGET_PAGES = 1024,
    I965_PROBE_INDEX = 0x20,
    I965_PROBE_SENTINEL = 0x315aa5c3,
    I965_INSTPM = 0x20c0,
    I965_EIR = 0x20b0,
    I965_IPEIR = 0x2064
};

#include "intel_965_v2.h"

/* The command list is an immutable host snapshot. The target is a private
 * contiguous DMA allocation, never the guest framebuffer itself. */
typedef struct {
    const WgpuTextureTriangleCommand *list;
    unsigned count, width, height, pitch;
    const uint32_t *tile;
    const I965V2Layout *v2;
    bool resident_texture; /* textures and lookup unchanged since completion in this window */
    uint32_t tex_offset;   /* optional 4 KB-aligned external texture slot offset within dst (0 = default) */
} I965Draw;

typedef struct {
    uint32_t ring, src, dst, aperture, sequence, table;
    uint64_t ring_phys, src_phys, dst_phys, hws_phys;
    uint32_t bpp;
    enum { I965_BLT, I965_RECT, I965_TRIANGLE, I965_FLAT_BATCH, I965_DRAW } primitive;
    const I965Draw *draw;
} I965Probe;

/* The optional depth plane follows color and any external texture. */
static inline unsigned i965_depth_offset(const I965Draw *d)
{
    unsigned offset = (d->height*d->pitch+4095u) & ~4095u;
    unsigned tw = d->list->texture.width, th = d->list->texture.height;
    if (d->list->texture.pixel_bytes && !(tw <= 16 && th <= 16) &&
        i965_texture_side(tw) && i965_texture_side(th))
        offset += (tw * th * 2u + 4095u) & ~4095u;
    return offset;
}

static inline unsigned i965_target_pages(const I965Probe *p)
{
    if (p->primitive != I965_DRAW) return p->draw ? 0 : 1;
    const I965Draw *d = p->draw;
    if (d && d->v2)
        return p->bpp == 2 && !d->tile && !d->list ?
               i965_v2_span(d->v2,d->count)/4096 : 0;
    if (!d || !d->list || !d->count || d->count > WGPU_TEXTURE_BATCH_LARGE_MAX ||
        !d->width || d->width > 4096 || !d->height || d->height > 4096 ||
        (p->bpp != 2 && p->bpp != 4) || d->pitch < d->width * p->bpp ||
        d->pitch > 32764 || (d->pitch & 3)) return 0;
    unsigned pages = i965_depth_offset(d) >> 12;
    if (i965_uses_depth(d->list->triangle.flags)) {
        pages += (d->width*d->height*2u + 4095u) >> 12;
    }
    return pages <= I965_MAX_TARGET_PAGES ? pages : 0;
}

static inline bool i965_format_valid(const I965Probe *p)
{
    if (!i965_target_pages(p)) return false;
    return (p->primitive == I965_DRAW || p->primitive == I965_BLT || p->primitive == I965_RECT || p->primitive == I965_TRIANGLE ||
            p->primitive == I965_FLAT_BATCH) &&
           (p->bpp == 2 || p->bpp == 4);
}

static inline unsigned i965_tail(const I965Probe *p)
{
    if (p->primitive == I965_DRAW && p->draw->v2) return (i965_v2_stride(p->draw->v2,p->draw->count)*p->draw->count-2u)*4;
    if (p->primitive == I965_DRAW) return (54u + p->draw->count*8u) * 4;
    if (p->primitive == I965_FLAT_BATCH) return 246u * 4;
    return (p->primitive ? 62u : I965_PROBE_DWORDS) * 4;
}

/* This is a consistency check on caller-owned memory, not a way to acquire
 * GGTT slots. A firmware mapping to a scratch page is not a free slot. */
static inline bool i965_probe_mappings(const I965Probe *p, const volatile uint32_t *bar,
                                       uint32_t bytes)
{
    if (!p || !bar || bytes < I965_BAR_BYTES || !p->sequence || !i965_format_valid(p) ||
        !p->aperture ||
        (p->aperture & 4095u) || p->aperture > (256u << 20) ||
        bar[I965_PGETBL_CTL / 4] != p->table || bar[I965_PGTBL_ER / 4] ||
        /* INSTPM BLT disable parses commands without executing them. */
        (bar[I965_INSTPM / 4] & ((1u << 3) | (1u << 5))) ||
        bar[I965_EIR / 4] || bar[I965_IPEIR / 4])
        return false;
    const uint32_t va[] = {p->ring, p->src, p->dst};
    if (p->ring == p->src || p->ring == p->dst || p->src == p->dst)
        return false;
    const uint64_t phys[] = {p->ring_phys, p->src_phys, p->dst_phys, p->hws_phys};
    for (unsigned i = 0; i < 4; ++i) {
        if (!phys[i] || (phys[i] & 4095u) || phys[i] >= (UINT64_C(1) << 36))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (phys[i] == phys[j]) return false;
    }
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t off;
        if (!va[i] || (va[i] & 4095u) || va[i] >= p->aperture ||
            !i965_gtt_span(0x2a028086u, p->table, bytes, va[i] >> 12, 1, &off))
            return false;
        uint64_t decoded;
        const uint32_t pte = bar[off / 4];
        if ((pte & 7u) != 1 || !i965_page_address(pte, false, &decoded) || decoded != phys[i])
            return false;
    }
    unsigned pages = i965_target_pages(p);
    if (pages > 1) {
        uint32_t off;
        if (pages > (p->aperture - p->dst)/4096 ||
            !i965_gtt_span(0x2a028086u, p->table, bytes, p->dst >> 12, pages, &off))
            return false;
        for (unsigned i = 1; i < pages; ++i) {
            uint64_t decoded;
            uint32_t entry = bar[off/4+i];
            if ((entry & 7) != 1 || !i965_page_address(entry, false, &decoded) ||
                decoded != p->dst_phys + i*4096u || decoded == p->hws_phys ||
                decoded == p->src_phys || decoded == p->ring_phys)
                return false;
        }
    }
    uint64_t hws;
    return i965_page_address(bar[I965_HWS_PGA / 4], true, &hws) && hws == p->hws_phys;
}

/* Prepare commands/state into caller-provided ring/src/dst/hws buffers.
 * Does not check RING_CONTROL/HEAD/TAIL (used by continuous circular ring).
 * When clear_hws is false, HWS[0x20] is left intact for monotonic pipelining. */
static inline bool i965_probe_prepare_commands_ex(const I965Probe *p,
                                                  volatile uint32_t *ring, volatile uint32_t *src,
                                                  volatile uint32_t *dst, volatile uint32_t *hws,
                                                  bool clear_hws)
{
    if (!p || !ring || !src || !dst || !hws || ring == src || ring == dst || ring == hws ||
        src == dst || src == hws || dst == hws || !p->sequence || !i965_format_valid(p))
        return false;
    if (p->primitive) {
        if (clear_hws) hws[I965_PROBE_INDEX] = 0;
        i965_texture_prepare(p->src, p->dst, p->sequence, p->primitive != I965_RECT,
                             p->bpp, p->primitive == I965_DRAW, ring, src, dst);
        if (p->primitive == I965_DRAW) {
            const I965Draw *d = p->draw;
            if (d->v2) {
                if (!i965_v2_state(d->v2,p->src,p->dst,src,ring)) return false;
                i965_v2_commands(d->v2,d->count,p->dst,ring);
                return true;
            }
            if (!i965_batch_vertices(d->list, d->count, d->width, d->height, d->pitch,
                                     p->bpp, d->tile, p->src, src, ring))
                return false;
            if (i965_uses_depth(d->list->triangle.flags)) {
                /* D16 occupies the last pages of the private allocation. The
                 * transposed setup output places Z in URB row one. */
                unsigned cmp = (d->list->triangle.flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT;
                unsigned hw_cmp;
                if (!i965_depth_cmp_hw(cmp, &hw_cmp)) return false;
                unsigned depth_write = i965_writes_depth(d->list->triangle.flags) ? 1u : 0u;
                ring[11] = (1u<<29) | (GEN4_DEPTHFORMAT_D16_UNORM<<18) | (2*d->width-1);
                ring[12] = p->dst + i965_depth_offset(d);
                ring[13] = ((d->height-1u)<<19) | ((d->width-1u)<<6);
                src[192/4+1] |= 1u<<8;
                src[256/4+2] = (1u<<15) | (hw_cmp<<12) | (depth_write<<11);
            }
            if (d->tile && p->bpp == 4) {
                /* Keep SURFACEFORMAT_B8G8R8A8_UNORM (0x0C0) from intel_965_render.h:122.
                 * B8G8R8X8_UNORM (0x0E9) is NOT a valid Gen4 render target format (GM965 PRM
                 *). */
                if (!i965_alpha_pair(d->list))
                    src[576/4] = (src[576/4] & ~(511u << 18)) | (SURFACEFORMAT_B5G6R5_UNORM << 18);
            }
            if (!d->tile && i965_flat_alpha(&d->list->triangle)) {
                struct gen4_color_calc_state cc = {0};
                cc.cc4.cc_viewport_state_offset = 320/32;
                cc.cc3.blend_enable = 1;
                bool additive = (d->list->triangle.flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0;
                cc.cc6.src_blend_factor = 3;                          /* SRC_ALPHA */
                cc.cc6.dest_blend_factor = additive ? 1u : 0x13u;     /* ONE / INV_SRC_ALPHA */
                cc.cc6.clamp_post_alpha_blend = 1;
                cc.cc3.alpha_test = 1;
                cc.cc3.alpha_test_func = 5; /* GREATER */
                cc.cc3.alpha_test_format = 0; /* FLOAT32 */
                cc.cc7.alpha_ref.f = 0.0f;
                i965_state_write(src + 256/4, &cc, sizeof(cc));
                src[576/4] = (src[576/4] & ~(511u << 18)) | (SURFACEFORMAT_B8G8R8A8_UNORM << 18);
                src[576/4+3] = (16u * 4u - 1u) << 3;
            }
            if (d->tile && i965_alpha_pair(d->list)) {
                struct gen4_color_calc_state cc = {0};
                cc.cc4.cc_viewport_state_offset = 320/32;
                cc.cc3.blend_enable = 1;
                bool additive = (d->list->triangle.flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0;
                cc.cc6.src_blend_factor = 3;                          /* SRC_ALPHA */
                cc.cc6.dest_blend_factor = additive ? 1u : 0x13u;     /* ONE / INV_SRC_ALPHA */
                cc.cc6.clamp_post_alpha_blend = 1;
                if (i965_uses_depth(d->list->triangle.flags)) {
                    unsigned cmp = (d->list->triangle.flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT;
                    unsigned hw_cmp;
                    if (!i965_depth_cmp_hw(cmp, &hw_cmp)) return false;
                    cc.cc2.depth_test = 1;
                    cc.cc2.depth_test_function = hw_cmp;
                    cc.cc2.depth_write_enable = i965_writes_depth(d->list->triangle.flags) ? 1u : 0u;
                    cc.cc3.alpha_test = 1;
                    cc.cc3.alpha_test_func = 5; /* GREATER */
                    cc.cc3.alpha_test_format = 0; /* FLOAT32 */
                    cc.cc7.alpha_ref.f = 0.0f;
                    /* (g35vol4 5.10.6.9): with depth_test=1 and
                     * alpha_test=1 on Gen4, pass source depth in m10..m11 (MLEN=12) via
                     * program_uses_depth=1 (bit 20), early_depth_test=1 (bit 18), and
                     * dispatch_grf_start_reg=4 (shifting g3..g6 -> g4..g7). */
                    src[192/4 + 5] |= (1u << 18) | (1u << 20);
                    src[192/4 + 3] = (src[192/4 + 3] & ~15u) | 4u;
                    volatile uint32_t *ps = src + 1024/4;
                    unsigned end = 0;
                    for (unsigned k = 0; k < 48u; ++k) {
                        if (ps[k*4 + 3] == 0x85a04800u) { end = k; break; }
                    }
                    if (!(end && end + 2u <= 43u)) return false;
                    for (unsigned k = 4u; k < end; ++k) {
                        uint32_t opc = ps[k*4] & 127u;
                        if (opc != 0x31u) {
                            if (ps[k*4 + 2] >= 0x60u && ps[k*4 + 2] < 0xe0u) ps[k*4 + 2] += 0x20u;
                            if (ps[k*4 + 3] >= 0x60u && ps[k*4 + 3] < 0xe0u) ps[k*4 + 3] += 0x20u;
                        }
                    }
                    ps[(end + 2u)*4 + 0] = ps[end*4 + 0];
                    ps[(end + 2u)*4 + 1] = ps[end*4 + 1];
                    ps[(end + 2u)*4 + 2] = ps[end*4 + 2];
                    ps[(end + 2u)*4 + 3] = 0x85c04800u; /* MLEN = 12 (m0..m11) */
                    ps[end*4 + 0] = 0x00600201u; ps[end*4 + 1] = 0x214003beu;
                    ps[end*4 + 2] = 0x008d0040u; ps[end*4 + 3] = 0u; /* mov (8) m10, g2 (NoMask) */
                    ps[(end+1u)*4 + 0] = 0x00600201u; ps[(end+1u)*4 + 1] = 0x216003beu;
                    ps[(end+1u)*4 + 2] = 0x008d0060u; ps[(end+1u)*4 + 3] = 0u; /* mov (8) m11, g3 (NoMask) */
                }
                i965_state_write(src + 256/4, &cc, sizeof(cc));
                unsigned format = (d->list->texture.flags & WGPU_TEXTURE_ARGB4444) ?
                    SURFACEFORMAT_B4G4R4A4_UNORM :
                    (d->list->texture.flags & WGPU_TEXTURE_ARGB1555) ?
                    SURFACEFORMAT_B5G5R5A1_UNORM :
                    SURFACEFORMAT_B5G6R5_UNORM;
                src[576/4] = (src[576/4] & ~(511u << 18)) | (format << 18);
            }
            if (d->tile) {
                unsigned tw = d->list->texture.width, th = d->list->texture.height;
                if (tw > 16 || th > 16) {
                    unsigned offset = d->tex_offset ? d->tex_offset :
                        ((d->height * d->pitch + 4095u) & ~4095u);
                    /* dst may be a GGTT aperture alias. The source address
                     * comes exclusively from the validated private span. */
                    src[576/4+1] = p->dst + offset;
                }
                /* Always override dimensions and 16-bit texture pitch (bpp=4
                 * initializes TEX.ss3.pitch to 16*4-1 instead of 16*2-1). */
                src[576/4+2] = ((th - 1) << 19) | ((tw - 1) << 6);
                src[576/4+3] = (tw * 2 - 1) << 3;
            }
            return true;
        }
        return p->primitive != I965_FLAT_BATCH ||
               i965_flat_pattern(p->src, p->sequence, p->bpp, src, ring);
    }
    uint32_t cmd[I965_PROBE_DWORDS];
    if (bare_gpu_i965_blt_probe(0x2a028086u, p->src, p->dst, p->aperture,
                                p->sequence, p->bpp, cmd, I965_PROBE_DWORDS) != I965_PROBE_DWORDS)
        return false;
    hws[I965_PROBE_INDEX] = 0;
    for (unsigned i = 0; i < 1024; ++i) {
        ring[i] = i < I965_PROBE_DWORDS ? cmd[i] : 0;
        src[i] = I965_PROBE_SENTINEL;
        dst[i] = ~((uint32_t)I965_PROBE_SENTINEL);
    }
    return true;
}

static inline bool i965_probe_prepare_commands(const I965Probe *p,
                                               volatile uint32_t *ring, volatile uint32_t *src,
                                               volatile uint32_t *dst, volatile uint32_t *hws)
{
    return i965_probe_prepare_commands_ex(p, ring, src, dst, hws, true);
}

/* Prepare commands/state on already-validated, pinned GGTT mappings.
 * Caller must have verified idle engine and page bindings. */
static inline bool i965_probe_prepare_bound(const I965Probe *p, const volatile uint32_t *bar,
                                            volatile uint32_t *ring, volatile uint32_t *src,
                                            volatile uint32_t *dst, volatile uint32_t *hws)
{
    if (!bar || bar[I965_RING_CONTROL / 4] || bar[I965_RING_HEAD / 4] || bar[I965_RING_TAIL / 4])
        return false;
    return i965_probe_prepare_commands(p, ring, src, dst, hws);
}

/* Caller supplies freshly allocated, pinned pages before enabling the ring.
 * HWS dwords below 0x20 belong to the hardware. */
static inline bool i965_probe_prepare(const I965Probe *p, const volatile uint32_t *bar,
                                      uint32_t bytes, volatile uint32_t *ring,
                                      volatile uint32_t *src, volatile uint32_t *dst,
                                      volatile uint32_t *hws)
{
    if (!i965_probe_mappings(p, bar, bytes)) return false;
    return i965_probe_prepare_bound(p, bar, ring, src, dst, hws);
}

static inline bool i965_probe_pixels(const I965Probe *p, const volatile uint32_t *src,
                                     const volatile uint32_t *dst)
{
    if (!p || !src || !dst || !i965_format_valid(p) || !p->sequence) return false;
    if (p->primitive == I965_DRAW) return false; /* No reference image for runtime draws. */
    if (p->primitive) {
        bool batch = p->primitive == I965_FLAT_BATCH;
        unsigned offset = batch ? I965_PALETTE_BASE/4 : 512;
        unsigned words = batch ? 6*p->bpp : 64*p->bpp;
        for (unsigned i = 0; i < words; ++i)
            if (src[offset+i] != i965_texture_word(i, p->sequence, p->bpp)) return false;
        /* Include the unused half-page in RGB565. A write to either
         * half of a boundary dword must preserve its uncovered neighbour. */
        const unsigned lanes = 4 / p->bpp;
        for (unsigned i = 0; i < 1024; ++i) {
            uint32_t expected = 0xcea55a3cu;
            for (unsigned lane = 0; lane < lanes; ++lane) {
                unsigned pixel = i*lanes + lane, x = pixel % 32, y = pixel / 32;
                unsigned sample;
                if (batch) {
                    if (x < 4 || x >= 28 || y < 7 || y >= 25) continue;
                    x -= 4;
                    y -= 7;
                    sample = (y/6)*8 + (x/6)*2 + (x%6 >= y%6);
                } else {
                    if (x < 8 || x >= 24 || y < 8 || y >= 24 ||
                        (p->primitive == I965_TRIANGLE && x >= y)) continue;
                    sample = (y-8)*16+x-8;
                }
                uint32_t c = i965_texel(sample, p->sequence);
                if (lanes == 1) expected = c;
                else expected = (expected & ~(65535u << (16*lane))) |
                                ((c & 65535u) << (16*lane));
            }
            if (dst[i] != expected) return false;
        }
        return true;
    }
    uint32_t color = 0xff000000u | ((p->sequence * 0x9e3779u) & 0xffffffu);
    if (p->bpp == 2) color = (color & 65535u) * 65537u;
    for (unsigned i = 0; i < 1024; ++i) {
        unsigned x = i % 32, y = i / 32;
        bool a = x >= 4 && x < 20 && y >= 4 && y < 20;
        bool b = x >= 8 && x < 24 && y >= 8 && y < 24;
        if (src[i] != (a ? color : I965_PROBE_SENTINEL) ||
            dst[i] != (b ? color : ~((uint32_t)I965_PROBE_SENTINEL)))
            return false;
    }
    return true;
}

/* One submission from offset zero, with no wrap. After stopping the ring,
 * the caller must separately verify quiescence before releasing mappings. */
static inline bool i965_probe_complete(const I965Probe *p, const volatile uint32_t *bar,
                                       uint32_t bytes, const volatile uint32_t *src,
                                       const volatile uint32_t *dst, const volatile uint32_t *hws)
{
    if (!src || !dst || !hws || !i965_probe_mappings(p, bar, bytes) ||
        bar[I965_RING_START / 4] != p->ring || bar[I965_RING_CONTROL / 4] != 1 ||
        bar[I965_RING_HEAD / 4] != i965_tail(p) ||
        bar[I965_RING_TAIL / 4] != i965_tail(p) ||
        hws[I965_PROBE_INDEX] != p->sequence)
        return false;
    if (p->primitive != I965_DRAW && !i965_probe_pixels(p, src, dst)) return false;
    return i965_probe_mappings(p, bar, bytes) && hws[I965_PROBE_INDEX] == p->sequence;
}
#endif
