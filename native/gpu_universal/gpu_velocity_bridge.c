/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gpu_velocity_bridge.h"

bool bare_velocity_bridge_init(BareVelocityBridge *br, uint16_t pci_vendor, uint16_t pci_device,
                               uint64_t fb_gpu_base, uint64_t depth_gpu_base,
                               uint64_t tex_gpu_base, uint64_t fence_gpu_addr)
{
    if (!br || (fb_gpu_base & 0xFFFu) != 0u || (fence_gpu_addr & 3u) != 0u) return false;
    uint8_t *raw = (uint8_t *)br;
    for (size_t i = 0; i < sizeof(*br); ++i) raw[i] = 0u;

    if (!bare_gpu_classify(pci_vendor, pci_device, &br->profile)) return false;

    /* Pre-build and ISA-verify all 4 native 3D pixel shaders for the host GPU ISA.
     * Architectures without independently verified real shader ISA stay fail-closed
     * (shaders_ready = false -> 3D routes safely to CPU fallback while 2D BLT/modeset stay active). */
    br->shaders_ready = true;
    for (int k = 0; k < (int)BARE_SHADER_KIND_COUNT; ++k) {
        if (!bare_gpu_shader_build(&br->profile, (BareGpuShaderKind)k, &br->shaders[k]) ||
            !bare_gpu_shader_verify(&br->shaders[k])) {
            br->shaders_ready = false;
            break;
        }
    }

    br->fb_gpu_base = fb_gpu_base;
    br->depth_gpu_base = depth_gpu_base;
    br->tex_gpu_base = tex_gpu_base;
    br->fence_gpu_addr = fence_gpu_addr;
    br->next_fence = 1u;
    br->ready = true;
    return true;
}

void bare_velocity_bridge_set_surfaces(BareVelocityBridge *br, uint64_t fb_gpu_base,
                                       uint64_t depth_gpu_base, uint64_t tex_gpu_base)
{
    if (!br) return;
    br->fb_gpu_base = fb_gpu_base;
    br->depth_gpu_base = depth_gpu_base;
    br->tex_gpu_base = tex_gpu_base;
}

void bare_velocity_bridge_set_state_buffers(BareVelocityBridge *br, uint64_t state_gpu_addr,
                                            uint32_t *state_cpu_ptr, uint64_t shader_gpu_addr)
{
    if (!br) return;
    br->state_gpu_addr = state_gpu_addr;
    br->state_cpu_ptr = state_cpu_ptr;
    br->shader_gpu_addr = shader_gpu_addr;
}

bool bare_velocity_bridge_set_vbe_mode(BareVelocityBridge *br, const BareGpuModesetOps *ops,
                                       BareGpuConnectorType conn, const uint8_t edid[128],
                                       uint32_t bpp)
{
    if (!br || !br->ready || !ops || !edid) return false;
    BareGpuEdidTiming timing;
    if (!bare_gpu_parse_edid(edid, &timing)) return false;

    BareGpuModesetPlan plan;
    if (!bare_gpu_build_modeset_plan(&br->profile, conn, 0u, &timing, br->fb_gpu_base, bpp, &plan)) {
        return false;
    }
    if (!bare_gpu_modeset_commit(&br->modeset, ops, &plan)) return false;

    br->vbe_width = plan.width;
    br->vbe_height = plan.height;
    br->vbe_bpp = bpp;
    return true;
}

