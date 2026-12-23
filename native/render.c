/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include "render_gen8.h"
#include "render_universal.h"
#include "render_virgl.h"
#include "render.h"
#include "gpu_universal/intel_965_window.h"

/* One PC per native runtime. Only the platform owning the reserved
 * pages may attach, before the first guest instruction. */
static I965Window *gm965_window;
static void *gm965_lfb;
static uint32_t gm965_bytes;

bool bare_render_gm965_attach(I965Window *window, void *lfb)
{
    if (!lfb || lfb != gm965_lfb || (gm965_window && gm965_window->busy))
        return false;
    if (window && (gm965_window || window->busy || window->quarantined))
        return false;
    gm965_window = window;
    return true;
}
#include "x86.h"
#include "wgpu.h"
#include <stdlib.h>
#include <string.h>

static bool render_open(void *opaque, WgpuInfo *info)
{
    (void)opaque;
    const BareGpuDriverCaps *caps = bare_gpu_driver_caps();
    *info = (WgpuInfo){
        .gpu_id = caps ? (((uint32_t)caps->pci_vendor << 16) | caps->pci_device) : 0u,
    };
    return true;
}

static uint32_t render_status(void *opaque)
{
    (void)opaque;
    return WGPU_STATUS_READY;
}

static uint32_t render_resets(void *opaque)
{
    (void)opaque;
    return bare_gpu_driver_resets();
}

void bare_render_gm965_flush(void)
{
    if (gm965_window)
        i965_window_flush(gm965_window);
}

static void render_sync(void *opaque, const void *memory, uint32_t bytes)
{
    if (gm965_window && opaque == gm965_lfb && bytes &&
        i965_overlap((uintptr_t)memory, bytes, (uintptr_t)opaque, gm965_bytes))
        i965_window_flush(gm965_window);
    (void)opaque;
    bare_gpu_driver_sync(memory, bytes);
}

static uint8_t *pixel_at(uint8_t *memory, const WgpuRectLocation *loc, uint32_t pixel)
{
    return memory + loc->offset + loc->y * loc->pitch + loc->x * pixel;
}

static int render_rectangle(void *opaque, const WgpuRectCommand *cmd)
{
    if (gm965_window && opaque == gm965_lfb)
        i965_window_flush(gm965_window);
    uint8_t *dst = pixel_at(opaque, &cmd->dst, cmd->pixel_bytes);
    const uint32_t row_bytes = cmd->width * cmd->pixel_bytes;
    if (cmd->op == WGPU_RECT_COPY) {
        if (bare_gpu_driver_copy(opaque, cmd))
            return WGPU_SUBMIT_OK;
        const uint8_t *src = pixel_at(opaque, &cmd->src, cmd->pixel_bytes);
        if (dst > src) {
            for (uint32_t y = cmd->height; y--;)
                memmove(dst + y * cmd->dst.pitch, src + y * cmd->src.pitch, row_bytes);
        } else {
            for (uint32_t y = 0; y < cmd->height; ++y)
                memmove(dst + y * cmd->dst.pitch, src + y * cmd->src.pitch, row_bytes);
        }
    } else if (bare_gpu_driver_fill(dst, cmd->dst.pitch, cmd->width, cmd->height,
                                    cmd->pixel_bytes, cmd->color)) {
        return WGPU_SUBMIT_OK;
    } else if (cmd->pixel_bytes == 2) {
        for (uint32_t y = 0; y < cmd->height; ++y) {
            uint16_t *row = (void *)(dst + y * cmd->dst.pitch);
            for (uint32_t x = 0; x < cmd->width; ++x)
                row[x] = (uint16_t)cmd->color;
        }
    } else {
        for (uint32_t y = 0; y < cmd->height; ++y) {
            uint32_t *row = (void *)(dst + y * cmd->dst.pitch);
            for (uint32_t x = 0; x < cmd->width; ++x)
                row[x] = cmd->color;
        }
    }
    return WGPU_SUBMIT_OK;
}

static int64_t edge(WgpuTriangleVertex a, WgpuTriangleVertex b, int32_t x, int32_t y)
{
    return (int64_t)((int32_t)b.x - (int32_t)a.x) * (y - (int32_t)a.y) -
           (int64_t)((int32_t)b.y - (int32_t)a.y) * (x - (int32_t)a.x);
}

static bool top_left(WgpuTriangleVertex a, WgpuTriangleVertex b)
{
    return b.y < a.y || (b.y == a.y && b.x > a.x);
}

static bool fragment_pass(unsigned compare, uint16_t incoming, uint16_t previous)
{
    switch (compare) {
    case WGPU_DEPTH_NEVER: return false;
    case WGPU_DEPTH_EQUAL: return incoming == previous;
    case WGPU_DEPTH_LEQUAL: return incoming <= previous;
    case WGPU_DEPTH_GREATER: return incoming > previous;
    case WGPU_DEPTH_NOT_EQUAL: return incoming != previous;
    case WGPU_DEPTH_GEQUAL: return incoming >= previous;
    case WGPU_DEPTH_ALWAYS: return true;
    default: return incoming < previous;
    }
}

/* For n < 2^64 the high product with floor((2^64-1)/d)
 * underestimates n/d by at most one. Restore the exact quotient. */
static inline uint64_t row_inverse(uint64_t d)
{
#if defined(__SIZEOF_INT128__)
    return UINT64_MAX / d;
#else
    (void)d;
    return 0;
#endif
}

