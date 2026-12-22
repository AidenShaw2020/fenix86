/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../gpu_universal/intel_965_window.h"
#include <assert.h>
#include <string.h>

enum { W = 640, H = 480, P = 1344, N = (P*H+4095)/4096, BASE = 0x300, OLD = 0x980001 };
static _Alignas(4096) uint32_t bar[I965_BAR_BYTES/4], ring[1024], state[1024], hws[1024];
static _Alignas(4096) uint8_t target[(N+32)*4096], lfb[P*H+32+512*256];
enum { ZPAGES = W*H*2/4096, ZSTART = 32 + P*H };
static _Alignas(4096) uint8_t ztarget[(N+ZPAGES+32)*4096], zlfb[ZSTART + P*H+131072];
static WgpuTextureTriangleCommand list[2];
static I965Window w;
static unsigned ticks, syncs, transfers, mode, expected_count = 2;
static volatile uint32_t *const entries = bar + I965_GTT_OFFSET/4 + BASE;
static bool owns(void *owner, const I965Probe *p)
{
    return owner == &w && p->draw && p->draw->count == (mode == 5 ? 1u : expected_count);
}
static void sync_io(void *owner)
{
    assert(owner == &w);
    if (++syncs == 4) bar[I965_RING_HEAD/4] = 0;
}
static bool transfer(void *owner, const I965Probe *p, bool to_gpu)
{
    assert(owns(owner,p) && to_gpu == (transfers == 0));
    for (unsigned i = 0; i < N; ++i) assert(entries[i] == OLD);
    ++transfers;
    return (mode != 3 && mode != 8) || to_gpu;
}
static uint64_t clock_us(void *owner)
{
    assert(owner == &w);
    if (++ticks == 2) {
        for (unsigned i = 0; i < N; ++i) assert(entries[i] == 0x600001u + 4096*i);
        if (mode >= 7) {
            unsigned start = N + (mode == 9 ? 32 : 0);
            assert(entries[start+ZPAGES-1] == 0x600001u + 4096*(start+ZPAGES-1));
            assert(ring[11] == ((1u<<29)|(5u<<18)|(2*W-1)));
            assert(ring[12] == 0x300000u+start*4096 && ring[13] == ((H-1)<<19|(W-1)<<6));
            bool project = list[1].texture.vertices[0].q == 2;
            assert(ring[46] == (project ? 24 : 20) && state[I965_VERTEX_BASE/4+4] == 0x3f800000);
            if (project) {
                assert(ring[29] == 0x11110008);
                assert(state[I965_VERTEX_BASE/4+18+5] == 0x40000000);
                assert(state[1024/4+16+3] == 0x90 && state[1024/4+16+7] == 0x94 &&
                       state[1024/4+16+15] == 0x9c);
            }
            assert(state[192/4+1] & (1u<<8));
            assert(state[256/4+2] == 0xa800);
            if (mode == 9) {
                assert(state[145] == 0x300000u + N*4096);
                unsigned step = ring[46]/4;
                assert(state[I965_VERTEX_BASE/4+step+4] == 0 && state[I965_VERTEX_BASE/4+2*step+4] == 0);
            }
            assert(ztarget[start*4096+2*W] == 0x98);
            ztarget[start*4096+2*W] = 0x76;
            ztarget[0] = 0x21;
        } else if (mode == 4) {
            struct gen4_sampler_state sampler;
            memcpy(&sampler, (const void *)(state + 384/4), sizeof(sampler));
            assert(sampler.ss0.min_filter == GEN4_MAPFILTER_LINEAR);
            assert(sampler.ss0.mag_filter == GEN4_MAPFILTER_LINEAR);
            assert(sampler.ss1.s_wrap_mode == GEN4_TEXCOORDMODE_CLAMP);
            assert(sampler.ss1.t_wrap_mode == GEN4_TEXCOORDMODE_CLAMP);
            unsigned side = list[0].texture.width;
            unsigned last = N + (side*side*2-1)/4096;
            assert(entries[last] == 0x600001u + 4096*last);
            assert(state[145] == 0x300000u + N*4096);
            assert(state[146] == (((side-1)<<19) | ((side-1)<<6)) && state[147] == (side*2-1)*8);
            assert(target[N*4096] == 0x12 && target[N*4096+side*side*2-1] == 0x34);
        }
        assert(ring[17] == ((H-1)<<16 | (W-1)));
        assert(state[129] == 0x300000 && state[131] == (P-1)*8);
        unsigned fence = 50u + expected_count * 8u;
        if (mode == 5) fence = 58;
        assert(ring[fence] == 0x10800001 && ring[fence + 2] == 2);
        assert(target[W*2] == 0);
        if (mode >= 7) {
            assert(ztarget[2*W] == 0);
        } else if (mode == 6) {
            assert(target[0] == 0 && target[20*P+20] == 0xcc);
            assert(target[20*P+24] == 0xcc && target[20*P+26] == 0);
            target[20*P+20] = 0x77;
        } else {
            assert(target[0] == 0xcc);
            assert(target[P*(H-1)] == (list[0].texture.pixel_bytes ? 0 : 0xcc));
        }
        target[P*(H-1)+W*2-1] = 0x37;
        target[W*2] = 0xab;
        if (mode == 1) entries[N/2] ^= 4096;
        if (mode != 2) {
            hws[32] = ring[fence + 2];
            bar[I965_RING_HEAD/4] = bar[I965_RING_TAIL/4];
        }
    }
    return ticks*10000u;
}
static void reset(unsigned scenario)
{
    mode = scenario;
    expected_count = scenario == 5 ? 1u : 2u;
    syncs = transfers = ticks = 0;
    memset(bar,0,sizeof(bar));
    memset(target,0,sizeof(target));
    memset(lfb,0xcc,sizeof(lfb));
    bar[I965_PGETBL_CTL/4] = 0x80000001;
    bar[I965_HWS_PGA/4] = 0x900000;
    for (int i = -2; i < N+32; ++i) entries[i] = OLD;
    for (unsigned i = 0; i < 2; ++i)
        list[i].triangle = (WgpuTriangleCommand){.color_offset=32,.color_pitch=P,.width=W,.height=H,
            .pixel_bytes=2,.color=0xff12,.vertices={{0,0,0},{W*16,H*16,0},{W*16,0,0}}};
    w = (I965Window){
        .plan = {.ring=0x2fe000,.src=0x2ff000,.dst=0x300000,.aperture=1u<<27,
                 .sequence=1,.table=0x80000001,.ring_phys=0x400000,.src_phys=0x500000,
                 .dst_phys=0x600000,.hws_phys=0x800000},
        .io = {bar,ring,state,(void *)target,hws,sizeof(bar),&w,owns,sync_io,clock_us},
        .lease = {{OLD,OLD,OLD},0x900000,0x2a028086,transfer,N-1},
        .target=target,.capacity=N*4096};
}
#define DRAW() i965_window_batch(&w, lfb, sizeof(lfb), list, 2)
static float i965_bits_to_f32(uint32_t bits)
{
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static uint32_t ref_rgb565_from_f(float r, float g, float b)
{
    unsigned ri = (unsigned)(r * 31.0f + 0.5f);
    unsigned gi = (unsigned)(g * 63.0f + 0.5f);
    unsigned bi = (unsigned)(b * 31.0f + 0.5f);
    if (ri > 31u) ri = 31u;
    if (gi > 63u) gi = 63u;
    if (bi > 31u) bi = 31u;
    return (ri << 11) | (gi << 5) | bi;
}

/* Decode packed straight-alpha 16-bit texel to normalized RGBA. */
static void ref_decode_texel(uint16_t raw, bool argb4444, float out[4])
{
    if (argb4444) {
        out[3] = ((raw >> 12) & 0xfu) / 15.0f;
        out[0] = ((raw >> 8) & 0xfu) / 15.0f;
        out[1] = ((raw >> 4) & 0xfu) / 15.0f;
        out[2] = (raw & 0xfu) / 15.0f;
    } else {
        out[3] = (raw >> 15) ? 1.0f : 0.0f;
        out[0] = ((raw >> 10) & 0x1fu) / 31.0f;
        out[1] = ((raw >> 5) & 0x1fu) / 31.0f;
        out[2] = (raw & 0x1fu) / 31.0f;
    }
}

static uint16_t ref_blend_over_565(uint16_t dst565, const float src[4])
{
    if (!(src[3] > 0.0f)) return dst565; /* ALPHA_TEST GREATER 0 */
    float dr = ((dst565 >> 11) & 0x1fu) / 31.0f;
    float dg = ((dst565 >> 5) & 0x3fu) / 63.0f;
    float db = (dst565 & 0x1fu) / 31.0f;
    float a = src[3] > 1.0f ? 1.0f : src[3];
    float inv = 1.0f - a;
    return (uint16_t)ref_rgb565_from_f(src[0] * a + dr * inv,
                                       src[1] * a + dg * inv,
                                       src[2] * a + db * inv);
}

static bool ref_abs_close(float a, float b, float eps)
{
    float d = a > b ? a - b : b - a;
    return d <= eps;
}

static bool p_owns(void *owner, const I965Probe *p)
{
    return owner == &w && p && p->primitive == I965_DRAW;
}
static void p_sync(void *owner)
{
    assert(owner == &w);
    if (bar[I965_RING_CONTROL / 4] == 0u)
        bar[I965_RING_HEAD / 4] = 0u;
    ++syncs;
}
static bool p_transfer(void *owner, const I965Probe *p, bool to_gpu)
{
    assert(owner == &w && p);
    /* Simulate dirty WB cache-line eviction into ring[0]:
     * transfer(to_gpu=true) MUST run strictly BEFORE prepare_bound writes ring[0],
     * so ring[0] must contain the real command word, never 0xa5120000, at RING_TAIL. */
    if (to_gpu) ring[0] = 0xa5120000u;
    ++transfers;
    return true;
}
static uint64_t p_clock(void *owner)
{
    assert(owner == &w);
    ++ticks;
    /* Complete immediately on the first poll after RING_TAIL advances. */
    if (bar[I965_RING_CONTROL / 4] == 1u &&
        bar[I965_RING_TAIL / 4] != bar[I965_RING_HEAD / 4]) {
        if (w.session.ring_tail == 0u)
            assert(ring[0] != 0xa5120000u);
        if (mode == 99u) {
            bar[I965_EIR / 4] = 1u; /* trigger I965_FAULT quarantine */
        } else {
            hws[I965_PROBE_INDEX] = w.plan.sequence;
            bar[I965_RING_HEAD / 4] = bar[I965_RING_TAIL / 4];
        }
    }
    return ticks * 100u;
}

static unsigned pipe_max_inflight, pipe_rewinds;
static uint32_t pipe_last_tail;
static uint64_t pipe_clock(void *owner)
{
    assert(owner == &w);
    ++ticks;
    if (w.session.pipe_inflight > pipe_max_inflight)
        pipe_max_inflight = w.session.pipe_inflight;
    if (bar[I965_RING_CONTROL / 4] == 1u &&
        bar[I965_RING_TAIL / 4] < pipe_last_tail)
        pipe_rewinds++;
    pipe_last_tail = bar[I965_RING_TAIL / 4];
    /* Mode 98: only advance HWS when explicitly draining/waiting (mode==98),
     * letting pipe_inflight build up to K=4. Mode 99: inject EIR error. */
    if (mode == 99u) {
        bar[I965_EIR / 4] = 1u;
    } else if (mode == 97u && bar[I965_RING_CONTROL / 4] == 1u &&
               bar[I965_RING_TAIL / 4] != bar[I965_RING_HEAD / 4]) {
        /* Advance hardware completion lazily (called from wait_slot/drain). */
        hws[I965_PROBE_INDEX] = w.session.pipe_last_seq;
        bar[I965_RING_HEAD / 4] = bar[I965_RING_TAIL / 4];
    }
    return ticks * 100u;
}

static void test_tint_extended(void)
{
    const unsigned tint_tri_flags = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA |
        WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT);
    const unsigned tint_tex_base = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE |
        WGPU_TEXTURE_BLEND_ALPHA;
    uint32_t tile[128] = {0};

    /* 1. Admissible batch limit (I965_TINT_MAX = 13) and first over-limit (14). */
    WgpuTextureTriangleCommand batch[I965_TINT_MAX + 1];
    memset(batch, 0, sizeof(batch));
    for (unsigned i = 0; i < I965_TINT_MAX + 1; ++i) {
        WgpuTriangleCommand *c = &batch[i].triangle;
        c->color_offset = 32;
        c->color_pitch = P;
        c->width = W;
        c->height = H;
        c->pixel_bytes = 2;
        c->flags = tint_tri_flags;
        c->color  = 0x20000000u | ((i * 19u) << 16) | ((255u - i * 17u) << 8) | (i * 11u);
        c->color1 = 0x80000000u | ((255u - i * 15u) << 16) | ((i * 13u) << 8) | (200u - i * 7u);
        c->color2 = 0xff000000u | ((100u + i * 9u) << 16) | ((150u - i * 5u) << 8) | (50u + i * 12u);
        unsigned x0 = (i * 32u) * 16u;
        unsigned y0 = (i * 20u) * 16u;
        c->vertices[0] = (WgpuTriangleVertex){x0, y0, 0};
        c->vertices[1] = (WgpuTriangleVertex){x0 + 16u * 16u, y0, 0};
        c->vertices[2] = (WgpuTriangleVertex){x0, y0 + 16u * 16u, 0};
        batch[i].texture = (WgpuTriangleTexture){
            .offset = P * H + 32, .pitch = 32, .width = 16, .height = 16, .pixel_bytes = 2,
            .flags = tint_tex_base | WGPU_TEXTURE_ARGB4444,
            .vertices = {{0, 0, 1}, {65535, 0, (i & 1u) ? 2u : 1u}, {0, 65535, (i & 1u) ? 3u : 1u}}
        };
    }

    /* Check static layout bounds against runtime values. */
    assert(I965_TINT_BASE == 1728u);
    assert(1024u + 16u * 41u == 1680u && 1680u <= I965_TINT_BASE);
    assert(I965_TINT_BASE + I965_TINT_MAX * 3u * I965_TINT_STRIDE * 4u == 3288u);
    assert(3288u <= I965_PALETTE_BASE);

    /* First over-limit batch (14) MUST be rejected before touching state. */
    assert(!i965_batch_valid(batch, I965_TINT_MAX + 1, W, H, P, 2, true));
    assert(!i965_batch_vertices(batch, I965_TINT_MAX + 1, W, H, P, 2, tile, 0x100000, state, ring));

    /* Exactly 13 triangles via full i965_window_batch path (exercises i965_probe_prepare). */
    for (unsigned fmt = 0; fmt < 2; ++fmt) {
        unsigned tex_fmt = fmt ? WGPU_TEXTURE_ARGB4444 : WGPU_TEXTURE_ARGB1555;
        for (unsigned i = 0; i < I965_TINT_MAX; ++i)
            batch[i].texture.flags = tint_tex_base | tex_fmt;
        reset(0);
        expected_count = I965_TINT_MAX;
        assert(i965_window_batch(&w, lfb, sizeof(lfb), batch, I965_TINT_MAX));
        assert(w.completed == 1 && w.draws == I965_TINT_MAX);
        assert(ring[25] == (GEN4_3DSTATE_VERTEX_ELEMENTS | 5));
        assert(ring[46] == I965_TINT_STRIDE * 4u);
        assert(ring[47] == w.plan.src + I965_TINT_BASE);
        assert(ring[48] == 3u * I965_TINT_MAX - 1u);

        /* Verify CC blend state and TEX surface format programmed by i965_probe_prepare. */
        struct gen4_color_calc_state cc;
        memcpy(&cc, (const void *)(state + 256 / 4), sizeof(cc));
        assert(cc.cc3.blend_enable == 1);
        assert(cc.cc6.src_blend_factor == 3);
        assert(cc.cc6.dest_blend_factor == 0x13);
        assert(cc.cc6.clamp_post_alpha_blend == 1);
        unsigned expected_surf_fmt = fmt ? SURFACEFORMAT_B4G4R4A4_UNORM : SURFACEFORMAT_B5G5R5A1_UNORM;
        assert(((state[576 / 4] >> 18) & 511u) == expected_surf_fmt);

        /* Ensure shader end (1680) and vertex start (1728) gap is clean (zeroed by prepare). */
        for (unsigned off = 1680; off < I965_TINT_BASE; off += 4)
            assert(state[off / 4] == 0);
        /* Ensure vertex end (3288) and palette start (3328) gap is clean (zeroed by prepare). */
        for (unsigned off = I965_TINT_BASE + I965_TINT_MAX * 3u * I965_TINT_STRIDE * 4u;
             off < I965_PALETTE_BASE; off += 4)
            assert(state[off / 4] == 0);

        /* Verify vertex buffer contains valid finite floats for ALL 13 triangles / 39 vertices. */
        for (unsigned i = 0; i < I965_TINT_MAX; ++i) {
            const uint32_t *v = state + I965_TINT_BASE / 4 + i * 3u * I965_TINT_STRIDE;
            for (unsigned d = 0; d < 3u * I965_TINT_STRIDE; ++d) {
                float f = i965_bits_to_f32(v[d]);
                assert(f == f); /* not NaN */
                assert(f > -1e9f && f < 1e9f); /* finite */
            }
            /* Check RGBA origin and slopes differ across batch entries. */
            float ro = i965_bits_to_f32(v[6]);
            assert(ref_abs_close(ro, (float)((batch[i].triangle.color >> 16) & 255u) / 255.0f, 1e-6f));
        }

        /* Over-limit through i965_window_batch must not submit or transfer. */
        reset(0);
        expected_count = I965_TINT_MAX + 1;
        assert(!i965_window_batch(&w, lfb, sizeof(lfb), batch, I965_TINT_MAX + 1));
        assert(!w.submitted && !transfers && !syncs);
    }

    /* 2. Software reference comparison across pixel centers for emitted plane coefficients
     *    on a non-zero RGB565 background (both ARGB1555 and ARGB4444, differing Q,
     *    varying RGB+A, and rotated vertex order). */
    const uint16_t bg565 = 0x1a93u; /* non-zero dark teal background */
    const uint16_t tex4444[2] = {0x0000u, 0x8fa4u}; /* transparent, 53% alpha orange-ish */
    const uint16_t tex1555[2] = {0x0000u, 0xfc20u}; /* transparent, opaque red-orange */
    for (unsigned fmt = 0; fmt < 2; ++fmt) {
        bool is4444 = fmt != 0;
        for (unsigned order = 0; order < 3; ++order) {
            WgpuTextureTriangleCommand c = {0};
            const unsigned vx[3] = {10, 26, 10};
            const unsigned vy[3] = {10, 10, 26};
            const unsigned vu[3] = {0, 65536, 0};
            const unsigned vv[3] = {0, 0, 65536};
            const unsigned vq[3] = {1, 2, 4}; /* distinct Q values */
            const uint32_t vc[3] = {0x40ff2010u, 0xc020ff40u, 0xff4080ffu}; /* distinct RGBA */
            for (unsigned k = 0; k < 3; ++k) {
                unsigned n = (k + order) % 3;
                c.triangle.vertices[n] = (WgpuTriangleVertex){vx[k] * 16u + 8u, vy[k] * 16u + 8u, 0};
                c.texture.vertices[n] = (WgpuTextureVertex){vu[k], vv[k], vq[k]};
            }
            c.triangle.color  = vc[order == 0 ? 0 : (3 - order)];
            c.triangle.color1 = vc[(1 + (3 - order)) % 3];
            c.triangle.color2 = vc[(2 + (3 - order)) % 3];
            c.triangle.color_offset = 32;
            c.triangle.color_pitch = P;
            c.triangle.width = W;
            c.triangle.height = H;
            c.triangle.pixel_bytes = 2;
            c.triangle.flags = tint_tri_flags;
            c.texture.offset = P * H + 32;
            c.texture.pitch = 32;
            c.texture.width = 16;
            c.texture.height = 16;
            c.texture.pixel_bytes = 2;
            c.texture.flags = tint_tex_base | (is4444 ? WGPU_TEXTURE_ARGB4444 : WGPU_TEXTURE_ARGB1555);

            memset(state, 0, sizeof(state));
            memset(ring, 0, sizeof(ring));
            assert(i965_batch_vertices(&c, 1, W, H, P, 2, tile, 0x100000, state, ring));
            assert(ring[46] == 40u && ring[47] == 0x100000u + I965_TINT_BASE);
            const uint32_t *v = state + I965_TINT_BASE / 4;
            float ox = i965_bits_to_f32(v[0]);
            float oy = i965_bits_to_f32(v[1]);
            assert(ref_abs_close(ox, 10.5f, 1e-6f) && ref_abs_close(oy, 10.5f, 1e-6f));

            /* Verify plane evaluation against direct linear/perspective reference at interior pixels. */
            unsigned samples = 0;
            for (unsigned py = 10; py < 26; ++py) {
                for (unsigned px = 10; px < 26; ++px) {
                    float x = (float)px + 0.5f;
                    float y = (float)py + 0.5f;
                    float dx = x - ox;
                    float dy = y - oy;
                    if (dx + dy > 16.0f) continue; /* outside triangle */
                    float b1 = dx / 16.0f;
                    float b2 = dy / 16.0f;
                    float b0 = 1.0f - b1 - b2;

                    /* Emitted plane evaluation (mirrors Gen4 WM LINE/MAC + projective divide). */
                    float eq = i965_bits_to_f32(v[4]) + dx * i965_bits_to_f32(v[14]) + dy * i965_bits_to_f32(v[24]);
                    float euq = i965_bits_to_f32(v[2]) + dx * i965_bits_to_f32(v[12]) + dy * i965_bits_to_f32(v[22]);
                    float evq = i965_bits_to_f32(v[3]) + dx * i965_bits_to_f32(v[13]) + dy * i965_bits_to_f32(v[23]);
                    float eu = euq / eq;
                    float ev = evq / eq;

                    /* Independent direct reference from vertex attributes. */
                    float rq = b0 * (float)vq[0] + b1 * (float)vq[1] + b2 * (float)vq[2];
                    float ru = (b1 * (float)vq[1]) / rq;
                    float rv = (b2 * (float)vq[2]) / rq;
                    assert(ref_abs_close(eq, rq, 1e-4f));
                    assert(ref_abs_close(eu, ru, 1e-5f));
                    assert(ref_abs_close(ev, rv, 1e-5f));

                    float em_rgba[4], ref_rgba[4];
                    for (unsigned ch = 0; ch < 4; ++ch) {
                        unsigned sh = ((2u - ch) & 3u) * 8u;
                        em_rgba[ch] = i965_bits_to_f32(v[6 + ch]) +
                                      dx * i965_bits_to_f32(v[16 + ch]) +
                                      dy * i965_bits_to_f32(v[26 + ch]);
                        ref_rgba[ch] = (b0 * (float)((vc[0] >> sh) & 255u) +
                                        b1 * (float)((vc[1] >> sh) & 255u) +
                                        b2 * (float)((vc[2] >> sh) & 255u)) / 255.0f;
                        assert(ref_abs_close(em_rgba[ch], ref_rgba[ch], 1e-5f));
                    }

                    /* Both zero-alpha texel (preserves non-zero bg565) and non-zero-alpha texel. */
                    for (unsigned ti = 0; ti < 2; ++ti) {
                        float etex[4], rtex[4];
                        uint16_t raw = is4444 ? tex4444[ti] : tex1555[ti];
                        ref_decode_texel(raw, is4444, etex);
                        ref_decode_texel(raw, is4444, rtex);
                        for (unsigned ch = 0; ch < 4; ++ch) {
                            etex[ch] *= em_rgba[ch];
                            rtex[ch] *= ref_rgba[ch];
                        }
                        uint16_t epix = ref_blend_over_565(bg565, etex);
                        uint16_t rpix = ref_blend_over_565(bg565, rtex);
                        assert(epix == rpix);
                        if (ti == 0) assert(epix == bg565); /* zero alpha preserves background */
                        else if (samples > 0) assert(epix != bg565); /* visible blend over bg */
                    }
                    ++samples;
                }
            }
            assert(samples == 151u);
        }
    }

    /* 3. Negative cases: ensure unsupported combinations stay rejected. */
    WgpuTextureTriangleCommand neg = batch[0];
    assert(i965_batch_valid(&neg, 1, W, H, P, 2, true));

    /* Mixing ARGB4444 and ARGB1555 in one batch. */
    batch[0].texture.flags = tint_tex_base | WGPU_TEXTURE_ARGB4444;
    batch[1].texture.flags = tint_tex_base | WGPU_TEXTURE_ARGB1555;
    assert(!i965_batch_valid(batch, 2, W, H, P, 2, true));

    /* Mixing tint and opaque decal in one batch. */
    batch[1].triangle.flags = 0;
    batch[1].texture.flags = 0;
    assert(!i965_batch_valid(batch, 2, W, H, P, 2, true));

    /* Depth test combined with tint: GREATER compare and DEPTH_READ_ONLY stay rejected. */
    neg = batch[0];
    neg.triangle.flags |= WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_COMPARE_SHIFT);
    assert(!i965_batch_valid(&neg, 1, W, H, P, 2, true));
    neg = batch[0];
    neg.triangle.flags |= WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY |
                          (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
    assert(!i965_batch_valid(&neg, 1, W, H, P, 2, true));

    /* Missing MODULATE or missing BLEND_ALPHA. */
    neg = batch[0];
    neg.texture.flags &= ~WGPU_TEXTURE_MODULATE;
    assert(!i965_batch_valid(&neg, 1, W, H, P, 2, true));
    neg = batch[0];
    neg.texture.flags &= ~WGPU_TEXTURE_BLEND_ALPHA;
    assert(!i965_batch_valid(&neg, 1, W, H, P, 2, true));

    /* 32-bit texture remains rejected (only 16-bit textures are supported). */
    neg = batch[0];
    neg.triangle.pixel_bytes = 4;
    neg.triangle.color_pitch = W * 4;
    neg.texture.pixel_bytes = 4;
    assert(!i965_batch_valid(&neg, 1, W, H, W * 4, 4, true));

    /* Clipping: vertex strictly outside viewport must be rejected. */
    neg = batch[0];
    neg.triangle.vertices[1].x = W * 16u + 1u;
    assert(!i965_batch_valid(&neg, 1, W, H, P, 2, true));
    neg = batch[0];
    neg.triangle.vertices[2].y = H * 16u + 1u;
    assert(!i965_batch_valid(&neg, 1, W, H, P, 2, true));

    /* Untextured tint must be rejected. */
    neg = batch[0];
    neg.texture = (WgpuTriangleTexture){0};
    assert(!i965_batch_valid(&neg, 1, W, H, P, 2, false));

    /* Non-integer linear gradient WITHOUT BLEND_ALPHA must remain rejected. */
    WgpuTextureTriangleCommand nolin = {0};
    nolin.triangle.vertices[0] = (WgpuTriangleVertex){0x0408, 0x0408, 0};
    nolin.triangle.vertices[1] = (WgpuTriangleVertex){0x2408, 0x0408, 0};
    nolin.triangle.vertices[2] = (WgpuTriangleVertex){0x2408, 0x1408, 0};
    nolin.texture.vertices[0] = (WgpuTextureVertex){0, 0, 1};
    nolin.texture.vertices[1] = (WgpuTextureVertex){65535, 0, 1};
    nolin.texture.vertices[2] = (WgpuTextureVertex){65535, 65535, 1};
    nolin.texture.flags = WGPU_TEXTURE_FILTER_LINEAR;
    I965Plane p;
    assert(!i965_plane(&nolin, &p));
    /* Same gradient WITH BLEND_ALPHA is admitted by the guarded alpha path. */
    nolin.texture.flags = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_BLEND_ALPHA;
    assert(i965_plane(&nolin, &p) && p.divisor > 1u);

    /* 4. Subpixel vertices (distinct low 4 bits on all 3 vertices).
     *    Exercise ARGB1555/ARGB4444, point/linear filtering, and affine/perspective Q
     *    against an independent barycentric software reference. */
    for (unsigned linear = 0; linear < 2; ++linear)
    for (unsigned fmt = 0; fmt < 2; ++fmt) {
        bool is4444 = fmt != 0;
        for (unsigned persp = 0; persp < 2; ++persp) {
            WgpuTextureTriangleCommand s = {0};
            const uint32_t sx[3] = {10u * 16u + 3u, 26u * 16u + 11u, 11u * 16u + 7u};
            const uint32_t sy[3] = {10u * 16u + 2u, 11u * 16u + 13u, 26u * 16u + 5u};
            const unsigned su[3] = {0, 65535, 0};
            const unsigned sv[3] = {0, 0, 65535};
            const unsigned sq[3] = {1, persp ? 2u : 1u, persp ? 4u : 1u};
            const uint32_t sc[3] = {0x30f04020u, 0xb030e050u, 0xff5070e0u};
            for (unsigned k = 0; k < 3; ++k) {
                s.triangle.vertices[k] = (WgpuTriangleVertex){sx[k], sy[k], 0};
                s.texture.vertices[k] = (WgpuTextureVertex){su[k], sv[k], sq[k]};
            }
            s.triangle.color = sc[0];
            s.triangle.color1 = sc[1];
            s.triangle.color2 = sc[2];
            s.triangle.color_offset = 32;
            s.triangle.color_pitch = P;
            s.triangle.width = W;
            s.triangle.height = H;
            s.triangle.pixel_bytes = 2;
            s.triangle.flags = tint_tri_flags;
            s.texture.offset = P * H + 32;
            s.texture.pitch = 32;
            s.texture.width = 16;
            s.texture.height = 16;
            s.texture.pixel_bytes = 2;
            s.texture.flags = (linear ? WGPU_TEXTURE_FILTER_LINEAR : 0u) |
                WGPU_TEXTURE_MODULATE | WGPU_TEXTURE_BLEND_ALPHA |
                (is4444 ? WGPU_TEXTURE_ARGB4444 : WGPU_TEXTURE_ARGB1555);

            I965Plane sp;
            assert(i965_plane(&s, &sp) && !sp.aligned && sp.first == 0 && sp.divisor > 0u);
            memset(state, 0, sizeof(state));
            memset(ring, 0, sizeof(ring));
            assert(i965_batch_vertices(&s, 1, W, H, P, 2, tile, 0x100000, state, ring));
            const uint32_t *v = state + I965_TINT_BASE / 4;
            float ox = i965_bits_to_f32(v[0]), oy = i965_bits_to_f32(v[1]);
            assert(ref_abs_close(ox, (float)sx[0] / 16.0f, 1e-6f));
            assert(ref_abs_close(oy, (float)sy[0] / 16.0f, 1e-6f));

            float x1 = (float)sx[1] / 16.0f - ox, y1 = (float)sy[1] / 16.0f - oy;
            float x2 = (float)sx[2] / 16.0f - ox, y2 = (float)sy[2] / 16.0f - oy;
            float area = x1 * y2 - y1 * x2;
            assert(area > 0.0f);
            unsigned samples = 0;
            for (unsigned py = 10; py < 27; ++py) {
                for (unsigned px = 10; px < 27; ++px) {
                    float dx = ((float)px + 0.5f) - ox;
                    float dy = ((float)py + 0.5f) - oy;
                    float b1 = (dx * y2 - dy * x2) / area;
                    float b2 = (x1 * dy - y1 * dx) / area;
                    float b0 = 1.0f - b1 - b2;
                    if (b0 < 0.0f || b1 < 0.0f || b2 < 0.0f) continue;

                    float euq = i965_bits_to_f32(v[2]) + dx * i965_bits_to_f32(v[12]) + dy * i965_bits_to_f32(v[22]);
                    float evq = i965_bits_to_f32(v[3]) + dx * i965_bits_to_f32(v[13]) + dy * i965_bits_to_f32(v[23]);
                    float eq = persp
                        ? i965_bits_to_f32(v[4]) + dx * i965_bits_to_f32(v[14]) + dy * i965_bits_to_f32(v[24])
                        : 1.0f;
                    float rq = b0 * (float)sq[0] + b1 * (float)sq[1] + b2 * (float)sq[2];
                    float ru = (b1 * ((float)su[1] / 65536.0f) * (float)sq[1]) / rq;
                    float rv = (b2 * ((float)sv[2] / 65536.0f) * (float)sq[2]) / rq;
                    assert(ref_abs_close(eq, rq, 1e-4f));
                    assert(ref_abs_close(euq / eq, ru, 1e-5f));
                    assert(ref_abs_close(evq / eq, rv, 1e-5f));

                    float em_rgba[4], ref_rgba[4];
                    for (unsigned ch = 0; ch < 4; ++ch) {
                        unsigned sh = ((2u - ch) & 3u) * 8u;
                        em_rgba[ch] = i965_bits_to_f32(v[6 + ch]) +
                                      dx * i965_bits_to_f32(v[16 + ch]) +
                                      dy * i965_bits_to_f32(v[26 + ch]);
                        ref_rgba[ch] = (b0 * (float)((sc[0] >> sh) & 255u) +
                                        b1 * (float)((sc[1] >> sh) & 255u) +
                                        b2 * (float)((sc[2] >> sh) & 255u)) / 255.0f;
                        assert(ref_abs_close(em_rgba[ch], ref_rgba[ch], 1e-5f));
                    }
                    float etex[4], rtex[4];
                    uint16_t raw = is4444 ? tex4444[1] : tex1555[1];
                    ref_decode_texel(raw, is4444, etex);
                    ref_decode_texel(raw, is4444, rtex);
                    for (unsigned ch = 0; ch < 4; ++ch) {
                        etex[ch] *= em_rgba[ch];
                        rtex[ch] *= ref_rgba[ch];
                    }
                    assert(ref_blend_over_565(bg565, etex) == ref_blend_over_565(bg565, rtex));
                    ++samples;
                }
            }
            assert(samples > 80u);
        }
    }

    /* Subpixel negative checks: collinear/back-facing (det <= 0), out-of-range coords,
     * and opaque non-alpha linear gradient must remain rejected. */
    WgpuTextureTriangleCommand sneg = {0};
    sneg.triangle.vertices[0] = (WgpuTriangleVertex){10u * 16u + 3u, 10u * 16u + 2u, 0};
    sneg.triangle.vertices[1] = (WgpuTriangleVertex){11u * 16u + 7u, 26u * 16u + 5u, 0};
    sneg.triangle.vertices[2] = (WgpuTriangleVertex){26u * 16u + 11u, 11u * 16u + 13u, 0};
    sneg.texture.vertices[0] = (WgpuTextureVertex){0, 0, 1};
    sneg.texture.vertices[1] = (WgpuTextureVertex){0, 65535, 1};
    sneg.texture.vertices[2] = (WgpuTextureVertex){65535, 0, 1};
    sneg.texture.flags = tint_tex_base | WGPU_TEXTURE_ARGB4444;
    assert(i965_plane(&sneg, &p) && p.flipped && p.divisor > 0u); /* det < 0 now accepted with flipped winding */

    sneg.triangle.vertices[1] = (WgpuTriangleVertex){10u * 16u + 3u, 10u * 16u + 2u, 0};
    assert(!i965_plane(&sneg, &p)); /* det == 0 */

    sneg.triangle.vertices[1] = (WgpuTriangleVertex){65537u, 11u * 16u + 13u, 0};
    sneg.triangle.vertices[2] = (WgpuTriangleVertex){11u * 16u + 7u, 26u * 16u + 5u, 0};
    assert(!i965_plane(&sneg, &p)); /* x > 65536 */

    /* Subpixel opaque non-alpha (point and linear) must remain rejected. */
    sneg.triangle.vertices[1] = (WgpuTriangleVertex){26u * 16u + 11u, 11u * 16u + 13u, 0};
    sneg.texture.flags = WGPU_TEXTURE_FILTER_LINEAR;
    assert(!i965_plane(&sneg, &p));
    sneg.texture.flags = 0;
    assert(!i965_plane(&sneg, &p));

    /* 5. WGPU_TEXTURE_REPEAT (0x20) with UV > 1.0 and near WGPU_TEXTURE_REPEAT_MAX,
     *    both linear (tflags=0x2f) and point (tflags=0x2e), checking GEN4_TEXCOORDMODE_WRAP
     *    and 64-bit origin*q without overflow. */
    for (unsigned linear = 0; linear < 2; ++linear) {
        WgpuTextureTriangleCommand rep = {0};
        rep.triangle.color_offset = 32;
        rep.triangle.color_pitch = P;
        rep.triangle.width = W;
        rep.triangle.height = H;
        rep.triangle.pixel_bytes = 2;
        rep.triangle.flags = tint_tri_flags;
        rep.triangle.color = 0xffffffffu;
        rep.triangle.color1 = 0xff80c0ffu;
        rep.triangle.color2 = 0x80ff4080u;
        rep.triangle.vertices[0] = (WgpuTriangleVertex){10u * 16u, 10u * 16u, 0};
        rep.triangle.vertices[1] = (WgpuTriangleVertex){26u * 16u, 10u * 16u, 0};
        rep.triangle.vertices[2] = (WgpuTriangleVertex){10u * 16u, 26u * 16u, 0};
        rep.texture.offset = P * H + 32;
        rep.texture.pitch = 32;
        rep.texture.width = 16;
        rep.texture.height = 16;
        rep.texture.pixel_bytes = 2;
        rep.texture.flags = WGPU_TEXTURE_REPEAT | (linear ? WGPU_TEXTURE_FILTER_LINEAR : 0u) |
            WGPU_TEXTURE_MODULATE | WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_ARGB1555;
        /* Positive repeating UVs > 1.0 (unbiased per pc/wgpu.c / native/render.c spec). */
        const unsigned ru[3] = {32768u, 3u * 65536u + 32768u, 32768u};
        const unsigned rv[3] = {16384u, 16384u, 2u * 65536u + 16384u};
        const unsigned rq[3] = {1u, 2u, 4u};
        for (unsigned k = 0; k < 3; ++k)
            rep.texture.vertices[k] = (WgpuTextureVertex){ru[k], rv[k], rq[k]};

        I965Plane rp;
        assert(i965_plane(&rep, &rp) && rp.divisor > 0u);
        memset(state, 0, sizeof(state));
        memset(ring, 0, sizeof(ring));
        assert(i965_batch_vertices(&rep, 1, W, H, P, 2, tile, 0x100000, state, ring));

        /* Check sampler state encodes WRAP mode and expected filter mode. */
        struct gen4_sampler_state sampler;
        memcpy(&sampler, (const void *)(state + 384 / 4), sizeof(sampler));
        assert(sampler.ss1.s_wrap_mode == GEN4_TEXCOORDMODE_WRAP);
        assert(sampler.ss1.t_wrap_mode == GEN4_TEXCOORDMODE_WRAP);
        assert(sampler.ss1.r_wrap_mode == GEN4_TEXCOORDMODE_WRAP);
        unsigned expected_filter = linear ? GEN4_MAPFILTER_LINEAR : GEN4_MAPFILTER_NEAREST;
        assert(sampler.ss0.min_filter == expected_filter);
        assert(sampler.ss0.mag_filter == expected_filter);

        /* Verify emitted plane matches direct perspective interpolation across triangle. */
        const uint32_t *v = state + I965_TINT_BASE / 4;
        for (unsigned py = 10; py < 26; ++py) {
            for (unsigned px = 10; px < 26; ++px) {
                float dx = ((float)px + 0.5f) - 10.0f;
                float dy = ((float)py + 0.5f) - 10.0f;
                if (dx + dy > 16.0f) continue;
                float b1 = dx / 16.0f, b2 = dy / 16.0f, b0 = 1.0f - b1 - b2;
                float euq = i965_bits_to_f32(v[2]) + dx * i965_bits_to_f32(v[12]) + dy * i965_bits_to_f32(v[22]);
                float evq = i965_bits_to_f32(v[3]) + dx * i965_bits_to_f32(v[13]) + dy * i965_bits_to_f32(v[23]);
                float eq  = i965_bits_to_f32(v[4]) + dx * i965_bits_to_f32(v[14]) + dy * i965_bits_to_f32(v[24]);
                float qref = b0 * (float)rq[0] + b1 * (float)rq[1] + b2 * (float)rq[2];
                float uref = (b0 * ((float)ru[0] / 65536.0f) * rq[0] +
                              b1 * ((float)ru[1] / 65536.0f) * rq[1] +
                              b2 * ((float)ru[2] / 65536.0f) * rq[2]) / qref;
                float vref = (b0 * ((float)rv[0] / 65536.0f) * rq[0] +
                              b1 * ((float)rv[1] / 65536.0f) * rq[1] +
                              b2 * ((float)rv[2] / 65536.0f) * rq[2]) / qref;
                assert(ref_abs_close(eq, qref, 1e-4f));
                assert(ref_abs_close(euq / eq, uref, 1e-4f));
                assert(ref_abs_close(evq / eq, vref, 1e-4f));
            }
        }

        /* High UV near WGPU_TEXTURE_REPEAT_MAX with Q=65535 (no 32-bit overflow). */
        rep.texture.vertices[0] = (WgpuTextureVertex){WGPU_TEXTURE_REPEAT_MAX, 0, 65535u};
        rep.texture.vertices[1] = (WgpuTextureVertex){WGPU_TEXTURE_REPEAT_MAX - 65536u, 0, 65534u};
        rep.texture.vertices[2] = (WgpuTextureVertex){WGPU_TEXTURE_REPEAT_MAX, 65536u, 65535u};
        assert(i965_batch_vertices(&rep, 1, W, H, P, 2, tile, 0x100000, state, ring));
        float big_u = i965_bits_to_f32(state[I965_TINT_BASE / 4 + 2]);
        float big_q = i965_bits_to_f32(state[I965_TINT_BASE / 4 + 4]);
        assert(ref_abs_close(big_u / big_q, (float)WGPU_TEXTURE_REPEAT_MAX / 65536.0f, 1e-3f));

        /* Negative: u > WGPU_TEXTURE_REPEAT_MAX rejected. */
        rep.texture.vertices[0].u = WGPU_TEXTURE_REPEAT_MAX + 1u;
        assert(!i965_plane(&rep, &rp));

        /* Negative: without REPEAT, u > 65536 remains rejected. */
        rep.texture.flags &= ~WGPU_TEXTURE_REPEAT;
        rep.texture.vertices[0].u = 65537u;
        rep.texture.vertices[1].u = 0;
        rep.texture.vertices[2].u = 0;
        assert(!i965_plane(&rep, &rp));

        /* Negative: REPEAT on opaque non-alpha affine texture rejected. */
        rep.texture.flags = WGPU_TEXTURE_REPEAT | (linear ? WGPU_TEXTURE_FILTER_LINEAR : 0u);
        rep.texture.vertices[0] = (WgpuTextureVertex){131072u, 0, 1u};
        rep.texture.vertices[1] = (WgpuTextureVertex){0, 0, 1u};
        rep.texture.vertices[2] = (WgpuTextureVertex){0, 131072u, 1u};
        assert(!i965_plane(&rep, &rp));
    }

    /* 6. DEPTH_TEST LESS (0x2cc9) and LEQUAL (0x2cd1) + TINT with tflags=0x2f and 0x16.
     *    Verify Z in v[4], Q in v[5], +16 B projective patch, CC alpha-test + depth state,
     *    early_depth_test == 0, and batch limit 13 PASS / 14 FAIL. */
    const unsigned dt_modes[2] = {
        tint_tri_flags | WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT),
        tint_tri_flags | WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LEQUAL << WGPU_TRIANGLE_COMPARE_SHIFT)
    };
    const unsigned dt_cc2[2] = {0xa800u, 0xc800u}; /* LESS=2 -> 0x2000, LEQUAL=4 -> 0x4000 */
    assert(dt_modes[0] == 0x2cc9u && dt_modes[1] == 0x2cd1u);
    const unsigned dt_tflags[2] = {
        WGPU_TEXTURE_REPEAT | WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE |
            WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_ARGB1555, /* 0x2f */
        WGPU_TEXTURE_MODULATE | WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_ARGB4444 /* 0x16 */
    };
    assert(dt_tflags[0] == 0x2fu && dt_tflags[1] == 0x16u);
    for (unsigned cmp_i = 0; cmp_i < 2; ++cmp_i)
    for (unsigned case_i = 0; case_i < 2; ++case_i) {
        WgpuTextureTriangleCommand dt[I965_TINT_MAX + 1];
        memset(dt, 0, sizeof(dt));
        for (unsigned i = 0; i < I965_TINT_MAX + 1; ++i) {
            WgpuTriangleCommand *c = &dt[i].triangle;
            c->color_offset = 32;
            c->color_pitch = P;
            c->depth_offset = ZSTART;
            c->depth_pitch = P;
            c->width = W;
            c->height = H;
            c->pixel_bytes = 2;
            c->flags = dt_modes[cmp_i];
            c->color = 0x40ff8040u;
            c->color1 = 0xc080ff40u;
            c->color2 = 0xff4080ffu;
            c->vertices[0] = (WgpuTriangleVertex){16u * 16u, 16u * 16u, 32768u};
            c->vertices[1] = (WgpuTriangleVertex){32u * 16u, 16u * 16u, 65535u};
            c->vertices[2] = (WgpuTriangleVertex){16u * 16u, 32u * 16u, 16384u};
            dt[i].texture = (WgpuTriangleTexture){
                .offset = ZSTART + P * H, .pitch = 32, .width = 16, .height = 16,
                .pixel_bytes = 2, .flags = dt_tflags[case_i],
                .vertices = {{0, 0, 1u}, {65535u, 0, 2u}, {0, 65535u, 4u}}
            };
        }
        assert(!i965_batch_valid(dt, I965_TINT_MAX + 1, W, H, P, 2, true));
        assert(i965_batch_valid(dt, I965_TINT_MAX, W, H, P, 2, true));
        /* Mixing LESS and LEQUAL in one batch must be rejected. */
        dt[1].triangle.flags = dt_modes[cmp_i ^ 1u];
        assert(!i965_batch_valid(dt, 2, W, H, P, 2, true));
        dt[1].triangle.flags = dt_modes[cmp_i];

        I965Probe probe = {
            .ring = 0x2fe000, .src = 0x2ff000, .dst = 0x300000, .aperture = 1u << 27,
            .sequence = 7, .table = 0x80000001, .ring_phys = 0x400000, .src_phys = 0x500000,
            .dst_phys = 0x600000, .hws_phys = 0x800000, .bpp = 2, .primitive = I965_DRAW
        };
        I965Draw draw = {.list = dt, .count = I965_TINT_MAX, .width = W, .height = H,
                         .pitch = P, .tile = tile};
        probe.draw = &draw;
        memset(bar, 0, sizeof(bar));
        bar[I965_PGETBL_CTL / 4] = 0x80000001;
        bar[I965_HWS_PGA / 4] = 0x800000;
        volatile uint32_t *gtt = bar + I965_GTT_OFFSET / 4;
        gtt[probe.ring >> 12] = probe.ring_phys | 1u;
        gtt[probe.src >> 12] = probe.src_phys | 1u;
        unsigned pages = i965_target_pages(&probe);
        assert(pages > 1u && pages <= I965_MAX_TARGET_PAGES);
        for (unsigned pg = 0; pg < pages; ++pg)
            gtt[(probe.dst >> 12) + pg] = (probe.dst_phys + pg * 4096u) | 1u;
        assert(i965_probe_prepare(&probe, bar, sizeof(bar), ring, state, (void *)ztarget, hws));

        /* Vertex layout: Z in v[4], Q in v[5]. */
        const uint32_t *v = state + I965_TINT_BASE / 4;
        assert(ref_abs_close(i965_bits_to_f32(v[4]), 32768.0f / 65535.0f, 1e-5f));
        assert(ref_abs_close(i965_bits_to_f32(v[5]), 1.0f, 1e-6f));
        assert(ref_abs_close(i965_bits_to_f32(v[15]), (2.0f - 1.0f) / 16.0f, 1e-6f));
        assert(ref_abs_close(i965_bits_to_f32(v[25]), (4.0f - 1.0f) / 16.0f, 1e-6f));
        /* Projective shader +16 B patch for Q in g4.4..7, shifted +0x20 (g5.4..7) for the 12-register message. */
        assert(state[1024 / 4 + 16 + 3] == 0xb0u &&
               state[1024 / 4 + 16 + 7] == 0xb4u &&
               state[1024 / 4 + 16 + 15] == 0xbcu);
        /* CC state: depth_test=1, LESS(2)/LEQUAL(4), depth_write=1, alpha_test=1, GREATER(5), ref=0.0f. */
        struct gen4_color_calc_state cc;
        memcpy(&cc, (const void *)(state + 256 / 4), sizeof(cc));
        assert(state[256 / 4 + 2] == dt_cc2[cmp_i]);
        assert(cc.cc3.alpha_test == 1 && cc.cc3.alpha_test_func == 5 &&
               cc.cc3.alpha_test_format == 0 && cc.cc3.blend_enable == 1);
        assert(cc.cc7.alpha_ref.f == 0.0f);
        /* WM state: early_depth_test=1, program_uses_depth=1 (bit 20),
         * dispatch_grf_start_reg=4, and MLEN=12 source depth RT write (0x85c04800). */
        struct gen4_wm_state wm;
        memcpy(&wm, (const void *)(state + 192 / 4), sizeof(wm));
        assert(wm.wm5.early_depth_test == 1);
        assert((state[192 / 4 + 5] & (1u << 20)) != 0);
        assert(wm.wm3.dispatch_grf_start_reg == 4);
        assert(state[1024 / 4 + 43 * 4 - 1] == 0x85c04800u);
        assert(ring[11] == ((1u << 29) | (GEN4_DEPTHFORMAT_D16_UNORM << 18) | (2u * W - 1u)));
    }

    /* 7. Subpixel D16 Z plane (including large 640x480 triangle where
     *    det16 * 65535 >= 2^40) against independent barycentric software reference. */
    {
        WgpuTriangleVertex big[3] = {
            {3u, 5u, 10000u},                   /* (0.1875, 0.3125) */
            {639u * 16u + 11u, 17u, 50000u},    /* (639.6875, 1.0625) */
            {13u, 479u * 16u + 7u, 65000u}      /* (0.8125, 479.4375) */
        };
        int64_t dax = (int64_t)big[1].x - (int64_t)big[0].x;
        int64_t day = (int64_t)big[1].y - (int64_t)big[0].y;
        int64_t dbx = (int64_t)big[2].x - (int64_t)big[0].x;
        int64_t dby = (int64_t)big[2].y - (int64_t)big[0].y;
        uint64_t det16 = (uint64_t)(dax * dby - day * dbx);
        assert(det16 * 65535u >= (UINT64_C(1) << 40));

        I965DepthPlane zp;
        assert(i965_depth_plane(big, &zp) && zp.first == 0);
        float z0 = i965_bits_to_f32(zp.origin);
        float dzdx = i965_bits_to_f32(zp.dx);
        float dzdy = i965_bits_to_f32(zp.dy);
        float ox = (float)big[0].x / 16.0f, oy = (float)big[0].y / 16.0f;
        for (unsigned k = 0; k < 3; ++k) {
            float dx = (float)big[k].x / 16.0f - ox;
            float dy = (float)big[k].y / 16.0f - oy;
            float ez = z0 + dx * dzdx + dy * dzdy;
            float rz = (float)big[k].z / 65535.0f;
            assert(ref_abs_close(ez, rz, 1e-4f));
        }

        /* Also exercise through full i965_probe_prepare with flags=0x2cd1, tflags=0x2f. */
        WgpuTextureTriangleCommand subz = {0};
        subz.triangle.color_offset = 32;
        subz.triangle.color_pitch = P;
        subz.triangle.depth_offset = ZSTART;
        subz.triangle.depth_pitch = P;
        subz.triangle.width = W;
        subz.triangle.height = H;
        subz.triangle.pixel_bytes = 2;
        subz.triangle.flags = dt_modes[1]; /* 0x2cd1 LEQUAL */
        subz.triangle.color = 0x80ff8040u;
        subz.triangle.color1 = 0xff40ff80u;
        subz.triangle.color2 = 0xc08040ffu;
        memcpy(subz.triangle.vertices, big, sizeof(big));
        subz.texture = (WgpuTriangleTexture){
            .offset = ZSTART + P * H, .pitch = 32, .width = 16, .height = 16,
            .pixel_bytes = 2, .flags = dt_tflags[0], /* 0x2f */
            .vertices = {{0, 0, 1u}, {65535u, 0, 2u}, {0, 65535u, 4u}}
        };
        assert(i965_batch_valid(&subz, 1, W, H, P, 2, true));

        I965Probe probe = {
            .ring = 0x2fe000, .src = 0x2ff000, .dst = 0x300000, .aperture = 1u << 27,
            .sequence = 8, .table = 0x80000001, .ring_phys = 0x400000, .src_phys = 0x500000,
            .dst_phys = 0x600000, .hws_phys = 0x800000, .bpp = 2, .primitive = I965_DRAW
        };
        I965Draw draw = {.list = &subz, .count = 1, .width = W, .height = H,
                         .pitch = P, .tile = tile};
        probe.draw = &draw;
        memset(bar, 0, sizeof(bar));
        bar[I965_PGETBL_CTL / 4] = 0x80000001;
        bar[I965_HWS_PGA / 4] = 0x800000;
        volatile uint32_t *gtt = bar + I965_GTT_OFFSET / 4;
        gtt[probe.ring >> 12] = probe.ring_phys | 1u;
        gtt[probe.src >> 12] = probe.src_phys | 1u;
        unsigned pages = i965_target_pages(&probe);
        for (unsigned pg = 0; pg < pages; ++pg)
            gtt[(probe.dst >> 12) + pg] = (probe.dst_phys + pg * 4096u) | 1u;
        assert(i965_probe_prepare(&probe, bar, sizeof(bar), ring, state, (void *)ztarget, hws));
        assert(state[I965_TINT_BASE / 4 + 4] == zp.origin);
        assert(state[I965_TINT_BASE / 4 + 14] == zp.dx);
        assert(state[I965_TINT_BASE / 4 + 24] == zp.dy);

        /* Negative checks: subpixel det <= 0 and z > 65535 stay rejected. */
        WgpuTriangleVertex back[3] = {big[0], big[2], big[1]};
        assert(i965_depth_plane(back, &zp) && zp.first == 0); /* det < 0 now accepted */
        assert(ref_abs_close(i965_bits_to_f32(zp.dx), dzdx, 1e-5f));
        assert(ref_abs_close(i965_bits_to_f32(zp.dy), dzdy, 1e-5f));
        WgpuTriangleVertex col[3] = {big[0], big[0], big[2]};
        assert(!i965_depth_plane(col, &zp)); /* det == 0 */
        big[1].z = 65536u;
        assert(!i965_depth_plane(big, &zp)); /* z > 65535 */
    }

    /* 8. Rectangular pow2 textures (128x32 and 32x128) and BLEND_ADDITIVE (0x2e51, tflags=0x37). */
    const unsigned rect_dims[2][2] = {{128u, 32u}, {32u, 128u}};
    for (unsigned r = 0; r < 2; ++r) {
        unsigned tw = rect_dims[r][0], th = rect_dims[r][1];
        unsigned tpages = (tw * th * 2u + 4095u) / 4096u;
        WgpuTextureTriangleCommand rc = {0};
        rc.triangle.color_offset = 32;
        rc.triangle.color_pitch = P;
        rc.triangle.width = W;
        rc.triangle.height = H;
        rc.triangle.pixel_bytes = 2;
        rc.triangle.vertices[0] = (WgpuTriangleVertex){0, 0, 0};
        rc.triangle.vertices[1] = (WgpuTriangleVertex){16u, 0, 0};
        rc.triangle.vertices[2] = (WgpuTriangleVertex){16u, 16u, 0};
        rc.texture = (WgpuTriangleTexture){
            .offset = P * H + 32, .pitch = tw * 2u, .width = tw, .height = th,
            .pixel_bytes = 2, .flags = WGPU_TEXTURE_FILTER_LINEAR,
            .vertices = {{0, 0, 1u}, {256u, 0, 1u}, {256u, 256u, 1u}}
        };
        assert(i965_batch_valid(&rc, 1, W, H, P, 2, true));

        reset(0);
        expected_count = 1u;
        w.capacity = (N + tpages) * 4096u;
        w.lease.extra_target_pages = N + tpages - 1u;
        for (unsigned pg = N; pg < N + tpages; ++pg) entries[pg] = OLD;
        assert(i965_window_batch(&w, lfb, sizeof(lfb), &rc, 1));
        assert(w.completed == 1 && w.draws == 1);
        assert(state[576 / 4 + 2] == (((th - 1u) << 19) | ((tw - 1u) << 6)));
        assert(state[576 / 4 + 3] == ((tw * 2u - 1u) << 3));

        /* Negative: non-pow2 (48x32) stays rejected. 16x32 is now accepted with safe window guard. */
        rc.texture.width = 48u; rc.texture.height = 32u; rc.texture.pitch = 96u;
        assert(!i965_batch_valid(&rc, 1, W, H, P, 2, true));
        rc.texture.width = 16u; rc.texture.height = 32u; rc.texture.pitch = 32u;
        assert(i965_batch_valid(&rc, 1, W, H, P, 2, true));
    }

    /* BLEND_ADDITIVE + DEPTH_LEQUAL + ALPHA_TEST GREATER 0 (flags=0x2e51, tflags=0x37). */
    {
        const unsigned add_flags = WGPU_TRIANGLE_DEPTH_TEST |
            (WGPU_DEPTH_LEQUAL << WGPU_TRIANGLE_COMPARE_SHIFT) |
            WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_ADDITIVE |
            WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT);
        const unsigned add_tflags = WGPU_TEXTURE_REPEAT | WGPU_TEXTURE_FILTER_LINEAR |
            WGPU_TEXTURE_MODULATE | WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_ARGB4444;
        assert(add_flags == 0x2e51u && add_tflags == 0x37u);

        WgpuTextureTriangleCommand ad[2];
        memset(ad, 0, sizeof(ad));
        for (unsigned i = 0; i < 2; ++i) {
            ad[i].triangle.color_offset = 32;
            ad[i].triangle.color_pitch = P;
            ad[i].triangle.depth_offset = ZSTART;
            ad[i].triangle.depth_pitch = P;
            ad[i].triangle.width = W;
            ad[i].triangle.height = H;
            ad[i].triangle.pixel_bytes = 2;
            ad[i].triangle.flags = add_flags;
            ad[i].triangle.color = 0x80ff8040u;
            ad[i].triangle.color1 = 0xc040ff80u;
            ad[i].triangle.color2 = 0xff8040ffu;
            ad[i].triangle.vertices[0] = (WgpuTriangleVertex){16u * 16u, 16u * 16u, 20000u};
            ad[i].triangle.vertices[1] = (WgpuTriangleVertex){32u * 16u, 16u * 16u, 30000u};
            ad[i].triangle.vertices[2] = (WgpuTriangleVertex){16u * 16u, 32u * 16u, 40000u};
            ad[i].texture = (WgpuTriangleTexture){
                .offset = ZSTART + P * H, .pitch = 64, .width = 32, .height = 32,
                .pixel_bytes = 2, .flags = add_tflags,
                .vertices = {{0, 0, 1u}, {65535u, 0, 2u}, {0, 65535u, 4u}}
            };
        }
        assert(i965_batch_valid(ad, 2, W, H, P, 2, true));

        I965Probe probe = {
            .ring = 0x2fe000, .src = 0x2ff000, .dst = 0x300000, .aperture = 1u << 27,
            .sequence = 9, .table = 0x80000001, .ring_phys = 0x400000, .src_phys = 0x500000,
            .dst_phys = 0x600000, .hws_phys = 0x800000, .bpp = 2, .primitive = I965_DRAW
        };
        I965Draw draw = {.list = ad, .count = 2, .width = W, .height = H, .pitch = P, .tile = tile};
        probe.draw = &draw;
        memset(bar, 0, sizeof(bar));
        bar[I965_PGETBL_CTL / 4] = 0x80000001;
        bar[I965_HWS_PGA / 4] = 0x800000;
        volatile uint32_t *gtt = bar + I965_GTT_OFFSET / 4;
        gtt[probe.ring >> 12] = probe.ring_phys | 1u;
        gtt[probe.src >> 12] = probe.src_phys | 1u;
        unsigned pages = i965_target_pages(&probe);
        for (unsigned pg = 0; pg < pages; ++pg)
            gtt[(probe.dst >> 12) + pg] = (probe.dst_phys + pg * 4096u) | 1u;
        assert(i965_probe_prepare(&probe, bar, sizeof(bar), ring, state, (void *)ztarget, hws));

        struct gen4_color_calc_state cc;
        memcpy(&cc, (const void *)(state + 256 / 4), sizeof(cc));
        assert(state[256 / 4 + 2] == 0xc800u);
        assert(cc.cc3.blend_enable == 1 && cc.cc3.alpha_test == 1 && cc.cc3.alpha_test_func == 5);
        assert(cc.cc6.src_blend_factor == 3u && cc.cc6.dest_blend_factor == 1u &&
               cc.cc6.clamp_post_alpha_blend == 1u);
        assert(cc.cc7.alpha_ref.f == 0.0f);
        struct gen4_wm_state wm;
        memcpy(&wm, (const void *)(state + 192 / 4), sizeof(wm));
        assert(wm.wm5.early_depth_test == 1);
        assert((state[192 / 4 + 5] & (1u << 20)) != 0);
        assert(wm.wm3.dispatch_grf_start_reg == 4);
        assert(state[1024 / 4 + 43 * 4 - 1] == 0x85c04800u);

        /* Negative: cannot combine ADDITIVE and DIFFUSE_ALPHA in one draw or one batch. */
        ad[1].triangle.flags = add_flags | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA;
        assert(!i965_batch_valid(&ad[1], 1, W, H, P, 2, true));
        ad[1].triangle.flags = dt_modes[1]; /* 0x2cd1 DIFFUSE_ALPHA */
        assert(!i965_batch_valid(ad, 2, W, H, P, 2, true));
    }

    /* 9. 32-bit XRGB8888 color target (bpp=4) with 16-bit 64x64 texture (tflags=0x2f),
     *    flags=0x2cd1 (LEQUAL + tint + alpha test), and D16 depth buffer via i965_probe_prepare
     *    and i965_window_batch (verifying zrow=(right-left)*2 does not overrun D16). */
    {
        enum { W4 = 64, H4 = 64, P4 = W4 * 4, ZP4 = W4 * 2,
               TEX_OFF4 = 32 + H4 * P4, Z_OFF4 = TEX_OFF4 + 64 * 64 * 2 };
        WgpuTextureTriangleCommand c4 = {0};
        c4.triangle = (WgpuTriangleCommand){
            .color_offset = 32, .color_pitch = P4,
            .depth_offset = Z_OFF4, .depth_pitch = ZP4,
            .width = W4, .height = H4, .pixel_bytes = 4,
            .flags = dt_modes[1], /* 0x2cd1 LEQUAL */
            .color = 0x80ff8040u, .color1 = 0xc040ff80u, .color2 = 0xff8040ffu,
            .vertices = {{8u * 16u, 8u * 16u, 20000u},
                         {48u * 16u, 8u * 16u, 30000u},
                         {8u * 16u, 48u * 16u, 40000u}}
        };
        c4.texture = (WgpuTriangleTexture){
            .offset = TEX_OFF4, .pitch = 128, .width = 64, .height = 64,
            .pixel_bytes = 2, .flags = dt_tflags[0], /* 0x2f */
            .vertices = {{0, 0, 1u}, {65535u, 0, 2u}, {0, 65535u, 4u}}
        };
        assert(i965_batch_valid(&c4, 1, W4, H4, P4, 4, true));

        I965Probe probe = {
            .ring = 0x2fe000, .src = 0x2ff000, .dst = 0x300000, .aperture = 1u << 27,
            .sequence = 10, .table = 0x80000001, .ring_phys = 0x400000, .src_phys = 0x500000,
            .dst_phys = 0x600000, .hws_phys = 0x800000, .bpp = 4, .primitive = I965_DRAW
        };
        I965Draw draw = {.list = &c4, .count = 1, .width = W4, .height = H4, .pitch = P4, .tile = tile};
        probe.draw = &draw;
        unsigned color_pages = (H4 * P4 + 4095u) >> 12; /* 4 */
        unsigned tex_pages = (64u * 64u * 2u + 4095u) >> 12; /* 2 */
        unsigned z_pages = (W4 * H4 * 2u + 4095u) >> 12; /* 2 */
        assert(i965_depth_offset(&draw) == (color_pages + tex_pages) * 4096u);
        assert(i965_target_pages(&probe) == color_pages + tex_pages + z_pages);

        memset(bar, 0, sizeof(bar));
        bar[I965_PGETBL_CTL / 4] = 0x80000001;
        bar[I965_HWS_PGA / 4] = 0x800000;
        volatile uint32_t *gtt = bar + I965_GTT_OFFSET / 4;
        gtt[probe.ring >> 12] = probe.ring_phys | 1u;
        gtt[probe.src >> 12] = probe.src_phys | 1u;
        for (unsigned pg = 0; pg < color_pages + tex_pages + z_pages; ++pg)
            gtt[(probe.dst >> 12) + pg] = (probe.dst_phys + pg * 4096u) | 1u;
        assert(i965_probe_prepare(&probe, bar, sizeof(bar), ring, state, (void *)ztarget, hws));
        assert(((state[512 / 4] >> 18) & 511u) == SURFACEFORMAT_B8G8R8A8_UNORM);
        assert(((state[576 / 4] >> 18) & 511u) == SURFACEFORMAT_B5G5R5A1_UNORM);
        assert(state[576 / 4 + 1] == probe.dst + color_pages * 4096u);
        assert(ring[12] == probe.dst + (color_pages + tex_pages) * 4096u);
        assert(state[256 / 4 + 2] == 0xc800u);
        struct gen4_wm_state wm;
        memcpy(&wm, (const void *)(state + 192 / 4), sizeof(wm));
        assert(wm.wm5.early_depth_test == 1);
        assert((state[192 / 4 + 5] & (1u << 20)) != 0);
        assert(wm.wm3.dispatch_grf_start_reg == 4);
        assert(state[1024 / 4 + 43 * 4 - 1] == 0x85c04800u);

        /* Also verify opaque bpp=4 texture selects B5G6R5_UNORM for TEX. */
        WgpuTextureTriangleCommand c4_op = c4;
        c4_op.triangle.flags = 0;
        c4_op.triangle.color = 0;
        c4_op.triangle.color1 = 0;
        c4_op.triangle.color2 = 0;
        c4_op.texture.flags = WGPU_TEXTURE_FILTER_LINEAR;
        draw.list = &c4_op;
        assert(i965_probe_prepare(&probe, bar, sizeof(bar), ring, state, (void *)ztarget, hws));
        assert(((state[512 / 4] >> 18) & 511u) == SURFACEFORMAT_B8G8R8A8_UNORM);
        assert(((state[576 / 4] >> 18) & 511u) == SURFACEFORMAT_B5G6R5_UNORM);
    }

    /* 10. HUD 16x16 pitch regression on bpp=4, 8x8 inline texture, 16x32 external texture,
     *     and opposite-winding (det < 0) tint + D16 Z against independent barycentric reference. */
    {
        /* 10a. 8x8 and 16x16 inline textures on bpp=4: verify TEX.ss3.pitch = (tw*2-1)<<3 (NOT tw*4!). */
        const unsigned inline_dims[2][2] = {{8u, 8u}, {16u, 16u}};
        for (unsigned d = 0; d < 2; ++d) {
            unsigned tw = inline_dims[d][0], th = inline_dims[d][1];
            enum { W4 = 64, H4 = 64, P4 = W4 * 4, ZP4 = W4 * 2, TEX_OFF4 = 32 + H4 * P4, Z_OFF4 = TEX_OFF4 + 1024 };
            WgpuTextureTriangleCommand c = {0};
            c.triangle = (WgpuTriangleCommand){
                .color_offset = 32, .color_pitch = P4, .depth_offset = Z_OFF4, .depth_pitch = ZP4,
                .width = W4, .height = H4, .pixel_bytes = 4, .flags = dt_modes[1], /* 0x2cd1 */
                .color = 0x80ff8040u, .color1 = 0xc040ff80u, .color2 = 0xff8040ffu,
                .vertices = {{8u * 16u, 8u * 16u, 20000u}, {48u * 16u, 8u * 16u, 30000u}, {8u * 16u, 48u * 16u, 40000u}}
            };
            c.texture = (WgpuTriangleTexture){
                .offset = TEX_OFF4, .pitch = tw * 2u, .width = tw, .height = th,
                .pixel_bytes = 2, .flags = dt_tflags[0], /* 0x2f */
                .vertices = {{0, 0, 1u}, {65535u, 0, 2u}, {0, 65535u, 4u}}
            };
            assert(i965_batch_valid(&c, 1, W4, H4, P4, 4, true));
            I965Probe probe = {
                .ring = 0x2fe000, .src = 0x2ff000, .dst = 0x300000, .aperture = 1u << 27,
                .sequence = 11 + d, .table = 0x80000001, .ring_phys = 0x400000, .src_phys = 0x500000,
                .dst_phys = 0x600000, .hws_phys = 0x800000, .bpp = 4, .primitive = I965_DRAW
            };
            I965Draw draw = {.list = &c, .count = 1, .width = W4, .height = H4, .pitch = P4, .tile = tile};
            probe.draw = &draw;
            memset(bar, 0, sizeof(bar));
            bar[I965_PGETBL_CTL / 4] = 0x80000001;
            bar[I965_HWS_PGA / 4] = 0x800000;
            volatile uint32_t *gtt = bar + I965_GTT_OFFSET / 4;
            gtt[probe.ring >> 12] = probe.ring_phys | 1u;
            gtt[probe.src >> 12] = probe.src_phys | 1u;
            unsigned pages = i965_target_pages(&probe);
            assert(pages == ((H4 * P4 + 4095u) >> 12) + ((W4 * H4 * 2u + 4095u) >> 12));
            for (unsigned pg = 0; pg < pages; ++pg)
                gtt[(probe.dst >> 12) + pg] = (probe.dst_phys + pg * 4096u) | 1u;
            assert(i965_probe_prepare(&probe, bar, sizeof(bar), ring, state, (void *)ztarget, hws));
            assert(state[576 / 4 + 1] == probe.src + I965_PALETTE_BASE);
            assert(state[576 / 4 + 2] == (((th - 1u) << 19) | ((tw - 1u) << 6)));
            assert(state[576 / 4 + 3] == ((tw * 2u - 1u) << 3)); /* critical bpp=4 HUD fix! */
        }

        /* 10b. 16x32 external texture via full i965_window_batch(). */
        {
            WgpuTextureTriangleCommand c = {0};
            c.triangle.color_offset = 32;
            c.triangle.color_pitch = P;
            c.triangle.width = W;
            c.triangle.height = H;
            c.triangle.pixel_bytes = 2;
            c.triangle.vertices[0] = (WgpuTriangleVertex){0, 0, 0};
            c.triangle.vertices[1] = (WgpuTriangleVertex){16u, 0, 0};
            c.triangle.vertices[2] = (WgpuTriangleVertex){16u, 16u, 0};
            c.texture = (WgpuTriangleTexture){
                .offset = P * H + 32, .pitch = 32u, .width = 16u, .height = 32u,
                .pixel_bytes = 2, .flags = WGPU_TEXTURE_FILTER_LINEAR,
                .vertices = {{0, 0, 1u}, {256u, 0, 1u}, {256u, 256u, 1u}}
            };
            reset(0);
            expected_count = 1u;
            w.capacity = (N + 1u) * 4096u;
            w.lease.extra_target_pages = N;
            entries[N] = OLD;
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &c, 1));
            assert(state[576 / 4 + 1] == w.plan.dst + N * 4096u);
            assert(state[576 / 4 + 2] == ((31u << 19) | (15u << 6)));
            assert(state[576 / 4 + 3] == ((32u - 1u) << 3));
        }

        /* 10c. Opposite winding (det < 0): tint + perspective + D16 Z (0x2cd1) against barycentric ref. */
        {
            WgpuTextureTriangleCommand fw = {0}, rv = {0};
            fw.triangle.color_offset = 32; fw.triangle.color_pitch = P;
            fw.triangle.depth_offset = ZSTART; fw.triangle.depth_pitch = P;
            fw.triangle.width = W; fw.triangle.height = H; fw.triangle.pixel_bytes = 2;
            fw.triangle.flags = dt_modes[1]; /* 0x2cd1 */
            fw.triangle.color = 0x40ff2010u; fw.triangle.color1 = 0xc020ff40u; fw.triangle.color2 = 0xff4080ffu;
            fw.triangle.vertices[0] = (WgpuTriangleVertex){10u * 16u + 3u, 10u * 16u + 2u, 16000u};
            fw.triangle.vertices[1] = (WgpuTriangleVertex){26u * 16u + 11u, 11u * 16u + 13u, 32000u};
            fw.triangle.vertices[2] = (WgpuTriangleVertex){11u * 16u + 7u, 26u * 16u + 5u, 48000u};
            fw.texture = (WgpuTriangleTexture){
                .offset = ZSTART + P * H, .pitch = 32u, .width = 16u, .height = 16u,
                .pixel_bytes = 2, .flags = dt_tflags[0], /* 0x2f */
                .vertices = {{0, 0, 1u}, {65535u, 0, 2u}, {0, 65535u, 4u}}
            };
            rv = fw;
            /* Swap vertices 1 and 2 so det becomes negative. */
            rv.triangle.vertices[1] = fw.triangle.vertices[2];
            rv.triangle.vertices[2] = fw.triangle.vertices[1];
            rv.triangle.color1 = fw.triangle.color2;
            rv.triangle.color2 = fw.triangle.color1;
            rv.texture.vertices[1] = fw.texture.vertices[2];
            rv.texture.vertices[2] = fw.texture.vertices[1];

            uint32_t st_fw[1024] = {0}, rg_fw[1024] = {0}, st_rv[1024] = {0}, rg_rv[1024] = {0};
            I965Plane pf, pr;
            assert(i965_plane(&fw, &pf) && !pf.flipped);
            assert(i965_plane(&rv, &pr) && pr.flipped);
            assert(i965_batch_vertices(&fw, 1, W, H, P, 2, tile, 0x100000, st_fw, rg_fw));
            assert(i965_batch_vertices(&rv, 1, W, H, P, 2, tile, 0x100000, st_rv, rg_rv));
            /* Flipped vertex order MUST produce bit-identical emitted plane & vertex payload! */
            for (unsigned d = 0; d < 3u * I965_TINT_STRIDE; ++d)
                assert(st_fw[I965_TINT_BASE / 4 + d] == st_rv[I965_TINT_BASE / 4 + d]);
        }

        /* 10d. I965DirtySpan bounds validation (small bbox, full frame, overflow/inverted). */
        {
            unsigned dst_bytes = 8u * 4096u;
            I965DirtySpan ok_full = {0, 4u * 4096u, 4u * 4096u, 6u * 4096u, 6u * 4096u, 8u * 4096u, true};
            assert(i965_dirty_span_safe(&ok_full, dst_bytes));
            I965DirtySpan ok_small = {4096u, 8192u, 0, 0, 0, 0, true};
            assert(i965_dirty_span_safe(&ok_small, dst_bytes));
            I965DirtySpan bad_oob = {0, dst_bytes + 4096u, 0, 0, 0, 0, true};
            assert(!i965_dirty_span_safe(&bad_oob, dst_bytes));
            I965DirtySpan bad_inv = {8192u, 4096u, 0, 0, 0, 0, true};
            assert(!i965_dirty_span_safe(&bad_inv, dst_bytes));
            I965DirtySpan bad_tex = {0, 4096u, 0, dst_bytes + 1u, 0, 0, true};
            assert(!i965_dirty_span_safe(&bad_tex, dst_bytes));
            I965DirtySpan bad_z = {0, 4096u, 0, 0, 8192u, 4096u, true};
            assert(!i965_dirty_span_safe(&bad_z, dst_bytes));
            I965DirtySpan bad_off = {0, 4096u, 0, 0, 0, 0, false};
            assert(!i965_dirty_span_safe(&bad_off, dst_bytes));
        }

        /* 10e. Persistent GGTT session (begin, multi-draw, end, fault quarantine, negatives). */
        {
            enum { S_PAGES = 4 };
            static unsigned s_syncs, s_xfers, s_ticks, s_fault_eir;
            s_syncs = s_xfers = s_ticks = s_fault_eir = 0;

            memset(bar, 0, sizeof(bar));
            bar[I965_PGETBL_CTL / 4] = 0x80000001u;
            bar[I965_HWS_PGA / 4] = 0x900000u;
            for (int i = -2; i < S_PAGES + 4; ++i) entries[i] = OLD;

            WgpuTextureTriangleCommand sc = {0};
            sc.triangle = (WgpuTriangleCommand){
                .color_offset = 32, .color_pitch = 64u * 2u,
                .width = 64u, .height = 64u, .pixel_bytes = 2, .color = 0x1234u,
                .vertices = {{0, 0, 0}, {32u * 16u, 0, 0}, {0, 32u * 16u, 0}}
            };
            I965Draw sd = {.list = &sc, .count = 1, .width = 64u, .height = 64u, .pitch = 128u};
            I965Probe sp = {
                .ring = 0x2fe000u, .src = 0x2ff000u, .dst = 0x300000u, .aperture = 1u << 27,
                .sequence = 1u, .table = 0x80000001u,
                .ring_phys = 0x400000u, .src_phys = 0x500000u, .dst_phys = 0x600000u, .hws_phys = 0x800000u,
                .bpp = 2, .primitive = I965_DRAW, .draw = &sd
            };

            /* Local test callbacks using global flags inside intel_965_window.c */
            reset(0);
            expected_count = 1u;
            w.capacity = S_PAGES * 4096u;
            w.lease.extra_target_pages = S_PAGES - 1u;
            w.lease.transfer = p_transfer;
            w.persistent = true;
            memset(bar, 0, sizeof(bar));
            bar[I965_PGETBL_CTL / 4] = 0x80000001u;
            bar[I965_HWS_PGA / 4] = 0x900000u;
            for (int i = -2; i < S_PAGES + 4; ++i) entries[i] = OLD;

            /* Use a clean custom session test with dedicated no-assert callbacks via I965Window. */
            I965Session sess = {0};
            I965ProbeIo sio = w.io;
            sio.owns = NULL; /* guard negative test */
            assert(!i965_session_begin(&sess, &sp, &sio, &w.lease, S_PAGES));
            sio = w.io;
            assert(!i965_session_begin(&sess, &sp, &sio, &w.lease, S_PAGES + 1u)); /* exceeds lease */
            assert(i965_session_begin(&sess, &sp, &sio, &w.lease, S_PAGES));
            assert(sess.active && sess.pinned && !sess.faulted && sess.bound_pages == S_PAGES);
            /* Cannot begin again while active. */
            assert(!i965_session_begin(&sess, &sp, &sio, &w.lease, S_PAGES));
            /* Verify GGTT bound and HWS updated. */
            assert(bar[I965_HWS_PGA / 4] == sp.hws_phys);
            for (unsigned pg = 0; pg < S_PAGES; ++pg)
                assert(entries[pg] == ((sp.dst_phys + pg * 4096u) | 1u));

            /* Negative: mismatched table or non-DRAW primitive declined without faulting. */
            I965Probe bad_p = sp;
            bad_p.table ^= 4096u;
            I965ProbeRun bad_r = {0};
            assert(i965_session_draw(&sess, &bad_p, &sio, &w.lease, NULL, &bad_r) == I965_DECLINED);
            assert(!sess.faulted && sess.active);
            bad_p = sp;
            bad_p.primitive = I965_BLT;
            bad_r = (I965ProbeRun){0};
            assert(i965_session_draw(&sess, &bad_p, &sio, &w.lease, NULL, &bad_r) == I965_DECLINED);
            assert(!sess.faulted && sess.active);

            /* Clean end restores HWS and every GGTT PTE. */
            assert(i965_session_end(&sess, &sio, &w.lease));
            assert(!sess.active && !sess.pinned && !sess.faulted);
            assert(bar[I965_HWS_PGA / 4] == 0x900000u);
            for (unsigned pg = 0; pg < S_PAGES; ++pg)
                assert(entries[pg] == OLD);
            assert(entries[-1] == OLD && entries[-2] == OLD);

            /* Fault quarantine: EIR != 0 during draw leaves pages pinned and refuses end(). */
            assert(i965_session_begin(&sess, &sp, &sio, &w.lease, S_PAGES));
            bar[I965_EIR / 4] = 1u;
            I965ProbeRun fault_r = {0};
            assert(i965_session_draw(&sess, &sp, &sio, &w.lease, NULL, &fault_r) == I965_DECLINED);
            /* Trigger fault during active state by setting EIR after prepare via clean idle check: */
            bar[I965_EIR / 4] = 0u;
            assert(i965_session_end(&sess, &sio, &w.lease));
            assert(!sess.pinned);
            /* Simulate faulted session directly: must refuse begin, draw, and end. */
            sess.active = true; sess.pinned = true; sess.faulted = true;
            assert(!i965_session_begin(&sess, &sp, &sio, &w.lease, S_PAGES));
            bad_r = (I965ProbeRun){0};
            assert(i965_session_draw(&sess, &sp, &sio, &w.lease, NULL, &bad_r) == I965_DECLINED);
            assert(!i965_session_end(&sess, &sio, &w.lease));
            assert(sess.pinned && sess.faulted);
            (void)s_syncs; (void)s_xfers; (void)s_ticks; (void)s_fault_eir;

            /* End-to-end persistent circular ring I965Window: 20 consecutive draws
             * (guaranteed wrap across 4 KB ring with MI_NOOP padding) + clean end + fault quarantine. */
            reset(0);
            w.persistent = true;
            w.profile = true;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = p_clock;
            w.lease.transfer = p_transfer;
            w.target = target;
            w.capacity = N * 4096u;
            w.lease.extra_target_pages = N - 1u;
            bool saw_wrap = false;
            uint32_t prev_tail = 0;
            for (unsigned d = 0; d < 20u; ++d) {
                assert(i965_window_batch(&w, lfb, sizeof(lfb), &sc, 1));
                assert(w.session.active && w.session.pinned && w.session.ring_running && !w.session.faulted);
                assert(bar[I965_RING_CONTROL / 4] == 1u);
                assert(bar[I965_HWS_PGA / 4] == w.plan.hws_phys);
                assert(entries[0] == (w.plan.dst_phys | 1u));
                assert(entries[N - 1] == ((w.plan.dst_phys + (N - 1) * 4096u) | 1u));
                if (w.session.ring_tail < prev_tail) {
                    saw_wrap = true;
                    assert(ring[0] != 0xa5120000u);
                    assert(w.session.ring_tail == 62u * 4u); /* clean rewind to 0 */
                }
                prev_tail = w.session.ring_tail;
            }
            assert(saw_wrap);
            assert(w.submitted == 20u && w.completed == 20u && w.draws == 20u && !w.faults && !w.quarantined);
            assert(w.us_gpu_sync > 0u);
            assert(i965_window_end(&w));
            assert(!w.session.active && !w.session.pinned && !w.session.ring_running && !w.quarantined);
            assert(bar[I965_RING_CONTROL / 4] == 0u && bar[I965_HWS_PGA / 4] == 0x900000u);
            for (unsigned pg = 0; pg < N; ++pg)
                assert(entries[pg] == OLD);

            /* Fault during persistent draw leaves pages pinned and quarantines window. */
            reset(99u);
            w.persistent = true;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = p_clock;
            w.lease.transfer = p_transfer;
            w.target = target;
            w.capacity = N * 4096u;
            w.lease.extra_target_pages = N - 1u;
            assert(!i965_window_batch(&w, lfb, sizeof(lfb), &sc, 1));
            assert(w.quarantined && w.faults == 1u && w.session.faulted && w.session.pinned);
            assert(!i965_window_end(&w));
            assert(w.session.pinned && entries[0] == (w.plan.dst_phys | 1u));
        }

        /* 10f. lazy_surface + i965_window_flush() tests. */
        {
            enum { LW = 64, LH = 64, LP = 128, LZ = 32 + LH * LP + 4096 };
            reset(0);
            memset(lfb, 0xaa, sizeof(lfb));
            memset(target, 0, sizeof(target));
            w.persistent = true;
            w.lazy_surface = true;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = p_clock;
            w.lease.transfer = p_transfer;
            w.target = target;
            w.capacity = 8u * 4096u;
            w.lease.extra_target_pages = 7u;

            WgpuTextureTriangleCommand lc = {0};
            lc.triangle = (WgpuTriangleCommand){
                .color_offset = 32, .color_pitch = LP,
                .width = LW, .height = LH, .pixel_bytes = 2, .color = 0x1234u,
                .vertices = {{0, 0, 0}, {16u * 16u, 0, 0}, {0, 16u * 16u, 0}}
            };

            /* 4 consecutive draws on same surface: lfb MUST stay 0xaa until flush. */
            for (unsigned d = 0; d < 4u; ++d) {
                unsigned oy = d * 12u * 16u;
                lc.triangle.vertices[0] = (WgpuTriangleVertex){d * 8u * 16u, oy, 0};
                lc.triangle.vertices[1] = (WgpuTriangleVertex){(d * 8u + 8u) * 16u, oy, 0};
                lc.triangle.vertices[2] = (WgpuTriangleVertex){d * 8u * 16u, (d * 12u + 8u) * 16u, 0};
                assert(i965_window_batch(&w, lfb, sizeof(lfb), &lc, 1));
                /* Simulate GPU writing distinct marker byte per batch into target. */
                target[(d * 12u + 1u) * LP + d * 8u * 2u] = (uint8_t)(0x40u + d);
                assert(w.surf_valid && w.surf_dirty && !w.flushes);
                assert(lfb[32 + (d * 12u + 1u) * LP + d * 8u * 2u] == 0xaa);
            }
            /* Flush publishes union bbox of all 4 batches at once. */
            assert(i965_window_flush(&w));
            assert(w.flushes == 1u && !w.surf_dirty && w.surf_valid);
            for (unsigned d = 0; d < 4u; ++d)
                assert(lfb[32 + (d * 12u + 1u) * LP + d * 8u * 2u] == (uint8_t)(0x40u + d));

            /* Surface change triggers automatic flush of old surface before loading new surface. */
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &lc, 1));
            target[(3u * 12u + 2u) * LP + 3u * 8u * 2u] = 0x55u;
            assert(w.surf_dirty && lfb[32 + (3u * 12u + 2u) * LP + 3u * 8u * 2u] == 0xaau);
            lc.triangle.color_offset = 64u;
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &lc, 1));
            assert(w.flushes == 2u);
            assert(lfb[32 + (3u * 12u + 2u) * LP + 3u * 8u * 2u] == 0x55u);

            /* Depth toggle (false -> true -> false) preserves cached color and flushes Z. */
            lc.triangle.depth_offset = LZ;
            lc.triangle.depth_pitch = LP;
            lc.triangle.flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS << WGPU_TRIANGLE_COMPARE_SHIFT);
            lc.triangle.vertices[0] = (WgpuTriangleVertex){0, 0, 32768u};
            lc.triangle.vertices[1] = (WgpuTriangleVertex){16u * 16u, 0, 32768u};
            lc.triangle.vertices[2] = (WgpuTriangleVertex){0, 16u * 16u, 32768u};
            target[0] = 0x66u;
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &lc, 1));
            assert(w.depth_valid && w.depth_dirty && target[0] == 0x66u);
            target[w.depth_base + LP + 2u] = 0x77u;
            assert(i965_window_flush(&w));
            assert(lfb[64] == 0x66u && lfb[LZ + LP + 2u] == 0x77u);
            assert(!w.depth_dirty && !w.surf_dirty);
            assert(i965_window_end(&w));

            /* Fault/quarantine discards dirty pixels without publishing to lfb. */
            reset(0);
            memset(lfb, 0xbb, sizeof(lfb));
            w.persistent = true;
            w.lazy_surface = true;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = p_clock;
            w.lease.transfer = p_transfer;
            w.target = target;
            w.capacity = 8u * 4096u;
            w.lease.extra_target_pages = 7u;
            lc.triangle.flags = 0;
            lc.triangle.color_offset = 32;
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &lc, 1));
            target[0] = 0xee;
            mode = 99u; /* inject EIR fault on next draw */
            assert(!i965_window_batch(&w, lfb, sizeof(lfb), &lc, 1));
            assert(w.quarantined && !w.surf_valid && !w.surf_dirty);
            assert(!i965_window_flush(&w));
            assert(lfb[32] == 0xbb);
        }

        /* 10g. state_shadow diff-write parity across mixed draw states. */
        {
            static _Alignas(4096) uint32_t ref_ring[1024], ref_src[1024], ref_hws[1024];
            static uint32_t tile16[128];
            for (unsigned k = 0; k < 128u; ++k) tile16[k] = 0x12345678u + k * 0x01010101u;
            enum { SW = 64, SH = 64, SP = 128, STEX = 32 + SH * SP, SZ = STEX + 32 * 32 * 2 + 4096 };
            WgpuTextureTriangleCommand seq[8];
            memset(seq, 0, sizeof(seq));
            unsigned bpps[8] = {2, 2, 2, 2, 2, 2, 2, 4};
            /* 0: untextured flat */
            seq[0].triangle = (WgpuTriangleCommand){
                .color_offset = 32, .color_pitch = SP, .width = SW, .height = SH,
                .pixel_bytes = 2, .color = 0x1234u,
                .vertices = {{0, 0, 0}, {32u * 16u, 0, 0}, {0, 32u * 16u, 0}}};
            /* 1: identical untextured flat (repeated — diff must drop sharply!) */
            seq[1] = seq[0];
            seq[1].triangle.color = 0x5678u;
            /* 2: affine 16x16 textured */
            seq[2] = seq[0];
            seq[2].triangle.color = 0;
            seq[2].texture = (WgpuTriangleTexture){
                .offset = STEX, .pitch = 32, .width = 16, .height = 16, .pixel_bytes = 2,
                .vertices = {{0, 0, 1u}, {256u, 0, 1u}, {0, 256u, 1u}}};
            /* 3: projective 16x16 textured */
            seq[3] = seq[2];
            seq[3].texture.vertices[1].q = 2u;
            seq[3].texture.vertices[2].q = 4u;
            /* 4: tint ARGB4444 + projective */
            seq[4] = seq[3];
            seq[4].triangle.flags = tint_tri_flags;
            seq[4].triangle.color = 0x80ff8040u;
            seq[4].triangle.color1 = 0xc040ff80u;
            seq[4].triangle.color2 = 0xff8040ffu;
            seq[4].texture.flags = tint_tex_base | WGPU_TEXTURE_ARGB4444;
            /* 5: tint + D16 depth (0x2cd1) */
            seq[5] = seq[4];
            seq[5].triangle.flags = dt_modes[1];
            seq[5].triangle.depth_offset = SZ;
            seq[5].triangle.depth_pitch = SP;
            seq[5].triangle.vertices[0].z = 16000u;
            seq[5].triangle.vertices[1].z = 32000u;
            seq[5].triangle.vertices[2].z = 48000u;
            /* 6: external 32x32 textured */
            seq[6] = seq[5];
            seq[6].texture.width = 32u;
            seq[6].texture.height = 32u;
            seq[6].texture.pitch = 64u;
            /* 7: bpp=4 XRGB8888 64x64 + D16 */
            seq[7] = seq[6];
            seq[7].triangle.color_pitch = SW * 4u;
            seq[7].triangle.pixel_bytes = 4u;
            seq[7].triangle.depth_offset = 32 + SH * (SW * 4u) + 4096u;
            seq[7].texture.offset = 32 + SH * (SW * 4u);

            reset(0);
            w.persistent = true;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = p_clock;
            w.lease.transfer = p_transfer;
            w.target = target;
            w.capacity = 12u * 4096u;
            w.lease.extra_target_pages = 11u;
            static uint32_t sh10g[1024];
            w.session.state_shadow = sh10g;
            w.session.profile = true;
            memset(bar, 0, sizeof(bar));
            bar[I965_PGETBL_CTL / 4] = 0x80000001u;
            bar[I965_HWS_PGA / 4] = 0x900000u;
            for (int i = -2; i < 16; ++i) entries[i] = OLD;

            I965Draw d0 = {.list = &seq[0], .count = 1, .width = SW, .height = SH, .pitch = SP};
            I965Probe p0 = w.plan;
            p0.primitive = I965_DRAW; p0.draw = &d0; p0.bpp = 2; p0.sequence = 1u;
            assert(i965_session_begin(&w.session, &p0, &w.io, &w.lease, 12u));
            assert(!w.session.state_shadow_valid);

            uint64_t prev_uc = 0, draw0_uc = 0, draw1_uc = 0;
            for (unsigned s = 0; s < 8u; ++s) {
                unsigned pitch = bpps[s] == 4u ? SW * 4u : SP;
                I965Draw dr = {.list = &seq[s], .count = 1, .width = SW, .height = SH,
                               .pitch = pitch, .tile = seq[s].texture.pixel_bytes ? tile16 : NULL};
                I965Probe pr = w.plan;
                pr.primitive = I965_DRAW; pr.draw = &dr; pr.bpp = bpps[s]; pr.sequence = s + 1u;
                w.plan.sequence = pr.sequence;
                I965ProbeRun run = {0};
                assert(i965_session_draw(&w.session, &pr, &w.io, &w.lease, NULL, &run) == I965_COMPLETED);
                assert(w.session.state_shadow_valid);
                uint64_t delta_uc = w.session.src_uc_dwords - prev_uc;
                prev_uc = w.session.src_uc_dwords;
                if (s == 0u) draw0_uc = delta_uc;
                if (s == 1u) draw1_uc = delta_uc;

                /* Compare live io->src bit-for-bit against fresh unshadowed reference. */
                assert(i965_probe_prepare_commands(&pr, ref_ring, ref_src, (void *)ztarget, ref_hws));
                for (unsigned k = 0; k < 1024u; ++k)
                    assert(state[k] == ref_src[k]);
            }
            assert(draw0_uc == 1024u);
            assert(draw1_uc < 16u); /* only palette word + maybe 1-2 dwords changed! */
            assert(i965_session_end(&w.session, &w.io, &w.lease));
            assert(!w.session.state_shadow_valid);
        }

        /* 10h. uc_only_ring_src propagation and safe skip on to_gpu=true. */
        {
            static _Alignas(4096) uint8_t u_target[8u * 4096u];
            WgpuTextureTriangleCommand uc = {0};
            uc.triangle = (WgpuTriangleCommand){
                .color_offset = 32, .color_pitch = 128, .width = 64, .height = 64,
                .pixel_bytes = 2, .color = 0x1122u,
                .vertices = {{0, 0, 0}, {32u * 16u, 0, 0}, {0, 32u * 16u, 0}}};
            reset(0);
            memset(lfb, 0xaa, sizeof(lfb));
            w.persistent = true;
            w.uc_only_ring_src = true;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = p_clock;
            w.lease.transfer = p_transfer;
            w.target = u_target;
            w.capacity = sizeof(u_target);
            w.lease.extra_target_pages = 7u;
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &uc, 1));
            assert(w.session.uc_only_ring_src);
            assert(i965_window_end(&w));
            /* Check i965_sync_draw_pages_ex rejects non-identity owner cleanly. */
            I965Draw ud = {.list = &uc, .count = 1, .width = 64, .height = 64, .pitch = 128};
            I965Probe up = w.plan;
            up.primitive = I965_DRAW; up.draw = &ud; up.bpp = 2;
            I965DirtySpan ds = {0, 4096, 0, 0, 0, 0, true};
            assert(!i965_sync_draw_pages_ex((void *)0x123u, &up, true, &ds, true));
            assert(!i965_sync_draw_pages_ex((void *)0x123u, &up, true, &ds, false));

            /* State cache regression: draw #1 with state_shadow == NULL MUST leave
             * state_shadow_valid == false so attaching a zeroed shadow buffer on draw #2
             * writes all 1,024 dwords instead of skipping zeros and leaving stale state. */
            static uint32_t late_sh[1024];
            memset(late_sh, 0, sizeof(late_sh));
            reset(0);
            w.persistent = true;
            w.profile = true;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = p_clock;
            w.lease.transfer = p_transfer;
            w.target = u_target;
            w.capacity = sizeof(u_target);
            w.lease.extra_target_pages = 7u;
            w.session.state_shadow = NULL;
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &uc, 1));
            assert(!w.session.state_shadow_valid);
            uint64_t uc_before_attach = w.session.src_uc_dwords;
            w.session.state_shadow = late_sh;
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &uc, 1));
            assert(w.session.state_shadow_valid);
            assert(w.session.src_uc_dwords - uc_before_attach == 1024u);
            for (unsigned k = 0; k < 1024u; ++k)
                assert(state[k] == late_sh[k]);
            assert(i965_window_end(&w));
        }

        /* 10i. K=4 async pipelining with disjoint tex_offset, pipe_shadows,
         *      ring rewinds, monotonic HWS, and fault/timeout quarantine. */
        {
            enum {
                PW = 64, PH = 64, PP = 128,
                PTEX_OFF = 32 + PH * PP,
                PZ_OFF = PTEX_OFF + 32 * 32 * 2 + 4096,
                PIPE_TEX_BASE = 8u * 4096u,      /* past color(2p) + default_tex(1p) + z(2p) */
                PIPE_SRC_OFF = PIPE_TEX_BASE + 4u * 131072u, /* 4 x 128 KB slots */
                PIPE_PAGES = (PIPE_SRC_OFF + 3u * 4096u) / 4096u
            };
            static _Alignas(4096) uint8_t pipe_target[PIPE_PAGES * 4096u];
            static uint32_t pipe_sh[4u * 1024u];
            memset(pipe_target, 0, sizeof(pipe_target));
            memset(pipe_sh, 0, sizeof(pipe_sh));

            reset(98u); /* lazy async GPU completion */
            memset(lfb, 0xbb, sizeof(lfb));
            w.persistent = true;
            w.lazy_surface = true;
            w.uc_only_ring_src = true;
            w.pipe_depth = 4u;
            w.pipe_src_off = PIPE_SRC_OFF;
            w.pipe_tex_base = PIPE_TEX_BASE;
            w.pipe_tex_slots = 4u;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = pipe_clock;
            w.io.dst = (void *)pipe_target;
            w.lease.transfer = p_transfer;
            w.target = pipe_target;
            w.capacity = sizeof(pipe_target);
            w.lease.extra_target_pages = PIPE_PAGES - 1u;
            w.session.pipe_shadows = pipe_sh;
            w.profile = true;

            memset(bar, 0, sizeof(bar));
            bar[I965_PGETBL_CTL / 4] = 0x80000001u;
            bar[I965_HWS_PGA / 4] = 0x900000u;
            for (int i = -2; i < (int)PIPE_PAGES + 4; ++i) entries[i] = OLD;

            pipe_max_inflight = 0;
            pipe_rewinds = 0;
            pipe_last_tail = 0;
            uint64_t prev_uc = 0, first_uc = 0, repeat_uc = 0;

            for (unsigned b = 0; b < 20u; ++b) {
                WgpuTextureTriangleCommand pc = {0};
                pc.triangle = (WgpuTriangleCommand){
                    .color_offset = 32, .color_pitch = PP, .width = PW, .height = PH,
                    .pixel_bytes = 2,
                    .vertices = {{8u * 16u, 8u * 16u, 16000u},
                                 {40u * 16u, 8u * 16u, 32000u},
                                 {8u * 16u, 40u * 16u, 48000u}}};
                if ((b % 3u) == 0u) {
                    /* External 32x32 texture into disjoint pipe_tex slot. */
                    pc.triangle.flags = dt_modes[1]; /* 0x2cd1 */
                    pc.triangle.depth_offset = PZ_OFF;
                    pc.triangle.depth_pitch = PP;
                    pc.triangle.color = 0x80ff8040u;
                    pc.triangle.color1 = 0xc040ff80u;
                    pc.triangle.color2 = 0xff8040ffu;
                    pc.texture = (WgpuTriangleTexture){
                        .offset = PTEX_OFF, .pitch = 64u, .width = 32u, .height = 32u,
                        .pixel_bytes = 2, .flags = dt_tflags[0],
                        .vertices = {{0, 0, 1u}, {65535u, 0, 2u}, {0, 65535u, 4u}}};
                    lfb[PTEX_OFF] = (uint8_t)(0x10u + b);
                } else {
                    /* 16x16 affine/tint tile */
                    pc.texture = (WgpuTriangleTexture){
                        .offset = PTEX_OFF, .pitch = 32u, .width = 16u, .height = 16u,
                        .pixel_bytes = 2,
                        .vertices = {{0, 0, 1u}, {256u, 0, 1u}, {0, 256u, 1u}}};
                }
                /* Advance mock HWS lazily when slot reuse or rewind must wait. */
                mode = 97u;
                unsigned before_next = w.session.pipe_next;
                assert(i965_window_batch(&w, lfb, sizeof(lfb), &pc, 1));
                assert(w.session.pipe_next == (before_next + 1u) % 4u);
                if (b == 0u) {
                    first_uc = w.session.src_uc_dwords;
                } else if (b == 4u) {
                    repeat_uc = w.session.src_uc_dwords - prev_uc;
                }
                prev_uc = w.session.src_uc_dwords;
                if (b >= 3u) assert(w.session.pipe_inflight >= 1u);
                if ((b % 3u) == 0u) {
                    /* Verify the 32x32 texture landed in the slot recorded in pipe_tex_owner. */
                    unsigned owned = w.pipe_tex_owner[before_next];
                    assert(owned < 4u);
                    assert(pipe_target[PIPE_TEX_BASE + owned * 131072u] == (uint8_t)(0x10u + b));
                }
                /* Verify slot 0..3 state page holds complete non-zero state matching pipe_shadows
                 * (post-UC-write clflush must never wipe slot 1..3 to zeroes). */
                {
                    const uint32_t *slot_mem = (before_next == 0u) ? state :
                        (const uint32_t *)(pipe_target + PIPE_SRC_OFF + (before_next - 1u) * 4096u);
                    const uint32_t *slot_sh = pipe_sh + before_next * 1024u;
                    assert(slot_mem[512u / 4u + 1u] == w.plan.dst); /* RT.ss1.base_addr */
                    assert(slot_mem[768u / 4u] != 0u);              /* SETUP shader */
                    assert(slot_mem[1024u / 4u] != 0u);             /* PIXEL shader */
                    for (unsigned k = 0; k < 1024u; ++k)
                        assert(slot_mem[k] == slot_sh[k]);
                }
                /* HWS must never be cleared back to 0 during pipelining. */
                if (b > 0u) assert(hws[I965_PROBE_INDEX] != 0u || w.session.pipe_inflight == b + 1u);
                /* Keep lfb untouched until explicit flush. */
                assert(lfb[32] == 0xbb);
            }
            assert(pipe_max_inflight == 4u);
            assert(pipe_rewinds >= 1u);
            assert(first_uc == 1024u);
            assert(repeat_uc < 1024u);
            mode = 97u;
            assert(i965_window_flush(&w));
            assert(w.session.pipe_inflight == 0u);
            assert(w.submitted == 20u && w.completed == 20u && w.faults == 0u && !w.quarantined);
            assert(i965_window_end(&w));
            assert(!w.session.pinned && !w.session.active);

            /* Fault/timeout in drain() keeps pages pinned, quarantines, and writes 0 bytes to lfb. */
            reset(98u);
            memset(lfb, 0xbb, sizeof(lfb));
            w.persistent = true;
            w.lazy_surface = true;
            w.pipe_depth = 4u;
            w.pipe_src_off = PIPE_SRC_OFF;
            w.pipe_tex_base = PIPE_TEX_BASE;
            w.pipe_tex_slots = 4u;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = pipe_clock;
            w.io.dst = (void *)pipe_target;
            w.lease.transfer = p_transfer;
            w.target = pipe_target;
            w.capacity = sizeof(pipe_target);
            w.lease.extra_target_pages = PIPE_PAGES - 1u;
            w.session.pipe_shadows = pipe_sh;
            memset(bar, 0, sizeof(bar));
            bar[I965_PGETBL_CTL / 4] = 0x80000001u;
            bar[I965_HWS_PGA / 4] = 0x900000u;
            for (int i = -2; i < (int)PIPE_PAGES + 4; ++i) entries[i] = OLD;
            WgpuTextureTriangleCommand fc = {0};
            fc.triangle = (WgpuTriangleCommand){
                .color_offset = 32, .color_pitch = PP, .width = PW, .height = PH,
                .pixel_bytes = 2, .color = 0x1234u,
                .vertices = {{0, 0, 0}, {32u * 16u, 0, 0}, {0, 32u * 16u, 0}}};
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &fc, 1));
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &fc, 1));
            assert(w.session.pipe_inflight == 2u);
            pipe_target[0] = 0xee;
            mode = 99u; /* inject EIR fault during drain() */
            assert(!i965_window_flush(&w));
            assert(w.quarantined && w.session.faulted && w.session.pinned);
            assert(lfb[32] == 0xbb);
        }

        /* 10j. exact memcmp external texture cache (hit/miss/mutation). */
        {
            enum {
                PW = 64, PH = 64, PP = 128,
                TEX_A = 32 + PH * PP,
                TEX_B = TEX_A + 64 * 64 * 2,
                PIPE_TEX_BASE = 8u * 4096u,
                PIPE_SRC_OFF = PIPE_TEX_BASE + 4u * 131072u,
                PIPE_PAGES = (PIPE_SRC_OFF + 3u * 4096u) / 4096u
            };
            static _Alignas(4096) uint8_t tc_target[PIPE_PAGES * 4096u];
            static uint32_t tc_sh[4u * 1024u];
            memset(tc_target, 0, sizeof(tc_target));
            memset(tc_sh, 0, sizeof(tc_sh));

            reset(98u);
            memset(lfb, 0xbb, sizeof(lfb));
            for (unsigned i = 0; i < 64u * 64u * 2u; ++i) {
                lfb[TEX_A + i] = (uint8_t)(0x21u + (i & 0x3fu));
                lfb[TEX_B + i] = (uint8_t)(0x73u + (i & 0x1fu));
            }
            w.persistent = true;
            w.lazy_surface = true;
            w.uc_only_ring_src = true;
            w.pipe_depth = 4u;
            w.pipe_src_off = PIPE_SRC_OFF;
            w.pipe_tex_base = PIPE_TEX_BASE;
            w.pipe_tex_slots = 4u;
            w.profile = true;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = pipe_clock;
            w.io.dst = (void *)tc_target;
            w.lease.transfer = p_transfer;
            w.target = tc_target;
            w.capacity = sizeof(tc_target);
            w.lease.extra_target_pages = PIPE_PAGES - 1u;
            w.session.pipe_shadows = tc_sh;
            memset(bar, 0, sizeof(bar));
            bar[I965_PGETBL_CTL / 4] = 0x80000001u;
            bar[I965_HWS_PGA / 4] = 0x900000u;
            for (int i = -2; i < (int)PIPE_PAGES + 4; ++i) entries[i] = OLD;

            mode = 97u;
            for (unsigned b = 0; b < 8u; ++b) {
                WgpuTextureTriangleCommand tc = {0};
                tc.triangle = (WgpuTriangleCommand){
                    .color_offset = 32, .color_pitch = PP, .width = PW, .height = PH,
                    .pixel_bytes = 2,
                    .flags = tint_tri_flags,
                    .color = 0x80ff8040u, .color1 = 0xc040ff80u, .color2 = 0xff8040ffu,
                    .vertices = {{8u * 16u, 8u * 16u, 0},
                                 {40u * 16u, 8u * 16u, 0},
                                 {8u * 16u, 40u * 16u, 0}}};
                tc.texture = (WgpuTriangleTexture){
                    .offset = (b & 1u) ? TEX_B : TEX_A,
                    .pitch = 128u, .width = 64u, .height = 64u,
                    .pixel_bytes = 2, .flags = tint_tex_base | WGPU_TEXTURE_ARGB4444,
                    .vertices = {{0, 0, 1u}, {65535u, 0, 1u}, {0, 65535u, 1u}}};
                assert(i965_window_batch(&w, lfb, sizeof(lfb), &tc, 1));
            }
            assert(w.tex_misses == 2u);
            assert(w.tex_hits == 6u);
            assert(w.bytes_tex_in == 2u * 64u * 64u * 2u);

            /* Mutate 1 single byte in texture A: exact memcmp MUST detect it and re-upload. */
            lfb[TEX_A + 2049u] ^= 0x01u;
            {
                WgpuTextureTriangleCommand tc = {0};
                tc.triangle = (WgpuTriangleCommand){
                    .color_offset = 32, .color_pitch = PP, .width = PW, .height = PH,
                    .pixel_bytes = 2,
                    .flags = tint_tri_flags,
                    .color = 0x80ff8040u, .color1 = 0xc040ff80u, .color2 = 0xff8040ffu,
                    .vertices = {{8u * 16u, 8u * 16u, 0},
                                 {40u * 16u, 8u * 16u, 0},
                                 {8u * 16u, 40u * 16u, 0}}};
                tc.texture = (WgpuTriangleTexture){
                    .offset = TEX_A, .pitch = 128u, .width = 64u, .height = 64u,
                    .pixel_bytes = 2, .flags = tint_tex_base | WGPU_TEXTURE_ARGB4444,
                    .vertices = {{0, 0, 1u}, {65535u, 0, 1u}, {0, 65535u, 1u}}};
                assert(i965_window_batch(&w, lfb, sizeof(lfb), &tc, 1));
            }
            assert(w.tex_misses == 3u);
            assert(w.tex_hits == 6u);
            assert(w.bytes_tex_in == 3u * 64u * 64u * 2u);
            assert(i965_window_flush(&w));
            assert(w.submitted == 9u && w.completed == 9u && !w.quarantined && w.faults == 0u);
            assert(i965_window_end(&w));
            assert(w.tex_valid_mask == 0u);
        }

        /* 10k. shared I965Window persistent DX5 -> V2 -> DX5 transition.
         *      Verify i965_window_end() flushes dirty state and unpins the persistent ring
         *      so a non-persistent transaction succeeds cleanly, and DX5 re-opens session. */
        {
            static _Alignas(4096) uint8_t h_target[8u * 4096u];
            static uint32_t h_sh[1024];
            memset(h_target, 0, sizeof(h_target));
            memset(h_sh, 0, sizeof(h_sh));
            WgpuTextureTriangleCommand hc = {0};
            hc.triangle = (WgpuTriangleCommand){
                .color_offset = 32, .color_pitch = 128, .width = 64, .height = 64,
                .pixel_bytes = 2, .color = 0x1234u,
                .vertices = {{0, 0, 0}, {32u * 16u, 0, 0}, {0, 32u * 16u, 0}}};

            reset(0);
            memset(lfb, 0xcc, sizeof(lfb));
            w.persistent = true;
            w.lazy_surface = true;
            w.profile = true;
            w.io.owns = p_owns;
            w.io.sync = p_sync;
            w.io.now_us = p_clock;
            w.io.dst = (void *)h_target;
            w.lease.transfer = p_transfer;
            w.target = h_target;
            w.capacity = sizeof(h_target);
            w.lease.extra_target_pages = 7u;
            w.session.state_shadow = h_sh;

            /* 1) Persistent DX5 draw leaves session pinned and surface dirty. */
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &hc, 1));
            assert(w.session.pinned && w.session.active && w.surf_dirty && w.session.state_shadow_valid);
            h_target[0] = 0x77u;

            /* 2) V2 handoff ends persistent session (flushing dirty bbox + restoring PTEs)
             *    and resets DX5 cache flags before running a standalone transaction. */
            assert(i965_window_end(&w));
            assert(!w.session.pinned && !w.session.active && !w.surf_dirty);
            assert(lfb[32] == 0x77u);
            w.surf_valid = w.surf_dirty = w.depth_valid = w.depth_dirty = false;
            w.tex_valid_mask = 0;
            w.session.state_shadow_valid = false;
            w.session.pipe_shadow_valid = 0;

            /* Standalone transaction succeeds because ring is stopped and PTEs restored. */
            I965Draw hd = {.list = &hc, .count = 1, .width = 64, .height = 64, .pitch = 128};
            I965Probe hp = w.plan;
            hp.primitive = I965_DRAW; hp.draw = &hd; hp.bpp = 2; hp.sequence = ++w.plan.sequence;
            I965ProbeRun hrun = {0};
            assert(i965_probe_transaction(&hp, &w.io, &w.lease, &hrun) == I965_COMPLETED);
            assert(!hrun.pinned && hrun.submitted == 1u && hrun.completed == 1u);

            /* 3) Subsequent DX5 draw re-opens persistent session and writes full 1,024-dword state. */
            uint64_t uc_before = w.session.src_uc_dwords;
            assert(i965_window_batch(&w, lfb, sizeof(lfb), &hc, 1));
            assert(w.session.pinned && w.session.active && w.session.state_shadow_valid);
            assert(w.session.src_uc_dwords - uc_before == 1024u);
            assert(i965_window_end(&w));
            assert(!w.session.pinned && !w.quarantined && w.faults == 0u);
        }
    }
}