size_t bare_velocity_bridge_encode_wgpu_rect(BareVelocityBridge *br, const WgpuRectCommand *cmd,
                                             uint32_t *out_dwords, size_t max_dwords)
{
    if (!br || !br->ready || !cmd || !out_dwords) return 0;
    if (cmd->op != WGPU_RECT_FILL && cmd->op != WGPU_RECT_COPY) return 0;
    if (cmd->width == 0u || cmd->height == 0u) return 0;
    uint32_t bpp = cmd->pixel_bytes ? cmd->pixel_bytes : 4u;
    if (bpp != 2u && bpp != 4u) return 0;
    const uint64_t row_bytes = (uint64_t)cmd->width * bpp;
    const uint32_t src_pitch = cmd->src.pitch ? cmd->src.pitch : cmd->dst.pitch;
    if (cmd->dst.pitch < row_bytes || (cmd->op == WGPU_RECT_COPY && src_pitch < row_bytes))
        return 0;

    uint64_t dst_off = (uint64_t)cmd->dst.offset + (uint64_t)cmd->dst.y * cmd->dst.pitch + (uint64_t)cmd->dst.x * bpp;
    uint64_t src_off = (uint64_t)cmd->src.offset + (uint64_t)cmd->src.y * src_pitch + (uint64_t)cmd->src.x * bpp;

    if (br->next_fence == 0u)
        br->next_fence = 1u;
    BareGpuRectOp rop;
    rop.width_px    = cmd->width;
    rop.height_px   = cmd->height;
    rop.bpp         = bpp;
    rop.src_pitch   = src_pitch;
    rop.dst_pitch   = cmd->dst.pitch;
    rop.fill_color  = cmd->color;
    rop.src_gpu     = br->fb_gpu_base + src_off;
    rop.dst_gpu     = br->fb_gpu_base + dst_off;
    rop.fence_gpu   = br->fence_gpu_addr;
    rop.fence_value = br->next_fence;
    rop.is_fill     = (cmd->op == WGPU_RECT_FILL);

    size_t n = bare_gpu_encode_rect(&br->profile, &rop, out_dwords, max_dwords);
    if (n > 0) {
        br->next_fence++;
        if (br->next_fence == 0u)
            br->next_fence = 1u;
        br->rects_translated++;
    }
    return n;
}

static void pack_vertices(BareGpuVertex3D *vertices, const WgpuTriangleCommand *cmd,
                          const WgpuTriangleTexture *texture, bool textured, uint32_t bpp)
{
    /* P130: Normalize WGPU vertex colors to ARGB8888 for all 35 native GPU VBOs:
     *   1) Flat RGB565 (!gouraud && pixel_bytes==2) -> unpack 5/6/5 to 8/8/8 (matches render.c).
     *   2) Decal textured (textured && !WGPU_TEXTURE_MODULATE) -> force RGB=0xFFFFFF so
     *      BARE_SHADER_TEX2D_MODULATE outputs tex.rgb * 1.0 = tex.rgb (never black/tinted).
     *   3) !diffuse_alpha -> force alpha=0xFF so cmd->color high byte (0x00 per pc/wgpu.c:277)
     *      never zeroes out tex.a under WGPU_TEXTURE_BLEND_ALPHA! */
    const bool gouraud = (cmd->flags & WGPU_TRIANGLE_GOURAUD) != 0u;
    const bool diffuse_alpha = (cmd->flags & (WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA |
                                              WGPU_TRIANGLE_BLEND_ADDITIVE |
                                              WGPU_TRIANGLE_ALPHA_TEST)) != 0u;
    const bool modulate = textured && ((texture->flags & WGPU_TEXTURE_MODULATE) != 0u);
    const uint32_t raw_colors[3] = {
        cmd->color,
        gouraud ? cmd->color1 : cmd->color,
        gouraud ? cmd->color2 : cmd->color,
    };
    for (unsigned i = 0; i < 3u; ++i) {
        uint32_t c = raw_colors[i];
        if (!gouraud && bpp == 2u) {
            const uint32_t r5 = (c >> 11) & 0x1Fu;
            const uint32_t g6 = (c >> 5) & 0x3Fu;
            const uint32_t b5 = c & 0x1Fu;
            const uint32_t r8 = (r5 << 3) | (r5 >> 2);
            const uint32_t g8 = (g6 << 2) | (g6 >> 4);
            const uint32_t b8 = (b5 << 3) | (b5 >> 2);
            c = (c & 0xFF000000u) | (r8 << 16) | (g8 << 8) | b8;
        }
        const uint32_t rgb = (textured && !modulate) ? 0x00FFFFFFu : (c & 0x00FFFFFFu);
        const uint32_t a   = diffuse_alpha ? (c & 0xFF000000u) : 0xFF000000u;
        vertices[i].x    = cmd->vertices[i].x;
        vertices[i].y    = cmd->vertices[i].y;
        vertices[i].z16  = cmd->vertices[i].z & 0xFFFFu;
        vertices[i].argb = a | rgb;
        vertices[i].u    = textured ? texture->vertices[i].u : 0u;
        vertices[i].v    = textured ? texture->vertices[i].v : 0u;
        vertices[i].q    = textured ? texture->vertices[i].q : 1u;
    }
}

