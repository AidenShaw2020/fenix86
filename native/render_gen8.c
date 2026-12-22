/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include "render_gen8.h"

#include "gpu3d.h"
#include "render.h"
#include "x86.h"
#include <string.h>
#include <stdlib.h>

enum {
    STAGE_LIMIT = 1024, STAGE_SMALL = 256 * 1024, STAGE_LARGE = STAGE_LIMIT * STAGE_LIMIT * 4,
    TILE_WIDTH_BYTES = 128, TILE_ROWS = 32, TILE_COLUMN_BYTES = 16,
    BLEND_FLAGS = WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_BLEND_ADDITIVE |
                  WGPU_TRIANGLE_BLEND_MULTIPLY,
    DEPTH_FLAGS = WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY | WGPU_TRIANGLE_COMPARE_MASK,
};

typedef struct {
    uint8_t *cpu;
    uint32_t gpu;
    bool failed;
} Gen8Scratch;

static bool enabled, initialized;
static Gen8Scratch color_stage[2], texture_stage[2], depth_stage[2];

typedef enum { GEN8_UNTESTED, GEN8_PASSED, GEN8_REJECTED } Gen8Qualification;
/* RGB565 and XRGB8888 use different color surface state. */
static Gen8Qualification color_qualification[2], fill_qualification[2];
static Gen8Qualification depth_qualification[2];
static Gen8Qualification projective_qualification;
typedef enum { GEN8_REPEAT, GEN8_CLAMP, GEN8_MIRROR } Gen8Address;
/* Index by U mode, V mode and filter. */
static Gen8Qualification address_qualification[3][3][2];

static unsigned stage_pitch(unsigned row_bytes)
{
    return (row_bytes + 63) & ~63u;
}

/* One guest producer and at most one dedicated physical core. Jobs own
 * the complete validated packet list. Only immutable private sampler and
 * window addresses cross cores, never guest pointers. */
enum { DRAW_SLOTS = 8 };
typedef struct {
    WgpuTextureTriangleCommand packets[WGPU_TEXTURE_BATCH_LARGE_MAX];
    G3dTarget state;
    unsigned count;
} DrawJob;
static DrawJob draw_jobs[DRAW_SLOTS];
static _Alignas(64) unsigned produced;
static _Alignas(64) unsigned consumed;
static bool worker_online, worker_failed;

static bool wait_for_room(unsigned remaining)
{
    const unsigned head = __atomic_load_n(&produced, __ATOMIC_RELAXED);
    if (head - __atomic_load_n(&consumed, __ATOMIC_ACQUIRE) > remaining) {
        const uint64_t start = bare_time_us();
        do {
            if (bare_time_us() - start > 500000) {
                __atomic_store_n(&worker_failed, true, __ATOMIC_RELEASE);
                break;
            }
            cpu_pause();
        } while (head - __atomic_load_n(&consumed, __ATOMIC_ACQUIRE) > remaining);
    }
    if (!__atomic_load_n(&worker_failed, __ATOMIC_ACQUIRE))
        return true;
    enabled = false;
    return false;
}

static bool draw_sync(const G3dTarget *state, const G3dVertex *vertices, unsigned count)
{
    return wait_for_room(0) && gpu3d_draw(state, vertices, count);
}

static void *alloc_sync(unsigned pages, uint32_t *gpu)
{
    return wait_for_room(0) ? gpu3d_alloc(pages, gpu) : NULL;
}

static Gen8Scratch *scratch(Gen8Scratch stages[2], unsigned bytes)
{
    const bool large = bytes > STAGE_SMALL;
    Gen8Scratch *stage = &stages[large];
    if (!stage->cpu && !stage->failed) {
        const unsigned pages = (large ? STAGE_LARGE : STAGE_SMALL) / 4096;
        stage->cpu = alloc_sync(pages, &stage->gpu);
        stage->failed = !stage->cpu || !stage->gpu;
    }
    return stage->failed ? NULL : stage;
}

bool bare_gen8_configure(void)
{
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    const uint32_t required = (1u << 19) | (1u << 26); /* CLFLUSH and SSE2/MFENCE */
    enabled = (cpu[3] & required) == required && ((cpu[1] >> 8) & 255u) == 8u &&
              gpu3d_probe();
    bare_serial(enabled ? "Fenix86: experimental Cherryview F86GCU candidate\n" :
                          "Fenix86: Gen8 unavailable, using F86GCU CPU renderer\n");
    return enabled;
}

static bool open_gen8(void)
{
    if (initialized)
        return true;
    initialized = gpu3d_open();
    if (!initialized) {
        enabled = false;
        bare_serial("Fenix86: Gen8 initialization failed, using F86GCU CPU renderer\n");
    }
    return initialized;
}

/* Keep full readback validation without a call to memcpy per pixel.
 * Rows start on cache-line boundaries and have no partial pixels. */
static bool filled_row(const uint8_t *row, unsigned bytes, unsigned pixel_bytes, uint32_t color)
{
    const uint32_t pair = pixel_bytes == 2 ? color | (color << 16) : color;
    const uint64_t expected = ((uint64_t)pair << 32) | pair;
    while (bytes >= 8) {
        uint64_t value;
        __builtin_memcpy(&value, row, sizeof(value));
        if (value != expected)
            return false;
        row += 8;
        bytes -= 8;
    }
    while (bytes) {
        const unsigned actual = pixel_bytes == 2 ? *(const uint16_t *)row : *(const uint32_t *)row;
        if (actual != color)
            return false;
        row += pixel_bytes;
        bytes -= pixel_bytes;
    }
    return true;
}

static void fill_vertices(G3dVertex vertices[6], unsigned x, unsigned y, unsigned width,
                          unsigned height, uint32_t color, bool color32)
{
    G3dVertex solid = {.a = 1.f};
    if (color32) {
        solid.r = (float)((color >> 16) & 255u) / 255.f;
        solid.g = (float)((color >> 8) & 255u) / 255.f;
        solid.b = (float)(color & 255u) / 255.f;
        solid.a = (float)(color >> 24) / 255.f;
    } else {
        solid.r = (float)(color >> 11) / 31.f;
        solid.g = (float)((color >> 5) & 63u) / 63.f;
        solid.b = (float)(color & 31u) / 31.f;
    }
    for (unsigned i = 0; i < 6; ++i) {
        vertices[i] = solid;
        vertices[i].x = (float)x;
        vertices[i].y = (float)y;
    }
    vertices[1].x = vertices[3].x = vertices[5].x = (float)(x + width);
    vertices[2].y = vertices[3].y = vertices[4].y = (float)(y + height);
}

static Gen8Scratch *draw_fill(unsigned width, unsigned height, unsigned pixel_bytes, uint32_t color)
{
    const unsigned row_bytes = width * pixel_bytes;
    const unsigned pitch = stage_pitch(row_bytes), bytes = pitch * height;
    const unsigned capacity = bytes > STAGE_SMALL ? STAGE_LARGE : STAGE_SMALL;
    const unsigned guarded_bytes = capacity - bytes >= 64 ? bytes + 64 : bytes;
    Gen8Scratch *stage = scratch(color_stage, bytes);
    if (!stage)
        return NULL;

    const bool color32 = pixel_bytes == 4;
    G3dVertex vertices[6];
    fill_vertices(vertices, 0, 0, width, height, color, color32);
    const G3dTarget target = {.color = stage->gpu, .pitch = pitch, .width = width,
                              .height = height, .color_bgra8888 = color32};

    /* A differing low byte detects untouched pixels, even for zero fills. */
    const uint8_t guard = (uint8_t)~color;
    memset(stage->cpu, guard, guarded_bytes);
    gpu3d_flush_cpu(stage->cpu, guarded_bytes);
    if (!draw_sync(&target, vertices, sizeof(vertices) / sizeof(vertices[0]))) {
        enabled = false;
        bare_serial("Fenix86: Gen8 fill submission failed, using F86GCU fallback\n");
        return NULL;
    }
    gpu3d_flush_cpu(stage->cpu, guarded_bytes);

    for (unsigned y = 0; y < height; ++y) {
        const uint8_t *row = stage->cpu + y * pitch;
        if (!filled_row(row, row_bytes, pixel_bytes, color))
            return NULL;
        for (unsigned x = row_bytes; x < pitch; ++x)
            if (row[x] != guard)
                return NULL;
    }
    for (unsigned x = bytes; x < guarded_bytes; ++x)
        if (stage->cpu[x] != guard)
            return NULL;
    return stage;
}

