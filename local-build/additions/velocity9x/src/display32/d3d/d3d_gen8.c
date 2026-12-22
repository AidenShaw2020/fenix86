/*
 * Intel Gen8 Direct3D through the wyseDOS render channel, Phase G3a of
 * docs\plans\wyse-wgpu-gen8.md.
 *
 * The engine draws Direct3D's neutral draw (r3d.h) with the Haswell
 * engine's pixel kernels - v9x_intel_hsw_ps_kernel_build's texture-stage
 * kernels, translated to Gen8's encoding by v9x_intel_gen8_eu_translate -
 * and the Gen8 state of v9x_intel_gen8_draw. The mapping from the neutral
 * draw to a kernel description, blend and alpha test is d3d_hsw.c's, rule
 * for rule, so the two engines agree on what a draw means.
 *
 * Memory. Targets and textures are DirectDraw surfaces in the std-vga's
 * framebuffer, which the GPU sees at LFB_GFX (copied to the status page by
 * eng_wgpu.c). Everything else is in the channel's aperture, shared by
 * every process that maps the HAL:
 *   4000   the kernel cache's keys, 32 bytes a slot;
 *   10000  the kernels, 1 KB a slot, 512 slots;
 *   100000 thirty-two 256-KiB draw slots, state from +4000, vertices +8000;
 *          eight chained draws per submission, fence before arena wrap.
 * HAL callbacks run under the Win16 lock. Slot reuse and kernel replacement
 * drain the queued chain and wait for its fence. CPU-facing idle also drains
 * and invalidates GPU-written framebuffer ranges before exposing them.
 *
 * Not yet: two texture units, filtered colour keys.
 */
#include "d3d_internal.h"
#include "d3d_hsw_map.h"
#include "d3d_state.h"
#include "velocity9x/intel_gen8_3d.h"
#include "velocity9x/intel_gen8_eu.h"
#include "velocity9x/gen8_batch_template.h"
#include "velocity9x/wyse_wgpu.h"
#include "velocity9x/wgpu_clean.h"
#include "../r3d/r3d_indexed_fast.h"
#include "../r3d/r3d_cull.h"

#define V9X_D3D_GEN8_KEYS          0x00004000ul
#define V9X_D3D_GEN8_KEY_BYTES     32ul
#define V9X_D3D_GEN8_KERNELS       0x00010000ul
#define V9X_D3D_GEN8_KERNEL_BYTES  0x400ul
#define V9X_D3D_GEN8_KERNEL_SLOTS  512ul
#define V9X_D3D_GEN8_KERNEL_AREA   0x00080000ul
static DWORD v9x_d3d_gen8_slot = 0x00100000ul;
#define V9X_D3D_GEN8_SLOT          v9x_d3d_gen8_slot
#define V9X_D3D_GEN8_SLOT_BYTES    0x00040000ul
#define V9X_D3D_GEN8_DEPTH_SCRATCH V9X_WGPU_DRAW_END
#define V9X_D3D_GEN8_LOCKS         16ul
#define V9X_D3D_GEN8_BATCH_BYTES   0x4000ul

/* Offsets in the slot's state, from the slot (the state base). */
#define V9X_D3D_GEN8_BINDING       0x4000ul
#define V9X_D3D_GEN8_RT_SURFACE    0x4040ul
#define V9X_D3D_GEN8_TEX_SURFACE   0x4080ul
#define V9X_D3D_GEN8_BLEND         0x4100ul
#define V9X_D3D_GEN8_CC            0x4140ul
#define V9X_D3D_GEN8_CC_VIEWPORT   0x4180ul
#define V9X_D3D_GEN8_SF_CLIP       0x41c0ul
#define V9X_D3D_GEN8_SAMPLER       0x4200ul
#define V9X_D3D_GEN8_BORDER        0x4240ul
#define V9X_D3D_GEN8_VERTICES      0x8000ul

/* A Y tile: 128 bytes by 32 rows in 4 KB. Gen8 depth buffers are always
 * Y-tiled (3DSTATE_DEPTH_BUFFER has no tiling field), so a Z buffer is
 * placed in whole tiles, as Haswell's. */
#define V9X_D3D_GEN8_TILE_PITCH 128ul
#define V9X_D3D_GEN8_TILE_ROWS  32ul
#define V9X_D3D_GEN8_TILE_BYTES 4096ul

/* Triangles a slot holds. */
#define V9X_D3D_GEN8_MAX_TRIANGLES \
    ((V9X_D3D_GEN8_SLOT_BYTES - V9X_D3D_GEN8_VERTICES) / \
     (3ul * V9X_GEN8_TL_VERTEX_BYTES))

/* The key's marker in its last dword, so a zeroed slot never matches. */
/* Revision L invalidates aperture kernels from coverage-masked UV PLN.
 * The aperture survives Windows-to-DOS transitions and DLL replacement. */
#define V9X_D3D_GEN8_KEY_VALID 0x4c384e47ul   /* 'GN8L' */

/* Binding table entries the kernels name: target, texture 0, texture 1. */
#define V9X_D3D_GEN8_BINDING_ENTRIES 3u

#define V9X_D3D_GEN8_REFUSE_NONE     0ul
#define V9X_D3D_GEN8_REFUSE_TARGET   1ul
#define V9X_D3D_GEN8_REFUSE_DEPTH    2ul
#define V9X_D3D_GEN8_REFUSE_TEXTURE  3ul
#define V9X_D3D_GEN8_REFUSE_TEXOP    4ul
#define V9X_D3D_GEN8_REFUSE_BLEND    5ul
#define V9X_D3D_GEN8_REFUSE_ADDRESS  6ul
#define V9X_D3D_GEN8_REFUSE_KEY      7ul
#define V9X_D3D_GEN8_REFUSE_ALPHA    8ul
#define V9X_D3D_GEN8_REFUSE_UNITS    9ul

typedef struct v9x_d3d_gen8_state {
    struct v9x_hsw_ps_desc desc;
    v9x_u16 target_format;
    struct v9x_gen8_blend blend;
    v9x_u8 alpha_ref;
    int textured;
    v9x_u16 texture_format;
    v9x_u32 texture_address;
    v9x_u32 texture_offset;
    v9x_u32 texture_bytes;
    v9x_u8 texture_levels;
    v9x_u8 mip_filter;
    v9x_u16 texture_width;
    v9x_u16 texture_height;
    v9x_u32 texture_pitch;
    v9x_u8 min_filter;
    v9x_u8 mag_filter;
    v9x_u8 coordinate_mode;
    v9x_u32 rect[4];
    int depth;
    v9x_u32 depth_offset;
    v9x_u32 depth_pitch;
    v9x_u8 depth_write;
    v9x_u8 depth_func;
    v9x_u8 color_key;
    v9x_u32 color_key_range[2];
} V9X_D3D_GEN8_STATE;

static struct {
    DWORD memory;
    DWORD nesting;
} v9x_d3d_gen8_locks[V9X_D3D_GEN8_LOCKS];

static const V9X_D3D_ENGINE_LIMITS v9x_d3d_gen8_limits = {
    16ul,           /* target_bits_per_pixel */
    0x3fffful,      /* target_pitch_max */
    4ul,            /* target_pitch_align */
    2048ul,         /* target_dimension_max */
    1ul,            /* texture_size_min */
    2048ul,         /* texture_size_max */
    4096.0f,        /* coordinate_limit */
    16ul,           /* depth_bits_per_pixel */
    64ul,           /* texture_align */
    1ul,            /* clip_in_core */
    1ul,            /* depth_pitch_own: whole Y tiles */
    0ul,            /* depth_fill_shift */
    1ul,            /* texture_units */
    0ul,            /* pixel_centre_half: not measured */
    1ul,            /* depth_tiled: Y tiles, filled by the engine */
    0x3fffful,      /* target_pitch_max_xrgb8888 */
    0ul,            /* depth32_bits */
    0ul,            /* centre_in_engine */
    1ul             /* texture_stages */
};

static volatile v9x_u32 *v9x_d3d_gen8_ap(DWORD offset)
{
    return (volatile v9x_u32 *)(v9x_hal->engine.ring_linear_base + offset);
}

static v9x_u32 v9x_d3d_gen8_gfx(DWORD offset)
{
    return v9x_hal->engine.reserve_offset + offset;
}

static int v9x_d3d_gen8_ready(void)
{
    int ready = v9x_hal != 0 &&
        (v9x_hal->fb.flags & V9X_DD_FB_VALID) != 0ul &&
        (v9x_hal->engine.flags & V9X_DD_ENGINE_VALID) != 0ul &&
        v9x_hal->engine.engine_type == V9X_DD_ENGINE_TYPE_WYSE_GEN8 &&
        (v9x_hal->engine.engine_caps & V9X_DD_ENGINE_CAP_D3D) != 0ul &&
        v9x_hal->engine.ring_linear_base != 0ul &&
        v9x_hal->engine.ring_bytes >=
            V9X_WGPU_DRAW_END &&
        v9x_hal->engine.reserve_offset != 0ul &&
        (v9x_hal->fb.bits_per_pixel == 16ul ||
         v9x_hal->fb.bits_per_pixel == 32ul) &&
        v9x_engine32() != 0 && v9x_engine32()->validate_status();
    if (v9x_hal != 0 && v9x_hal->engine.ring_linear_base != 0ul &&
        v9x_hal->engine.ring_bytes >= 0x1000ul) {
        DWORD *diag = v9x_wgpu_diag();
        DWORD i;
        diag[0] = 0x47443847ul; /* G8DG */
        diag[1] = ready ? 0ul :
            ((v9x_hal->fb.flags & V9X_DD_FB_VALID) == 0ul ? 1ul : 0ul) |
            ((v9x_hal->engine.flags & V9X_DD_ENGINE_VALID) == 0ul ? 2ul : 0ul) |
            (v9x_hal->engine.engine_type != V9X_DD_ENGINE_TYPE_WYSE_GEN8 ? 4ul : 0ul) |
            ((v9x_hal->engine.engine_caps & V9X_DD_ENGINE_CAP_D3D) == 0ul ? 8ul : 0ul) |
            (v9x_hal->engine.reserve_offset == 0ul ? 16ul : 0ul) |
            (v9x_hal->fb.bits_per_pixel != 16ul &&
             v9x_hal->fb.bits_per_pixel != 32ul ? 32ul : 0ul) | 64ul;
        diag[2] = v9x_hal->fb.width;
        diag[3] = v9x_hal->fb.height;
        diag[4] = v9x_hal->fb.bits_per_pixel;
        diag[5] = v9x_hal->fb.pitch;
        /* Failures may never reach Flip; publish those immediately. */
        if (!ready) {
            volatile v9x_u32 *out = v9x_d3d_gen8_ap(V9X_WGPU_AP_GEN8_DIAG);
            for (i = 0ul; i < 28ul; ++i) {
                out[i] = diag[i];
            }
        }
    }
    return ready;
}

