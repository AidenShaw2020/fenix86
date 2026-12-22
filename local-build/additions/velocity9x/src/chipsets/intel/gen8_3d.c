/*
 * Gen8 3D state; see include\velocity9x\intel_gen8_3d.h. Command headers
 * and the values the reference batch carries are as WGPUTEST emitted them
 * on the Wyse (IGT's gen8_render.h names in the comments); every other
 * field position is Mesa genxml gen80.xml's, dword and bits as written
 * beside it.
 */
#include "velocity9x/intel_gen8_3d.h"

/* Command headers with a zero length field; v9x_gen8_cmd adds it. */
#define V9X_GEN8_PIPELINE_SELECT_3D     0x69040000ul
#define V9X_GEN8_VF_STATISTICS          0x680b0000ul
#define V9X_GEN8_STATE_SIP              0x61020000ul
#define V9X_GEN8_PUSH_ALLOC_VS          0x79120000ul
#define V9X_GEN8_PUSH_ALLOC_HS          0x79130000ul
#define V9X_GEN8_PUSH_ALLOC_DS          0x79140000ul
#define V9X_GEN8_PUSH_ALLOC_GS          0x79150000ul
#define V9X_GEN8_PUSH_ALLOC_PS          0x79160000ul
#define V9X_GEN8_STATE_BASE_ADDRESS     0x61010000ul
#define V9X_GEN8_VIEWPORT_PTRS_CC       0x78230000ul
#define V9X_GEN8_VIEWPORT_PTRS_SF_CLIP  0x78210000ul
#define V9X_GEN8_URB_VS                 0x78300000ul
#define V9X_GEN8_URB_HS                 0x78310000ul
#define V9X_GEN8_URB_DS                 0x78320000ul
#define V9X_GEN8_URB_GS                 0x78330000ul
#define V9X_GEN8_BLEND_STATE_PTRS       0x78240000ul
#define V9X_GEN8_CC_STATE_PTRS          0x780e0000ul
#define V9X_GEN8_MULTISAMPLE            0x780d0000ul
#define V9X_GEN8_SAMPLE_MASK            0x78180000ul
#define V9X_GEN8_WM_HZ_OP               0x78520000ul
#define V9X_GEN8_CONSTANT_HS            0x78190000ul
#define V9X_GEN8_HS                     0x781b0000ul
#define V9X_GEN8_BT_PTRS_HS             0x78270000ul
#define V9X_GEN8_SAMPLER_PTRS_HS        0x782c0000ul
#define V9X_GEN8_TE                     0x781c0000ul
#define V9X_GEN8_CONSTANT_GS            0x78160000ul
#define V9X_GEN8_GS                     0x78110000ul
#define V9X_GEN8_BT_PTRS_GS             0x78290000ul
#define V9X_GEN8_SAMPLER_PTRS_GS        0x782e0000ul
#define V9X_GEN8_CONSTANT_DS            0x781a0000ul
#define V9X_GEN8_DS                     0x781d0000ul
#define V9X_GEN8_BT_PTRS_DS             0x78280000ul
#define V9X_GEN8_SAMPLER_PTRS_DS        0x782d0000ul
#define V9X_GEN8_BT_PTRS_VS             0x78260000ul
#define V9X_GEN8_SAMPLER_PTRS_VS        0x782b0000ul
#define V9X_GEN8_CONSTANT_VS            0x78150000ul
#define V9X_GEN8_VS                     0x78100000ul
#define V9X_GEN8_STREAMOUT              0x781e0000ul
#define V9X_GEN8_CLIP                   0x78120000ul
#define V9X_GEN8_SBE                    0x781f0000ul
#define V9X_GEN8_SBE_SWIZ               0x78510000ul
#define V9X_GEN8_RASTER                 0x78500000ul
#define V9X_GEN8_SF                     0x78130000ul
#define V9X_GEN8_BT_PTRS_PS             0x782a0000ul
#define V9X_GEN8_SAMPLER_PTRS_PS        0x782f0000ul
#define V9X_GEN8_WM                     0x78140000ul
#define V9X_GEN8_CHROMA_KEY             0x79040000ul
#define V9X_GEN8_WM_CHROMAKEY           0x784c0000ul
#define V9X_GEN8_CONSTANT_PS            0x78170000ul
#define V9X_GEN8_PS                     0x78200000ul
#define V9X_GEN8_PS_BLEND               0x784d0000ul
#define V9X_GEN8_PS_EXTRA               0x784f0000ul
#define V9X_GEN8_SCISSOR_PTRS           0x780f0000ul
#define V9X_GEN8_WM_DEPTH_STENCIL       0x784e0000ul
#define V9X_GEN8_DEPTH_BUFFER           0x78050000ul
#define V9X_GEN8_HIER_DEPTH_BUFFER      0x78070000ul
#define V9X_GEN8_STENCIL_BUFFER         0x78060000ul
#define V9X_GEN8_CLEAR_PARAMS           0x78040000ul
#define V9X_GEN8_DRAWING_RECTANGLE      0x79000000ul
#define V9X_GEN8_VERTEX_BUFFERS         0x78080000ul
#define V9X_GEN8_VERTEX_ELEMENTS        0x78090000ul
#define V9X_GEN8_VF_TOPOLOGY            0x784b0000ul
#define V9X_GEN8_VF_INSTANCING          0x78490000ul
#define V9X_GEN8_3DPRIMITIVE            0x7b000000ul
#define V9X_GEN8_MI_BATCH_BUFFER_END    0x05000000ul