bool bare_gen8_fill(uint8_t *dst, uint32_t pitch, unsigned width, unsigned height,
                    unsigned pixel_bytes, uint32_t color)
{
    const bool color32 = pixel_bytes == 4;
    Gen8Qualification *qualified = &fill_qualification[color32];
    if (!enabled || *qualified == GEN8_REJECTED || (pixel_bytes != 2 && !color32) ||
        !width || !height || width > STAGE_LIMIT || height > STAGE_LIMIT ||
        pitch < width * pixel_bytes || !dst || !open_gen8())
        return false;

    if (*qualified == GEN8_UNTESTED) {
        if (!draw_fill(7, 3, pixel_bytes, color32 ? 0xc52ba6f1u : 0x4ab3u) ||
            !draw_fill(9, 5, pixel_bytes, color32 ? 0x00ff0380u : 0xfb01u))
            goto rejected;
        *qualified = GEN8_PASSED;
        bare_serial(color32 ? "Fenix86: Gen8 XRGB8888 fill self-test passed\n" :
                              "Fenix86: Gen8 RGB565 fill self-test passed\n");
    }

    if (!color32)
        color &= 0xffffu;
    /* A solid clear has identical rows. Keep a private copy of one row
     * only after every pixel and both padding guards passed readback.
     * Scratch can then be reused freely between matching clears. */
    enum { CLEAR_SLOTS = 4 };
    static struct {
        unsigned width, height, pixel_bytes;
        uint32_t color;
        uint8_t row[STAGE_LIMIT * 4];
    } clears[CLEAR_SLOTS];
    static unsigned cursor;
    const unsigned row_bytes = width * pixel_bytes;
    for (unsigned i = 0; i < CLEAR_SLOTS; ++i) {
        if (clears[i].width != width || clears[i].height != height ||
            clears[i].pixel_bytes != pixel_bytes || clears[i].color != color)
            continue;
        for (unsigned y = 0; y < height; ++y)
            memcpy(dst + y * (size_t)pitch, clears[i].row, row_bytes);
        return true;
    }
    Gen8Scratch *stage = draw_fill(width, height, pixel_bytes, color);
    if (!stage)
        goto rejected;

    const unsigned slot = cursor++ % CLEAR_SLOTS;
    memcpy(clears[slot].row, stage->cpu, row_bytes);
    clears[slot].width = width;
    clears[slot].height = height;
    clears[slot].pixel_bytes = pixel_bytes;
    clears[slot].color = color;
    const unsigned source_pitch = stage_pitch(row_bytes);
    for (unsigned y = 0; y < height; ++y)
        memcpy(dst + y * (size_t)pitch, stage->cpu + y * source_pitch, row_bytes);
    return true;

rejected:
    *qualified = GEN8_REJECTED;
    if (enabled)
        bare_serial(color32 ? "Fenix86: Gen8 XRGB8888 fill readback rejected\n" :
                              "Fenix86: Gen8 RGB565 fill readback rejected\n");
    return false;
}

static void texture_sampler_state(G3dTarget *state, uint32_t flags)
{
    state->bilinear = (flags & WGPU_TEXTURE_FILTER_LINEAR) != 0;
    const uint32_t mixed = flags & WGPU_TEXTURE_MIXED_AXES;
    const uint32_t mirror = flags & WGPU_TEXTURE_MIRROR_AXES;
    const bool independent = (mixed | mirror) != 0;
    state->clamp_to_edge = !(flags & WGPU_TEXTURE_REPEAT) && !independent;
    state->mirror_u = (mirror & WGPU_TEXTURE_MIRROR_U) != 0;
    state->mirror_v = (mirror & WGPU_TEXTURE_MIRROR_V) != 0;
    state->clamp_u = independent && !(mixed & WGPU_TEXTURE_REPEAT_U) && !state->mirror_u;
    state->clamp_v = independent && !(mixed & WGPU_TEXTURE_REPEAT_V) && !state->mirror_v;
}

/* Compare all meaningful bytes against the exact private snapshot that
 * fed the sampler. Only an explicitly stable window permits a repeat
 * lookup without rereading the source, after a match in this window.
 * Padding and address/filter state do not affect the texels.
 * These allocations never alias scratch used by qualification draws. */
typedef struct {
    Gen8Scratch stage;
    uint8_t *snapshot;
    uint32_t offset, width, height, format, pixel_bytes, source_pitch;
    bool valid;
} Gen8CachedTexture;

/* Separate bounded pools keep tiny sprites from evicting large surfaces.
 * Allocate on demand, at most 4.5 MiB each of snapshots and sampler data. */
static Gen8CachedTexture cache[128 + 64 + 16 + 8];
static unsigned next_texture[4];
static bool stable_samplers;
static bool sampler_seen[sizeof(cache) / sizeof(cache[0])];

void bare_gen8_forget_samplers(void)
{
    if (stable_samplers)
        memset(sampler_seen, 0, sizeof(sampler_seen));
}

/* Test a full cache line per branch on SSE2 hosts. */
static bool texture_equal(const uint8_t *a, const uint8_t *b, unsigned bytes)
{
#if defined(__SSE2__)
    typedef uint64_t Pair __attribute__((vector_size(16)));
    while (bytes >= 64) {
        Pair diff = {0, 0};
        for (unsigned i = 0; i < 64; i += 16) {
            Pair x, y;
            __builtin_memcpy(&x, a + i, sizeof(x));
            __builtin_memcpy(&y, b + i, sizeof(y));
            diff |= x ^ y;
        }
        if (diff[0] | diff[1])
            return false;
        a += 64;
        b += 64;
        bytes -= 64;
    }
#endif
    return !bytes || !memcmp(a, b, bytes);
}

static Gen8CachedTexture *cached_texture(const uint8_t *lfb, const WgpuTriangleTexture *t,
                                        bool alpha, unsigned bytes, bool *hit)
{
    const unsigned row = t->width * t->pixel_bytes;
    const unsigned format = (t->flags & (WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_ARGB1555)) |
                            (alpha ? WGPU_TEXTURE_BLEND_ALPHA : 0u);
    static const unsigned offsets[] = {0, 128, 192, 208, 216};
    const unsigned pool = bytes < 4096 ? 0 : bytes <= 16384 ? 1 : bytes <= 65536 ? 2 : 3;
    const unsigned start = offsets[pool], count = offsets[pool + 1] - start;
    const unsigned capacity = 4096u << (pool * 2);
    Gen8CachedTexture *slot = NULL;
    *hit = false;
    for (unsigned i = start; i < start + count; ++i) {
        Gen8CachedTexture *entry = &cache[i];
        if (!entry->valid || entry->offset != t->offset || entry->format != format ||
            entry->width != t->width || entry->height != t->height || entry->pixel_bytes != t->pixel_bytes)
            continue;
        slot = entry;
        if (stable_samplers && sampler_seen[i] && entry->source_pitch == t->pitch) {
            *hit = true;
            return entry;
        }
        unsigned y = 0;
        if (row == t->pitch) {
            if (texture_equal(entry->snapshot, lfb + t->offset, row * t->height))
                y = t->height;
        } else {
            while (y < t->height && texture_equal(entry->snapshot + y * row, lfb + t->offset + y * t->pitch, row))
                ++y;
        }
        if (y == t->height) {
            entry->source_pitch = t->pitch;
            sampler_seen[i] = stable_samplers;
            *hit = true;
            return entry;
        }
        break;
    }
    if (!slot)
        slot = &cache[start + next_texture[pool]++ % count];
    if (slot->stage.failed)
        return NULL;
    if (!slot->snapshot) {
        slot->snapshot = malloc(capacity);
        if (slot->snapshot)
            slot->stage.cpu = alloc_sync(capacity / 4096, &slot->stage.gpu);
        if (!slot->snapshot || !slot->stage.cpu || !slot->stage.gpu) {
            free(slot->snapshot);
            slot->snapshot = NULL;
            slot->stage.failed = true;
            return NULL;
        }
    }
    slot->valid = false;
    sampler_seen[slot - cache] = stable_samplers;
    slot->source_pitch = t->pitch;
    slot->width = t->width;
    slot->height = t->height;
    slot->pixel_bytes = t->pixel_bytes;
    slot->offset = t->offset;
    slot->format = format;
    if (row == t->pitch)
        memcpy(slot->snapshot, lfb + t->offset, row * t->height);
    else
        for (unsigned y = 0; y < t->height; ++y)
            memcpy(slot->snapshot + y * row, lfb + t->offset + y * t->pitch, row);
    return slot;
}

/* Test R/G/B ordering and the sampled alpha before using packed texels.
 * A format mismatch retains the expanded BGRA upload path. */
static bool qualify_packed(G3dTextureFormat format)
{
    static Gen8Qualification results[3];
    Gen8Qualification *result = &results[format];
    if (*result != GEN8_UNTESTED)
        return *result == GEN8_PASSED;
    *result = GEN8_REJECTED;
    enum { PITCH = 64 };
    Gen8Scratch *tex = scratch(texture_stage, PITCH);
    Gen8Scratch *dst = scratch(color_stage, 2 * PITCH);
    if (!tex || !dst)
        return false;
    const G3dVertex v[] = {
        {.r=1, .g=1, .b=1, .a=1}, {.x=2, .r=1, .g=1, .b=1, .a=1},
        {.y=2, .r=1, .g=1, .b=1, .a=1},
    };
    G3dTarget target = {.color = dst->gpu, .width = 2, .height = 2, .pitch = PITCH,
        .color_bgra8888 = true, .texture = tex->gpu, .texture_format = format,
        .tex_width = 1, .tex_height = 1, .tex_pitch = PITCH, .clamp_to_edge = true};
    const bool four = format == G3D_TEX_ARGB4444;
    for (unsigned i = 0; i < 2; ++i) {
        target.bilinear = i != 0;
        *(uint16_t *)tex->cpu = four ? (i ? 0x7f35 : 0x135f) : (i ? 0xfc00 : 0x03e0);
        const uint32_t expected = four ? (i ? 0x77ff3355u : 0x113355ffu) :
                                         (i ? 0xffff0000u : 0x0000ff00u);
        memset(dst->cpu, 0x39, 2 * PITCH);
        gpu3d_flush_cpu(tex->cpu, PITCH);
        gpu3d_flush_cpu(dst->cpu, 2 * PITCH);
        if (!draw_sync(&target, v, 3)) {
            enabled = false;
            return false;
        }
        gpu3d_flush_cpu(dst->cpu, 2 * PITCH);
        if (*(uint32_t *)dst->cpu != expected ||
            *(uint32_t *)(dst->cpu + PITCH + 4) != 0x39393939u)
            return false;
    }
    *result = GEN8_PASSED;
    return true;
}

static bool drain_private_draw(void)
{
    if (wait_for_room(0) && gpu3d_finish_draw())
        return true;
    enabled = false;
    bare_serial("Fenix86: private Gen8 draw failed, discarding window\n");
    return false;
}