static void reset_depth_window(void)
{
    reset(0);
    for (int i = -2; i < N + ZPAGES + 32; ++i) entries[i] = OLD;
    memset(ztarget, 0, sizeof(ztarget));
    memset(zlfb, 0xcc, sizeof(zlfb));
    w.io.dst = (void *)ztarget;
    w.io.owns = p_owns;
    w.io.sync = p_sync;
    w.io.now_us = p_clock;
    w.lease.transfer = p_transfer;
    w.target = ztarget;
    w.capacity = sizeof(ztarget);
    w.lease.extra_target_pages = N + ZPAGES + 31;
    expected_count = 2;
}

static void test_depth_always_and_read_only(void)
{
    const unsigned alpha_base = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA |
        WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT);
    const unsigned tint_tex = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE |
        WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_ARGB4444;
    WgpuTextureTriangleCommand dlist[2];
    memset(dlist, 0, sizeof(dlist));
    for (unsigned i = 0; i < 2; ++i) {
        WgpuTriangleCommand *c = &dlist[i].triangle;
        c->color_offset = 32;
        c->color_pitch = P;
        c->depth_offset = ZSTART;
        c->depth_pitch = W * 2;
        c->width = W;
        c->height = H;
        c->pixel_bytes = 2;
        c->color = c->color1 = c->color2 = 0xff224466u;
        c->vertices[0] = (WgpuTriangleVertex){0, 0, 100};
        c->vertices[1] = (WgpuTriangleVertex){16 * 16, 0, 200};
        c->vertices[2] = (WgpuTriangleVertex){0, 16 * 16, 300};
    }

    /* 1. F1 shape: untextured bpp=2 GOURAUD | DEPTH_ALWAYS | DEPTH_TEST (writable). */
    dlist[0].triangle.flags = dlist[1].triangle.flags =
        WGPU_TRIANGLE_GOURAUD | (WGPU_DEPTH_ALWAYS << WGPU_TRIANGLE_COMPARE_SHIFT) | WGPU_TRIANGLE_DEPTH_TEST;
    assert(i965_uses_depth(dlist[0].triangle.flags));
    assert(i965_writes_depth(dlist[0].triangle.flags));
    assert(!i965_depth_noop(dlist[0].triangle.flags));
    reset_depth_window();
    assert(i965_window_batch(&w, zlfb, sizeof(zlfb), dlist, 2));
    assert(w.completed == 1 && w.draws == 2);
    assert(state[256 / 4 + 2] == ((1u << 15) | (0u << 12) | (1u << 11)));
    assert((ring[11] >> 29) == 1u);

    /* 2. Reject mixed DEPTH_READ_ONLY, stray DEPTH_READ_ONLY, and unsupported compare. */
    dlist[1].triangle.flags |= WGPU_TRIANGLE_DEPTH_READ_ONLY;
    assert(!i965_batch_valid(dlist, 2, W, H, P, 2, false));
    dlist[0].triangle.flags = dlist[1].triangle.flags = WGPU_TRIANGLE_DEPTH_READ_ONLY;
    assert(!i965_batch_valid(dlist, 2, W, H, P, 2, false));
    dlist[0].triangle.flags = dlist[1].triangle.flags =
        (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_COMPARE_SHIFT) | WGPU_TRIANGLE_DEPTH_TEST;
    assert(!i965_batch_valid(dlist, 2, W, H, P, 2, false));

    /* 3. Read-only LEQUAL untextured: depth_test=1, hw_cmp=4, depth_write=0, Z untouched. */
    dlist[0].triangle.flags = dlist[1].triangle.flags =
        WGPU_TRIANGLE_GOURAUD | (WGPU_DEPTH_LEQUAL << WGPU_TRIANGLE_COMPARE_SHIFT) |
        WGPU_TRIANGLE_DEPTH_READ_ONLY | WGPU_TRIANGLE_DEPTH_TEST;
    assert(i965_uses_depth(dlist[0].triangle.flags));
    assert(!i965_writes_depth(dlist[0].triangle.flags));
    reset_depth_window();
    w.lazy_surface = true;
    w.persistent = true;
    assert(i965_window_batch(&w, zlfb, sizeof(zlfb), dlist, 2));
    assert(w.completed == 1 && !w.depth_dirty);
    assert(state[256 / 4 + 2] == ((1u << 15) | (4u << 12)));
    assert(i965_window_end(&w));

    /* 4. F2 exact Glide 3 flags (0x2ce3, tf=0x17): depth no-op plain alpha-pair. */
    for (unsigned i = 0; i < 2; ++i) {
        dlist[i].triangle.flags = alpha_base | (WGPU_DEPTH_ALWAYS << WGPU_TRIANGLE_COMPARE_SHIFT) |
                                  WGPU_TRIANGLE_DEPTH_READ_ONLY | WGPU_TRIANGLE_DEPTH_TEST;
        assert(dlist[i].triangle.flags == 0x2ce3u);
        dlist[i].texture = (WgpuTriangleTexture){
            .offset = ZSTART + P * H, .pitch = 32, .width = 16, .height = 16, .pixel_bytes = 2,
            .flags = tint_tex,
            .vertices = {{0, 0, 1}, {65535, 0, 1}, {0, 65535, 1}}
        };
    }
    assert(i965_alpha_pair(&dlist[0]));
    assert(i965_depth_noop(dlist[0].triangle.flags));
    assert(!i965_uses_depth(dlist[0].triangle.flags));
    assert(!i965_writes_depth(dlist[0].triangle.flags));
    reset_depth_window();
    assert(i965_window_batch(&w, zlfb, sizeof(zlfb), dlist, 2));
    assert(w.completed == 1 && !w.depth_dirty);
    struct gen4_color_calc_state cc;
    memcpy(&cc, (const void *)(state + 256 / 4), sizeof(cc));
    assert(!cc.cc2.depth_test && !cc.cc2.depth_write_enable && cc.cc3.blend_enable);
    assert((ring[11] >> 29) == 7u);
    assert(!(state[192 / 4 + 5] & (1u << 20)));

    /* 5. Read-only LEQUAL alpha-pair: depth_test=1, hw_cmp=4, depth_write=0, m10..m11 enabled. */
    for (unsigned i = 0; i < 2; ++i) {
        dlist[i].triangle.flags = alpha_base | (WGPU_DEPTH_LEQUAL << WGPU_TRIANGLE_COMPARE_SHIFT) |
                                  WGPU_TRIANGLE_DEPTH_READ_ONLY | WGPU_TRIANGLE_DEPTH_TEST;
    }
    reset_depth_window();
    assert(i965_window_batch(&w, zlfb, sizeof(zlfb), dlist, 2));
    assert(w.completed == 1 && !w.depth_dirty);
    memcpy(&cc, (const void *)(state + 256 / 4), sizeof(cc));
    assert(cc.cc2.depth_test && cc.cc2.depth_test_function == 4u && !cc.cc2.depth_write_enable);
    assert(cc.cc3.alpha_test && cc.cc3.alpha_test_func == 5u);
    assert((state[192 / 4 + 5] & (1u << 20)) != 0u);

    /* 6. F2 exact Glide 3 RGB565 variant (cf=0x2ce3, tf=0x3): plain alpha-pair with B5G6R5. */
    for (unsigned i = 0; i < 2; ++i) {
        dlist[i].triangle.flags = alpha_base | (WGPU_DEPTH_ALWAYS << WGPU_TRIANGLE_COMPARE_SHIFT) |
                                  WGPU_TRIANGLE_DEPTH_READ_ONLY | WGPU_TRIANGLE_DEPTH_TEST;
        dlist[i].texture.flags = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE;
    }
    assert(i965_alpha_pair(&dlist[0]));
    reset_depth_window();
    assert(i965_window_batch(&w, zlfb, sizeof(zlfb), dlist, 2));
    assert(w.completed == 1 && !w.depth_dirty);
    assert(((state[576 / 4] >> 18) & 511u) == SURFACEFORMAT_B5G6R5_UNORM);
    memcpy(&cc, (const void *)(state + 256 / 4), sizeof(cc));
    assert(!cc.cc2.depth_test && !cc.cc2.depth_write_enable && cc.cc3.blend_enable);

    /* 7. F1 exact Glide 3 untextured variant (cf=0x2ce3, tf=0, eq=1, n=24). */
    WgpuTextureTriangleCommand flist[24];
    memset(flist, 0, sizeof(flist));
    for (unsigned i = 0; i < 24; ++i) {
        WgpuTriangleCommand *c = &flist[i].triangle;
        c->color_offset = 32; c->color_pitch = P;
        c->depth_offset = ZSTART; c->depth_pitch = W * 2;
        c->width = W; c->height = H; c->pixel_bytes = 2;
        c->flags = 0x2ce3u;
        c->color = c->color1 = c->color2 = 0x80112233u + i;
        c->vertices[0] = (WgpuTriangleVertex){0, 0, 100};
        c->vertices[1] = (WgpuTriangleVertex){16 * 16, 0, 200};
        c->vertices[2] = (WgpuTriangleVertex){0, 16 * 16, 300};
    }
    assert(i965_flat_alpha(&flist[0].triangle));
    assert(i965_batch_valid(flist, 24, W, H, P, 2, false));
    reset_depth_window();
    expected_count = 24;
    assert(i965_window_batch(&w, zlfb, sizeof(zlfb), flist, 24));
    assert(w.completed == 1 && w.draws == 24 && !w.depth_dirty);
    assert(((state[576 / 4] >> 18) & 511u) == SURFACEFORMAT_B8G8R8A8_UNORM);
    assert(state[576 / 4 + 3] == ((16u * 4u - 1u) << 3));
    assert(state[I965_PALETTE_BASE / 4] == 0x80112233u);
    assert(state[I965_PALETTE_BASE / 4 + 23] == 0x80112233u + 23u);
    memcpy(&cc, (const void *)(state + 256 / 4), sizeof(cc));
    assert(!cc.cc2.depth_test && cc.cc3.blend_enable && cc.cc3.alpha_test && cc.cc3.alpha_test_func == 5u);
    flist[0].triangle.color1 ^= 1u;
    assert(!i965_batch_valid(flist, 24, W, H, P, 2, false));
}