/* 3D_Prim_Topo_Type TRILIST; 3D_Vertex_Component_Control. */
#define V9X_GEN8_PRIM_TRILIST 4ul
#define V9X_GEN8_VFCOMP_STORE_SRC 1ul
#define V9X_GEN8_VFCOMP_STORE_0   2ul
#define V9X_GEN8_VFCOMP_STORE_1_FP 3ul

/* MOCS: write-back, L3 (CHV_MOCS_WB | CHV_MOCS_L3), as the reference. */
#define V9X_GEN8_MOCS 0x78ul

/* Shader channel selects R G B A = 4 5 6 7 (RENDER_SURFACE_STATE DW7). */
#define V9X_GEN8_CHANNEL_SELECTS 0x09770000ul

/* 3DSTATE_PS DW6 Maximum Number of Threads Per PSD, as the reference. */
#define V9X_GEN8_PS_MAX_THREADS (62ul << 23)

/* One command: header | (dwords - 2), then the payload. */
static void v9x_gen8_cmd(struct v9x_hsw_batch *batch, v9x_u32 header,
                         const v9x_u32 *payload, v9x_u32 count)
{
    v9x_u32 index;

    if (batch->overflow || batch->used + count + 1ul > batch->capacity) {
        batch->overflow = 1u;
        return;
    }
    batch->dw[batch->used++] = header | ((count + 1ul) - 2ul);
    for (index = 0ul; index < count; ++index) {
        batch->dw[batch->used++] = payload != 0 ? payload[index] : 0ul;
    }
}

/* A one-dword command, which has no length field (PIPELINE_SELECT,
 * 3DSTATE_VF_STATISTICS). */
static void v9x_gen8_single(struct v9x_hsw_batch *batch, v9x_u32 value)
{
    if (batch->overflow || batch->used + 1ul > batch->capacity) {
        batch->overflow = 1u;
        return;
    }
    batch->dw[batch->used++] = value;
}

/* A command with one payload dword. */
static void v9x_gen8_cmd1(struct v9x_hsw_batch *batch, v9x_u32 header,
                          v9x_u32 value)
{
    v9x_gen8_cmd(batch, header, &value, 1ul);
}

/* A command whose payload is count zero dwords. */
static void v9x_gen8_zero(struct v9x_hsw_batch *batch, v9x_u32 header,
                          v9x_u32 count)
{
    v9x_gen8_cmd(batch, header, 0, count);
}

v9x_status v9x_intel_gen8_surface_2d(v9x_u32 out[16], v9x_u16 format,
                                     v9x_u16 width, v9x_u16 height,
                                     v9x_u32 pitch, v9x_u32 address,
                                     v9x_u8 levels, v9x_u8 render)
{
    v9x_u32 index;

    if (out == 0 || width == 0u || height == 0u || width > 16384u ||
        height > 16384u || pitch == 0ul || pitch > 0x40000ul ||
        format > 0x1ffu || levels == 0u || levels > 15u ||
        (render && levels != 1u)) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    for (index = 0ul; index < 16ul; ++index) {
        out[index] = 0ul;
    }
    /* DW0: 31:29 type 2D, 26:18 format, 17:16 VALIGN_4, 15:14 HALIGN_4,
     * 13:12 LINEAR, 8 render cache read-write (the reference's, for a
     * target). */
    out[0] = (1ul << 29) | ((v9x_u32)format << 18) | (1ul << 16) |
             (1ul << 14) | (render ? (1ul << 8) : 0ul);
    out[1] = V9X_GEN8_MOCS << 24;                      /* DW1 30:24 */
    out[2] = ((v9x_u32)(height - 1u) << 16) | (v9x_u32)(width - 1u);
    out[3] = pitch - 1ul;                              /* DW3 17:0 */
    out[5] = (v9x_u32)(levels - 1u);                   /* DW5 3:0 MIP Count */
    out[7] = V9X_GEN8_CHANNEL_SELECTS;
    out[8] = address;                                  /* DW8-9 */
    return V9X_STATUS_OK;
}