static bool stage_texture(const uint8_t *lfb, const WgpuTriangleTexture *texture, G3dTarget *state)
{
    const bool alpha = (state->source_over || state->alpha_test) &&
                       (texture->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA));
    state->texture_format = G3D_TEX_BGRA8888;
    if (alpha && texture->pixel_bytes == 2 &&
        (texture->flags & (WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_ARGB1555))) {
        const G3dTextureFormat format = (texture->flags & WGPU_TEXTURE_ARGB4444) ?
                                        G3D_TEX_ARGB4444 : G3D_TEX_ARGB1555;
        if (qualify_packed(format))
            state->texture_format = format;
        if (!enabled)
            return false;
    }
    const bool packed = state->texture_format != G3D_TEX_BGRA8888;
    const unsigned pitch = stage_pitch(texture->width * (packed ? 2u : 4u));
    const unsigned bytes = pitch * texture->height;
    bool hit = false;
    Gen8CachedTexture *entry = bytes <= STAGE_SMALL && bytes >= 512 && texture->pixel_bytes <= 4 ?
        cached_texture(lfb, texture, alpha, bytes, &hit) : NULL;
    Gen8Scratch *stage = entry ? &entry->stage : scratch(texture_stage, bytes);
    if (!stage)
        return false;
    if (!hit) {
        /* Cache hits keep the previous GPU-visible texture immutable. */
        if (!drain_private_draw())
            return false;
        const uint32_t force = alpha ? 0u : 0xff000000u;
        const unsigned row = texture->width * texture->pixel_bytes;
        if ((packed || (alpha && texture->pixel_bytes == 4)) && row == pitch &&
            (entry || texture->pitch == pitch)) {
            memcpy(stage->cpu, entry ? entry->snapshot : lfb + texture->offset, bytes);
        } else for (unsigned y = 0; y < texture->height; ++y) {
            const uint8_t *src = entry ? entry->snapshot + y * texture->width * texture->pixel_bytes :
                                        lfb + texture->offset + y * texture->pitch;
            uint32_t *dst = (void *)(stage->cpu + y * pitch);
            if (packed || (alpha && texture->pixel_bytes == 4))
                memcpy(dst, src, texture->width * texture->pixel_bytes);
            else
                for (unsigned x = 0; x < texture->width; ++x)
                    dst[x] = force | bare_render_texel(src, texture, x);
        }
        gpu3d_flush_cpu(stage->cpu, bytes);
        if (entry)
            entry->valid = true;
    }
    state->texture = stage->gpu;
    state->tex_width = texture->width;
    state->tex_height = texture->height;
    state->tex_pitch = pitch;
    texture_sampler_state(state, texture->flags);
    return true;
}

static void copy_depth(uint8_t *tiled, unsigned tiled_pitch, uint8_t *linear, unsigned linear_pitch,
                       unsigned width_bytes, unsigned height, bool to_gpu)
{
    /* Tile Y stores each 16-byte column across 32 rows before the next column. */
    unsigned y = 0;
    for (; y + 4 <= height; y += 4) {
        uint8_t *row = tiled + y / TILE_ROWS * tiled_pitch * TILE_ROWS +
                       y % TILE_ROWS * TILE_COLUMN_BYTES;
        uint8_t *src = linear + y * linear_pitch;
        unsigned x = 0;
        /* Four rows of a 16-byte Y column make one contiguous cache line.
         * Move each complete line once. Guest rows need not be aligned. */
        for (; x + 16 <= width_bytes; x += 16) {
            uint8_t *column = row + x * TILE_ROWS;
            if (to_gpu) {
                for (unsigned i = 0; i < 4; ++i)
                    __builtin_memcpy(column + 16*i, src + x + linear_pitch*i, 16);
            } else {
                for (unsigned i = 0; i < 4; ++i)
                    __builtin_memcpy(src + x + linear_pitch*i, column + 16*i, 16);
            }
        }
        if (x != width_bytes)
            for (unsigned i = 0; i < 4; ++i) {
                uint8_t *column = row + x * TILE_ROWS + 16*i;
                uint8_t *pixels = src + x + linear_pitch*i;
                if (to_gpu) memcpy(column, pixels, width_bytes - x);
                else memcpy(pixels, column, width_bytes - x);
            }
    }
    for (; y < height; ++y) {
        uint8_t *row = tiled + y / TILE_ROWS * tiled_pitch * TILE_ROWS +
                       y % TILE_ROWS * TILE_COLUMN_BYTES;
        for (unsigned x = 0; x < width_bytes; x += TILE_COLUMN_BYTES) {
            uint8_t *gpu = row + x * TILE_ROWS;
            uint8_t *cpu = linear + y * linear_pitch + x;
            unsigned n = width_bytes - x < TILE_COLUMN_BYTES ? width_bytes - x : TILE_COLUMN_BYTES;
            if (to_gpu) memcpy(gpu, cpu, n);
            else memcpy(cpu, gpu, n);
        }
    }
}

static bool qualify_color(bool color32)
{
    Gen8Qualification *result = &color_qualification[color32];
    if (*result != GEN8_UNTESTED)
        return *result == GEN8_PASSED;
    *result = GEN8_REJECTED;

    enum { SIZE = 4, PITCH = 64 };
    Gen8Scratch *color = scratch(color_stage, SIZE * PITCH);
    if (!color)
        return false;
    const unsigned pixel_bytes = color32 ? 4 : 2;
    const uint32_t background = color32 ? 0x5c214b79u : 0x2179u;
    const uint32_t foreground = color32 ? 0x7fff0000u : 0xf800u;
    const float alpha = color32 ? 127.0f / 255.0f : 1.0f;
    const G3dVertex vertices[] = {
        {.x = 0, .y = 0, .r = 1, .a = alpha},
        {.x = SIZE, .y = 0, .r = 1, .a = alpha},
        {.x = 0, .y = 3, .r = 1, .a = alpha},
    };
    const G3dTarget target = {
        .color = color->gpu, .pitch = PITCH, .width = SIZE, .height = SIZE,
        .color_bgra8888 = color32,
    };
    memset(color->cpu, 0x39, SIZE * PITCH);
    for (unsigned y = 0; y < SIZE; ++y)
        for (unsigned x = 0; x < SIZE; ++x)
            memcpy(color->cpu + y * PITCH + x * pixel_bytes, &background, pixel_bytes);
    gpu3d_flush_cpu(color->cpu, SIZE * PITCH);
    if (!draw_sync(&target, vertices, 3)) {
        enabled = false;
        bare_serial("Fenix86: Gen8 color self-test submission failed, using F86GCU CPU renderer\n");
        return false;
    }
    gpu3d_flush_cpu(color->cpu, SIZE * PITCH);
    for (unsigned y = 0; y < SIZE; ++y) {
        const uint8_t *row = color->cpu + y * PITCH;
        for (unsigned x = 0; x < SIZE; ++x) {
            uint32_t actual = 0;
            memcpy(&actual, row + x * pixel_bytes, pixel_bytes);
            const uint32_t expected = 3 * (2 * x + 1) + 4 * (2 * y + 1) < 24 ?
                                      foreground : background;
            if (actual != expected)
                goto mismatch;
        }
        for (unsigned x = SIZE * pixel_bytes; x < PITCH; ++x)
            if (row[x] != 0x39)
                goto mismatch;
    }
    *result = GEN8_PASSED;
    bare_serial(color32 ? "Fenix86: Gen8 XRGB8888 color self-test passed\n" :
                          "Fenix86: Gen8 RGB565 color self-test passed\n");
    return true;

mismatch:
    bare_serial(color32 ? "Fenix86: Gen8 XRGB8888 color self-test mismatch\n" :
                          "Fenix86: Gen8 RGB565 color self-test mismatch\n");
    return false;
}

/* Check textured source-over on the actual device before publishing pixels.
 * At half intensity either adjacent 5-bit code is acceptable. */
static bool qualify_source_over(bool test, bool additive)
{
    static Gen8Qualification results[2][2];
    Gen8Qualification *result = &results[test][additive];
    if (*result != GEN8_UNTESTED)
        return *result == GEN8_PASSED;
    *result = GEN8_REJECTED;
    enum { PITCH = 64, SIZE = 4 };
    Gen8Scratch *color = scratch(color_stage, SIZE * PITCH);
    Gen8Scratch *tex = scratch(texture_stage, PITCH);
    if (!color || !tex)
        return false;
    G3dTarget dst = {.color = color->gpu, .width = SIZE, .height = SIZE, .pitch = PITCH,
        .texture = tex->gpu, .tex_width = 1, .tex_height = 1, .tex_pitch = PITCH,
        .clamp_to_edge = true, .source_over = true, .alpha_test = test, .additive = additive,
        .alpha_compare = G3D_DEPTH_GREATER, .alpha_ref = 64};
    G3dVertex v[3] = {{.r=1, .a=1}, {.x=SIZE, .r=1, .a=1}, {.y=3, .r=1, .a=1}};
    memset(color->cpu, 0x39, SIZE * PITCH);
    for (unsigned y = 0; y < SIZE; ++y)
        for (unsigned x = 0; x < SIZE; ++x)
            ((uint16_t *)(color->cpu + y * PITCH))[x] = 31;
    *(uint32_t *)tex->cpu = 0x80ffffffu;
    gpu3d_flush_cpu(tex->cpu, PITCH);
    gpu3d_flush_cpu(color->cpu, SIZE * PITCH);
    if (!draw_sync(&dst, v, 3)) {
        enabled = false;
        return false;
    }
    gpu3d_flush_cpu(color->cpu, SIZE * PITCH);
    for (unsigned y = 0; y < SIZE; ++y) {
        const uint16_t *row = (const void *)(color->cpu + y * PITCH);
        for (unsigned x = 0; x < PITCH / 2; ++x) {
            if (3 * (2 * x + 1) + 4 * (2 * y + 1) < 24) {
                unsigned r = row[x] >> 11, b = row[x] & 31;
                if ((row[x] & 0x7e0) || r < 15 || r > 16 ||
                    (additive ? b != 31 : (b < 15 || b > 16)))
                    return false;
            } else if (row[x] != (x < SIZE ? 31 : 0x3939))
                return false;
        }
    }
    if (test) {
        /* Same draw must now be rejected, leaving the blended surface intact. */
        uint8_t before[SIZE * PITCH];
        memcpy(before, color->cpu, sizeof(before));
        dst.alpha_ref = 192;
        gpu3d_flush_cpu(color->cpu, sizeof(before));
        if (!draw_sync(&dst, v, 3)) {
            enabled = false;
            return false;
        }
        gpu3d_flush_cpu(color->cpu, sizeof(before));
        if (memcmp(before, color->cpu, sizeof(before)))
            return false;
    }
    *result = GEN8_PASSED;
    return true;
}