static int v9x_d3d_gen8_format_of(const V9X_DD_SURFACE_LCL *surface,
                                  v9x_u16 *format, int *has_alpha,
                                  v9x_u32 *bytes)
{
    const V9X_DDPIXELFORMAT *pf;

    if (surface == 0 || surface->lpGbl == 0) {
        return 0;
    }
    if ((surface->dwFlags & V9X_DDRAWISURF_HASPIXELFORMAT) != 0ul) {
        pf = &surface->lpGbl->ddpfSurface;
    } else {
        pf = &v9x_hal->info.vmiData.ddpfDisplay;
    }
    if ((pf->dwFlags & V9X_DDPF_RGB) == 0ul) {
        return 0;
    }
    return v9x_d3d_hsw_texel_format(
        pf->dwRGBBitCount, (pf->dwFlags & V9X_DDPF_ALPHAPIXELS) != 0ul,
        pf->dwRBitMask, pf->dwGBitMask, pf->dwBBitMask,
        pf->dwRGBAlphaBitMask, format, has_alpha, bytes);
}

static int v9x_d3d_gen8_texture_format(const V9X_DD_SURFACE_LCL *surface,
                                       DWORD *format_out)
{
    v9x_u16 format;
    int has_alpha;
    v9x_u32 bytes;

    if (format_out == 0 ||
        !v9x_d3d_gen8_format_of(surface, &format, &has_alpha, &bytes)) {
        return 0;
    }
    *format_out = (DWORD)format;
    return 1;
}

/* d3d_hsw.c's tables: Direct3D blend factors and comparisons. */
static v9x_u8 v9x_d3d_gen8_factor(v9x_u32 factor)
{
    switch (factor) {
    case V9X_R3D_BLEND_ZERO:
        return V9X_GEN8_BLEND_ZERO;
    case V9X_R3D_BLEND_ONE:
        return V9X_GEN8_BLEND_ONE;
    case V9X_R3D_BLEND_SRCCOLOR:
        return V9X_GEN8_BLEND_SRC_COLOR;
    case V9X_R3D_BLEND_INVSRCCOLOR:
        return V9X_GEN8_BLEND_INV_SRC_COLOR;
    case V9X_R3D_BLEND_SRCALPHA:
        return V9X_GEN8_BLEND_SRC_ALPHA;
    case V9X_R3D_BLEND_INVSRCALPHA:
        return V9X_GEN8_BLEND_INV_SRC_ALPHA;
    case V9X_R3D_BLEND_DESTCOLOR:
        return V9X_GEN8_BLEND_DST_COLOR;
    case V9X_R3D_BLEND_INVDESTCOLOR:
        return V9X_GEN8_BLEND_INV_DST_COLOR;
    case V9X_R3D_BLEND_SRCALPHASAT:
        return V9X_GEN8_BLEND_SRC_ALPHA_SAT;
    default:
        return 0u;
    }
}

static v9x_u8 v9x_d3d_gen8_compare(v9x_u32 function)
{
    if (function == V9X_R3D_CMP_ALWAYS) {
        return V9X_GEN8_CMP_ALWAYS;
    }
    return (v9x_u8)(function & 7ul);
}

static v9x_u8 v9x_d3d_gen8_filter(v9x_u32 filter)
{
    return filter == V9X_R3D_FILTER_LINEAR ||
                   filter == V9X_R3D_FILTER_MIPLINEAR ||
                   filter == V9X_R3D_FILTER_LINEARMIPLINEAR
               ? V9X_GEN8_FILTER_LINEAR : V9X_GEN8_FILTER_NEAREST;
}

/* A colour byte as the float bit pattern of byte / 255. */
static v9x_u32 v9x_d3d_gen8_float(v9x_u32 byte)
{
    union {
        float f;
        v9x_u32 u;
    } value;

    value.f = (float)byte / 255.0f;
    return value.u;
}

/* d3d_hsw.c's: the part of a Direct3D filter between levels. */
static v9x_u8 v9x_d3d_gen8_mip_filter(v9x_u32 filter)
{
    if (filter == V9X_R3D_FILTER_MIPNEAREST ||
        filter == V9X_R3D_FILTER_MIPLINEAR) {
        return V9X_GEN8_MIP_NEAREST;
    }
    if (filter == V9X_R3D_FILTER_LINEARMIPNEAREST ||
        filter == V9X_R3D_FILTER_LINEARMIPLINEAR) {
        return V9X_GEN8_MIP_LINEAR;
    }
    return V9X_GEN8_MIP_NONE;
}

/*
 * How many levels of a texture's chain the sampler may read, as d3d_hsw.c
 * walks it: down the attachments while each level halves, and then only as
 * far as every level sits at its place in the Gen8 tree at the tree's
 * pitch - which is where v9x_d3d_gen8_create_surface put the chains it
 * placed. Anything else samples level 0 alone. *bytes gets what the
 * sampler may read: the tree's extent, or level 0's.
 */
static v9x_u8 v9x_d3d_gen8_mip_levels(const V9X_DD_SURFACE_LCL *top,
                                      v9x_u32 texel_bytes, v9x_u32 *bytes)
{
    const V9X_DD_SURFACE_LCL *chain[V9X_HSW_MIP_LEVELS_MAX];
    const V9X_DD_SURFACE_LCL *level = top;
    struct v9x_hsw_miptree tree;
    DWORD width = (DWORD)top->lpGbl->wWidth;
    DWORD height = (DWORD)top->lpGbl->wHeight;
    DWORD count = 1ul;
    DWORD verified;

    *bytes = (v9x_u32)top->lpGbl->lPitch * height;
    if ((top->ddsCaps & V9X_DDSCAPS_MIPMAP) == 0ul || texel_bytes == 0ul) {
        return 1u;
    }
    chain[0] = top;
    while (count < V9X_HSW_MIP_LEVELS_MAX) {
        const V9X_DD_ATTACH_NODE *node =
            (const V9X_DD_ATTACH_NODE *)level->lpAttachList;
        const V9X_DD_SURFACE_LCL *next = 0;
        DWORD next_width = width >> count;
        DWORD next_height = height >> count;

        while (node != 0) {
            if (node->object != 0 && node->object != level &&
                (node->object->ddsCaps & V9X_DDSCAPS_MIPMAP) != 0ul) {
                next = node->object;
                break;
            }
            node = node->next;
        }
        if (next == 0) {
            break;
        }
        if (next_width == 0ul) {
            next_width = 1ul;
        }
        if (next_height == 0ul) {
            next_height = 1ul;
        }
        if (next->lpGbl == 0 ||
            (DWORD)next->lpGbl->wWidth != next_width ||
            (DWORD)next->lpGbl->wHeight != next_height) {
            break;
        }
        chain[count++] = next;
        level = next;
    }
    if (count == 1ul ||
        v9x_intel_gen8_miptree((v9x_u16)width, (v9x_u16)height,
                               (v9x_u8)count, (v9x_u8)texel_bytes,
                               &tree) != V9X_STATUS_OK) {
        return 1u;
    }
    verified = 1ul;
    if ((DWORD)top->lpGbl->lPitch == tree.pitch) {
        while (verified < count &&
               (DWORD)chain[verified]->lpGbl->lPitch == tree.pitch &&
               chain[verified]->lpGbl->fpVidMem ==
                   top->lpGbl->fpVidMem + tree.level_offset[verified]) {
            ++verified;
        }
    }
    if (verified > 1ul) {
        *bytes = tree.pitch * tree.rows;
    }
    return (v9x_u8)verified;
}