static inline uint64_t row_div(uint64_t n, uint64_t d, uint64_t inv)
{
#if defined(__SIZEOF_INT128__)
    uint64_t q = (uint64_t)(((__uint128_t)n * inv) >> 64);
    return q + (n - q*d >= d);
#else
    (void)inv;
    return n / d;
#endif
}
static uint32_t interpolate_color(const uint32_t color[3], const int64_t weights[3],
                                  uint64_t area, uint32_t varying, uint64_t inv)
{
    uint32_t rgb = color[0];
    for (unsigned shift = 0; varying; shift += 8, varying >>= 8) {
        if (!(varying & 255u))
            continue;
        uint64_t weighted = weights[0] * ((color[0] >> shift) & 255u) +
                            weights[1] * ((color[1] >> shift) & 255u) +
                            weights[2] * ((color[2] >> shift) & 255u);
        rgb = (rgb & ~(255u << shift)) | (uint32_t)row_div(weighted + area / 2, area, inv) << shift;
    }
    return rgb;
}

static uint32_t pack_rgb565(uint32_t rgb)
{
    return ((rgb >> 8) & 0xf800u) | ((rgb >> 5) & 0x07e0u) | ((rgb >> 3) & 0x1fu);
}

static uint32_t texel(const uint8_t *lfb, const WgpuTriangleTexture *texture, unsigned x, unsigned y)
{
    const uint8_t *row = lfb + texture->offset + y * texture->pitch;
    return bare_render_texel(row, texture, x);
}

static uint32_t blend_texels(uint32_t a, uint32_t b, uint32_t fraction, unsigned first, unsigned bits)
{
#if defined(__SIZEOF_INT128__)
    /* Two independent 24-bit weighted sums fit in 32-bit lanes. */
    const uint64_t mask = UINT64_C(0xff000000ff);
    uint64_t x = a | ((uint64_t)a << 16), y = b | ((uint64_t)b << 16);
    uint64_t rb = (x & mask)*(65536-fraction) + (y & mask)*fraction;
    uint64_t ga = ((x>>8) & mask)*(65536-fraction) + ((y>>8) & mask)*fraction;
    const uint64_t rounding = UINT64_C(0x800000008000);
    rb = ((rb + rounding) >> 16) & mask;
    ga = ((ga + rounding) >> 16) & mask;
    uint64_t pairs = rb | (ga<<8);
    uint32_t result = (uint32_t)(pairs | (pairs>>16));
    return first ? (bits == 32 ? result & 0xff000000u : 0) :
                   (bits == 32 ? result : result & 0xffffffu);
#else
    uint32_t sample = 0;
    for (unsigned shift = first; shift < bits; shift += 8) {
        uint32_t c = ((a >> shift) & 255u) * (WGPU_TEXTURE_ONE - fraction) +
                     ((b >> shift) & 255u) * fraction;
        sample |= ((c + WGPU_TEXTURE_ONE / 2) >> 16) << shift;
    }
    return sample;
#endif
}

static uint32_t blend_rgb(uint32_t source, uint32_t destination, unsigned alpha, bool additive)
{
    const unsigned destination_weight = additive ? 255u : 255u - alpha;
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        const uint32_t value = ((source >> shift) & 255u) * alpha +
                               ((destination >> shift) & 255u) * destination_weight;
        const uint32_t channel = (value + 127u) / 255u;
        rgb |= (channel > 255u ? 255u : channel) << shift;
    }
    return rgb;
}

static uint32_t modulate_rgb(uint32_t a, uint32_t b)
{
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        uint32_t product = ((a >> shift) & 255u) * ((b >> shift) & 255u);
        rgb |= ((product + 127u) / 255u) << shift;
    }
    return rgb;
}

/* Bilinear sampling uses texel centers and repeats each edge texel at the border. */
static uint32_t linear_position(uint32_t scaled, uint32_t size)
{
    if (scaled < WGPU_TEXTURE_ONE / 2)
        return 0;
    scaled -= WGPU_TEXTURE_ONE / 2;
    const uint32_t last = (size - 1) << 16;
    return scaled < last ? scaled : last;
}

static uint32_t repeat_linear_position(uint32_t scaled, uint32_t size)
{
    const uint32_t half = WGPU_TEXTURE_ONE / 2;
    return scaled >= half ? scaled - half : scaled + (size << 16) - half;
}

typedef enum { SAMPLE_CLAMP, SAMPLE_REPEAT, SAMPLE_MIRROR } TextureAddress;

static uint32_t axis_coordinate(const WgpuTextureVertex vertices[3], const int64_t weights[3],
                                bool axis_v, TextureAddress address, bool affine)
{
    uint64_t denominator = 0, whole = 0, fraction = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t coord = (axis_v ? vertices[i].v : vertices[i].u) +
                               (address == SAMPLE_CLAMP ? WGPU_TEXTURE_CLAMP_BIAS : 0);
        const uint64_t weight = (uint64_t)weights[i] * (affine ? 1 : vertices[i].q);
        denominator += weight;
        whole += weight * (coord >> 16);
        fraction += weight * (coord & 65535u);
    }

    /* Divide the integer and fractional numerators separately to keep the
       weighted coordinates within 64 bits at the maximum triangle size. */
    const uint32_t tail = (uint32_t)((fraction + ((whole % denominator) << 16)) / denominator);
    if (address == SAMPLE_REPEAT)
        return tail & 65535u;
    const uint32_t value = (uint32_t)(whole / denominator) * WGPU_TEXTURE_ONE + tail;
    if (address == SAMPLE_MIRROR) {
        const uint32_t cycle = 2 * WGPU_TEXTURE_ONE;
        const uint32_t phase = value & (cycle - 1);
        return phase <= WGPU_TEXTURE_ONE ? phase : cycle - phase;
    }
    if (value <= WGPU_TEXTURE_CLAMP_BIAS)
        return 0;
    const uint32_t unbiased = value - WGPU_TEXTURE_CLAMP_BIAS;
    return unbiased < WGPU_TEXTURE_ONE ? unbiased : WGPU_TEXTURE_ONE;
}