static bool qualify_depth(unsigned pixel_bytes)
{
    const bool color32 = pixel_bytes == 4;
    Gen8Qualification *result = &depth_qualification[color32];
    if (*result != GEN8_UNTESTED)
        return *result == GEN8_PASSED;
    *result = GEN8_REJECTED;

    enum { WIDTH = 4, HEIGHT = 4, COLOR_PITCH = 64, Z = 0x4567 };
    Gen8Scratch *color = scratch(color_stage, COLOR_PITCH * HEIGHT);
    Gen8Scratch *depth = scratch(depth_stage, TILE_WIDTH_BYTES * TILE_ROWS);
    if (!color || !depth)
        return false;

    const uint32_t background = color32 ? 0x35212b71u : 0x2b71u;
    const uint32_t foreground = color32 ? 0x7fff0000u : 0xf800u;
    const float alpha = color32 ? 127.0f / 255.0f : 1.0f;
    const float z = (float)Z / 65535.0f;
    const G3dVertex vertices[] = {
        {.x = 0, .y = 0, .r = 1, .a = alpha, .z = z},
        {.x = WIDTH, .y = 0, .r = 1, .a = alpha, .z = z},
        {.x = 0, .y = 3, .r = 1, .a = alpha, .z = z},
    };
    G3dTarget target = {
        .color = color->gpu, .pitch = COLOR_PITCH, .width = WIDTH, .height = HEIGHT,
        .color_bgra8888 = color32, .depth = depth->gpu, .depth_pitch = TILE_WIDTH_BYTES,
        .depth_rows = TILE_ROWS, .depth_write = true,
    };
    /* Each mask selects stored depths below, equal to or above the incoming Z. */
    static const uint8_t pass_masks[] = {7, 0, 4, 2, 6, 1, 5, 3};
    for (unsigned trial = 0; trial <= G3D_DEPTH_GEQUAL + 1; ++trial) {
        const bool read_only = trial > G3D_DEPTH_GEQUAL;
        target.depth_compare = read_only ? G3D_DEPTH_LESS : (G3dDepthCompare)trial;
        target.depth_write = !read_only;

        uint16_t linear[HEIGHT][WIDTH];
        for (unsigned y = 0; y < HEIGHT; ++y) {
            uint8_t *row = color->cpu + y * COLOR_PITCH;
            for (unsigned x = 0; x < WIDTH; ++x) {
                if (color32) ((uint32_t *)row)[x] = background;
                else ((uint16_t *)row)[x] = (uint16_t)background;
                linear[y][x] = Z - 1 + (x + y) % 3;
            }
        }
        copy_depth(depth->cpu, TILE_WIDTH_BYTES, (void *)linear, sizeof(linear[0]),
                   sizeof(linear[0]), HEIGHT, true);
        gpu3d_flush_cpu(color->cpu, COLOR_PITCH * HEIGHT);
        gpu3d_flush_cpu(depth->cpu, TILE_WIDTH_BYTES * TILE_ROWS);
        if (!draw_sync(&target, vertices, 3)) {
            enabled = false;
            bare_serial("Fenix86: Gen8 Z16 self-test submission failed, using F86GCU CPU renderer\n");
            return false;
        }
        gpu3d_flush_cpu(color->cpu, COLOR_PITCH * HEIGHT);
        gpu3d_flush_cpu(depth->cpu, TILE_WIDTH_BYTES * TILE_ROWS);
        copy_depth(depth->cpu, TILE_WIDTH_BYTES, (void *)linear, sizeof(linear[0]),
                   sizeof(linear[0]), HEIGHT, false);
        for (unsigned y = 0; y < HEIGHT; ++y) {
            const uint8_t *row = color->cpu + y * COLOR_PITCH;
            for (unsigned x = 0; x < WIDTH; ++x) {
                /* No pixel center lies exactly on this triangle's diagonal. */
                const bool covered = 3 * (2 * x + 1) + 4 * (2 * y + 1) < 24;
                const unsigned column_depth = (x + y) % 3;
                const bool passes = covered && (pass_masks[target.depth_compare] & (1u << column_depth));
                const uint32_t expected_color = passes ? foreground : background;
                const uint16_t expected_depth = passes && !read_only ? Z : Z - 1 + column_depth;
                const uint32_t actual = color32 ? ((const uint32_t *)row)[x] : ((const uint16_t *)row)[x];
                if (actual != expected_color || linear[y][x] != expected_depth) {
                    bare_serial(color32 ? "Fenix86: Gen8 XRGB8888 Z16 self-test mismatch\n" :
                                          "Fenix86: Gen8 RGB565 Z16 self-test mismatch\n");
                    return false;
                }
            }
        }
    }

    *result = GEN8_PASSED;
    bare_serial(color32 ? "Fenix86: Gen8 XRGB8888 Z16 self-test passed\n" :
                          "Fenix86: Gen8 RGB565 Z16 self-test passed\n");
    return true;
}

/* Constant-Z tests alone do not exercise interpolation of the vertex Z
 * component. This plane ramps from zero to one over four pixel columns. */
static bool qualify_window_depth(void)
{
    static Gen8Qualification result;
    if (result != GEN8_UNTESTED)
        return result == GEN8_PASSED;
    result = GEN8_REJECTED;
    if (!qualify_depth(2))
        return false;
    const G3dVertex triangle[] = {
        {.x = 0, .y = 0, .a = 1},
        {.x = 4, .y = 0, .a = 1, .z = 1},
        {.x = 0, .y = 3, .a = 1},
    };
    G3dTarget target = {
        .color = color_stage[0].gpu, .pitch = 64, .width = 4, .height = 4,
        .depth = depth_stage[0].gpu, .depth_pitch = TILE_WIDTH_BYTES, .depth_rows = TILE_ROWS,
        .depth_write = true, .depth_compare = G3D_DEPTH_ALWAYS,
    };
    const unsigned size = TILE_WIDTH_BYTES * TILE_ROWS;
    uint8_t *tile = depth_stage[0].cpu;
    memset(tile, 0xff, size);
    gpu3d_flush_cpu(tile, size);
    if (!draw_sync(&target, triangle, 3)) {
        enabled = false;
        return false;
    }
    gpu3d_flush_cpu(tile, size);
    uint16_t z[4][4];
    copy_depth(tile, TILE_WIDTH_BYTES, (void *)z, sizeof(z[0]), sizeof(z[0]), 4, false);
    for (unsigned y = 0; y < 4; ++y) {
        for (unsigned x = 0; x < 4; ++x) {
            const bool inside = 3 * (2 * x + 1) + 4 * (2 * y + 1) < 24;
            const int expected = ((2 * x + 1) * 65535 + 4) / 8;
            const int delta = (int)z[y][x] - expected;
            if (inside ? delta > 1 || delta < -1 : z[y][x] != 65535)
                return false;
        }
    }
    result = GEN8_PASSED;
    return true;
}

static bool qualify_projective_texture(void)
{
    if (projective_qualification != GEN8_UNTESTED)
        return projective_qualification == GEN8_PASSED;
    projective_qualification = GEN8_REJECTED;

    enum { SIZE = 4, PITCH = 64 };
    Gen8Scratch *color = scratch(color_stage, SIZE * PITCH);
    Gen8Scratch *texture = scratch(texture_stage, SIZE * PITCH);
    if (!color || !texture)
        return false;
    memset(color->cpu, 0, SIZE * PITCH);
    memset(texture->cpu, 0, SIZE * PITCH);
    for (unsigned y = 0; y < SIZE; ++y) {
        uint32_t *row = (void *)(texture->cpu + y * PITCH);
        for (unsigned x = 0; x < SIZE; ++x)
            row[x] = 0xff000000u | ((x + 1) * 32u << 16) | ((y + 1) * 32u << 8);
    }
    const G3dVertex vertices[] = {
        {.x = 0, .y = 0, .r = 1, .g = 1, .b = 1, .a = 1, .q = .25f},
        {.x = SIZE, .y = 0, .r = 1, .g = 1, .b = 1, .a = 1, .s = 1, .q = 1},
        {.x = 0, .y = 3, .r = 1, .g = 1, .b = 1, .a = 1, .t = .25f, .q = .25f},
    };
    const G3dTarget target = {
        .color = color->gpu, .pitch = PITCH, .width = SIZE, .height = SIZE,
        .color_bgra8888 = true, .texture = texture->gpu, .tex_pitch = PITCH,
        .tex_width = SIZE, .tex_height = SIZE, .projective_texture = true, .clamp_to_edge = true,
    };
    gpu3d_flush_cpu(color->cpu, SIZE * PITCH);
    gpu3d_flush_cpu(texture->cpu, SIZE * PITCH);
    if (!draw_sync(&target, vertices, 3)) {
        enabled = false;
        bare_serial("Fenix86: Gen8 projective self-test submission failed, using F86GCU CPU renderer\n");
        return false;
    }
    gpu3d_flush_cpu(color->cpu, SIZE * PITCH);
    for (unsigned y = 0; y < SIZE; ++y) {
        const uint32_t *row = (const void *)(color->cpu + y * PITCH);
        for (unsigned x = 0; x < SIZE; ++x) {
            uint32_t expected = 0;
            const unsigned center_x = 2 * x + 1, center_y = 2 * y + 1;
            if (3 * center_x + 4 * center_y < 24) {
                /* Point sampling of the rational U,V at the pixel center. */
                const unsigned denominator = 8 + 3 * center_x;
                const unsigned u = 16 * center_x / denominator;
                const unsigned v = 32 * center_y / (6 * denominator);
                expected = 0xff000000u | ((u + 1) * 32u << 16) | ((v + 1) * 32u << 8);
            }
            if (row[x] != expected) {
                bare_serial("Fenix86: Gen8 projective texture self-test mismatch\n");
                return false;
            }
        }
    }
    projective_qualification = GEN8_PASSED;
    bare_serial("Fenix86: Gen8 projective texture self-test passed\n");
    return true;
}