static bool same_fog_colour(const WgpuTriangleTexture *a, const WgpuTriangleTexture *b)
{
    if (!(a->flags & WGPU_TEXTURE_FOG)) return true;
    /* RGB is constant per draw, visibility is per vertex. */
    for (unsigned c = 0; c < 3; ++c)
        if ((a->vertices[c].q ^ b->vertices[c].q) & 0xff000000u) return false;
    return true;
}

static size_t encode_draw(const WgpuTextureTriangleCommand *list, unsigned count,
                                                  BareVelocityBridge *br, const WgpuTriangleCommand *cmd,
                                                  const WgpuTriangleTexture *texture,
                                                  uint64_t color_gpu, uint64_t depth_gpu, uint64_t tex_gpu,
                                                  BareGpuShaderKind *out_shader,
                                                  uint32_t *out_dwords, size_t max_dwords)
{
    if (!br || !br->ready || !br->shaders_ready || !cmd || !out_dwords) return 0;
    if (cmd->width == 0u || cmd->height == 0u) return 0;
    uint32_t bpp = cmd->pixel_bytes ? cmd->pixel_bytes : 2u;
    if (bpp != 2u && bpp != 4u) return 0;

    /* Reject unsupported/mutually exclusive WGPU blend/flag combinations cleanly to CPU fallback */
    const uint32_t known_tri_flags = WGPU_TRIANGLE_DEPTH_TEST | WGPU_TRIANGLE_DEPTH_READ_ONLY |
        WGPU_TRIANGLE_COMPARE_MASK | WGPU_TRIANGLE_GOURAUD | WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA |
        WGPU_TRIANGLE_BLEND_MULTIPLY | WGPU_TRIANGLE_BLEND_ADDITIVE | WGPU_TRIANGLE_ALPHA_TEST_FLAGS;
    if ((cmd->flags & ~known_tri_flags) != 0u) return 0;
    if ((cmd->flags & WGPU_TRIANGLE_BLEND_MULTIPLY) &&
        (cmd->flags & (WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_BLEND_ADDITIVE)))
        return 0;

    const bool textured = (texture != NULL && tex_gpu != 0u);
    if (textured) {
        const uint32_t known_tex_flags = WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_MODULATE |
            WGPU_TEXTURE_BLEND_ALPHA | WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444 |
            WGPU_TEXTURE_REPEAT | WGPU_TEXTURE_SAMPLE_ALPHA | WGPU_TEXTURE_MIXED_AXES |
            WGPU_TEXTURE_MIRROR_AXES | (list ? WGPU_TEXTURE_FOG : 0u);
        if ((texture->flags & WGPU_TEXTURE_FOG) &&
            (br->profile.vendor != BARE_GPU_VENDOR_INTEL || br->profile.arch != BARE_GPU_INTEL_GEN9 ||
             count > BARE_GEN9_FOG_LIMIT)) return 0;
        if ((texture->flags & ~known_tex_flags) != 0u) return 0;
        if ((texture->flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444)) ==
            (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444))
            return 0;
        if (texture->pixel_bytes == 4u &&
            (texture->flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444)))
            return 0;
        if ((cmd->flags & WGPU_TRIANGLE_BLEND_MULTIPLY) && (texture->flags & WGPU_TEXTURE_BLEND_ALPHA))
            return 0;
    }

    uint32_t cmp = (cmd->flags & WGPU_TRIANGLE_COMPARE_MASK) >> WGPU_TRIANGLE_COMPARE_SHIFT;

    BareGpuTriOp top;
    uint8_t *traw = (uint8_t *)&top;
    for (size_t i = 0; i < sizeof(top); ++i) traw[i] = 0u;
    top.width       = cmd->width;
    top.height      = cmd->height;
    top.bpp         = bpp;
    top.color_pitch = cmd->color_pitch;
    top.depth_pitch = cmd->depth_pitch ? cmd->depth_pitch : (cmd->width * 2u);
    top.color_gpu   = color_gpu;
    top.depth_gpu   = depth_gpu;
    top.tex_gpu     = textured ? tex_gpu : 0u;
    top.state_gpu   = br->state_gpu_addr;
    top.state_cpu   = br->state_cpu_ptr;
    top.shader_gpu  = br->shader_gpu_addr;
    if (textured) {
        top.tex_width  = texture->width;
        top.tex_height = texture->height;
        top.tex_pitch  = texture->pitch;
        top.tex_bpp    = texture->pixel_bytes ? texture->pixel_bytes : 2u;
        top.tex_flags  = texture->flags;
    }
    if (br->next_fence == 0u)
        br->next_fence = 1u;
    top.fence_gpu   = br->fence_gpu_addr;
    top.fence_value = br->next_fence;
    top.depth_func  = (uint8_t)(cmp ? cmp : WGPU_DEPTH_LESS);
    top.wgpu_flags  = cmd->flags;
    top.flags       = 0u;

    if (cmd->flags & WGPU_TRIANGLE_DEPTH_TEST) {
        top.flags |= BARE_GPU_3D_DEPTH_TEST;
        if (!(cmd->flags & WGPU_TRIANGLE_DEPTH_READ_ONLY)) {
            top.flags |= BARE_GPU_3D_DEPTH_WRITE;
        }
    }
    if (cmd->flags & WGPU_TRIANGLE_GOURAUD) top.flags |= BARE_GPU_3D_GOURAUD;
    if ((cmd->flags & (WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA | WGPU_TRIANGLE_BLEND_ADDITIVE | WGPU_TRIANGLE_BLEND_MULTIPLY)) ||
        (textured && (texture->flags & WGPU_TEXTURE_BLEND_ALPHA))) {
        top.flags |= BARE_GPU_3D_ALPHA_BLEND;
    }
    if (textured) top.flags |= BARE_GPU_3D_TEXTURE;

    /* P126: Intel, NVIDIA, and AMD TeraScale have full hardware fixed-function alpha-test
     * (all 8 compare funcs + all 256 alpha_ref values); only AMD GCN 1..RDNA 4 need PS discard
     * (which reads exact dynamic threshold from SPI_SHADER_USER_DATA_PS_7 / s7). */
    const bool needs_ps_alpha_discard =
        (br->profile.vendor == BARE_GPU_VENDOR_AMD &&
         br->profile.submit_model != BARE_GPU_SUBMIT_AMD_PM4_LEGACY);
    BareGpuShaderKind sk = BARE_SHADER_FLAT_COLOR;
    if ((cmd->flags & WGPU_TRIANGLE_ALPHA_TEST) && needs_ps_alpha_discard)
        sk = BARE_SHADER_ALPHA_TEST_DISCARD;
    else if (textured)
        sk = BARE_SHADER_TEX2D_MODULATE;
    else if (cmd->flags & WGPU_TRIANGLE_GOURAUD)
        sk = BARE_SHADER_GOURAUD_COLOR;
    if (out_shader) *out_shader = sk;

    pack_vertices(top.v, cmd, texture, textured, bpp);
    size_t n;
    if (count == 1u) {
        n = bare_gpu_encode_triangle(&br->profile, &top, out_dwords, max_dwords);
    } else {
        if (!textured) return 0;
        BareGpuVertex3D more[(BARE_GEN9_TRI_LIMIT - 1u) * 3u];
        for (unsigned i = 1; i < count; ++i) {
            const WgpuTriangleCommand *t = &list[i].triangle;
            const WgpuTriangleTexture *x = &list[i].texture;
            if (!same_fog_colour(texture, x) || t->flags != cmd->flags || x->flags != texture->flags ||
                t->width != cmd->width || t->height != cmd->height ||
                t->color_pitch != cmd->color_pitch || t->color_offset != cmd->color_offset ||
                t->depth_pitch != cmd->depth_pitch || t->depth_offset != cmd->depth_offset ||
                t->pixel_bytes != cmd->pixel_bytes || x->pitch != texture->pitch ||
                x->offset != texture->offset || x->pixel_bytes != texture->pixel_bytes ||
                x->width != texture->width || x->height != texture->height) return 0;
            pack_vertices(&more[(i - 1u) * 3u], t, x, true, bpp);
        }
        n = bare_gpu_encode_gen9_list(&br->profile, &top, more, count, out_dwords, max_dwords);
    }
    if (n > 0) {
        br->next_fence++;
        if (br->next_fence == 0u)
            br->next_fence = 1u;
        br->tris_translated += count;
    }
    return n;
}