static uint32_t sample_texture(const uint8_t *lfb, const WgpuTriangleTexture *texture,
                               const WgpuTextureVertex vertices[3], const int64_t weights[3],
                               uint64_t area, bool affine, bool alpha_only, uint64_t inv)
{
    const bool repeat = (texture->flags & WGPU_TEXTURE_REPEAT) != 0;
    const uint32_t mixed = texture->flags & WGPU_TEXTURE_MIXED_AXES;
    const bool repeat_u = repeat || mixed == WGPU_TEXTURE_REPEAT_U;
    const bool repeat_v = repeat || mixed == WGPU_TEXTURE_REPEAT_V;
    uint32_t normalized_u, normalized_v;
    const uint32_t mirror = texture->flags & WGPU_TEXTURE_MIRROR_AXES;
    if (mixed || mirror) {
        const TextureAddress address_u = mirror & WGPU_TEXTURE_MIRROR_U ? SAMPLE_MIRROR :
                                        repeat_u ? SAMPLE_REPEAT : SAMPLE_CLAMP;
        const TextureAddress address_v = mirror & WGPU_TEXTURE_MIRROR_V ? SAMPLE_MIRROR :
                                        repeat_v ? SAMPLE_REPEAT : SAMPLE_CLAMP;
        normalized_u = axis_coordinate(vertices, weights, false, address_u, affine);
        normalized_v = axis_coordinate(vertices, weights, true, address_v, affine);
    } else {
        uint64_t denominator = area, u = 0, v = 0;
        if (affine) {
            /* Equal q cancels before interpolation, even across repeated tiles. */
            for (unsigned i = 0; i < 3; ++i) {
                u += (uint64_t)weights[i] * vertices[i].u;
                v += (uint64_t)weights[i] * vertices[i].v;
            }
        } else {
            uint64_t u_whole = 0, v_whole = 0;
            denominator = 0;
            for (unsigned i = 0; i < 3; ++i) {
                const uint64_t weight = (uint64_t)weights[i] * vertices[i].q;
                denominator += weight;
                if (repeat) {
                    u_whole += weight * (vertices[i].u >> 16);
                    v_whole += weight * (vertices[i].v >> 16);
                    u += weight * (vertices[i].u & 65535u);
                    v += weight * (vertices[i].v & 65535u);
                } else {
                    u += weight * vertices[i].u;
                    v += weight * vertices[i].v;
                }
            }
            inv = row_inverse(denominator);
            if (repeat) {
                /* Discard only integer repeats. Reduce before shifting so even
                 * the largest accepted draw fits the 64-bit numerator. */
                u += (u_whole - row_div(u_whole, denominator, inv) * denominator) << 16;
                v += (v_whole - row_div(v_whole, denominator, inv) * denominator) << 16;
            }
        }
        normalized_u = (uint32_t)row_div(u, denominator, inv);
        normalized_v = (uint32_t)row_div(v, denominator, inv);
        if (repeat) {
            normalized_u &= 65535u;
            normalized_v &= 65535u;
        }
    }
    const uint32_t sx = normalized_u * texture->width;
    const uint32_t sy = normalized_v * texture->height;
    if (!(texture->flags & WGPU_TEXTURE_FILTER_LINEAR)) {
        unsigned x = sx >> 16, y = sy >> 16;
        return texel(lfb, texture, x < texture->width ? x : texture->width - 1,
                                   y < texture->height ? y : texture->height - 1);
    }
    const uint32_t fx = repeat_u ? repeat_linear_position(sx, texture->width) : linear_position(sx, texture->width);
    const uint32_t fy = repeat_v ? repeat_linear_position(sy, texture->height) : linear_position(sy, texture->height);
    const unsigned x0 = fx >> 16, y0 = fy >> 16;
    const unsigned x1 = x0 + 1 < texture->width ? x0 + 1 : (repeat_u ? 0 : x0);
    const unsigned y1 = y0 + 1 < texture->height ? y0 + 1 : (repeat_v ? 0 : y0);
    const unsigned first = alpha_only ? 24 : 0;
    const unsigned bits = texture->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA) ? 32 : 24;
    const uint32_t top = blend_texels(texel(lfb, texture, x0, y0), texel(lfb, texture, x1, y0),
                                      fx & 65535u, first, bits);
    const uint32_t bottom = blend_texels(texel(lfb, texture, x0, y1), texel(lfb, texture, x1, y1),
                                         fx & 65535u, first, bits);
    return blend_texels(top, bottom, fy & 65535u, first, bits);
}

static bool scanline_span(const int64_t weights[3], const int64_t steps[3],
                          const bool inclusive[3], uint32_t width,
                          uint32_t *first, uint32_t *end)
{
    _Static_assert(WGPU_TRIANGLE_MAX_DIMENSION * WGPU_TRIANGLE_SUBPIXEL <= 32768u,
                   "scanline edge arithmetic fits in int32_t");
    uint32_t left = 0, right = width;
    for (unsigned i = 0; i < 3; ++i) {
        /* Edge values fit in int32_t for the validated 2048x2048 viewport. */
        const int32_t weight = (int32_t)weights[i] - !inclusive[i];
        const int32_t advance = (int32_t)steps[i];
        if (weight < 0) {
            if (advance <= 0)
                return false;
            const uint32_t enter = (uint32_t)(-weight + advance - 1) / (uint32_t)advance;
            if (enter > left)
                left = enter;
        } else if (advance < 0 && weight + advance * (int32_t)(width - 1) < 0) {
            const uint32_t leave = (uint32_t)weight / (uint32_t)-advance + 1;
            if (leave < right)
                right = leave;
        }
    }
    *first = left;
    *end = right;
    return left < right;
}