static bool qualify_texture_address(uint32_t flags)
{
    const Gen8Address u = flags & WGPU_TEXTURE_MIRROR_U ? GEN8_MIRROR :
                          flags & WGPU_TEXTURE_REPEAT_U ? GEN8_REPEAT : GEN8_CLAMP;
    const Gen8Address v = flags & WGPU_TEXTURE_MIRROR_V ? GEN8_MIRROR :
                          flags & WGPU_TEXTURE_REPEAT_V ? GEN8_REPEAT : GEN8_CLAMP;
    const bool bilinear = (flags & WGPU_TEXTURE_FILTER_LINEAR) != 0;
    Gen8Qualification *result = &address_qualification[u][v][bilinear];
    if (*result != GEN8_UNTESTED)
        return *result == GEN8_PASSED;
    *result = GEN8_REJECTED;

    enum { SIZE = 4, PITCH = 64 };
    Gen8Scratch *color = scratch(color_stage, SIZE * PITCH);
    Gen8Scratch *texture = scratch(texture_stage, SIZE * PITCH);
    if (!color || !texture)
        return false;

    memset(color->cpu, 0, SIZE * PITCH);
    memset(texture->cpu, 0, SIZE * PITCH);
    for (unsigned y = 0; y < SIZE; ++y) {
        uint32_t *row = (void *)(texture->cpu + y * PITCH);
        for (unsigned x = 0; x < SIZE; ++x)
            row[x] = 0xff000000u | ((x + 1) * 32u << 16) | ((y + 1) * 32u << 8);
    }

    /* A repeated coordinate crosses the bilinear seam. The reflected
     * coordinate samples the high texels, distinct from clamp and wrap. */
    const float repeated = bilinear ? 1.0f : 1.3125f;
    const float mirrored = bilinear ? 1.25f : 1.4375f;
    const float s = u == GEN8_REPEAT ? repeated : u == GEN8_MIRROR ? mirrored : 1.25f;
    const float t = v == GEN8_REPEAT ? repeated : v == GEN8_MIRROR ? mirrored : -.25f;
    const G3dVertex vertices[] = {
        {.x = 0, .y = 0, .r = 1, .g = 1, .b = 1, .a = 1, .s = s, .t = t},
        {.x = SIZE, .y = 0, .r = 1, .g = 1, .b = 1, .a = 1, .s = s, .t = t},
        {.x = 0, .y = 3, .r = 1, .g = 1, .b = 1, .a = 1, .s = s, .t = t},
    };
    G3dTarget target = {
        .color = color->gpu, .pitch = PITCH, .width = SIZE, .height = SIZE,
        .color_bgra8888 = true, .texture = texture->gpu, .tex_pitch = PITCH,
        .tex_width = SIZE, .tex_height = SIZE,
    };
    texture_sampler_state(&target, flags);
    gpu3d_flush_cpu(color->cpu, SIZE * PITCH);
    gpu3d_flush_cpu(texture->cpu, SIZE * PITCH);
    if (!draw_sync(&target, vertices, 3)) {
        enabled = false;
        bare_serial("Fenix86: Gen8 mixed address self-test submission failed, using F86GCU CPU renderer\n");
        return false;
    }
    gpu3d_flush_cpu(color->cpu, SIZE * PITCH);
    const unsigned wrapped = bilinear ? 80u : 64u;
    const unsigned reflected = bilinear ? 112u : 96u;
    const unsigned red = u == GEN8_REPEAT ? wrapped : u == GEN8_MIRROR ? reflected : 128u;
    const unsigned green = v == GEN8_REPEAT ? wrapped : v == GEN8_MIRROR ? reflected : 32u;
    const uint32_t sample = 0xff000000u | (red << 16) | (green << 8);
    for (unsigned y = 0; y < SIZE; ++y) {
        const uint32_t *row = (const void *)(color->cpu + y * PITCH);
        for (unsigned x = 0; x < SIZE; ++x) {
            const uint32_t expected = 3 * (2 * x + 1) + 4 * (2 * y + 1) < 24 ? sample : 0;
            if (row[x] != expected) {
                bare_serial("Fenix86: Gen8 mixed address self-test mismatch\n");
                return false;
            }
        }
    }
    *result = GEN8_PASSED;
    bare_serial("Fenix86: Gen8 mixed address self-test passed\n");
    return true;
}

static bool texture_overlaps_destination(const WgpuTriangleCommand *cmd,
                                         const WgpuTriangleTexture *texture)
{
    const uint32_t row = texture->width * texture->pixel_bytes;
    return !wgpu_triangle_surfaces_disjoint(texture->offset, texture->pitch, row, texture->height,
                cmd->color_offset, cmd->color_pitch, cmd->width * cmd->pixel_bytes, cmd->height) ||
           ((cmd->flags & WGPU_TRIANGLE_DEPTH_TEST) && !(cmd->flags & WGPU_TRIANGLE_DEPTH_READ_ONLY) &&
            !wgpu_triangle_surfaces_disjoint(texture->offset, texture->pitch, row, texture->height,
                cmd->depth_offset, cmd->depth_pitch, cmd->width * 2u, cmd->height));
}

/* The driver submits normalized bytes. Constant-fold the same division
 * once per channel value, retaining exact float rounding at alpha edges. */
#define UNORM4(x) ((x) / 255.0f), (((x)+1) / 255.0f), (((x)+2) / 255.0f), (((x)+3) / 255.0f)
#define UNORM16(x) UNORM4(x), UNORM4((x)+4), UNORM4((x)+8), UNORM4((x)+12)
static const float unorm8[256] = {
    UNORM16(0), UNORM16(16), UNORM16(32), UNORM16(48),
    UNORM16(64), UNORM16(80), UNORM16(96), UNORM16(112),
    UNORM16(128), UNORM16(144), UNORM16(160), UNORM16(176),
    UNORM16(192), UNORM16(208), UNORM16(224), UNORM16(240),
};
#undef UNORM16
#undef UNORM4

static void make_vertices(const WgpuTriangleCommand *command, const WgpuTriangleTexture *texture,
                          unsigned left, unsigned top, unsigned ox, unsigned oy, bool gpu_depth,
                          bool composite, bool projective, G3dVertex *vertices)
{
    const unsigned pixel_bytes = command->pixel_bytes, step = WGPU_TRIANGLE_SUBPIXEL;
    const bool gouraud = (command->flags & WGPU_TRIANGLE_GOURAUD) != 0;
    const uint32_t colors[3] = {command->color, command->color1, command->color2};
    for (unsigned i = 0; i < 3; ++i) {
        const WgpuTriangleVertex *v = &command->vertices[i];
        G3dVertex out = {
            .x = (float)(v->x - left * step) / step,
            .y = (float)(v->y - top * step) / step, .a = 1.0f,
            .z = gpu_depth ? (float)v->z / 65535.0f : 0.0f,
        };
        if (pixel_bytes == 4 && !composite)
            out.a = !texture && !gouraud ? unorm8[colors[0] >> 24] : 0.0f;
        if (!texture && !gouraud && pixel_bytes == 2) {
            out.r = (float)(colors[0] >> 11) / 31.0f;
            out.g = (float)((colors[0] >> 5) & 63u) / 63.0f;
            out.b = (float)(colors[0] & 31u) / 31.0f;
        } else {
            uint32_t rgb = colors[gouraud ? i : 0];
            if (!gouraud && pixel_bytes == 2)
                rgb = bare_render_rgb565((uint16_t)rgb);
            if (texture && !(texture->flags & WGPU_TEXTURE_MODULATE))
                rgb = 0xffffffu;
            out.r = unorm8[(rgb >> 16) & 255u];
            out.g = unorm8[(rgb >> 8) & 255u];
            out.b = unorm8[rgb & 255u];
        }
        if (texture) {
            out.s = (float)(int32_t)texture->vertices[i].u / WGPU_TEXTURE_ONE;
            out.t = (float)(int32_t)texture->vertices[i].v / WGPU_TEXTURE_ONE;
            if (projective) {
                unsigned q = texture->vertices[i].q;
                if (texture->flags & WGPU_TEXTURE_FOG) q &= 65535u;
                out.q = (float)q / 65536.0f;
                out.s *= out.q;
                out.t *= out.q;
            }
        }
        out.x += (float)ox;
        out.y += (float)oy;
        vertices[i] = out;
    }
}

static bool source_over_candidate(const WgpuTriangleCommand *c, const WgpuTriangleTexture *t)
{
    const unsigned acmp = (c->flags & WGPU_TRIANGLE_ALPHA_COMPARE_MASK) >>
                          WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT;
    if ((!t && !(c->flags & WGPU_TRIANGLE_GOURAUD)) || c->pixel_bytes != 2 ||
        ((c->flags & WGPU_TRIANGLE_ALPHA_TEST) && (!acmp || acmp > WGPU_DEPTH_ALWAYS)) ||
        (c->flags & WGPU_TRIANGLE_BLEND_MULTIPLY) ||
        (!(c->flags & (WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_ALPHA_TEST |
                       WGPU_TRIANGLE_BLEND_ADDITIVE)) && !(t && (t->flags & WGPU_TEXTURE_BLEND_ALPHA))))
        return false;
    if (t && (t->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA)) && t->pixel_bytes == 2 &&
        !(t->flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444)))
        return false;
    return !(c->flags & WGPU_TRIANGLE_DEPTH_TEST) ||
        (c->vertices[0].z == c->vertices[1].z && c->vertices[0].z == c->vertices[2].z);
}