static DWORD v9x_d3d_gen8_map(const V9X_R3D_DRAW *draw,
                              V9X_D3D_GEN8_STATE *state)
{
    V9X_DD_SURFACE_LCL *surface;
    DWORD offset;
    v9x_u32 op;
    v9x_u8 target_disable = 0u;
    int has_alpha = 0;
    v9x_u32 texel_bytes = 0ul;

    if (v9x_d3d_hsw_explicit_refusal(draw) != 0ul ||
        draw->texcoords1 != 0 || draw->texture1.object != 0) {
        return V9X_D3D_GEN8_REFUSE_UNITS;
    }
    state->desc.stage0 = V9X_HSW_PS_DIFFUSE;
    state->desc.stage1 = V9X_HSW_PS_STAGE1_NONE;
    state->desc.fog = 0u;
    state->desc.fog_rgb[0] = 0ul;
    state->desc.fog_rgb[1] = 0ul;
    state->desc.fog_rgb[2] = 0ul;
    state->desc.specular = 0u;
    state->textured = 0;
    state->depth = 0;
    state->color_key = 0u;
    state->color_key_range[0] = 0ul;
    state->color_key_range[1] = 0ul;

    if (!v9x_d3d_hsw_target(draw->target.format, &state->target_format,
                            &target_disable) ||
        draw->target.pitch == 0ul || draw->target.width == 0ul ||
        draw->target.height == 0ul ||
        draw->target.width > v9x_d3d_gen8_limits.target_dimension_max ||
        draw->target.height > v9x_d3d_gen8_limits.target_dimension_max ||
        draw->target.offset + draw->target.pitch * draw->target.height >
            v9x_hal->fb.vram_bytes) {
        return V9X_D3D_GEN8_REFUSE_TARGET;
    }

    /* A Z buffer v9x_d3d_gen8_create_surface placed: whole Y tiles, 4 KB
     * aligned, at least the target's extent (DEPTH_BUFFER takes the
     * target's). Anything else is refused rather than drawn untested. */
    if (v9x_d3d_state_depth_active(draw->depth_enable,
                                   draw->depth.object != 0,
                                   draw->depth.pitch) != 0ul) {
        surface = (V9X_DD_SURFACE_LCL *)draw->depth.object;
        offset = surface->lpGbl != 0 ? v9x_surface_offset(surface)
                                     : 0xfffffffful;
        if (offset == 0xfffffffful ||
            (offset & (V9X_D3D_GEN8_TILE_BYTES - 1ul)) != 0ul ||
            surface->lpGbl->lPitch <= 0l ||
            ((DWORD)surface->lpGbl->lPitch &
             (V9X_D3D_GEN8_TILE_PITCH - 1ul)) != 0ul ||
            (DWORD)surface->lpGbl->wWidth < draw->target.width ||
            (DWORD)surface->lpGbl->wHeight < draw->target.height ||
            draw->depth.format != V9X_R3D_DEPTH_Z16 ||
            draw->depth_func < V9X_R3D_CMP_NEVER ||
            draw->depth_func > V9X_R3D_CMP_ALWAYS) {
            return V9X_D3D_GEN8_REFUSE_DEPTH;
        }
        state->depth = 1;
        state->depth_offset = offset;
        state->depth_pitch = (v9x_u32)surface->lpGbl->lPitch;
        state->depth_write = draw->depth_write != 0ul ? 1u : 0u;
        state->depth_func = v9x_d3d_gen8_compare(draw->depth_func);
    }

    if (draw->texture.object != 0) {
        surface = (V9X_DD_SURFACE_LCL *)draw->texture.object;
        if (surface->lpGbl == 0 ||
            (surface->ddsCaps & V9X_DDSCAPS_TEXTURE) == 0ul ||
            (surface->ddsCaps & V9X_DDSCAPS_SYSTEMMEMORY) != 0ul ||
            surface->lpGbl->lPitch <= 0l ||
            surface->lpGbl->wWidth == 0u || surface->lpGbl->wHeight == 0u ||
            !v9x_d3d_gen8_format_of(surface, &state->texture_format,
                                    &has_alpha, &texel_bytes)) {
            return V9X_D3D_GEN8_REFUSE_TEXTURE;
        }
        offset = v9x_surface_offset(surface);
        if (offset == 0xfffffffful || (offset & 63ul) != 0ul) {
            return V9X_D3D_GEN8_REFUSE_TEXTURE;
        }
        if (draw->texture.wrap_u != 0ul || draw->texture.wrap_v != 0ul) {
            return V9X_D3D_GEN8_REFUSE_ADDRESS;
        }
        switch (draw->texture.address) {
        case V9X_R3D_ADDRESS_WRAP:
            state->coordinate_mode = V9X_GEN8_TC_WRAP;
            break;
        case V9X_R3D_ADDRESS_MIRROR:
            state->coordinate_mode = V9X_GEN8_TC_MIRROR;
            break;
        case V9X_R3D_ADDRESS_CLAMP:
            state->coordinate_mode = V9X_GEN8_TC_CLAMP;
            break;
        default:
            return V9X_D3D_GEN8_REFUSE_ADDRESS;
        }
        state->texture_offset = offset;
        state->texture_address =
            *v9x_d3d_gen8_ap(V9X_WGPU_AP_LFB_GFX) + offset;
        state->texture_width = surface->lpGbl->wWidth;
        state->texture_height = surface->lpGbl->wHeight;
        state->texture_pitch = (v9x_u32)surface->lpGbl->lPitch;
        state->min_filter = v9x_d3d_gen8_filter(draw->texture.min_filter);
        state->mag_filter = v9x_d3d_gen8_filter(draw->texture.mag_filter);
        state->texture_levels = v9x_d3d_gen8_mip_levels(
            surface, texel_bytes, &state->texture_bytes);
        state->mip_filter = V9X_GEN8_MIP_NONE;
        if (state->texture_levels > 1u) {
            state->mip_filter = v9x_d3d_gen8_mip_filter(
                draw->texture.min_filter);
        }

        if (draw->color_key_enable != 0ul) {
            V9X_D3D_COLOR_KEY *key = v9x_d3d_color_key_find(surface);
            DWORD low;
            DWORD high;
            v9x_u32 high_range[2];

            /* DirectDraw may keep the key in the LCL without calling the
             * HAL's SetColorKey (the same path d3d_virge.c observes). */
            if ((surface->dwFlags & V9X_DDRAWISURF_HASCKEYSRCBLT) != 0ul) {
                low = surface->ddckCKSrcBltLow;
                high = surface->ddckCKSrcBltHigh;
            } else if (key != 0) {
                low = key->low;
                high = key->high;
            } else {
                low = high = 0ul;
            }
            if ((surface->dwFlags & V9X_DDRAWISURF_HASCKEYSRCBLT) != 0ul ||
                key != 0) {
                /* Exact RGB keys and point sampling first. Packed integer
                 * ranges are not equivalent to hardware component ranges. */
                if (draw->texture.min_filter != V9X_R3D_FILTER_NEAREST ||
                    draw->texture.mag_filter != V9X_R3D_FILTER_NEAREST ||
                    v9x_intel_gen8_color_key(state->color_key_range,
                        state->texture_format, low) != V9X_STATUS_OK ||
                    v9x_intel_gen8_color_key(high_range,
                        state->texture_format, high) != V9X_STATUS_OK ||
                    state->color_key_range[0] != high_range[0]) {
                    return V9X_D3D_GEN8_REFUSE_KEY;
                }
                state->color_key = 1u;
            }
        }

        /* d3d_hsw.c's stage rule. */
        op = draw->texture.op;
        if (op == V9X_R3D_TEXOP_DECAL || op == V9X_R3D_TEXOP_COPY) {
            state->desc.stage0 = V9X_HSW_PS_TEXTURE;
        } else if (op == V9X_R3D_TEXOP_MODULATE) {
            state->desc.stage0 = has_alpha ? V9X_HSW_PS_MODULATE_TEXALPHA
                                           : V9X_HSW_PS_MODULATE;
        } else if (op == V9X_R3D_TEXOP_MODULATEALPHA) {
            state->desc.stage0 = V9X_HSW_PS_MODULATE;
        } else if (op == V9X_R3D_TEXOP_DECALALPHA) {
            /* Ct At + C (1 - At), the fragment's alpha: the generator's
             * general stage-0 op (intel_hsw_eu.h), which d3d_hsw.c does
             * not route this op to. */
            state->desc.stage0 = V9X_HSW_PS_STAGE0_OPS(
                V9X_HSW_PS_OP_DECALALPHA, V9X_HSW_PS_AOP_INPUT);
        } else if (op == V9X_R3D_TEXOP_ADD && !has_alpha) {
            state->desc.stage0 = V9X_HSW_PS_ADD;
        } else {
            return V9X_D3D_GEN8_REFUSE_TEXOP;
        }
        state->textured = 1;
    }

    state->desc.specular = draw->specular_enable != 0ul ? 1u : 0u;
    if (draw->fog_enable != 0ul) {
        state->desc.fog = 1u;
        state->desc.fog_rgb[0] =
            v9x_d3d_gen8_float((draw->fog_color >> 16) & 0xfful);
        state->desc.fog_rgb[1] =
            v9x_d3d_gen8_float((draw->fog_color >> 8) & 0xfful);
        state->desc.fog_rgb[2] = v9x_d3d_gen8_float(draw->fog_color & 0xfful);
    }

    state->blend.enable = 0u;
    state->blend.src = 0u;
    state->blend.dst = 0u;
    state->blend.alpha_test = 0u;
    state->blend.alpha_func = 0u;
    state->blend.write_disable = target_disable;
    if (draw->explicit_state != 0ul) {
        state->blend.write_disable |=
            v9x_d3d_hsw_write_disable(draw->write_mask);
    }
    if (!v9x_d3d_hsw_scissor(draw, state->rect)) {
        state->rect[0] = 1ul;    /* empty: v9x_d3d_gen8_draw skips it */
        state->rect[2] = 0ul;
    }
    if (draw->blend_enable != 0ul) {
        state->blend.src = v9x_d3d_gen8_factor(draw->src_blend);
        state->blend.dst = v9x_d3d_gen8_factor(draw->dst_blend);
        if (state->blend.src == 0u || state->blend.dst == 0u) {
            return V9X_D3D_GEN8_REFUSE_BLEND;
        }
        state->blend.enable = 1u;
    }
    state->alpha_ref = 0u;
    if (draw->alpha_test_enable != 0ul) {
        if (draw->alpha_func < V9X_R3D_CMP_NEVER ||
            draw->alpha_func > V9X_R3D_CMP_ALWAYS) {
            return V9X_D3D_GEN8_REFUSE_ALPHA;
        }
        state->blend.alpha_test = 1u;
        state->blend.alpha_func = v9x_d3d_gen8_compare(draw->alpha_func);
        state->alpha_ref = (v9x_u8)(draw->alpha_ref & 0xfful);
    }
    return V9X_D3D_GEN8_REFUSE_NONE;
}

static int v9x_d3d_gen8_accepts(const V9X_R3D_DRAW *draw)
{
    V9X_D3D_GEN8_STATE state;
    DWORD reason;
    DWORD *diag;

    if (!v9x_d3d_gen8_ready()) {
        return 0;
    }
    reason = v9x_d3d_gen8_map(draw, &state);
    diag = v9x_wgpu_diag();
    ++diag[6];
    diag[7] = reason;
    if (reason <= V9X_D3D_GEN8_REFUSE_UNITS) {
        ++diag[10ul + reason];
    }
    diag[20] = draw->target.offset;
    diag[21] = draw->target.pitch;
    diag[22] = draw->target.width;
    diag[23] = draw->target.height;
    diag[24] = (v9x_u32)draw->texture.object;
    diag[25] = draw->texture.format;
    diag[26] = draw->texture.min_filter | (draw->texture.mag_filter << 16);
    diag[27] = draw->color_key_enable;
    return reason == V9X_D3D_GEN8_REFUSE_NONE;
}

/*
 * The kernel for a description: from the cache when its key is there,
 * built, translated and stored otherwise. Returns the offset from the
 * kernel base, or 0xffffffff when it cannot be built (0 is a valid slot).
 */
static int v9x_d3d_gen8_wait_slot(void);
/* CPU-owned mirror of immutable kernel keys. Every channel validation
 * discards it; replacement updates it only after the existing GPU fence. */
static v9x_u32 v9x_d3d_gen8_kernel_keys[V9X_D3D_GEN8_KERNEL_SLOTS][8];
void v9x_d3d_gen8_reset_kernel_keys(void)
{
    DWORD slot, word;
    for (slot = 0ul; slot < V9X_D3D_GEN8_KERNEL_SLOTS; ++slot) {
        for (word = 0ul; word < 8ul; ++word) {
            v9x_d3d_gen8_kernel_keys[slot][word] = 0ul;
        }
    }
}
static DWORD v9x_d3d_gen8_kernel(const struct v9x_hsw_ps_desc *desc, int keyed)
{
    v9x_u32 key[8];
    v9x_u32 code[256];
    v9x_u32 used;
    v9x_u32 hash;
    v9x_u32 slot;
    v9x_u32 index;
    volatile v9x_u32 *stored;
    volatile v9x_u32 *kernel;
    int match;

    key[0] = desc->stage0;
    key[1] = desc->stage1;
    key[2] = desc->fog;
    key[3] = desc->fog_rgb[0];
    key[4] = desc->fog_rgb[1];
    key[5] = desc->fog_rgb[2];
    key[6] = desc->specular | (keyed ? 0x100ul : 0ul);
    key[7] = V9X_D3D_GEN8_KEY_VALID;
    hash = 2166136261ul;
    for (index = 0ul; index < 7ul; ++index) {
        hash = (hash ^ key[index]) * 16777619ul;
    }
    slot = hash % V9X_D3D_GEN8_KERNEL_SLOTS;
    match = 1;
    for (index = 0ul; index < 8ul; ++index) {
        if (v9x_d3d_gen8_kernel_keys[slot][index] != key[index]) {
            match = 0;
        }
    }
    if (match) {
        return slot * V9X_D3D_GEN8_KERNEL_BYTES;
    }
    stored = v9x_d3d_gen8_ap(V9X_D3D_GEN8_KEYS + slot * V9X_D3D_GEN8_KEY_BYTES);
    match = 1;
    for (index = 0ul; index < 8ul; ++index) {
        if (stored[index] != key[index]) {
            match = 0;
        }
    }
    if (match) {
        for (index = 0ul; index < 8ul; ++index) {
            v9x_d3d_gen8_kernel_keys[slot][index] = key[index];
        }
        return slot * V9X_D3D_GEN8_KERNEL_BYTES;
    }
    if (v9x_intel_gen8_ps_kernel_build(code, 256ul, desc, keyed, &used) !=
            V9X_STATUS_OK ||
        used * 4ul > V9X_D3D_GEN8_KERNEL_BYTES) {
        return 0xfffffffful;
    }
    /* A hash collision must not overwrite a kernel referenced by queued
     * or running draws. A cache miss is rare; retain the strict fence. */
    if (!v9x_d3d_gen8_wait_slot()) return 0xfffffffful;
    kernel = v9x_d3d_gen8_ap(V9X_D3D_GEN8_KERNELS +
                             slot * V9X_D3D_GEN8_KERNEL_BYTES);
    for (index = 0ul; index < used; ++index) {
        kernel[index] = code[index];
    }
    stored[7] = 0ul;
    for (index = 0ul; index < 8ul; ++index) {
        stored[index] = key[index];
        v9x_d3d_gen8_kernel_keys[slot][index] = key[index];
    }
    return slot * V9X_D3D_GEN8_KERNEL_BYTES;
}