size_t bare_velocity_bridge_encode_wgpu_tri_addrs(BareVelocityBridge *br, const WgpuTriangleCommand *cmd,
                                                  const WgpuTriangleTexture *texture,
                                                  uint64_t color_gpu, uint64_t depth_gpu, uint64_t tex_gpu,
                                                  BareGpuShaderKind *out_shader,
                                                  uint32_t *out_dwords, size_t max_dwords)
{
    return encode_draw(NULL, 1u, br, cmd, texture, color_gpu,
                       depth_gpu, tex_gpu, out_shader, out_dwords, max_dwords);
}

size_t bare_velocity_bridge_encode_wgpu_tri(BareVelocityBridge *br, const WgpuTriangleCommand *cmd,
                                            bool textured, BareGpuShaderKind *out_shader,
                                            uint32_t *out_dwords, size_t max_dwords)
{
    /* Fail-closed: textured triangles REQUIRE real WgpuTriangleTexture (UV/pitch/size/flags).
     * Never synthesize a fake 16x16 texture with constant u=0, v=0! Use encode_wgpu_tri_addrs(). */
    if (!br || !cmd || textured) return 0;
    return bare_velocity_bridge_encode_wgpu_tri_addrs(
        br, cmd, NULL,
        br->fb_gpu_base + (uint64_t)cmd->color_offset,
        br->depth_gpu_base + (uint64_t)cmd->depth_offset,
        0u,
        out_shader, out_dwords, max_dwords);
}