/* This surface never aliases guest memory, the command aperture, texture
 * cache or probe scratch. Only a successful END copies pixels to the LFB. */
typedef struct {
    WgpuColorWindow bounds;
    uint8_t *lfb;
    Gen8Scratch *surface;
    unsigned pitch;
    unsigned first_row, end_row;
} Gen8Window;

/* Depth tiles hold 32 rows. Keep a conservative, tile-aligned interval
 * for both surfaces. A one-pixel guard covers edge rounding. Only the
 * submitting CPU updates this interval, before END drains the worker. */
static void mark_window_rows(Gen8Window *w, unsigned top, unsigned bottom)
{
    const unsigned height = w->bounds.height;
    if (top) --top;
    if (bottom < height) ++bottom;
    top -= top % TILE_ROWS;
    bottom = (bottom + TILE_ROWS - 1) & ~(TILE_ROWS - 1u);
    if (bottom > height) bottom = height;
    if (!w->end_row || top < w->first_row) w->first_row = top;
    if (bottom > w->end_row) w->end_row = bottom;
}

static Gen8Scratch window_stage[2];
static Gen8Window window;

static Gen8Scratch window_depth[2];
typedef struct {
    Gen8Scratch *stage;
    uint32_t offset, pitch, tile_pitch, bytes;
    bool dirty;
} Gen8WindowDepth;
static Gen8WindowDepth window_z;

bool bare_gen8_window_has_depth(void)
{
    return window_z.stage != NULL;
}

static bool window_candidate(const WgpuTriangleCommand *c, const WgpuTriangleTexture *t)
{
    if (c->pixel_bytes != 2 || !(c->flags & WGPU_TRIANGLE_GOURAUD) ||
        (c->flags & WGPU_TRIANGLE_BLEND_MULTIPLY))
        return false;
    if (t && (t->flags & (WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_SAMPLE_ALPHA)) &&
        t->pixel_bytes == 2 && !(t->flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444)))
        return false;
    if ((c->flags & WGPU_TRIANGLE_DEPTH_TEST) && window_z.stage &&
        (window_z.offset != c->depth_offset || window_z.pitch != c->depth_pitch))
        return false;
    if (t && (window_z.stage || (c->flags & WGPU_TRIANGLE_DEPTH_TEST))) {
        const uint32_t offset = window_z.stage ? window_z.offset : c->depth_offset;
        const uint32_t pitch = window_z.stage ? window_z.pitch : c->depth_pitch;
        if (!wgpu_triangle_surfaces_disjoint(t->offset, t->pitch, t->width * t->pixel_bytes,
                                           t->height, offset, pitch, c->width * 2u, c->height))
            return false;
    }
    return true;
}

bool bare_gen8_window_available(void)
{
    return enabled;
}

bool bare_gen8_window_begin(void *opaque, const WgpuColorWindow *w)
{
    if (!enabled || window.lfb || !opaque || !w || w->x || w->y ||
        !w->width || !w->height || w->width > STAGE_LIMIT || w->height > STAGE_LIMIT ||
        w->color_pitch < w->width * 2 || !open_gen8() || !qualify_color(false))
        return false;
    /* WGPU has already validated the entire guest span. Keep the staging
     * pitch independent of the guest pitch, including its row padding. */
    unsigned row = w->width * 2, pitch = stage_pitch(row);
    Gen8Scratch *stage = scratch(window_stage, w->height * pitch);
    if (!stage)
        return false;
    const uint8_t *src = (const uint8_t *)opaque + w->color_offset;
    for (unsigned y = 0; y < w->height; ++y)
        memcpy(stage->cpu + y * pitch, src + y * w->color_pitch, row);
    gpu3d_flush_cpu(stage->cpu, w->height * pitch);
    stable_samplers = false;
    window = (Gen8Window){*w, opaque, stage, pitch, 0, 0};
    return true;
}

bool bare_gen8_window_stable(void *opaque, const WgpuColorWindow *w)
{
    if (!bare_gen8_window_begin(opaque, w))
        return false;
    stable_samplers = true;
    bare_gen8_forget_samplers();
    return true;
}

/* WGPU dispatches disjoint fills to the ordinary rectangle backend. A
 * partially overlapping surface must never be treated as this window. */
bool bare_gen8_window_fill(void *opaque, const WgpuRectCommand *cmd)
{
    const WgpuColorWindow *w = &window.bounds;
    if (!enabled || !opaque || window.lfb != opaque || !cmd ||
        cmd->op != WGPU_RECT_FILL || cmd->pixel_bytes != 2 || cmd->color > 0xffffu ||
        cmd->dst.offset != w->color_offset || cmd->dst.pitch != w->color_pitch ||
        !cmd->width || !cmd->height || cmd->width > w->width || cmd->height > w->height ||
        cmd->dst.x > w->width - cmd->width || cmd->dst.y > w->height - cmd->height ||
        fill_qualification[0] != GEN8_PASSED)
        return false;

    const G3dTarget target = {.color = window.surface->gpu, .pitch = window.pitch,
                              .width = w->width, .height = w->height};
    G3dVertex vertices[6];
    fill_vertices(vertices, cmd->dst.x, cmd->dst.y, cmd->width, cmd->height, cmd->color, false);
    if (!draw_sync(&target, vertices, 6)) {
        enabled = false;
        bare_serial("Fenix86: Gen8 offscreen fill failed, discarding window\n");
        return false;
    }
    mark_window_rows(&window, cmd->dst.y, cmd->dst.y + cmd->height);
    return true;
}

bool bare_gen8_window_end(void *opaque)
{
    const Gen8Window saved = window;
    const Gen8WindowDepth z = window_z;
    window_z = (Gen8WindowDepth){0};
    stable_samplers = false;
    window = (Gen8Window){0};
    /* A rejected END must also retire work referencing the private surface. */
    if (saved.end_row && !drain_private_draw())
        return false;
    if (!enabled || !opaque || saved.lfb != opaque)
        return false;
    const unsigned first = saved.first_row, rows = saved.end_row - first;
    if (z.dirty) {
        uint8_t *tile = z.stage->cpu + first * z.tile_pitch;
        const unsigned tile_rows = (rows + TILE_ROWS - 1) & ~(TILE_ROWS - 1u);
        gpu3d_flush_cpu(tile, tile_rows * z.tile_pitch);
        copy_depth(tile, z.tile_pitch, saved.lfb + z.offset + first * z.pitch, z.pitch,
                   saved.bounds.width * 2, rows, false);
    }
    if (rows) {
        const WgpuColorWindow *w = &saved.bounds;
        uint8_t *dst = saved.lfb + w->color_offset;
        gpu3d_flush_cpu(saved.surface->cpu + first * saved.pitch, saved.pitch * rows);
        for (unsigned y = first; y < saved.end_row; ++y)
            memcpy(dst + y * w->color_pitch, saved.surface->cpu + y * saved.pitch, w->width * 2);
    }
    return true;
}

static void group_vertices(const WgpuTriangleCommand *command, const WgpuTriangleTexture *texture,
                           const WgpuTextureTriangleCommand *list, unsigned count,
                           unsigned left, unsigned top, bool gpu_depth, bool composite,
                           bool projective, bool direct, bool additive, G3dVertex *vertices)
{
    for (unsigned i = 0; i < count; ++i) {
        const WgpuTriangleCommand *c = i ? &list[i].triangle : command;
        const WgpuTriangleTexture *t = i && texture ? &list[i].texture : texture;
        G3dVertex *v = vertices + i * 3;
        make_vertices(c, t, left, top, 0, 0, gpu_depth, composite, projective, v);
        if (list && (list[i].texture.flags & WGPU_TEXTURE_FOG)) {
            const WgpuTextureVertex *fv = list[i].texture.vertices;
            const uint32_t rgb = (fv[0].q >> 24) | ((fv[1].q >> 16) & 0xff00u) |
                                 ((fv[2].q >> 8) & 0xff0000u);
            for (unsigned j = 0; j < 3; ++j)
                v[j].fog_rgba = rgb | ((fv[j].q << 8) & 0xff000000u);
        }
        if (direct && (additive || (c->flags & (WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_ALPHA_TEST)))) {
            const uint32_t colors[] = {c->color, c->color1, c->color2};
            for (unsigned j = 0; j < 3; ++j)
                v[j].a = unorm8[colors[c->flags & WGPU_TRIANGLE_GOURAUD ? j : 0] >> 24];
        }
    }
}