/* The draw's state blocks into the slot; the target is a framebuffer
 * offset, extent and pitch. */
static int v9x_d3d_gen8_write_state(DWORD target_offset, DWORD target_width,
                                    DWORD target_height, DWORD target_pitch,
                                    const V9X_D3D_GEN8_STATE *state)
{
    v9x_u32 block[16];
    v9x_u32 viewport[2];
    volatile v9x_u32 *at;
    v9x_u32 index;
    v9x_u32 lfb;

    lfb = *v9x_d3d_gen8_ap(V9X_WGPU_AP_LFB_GFX);
    if (v9x_intel_gen8_surface_2d(block, state->target_format,
                                  (v9x_u16)target_width,
                                  (v9x_u16)target_height, target_pitch,
                                  lfb + target_offset, 1u, 1u) !=
        V9X_STATUS_OK) {
        return 0;
    }
    at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_RT_SURFACE);
    for (index = 0ul; index < 16ul; ++index) {
        at[index] = block[index];
    }
    at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_TEX_SURFACE);
    if (state->textured) {
        if (v9x_intel_gen8_surface_2d(block, state->texture_format,
                                      state->texture_width,
                                      state->texture_height,
                                      state->texture_pitch,
                                      state->texture_address,
                                      state->texture_levels, 0u) !=
            V9X_STATUS_OK) {
            return 0;
        }
        for (index = 0ul; index < 16ul; ++index) {
            at[index] = block[index];
        }
        if (v9x_intel_gen8_sampler(block, state->min_filter,
                                   state->mag_filter, state->mip_filter,
                                   state->coordinate_mode,
                                   state->texture_levels,
                                   V9X_D3D_GEN8_BORDER) !=
            V9X_STATUS_OK) {
            return 0;
        }
        at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_SAMPLER);
        if (state->color_key) {
            block[1] |= 1ul << 7;  /* entry 0, KILL_ON_ANY_MATCH */
        }
        for (index = 0ul; index < 4ul; ++index) {
            at[index] = block[index];
        }
        at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_BORDER);
        for (index = 0ul; index < 16ul; ++index) {
            at[index] = 0ul;
        }
    }
    /* The binding table: target, texture 0, and texture 0 again where the
     * kernels' texture 1 would be (never sampled by a one-unit kernel). */
    at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_BINDING);
    at[0] = V9X_D3D_GEN8_RT_SURFACE;
    at[1] = V9X_D3D_GEN8_TEX_SURFACE;
    at[2] = V9X_D3D_GEN8_TEX_SURFACE;
    if (v9x_intel_gen8_blend(block, &state->blend) != V9X_STATUS_OK) {
        return 0;
    }
    at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_BLEND);
    for (index = 0ul; index < 3ul; ++index) {
        at[index] = block[index];
    }
    v9x_intel_gen8_cc(block, state->alpha_ref);
    at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_CC);
    for (index = 0ul; index < 6ul; ++index) {
        at[index] = block[index];
    }
    v9x_intel_gen8_viewports(viewport, block);
    at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_CC_VIEWPORT);
    at[0] = viewport[0];
    at[1] = viewport[1];
    at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_SF_CLIP);
    for (index = 0ul; index < 16ul; ++index) {
        at[index] = block[index];
    }
    return 1;
}

/*
 * Float to long through fistp, as d3d_hsw.c converts: the HAL links no
 * runtime, and a cast would call Watcom's __CHP helper. It rounds to
 * nearest, which the margins below absorb.
 */
#ifdef __WATCOMC__
static long v9x_d3d_gen8_to_long(float value);
#pragma aux v9x_d3d_gen8_to_long =     "sub esp,4"     "fistp dword ptr [esp]"     "pop eax"     parm [8087] value [eax] modify exact [eax];
#else
static long v9x_d3d_gen8_to_long(float value)
{
    return (long)value;
}
#endif

/*
 * The target rows a run of triangles can touch, [top, bottom), inside the
 * drawing rectangle: the CPU's view of them is written back before the GPU
 * reads or overwrites them and invalidated once it has (eng_wgpu.c). A
 * pixel's centre is at +0.5; two rows past either end cover that and the
 * conversion's rounding.
 */
static void v9x_d3d_gen8_rows(const V9X_R3D_VERTEX *vertices, DWORD count,
                              const V9X_D3D_GEN8_STATE *state, DWORD *top,
                              DWORD *bottom)
{
    float low = vertices[0].sy;
    float high = vertices[0].sy;
    long first;
    long last;
    DWORD index;

    for (index = 1ul; index < count; ++index) {
        if (vertices[index].sy < low) {
            low = vertices[index].sy;
        }
        if (vertices[index].sy > high) {
            high = vertices[index].sy;
        }
    }
    first = v9x_d3d_gen8_to_long(low) - 2l;
    last = v9x_d3d_gen8_to_long(high) + 2l;
    if (first < (long)state->rect[1]) {
        first = (long)state->rect[1];
    }
    if (last > (long)state->rect[3] + 1l) {
        last = (long)state->rect[3] + 1l;
    }
    if (last < first) {
        last = first;
    }
    *top = (DWORD)first;
    *bottom = (DWORD)last;
}

/*
 * The Z buffer bytes rows [top, bottom) occupy: whole rows of Y tiles,
 * 32 pixel rows each, so the tiled layout's bytes for those rows lie inside.
 * The GPU's depth writes are noted as written (eng_wgpu.c flushes them once
 * idle), or a CPU Lock of the Z buffer reads stale cache lines - V9XDDP's
 * second depth fill read the first one's value at (0, 0).
 */
static void v9x_d3d_gen8_note_depth(DWORD offset, DWORD pitch, DWORD top,
                                    DWORD bottom)
{
    DWORD first = top / V9X_D3D_GEN8_TILE_ROWS;
    DWORD last = (bottom + V9X_D3D_GEN8_TILE_ROWS - 1ul) /
                 V9X_D3D_GEN8_TILE_ROWS;

    v9x_wgpu_note_written(offset + first * V9X_D3D_GEN8_TILE_ROWS * pitch,
                          offset + last * V9X_D3D_GEN8_TILE_ROWS * pitch);
}

/* What every batch of this engine shares: the slot, the kernel, the state
 * offsets, the target extent, and the scissor, blend and depth of state. */
static void v9x_d3d_gen8_common(struct v9x_gen8_draw *gen8, DWORD kernel,
                                const V9X_D3D_GEN8_STATE *state,
                                DWORD width, DWORD height)
{
    gen8->state_base = v9x_d3d_gen8_gfx(V9X_D3D_GEN8_SLOT);
    gen8->state_bytes = V9X_D3D_GEN8_SLOT_BYTES;
    gen8->kernel_base = v9x_d3d_gen8_gfx(V9X_D3D_GEN8_KERNELS);
    gen8->kernel_bytes = V9X_D3D_GEN8_KERNEL_AREA;
    gen8->kernel = kernel;
    gen8->binding_table = V9X_D3D_GEN8_BINDING;
    gen8->binding_entries = V9X_D3D_GEN8_BINDING_ENTRIES;
    gen8->samplers = state->textured ? 1u : 0u;
    gen8->sampler = V9X_D3D_GEN8_SAMPLER;
    gen8->blend = V9X_D3D_GEN8_BLEND;
    gen8->cc = V9X_D3D_GEN8_CC;
    gen8->cc_viewport = V9X_D3D_GEN8_CC_VIEWPORT;
    gen8->sf_clip_viewport = V9X_D3D_GEN8_SF_CLIP;
    gen8->vertices = v9x_d3d_gen8_gfx(V9X_D3D_GEN8_SLOT +
                                      V9X_D3D_GEN8_VERTICES);
    gen8->vertex_count = 0ul;
    gen8->color_key = state->color_key;
    gen8->color_key_low = state->color_key_range[0];
    gen8->color_key_high = state->color_key_range[1];
    gen8->uv1 = 0u;
    gen8->flat = 0u;
    gen8->cull = V9X_GEN8_CULL_NONE;                 /* the core culls */
    gen8->width = (v9x_u16)width;
    gen8->height = (v9x_u16)height;
    gen8->x0 = (v9x_u16)state->rect[0];
    gen8->y0 = (v9x_u16)state->rect[1];
    gen8->x1 = (v9x_u16)state->rect[2];
    gen8->y1 = (v9x_u16)state->rect[3];
    gen8->fragment = state->blend;
    gen8->depth = 0ul;
    gen8->depth_pitch = 0ul;
    gen8->depth_format = 0u;
    gen8->depth_test = 0u;
    gen8->depth_write = 0u;
    gen8->depth_func = 0u;
    if (state->depth) {
        gen8->depth = *v9x_d3d_gen8_ap(V9X_WGPU_AP_LFB_GFX) +
                      state->depth_offset;
        gen8->depth_pitch = state->depth_pitch;
        gen8->depth_format = V9X_GEN8_DEPTH_D16_UNORM;
        gen8->depth_test = 1u;
        gen8->depth_write = state->depth_write;
        gen8->depth_func = state->depth_func;
    }
}

/*
 * One neutral draw: its state and kernel once, then triangles in runs that
 * fit the slot. Ordinary calls retain separate immutable slots in the queue.
 * Long calls reuse slot zero after a fence for each run. Lock, Flip and Blt
 * submit and wait for all pending draws through eng_wgpu.c's idle test.
 */
static DWORD v9x_d3d_gen8_clock(void);
#pragma aux v9x_d3d_gen8_clock = "rdtsc" "shrd eax,edx,10" value [eax] modify exact [eax edx];

/* Reusing the GPU slot needs the fence without exposing framebuffer bytes
 * to the CPU. CPU access and read-only presentation synchronize separately. */
static int v9x_d3d_gen8_wait_slot(void)
{
    int ready;
    DWORD old_flag = *v9x_d3d_gen8_ap(V9X_WGPU_AP_GPU_ONLY_WAIT);

    *v9x_d3d_gen8_ap(V9X_WGPU_AP_GPU_ONLY_WAIT) = 1ul;
    ready = v9x_wgpu_idle();
    *v9x_d3d_gen8_ap(V9X_WGPU_AP_GPU_ONLY_WAIT) = old_flag;
    return ready;
}

static void v9x_d3d_gen8_prepare_target(DWORD start, DWORD end)
{
    volatile v9x_u32 *shared = v9x_d3d_gen8_ap(V9X_WGPU_AP_CLEAN_START);
    v9x_u32 clean[2], flush[4];
    unsigned int count, i;

    clean[0] = shared[0]; clean[1] = shared[1];
    count = v9x_wgpu_clean_prepare(clean, start, end, flush);
    for (i = 0u; i < count; ++i) {
        v9x_wgpu_flush_fb(flush[i * 2u], flush[i * 2u + 1u]);
    }
    shared[0] = clean[0]; shared[1] = clean[1];
}

/* Builders use ordinary WB RAM. Publish their exact output sequentially
 * into the current immutable WC slot before queueing it; submission still
 * drains WC stores and slot reuse still requires the preceding fence.
 * Win16 serializes this CPU scratch; the GPU never references it. */
static v9x_u32 v9x_d3d_gen8_batch_words[V9X_D3D_GEN8_BATCH_BYTES / 4ul];

/* These non-overlapping ranges contain ordinary memory, including the WC
 * draw aperture. Copy consecutive dwords without per-word address arithmetic.
 * Queue submission still orders the WC stores before GPU consumption. */