v9x_status v9x_intel_gen8_sampler(v9x_u32 out[4], v9x_u8 min_filter,
                                  v9x_u8 mag_filter, v9x_u8 mip_filter,
                                  v9x_u8 coordinate_mode, v9x_u8 levels,
                                  v9x_u32 border)
{
    v9x_u32 mode;

    if (out == 0 || min_filter > 1u || mag_filter > 1u ||
        (mip_filter != V9X_GEN8_MIP_NONE &&
         mip_filter != V9X_GEN8_MIP_NEAREST &&
         mip_filter != V9X_GEN8_MIP_LINEAR) ||
        coordinate_mode > V9X_GEN8_TC_CLAMP_BORDER || levels == 0u ||
        levels > 15u || (border & 0x3ful) != 0ul || border > 0xfffffful) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    /* DW0: 21:20 mip, 19:17 mag, 16:14 min; LOD bias 0, base level 0. */
    out[0] = ((v9x_u32)mip_filter << 20) | ((v9x_u32)mag_filter << 17) |
             ((v9x_u32)min_filter << 14);
    /* DW1: 19:8 Max LOD (u4.8), min LOD 0. */
    out[1] = ((v9x_u32)(levels - 1u) << 8) << 8;
    /* DW2: 23:6 border colour pointer. */
    out[2] = border;
    /* DW3: 8:6 X, 5:3 Y, 2:0 Z, and the min/mag rounding enables 18:13
     * that linear filtering wants (Mesa sets them for any linear filter). */
    mode = (v9x_u32)coordinate_mode;
    out[3] = (mode << 6) | (mode << 3) | mode;
    if (min_filter == V9X_GEN8_FILTER_LINEAR) {
        out[3] |= (1ul << 17) | (1ul << 15) | (1ul << 13);
    }
    if (mag_filter == V9X_GEN8_FILTER_LINEAR) {
        out[3] |= (1ul << 18) | (1ul << 16) | (1ul << 14);
    }
    return V9X_STATUS_OK;
}

/* Intel PRM 3DSTATE_CHROMA_KEY: RGB channels narrower than eight bits
 * expand by MSB replication, not zero fill. DirectDraw keys exclude alpha. */