unsigned bare_gen9_resident_prefix(const WgpuTextureTriangleCommand *commands, unsigned count,
                                   const WgpuColorWindow *w, uint32_t pitch)
{
    if (!commands || !count || !w) return 0u;
    const WgpuTriangleCommand *first = &commands->triangle;
    const WgpuTriangleTexture *tex = &commands->texture;
    /* The resident colour buffer starts at the window origin. Subwindows
     * need per-vertex translation by the single-triangle path. */
    if (w->x || w->y || first->width != w->width || first->height != w->height ||
        first->color_pitch != pitch || first->pixel_bytes != 2u)
        return 1u;
    unsigned group = 0u;
    const unsigned limit = (tex->flags & WGPU_TEXTURE_FOG) ? BARE_GEN9_FOG_LIMIT : BARE_GEN9_TRI_LIMIT;
    while (group < limit && group < count) {
        const WgpuTriangleCommand *c = &commands[group].triangle;
        const WgpuTriangleTexture *t = &commands[group].texture;
        if (!same_fog_colour(tex, t) || c->flags != first->flags || c->pixel_bytes != first->pixel_bytes ||
            c->width != first->width || c->height != first->height ||
            c->color_pitch != first->color_pitch || c->color_offset != first->color_offset ||
            c->depth_pitch != first->depth_pitch || c->depth_offset != first->depth_offset ||
            t->flags != tex->flags || t->pixel_bytes != tex->pixel_bytes ||
            t->width != tex->width || t->height != tex->height ||
            t->offset != tex->offset || t->pitch != tex->pitch)
            break;
        unsigned v = 0;
        for (; v < 3u; ++v)
            if (c->vertices[v].x > w->width * WGPU_TRIANGLE_SUBPIXEL ||
                c->vertices[v].y > w->height * WGPU_TRIANGLE_SUBPIXEL)
                break;
        if (v != 3u) break;
        const int64_t dx = (int64_t)c->vertices[1].x - c->vertices[0].x;
        const int64_t dy = (int64_t)c->vertices[1].y - c->vertices[0].y;
        if (dx * ((int64_t)c->vertices[2].y - c->vertices[0].y) ==
            dy * ((int64_t)c->vertices[2].x - c->vertices[0].x))
            break;
        ++group;
    }
    return group ? group : 1u;
}

size_t bare_velocity_bridge_encode_wgpu_tri_list(BareVelocityBridge *br,
                                                const WgpuTextureTriangleCommand *list, unsigned count,
                                                uint64_t color_gpu, uint64_t depth_gpu, uint64_t tex_gpu,
                                                BareGpuShaderKind *out_shader, uint32_t *out_dwords, size_t max_dwords)
{
    if (!list || !count || count > BARE_GEN9_TRI_LIMIT ||
        (count == 1u && !(list->texture.flags & WGPU_TEXTURE_FOG))) return 0;
    return encode_draw(list, count, br, &list->triangle, &list->texture, color_gpu,
                       depth_gpu, tex_gpu, out_shader, out_dwords, max_dwords);
}