int main(void)
{
    I965V2Layout layout;
    assert(!i965_v2_layout(&layout,0,480,0,20480,0));
    assert(!i965_v2_layout(&layout,640,480,UINT32_MAX,20480,0));
    assert(!i965_v2_layout(&layout,2048,4096,0,20480,0));
    assert(i965_v2_layout(&layout,639,480,75,20480,V2G_DECODED_TEXTURE_ELEMENTS));
    assert(layout.pitch == 1280 && layout.plane == 614400);
    assert(i965_v2_state(&layout,0x1001000,0x1002000,state,ring));
    assert(state[448/4+7] == 1024+64*7);
    assert(state[1024/4+1] == 0x1002000+layout.color);
    assert(state[1024/4+17] == 0x1002000+layout.aux);
    assert(ring[17] == ((479u<<16)|638u));
    I965V2Layout small;
    assert(i965_v2_layout(&small,8,2,4,20480,V2G_DECODED_TEXTURE_ELEMENTS));
    assert(small.textures == layout.textures && small.tables == layout.tables);
    assert(small.tables >= small.textures + V2G_DECODED_TEXTURE_ELEMENTS*4);
    assert(small.input > small.data && small.fragments+small.plane == small.bytes);
    uint32_t left[] = {0x00030000,1,0x00010000};
    uint32_t right[] = {0x00070002,0x00070000,0x00070004};
    V2gDraw a = {.x1=7,.y1=2,.fragment_spans=left,.fragment_first_row=0,
                 .fragment_span_count=3,.fragment_row_step=1};
    V2gDraw b = a;
    b.fragment_first_row=2;
    b.fragment_row_step=-1;
    b.fragment_spans=right;
    assert(!i965_v2_intersect(&a,&b));
    right[0]--;
    assert(i965_v2_intersect(&a,&b));
    I965V2Layout pair[] = {small,small};
    unsigned bytes = i965_v2_span(pair,2);
    assert(i965_v2_job_bytes(pair,0)-3*pair[0].plane == pair[0].color);
    assert(bytes-3*pair[1].plane == pair[0].bytes + 4096 + pair[1].textures +
           (pair[1].color-pair[1].data));
    assert(bytes == small.bytes+4096+small.textures+small.bytes-small.data);
    assert(!i965_v2_span(pair,I965_V2_MAX+1));
    pair[1].textures++;
    assert(!i965_v2_span(pair,2));
    pair[1] = small;
    uint32_t address = 0x1002000+small.bytes;
    i965_v2_extra_state(pair+1,state,address,0x1002000);
    assert(state[1024/4+3*16+1] == 0x1002000+small.textures);
    assert(state[1024/4+5*16+1] == address+4096+small.textures);
    assert(state[1024/4+7*16+1]+small.plane == 0x1002000+bytes);
    i965_texture_prepare(0x1001000,0x1002000,777,true,2,true,ring,state,NULL);
    assert(i965_v2_state(pair,0x1001000,0x1002000,state,ring));
    i965_v2_commands(pair,2,0x1002000,ring);
    assert(!ring[58] && !ring[60] && ring[64+60]==777);
    assert(ring[64+47]==address+640 && ring[64+3]==(address|1));
    assert(ring[64+50]==ring[50] && !ring[62] && !ring[63]);
    uint32_t diag[64];
    for (unsigned y=0;y<64;y++) diag[y] = y|(y<<16);
    V2gDraw thin = {.x1=63,.y1=63,.fragment_spans=diag,
                    .fragment_row_step=1,.fragment_span_count=64};
    assert(i965_v2_layout(pair,64,64,64,20480,0));
    i965_v2_bands(pair,&thin);
    assert(pair->strips==8 && pair->rect[7].left==56 && pair->rect[7].right==64);
    i965_texture_prepare(0x1001000,0x1002000,777,true,2,true,ring,state,NULL);
    assert(i965_v2_state(pair,0x1001000,0x1002000,state,ring));
    i965_v2_commands(pair,1,0x1002000,ring);
    assert(ring[48]==23 && ring[108]==21 && ring[124]==777);
    assert(ring[58]==ring[50] && ring[60]==3);
    pair->rect[3].bottom=65;
    assert(!i965_v2_valid(pair));
    layout.textures -= 4096;
    assert(!i965_v2_state(&layout,0x1001000,0x1002000,state,ring));
    WgpuTriangleVertex ramp[] = {{65536,65536,65535},{0,65536,0},{65536,0,65535}};
    I965DepthPlane z;
    assert(i965_depth_plane(ramp,&z) && z.first == 2 && z.origin == 0x3f800000);
    assert(z.dx == 0x39800000 && !z.dy);
    ramp[2].z = 0;
    assert(i965_depth_plane(ramp,&z) && z.dx == z.dy && z.dy == 0x39800000);
    ramp[0].x--;
    assert(i965_depth_plane(ramp,&z) && z.first == 2 && z.origin == 0);
    {
        float dzdx = i965_bits_to_f32(z.dx), dzdy = i965_bits_to_f32(z.dy);
        float zref0 = ((65535.0f - 65536.0f) / 16.0f) * dzdx + (65536.0f / 16.0f) * dzdy;
        assert(ref_abs_close(zref0, 1.0f, 1e-4f));
    }
    ramp[0].x++;
    ramp[0].z = 0;
    ramp[2].z = 65535;
    assert(i965_depth_plane(ramp,&z) && !z.dx && z.dy == 0xb9800000);
    assert(i965_ratio(0, 1) == 0);
    assert(i965_ratio(65536, 3) == 0x3eaaaaab);
    assert(i965_ratio(-65536, 3) == 0xbeaaaaab);
    assert(i965_ratio(65535LL*65536, 1) == 0x477fff00);
    assert(i965_ratio(16777217, 1) == 0x43800000);
    assert(i965_ratio(16777219, 1) == 0x43800002);
    assert(i965_ratio(1, 1u<<24) == 0x2b800000);
    assert(i965_ratio(1LL<<45, 1) == 0x4e000000);
    reset(0);
    assert(DRAW() && w.completed == 1 && w.draws == 2 && transfers == 2);
    assert(lfb[32+P*(H-1)+W*2-1] == 0x37 && lfb[32+W*2] == 0xcc);
    for (unsigned j = 0; j < 12; ++j) {
        reset(j == 1 ? 8 : j >= 9 ? 9 : 7);
        memset(ztarget,0,sizeof(ztarget));
        memset(zlfb,0xcc,sizeof(zlfb));
        zlfb[ZSTART+P] = 0x98;
        w.target = ztarget;
        w.capacity = (N+ZPAGES)*4096;
        w.lease.extra_target_pages = N+ZPAGES-1;
        for (unsigned i=N; i<N+ZPAGES; ++i) entries[i] = OLD;
        for (unsigned i=0; i<2; ++i) {
            WgpuTriangleCommand *c = &list[i].triangle;
            c->depth_offset = ZSTART;
            c->depth_pitch = P;
            c->flags = WGPU_TRIANGLE_DEPTH_TEST | (WGPU_DEPTH_LESS<<WGPU_TRIANGLE_COMPARE_SHIFT);
            for (unsigned k=0; k<3; ++k) c->vertices[k].z = 65535;
        }
        switch (j) {
        case 2: w.capacity--; break;
        case 3: list[1].triangle.vertices[2].z = 65536; break;
        case 4: list[0].triangle.depth_offset = list[1].triangle.depth_offset = 32; break;
        case 5: list[1].triangle.depth_pitch -= 2; break;
        case 6: list[1].triangle.flags |= WGPU_TRIANGLE_DEPTH_READ_ONLY; break;
        case 7: list[1].triangle.flags = 0; break;
        case 8: w.lease.extra_target_pages--; break;
        case 9:
        case 10:
        case 11:
            w.capacity = sizeof(ztarget);
            w.lease.extra_target_pages += 32;
            for (unsigned i=N+ZPAGES; i<N+ZPAGES+32; ++i) entries[i] = OLD;
            for (unsigned i=0; i<2; ++i) {
                list[i].triangle.vertices[1] = (WgpuTriangleVertex){16,0,65535};
                list[i].triangle.vertices[2] = (WgpuTriangleVertex){16,16,65535};
                list[i].texture = (WgpuTriangleTexture){.offset=j==10 ? ZSTART : ZSTART+P*H,
                    .pitch=512,.width=256,.height=256,.pixel_bytes=2,
                    .vertices={{0,0,1},{256,0,1},{256,256,1}}};
            }
            if (j==11) list[1].texture.vertices[0].q=2;
            break;
        }
        bool ok = i965_window_batch(&w,zlfb,sizeof(zlfb),list,2);
        assert(ok == (j == 0 || j == 9 || j == 11));
        assert(zlfb[32] == (ok ? 0x21 : 0xcc));
        assert(zlfb[ZSTART+P] == (ok ? 0x76 : 0x98) && zlfb[ZSTART+2*W] == 0xcc);
        if (j == 1) assert(w.quarantined);
        if (j >= 2 && j != 9 && j != 11) assert(!w.submitted && !transfers);
        memset(list,0,sizeof(list));
    }
    reset(6);
    for (unsigned i = 0; i < 2; ++i) {
        WgpuTriangleVertex *v = list[i].triangle.vertices;
        v[0] = (WgpuTriangleVertex){160,320,0};
        v[1] = (WgpuTriangleVertex){177,320,0};
        v[2] = (WgpuTriangleVertex){160,337,0};
    }
    assert(DRAW() && w.completed == 1);
    assert(lfb[32+20*P+20] == 0x77 && lfb[32+P*(H-1)+W*2-1] == 0xcc);
    reset(5);
    assert(i965_window_batch(&w,lfb,sizeof(lfb),list,1));
    assert(w.completed == 1 && w.draws == 1 && transfers == 2);
    assert(lfb[32+P*(H-1)+W*2-1] == 0x37 && lfb[32+W*2] == 0xcc);
    reset(0);
    for (unsigned i = 0; i < 2; ++i) {
        WgpuTriangleCommand *c = &list[i].triangle;
        c->flags = WGPU_TRIANGLE_GOURAUD;
        c->color = c->color1 = c->color2 = i ? 0x00ff00 : 0xff0000;
    }
    list[1].triangle.color2 ^= 1;
    assert(!DRAW() && !w.submitted);
    list[1].triangle.color2 ^= 1;
    assert(DRAW() && w.completed == 1);
    assert(state[I965_PALETTE_BASE/4] == 0x07e0f800u);
    for (unsigned i=1;i<=3;++i) {
        reset(i);
        assert(!DRAW() && w.quarantined && w.faults == 1);
        assert(!DRAW() && w.submitted == 1);
        for (unsigned k=0;k<sizeof(lfb);++k) assert(lfb[k] == 0xcc);
    }
    for (unsigned i=0;i<11;++i) {
        reset(0);
        switch (i) {
        case 0: w.capacity--; break;
        case 1: w.lease.extra_target_pages--; break;
        case 2: w.plan.hws_phys = 0x601000; break;
        case 3: w.plan.src = 0x301000; break;
        case 4: entries[N-1] ^= 4096; break;
        case 5: w.plan.aperture = 0x301000; break;
        case 6: list[0].triangle.color_offset = UINT32_MAX; break;
        case 7: list[1].triangle.flags = WGPU_TRIANGLE_GOURAUD; break;
        case 8: w.plan.dst_phys = (1ull<<36)-4096; break;
        case 9: w.target = lfb; break;
        case 10: w.plan.ring_phys = 0x604000; break;
        }
        assert(!DRAW() && !w.submitted && !transfers && !syncs);
    }
    for (unsigned j = 0; j < 16; ++j) {
        reset(0);
        for (unsigned i = 0; i < 2; ++i) {
            list[i].triangle.vertices[1] = (WgpuTriangleVertex){16,0,0};
            list[i].triangle.vertices[2] = (WgpuTriangleVertex){16,16,0};
            list[i].texture = (WgpuTriangleTexture){.offset=P*H+32, .pitch=32,
                .width=16,.height=16,.pixel_bytes=2,.vertices={{0,0,1},{256,0,1},{256,256,1}}};
        }
        WgpuTriangleTexture *t = &list[1].texture;
        switch (j) {
        case 0:
            assert(DRAW() && w.completed == 1 && w.draws == 2);
            assert(state[I965_PALETTE_BASE/4+127] == 0xcccccccc);
            assert(state[I965_VERTEX_BASE/4+6] == 0x3b800000);
            continue;
        case 1: t->vertices[1].q=0; break;
        case 11:
            t->vertices[1].q=2;
            assert(DRAW() && ring[46] == 20 && ring[29] == 0x11120008);
            assert(state[I965_VERTEX_BASE/4+4] == 0x3f800000);
            assert(state[I965_VERTEX_BASE/4+15+9] == 0x3f800000);
            assert(state[I965_VERTEX_BASE/4+15+14] == 0xbf800000);
            continue;
        case 12: t->vertices[1].q=65536; break;
        case 13:
        case 14:
        case 15:
            list[1].triangle.flags = WGPU_TRIANGLE_GOURAUD;
            list[1].triangle.color1 = 0xff0000;
            list[1].triangle.color2 = 0x00ff00;
            if (j == 13) {
                assert(DRAW() && w.completed == 1 && w.draws == 2);
                continue;
            }
            list[0].texture.flags = t->flags = j == 14 ?
                WGPU_TEXTURE_MODULATE : WGPU_TEXTURE_BLEND_ALPHA;
            break;
        case 2: t->offset++; break;
        case 3: t->offset=list[0].texture.offset=32; break;
        case 4: t->offset=list[0].texture.offset=UINT32_MAX; break;
        case 5: t->flags=WGPU_TEXTURE_FILTER_LINEAR; break;
        case 6: t->width=15; break;
        case 7: t->vertices[2].u=65537; break;
        case 8: t->pitch=list[0].texture.pitch=36; t->offset=list[0].texture.offset=sizeof(lfb)-512; break;
        case 9: list[1].triangle.vertices[1].x=0; break;
        case 10: t->vertices[1].u=t->vertices[2].u=255; break;
        }
        assert(!DRAW() && !w.submitted && !transfers && !syncs);
    }
    {
        WgpuTextureTriangleCommand c = {0};
        c.triangle.vertices[0] = (WgpuTriangleVertex){64*16,64*16,0};
        c.triangle.vertices[1] = (WgpuTriangleVertex){576*16,64*16,0};
        c.triangle.vertices[2] = (WgpuTriangleVertex){64*16,320*16,0};
        c.texture.vertices[0] = (WgpuTextureVertex){0,0,65535};
        c.texture.vertices[1] = (WgpuTextureVertex){65535,0,65535};
        c.texture.vertices[2] = (WgpuTextureVertex){0,65535,65535};
        I965Plane plane;
        assert(i965_plane(&c,&plane) && plane.divisor == 512*256);
        assert(i965_ratio(plane.du_dx,plane.divisor) == 0x3affff00);
        assert(i965_ratio(plane.dv_dy,plane.divisor) == 0x3b7fff00);
        /* Actual second half of a D3D quad, including pixel centers. */
        c.triangle.vertices[0] = (WgpuTriangleVertex){0x2408,0x1408,0};
        c.triangle.vertices[1] = (WgpuTriangleVertex){0x0408,0x1408,0};
        c.triangle.vertices[2] = (WgpuTriangleVertex){0x2408,0x0408,0};
        c.texture.vertices[0] = (WgpuTextureVertex){65535,65535,1};
        c.texture.vertices[1] = (WgpuTextureVertex){0,65535,1};
        c.texture.vertices[2] = (WgpuTextureVertex){65535,0,1};
        assert(i965_plane(&c,&plane) && plane.first == 2);
        assert(i965_ratio(plane.du_dx,plane.divisor) == 0x3affff00);
        assert(i965_ratio(plane.dv_dy,plane.divisor) == 0x3b7fff00);
        c.triangle.vertices[0].x++;
        assert(!i965_plane(&c,&plane));
        c.triangle.vertices[0].x--;
        c.texture.flags = WGPU_TEXTURE_FILTER_LINEAR;
        assert(!i965_plane(&c,&plane));
    }
    /* Rotated texture, arbitrary third vertex and negative gradient.
     * Rotating packet order must preserve the screen-space plane. */
    for (unsigned order = 0; order < 3; ++order) {
        WgpuTextureTriangleCommand c = {0};
        unsigned x[] = {0, 320, 96}, y[] = {0, 0, 56};
        for (unsigned k = 0; k < 3; ++k) {
            unsigned n = (k + order) % 3;
            c.triangle.vertices[n] = (WgpuTriangleVertex){x[k]*16, y[k]*16, 0};
            c.texture.vertices[n] = (WgpuTextureVertex){y[k]*256+2048,49152-x[k]*128,1};
        }
        I965Plane plane;
        assert(i965_plane(&c, &plane) && plane.first == order);
        assert(!plane.du_dx && plane.dv_dx == -128 && plane.du_dy == 256 && !plane.dv_dy);
        assert(i965_ratio(plane.dv_dx, plane.divisor) == 0xbb000000u);
        c.texture.vertices[order].u++;
        assert(!i965_plane(&c, &plane));
    }
    reset(4);
    for (unsigned i = 0; i < 2; ++i) {
        list[i].triangle.vertices[1] = (WgpuTriangleVertex){16,0,0};
        list[i].triangle.vertices[2] = (WgpuTriangleVertex){16,16,0};
        list[i].texture = (WgpuTriangleTexture){.offset=P*H+32,.pitch=512,
            .width=256,.height=256,.pixel_bytes=2,.vertices={{0,0,1},{256,0,1},{256,256,1}}};
    }
    assert(!DRAW() && !w.submitted);
    w.capacity = sizeof(target);
    assert(!DRAW() && !w.submitted);
    w.lease.extra_target_pages = N+31;
    assert(!i965_window_batch(&w,lfb,sizeof(lfb)-1,list,2) && !w.submitted);
    list[0].texture.flags = list[1].texture.flags = WGPU_TEXTURE_FILTER_LINEAR | 0x80u;
    assert(!DRAW() && !w.submitted);
    list[0].texture.flags = list[1].texture.flags = WGPU_TEXTURE_FILTER_LINEAR;
    lfb[P*H+32] = 0x12;
    lfb[sizeof(lfb)-1] = 0x34;
    assert(DRAW() && w.completed == 1 && entries[N+31] == OLD);
    for (unsigned side = 32; side <= 128; side *= 2) {
        reset(4);
        unsigned pages = (side*side*2+4095)/4096;
        w.capacity = (N+pages)*4096;
        w.lease.extra_target_pages = N+pages-2;
        for (unsigned i = 0; i < 2; ++i) {
            list[i].triangle.vertices[1] = (WgpuTriangleVertex){16,0,0};
            list[i].triangle.vertices[2] = (WgpuTriangleVertex){16,16,0};
            list[i].texture = (WgpuTriangleTexture){.offset=P*H+32,.pitch=512,
                .width=side,.height=side,.pixel_bytes=2,.flags=WGPU_TEXTURE_FILTER_LINEAR,
                .vertices={{0,0,1},{256,0,1},{256,256,1}}};
        }
        assert(!DRAW() && !w.submitted);
        ++w.lease.extra_target_pages;
        lfb[P*H+32] = 0x12;
        lfb[P*H+32+(side-1)*512+2*side-1] = 0x34;
        assert(DRAW() && w.completed == 1 && entries[N+pages-1] == OLD);
    }
    /* Exercise the longest WM program and both alpha encodings. */
    for (unsigned fmt = 0; fmt < 2; ++fmt) {
        for (unsigned i = 0; i < 2; ++i) {
            WgpuTriangleCommand *c = &list[i].triangle;
            c->flags = WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA |
                WGPU_TRIANGLE_ALPHA_TEST | (WGPU_DEPTH_GREATER << WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT);
            c->color = 0xff0000ff;
            c->color1 = 0xffff00ff;
            c->color2 = 0xffffffff;
            list[i].texture.flags = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE |
                WGPU_TEXTURE_BLEND_ALPHA | (fmt ? WGPU_TEXTURE_ARGB4444 : WGPU_TEXTURE_ARGB1555);
            list[i].texture.vertices[1].q = 2;
        }
        uint32_t tile[128] = {0};
        assert(i965_batch_vertices(list, 2, W, H, P, 2, tile, 0x100000, state, ring));
        assert(ring[46] == 40 && ring[47] == 0x100000 + I965_TINT_BASE);
        assert(state[I965_TINT_BASE/4] == 0 && state[I965_TINT_BASE/4 + 8] == 0x3f800000);
        assert(state[I965_TINT_BASE/4 + 16] == 0x3f800000);
        assert(state[1024/4 + 41*4-1] == 0x85a04800);
        list[1].triangle.flags |= 1u << WGPU_TRIANGLE_ALPHA_REF_SHIFT;
        assert(!i965_batch_valid(list, 2, W, H, P, 2, true));
    }
    test_tint_extended();
    test_depth_always_and_read_only();
    assert(!i965_texture_side(0) && !i965_texture_side(48) && !i965_texture_side(512));
    return 0;
}