v9x_status v9x_intel_gen8_color_key(v9x_u32 out[2], v9x_u16 format,
                                    v9x_u32 key)
{
    v9x_u32 r;
    v9x_u32 g;
    v9x_u32 b;

    if (out == 0) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    if (format == V9X_GEN8_FMT_B5G6R5_UNORM) {
        r = (key >> 11) & 31ul;
        g = (key >> 5) & 63ul;
        b = key & 31ul;
        r = (r << 3) | (r >> 2);
        g = (g << 2) | (g >> 4);
        b = (b << 3) | (b >> 2);
    } else if (format == V9X_GEN8_FMT_B5G5R5A1_UNORM ||
               format == V9X_GEN8_FMT_B5G5R5X1_UNORM) {
        r = (key >> 10) & 31ul;
        g = (key >> 5) & 31ul;
        b = key & 31ul;
        r = (r << 3) | (r >> 2);
        g = (g << 3) | (g >> 2);
        b = (b << 3) | (b >> 2);
    } else if (format == V9X_GEN8_FMT_B4G4R4A4_UNORM) {
        r = ((key >> 8) & 15ul) * 17ul;
        g = ((key >> 4) & 15ul) * 17ul;
        b = (key & 15ul) * 17ul;
    } else if (format == V9X_GEN8_FMT_B8G8R8A8_UNORM ||
               format == V9X_GEN8_FMT_B8G8R8X8_UNORM) {
        r = (key >> 16) & 255ul;
        g = (key >> 8) & 255ul;
        b = key & 255ul;
    } else {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    out[0] = (r << 16) | (g << 8) | b;
    out[1] = out[0] | 0xff000000ul;
    return V9X_STATUS_OK;
}

v9x_status v9x_intel_gen8_depth_band(v9x_u16 *out, const v9x_u16 *in,
                                     v9x_u32 pitch, int to_linear)
{
    v9x_u32 x;
    v9x_u32 y;
    v9x_u32 tiled;
    v9x_u32 linear;

    if (out == 0 || in == 0 || out == in || pitch == 0ul ||
        (pitch & 127ul) != 0ul || pitch > 4096ul) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    /* Y tile: 128 bytes x 32 rows, eight column-major 16-byte strips.
     * The byte address's bits 3:0 are x, 8:4 y, 11:9 the strip. */
    for (y = 0ul; y < 32ul; ++y) {
        for (x = 0ul; x < pitch / 2ul; ++x) {
            linear = y * (pitch / 2ul) + x;
            tiled = (x >> 6) * 2048ul + ((x & 56ul) << 5) +
                     y * 8ul + (x & 7ul);
            if (to_linear) {
                out[linear] = in[tiled];
            } else {
                out[tiled] = in[linear];
            }
        }
    }
    return V9X_STATUS_OK;
}

v9x_status v9x_intel_gen8_blend(v9x_u32 out[3],
                                const struct v9x_gen8_blend *blend)
{
    if (out == 0 || blend == 0 || blend->src > 0x1fu || blend->dst > 0x1fu ||
        blend->alpha_func > 7u || blend->write_disable > 0xfu) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    /* BLEND_STATE DW0: 27 alpha test enable, 26:24 function. */
    out[0] = 0ul;
    if (blend->alpha_test) {
        out[0] = (1ul << 27) | ((v9x_u32)blend->alpha_func << 24);
    }
    /* BLEND_STATE_ENTRY DW0: 31 enable, 30:26 source, 25:21 destination,
     * 20:18 colour function, 17:13 source alpha, 12:8 destination alpha,
     * 7:5 alpha function, 3:0 write disables. The reference's ONE/ZERO
     * when blending is off. */
    if (blend->enable) {
        out[1] = (1ul << 31) | ((v9x_u32)blend->src << 26) |
                 ((v9x_u32)blend->dst << 21) | ((v9x_u32)blend->src << 13) |
                 ((v9x_u32)blend->dst << 8);
    } else {
        out[1] = ((v9x_u32)V9X_GEN8_BLEND_ONE << 26) |
                 ((v9x_u32)V9X_GEN8_BLEND_ZERO << 21);
    }
    out[1] |= (v9x_u32)blend->write_disable;
    /* DW1: 1 pre-blend clamp, as the reference. */
    out[2] = 1ul << 1;
    return V9X_STATUS_OK;
}

v9x_status v9x_intel_gen8_cc(v9x_u32 out[6], v9x_u8 alpha_ref)
{
    v9x_u32 index;

    if (out == 0) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    for (index = 0ul; index < 6ul; ++index) {
        out[index] = 0ul;
    }
    /* DW0 0 Alpha Test Format UNORM8; DW1 the reference value. */
    out[1] = (v9x_u32)alpha_ref;
    return V9X_STATUS_OK;
}

void v9x_intel_gen8_viewports(v9x_u32 cc[2], v9x_u32 sf_clip[16])
{
    v9x_u32 index;

    /* CC_VIEWPORT: -1e35 and 1e35, as the reference. */
    cc[0] = 0xf99a130cul;
    cc[1] = 0x799a130cul;
    for (index = 0ul; index < 16ul; ++index) {
        sf_clip[index] = 0ul;
    }
    /* The guard band dwords 8-11: 0, 1.0, 0, 1.0. */
    sf_clip[9] = 0x3f800000ul;
    sf_clip[11] = 0x3f800000ul;
}

/* VERTEX_ELEMENT_STATE: DW0 31:26 buffer, 25 valid, 24:16 format, 11:0
 * offset; DW1 components 0-3 at 30:28, 26:24, 22:20, 18:16. */
static void v9x_gen8_element(v9x_u32 *at, v9x_u16 format, v9x_u16 offset,
                             v9x_u32 c0, v9x_u32 c1, v9x_u32 c2, v9x_u32 c3)
{
    at[0] = (1ul << 25) | ((v9x_u32)format << 16) | (v9x_u32)offset;
    at[1] = (c0 << 28) | (c1 << 24) | (c2 << 20) | (c3 << 16);
}

v9x_status v9x_intel_gen8_draw(struct v9x_hsw_batch *batch,
                               const struct v9x_gen8_draw *draw)
{
    v9x_u32 p[16];
    v9x_u32 index;
    v9x_u32 depth_flags;
    v9x_u32 cull;
    v9x_u16 stride;

    if (batch == 0 || draw == 0 || (draw->state_base & 0xffful) != 0ul ||
        (draw->kernel_base & 0xffful) != 0ul || draw->state_bytes == 0ul ||
        (draw->state_bytes & 0xffful) != 0ul || draw->kernel_bytes == 0ul ||
        (draw->kernel_bytes & 0xffful) != 0ul ||
        (draw->kernel & 0x3ful) != 0ul ||
        (draw->binding_table & 0x1ful) != 0ul ||
        (draw->blend & 0x3ful) != 0ul || (draw->cc & 0x3ful) != 0ul ||
        (draw->sampler & 0x1ful) != 0ul ||
        (draw->cc_viewport & 0x1ful) != 0ul ||
        (draw->sf_clip_viewport & 0x3ful) != 0ul ||
        draw->binding_entries == 0u || draw->samplers > 4u ||
        draw->vertex_count == 0ul || draw->vertex_count % 3ul != 0ul ||
        (draw->vertices & 3ul) != 0ul || draw->width == 0u ||
        draw->height == 0u || draw->x1 < draw->x0 || draw->y1 < draw->y0 ||
        draw->x1 >= draw->width || draw->y1 >= draw->height ||
        draw->cull > V9X_GEN8_CULL_CCW || draw->fragment.src > 0x1fu ||
        draw->fragment.dst > 0x1fu || draw->fragment.alpha_func > 7u ||
        (draw->depth != 0ul &&
         ((draw->depth & 0xffful) != 0ul || draw->depth_pitch == 0ul ||
          (draw->depth_pitch & 0x7ful) != 0ul ||
          (draw->depth_format != V9X_GEN8_DEPTH_D16_UNORM &&
           draw->depth_format != V9X_GEN8_DEPTH_D24_UNORM_X8 &&
           draw->depth_format != V9X_GEN8_DEPTH_D32_FLOAT) ||
          draw->depth_func > 7u))) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    stride = draw->uv1 ? V9X_GEN8_TL2_VERTEX_BYTES : V9X_GEN8_TL_VERTEX_BYTES;

    v9x_gen8_single(batch, V9X_GEN8_PIPELINE_SELECT_3D);
    v9x_gen8_single(batch, V9X_GEN8_VF_STATISTICS | 1ul);   /* enable */
    v9x_gen8_zero(batch, V9X_GEN8_STATE_SIP, 2ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_PUSH_ALLOC_VS, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_PUSH_ALLOC_HS, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_PUSH_ALLOC_DS, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_PUSH_ALLOC_GS, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_PUSH_ALLOC_PS, 0ul);

    /* STATE_BASE_ADDRESS: general 0, stateless MOCS 1 (the reference's),
     * surface and dynamic state at the slot, instruction at the kernels;
     * each base and bound with its modify enable. */
    for (index = 0ul; index < 15ul; ++index) {
        p[index] = 0ul;
    }
    p[0] = 1ul;
    p[2] = 1ul;
    p[3] = draw->state_base | 1ul;
    p[5] = draw->state_base | 1ul;
    p[9] = draw->kernel_base | 1ul;
    p[11] = 0xfffff000ul | 1ul;
    p[12] = draw->state_bytes | 1ul;
    p[13] = 0xfffff000ul | 1ul;
    p[14] = draw->kernel_bytes | 1ul;
    v9x_gen8_cmd(batch, V9X_GEN8_STATE_BASE_ADDRESS, p, 15ul);

    v9x_gen8_cmd1(batch, V9X_GEN8_VIEWPORT_PTRS_CC, draw->cc_viewport);
    v9x_gen8_cmd1(batch, V9X_GEN8_VIEWPORT_PTRS_SF_CLIP,
                  draw->sf_clip_viewport);
    /* 64 VS URB entries of 2 x 64 bytes from 16 KB (the reference's): the
     * header, position and four attributes are 96 bytes. */
    v9x_gen8_cmd1(batch, V9X_GEN8_URB_VS, (2ul << 25) | (1ul << 16) | 64ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_URB_GS, 2ul << 25);
    v9x_gen8_cmd1(batch, V9X_GEN8_URB_HS, 2ul << 25);
    v9x_gen8_cmd1(batch, V9X_GEN8_URB_DS, 2ul << 25);
    v9x_gen8_cmd1(batch, V9X_GEN8_BLEND_STATE_PTRS, draw->blend | 1ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_CC_STATE_PTRS, draw->cc | 1ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_MULTISAMPLE, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_SAMPLE_MASK, 1ul);
    v9x_gen8_zero(batch, V9X_GEN8_WM_HZ_OP, 4ul);
    v9x_gen8_zero(batch, V9X_GEN8_CONSTANT_HS, 10ul);
    v9x_gen8_zero(batch, V9X_GEN8_HS, 8ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_BT_PTRS_HS, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_SAMPLER_PTRS_HS, 0ul);
    v9x_gen8_zero(batch, V9X_GEN8_TE, 3ul);
    v9x_gen8_zero(batch, V9X_GEN8_CONSTANT_GS, 10ul);
    v9x_gen8_zero(batch, V9X_GEN8_GS, 9ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_BT_PTRS_GS, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_SAMPLER_PTRS_GS, 0ul);
    v9x_gen8_zero(batch, V9X_GEN8_CONSTANT_DS, 10ul);
    v9x_gen8_zero(batch, V9X_GEN8_DS, 8ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_BT_PTRS_DS, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_SAMPLER_PTRS_DS, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_BT_PTRS_VS, 0ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_SAMPLER_PTRS_VS, 0ul);
    v9x_gen8_zero(batch, V9X_GEN8_CONSTANT_VS, 10ul);
    v9x_gen8_zero(batch, V9X_GEN8_VS, 8ul);
    v9x_gen8_zero(batch, V9X_GEN8_STREAMOUT, 4ul);
    /* CLIP: statistics (DW1 10, the reference's); DW2 Clip Enable 31,
     * Clip Mode ACCEPT_ALL 15:13 and Perspective Divide Disable 9, the
     * Haswell engine's V9X_HSW_CLIP_SCREEN_DW2 at the same Gen8 positions:
     * with the divide on the unit divides x and y by the rhw Direct3D puts
     * in w even with clipping off (measured on the i5-4570). The reference
     * left DW2 zero, its w being 1. */
    p[0] = 1ul << 10;
    p[1] = (1ul << 31) | (4ul << 13) | (1ul << 9);
    p[2] = 0ul;
    v9x_gen8_cmd(batch, V9X_GEN8_CLIP, p, 3ul);
    /* SBE DW1: 29/28 force read length/offset, 27:22 outputs, 15:11
     * length (256-bit units: four attributes), 10:5 offset (past the
     * header and position). DW3: constant interpolation, attributes 0
     * and 1 for flat shading. */
    p[0] = (1ul << 29) | (1ul << 28) |
           ((v9x_u32)V9X_GEN8_PS_ATTRIBUTES << 22) | (2ul << 11) |
           (1ul << 5);
    p[1] = 0ul;
    p[2] = draw->flat ? 3ul : 0ul;
    v9x_gen8_cmd(batch, V9X_GEN8_SBE, p, 3ul);
    v9x_gen8_zero(batch, V9X_GEN8_SBE_SWIZ, 10ul);
    /* RASTER DW1: 21 front winding CCW, 17:16 cull mode (NONE 1, BACK
     * 3) - the Haswell engine's mapping of Direct3D's cull. */
    if (draw->cull == V9X_GEN8_CULL_CW) {
        cull = (1ul << 21) | (3ul << 16);
    } else if (draw->cull == V9X_GEN8_CULL_CCW) {
        cull = 3ul << 16;
    } else {
        cull = (1ul << 21) | (1ul << 16);
    }
    p[0] = cull;
    p[1] = 0ul;
    p[2] = 0ul;
    p[3] = 0ul;
    v9x_gen8_cmd(batch, V9X_GEN8_RASTER, p, 4ul);
    v9x_gen8_zero(batch, V9X_GEN8_SF, 3ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_BT_PTRS_PS, draw->binding_table);
    v9x_gen8_cmd1(batch, V9X_GEN8_SAMPLER_PTRS_PS, draw->sampler);
    /* WM DW1: 31 statistics, 16:11 BIM_PERSPECTIVE_PIXEL. */
    v9x_gen8_cmd1(batch, V9X_GEN8_WM, (1ul << 31) | (1ul << 11));
    /* The sampler uses entry 0, KILL_ON_ANY_MATCH. Reset the pipelined
     * enable on every batch so a following unkeyed draw cannot inherit it. */
    if (draw->color_key) {
        p[0] = 0ul;
        p[1] = draw->color_key_low;
        p[2] = draw->color_key_high;
        v9x_gen8_cmd(batch, V9X_GEN8_CHROMA_KEY, p, 3ul);
    }
    v9x_gen8_cmd1(batch, V9X_GEN8_WM_CHROMAKEY,
                  draw->color_key ? (1ul << 31) : 0ul);
    v9x_gen8_zero(batch, V9X_GEN8_CONSTANT_PS, 10ul);
    /* PS: DW1-2 kernel 0; DW3 25:18 binding entries, 29:27 samplers in
     * fours; DW6 31:23 threads, 0 SIMD8 dispatch; DW7 22:16 setup GRF. */
    for (index = 0ul; index < 11ul; ++index) {
        p[index] = 0ul;
    }
    p[0] = draw->kernel;
    p[2] = ((v9x_u32)draw->binding_entries << 18) |
           ((v9x_u32)(draw->samplers != 0u ? 1u : 0u) << 27);
    p[5] = V9X_GEN8_PS_MAX_THREADS | 1ul;
    p[6] = (v9x_u32)V9X_GEN8_PS_SETUP_GRF << 16;
    v9x_gen8_cmd(batch, V9X_GEN8_PS, p, 11ul);
    /* PS_BLEND DW1: 30 writeable RT, 29 blend, 28:24/23:19 alpha factors,
     * 18:14/13:9 colour factors, 8 alpha test - BLEND_STATE's again. */
    p[0] = 1ul << 30;
    if (draw->fragment.enable) {
        p[0] |= (1ul << 29) | ((v9x_u32)draw->fragment.src << 24) |
                ((v9x_u32)draw->fragment.dst << 19) |
                ((v9x_u32)draw->fragment.src << 14) |
                ((v9x_u32)draw->fragment.dst << 9);
    }
    if (draw->fragment.alpha_test) {
        p[0] |= 1ul << 8;
    }
    v9x_gen8_cmd1(batch, V9X_GEN8_PS_BLEND, p[0]);
    /* PS_EXTRA DW1: 31 valid, 8 attributes, 28 kills pixel (alpha test). */
    v9x_gen8_cmd1(batch, V9X_GEN8_PS_EXTRA,
                  (1ul << 31) | (1ul << 8) |
                        ((draw->fragment.alpha_test || draw->color_key)
                             ? (1ul << 28) : 0ul));
    v9x_gen8_cmd1(batch, V9X_GEN8_SCISSOR_PTRS, 0ul);
    /* WM_DEPTH_STENCIL DW1: 0 write, 1 test, 7:5 function. */
    depth_flags = 0ul;
    if (draw->depth != 0ul) {
        depth_flags = (draw->depth_write ? 1ul : 0ul) |
                      (draw->depth_test ? 2ul : 0ul) |
                      ((v9x_u32)draw->depth_func << 5);
    }
    p[0] = depth_flags;
    p[1] = 0ul;
    v9x_gen8_cmd(batch, V9X_GEN8_WM_DEPTH_STENCIL, p, 2ul);
    /* DEPTH_BUFFER: DW1 31:29 type, 28 write, 20:18 format, 17:0 pitch;
     * DW2-3 address; DW4 31:18 height, 17:4 width; DW5 6:0 MOCS. A NULL
     * surface (type 7, D32_FLOAT) when there is none, as Mesa emits. */
    for (index = 0ul; index < 7ul; ++index) {
        p[index] = 0ul;
    }
    if (draw->depth != 0ul) {
        p[0] = (1ul << 29) | (draw->depth_write ? (1ul << 28) : 0ul) |
               ((v9x_u32)draw->depth_format << 18) |
               (draw->depth_pitch - 1ul);
        p[1] = draw->depth;
        p[3] = ((v9x_u32)(draw->height - 1u) << 18) |
               ((v9x_u32)(draw->width - 1u) << 4);
        p[4] = V9X_GEN8_MOCS;
    } else {
        p[0] = (7ul << 29) | ((v9x_u32)V9X_GEN8_DEPTH_D32_FLOAT << 18);
    }
    v9x_gen8_cmd(batch, V9X_GEN8_DEPTH_BUFFER, p, 7ul);
    v9x_gen8_zero(batch, V9X_GEN8_HIER_DEPTH_BUFFER, 4ul);
    v9x_gen8_zero(batch, V9X_GEN8_STENCIL_BUFFER, 4ul);
    p[0] = 0ul;
    p[1] = 1ul;
    v9x_gen8_cmd(batch, V9X_GEN8_CLEAR_PARAMS, p, 2ul);
    p[0] = ((v9x_u32)draw->y0 << 16) | (v9x_u32)draw->x0;
    p[1] = ((v9x_u32)draw->y1 << 16) | (v9x_u32)draw->x1;
    p[2] = 0ul;
    v9x_gen8_cmd(batch, V9X_GEN8_DRAWING_RECTANGLE, p, 3ul);
    /* VERTEX_BUFFER_STATE: DW0 31:26 index 0, 14 address modify, 11:0
     * pitch; DW1-2 address; DW3 size. */
    p[0] = (1ul << 14) | (v9x_u32)stride;
    p[1] = draw->vertices;
    p[2] = 0ul;
    p[3] = draw->vertex_count * (v9x_u32)stride;
    v9x_gen8_cmd(batch, V9X_GEN8_VERTEX_BUFFERS, p, 4ul);
    /* The header, the position (sx sy sz rhw), diffuse, specular, two
     * coordinate pairs. */
    v9x_gen8_element(p, V9X_GEN8_FMT_R32G32B32A32_FLOAT, 0u,
                     V9X_GEN8_VFCOMP_STORE_0, V9X_GEN8_VFCOMP_STORE_0,
                     V9X_GEN8_VFCOMP_STORE_0, V9X_GEN8_VFCOMP_STORE_0);
    v9x_gen8_element(p + 2, V9X_GEN8_FMT_R32G32B32A32_FLOAT, 0u,
                     V9X_GEN8_VFCOMP_STORE_SRC, V9X_GEN8_VFCOMP_STORE_SRC,
                     V9X_GEN8_VFCOMP_STORE_SRC, V9X_GEN8_VFCOMP_STORE_SRC);
    v9x_gen8_element(p + 4, V9X_GEN8_FMT_B8G8R8A8_UNORM, 16u,
                     V9X_GEN8_VFCOMP_STORE_SRC, V9X_GEN8_VFCOMP_STORE_SRC,
                     V9X_GEN8_VFCOMP_STORE_SRC, V9X_GEN8_VFCOMP_STORE_SRC);
    v9x_gen8_element(p + 6, V9X_GEN8_FMT_B8G8R8A8_UNORM, 20u,
                     V9X_GEN8_VFCOMP_STORE_SRC, V9X_GEN8_VFCOMP_STORE_SRC,
                     V9X_GEN8_VFCOMP_STORE_SRC, V9X_GEN8_VFCOMP_STORE_SRC);
    v9x_gen8_element(p + 8, V9X_GEN8_FMT_R32G32_FLOAT, 24u,
                     V9X_GEN8_VFCOMP_STORE_SRC, V9X_GEN8_VFCOMP_STORE_SRC,
                     V9X_GEN8_VFCOMP_STORE_0, V9X_GEN8_VFCOMP_STORE_1_FP);
    v9x_gen8_element(p + 10, V9X_GEN8_FMT_R32G32_FLOAT,
                     draw->uv1 ? V9X_GEN8_TL_VERTEX_BYTES : 24u,
                     V9X_GEN8_VFCOMP_STORE_SRC, V9X_GEN8_VFCOMP_STORE_SRC,
                     V9X_GEN8_VFCOMP_STORE_0, V9X_GEN8_VFCOMP_STORE_1_FP);
    v9x_gen8_cmd(batch, V9X_GEN8_VERTEX_ELEMENTS, p, 12ul);
    v9x_gen8_cmd1(batch, V9X_GEN8_VF_TOPOLOGY, V9X_GEN8_PRIM_TRILIST);
    v9x_gen8_zero(batch, V9X_GEN8_VF_INSTANCING, 2ul);
    /* 3DPRIMITIVE: sequential, vertex count, start 0, one instance. */
    p[0] = 0ul;
    p[1] = draw->vertex_count;
    p[2] = 0ul;
    p[3] = 1ul;
    p[4] = 0ul;
    p[5] = 0ul;
    v9x_gen8_cmd(batch, V9X_GEN8_3DPRIMITIVE, p, 6ul);
    if (!batch->overflow && batch->used < batch->capacity) {
        batch->dw[batch->used++] = V9X_GEN8_MI_BATCH_BUFFER_END;
        if ((batch->used & 1ul) != 0ul && batch->used < batch->capacity) {
            batch->dw[batch->used++] = 0ul;
        }
    } else {
        batch->overflow = 1u;
    }
    return batch->overflow ? V9X_STATUS_INVALID_ARGUMENT : V9X_STATUS_OK;
}

/*
 * A 2D mip tree as the Gen8 sampler finds it: Mesa's brw_miptree_layout_2d
 * rule (level 1 to the right of level 2's column, every other level below
 * the one before), with i = j = 4 - the HALIGN_4 and VALIGN_4 that
 * v9x_intel_gen8_surface_2d encodes. Haswell's tree (hsw_3d.c) is the same
 * rule with j = 2; Gen8's RENDER_SURFACE_STATE has no VALIGN_2 (genxml
 * gen80.xml: VALIGN_4, _8, _16), so that tree would not match. The pitch
 * is aligned to 64 bytes as Haswell's.
 */
v9x_status v9x_intel_gen8_miptree(v9x_u16 width, v9x_u16 height,
                                  v9x_u8 levels, v9x_u8 bytes_per_texel,
                                  struct v9x_hsw_miptree *tree)
{
    v9x_u32 w = (v9x_u32)width;
    v9x_u32 h = (v9x_u32)height;
    v9x_u32 x = 0ul;
    v9x_u32 y = 0ul;
    v9x_u32 total_width;
    v9x_u32 longest;
    v9x_u32 reachable = 1ul;
    v9x_u32 image_height;
    v9x_u32 bottom = 0ul;
    v9x_u32 level;

    if (tree == 0 || width == 0u || height == 0u || levels == 0u ||
        levels > V9X_HSW_MIP_LEVELS_MAX || bytes_per_texel == 0u) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    longest = w > h ? w : h;
    while ((longest >> reachable) != 0ul) {
        ++reachable;
    }
    if ((v9x_u32)levels > reachable) {
        return V9X_STATUS_INVALID_ARGUMENT;
    }
    total_width = w;
    if (levels > 1u) {
        v9x_u32 w1 = w > 1ul ? w >> 1 : 1ul;
        v9x_u32 w2 = w1 > 1ul ? w1 >> 1 : 1ul;
        v9x_u32 pair = (w1 + 3ul) & ~3ul;

        if (levels > 2u) {
            pair += (w2 + 3ul) & ~3ul;
        }
        if (pair > total_width) {
            total_width = pair;
        }
    }
    tree->pitch = (total_width * (v9x_u32)bytes_per_texel + 63ul) & ~63ul;
    for (level = 0ul; level < (v9x_u32)levels; ++level) {
        tree->level_offset[level] =
            y * tree->pitch + x * (v9x_u32)bytes_per_texel;
        image_height = (h + 3ul) & ~3ul;
        if (y + image_height > bottom) {
            bottom = y + image_height;
        }
        if (level == 1ul) {
            x += (w + 3ul) & ~3ul;
        } else {
            y += image_height;
        }
        w = w > 1ul ? w >> 1 : 1ul;
        h = h > 1ul ? h >> 1 : 1ul;
    }
    tree->rows = bottom;
    return V9X_STATUS_OK;
}