typedef struct {
    uint8_t *lfb;
    const WgpuTriangleCommand *cmd;
    const WgpuTriangleTexture *texture;
    const WgpuTriangleVertex *v;
    const uint8_t *shaded;
    unsigned shaded_pitch;
    bool sampled_texture;
    const WgpuTextureVertex *tv;
    const uint32_t *colors;
    const int64_t *row_weights, *dx, *dy;
    const bool *inclusive;
    uint64_t area;
    uint32_t left, width, top, bottom;
} RasterRows;

static void raster_rows(const RasterRows *job, unsigned first_row, unsigned row_step)
{
    uint8_t *lfb = job->lfb;
    const WgpuTriangleCommand *cmd = job->cmd;
    const WgpuTriangleTexture *texture = job->texture;
    const WgpuTriangleVertex *v = job->v;
    const WgpuTextureVertex *tv = job->tv;
    const uint32_t *colors = job->colors;
    const int64_t *dx = job->dx;
    const bool *inclusive = job->inclusive;
    const uint64_t area = job->area, inv = row_inverse(area);
    const uint32_t left = job->left, width = job->width;
    const bool gouraud = (cmd->flags & WGPU_TRIANGLE_GOURAUD) != 0;
    const bool affine = texture && tv[0].q == tv[1].q && tv[1].q == tv[2].q;
    const bool texture_blend = texture && (texture->flags & WGPU_TEXTURE_BLEND_ALPHA);
    const bool texture_alpha = texture_blend || (texture && (texture->flags & WGPU_TEXTURE_SAMPLE_ALPHA));
    const bool modulate = texture && (texture->flags & WGPU_TEXTURE_MODULATE);
    const bool additive = (cmd->flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0;
    const bool alpha_test = (cmd->flags & WGPU_TRIANGLE_ALPHA_TEST) != 0;
    const unsigned alpha_compare = (cmd->flags & WGPU_TRIANGLE_ALPHA_COMPARE_MASK) >>
                                   WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT;
    const unsigned alpha_ref = (cmd->flags & WGPU_TRIANGLE_ALPHA_REF_MASK) >> WGPU_TRIANGLE_ALPHA_REF_SHIFT;
    const bool diffuse_blend = (cmd->flags & WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA) != 0;
    const bool blend = additive || diffuse_blend || texture_blend;
    const bool diffuse_alpha = additive || diffuse_blend || alpha_test;
    const bool multiply = (cmd->flags & WGPU_TRIANGLE_BLEND_MULTIPLY) != 0;
    /* Decal replaces diffuse RGB. Constant channels retain their vertex value. */
    const uint32_t used_channels = (!texture || modulate ? 0xffffffu : 0) |
                                   (diffuse_alpha ? 0xff000000u : 0);
    const uint32_t varying = gouraud ?
        ((colors[0] ^ colors[1]) | (colors[0] ^ colors[2])) & used_channels : 0;
    const bool flat_depth = v[0].z == v[1].z && v[0].z == v[2].z;
    const bool with_depth = (cmd->flags & WGPU_TRIANGLE_DEPTH_TEST) != 0;
    unsigned compare = (cmd->flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT;
    bool depth_write = !(cmd->flags & WGPU_TRIANGLE_DEPTH_READ_ONLY);
    int64_t row_weights[3], dy[3];
    for (unsigned i = 0; i < 3; ++i) {
        row_weights[i] = job->row_weights[i] + job->dy[i] * first_row;
        dy[i] = job->dy[i] * row_step;
    }
    for (uint32_t y = job->top + first_row; y < job->bottom; y += row_step) {
        uint32_t first, end;
        if (scanline_span(row_weights, dx, inclusive, width, &first, &end)) {
            uint8_t *color = lfb + cmd->color_offset + y * cmd->color_pitch;
            uint16_t *depth = with_depth ? (void *)(lfb + cmd->depth_offset + y * cmd->depth_pitch) : NULL;
            const uint32_t *shaded = job->shaded ?
                (const void *)(job->shaded + (y - job->top) * job->shaded_pitch) : NULL;
            int64_t w[3];
            for (unsigned i = 0; i < 3; ++i)
                w[i] = row_weights[i] + dx[i] * first;
            for (uint32_t x = left + first; x < left + end; ++x) {
                bool visible = true;
                uint16_t z = (uint16_t)v[0].z;
                if (depth && (depth_write || compare != WGPU_DEPTH_ALWAYS)) {
                    if (!flat_depth)
                        z = (uint16_t)row_div((uint64_t)(w[0] * v[0].z + w[1] * v[1].z +
                                                 w[2] * v[2].z), area, inv);
                    visible = fragment_pass(compare, z, depth[x]);
                }
                if (visible) {
                    const bool gpu_rgb = shaded && !job->sampled_texture && (shaded[x - left] >> 24) == 255u;
                    const uint32_t channels = gpu_rgb ? varying & 0xff000000u : varying;
                    uint32_t rgb = channels ? interpolate_color(colors, w, area, channels, inv) : colors[0];
                    unsigned alpha = 255;
                    if (diffuse_alpha) {
                        alpha = rgb >> 24;
                        rgb &= 0xffffffu;
                    }
                    if (texture && (!gpu_rgb || texture_alpha)) {
                        const uint32_t sample = job->sampled_texture ? shaded[x - left] :
                                                sample_texture(lfb, texture, tv, w, area, affine, gpu_rgb, inv);
                        if (texture_alpha)
                            alpha = (alpha * (sample >> 24) + 127u) / 255u;
                        if (!gpu_rgb) {
                            if (modulate) {
                                if (!gouraud && cmd->pixel_bytes == 2)
                                    rgb = bare_render_rgb565((uint16_t)rgb);
                                rgb = modulate_rgb(sample, rgb);
                            } else {
                                rgb = sample & 0xffffffu;
                            }
                        }
                    }
                    if (gpu_rgb)
                        rgb = (shaded[x - left] & 0xffffffu) | (texture ? 0 : rgb & 0xff000000u);
                    visible = !alpha_test || fragment_pass(alpha_compare, alpha, alpha_ref);
                    if (visible && depth && depth_write) depth[x] = z;
                    if (visible && (!blend || alpha)) {
                        if ((blend && alpha < 255) || multiply || additive) {
                            const uint32_t destination = cmd->pixel_bytes == 2 ?
                                bare_render_rgb565(((uint16_t *)color)[x]) : ((uint32_t *)color)[x];
                            rgb = multiply ? modulate_rgb(rgb, destination) : blend_rgb(rgb, destination, alpha, additive);
                        }
                        if ((texture || gouraud) && cmd->pixel_bytes == 2)
                            rgb = pack_rgb565(rgb);
                        if (cmd->pixel_bytes == 2) ((uint16_t *)color)[x] = (uint16_t)rgb;
                        else ((uint32_t *)color)[x] = rgb;
                    }
                }
                for (unsigned i = 0; i < 3; ++i) w[i] += dx[i];
            }
        }
        for (unsigned i = 0; i < 3; ++i) row_weights[i] += dy[i];
    }
}

enum { RASTER_IDLE, RASTER_QUEUED, RASTER_RUNNING, RASTER_COMPLETE };
static unsigned raster_state;
static const RasterRows *raster_job;
static bool helper_enabled;

void bare_render_enable_helper(bool enabled)
{
    helper_enabled = enabled;
    bare_serial(enabled ? "Fenix86: F86GCU can share the physical display core\n" :
                          "Fenix86: F86GCU uses BSP, no separate display core\n");
}

bool bare_render_helper(void)
{
    if (__atomic_load_n(&raster_state, __ATOMIC_RELAXED) != RASTER_QUEUED)
        return false;
    unsigned expected = RASTER_QUEUED;
    if (!__atomic_compare_exchange_n(&raster_state, &expected, RASTER_RUNNING, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return false;
    raster_rows(raster_job, 1, 2);
    __atomic_store_n(&raster_state, RASTER_COMPLETE, __ATOMIC_RELEASE);
    return true;
}

static void raster_dispatch(const RasterRows *job)
{
    /* Small triangles cost less to finish locally than to exchange work. */
    if (!helper_enabled || job->width * (job->bottom - job->top) < 8192 ||
        job->bottom - job->top < 8) {
        raster_rows(job, 0, 1);
        return;
    }
    raster_job = job;
    __atomic_store_n(&raster_state, RASTER_QUEUED, __ATOMIC_RELEASE);
    raster_rows(job, 0, 2);
    unsigned expected = RASTER_QUEUED;
    if (__atomic_compare_exchange_n(&raster_state, &expected, RASTER_IDLE, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        raster_rows(job, 1, 2);
        return;
    }
    /* The selected display core owns odd rows. Wait before returning the fence. */
    while (__atomic_load_n(&raster_state, __ATOMIC_ACQUIRE) != RASTER_COMPLETE)
        cpu_pause();
    __atomic_store_n(&raster_state, RASTER_IDLE, __ATOMIC_RELAXED);
    static bool reported;
    if (!reported) {
        reported = true;
        bare_serial("Fenix86: display core completed F86GCU rows\n");
    }
}

static unsigned cpu_draws;
unsigned bare_render_cpu_draws(void) { return cpu_draws; }

static int raster_lane(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                           const WgpuTriangleTexture *texture, const uint8_t *shaded,
                           unsigned shaded_pitch, bool sampled_texture,
                       unsigned lane, unsigned lanes)
{
    WgpuTriangleVertex v[3];
    if (!lane) ++cpu_draws;
    memcpy(v, cmd->vertices, sizeof(v));
    WgpuTextureVertex tv[3];
    if (texture)
        memcpy(tv, texture->vertices, sizeof(tv));
    uint32_t colors[3] = {cmd->color, cmd->color1, cmd->color2};
    int64_t area = edge(v[0], v[1], v[2].x, v[2].y);
    if (!area)
        return WGPU_SUBMIT_OK;
    if (area < 0) {
        WgpuTriangleVertex tmp = v[1];
        v[1] = v[2];
        v[2] = tmp;
        const uint32_t rgb = colors[1];
        colors[1] = colors[2];
        colors[2] = rgb;
        if (texture) {
            WgpuTextureVertex coordinate = tv[1];
            tv[1] = tv[2];
            tv[2] = coordinate;
        }
        area = -area;
    }
    uint32_t left = v[0].x, top = v[0].y, right = left, bottom = top;
    for (unsigned i = 1; i < 3; ++i) {
        if (v[i].x < left) left = v[i].x;
        if (v[i].x > right) right = v[i].x;
        if (v[i].y < top) top = v[i].y;
        if (v[i].y > bottom) bottom = v[i].y;
    }
    const uint32_t step = WGPU_TRIANGLE_SUBPIXEL;
    left /= step;
    top /= step;
    right = (right + step - 1) / step;
    bottom = (bottom + step - 1) / step;
    int64_t row_weights[3], dx[3], dy[3];
    bool inclusive[3];
    for (unsigned i = 0; i < 3; ++i) {
        WgpuTriangleVertex a = v[(i + 1) % 3], b = v[(i + 2) % 3];
        row_weights[i] = edge(a, b, left * step + step / 2, top * step + step / 2);
        dx[i] = ((int32_t)a.y - (int32_t)b.y) * (int32_t)step;
        dy[i] = ((int32_t)b.x - (int32_t)a.x) * (int32_t)step;
        inclusive[i] = top_left(a, b);
    }
    const RasterRows job = {
        .lfb = lfb, .cmd = cmd, .texture = texture, .v = v, .tv = tv, .colors = colors,
        .shaded = shaded, .shaded_pitch = shaded_pitch, .sampled_texture = sampled_texture,
        .row_weights = row_weights, .dx = dx, .dy = dy, .inclusive = inclusive,
        .area = (uint64_t)area, .left = left, .width = right - left, .top = top, .bottom = bottom,
    };
    if (lanes)
        raster_rows(&job, (lane + lanes - top % lanes) % lanes, lanes);
    else
        raster_dispatch(&job);
    return WGPU_SUBMIT_OK;
}

static int raster_triangle(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                           const WgpuTriangleTexture *texture, const uint8_t *shaded,
                           unsigned shaded_pitch, bool sampled_texture)
{
    return raster_lane(lfb, cmd, texture, shaded, shaded_pitch, sampled_texture, 0, 0);
}

/* The synchronous caller owns an immutable, validated packet snapshot.
 * Each lane gets the same absolute rows in every draw, preserving the
 * order of depth tests and blending. Publish the fence only after join. */
typedef struct {
    unsigned busy;
} __attribute__((aligned(64))) RowSlot;
static RowSlot row_slots[BARE_RENDER_HELPERS];
static struct {
    const WgpuTextureTriangleCommand *packets;
    unsigned count, lanes;
    uint8_t *lfb;
} row_batch;

static void draw_rows(unsigned lane)
{
    for (unsigned i = 0; i < row_batch.count; ++i) {
        const WgpuTextureTriangleCommand *p = row_batch.packets + i;
        raster_lane(row_batch.lfb, &p->triangle, p->texture.pixel_bytes ? &p->texture : NULL,
                    NULL, 0, false, lane, row_batch.lanes);
    }
}

static void poll_rows(unsigned slot)
{
    if (__atomic_load_n(&row_slots[slot].busy, __ATOMIC_ACQUIRE)) {
        draw_rows(slot + 1);
        __atomic_store_n(&row_slots[slot].busy, 0, __ATOMIC_RELEASE);
    } else {
        cpu_pause();
    }
}

static void poll_rows_1(void) { poll_rows(0); }
static void poll_rows_2(void) { poll_rows(1); }
static void poll_rows_3(void) { poll_rows(2); }

static BareRenderPool row_pool = { .poll = {poll_rows_1, poll_rows_2, poll_rows_3} };

BareRenderPool *bare_render_row_pool(void)
{
    return &row_pool;
}

/* texture_valid checks disjointness against each packet's own surfaces.
 * A change of either surface therefore requires a full join. */
static bool same_row_layout(const WgpuTriangleCommand *a, const WgpuTriangleCommand *b)
{
    return a->color_offset == b->color_offset && a->color_pitch == b->color_pitch &&
           a->depth_offset == b->depth_offset && a->depth_pitch == b->depth_pitch &&
           a->width == b->width && a->height == b->height && a->pixel_bytes == b->pixel_bytes &&
           !((a->flags ^ b->flags) & WGPU_TRIANGLE_DEPTH_TEST);
}

static void parallel_batch(uint8_t *lfb, const WgpuTextureTriangleCommand *list, unsigned count)
{
    const unsigned helpers = row_pool.assigned;
    while (count) {
        unsigned n = 1;
        while (n < count && same_row_layout(&list->triangle, &list[n].triangle))
            ++n;
        row_batch.lfb = lfb;
        row_batch.packets = list;
        row_batch.count = n;
        row_batch.lanes = helpers + 1;
        for (unsigned i = 0; i < helpers; ++i)
            __atomic_store_n(&row_slots[i].busy, 1, __ATOMIC_RELEASE);
        draw_rows(0);
        for (unsigned i = 0; i < helpers; ++i)
            while (__atomic_load_n(&row_slots[i].busy, __ATOMIC_ACQUIRE))
                cpu_pause();
        list += n;
        count -= n;
    }
}

void bare_render_commit_shaded(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                                  const WgpuTriangleTexture *texture,
                                  const uint8_t *shaded, unsigned shaded_pitch, bool sampled_texture)
{
    raster_triangle(lfb, cmd, texture, shaded, shaded_pitch, sampled_texture);
}

static inline bool i965_tri_degenerate(const WgpuTriangleCommand *c)
{
    const WgpuTriangleVertex *v = c->vertices;
    return (int64_t)((int32_t)v[1].x - (int32_t)v[0].x) * ((int32_t)v[2].y - (int32_t)v[0].y) -
           (int64_t)((int32_t)v[1].y - (int32_t)v[0].y) * ((int32_t)v[2].x - (int32_t)v[0].x) == 0;
}

static inline bool i965_same_batch_state(const WgpuTextureTriangleCommand *a,
                                         const WgpuTextureTriangleCommand *b)
{
    const bool ta = a->texture.pixel_bytes != 0;
    const bool tb = b->texture.pixel_bytes != 0;
    if (ta != tb) return false;
    if (a->triangle.flags != b->triangle.flags ||
        a->triangle.color_offset != b->triangle.color_offset ||
        a->triangle.color_pitch != b->triangle.color_pitch ||
        a->triangle.depth_offset != b->triangle.depth_offset ||
        a->triangle.depth_pitch != b->triangle.depth_pitch ||
        a->triangle.width != b->triangle.width ||
        a->triangle.height != b->triangle.height ||
        a->triangle.pixel_bytes != b->triangle.pixel_bytes)
        return false;
    if (!ta) return true;
    return a->texture.flags == b->texture.flags &&
           a->texture.width == b->texture.width &&
           a->texture.height == b->texture.height &&
           a->texture.offset == b->texture.offset &&
           a->texture.pitch == b->texture.pitch &&
           a->texture.pixel_bytes == b->texture.pixel_bytes;
}

static __attribute__((noinline)) bool gm965_submit_batch(
    void *opaque, const WgpuTextureTriangleCommand *list, unsigned count)
{
    return i965_window_batch(gm965_window, opaque, gm965_bytes, list, count);
}

static int render_triangle(void *opaque, const WgpuTriangleCommand *cmd)
{
    if (gm965_window && opaque == gm965_lfb) {
        if (i965_tri_degenerate(&(*cmd)))
            return WGPU_SUBMIT_OK;
        const WgpuTextureTriangleCommand packet = {.triangle = *cmd};
        if (gm965_submit_batch(opaque, &packet, 1))
            return WGPU_SUBMIT_OK;
        i965_window_flush(gm965_window);
    }
    if (!(row_pool.assigned && bare_wgpu_cpu_single(bare_gpu_driver_caps(), row_pool.assigned)) &&
        bare_gpu_driver_triangle(opaque, cmd, NULL))
        return WGPU_SUBMIT_OK;
    return raster_triangle(opaque, cmd, NULL, NULL, 0, false);
}

static int render_texture_triangle(void *opaque, const WgpuTextureTriangleCommand *cmd)
{
    if (gm965_window && opaque == gm965_lfb) {
        if (i965_tri_degenerate(&cmd->triangle))
            return WGPU_SUBMIT_OK;
        if (gm965_submit_batch(opaque, cmd, 1))
            return WGPU_SUBMIT_OK;
        i965_window_flush(gm965_window);
    }
    if (!(row_pool.assigned && bare_wgpu_cpu_single(bare_gpu_driver_caps(), row_pool.assigned)) &&
        bare_gpu_driver_triangle(opaque, &cmd->triangle, &cmd->texture))
        return WGPU_SUBMIT_OK;
    return raster_triangle(opaque, &cmd->triangle, &cmd->texture, NULL, 0, false);
}

static void render_texture_batch(void *opaque, const WgpuTextureTriangleCommand *commands, unsigned count)
{
    if (row_pool.assigned) {
        parallel_batch(opaque, commands, count);
        return;
    }
    unsigned i = 0;
    if (gm965_window && opaque == gm965_lfb && count) {
        while (i < count) {
            if (i965_tri_degenerate(&commands[i].triangle)) {
                ++i;
                continue;
            }
            const unsigned limit = i965_alpha_pair(commands + i) ? I965_TINT_MAX : WGPU_TEXTURE_BATCH_LARGE_MAX;
            unsigned run = 1;
            while (i + run < count && run < limit &&
                   !i965_tri_degenerate(&commands[i + run].triangle) &&
                   i965_same_batch_state(commands + i, commands + i + run))
                ++run;
            if (gm965_submit_batch(opaque, commands + i, run)) {
                i += run;
                continue;
            }
            /* Flush once before SW fallback for just this rejected run,
             * then continue batching remaining contiguous runs. */
            i965_window_flush(gm965_window);
            const unsigned end = i + run;
            while (i < end) {
                const int prefix = bare_gpu_driver_texture_prefix(opaque, commands + i, end - i);
                if (prefix > 0) {
                    i += (unsigned)prefix;
                } else if (prefix < 0) {
                    const unsigned pend = i + (unsigned)-prefix;
                    for (; i < pend; ++i) {
                        if (!bare_gpu_driver_direct_triangle(opaque, &commands[i].triangle, &commands[i].texture))
                            raster_triangle(opaque, &commands[i].triangle, &commands[i].texture, NULL, 0, false);
                    }
                } else if (!commands[i].texture.pixel_bytes) {
                    if (!bare_gpu_driver_triangle(opaque, &commands[i].triangle, NULL))
                        raster_triangle(opaque, &commands[i].triangle, NULL, NULL, 0, false);
                    ++i;
                } else {
                    if (!bare_gpu_driver_triangle(opaque, &commands[i].triangle, &commands[i].texture))
                        raster_triangle(opaque, &commands[i].triangle, &commands[i].texture, NULL, 0, false);
                    ++i;
                }
            }
        }
        return;
    }
    while (i < count) {
        const int prefix = bare_gpu_driver_texture_prefix(opaque, commands + i, count - i);
        if (prefix > 0) {
            i += (unsigned)prefix;
        } else if (prefix < 0) {
            const unsigned end = i + (unsigned)-prefix;
            for (; i < end; ++i) {
                if (!bare_gpu_driver_direct_triangle(opaque, &commands[i].triangle, &commands[i].texture))
                    raster_triangle(opaque, &commands[i].triangle, &commands[i].texture, NULL, 0, false);
            }
        } else if (!commands[i].texture.pixel_bytes) {
            render_triangle(opaque, &commands[i++].triangle);
        } else {
            render_texture_triangle(opaque, &commands[i++]);
        }
    }
}

static int render_resident_disjoint_fill(void *opaque, const WgpuRectCommand *cmd)
{
    /* Disjoint from color does not mean disjoint from a live Z surface.
     * Drain through the HAL before allowing a linear overwrite. */
    if (bare_gen8_window_has_depth())
        return WGPU_SUBMIT_BAD_DESCRIPTOR;
    bare_gen8_forget_samplers();
    const int result = render_rectangle(opaque, cmd);
    static bool reported;
    if (result == WGPU_SUBMIT_OK && !reported) {
        reported = true;
        bare_serial("Fenix86: F86GCU filled a disjoint surface without ending residency\n");
    }
    return result;
}

bool wgpu_platform_backend(unsigned aperture_mb, uint8_t *lfb, uint32_t lfb_size, WgpuBackend *out)
{
    if ((aperture_mb != 1 && aperture_mb != 32 && aperture_mb != 64 && aperture_mb != 128) ||
        !lfb || !lfb_size)
        return false;
    uint32_t bytes = aperture_mb << 20;
    uint8_t *aperture = aligned_alloc(4096, bytes);
    if (!aperture)
        return false;
    memset(aperture, 0, bytes);
    const bool direct_scanout = bare_virgl_prepare_direct_scanout();
    const BareGpuDriverCaps *caps = bare_gpu_driver_probe(lfb, lfb_size);
    const bool virgl_resident = (caps && caps->backend == BARE_GPU_BACKEND_VIRGL);
    const bool pascal_cmd = caps && caps->hw_ring_armed && caps->can_3d_triangle &&
        !caps->quarantined && caps->pci_vendor == 0x10de && caps->pci_device == 0x1c82 &&
        caps->profile.fw_chip == BARE_GPU_FW_CHIP_NV_GP107;
    const bool native_resident = (caps && !pascal_cmd && caps->hw_ring_armed && caps->can_3d_triangle && !caps->quarantined);
    const bool has_resident = virgl_resident || native_resident;
    const bool private_ram = caps && !caps->hw_ring_armed && !has_resident && !direct_scanout;
    /* Gen9, GP107 and Kabini map LFB surfaces, never this separately allocated command RAM.
     * The PCI device takes private snapshots and validates them before
     * dispatch. Keep control registers and all GPU-owned memory off this path. */
    const bool isolated = (native_resident || pascal_cmd) && (pascal_cmd || caps->gen9_resident_fog ||
        (caps->pci_vendor == 0x1002u && caps->profile.arch == BARE_GPU_AMD_GCN2 &&
         caps->profile.fw_chip == BARE_GPU_FW_CHIP_AMD_KABINI)) &&
        !direct_scanout && !virgl_resident && !((uintptr_t)aperture & 4095u) &&
        ((uintptr_t)lfb > (uintptr_t)aperture ?
         (uintptr_t)lfb - (uintptr_t)aperture >= bytes :
         (uintptr_t)aperture - (uintptr_t)lfb >= lfb_size);
    const bool staged = private_ram && caps->backend == BARE_GPU_BACKEND_GEN8_HW &&
                        caps->can_3d_triangle && !caps->quarantined && bare_gen8_window_available();
    gm965_window = NULL;
    gm965_lfb = private_ram && !staged && !caps->quarantined ? lfb : NULL;
    gm965_bytes = gm965_lfb ? lfb_size : 0;
    const bool resident_fill = staged || (virgl_resident && direct_scanout) || native_resident;
    *out = (WgpuBackend){
        .opaque = lfb,
        .aperture = aperture,
        .aperture_size = bytes,
        .private_ram = private_ram || isolated,
        .isolated_commands = isolated,
        .lfb_size = lfb_size,
        .open = render_open,
        .status = render_status,
        .resets = render_resets,
        .sync = render_sync,
        .rectangle = render_rectangle,
        .triangle = render_triangle,
        .triangle_depth_control = true,
        .triangle_gouraud = true,
        .fragment_blend = true,
        .additive_blend = true,
        .alpha_test = true,
        .texture_triangle = render_texture_triangle,
        .flat_batch = private_ram || (pascal_cmd && isolated),
        .texture_batch = render_texture_batch,
        .stage_depth16 = staged,
        .stage_stable_samplers = staged ? bare_gen8_window_stable : NULL,
        .stage_color_copy = staged ? bare_gen8_window_begin : NULL,
        .resident_begin = has_resident ? bare_gpu_driver_resident_begin : NULL,
        .resident_switch = ((virgl_resident && direct_scanout) || native_resident) ? bare_gpu_driver_resident_switch : NULL,
        .resident_fog = staged || (native_resident && caps->gen9_resident_fog),
        .resident_draw = staged ? bare_gen8_window_draw : has_resident ? bare_gpu_driver_resident_draw : NULL,
        .resident_end = staged ? bare_gen8_window_end : has_resident ? bare_gpu_driver_resident_end : NULL,
        .resident_flat = staged ? bare_gen8_window_flat : has_resident ? bare_gpu_driver_resident_flat : NULL,
        .resident_fill = staged ? bare_gen8_window_fill : resident_fill ? bare_gpu_driver_resident_fill : NULL,
        .resident_present = (virgl_resident && direct_scanout) ? bare_virgl_resident_present : NULL,
        .resident_release = (virgl_resident && direct_scanout) ? bare_virgl_resident_release : NULL,
        .resident_disjoint_fill = resident_fill ? render_resident_disjoint_fill : NULL,
        .texture_alpha = true,
        .texture_packed16 = true,
        .texture_repeat = true,
        .texture_address_uv = true,
        .texture_mirror = true,
    };
    bare_serial("Fenix86: F86GCU rectangle backend uses native CPU\n");
    return true;
}