#ifdef __WATCOMC__
static void v9x_d3d_gen8_copy_words(volatile v9x_u32 *out,
                                    const v9x_u32 *in, DWORD count);
#pragma aux v9x_d3d_gen8_copy_words = "cld" "rep movsd" parm [edi] [esi] [ecx] modify exact [edi esi ecx];
#else
static void v9x_d3d_gen8_copy_words(volatile v9x_u32 *out,
                                    const v9x_u32 *in, DWORD count)
{
    while (count != 0ul) {
        *out++ = *in++;
        --count;
    }
}
#endif

#define V9X_D3D_GEN8_TEMPLATES 8ul
#define V9X_D3D_GEN8_TEMPLATE_WORDS 512ul
static struct {
    v9x_u32 key[V9X_GEN8_BATCH_KEY_WORDS];
    v9x_u32 words[V9X_D3D_GEN8_TEMPLATE_WORDS];
    struct v9x_gen8_batch_layout layout;
    DWORD used;
} v9x_d3d_gen8_templates[V9X_D3D_GEN8_TEMPLATES];

static int v9x_d3d_gen8_build_batch(struct v9x_hsw_batch *batch,
                                    const struct v9x_gen8_draw *draw)
{
    volatile v9x_u32 *out = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT);
    v9x_u32 key[V9X_GEN8_BATCH_KEY_WORDS];
    DWORD i, hash = 2166136261ul, slot;
    int hit = 0;

    v9x_intel_hsw_batch_init(batch, v9x_d3d_gen8_batch_words,
                              V9X_D3D_GEN8_BATCH_BYTES / 4ul);
    v9x_gen8_batch_key(key, draw);
    for (i = 0ul; i < V9X_GEN8_BATCH_KEY_WORDS; ++i) {
        hash = (hash ^ key[i]) * 16777619ul;
    }
    hash ^= hash >> 16;
    hash ^= hash >> 8;
    slot = hash & (V9X_D3D_GEN8_TEMPLATES - 1ul);
    if (v9x_d3d_gen8_templates[slot].used != 0ul) {
        hit = 1;
        for (i = 0ul; i < V9X_GEN8_BATCH_KEY_WORDS; ++i) {
            if (key[i] != v9x_d3d_gen8_templates[slot].key[i]) {
                hit = 0;
                break;
            }
        }
    }
    if (hit) {
        batch->used = v9x_d3d_gen8_templates[slot].used;
        v9x_d3d_gen8_copy_words(v9x_d3d_gen8_batch_words,
                                  v9x_d3d_gen8_templates[slot].words,
                                  batch->used);
        hit = v9x_gen8_batch_relocate(v9x_d3d_gen8_batch_words,
                                      batch->used, draw,
                                      &v9x_d3d_gen8_templates[slot].layout);
        if (!hit) {
            ++v9x_wgpu_perf()[14];
        }
    }
    if (hit) {
        ++v9x_wgpu_perf()[12];
    } else {
        ++v9x_wgpu_perf()[13];
        v9x_intel_hsw_batch_init(batch, v9x_d3d_gen8_batch_words,
                                  V9X_D3D_GEN8_BATCH_BYTES / 4ul);
        if (v9x_intel_gen8_draw(batch, draw) != V9X_STATUS_OK) {
            return 0;
        }
        /* Cache only complete successful output. All addresses used by the
         * GPU remain in the original immutable aperture slot, never here. */
        if (batch->used <= V9X_D3D_GEN8_TEMPLATE_WORDS) {
            v9x_d3d_gen8_templates[slot].used = 0ul;
            if (v9x_gen8_batch_layout(v9x_d3d_gen8_batch_words, batch->used,
                                      &v9x_d3d_gen8_templates[slot].layout)) {
                for (i = 0ul; i < V9X_GEN8_BATCH_KEY_WORDS; ++i) {
                    v9x_d3d_gen8_templates[slot].key[i] = key[i];
                }
                v9x_d3d_gen8_copy_words(v9x_d3d_gen8_templates[slot].words,
                                          v9x_d3d_gen8_batch_words,
                                          batch->used);
                v9x_d3d_gen8_templates[slot].used = batch->used;
            }
        }
    }
    v9x_d3d_gen8_copy_words(out, v9x_d3d_gen8_batch_words, batch->used);
    return 1;
}

static int v9x_d3d_gen8_draw_culled(const V9X_R3D_DRAW *draw,
                             const V9X_R3D_VERTEX *vertices,
                             DWORD triangle_count, v9x_u8 cull)
{
    V9X_D3D_GEN8_STATE state;
    struct v9x_gen8_draw gen8;
    struct v9x_hsw_batch batch;
    volatile v9x_u32 *out;
    const v9x_u32 *in;
    DWORD kernel;
    DWORD run;
    DWORD top;
    DWORD bottom;
    DWORD started;
    DWORD phase;
    DWORD detail;
    volatile v9x_u32 *perf;

    if (draw == 0 || vertices == 0) {
        return 0;
    }
    if (triangle_count == 0ul) {
        return 1;
    }
    if (v9x_hal != 0 && v9x_hal->engine.ring_linear_base != 0ul &&
        v9x_hal->engine.ring_bytes >= 0x1000ul) {
        ++v9x_wgpu_diag()[8];
    }
    /* Slot 29 measures the second mapping, before the backend timer. */
    v9x_wgpu_callback_enter(29u);
    if (!v9x_d3d_gen8_ready() ||
        v9x_d3d_gen8_map(draw, &state) != V9X_D3D_GEN8_REFUSE_NONE) {
        v9x_wgpu_callback_exit(29u, 0ul);
        if (v9x_hal != 0 && v9x_hal->engine.ring_linear_base != 0ul &&
            v9x_hal->engine.ring_bytes >= 0x1000ul) {
            ++v9x_wgpu_diag()[9];
        }
        return 0;
    }
    v9x_wgpu_callback_exit(29u, 1ul);
    if (state.rect[0] > state.rect[2]) {
        return 1;                                   /* empty scissor */
    }
    perf = v9x_wgpu_perf();
    perf[0] = 0x46503847ul;
    ++perf[1];
    started = v9x_d3d_gen8_clock();
    /* Long calls reuse their one state/vertex slot between runs. Start
     * those at slot zero; ordinary draws rotate through immutable slots. */
    if ((triangle_count > V9X_D3D_GEN8_MAX_TRIANGLES &&
         !v9x_d3d_gen8_wait_slot()) || !v9x_wgpu_prepare_draw()) {
        return 0;
    }
    phase = v9x_d3d_gen8_clock();
    perf[3] += phase - started;
    kernel = v9x_d3d_gen8_kernel(&state.desc, state.color_key);
    v9x_d3d_gen8_slot = v9x_wgpu_draw_slot();
    if (kernel == 0xfffffffful ||
        !v9x_d3d_gen8_write_state(draw->target.offset, draw->target.width,
                                  draw->target.height, draw->target.pitch,
                                  &state)) {
        return 0;
    }

    v9x_d3d_gen8_common(&gen8, kernel, &state, draw->target.width,
                        draw->target.height);
    gen8.flat = draw->shade_mode == V9X_R3D_SHADE_FLAT ? 1u : 0u;
    gen8.cull = cull;
    perf[4] += v9x_d3d_gen8_clock() - phase;

    /* What the CPU wrote to the texture, out to memory for the sampler. */
    if (state.textured) {
        phase = v9x_d3d_gen8_clock();
        v9x_wgpu_flush_texture(state.texture_offset,
                          state.texture_offset + state.texture_bytes);
        perf[5] += v9x_d3d_gen8_clock() - phase;
    }

    while (triangle_count != 0ul) {
        run = triangle_count;
        if (run > V9X_D3D_GEN8_MAX_TRIANGLES) {
            run = V9X_D3D_GEN8_MAX_TRIANGLES;
        }
        v9x_d3d_gen8_rows(vertices, run * 3ul, &state, &top, &bottom);
        phase = v9x_d3d_gen8_clock();
        v9x_d3d_gen8_prepare_target(draw->target.offset + top * draw->target.pitch,
                          draw->target.offset + bottom * draw->target.pitch);
        perf[6] += v9x_d3d_gen8_clock() - phase;
        phase = v9x_d3d_gen8_clock();
        detail = phase;
        out = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_VERTICES);
        in = (const v9x_u32 *)vertices;
        v9x_d3d_gen8_copy_words(out, in,
                                  run * 3ul * (V9X_GEN8_TL_VERTEX_BYTES / 4ul));
        perf[8] += v9x_d3d_gen8_clock() - detail;
        detail = v9x_d3d_gen8_clock();
        gen8.vertex_count = run * 3ul;
        if (!v9x_d3d_gen8_build_batch(&batch, &gen8)) {
            return 0;
        }
        perf[9] += v9x_d3d_gen8_clock() - detail;
        detail = v9x_d3d_gen8_clock();
        if (!v9x_wgpu_queue_draw(V9X_D3D_GEN8_SLOT, batch.used * 4ul,
                                 V9X_WGPU_FLAG_USER_3D)) {
            return 0;
        }
        perf[10] += v9x_d3d_gen8_clock() - detail;
        detail = v9x_d3d_gen8_clock();
        v9x_wgpu_note_written(draw->target.offset + top * draw->target.pitch,
                              draw->target.offset +
                                  bottom * draw->target.pitch);
        if (state.depth && state.depth_write) {
            v9x_d3d_gen8_note_depth(state.depth_offset, state.depth_pitch, top,
                                    bottom);
        }
        vertices += run * 3ul;
        triangle_count -= run;
        perf[11] += v9x_d3d_gen8_clock() - detail;
        perf[7] += v9x_d3d_gen8_clock() - phase;
        if (triangle_count != 0ul && !v9x_d3d_gen8_wait_slot()) {
            return 0;
        }
    }
    perf[2] += v9x_d3d_gen8_clock() - started;
    return 1;
}

static int v9x_d3d_gen8_draw(const V9X_R3D_DRAW *draw,
                             const V9X_R3D_VERTEX *vertices,
                             DWORD triangle_count)
{
    return v9x_d3d_gen8_draw_culled(draw, vertices, triangle_count,
                                    V9X_GEN8_CULL_NONE);
}

/* WB staging is consumed by draw_culled before returning. GPU lifetime is
 * still protected by the immutable aperture slots, never this CPU buffer. */
static V9X_R3D_VERTEX v9x_d3d_gen8_indexed_vertices[
    V9X_D3D_GEN8_MAX_TRIANGLES * 3ul];

static int v9x_d3d_gen8_draw_indexed(const V9X_R3D_DRAW *draw,
    const V9X_R3D_VERTEX *pool, DWORD vertex_count,
    const v9x_u16 *indices, DWORD index_count, int strip, DWORD cull_mode)
{
    DWORD triangles;
    v9x_u8 cull = V9X_GEN8_CULL_NONE;
    if (!draw || draw->texcoords1 ||
        draw->shade_mode == V9X_R3D_SHADE_FLAT) return -1;
    triangles = v9x_r3d_indexed_fast(v9x_d3d_gen8_indexed_vertices,
        V9X_D3D_GEN8_MAX_TRIANGLES * 3ul, pool, vertex_count,
        indices, index_count, strip, (float)draw->target.width,
        (float)draw->target.height, draw->centre_offset);
    if (!triangles) return -1;
    if (cull_mode == V9X_R3D_CULL_CW) cull = V9X_GEN8_CULL_CW;
    if (cull_mode == V9X_R3D_CULL_CCW) cull = V9X_GEN8_CULL_CCW;
    return v9x_d3d_gen8_draw_culled(draw, v9x_d3d_gen8_indexed_vertices,
                                   triangles, cull);
}