/* Invoked one job at a time so the AP can park between draws. */
void bare_gen8_worker(void)
{
    if (!__atomic_load_n(&worker_online, __ATOMIC_RELAXED))
        __atomic_store_n(&worker_online, true, __ATOMIC_RELEASE);
    const unsigned tail = __atomic_load_n(&consumed, __ATOMIC_RELAXED);
    if (tail == __atomic_load_n(&produced, __ATOMIC_ACQUIRE)) {
        cpu_pause();
        return;
    }
    const DrawJob *job = &draw_jobs[tail % DRAW_SLOTS];
    if (!__atomic_load_n(&worker_failed, __ATOMIC_ACQUIRE)) {
        G3dVertex vertices[3 * WGPU_TEXTURE_BATCH_LARGE_MAX];
        const WgpuTextureTriangleCommand *first = job->packets;
        group_vertices(&first->triangle, first->texture.pixel_bytes ? &first->texture : NULL,
                       first, job->count, 0, 0, job->state.depth != 0, false,
                       job->state.projective_texture, true, job->state.additive, vertices);
        if (!gpu3d_draw_private(&job->state, vertices, job->count * 3))
            __atomic_store_n(&worker_failed, true, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&consumed, tail + 1, __ATOMIC_RELEASE);
}

static bool queue_group(const G3dTarget *state, const WgpuTextureTriangleCommand *list, unsigned count)
{
    if (!list || !count || count > WGPU_TEXTURE_BATCH_LARGE_MAX || !wait_for_room(DRAW_SLOTS - 1))
        return false;
    const unsigned head = __atomic_load_n(&produced, __ATOMIC_RELAXED);
    DrawJob *job = &draw_jobs[head % DRAW_SLOTS];
    job->state = *state;
    job->count = count;
    memcpy(job->packets, list, count * sizeof(*list));
    __atomic_store_n(&produced, head + 1, __ATOMIC_RELEASE);
    return true;
}

/* Extra commands have the same validated target, sampler and fragment state.
 * Keep the union of their rectangles private until the completion fence. */
static bool draw_group(uint8_t *lfb, const WgpuTriangleCommand *command,
                       const WgpuTriangleTexture *texture,
                       const WgpuTextureTriangleCommand *list, unsigned count, Gen8Window *pinned)
{
    const unsigned pixel_bytes = command->pixel_bytes;
    const bool depth = (command->flags & WGPU_TRIANGLE_DEPTH_TEST) != 0;
    const unsigned compare = (command->flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT;
    if (!enabled || (command->flags & ~(WGPU_TRIANGLE_GOURAUD | DEPTH_FLAGS | BLEND_FLAGS |
                                        WGPU_TRIANGLE_ALPHA_TEST_FLAGS)) ||
        (pixel_bytes != 2 && pixel_bytes != 4) || compare > WGPU_DEPTH_ALWAYS)
        return false;
    const bool gouraud = (command->flags & WGPU_TRIANGLE_GOURAUD) != 0;
    const uint32_t z = command->vertices[0].z;
    /* Outside a private window, keep the exact portable varying-Z test.
     * Flat untextured color has no shading work worth offloading. */
    const bool varying_depth = depth && (z != command->vertices[1].z || z != command->vertices[2].z);
    const bool blend = (command->flags & BLEND_FLAGS) ||
                       (texture && (texture->flags & WGPU_TEXTURE_BLEND_ALPHA));
    const bool test = (command->flags & WGPU_TRIANGLE_ALPHA_TEST) != 0;
    const bool additive = (command->flags & WGPU_TRIANGLE_BLEND_ADDITIVE) != 0;
    const bool direct = (pinned ? window_candidate(command, texture) :
                         source_over_candidate(command, texture)) && open_gen8() &&
                        ((!blend && !test) || qualify_source_over(test, additive));
    if (!enabled || ((pinned || count > 1) && !direct))
        return false;
    const bool composite = (!pinned && varying_depth) || ((blend || test) && !direct);
    if (composite && ((!texture && !gouraud) || compare == WGPU_DEPTH_NEVER))
        return false;
    const bool gpu_depth = depth && !composite;
    const bool projective = texture && ((texture->flags & WGPU_TEXTURE_FOG) || texture->vertices[0].q != texture->vertices[1].q ||
                                       texture->vertices[0].q != texture->vertices[2].q);
    if (texture && (!texture->width || !texture->height || texture->width > STAGE_LIMIT ||
        texture->height > STAGE_LIMIT ||
        ((projective || composite || direct) && texture_overlaps_destination(command, texture))))
        return false;

    uint32_t left = command->vertices[0].x, top = command->vertices[0].y;
    uint32_t right = left, bottom = top;
    for (unsigned i = 1; i < count * 3; ++i) {
        const WgpuTriangleVertex *v = i < 3 ? &command->vertices[i] :
            &list[i / 3].triangle.vertices[i % 3];
        if (v->x < left) left = v->x;
        if (v->y < top) top = v->y;
        if (v->x > right) right = v->x;
        if (v->y > bottom) bottom = v->y;
    }
    const uint32_t step = WGPU_TRIANGLE_SUBPIXEL;
    left /= step;
    top /= step;
    right = (right + step - 1) / step;
    bottom = (bottom + step - 1) / step;
    const unsigned draw_top = top, draw_bottom = bottom;
    if (pinned) {
        if (right > command->width || bottom > command->height)
            return false;
        left = top = 0;
        right = command->width;
        bottom = command->height;
    }
    const uint32_t width = right - left, height = bottom - top;
    if (!width || !height || width > STAGE_LIMIT || height > STAGE_LIMIT)
        return false;

    if (!open_gen8())
        return false;

    if (!qualify_color(composite || pixel_bytes == 4))
        return false;
    if (texture && (texture->flags & (WGPU_TEXTURE_MIXED_AXES | WGPU_TEXTURE_MIRROR_AXES)) &&
        !qualify_texture_address(texture->flags))
        return false;
    if (projective && !qualify_projective_texture())
        return false;
    if (gpu_depth && !(pinned ? qualify_window_depth() : qualify_depth(pixel_bytes)))
        return false;

    const uint32_t row_bytes = width * (composite ? 4u : pixel_bytes), pitch = stage_pitch(row_bytes);
    const uint32_t stage_bytes = height * pitch;
    Gen8Scratch *stage = pinned ? pinned->surface : scratch(color_stage, stage_bytes);
    if (!stage)
        return false;

    G3dTarget state = {.color = stage->gpu, .pitch = pitch, .width = width, .height = height,
                       .color_bgra8888 = composite || pixel_bytes == 4, .source_over = direct && blend, .additive = direct && additive,
                       .projective_texture = projective,
                       .vertex_fog = pinned && list && (list[0].texture.flags & WGPU_TEXTURE_FOG)};
    if (direct && test) {
        state.alpha_test = true;
        state.alpha_ref = (uint8_t)(command->flags >> WGPU_TRIANGLE_ALPHA_REF_SHIFT);
        unsigned fn = (command->flags & WGPU_TRIANGLE_ALPHA_COMPARE_MASK) >>
                      WGPU_TRIANGLE_ALPHA_COMPARE_SHIFT;
        state.alpha_compare = fn == WGPU_DEPTH_ALWAYS ? G3D_DEPTH_ALWAYS : (G3dDepthCompare)fn;
    }
    if (texture && !stage_texture(lfb, texture, &state))
        return false;

    Gen8Scratch *depth_buffer = NULL;
    uint8_t *depth_pixels = NULL;
    unsigned depth_bytes = 0;
    if (gpu_depth) {
        static const G3dDepthCompare modes[] = {
            G3D_DEPTH_LESS, G3D_DEPTH_NEVER, G3D_DEPTH_LESS, G3D_DEPTH_EQUAL,
            G3D_DEPTH_LEQUAL, G3D_DEPTH_GREATER, G3D_DEPTH_NOT_EQUAL, G3D_DEPTH_GEQUAL, G3D_DEPTH_ALWAYS,
        };
        state.depth_pitch = (width * 2 + TILE_WIDTH_BYTES - 1) & ~(TILE_WIDTH_BYTES - 1u);
        state.depth_rows = (height + TILE_ROWS - 1) & ~(TILE_ROWS - 1u);
        state.depth_write = !(command->flags & WGPU_TRIANGLE_DEPTH_READ_ONLY);
        state.depth_compare = modes[compare];
        depth_bytes = state.depth_pitch * state.depth_rows;
        depth_buffer = scratch(pinned ? window_depth : depth_stage, depth_bytes);
        if (!depth_buffer)
            return false;
        state.depth = depth_buffer->gpu;
        depth_pixels = lfb + command->depth_offset + top * command->depth_pitch + left * 2;
        if (!pinned || !window_z.stage) {
            copy_depth(depth_buffer->cpu, state.depth_pitch, depth_pixels, command->depth_pitch,
                       width * 2, height, true);
            gpu3d_flush_cpu(depth_buffer->cpu, depth_bytes);
            if (pinned)
                window_z = (Gen8WindowDepth){depth_buffer, command->depth_offset,
                    command->depth_pitch, state.depth_pitch, depth_bytes, false};
        }
    }

    uint8_t *target = lfb + command->color_offset + top * command->color_pitch + left * pixel_bytes;
    if (!pinned) {
        if (composite)
            memset(stage->cpu, 0, stage_bytes);
        else
            for (uint32_t y = 0; y < height; ++y)
                memcpy(stage->cpu + y * pitch, target + y * command->color_pitch, row_bytes);
        gpu3d_flush_cpu(stage->cpu, stage_bytes);
    }

    /* Scratch textures also serve qualification probes. Only the private
     * cache and untextured draws may overlap preparation of the next list. */
    const bool defer = pinned && (!texture || (state.texture != texture_stage[0].gpu &&
                                                state.texture != texture_stage[1].gpu));
    if (defer && direct && !composite && list &&
        __atomic_load_n(&worker_online, __ATOMIC_ACQUIRE)) {
        if (!queue_group(&state, list, count))
            return false;
        if (gpu_depth && state.depth_write) window_z.dirty = true;
        mark_window_rows(pinned, draw_top, draw_bottom);
        return true;
    }
    G3dVertex vertices[3 * WGPU_TEXTURE_BATCH_LARGE_MAX];
    group_vertices(command, texture, list, count, left, top, gpu_depth, composite,
                   projective, direct, additive, vertices);
    if (!wait_for_room(0) || !(defer ? gpu3d_draw_private : gpu3d_draw)(&state, vertices, count * 3)) {
        /* A failed submission may have touched private scratch only. Never
         * reuse those pages or publish them to the guest after a failure. */
        enabled = false;
        bare_serial("Fenix86: Gen8 draw failed, using F86GCU CPU renderer\n");
        return false;
    }
    if (pinned) {
        if (gpu_depth && state.depth_write) window_z.dirty = true;
        mark_window_rows(pinned, draw_top, draw_bottom);
        return true;
    }
    gpu3d_flush_cpu(stage->cpu, stage_bytes);
    if (composite) {
        bare_render_commit_shaded(lfb, command, texture, stage->cpu, pitch, false);
        static bool reported_blend, reported_varying;
        if (blend && !reported_blend) {
            bare_serial("Fenix86: Gen8 shaded F86GCU triangle with portable blending\n");
            reported_blend = true;
        }
        if (varying_depth && !reported_varying) {
            bare_serial("Fenix86: Gen8 shaded F86GCU triangle with portable varying depth\n");
            reported_varying = true;
        }
        return true;
    }
    for (uint32_t y = 0; y < height; ++y)
        memcpy(target + y * command->color_pitch, stage->cpu + y * pitch, row_bytes);
    if (gpu_depth && state.depth_write) {
        gpu3d_flush_cpu(depth_buffer->cpu, depth_bytes);
        copy_depth(depth_buffer->cpu, state.depth_pitch, depth_pixels, command->depth_pitch,
                   width * 2, height, false);
    }
    static bool reported;
    if (!reported && !direct) {
        bare_serial("Fenix86: Gen8 completed F86GCU opaque triangle\n");
        reported = true;
    }
    return true;
}


/* The whole batch must use exactly one color target, one sampler and one
 * fragment state. Decline unsupported work before modifying the surface.
 * A rejected list can then be replayed after the HAL drains this window. */
bool bare_gen8_window_draw(void *opaque, const WgpuTextureTriangleCommand *list, unsigned count)
{
    if (!enabled || !opaque || window.lfb != opaque || !list || !count ||
        count > WGPU_TEXTURE_BATCH_LARGE_MAX)
        return false;
    const WgpuColorWindow *w = &window.bounds;
    const WgpuTriangleTexture *first = &list[0].texture;
    const bool textured = first->pixel_bytes != 0;
    /* One shader per list. The worker must preserve the reciprocal W
     * used for perspective interpolation by the synchronous path. */
    const bool projective = (first->flags & WGPU_TEXTURE_FOG) || first->vertices[0].q != first->vertices[1].q ||
                            first->vertices[0].q != first->vertices[2].q;
    for (unsigned i = 0; i < count; ++i) {
        const WgpuTriangleCommand *c = &list[i].triangle;
        const WgpuTriangleTexture *t = &list[i].texture;
        if (c->color_offset != w->color_offset || c->color_pitch != w->color_pitch ||
            c->width != w->width || c->height != w->height || c->flags != list[0].triangle.flags ||
            c->depth_offset != list[0].triangle.depth_offset || c->depth_pitch != list[0].triangle.depth_pitch ||
            !window_candidate(c, textured ? t : NULL) ||
            t->pixel_bytes != first->pixel_bytes || t->flags != first->flags)
            return false;
        if (textured && (t->offset != first->offset || t->pitch != first->pitch ||
            t->width != first->width || t->height != first->height ||
            ((t->flags & WGPU_TEXTURE_FOG) || t->vertices[0].q != t->vertices[1].q || t->vertices[0].q != t->vertices[2].q) != projective ||
            texture_overlaps_destination(c, t)))
            return false;
    }
    return draw_group(opaque, &list[0].triangle, textured ? first : NULL, list, count, &window);
}

bool bare_gen8_window_flat(void *opaque, const WgpuTriangleCommand *cmd)
{
    if (!cmd)
        return false;
    WgpuTextureTriangleCommand packet = {.triangle = *cmd};
    return bare_gen8_window_draw(opaque, &packet, 1);
}

bool bare_gen8_triangle(uint8_t *lfb, const WgpuTriangleCommand *command,
                        const WgpuTriangleTexture *texture)
{
    return draw_group(lfb, command, texture, NULL, 1, NULL);
}

/* The WGPU front end snapshots and validates the whole list before entry.
 * Try ordered RGB565 composition first. Otherwise shade triangles in
 * disjoint private rectangles with a single texture upload and GPU fence.
 * Publish in submission order, so overlapping
 * guest destinations still see every prior depth and blend operation.
 * A cached sampler surface is reused only after a byte-for-byte check. */
int bare_gen8_texture_prefix(uint8_t *lfb, const WgpuTextureTriangleCommand *commands, unsigned count)
{
    if (!enabled || !lfb || !commands || count < 2 || count > WGPU_TEXTURE_BATCH_LARGE_MAX)
        return 0;
    const WgpuTriangleTexture *first = &commands[0].texture;
    if (!first->pixel_bytes) {
        /* Only the separately negotiated untextured packet type reaches
         * this path. All triangles must share the same render state. */
        const WgpuTriangleCommand *base = &commands[0].triangle;
        unsigned n = 0;
        for (; n < count; ++n) {
            const WgpuTriangleCommand *c = &commands[n].triangle;
            if (commands[n].texture.pixel_bytes || c->flags != base->flags ||
                c->color_offset != base->color_offset || c->color_pitch != base->color_pitch ||
                c->width != base->width || c->height != base->height ||
                c->depth_offset != base->depth_offset || c->depth_pitch != base->depth_pitch ||
                !source_over_candidate(c, NULL))
                break;
        }
        return n >= 2 && draw_group(lfb, base, NULL, commands, n, NULL) ? (int)n : 0;
    }
    if (!first->width || first->width > STAGE_LIMIT || !first->height || first->height > STAGE_LIMIT)
        return 0;
    const bool projective = first->vertices[0].q != first->vertices[1].q ||
                            first->vertices[0].q != first->vertices[2].q;
    G3dVertex vertices[3 * WGPU_TEXTURE_BATCH_LARGE_MAX];
    unsigned x[WGPU_TEXTURE_BATCH_LARGE_MAX], y[WGPU_TEXTURE_BATCH_LARGE_MAX];
    const WgpuTriangleCommand *base = &commands[0].triangle;
    unsigned direct = 0;
    unsigned next = 0, row = 0, width = 0, height = 0, n = 0;
    for (; n < count; ++n) {
        const WgpuTriangleTexture *t = &commands[n].texture;
        const WgpuTriangleCommand *c = &commands[n].triangle;
        const bool varying = (c->flags & WGPU_TRIANGLE_DEPTH_TEST) &&
            (c->vertices[0].z != c->vertices[1].z || c->vertices[0].z != c->vertices[2].z);
        const bool proj = t->vertices[0].q != t->vertices[1].q || t->vertices[0].q != t->vertices[2].q;
        if (t->offset != first->offset || t->pitch != first->pitch || t->width != first->width ||
            t->height != first->height || t->flags != first->flags || t->pixel_bytes != first->pixel_bytes ||
            proj != projective || texture_overlaps_destination(c, t) ||
            (!varying && !(c->flags & (BLEND_FLAGS | WGPU_TRIANGLE_ALPHA_TEST)) &&
             !(t->flags & WGPU_TEXTURE_BLEND_ALPHA)))
            break;
        const unsigned step = WGPU_TRIANGLE_SUBPIXEL;
        unsigned l = c->vertices[0].x, top = c->vertices[0].y, r = l, b = top;
        for (unsigned i = 1; i < 3; ++i) {
            const WgpuTriangleVertex *v = &c->vertices[i];
            if (v->x < l) l = v->x;
            if (v->x > r) r = v->x;
            if (v->y < top) top = v->y;
            if (v->y > b) b = v->y;
        }
        l /= step;
        top /= step;
        unsigned w = (r + step - 1) / step - l, h = (b + step - 1) / step - top;
        if (!w || w > STAGE_LIMIT || !h || h > STAGE_LIMIT)
            break;
        if (direct == n && c->flags == base->flags && c->color_offset == base->color_offset &&
            c->color_pitch == base->color_pitch && c->width == base->width && c->height == base->height &&
            c->depth_offset == base->depth_offset && c->depth_pitch == base->depth_pitch &&
            source_over_candidate(c, t))
            ++direct;
        if (next + w > STAGE_LIMIT) {
            row = height;
            next = 0;
        }
        if (row + h > STAGE_LIMIT)
            break;
        x[n] = next;
        y[n] = row;
        next += w;
        if (width < next) width = next;
        if (height < row + h) height = row + h;
        make_vertices(c, t, l, top, x[n], y[n], false, true, projective, vertices + 3 * n);
    }
    if (direct >= 2 && draw_group(lfb, base, first, commands, direct, NULL))
        return (int)direct;
    if (!enabled || n < 2 || !open_gen8() || !qualify_color(true) ||
        ((first->flags & (WGPU_TEXTURE_MIXED_AXES | WGPU_TEXTURE_MIRROR_AXES)) &&
         !qualify_texture_address(first->flags)) ||
        (projective && !qualify_projective_texture()))
        return 0;
    const unsigned pitch = stage_pitch(width * 4), bytes = pitch * height;
    Gen8Scratch *stage = scratch(color_stage, bytes);
    if (!stage)
        return 0;
    G3dTarget state = {.color = stage->gpu, .pitch = pitch, .width = width, .height = height,
                       .color_bgra8888 = true, .projective_texture = projective};
    if (!stage_texture(lfb, first, &state))
        return 0;
    memset(stage->cpu, 0, bytes);
    gpu3d_flush_cpu(stage->cpu, bytes);
    if (!draw_sync(&state, vertices, n * 3)) {
        enabled = false;
        bare_serial("Fenix86: Gen8 batch failed before publication\n");
        return 0;
    }
    gpu3d_flush_cpu(stage->cpu, bytes);
    for (unsigned i = 0; i < n; ++i)
        bare_render_commit_shaded(lfb, &commands[i].triangle, &commands[i].texture,
                                  stage->cpu + y[i] * pitch + x[i] * 4, pitch, false);
    return (int)n;
}