/*
 * Gouraud and flat RGB, specular, vertex fog, one mipmapped texture stage,
 * the blend pairs the factor table maps, alpha test and Y-tiled Z16.
 */
static void v9x_d3d_gen8_describe_caps(V9X_DD_SHARED *shared)
{
    V9X_D3DPRIMCAPS *tri;
    DWORD index;
    static const v9x_u32 masks[3][5] = {
        /* flags, red, green, blue, alpha */
        { V9X_DDPF_RGB | V9X_DDPF_ALPHAPIXELS,
          0x00007c00ul, 0x000003e0ul, 0x0000001ful, 0x00008000ul },
        { V9X_DDPF_RGB, 0x0000f800ul, 0x000007e0ul, 0x0000001ful, 0ul },
        { V9X_DDPF_RGB | V9X_DDPF_ALPHAPIXELS,
          0x00000f00ul, 0x000000f0ul, 0x0000000ful, 0x0000f000ul }
    };

    if (shared == 0) {
        return;
    }
    shared->d3d_global.dwSize = sizeof(V9X_D3DHAL_GLOBALDRIVERDATA);
    shared->d3d_global.hwCaps.dwSize = sizeof(V9X_D3DDEVICEDESC_V1);
    shared->d3d_global.hwCaps.dwFlags =
        V9X_D3DDD_COLORMODEL | V9X_D3DDD_DEVCAPS |
        V9X_D3DDD_TRICAPS | V9X_D3DDD_DEVICERENDERBITDEPTH |
        V9X_D3DDD_DEVICEZBUFFERBITDEPTH;
    shared->d3d_global.hwCaps.dcmColorModel = V9X_D3DCOLOR_RGB;
    shared->d3d_global.hwCaps.dwDevCaps =
        V9X_D3DDEVCAPS_FLOATTLVERTEX |
        V9X_D3DDEVCAPS_EXECUTESYSTEMMEMORY |
        V9X_D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
        V9X_D3DDEVCAPS_TEXTUREVIDEOMEMORY |
        V9X_D3DDEVCAPS_DRAWPRIMTLVERTEX;
    shared->d3d_global.hwCaps.dtcTransformCaps.dwSize =
        sizeof(V9X_D3DTRANSFORMCAPS);
    shared->d3d_global.hwCaps.dlcLightingCaps.dwSize =
        sizeof(V9X_D3DLIGHTINGCAPS);
    shared->d3d_global.hwCaps.dpcLineCaps.dwSize = sizeof(V9X_D3DPRIMCAPS);

    tri = &shared->d3d_global.hwCaps.dpcTriCaps;
    tri->dwSize = sizeof(V9X_D3DPRIMCAPS);
    tri->dwMiscCaps = V9X_D3DPMISCCAPS_CULLNONE | V9X_D3DPMISCCAPS_CULLCW |
                      V9X_D3DPMISCCAPS_CULLCCW;
    tri->dwRasterCaps = V9X_D3DPRASTERCAPS_ZTEST |
                        V9X_D3DPRASTERCAPS_FOGVERTEX |
                        V9X_D3DPRASTERCAPS_FOGTABLE;
    tri->dwZCmpCaps =
        V9X_D3DPCMPCAPS_NEVER | V9X_D3DPCMPCAPS_LESS |
        V9X_D3DPCMPCAPS_EQUAL | V9X_D3DPCMPCAPS_LESSEQUAL |
        V9X_D3DPCMPCAPS_GREATER | V9X_D3DPCMPCAPS_NOTEQUAL |
        V9X_D3DPCMPCAPS_GREATEREQUAL | V9X_D3DPCMPCAPS_ALWAYS;
    tri->dwAlphaCmpCaps = tri->dwZCmpCaps;
    tri->dwSrcBlendCaps =
        V9X_D3DPBLENDCAPS_ZERO | V9X_D3DPBLENDCAPS_ONE |
        V9X_D3DPBLENDCAPS_SRCCOLOR | V9X_D3DPBLENDCAPS_INVSRCCOLOR |
        V9X_D3DPBLENDCAPS_SRCALPHA | V9X_D3DPBLENDCAPS_INVSRCALPHA |
        V9X_D3DPBLENDCAPS_DESTCOLOR | V9X_D3DPBLENDCAPS_INVDESTCOLOR;
    tri->dwDestBlendCaps = tri->dwSrcBlendCaps;
    tri->dwShadeCaps =
        V9X_D3DPSHADECAPS_COLORFLATRGB | V9X_D3DPSHADECAPS_COLORGOURAUDRGB |
        V9X_D3DPSHADECAPS_SPECULARGOURAUDRGB |
        V9X_D3DPSHADECAPS_ALPHAFLATBLEND |
        V9X_D3DPSHADECAPS_ALPHAGOURAUDBLEND |
        V9X_D3DPSHADECAPS_FOGFLAT | V9X_D3DPSHADECAPS_FOGGOURAUD;
    tri->dwTextureCaps = V9X_D3DPTEXTURECAPS_PERSPECTIVE |
                         V9X_D3DPTEXTURECAPS_POW2 |
                         V9X_D3DPTEXTURECAPS_ALPHA;
    tri->dwTextureFilterCaps = V9X_D3DPTFILTERCAPS_NEAREST |
                               V9X_D3DPTFILTERCAPS_LINEAR |
                               V9X_D3DPTFILTERCAPS_MIPNEAREST |
                               V9X_D3DPTFILTERCAPS_MIPLINEAR |
                               V9X_D3DPTFILTERCAPS_LINEARMIPNEAREST |
                               V9X_D3DPTFILTERCAPS_LINEARMIPLINEAR;
    tri->dwTextureBlendCaps = V9X_D3DPTBLENDCAPS_DECAL |
                              V9X_D3DPTBLENDCAPS_DECALALPHA |
                              V9X_D3DPTBLENDCAPS_MODULATE |
                              V9X_D3DPTBLENDCAPS_MODULATEALPHA |
                              V9X_D3DPTBLENDCAPS_COPY |
                              V9X_D3DPTBLENDCAPS_ADD;
    tri->dwTextureAddressCaps = V9X_D3DPTADDRESSCAPS_WRAP |
                                V9X_D3DPTADDRESSCAPS_MIRROR |
                                V9X_D3DPTADDRESSCAPS_CLAMP;

    shared->d3d_extended_caps.dwSize = sizeof(V9X_D3DHAL_D3DEXTENDEDCAPS);
    shared->d3d_extended_caps.dwMinTextureWidth =
        v9x_d3d_gen8_limits.texture_size_min;
    shared->d3d_extended_caps.dwMaxTextureWidth =
        v9x_d3d_gen8_limits.texture_size_max;
    shared->d3d_extended_caps.dwMinTextureHeight =
        v9x_d3d_gen8_limits.texture_size_min;
    shared->d3d_extended_caps.dwMaxTextureHeight =
        v9x_d3d_gen8_limits.texture_size_max;
    shared->d3d_extended_caps.dwMinStippleWidth = 0ul;
    shared->d3d_extended_caps.dwMaxStippleWidth = 0ul;
    shared->d3d_extended_caps.dwMinStippleHeight = 0ul;
    shared->d3d_extended_caps.dwMaxStippleHeight = 0ul;
    shared->d3d_global.hwCaps.dwDeviceRenderBitDepth =
        V9X_DDBD_16 | V9X_DDBD_32;
    shared->d3d_global.hwCaps.dwDeviceZBufferBitDepth = V9X_DDBD_16;

    /* ARGB1555, RGB565, ARGB4444. */
    for (index = 0ul; index < 3ul; ++index) {
        shared->texture_formats[index].dwSize = sizeof(V9X_DDSURFACEDESC);
        shared->texture_formats[index].dwFlags =
            V9X_DDSD_CAPS | V9X_DDSD_PIXELFORMAT;
        shared->texture_formats[index].ddpfPixelFormat.dwSize =
            sizeof(V9X_DDPIXELFORMAT);
        shared->texture_formats[index].ddpfPixelFormat.dwRGBBitCount = 16ul;
        shared->texture_formats[index].ddsCaps.dwCaps = V9X_DDSCAPS_TEXTURE;
        shared->texture_formats[index].ddpfPixelFormat.dwFlags =
            masks[index][0];
        shared->texture_formats[index].ddpfPixelFormat.dwRBitMask =
            masks[index][1];
        shared->texture_formats[index].ddpfPixelFormat.dwGBitMask =
            masks[index][2];
        shared->texture_formats[index].ddpfPixelFormat.dwBBitMask =
            masks[index][3];
        shared->texture_formats[index].ddpfPixelFormat.dwRGBAlphaBitMask =
            masks[index][4];
    }
    shared->d3d_global.lpTextureFormats = &shared->texture_formats[0];
    shared->d3d_global.dwNumTextureFormats = 3ul;
    shared->d3d_global.dwNumVertices = 0ul;
    shared->d3d_global.dwNumClipVertices = 0ul;
}

/*
 * A mip chain as one Gen8 tree in one block (d3d_place.c), each level's
 * memory and pitch at its place in it, as d3d_hsw.c places Haswell's: the
 * sampler has one base and one pitch for every level. DirectDraw's list is
 * top first, each edge half the one before; anything else is left to the
 * heap and samples level 0.
 */
static DWORD v9x_d3d_gen8_create_miptree(V9X_DDHAL_CREATESURFACEDATA *data,
                                         V9X_DD_SURFACE_LCL **list)
{
    V9X_DD_SURFACE_LCL *top = list[0];
    struct v9x_hsw_miptree tree;
    v9x_u16 format;
    int has_alpha;
    v9x_u32 bytes;
    DWORD width = (DWORD)top->lpGbl->wWidth;
    DWORD height = (DWORD)top->lpGbl->wHeight;
    DWORD index;
    DWORD edge_w;
    DWORD edge_h;
    DWORD base;

    if (width == 0ul || height == 0ul ||
        width > v9x_d3d_gen8_limits.texture_size_max ||
        height > v9x_d3d_gen8_limits.texture_size_max ||
        data->dwSCnt > V9X_HSW_MIP_LEVELS_MAX) {
        return V9X_DDHAL_DRIVER_NOTHANDLED;
    }
    for (index = 1ul; index < data->dwSCnt; ++index) {
        const V9X_DD_SURFACE_LCL *level = list[index];

        edge_w = width >> index;
        edge_h = height >> index;
        if (edge_w == 0ul) {
            edge_w = 1ul;
        }
        if (edge_h == 0ul) {
            edge_h = 1ul;
        }
        if (level == 0 || level->lpGbl == 0 ||
            (level->ddsCaps & V9X_DDSCAPS_MIPMAP) == 0ul ||
            (DWORD)level->lpGbl->wWidth != edge_w ||
            (DWORD)level->lpGbl->wHeight != edge_h) {
            return V9X_DDHAL_DRIVER_NOTHANDLED;
        }
    }
    if (!v9x_d3d_gen8_format_of(top, &format, &has_alpha, &bytes) ||
        v9x_intel_gen8_miptree((v9x_u16)width, (v9x_u16)height,
                               (v9x_u8)data->dwSCnt, (v9x_u8)bytes,
                               &tree) != V9X_STATUS_OK) {
        return V9X_DDHAL_DRIVER_NOTHANDLED;
    }
    if (v9x_d3d_place_block(data, V9X_D3D_GEN8_TILE_BYTES, tree.pitch,
                            tree.rows, tree.level_offset, &base) != 0ul) {
        return V9X_DDHAL_DRIVER_NOTHANDLED;
    }
    ++v9x_hal->d3d_diagnostics.mip_tree_allocs;
    v9x_hal->d3d_diagnostics.mip_tree_last_offset = base;
    data->ddRVal = V9X_DD_OK;
    return V9X_DDHAL_DRIVER_HANDLED;
}

/*
 * Z buffers: a 16-bit one in whole Y tiles (pitch a multiple of 128 bytes,
 * rows of 32, a 4 KB aligned block), as Haswell's create_depth places it,
 * through d3d_place.c's block allocator. Every other surface is left to
 * DirectDraw's heap.
 */
static DWORD v9x_d3d_gen8_create_surface(V9X_DDHAL_CREATESURFACEDATA *data)
{
    V9X_DD_SURFACE_LCL **list;
    V9X_DD_SURFACE_LCL *surface;
    v9x_u32 offsets[1];
    DWORD pitch;
    DWORD rows;
    DWORD base;

    if (v9x_hal == 0 || data == 0 || data->dwSCnt == 0ul ||
        data->lplpSList == 0) {
        return V9X_DDHAL_DRIVER_NOTHANDLED;
    }
    list = (V9X_DD_SURFACE_LCL **)data->lplpSList;
    surface = list[0];
    if (surface == 0 || surface->lpGbl == 0 ||
        (surface->ddsCaps & V9X_DDSCAPS_SYSTEMMEMORY) != 0ul) {
        return V9X_DDHAL_DRIVER_NOTHANDLED;
    }
    if (data->dwSCnt >= 2ul &&
        (surface->ddsCaps & (V9X_DDSCAPS_TEXTURE | V9X_DDSCAPS_MIPMAP)) ==
            (V9X_DDSCAPS_TEXTURE | V9X_DDSCAPS_MIPMAP)) {
        return v9x_d3d_gen8_create_miptree(data, list);
    }
    if (data->dwSCnt != 1ul ||
        (surface->ddsCaps & V9X_DDSCAPS_ZBUFFER) == 0ul) {
        return V9X_DDHAL_DRIVER_NOTHANDLED;
    }
    if ((surface->dwFlags & V9X_DDRAWISURF_HASPIXELFORMAT) != 0ul &&
        surface->lpGbl->ddpfSurface.dwRGBBitCount != 16ul) {
        return V9X_DDHAL_DRIVER_NOTHANDLED;
    }
    if (surface->lpGbl->wWidth == 0u || surface->lpGbl->wHeight == 0u ||
        (DWORD)surface->lpGbl->wWidth >
            v9x_d3d_gen8_limits.target_dimension_max ||
        (DWORD)surface->lpGbl->wHeight >
            v9x_d3d_gen8_limits.target_dimension_max) {
        return V9X_DDHAL_DRIVER_NOTHANDLED;
    }
    pitch = ((DWORD)surface->lpGbl->wWidth * 2ul + V9X_D3D_GEN8_TILE_PITCH -
             1ul) & ~(V9X_D3D_GEN8_TILE_PITCH - 1ul);
    rows = ((DWORD)surface->lpGbl->wHeight + V9X_D3D_GEN8_TILE_ROWS - 1ul) &
           ~(V9X_D3D_GEN8_TILE_ROWS - 1ul);
    offsets[0] = 0ul;
    if (v9x_d3d_place_block(data, V9X_D3D_GEN8_TILE_BYTES, pitch, rows,
                            offsets, &base) != 0ul) {
        return V9X_DDHAL_DRIVER_NOTHANDLED;
    }
    /* Retire the previous CPU owner's dirty cache lines before GPU depth
     * writes; a later readback flush must not write them over the new Z. */
    v9x_wgpu_flush_fb(base, base + pitch * rows);
    ++v9x_hal->d3d_diagnostics.z_placed;
    v9x_hal->d3d_diagnostics.z_placed_pitch = pitch;
    data->ddRVal = V9X_DD_OK;
    return V9X_DDHAL_DRIVER_HANDLED;
}

static void v9x_d3d_gen8_destroy_surface(V9X_DDHAL_DESTROYSURFACEDATA *data)
{
    const V9X_DD_SURFACE_LCL *surface =
        data != 0 ? (const V9X_DD_SURFACE_LCL *)data->lpDDSurface : 0;
    DWORD i;

    if (surface != 0 && surface->lpGbl != 0) {
        for (i = 0ul; i < V9X_D3D_GEN8_LOCKS; ++i) {
            if (v9x_d3d_gen8_locks[i].memory == surface->lpGbl->fpVidMem) {
                v9x_d3d_gen8_locks[i].memory = 0ul;
                v9x_d3d_gen8_locks[i].nesting = 0ul;
            }
        }
    }
    (void)v9x_d3d_place_release(data, V9X_D3D_GEN8_TILE_BYTES);
}

/* DirectDraw hands Lock callers a linear pointer. Convert the placed Z16
 * buffer in place, one complete tile row at a time; all GPU work is already
 * drained by ddhal_core's Lock. The shared aperture band lies beyond every
 * draw/kernel slot, needs no allocation, and is reused only inside this
 * serialised callback. Unlock restores the hardware layout before a submit.
 */
static int v9x_d3d_gen8_convert_depth(const V9X_DD_SURFACE_LCL *surface,
                                      int to_linear)
{
    const V9X_DD_SURFACE_GBL *g;
    DWORD offset;
    DWORD pitch;
    DWORD band_bytes;
    DWORD extent;
    DWORD band;
    DWORD i;
    volatile DWORD *scratch;

    if (surface == 0 || surface->lpGbl == 0 || v9x_hal == 0 ||
        (surface->ddsCaps & V9X_DDSCAPS_ZBUFFER) == 0ul ||
        (surface->ddsCaps & V9X_DDSCAPS_SYSTEMMEMORY) != 0ul ||
        v9x_d3d_depth_bytes_per_pixel(surface) != 2ul) {
        return 0;
    }
    g = surface->lpGbl;
    offset = v9x_surface_offset(surface);
    pitch = g->lPitch > 0l ? (DWORD)g->lPitch : 0ul;
    /* The single-surface block allocator's ownership signature, as the
     * release path uses. Never reinterpret a runtime-allocated Z surface. */
    if (g->dwReserved1 == 0ul || g->dwBlockSizeX != 0ul ||
        g->fpVidMem < g->dwReserved1 ||
        g->fpVidMem - g->dwReserved1 >= V9X_D3D_GEN8_TILE_BYTES ||
        offset == 0xfffffffful || (offset & 4095ul) != 0ul ||
        pitch == 0ul || pitch > 4096ul || (pitch & 127ul) != 0ul ||
        g->wHeight == 0u || g->wHeight > 2048u ||
        (DWORD)g->wWidth * 2ul > pitch) {
        return 0;
    }
    band_bytes = pitch * 32ul;
    extent = ((DWORD)g->wHeight + 31ul) / 32ul * band_bytes;
    if (extent > v9x_hal->fb.vram_bytes ||
        offset > v9x_hal->fb.vram_bytes - extent ||
        v9x_hal->engine.ring_bytes <
            V9X_D3D_GEN8_DEPTH_SCRATCH + band_bytes) {
        return 0;
    }
    v9x_wgpu_flush_fb(offset, offset + extent);
    scratch = v9x_d3d_gen8_ap(V9X_D3D_GEN8_DEPTH_SCRATCH);
    for (band = 0ul; band < extent; band += band_bytes) {
        volatile DWORD *memory = (volatile DWORD *)(g->fpVidMem + band);

        for (i = 0ul; i < band_bytes / 4ul; ++i) {
            scratch[i] = memory[i];
        }
        v9x_wc_drain();
        (void)v9x_intel_gen8_depth_band((v9x_u16 *)memory,
            (const v9x_u16 *)scratch, pitch, to_linear);
    }
    v9x_wgpu_flush_fb(offset, offset + extent);
    return 1;
}

static void v9x_d3d_gen8_lock_surface(const V9X_DD_SURFACE_LCL *surface)
{
    DWORD i;
    DWORD slot = V9X_D3D_GEN8_LOCKS;

    if (surface == 0 || surface->lpGbl == 0) {
        return;
    }
    for (i = 0ul; i < V9X_D3D_GEN8_LOCKS; ++i) {
        if (v9x_d3d_gen8_locks[i].memory == surface->lpGbl->fpVidMem &&
            v9x_d3d_gen8_locks[i].nesting != 0ul) {
            ++v9x_d3d_gen8_locks[i].nesting;
            return;
        }
        if (v9x_d3d_gen8_locks[i].nesting == 0ul) {
            slot = i;
        }
    }
    if (slot != V9X_D3D_GEN8_LOCKS &&
        v9x_d3d_gen8_convert_depth(surface, 1)) {
        v9x_d3d_gen8_locks[slot].memory = surface->lpGbl->fpVidMem;
        v9x_d3d_gen8_locks[slot].nesting = 1ul;
    }
}

static void v9x_d3d_gen8_unlock_surface(const V9X_DD_SURFACE_LCL *surface)
{
    DWORD i;

    if (surface == 0 || surface->lpGbl == 0) {
        return;
    }
    for (i = 0ul; i < V9X_D3D_GEN8_LOCKS; ++i) {
        if (v9x_d3d_gen8_locks[i].memory == surface->lpGbl->fpVidMem &&
            v9x_d3d_gen8_locks[i].nesting != 0ul) {
            if (--v9x_d3d_gen8_locks[i].nesting == 0ul) {
                (void)v9x_d3d_gen8_convert_depth(surface, 0);
                v9x_d3d_gen8_locks[i].memory = 0ul;
            }
            return;
        }
    }
}

/* One TL vertex of a fill: position, z, rhw 1, no colour. */
static volatile v9x_u32 *v9x_d3d_gen8_fill_vertex(volatile v9x_u32 *at,
                                                  float x, float y, float z)
{
    union {
        float value;
        v9x_u32 bits;
    } convert;

    convert.value = x;
    at[0] = convert.bits;
    convert.value = y;
    at[1] = convert.bits;
    convert.value = z;
    at[2] = convert.bits;
    convert.value = 1.0f;
    at[3] = convert.bits;
    at[4] = 0ul;
    at[5] = 0ul;
    at[6] = 0ul;
    at[7] = 0ul;
    return at + V9X_GEN8_TL_VERTEX_BYTES / 4ul;
}

/*
 * A rectangle of a Z buffer at value / 65535 (DDBLT_DEPTHFILL; the Z buffer
 * is tiled, so this engine's fill is the only one, limits.depth_tiled):
 * two triangles on the rectangle's edges under depth ALWAYS with write, the
 * colour channels all masked. The colour target is the Z buffer's own
 * memory named as B5G6R5 at its extent, which nothing writes - Haswell's
 * depth fill, which its 4570 measured. Returns a V9X_BLT_* outcome.
 */
int v9x_d3d_gen8_depth_fill(V9X_DD_SURFACE_LCL *surface, const LONG *rect,
                            DWORD value, int wait)
{
    V9X_D3D_GEN8_STATE state;
    struct v9x_gen8_draw gen8;
    struct v9x_hsw_batch batch;
    volatile v9x_u32 *at;
    DWORD offset;
    DWORD kernel;
    DWORD width;
    DWORD height;
    DWORD pitch;
    LONG left;
    LONG top;
    LONG right;
    LONG bottom;
    float z;

    if (surface == 0 || surface->lpGbl == 0 || rect == 0 ||
        !v9x_d3d_gen8_ready()) {
        return V9X_BLT_DECLINED;
    }
    offset = v9x_surface_offset(surface);
    width = surface->lpGbl->wWidth;
    height = surface->lpGbl->wHeight;
    pitch = surface->lpGbl->lPitch > 0l ? (DWORD)surface->lpGbl->lPitch : 0ul;
    if (offset == 0xfffffffful ||
        (offset & (V9X_D3D_GEN8_TILE_BYTES - 1ul)) != 0ul || pitch == 0ul ||
        (pitch & (V9X_D3D_GEN8_TILE_PITCH - 1ul)) != 0ul || width == 0ul ||
        height == 0ul || pitch < width * 2ul) {
        return V9X_BLT_DECLINED;
    }
    left = rect[0] < 0l ? 0l : rect[0];
    top = rect[1] < 0l ? 0l : rect[1];
    right = rect[2] > (LONG)width ? (LONG)width : rect[2];
    bottom = rect[3] > (LONG)height ? (LONG)height : rect[3];
    if (right <= left || bottom <= top) {
        return V9X_BLT_DONE;
    }
    if (!wait && !v9x_engine32()->can_blt()) {
        return V9X_BLT_BUSY;
    }
    if (!v9x_d3d_gen8_wait_slot()) {
        return V9X_BLT_BUSY;
    }

    state.desc.stage0 = V9X_HSW_PS_DIFFUSE;
    state.desc.stage1 = V9X_HSW_PS_STAGE1_NONE;
    state.desc.fog = 0u;
    state.desc.fog_rgb[0] = 0ul;
    state.desc.fog_rgb[1] = 0ul;
    state.desc.fog_rgb[2] = 0ul;
    state.desc.specular = 0u;
    state.target_format = V9X_GEN8_FMT_B5G6R5_UNORM;
    state.blend.enable = 0u;
    state.blend.src = 0u;
    state.blend.dst = 0u;
    state.blend.alpha_test = 0u;
    state.blend.alpha_func = 0u;
    state.blend.write_disable = 0xfu;
    state.alpha_ref = 0u;
    state.textured = 0;
    state.color_key = 0u;
    state.color_key_range[0] = 0ul;
    state.color_key_range[1] = 0ul;
    state.rect[0] = (v9x_u32)left;
    state.rect[1] = (v9x_u32)top;
    state.rect[2] = (v9x_u32)(right - 1l);
    state.rect[3] = (v9x_u32)(bottom - 1l);
    state.depth = 1;
    state.depth_offset = offset;
    state.depth_pitch = pitch;
    state.depth_write = 1u;
    state.depth_func = V9X_GEN8_CMP_ALWAYS;

    kernel = v9x_d3d_gen8_kernel(&state.desc, 0);
    if (kernel == 0xfffffffful ||
        !v9x_d3d_gen8_write_state(offset, width, height, pitch, &state)) {
        return V9X_BLT_DECLINED;
    }
    v9x_d3d_gen8_common(&gen8, kernel, &state, width, height);

    z = v9x_d3d_hsw_fill_z(value, 2ul);
    at = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_VERTICES);
    at = v9x_d3d_gen8_fill_vertex(at, (float)left, (float)top, z);
    at = v9x_d3d_gen8_fill_vertex(at, (float)right, (float)top, z);
    at = v9x_d3d_gen8_fill_vertex(at, (float)left, (float)bottom, z);
    at = v9x_d3d_gen8_fill_vertex(at, (float)right, (float)top, z);
    at = v9x_d3d_gen8_fill_vertex(at, (float)right, (float)bottom, z);
    (void)v9x_d3d_gen8_fill_vertex(at, (float)left, (float)bottom, z);
    gen8.vertex_count = 6ul;
    if (!v9x_d3d_gen8_build_batch(&batch, &gen8) ||
        v9x_wgpu_submit(V9X_D3D_GEN8_SLOT, batch.used * 4ul, 0ul) == 0ul) {
        return V9X_BLT_DECLINED;
    }
    v9x_d3d_gen8_note_depth(offset, pitch, (DWORD)top, (DWORD)bottom);
    if (wait && !v9x_d3d_gen8_wait_slot()) {
        return V9X_BLT_BUSY;
    }
    return V9X_BLT_DONE;
}

/* Solid native-pixel fill through the render engine. Clean CPU cache lines
 * before the GPU overwrites them, retain GPU-written ranges until a CPU
 * access, and reuse a slot only after its preceding submissions complete. */
int v9x_d3d_gen8_color_fill(V9X_DD_SURFACE_LCL *surface, const LONG *rect,
                            DWORD value, DWORD pixel_bytes, int wait)
{
    V9X_D3D_GEN8_STATE state;
    struct v9x_gen8_draw gen8;
    struct v9x_hsw_batch batch;
    volatile v9x_u32 *vertices;
    volatile v9x_u32 *at;
    v9x_u16 format;
    v9x_u32 bytes;
    int alpha;
    DWORD offset, width, height, pitch, kernel, i;
    LONG left, top, right, bottom;

    if (rect == 0 || !v9x_d3d_gen8_ready() ||
        !v9x_d3d_gen8_format_of(surface, &format, &alpha, &bytes) ||
        bytes != pixel_bytes ||
        (format != V9X_GEN8_FMT_B5G6R5_UNORM &&
         format != V9X_GEN8_FMT_B8G8R8A8_UNORM &&
         format != V9X_GEN8_FMT_B8G8R8X8_UNORM)) {
        return V9X_BLT_DECLINED;
    }
    offset = v9x_surface_offset(surface);
    width = surface->lpGbl->wWidth;
    height = surface->lpGbl->wHeight;
    pitch = surface->lpGbl->lPitch > 0l ? (DWORD)surface->lpGbl->lPitch : 0ul;
    if (offset == 0xfffffffful || (offset & 63ul) != 0ul ||
        width == 0ul || height == 0ul || pitch < width * bytes ||
        height > v9x_hal->fb.vram_bytes / pitch ||
        offset > v9x_hal->fb.vram_bytes - height * pitch) {
        return V9X_BLT_DECLINED;
    }
    left = rect[0] < 0l ? 0l : rect[0];
    top = rect[1] < 0l ? 0l : rect[1];
    right = rect[2] > (LONG)width ? (LONG)width : rect[2];
    bottom = rect[3] > (LONG)height ? (LONG)height : rect[3];
    if (right <= left || bottom <= top) {
        return V9X_BLT_DONE;
    }
    if ((!wait && !v9x_engine32()->can_blt()) || !v9x_d3d_gen8_wait_slot()) {
        return V9X_BLT_BUSY;
    }

    state.desc.stage0 = V9X_HSW_PS_DIFFUSE;
    state.desc.stage1 = V9X_HSW_PS_STAGE1_NONE;
    state.desc.fog = state.desc.specular = 0u;
    state.desc.fog_rgb[0] = state.desc.fog_rgb[1] = state.desc.fog_rgb[2] = 0ul;
    /* A native 32-bit fill includes the unused/alpha byte too. An X8 render
     * target would force that byte; A8 with blending off preserves value. */
    state.target_format = bytes == 4ul ? V9X_GEN8_FMT_B8G8R8A8_UNORM : format;
    state.blend.enable = state.blend.src = state.blend.dst = 0u;
    state.blend.alpha_test = state.blend.alpha_func = state.blend.write_disable = 0u;
    state.alpha_ref = 0u;
    state.textured = state.depth = 0;
    state.color_key = 0u;
    state.color_key_range[0] = state.color_key_range[1] = 0ul;
    state.rect[0] = (v9x_u32)left;
    state.rect[1] = (v9x_u32)top;
    state.rect[2] = (v9x_u32)(right - 1l);
    state.rect[3] = (v9x_u32)(bottom - 1l);
    kernel = v9x_d3d_gen8_kernel(&state.desc, 0);
    v9x_d3d_gen8_slot = v9x_wgpu_draw_slot();
    if (kernel == 0xfffffffful ||
        !v9x_d3d_gen8_write_state(offset, width, height, pitch, &state)) {
        return V9X_BLT_DECLINED;
    }
    v9x_d3d_gen8_prepare_target(offset + (DWORD)top * pitch,
                               offset + (DWORD)bottom * pitch);
    v9x_d3d_gen8_common(&gen8, kernel, &state, width, height);
    if (bytes == 2ul) {
        DWORD red = (value >> 11) & 31ul, green = (value >> 5) & 63ul;
        DWORD blue = value & 31ul;
        value = 0xff000000ul | (((red << 3) | (red >> 2)) << 16) |
                (((green << 2) | (green >> 4)) << 8) | (blue << 3) | (blue >> 2);
    }
    vertices = v9x_d3d_gen8_ap(V9X_D3D_GEN8_SLOT + V9X_D3D_GEN8_VERTICES);
    at = v9x_d3d_gen8_fill_vertex(vertices, (float)left, (float)top, 0.0f);
    at = v9x_d3d_gen8_fill_vertex(at, (float)right, (float)top, 0.0f);
    at = v9x_d3d_gen8_fill_vertex(at, (float)left, (float)bottom, 0.0f);
    at = v9x_d3d_gen8_fill_vertex(at, (float)right, (float)top, 0.0f);
    at = v9x_d3d_gen8_fill_vertex(at, (float)right, (float)bottom, 0.0f);
    (void)v9x_d3d_gen8_fill_vertex(at, (float)left, (float)bottom, 0.0f);
    for (i = 0ul; i < 6ul; ++i) {
        vertices[i * (V9X_GEN8_TL_VERTEX_BYTES / 4ul) + 4ul] = value;
    }
    gen8.vertex_count = 6ul;
    if (!v9x_d3d_gen8_build_batch(&batch, &gen8) ||
        !v9x_wgpu_queue_draw(V9X_D3D_GEN8_SLOT, batch.used * 4ul, 0ul)) {
        return V9X_BLT_DECLINED;
    }
    v9x_wgpu_note_written(offset + (DWORD)top * pitch,
                          offset + (DWORD)bottom * pitch);
    if (wait && !v9x_d3d_gen8_wait_slot()) {
        return V9X_BLT_BUSY;
    }
    return V9X_BLT_DONE;
}

const V9X_D3D_ENGINE_OPS v9x_d3d_engine_gen8 = {
    &v9x_d3d_gen8_limits,
    v9x_d3d_gen8_texture_format,
    v9x_d3d_gen8_describe_caps,
    0,                                  /* draw_triangles: draw serves */
    v9x_d3d_gen8_ready,
    v9x_d3d_gen8_create_surface,
    v9x_d3d_gen8_destroy_surface,
    v9x_d3d_gen8_draw,
    v9x_d3d_gen8_accepts,
    v9x_d3d_gen8_draw_indexed,
    0,                                  /* draw_tnl */
    0,                                  /* tnl_available */
    v9x_d3d_gen8_lock_surface,
    v9x_d3d_gen8_unlock_surface
};
