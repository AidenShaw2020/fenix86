#include <stdio.h>

#include "velocity9x/intel_gen8_3d.h"
#include "velocity9x/gen8_batch_template.h"

static unsigned int failures = 0u;

#define CHECK(expression) do { \
    if (!(expression)) { \
        printf("FAIL %s:%u: %s\n", __FILE__, (unsigned int)__LINE__, #expression); \
        ++failures; \
    } \
} while (0)

/*
 * The reference is the batch wyseDOS's WGPUTEST drew pixel-exact on the
 * Wyse 3040's Cherryview GPU (work\wgpu\ref\refbatch.txt in the wyseDOS
 * tree): its command headers in order, length fields included, and its
 * state blocks. The builders must emit the same commands in the same order;
 * 3DSTATE_VERTEX_ELEMENTS has six elements here (Direct3D's TL vertex)
 * against the reference's four. WM_CHROMAKEY explicitly disables sampler
 * killing on unkeyed draws, in addition to the reference's commands.
 */
static const v9x_u32 v9x_reference_headers[] = {
    0x69040000ul, 0x680b0001ul, 0x61020001ul, 0x79120000ul, 0x79130000ul, 0x79140000ul,
    0x79150000ul, 0x79160000ul, 0x6101000eul, 0x78230000ul, 0x78210000ul, 0x78300000ul,
    0x78330000ul, 0x78310000ul, 0x78320000ul, 0x78240000ul, 0x780e0000ul, 0x780d0000ul,
    0x78180000ul, 0x78520003ul, 0x78190009ul, 0x781b0007ul, 0x78270000ul, 0x782c0000ul,
    0x781c0002ul, 0x78160009ul, 0x78110008ul, 0x78290000ul, 0x782e0000ul, 0x781a0009ul,
    0x781d0007ul, 0x78280000ul, 0x782d0000ul, 0x78260000ul, 0x782b0000ul, 0x78150009ul,
    0x78100007ul, 0x781e0003ul, 0x78120002ul, 0x781f0002ul, 0x78510009ul, 0x78500003ul,
    0x78130002ul, 0x782a0000ul, 0x782f0000ul, 0x78140000ul, 0x784c0000ul, 0x78170009ul, 0x7820000aul,
    0x784d0000ul, 0x784f0000ul, 0x780f0000ul, 0x784e0001ul, 0x78050006ul, 0x78070003ul,
    0x78060003ul, 0x78040001ul, 0x79000002ul, 0x78080003ul, 0x7809000bul, 0x784b0000ul,
    0x78490001ul, 0x7b000005ul, 0x05000000ul
};
#define V9X_REFERENCE_COMMANDS \
    (sizeof(v9x_reference_headers) / sizeof(v9x_reference_headers[0]))

static v9x_u32 v9x_dw[2048];

static void v9x_base_draw(struct v9x_gen8_draw *draw)
{
    unsigned char *bytes = (unsigned char *)draw;
    unsigned int index;

    for (index = 0u; index < sizeof(*draw); ++index) {
        bytes[index] = 0u;
    }
    draw->state_base = 0x10000000ul;
    draw->state_bytes = 0x10000ul;
    draw->kernel_base = 0x20000000ul;
    draw->kernel_bytes = 0x1000ul;
    draw->kernel = 0x40ul;
    draw->binding_table = 0x4000ul;
    draw->binding_entries = 2u;
    draw->samplers = 1u;
    draw->sampler = 0x4220ul;
    draw->blend = 0x4100ul;
    draw->cc = 0x4140ul;
    draw->cc_viewport = 0x4180ul;
    draw->sf_clip_viewport = 0x41c0ul;
    draw->vertices = 0x10008000ul;
    draw->vertex_count = 6ul;
    draw->width = 640u;
    draw->height = 480u;
    draw->x1 = 639u;
    draw->y1 = 479u;
}

/* Index of each command header in the batch, by walking the lengths. */
static unsigned int v9x_walk(const v9x_u32 *dw, v9x_u32 used,
                             v9x_u32 *at, unsigned int max)
{
    v9x_u32 index = 0ul;
    unsigned int count = 0u;

    while (index < used && count < max) {
        at[count++] = index;
        if (dw[index] == 0x05000000ul) {
            break;
        }
        if (dw[index] == 0x69040000ul || dw[index] == 0x680b0001ul) {
            index += 1ul;
        } else {
            index += (dw[index] & 0xfful) + 2ul;
        }
    }
    return count;
}

/* The header of command n in the reference order. */
static v9x_u32 v9x_find(const v9x_u32 *at, unsigned int count, v9x_u32 header)
{
    unsigned int index;

    for (index = 0u; index < count; ++index) {
        if ((v9x_dw[at[index]] & 0xffff0000ul) == (header & 0xffff0000ul)) {
            return at[index];
        }
    }
    return 0xfffffffful;
}

static void test_sequence(void)
{
    struct v9x_gen8_draw draw;
    struct v9x_hsw_batch batch;
    v9x_u32 at[128];
    unsigned int count;
    unsigned int index;
    int same = 1;

    v9x_base_draw(&draw);
    v9x_intel_hsw_batch_init(&batch, v9x_dw, 2048ul);
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_OK);
    CHECK(batch.overflow == 0u && (batch.used & 1ul) == 0ul);
    count = v9x_walk(v9x_dw, batch.used, at, 128u);
    CHECK(count == V9X_REFERENCE_COMMANDS);
    for (index = 0u; index < count && index < V9X_REFERENCE_COMMANDS; ++index) {
        if (v9x_dw[at[index]] != v9x_reference_headers[index]) {
            printf("  command %u: %08lx, reference %08lx\n", index,
                   (unsigned long)v9x_dw[at[index]],
                   (unsigned long)v9x_reference_headers[index]);
            same = 0;
        }
    }
    CHECK(same);
    index = (unsigned int)v9x_find(at, count, 0x784c0000ul);
    CHECK(index != 0xfffffffful && v9x_dw[index + 1u] == 0ul);

    /* A batch that does not fit is refused whole. */
    v9x_intel_hsw_batch_init(&batch, v9x_dw, 100ul);
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_INVALID_ARGUMENT);
}

static void test_fields(void)
{
    struct v9x_gen8_draw draw;
    struct v9x_hsw_batch batch;
    v9x_u32 at[128];
    unsigned int count;
    v9x_u32 i;

    v9x_base_draw(&draw);
    draw.flat = 1u;
    draw.cull = V9X_GEN8_CULL_CW;
    draw.uv1 = 1u;
    draw.x0 = 10u;
    draw.y0 = 20u;
    draw.x1 = 300u;
    draw.y1 = 200u;
    draw.fragment.enable = 1u;
    draw.fragment.src = V9X_GEN8_BLEND_SRC_ALPHA;
    draw.fragment.dst = V9X_GEN8_BLEND_INV_SRC_ALPHA;
    draw.fragment.alpha_test = 1u;
    draw.fragment.alpha_func = V9X_GEN8_CMP_GREATER;
    draw.depth = 0x00400000ul;
    draw.depth_pitch = 1280ul;
    draw.depth_format = V9X_GEN8_DEPTH_D16_UNORM;
    draw.depth_test = 1u;
    draw.depth_write = 1u;
    draw.depth_func = V9X_GEN8_CMP_LEQUAL;
    v9x_intel_hsw_batch_init(&batch, v9x_dw, 2048ul);
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_OK);
    count = v9x_walk(v9x_dw, batch.used, at, 128u);

    /* STATE_BASE_ADDRESS: surface, dynamic, instruction and the bounds. */
    i = v9x_find(at, count, 0x61010000ul);
    CHECK(v9x_dw[i + 4] == 0x10000001ul && v9x_dw[i + 6] == 0x10000001ul &&
          v9x_dw[i + 10] == 0x20000001ul && v9x_dw[i + 13] == 0x00010001ul &&
          v9x_dw[i + 15] == 0x00001001ul);
    /* CLIP: statistics; enabled, ACCEPT_ALL, no perspective divide (rhw
     * is in w). */
    i = v9x_find(at, count, 0x78120000ul);
    CHECK(v9x_dw[i + 1] == 0x400ul && v9x_dw[i + 2] == 0x80008200ul);
    /* SBE: four outputs, two 256-bit units from 1; diffuse and specular
     * constant. */
    i = v9x_find(at, count, 0x781f0000ul);
    CHECK(v9x_dw[i + 1] == 0x31001020ul && v9x_dw[i + 3] == 3ul);
    /* RASTER: front CCW, cull back - the Haswell mapping of D3DCULL_CW. */
    i = v9x_find(at, count, 0x78500000ul);
    CHECK(v9x_dw[i + 1] == 0x00230000ul);
    /* PS: kernel, two entries and one sampler group, SIMD8 with 63
     * threads, setup data from GRF 4. */
    i = v9x_find(at, count, 0x78200000ul);
    CHECK(v9x_dw[i + 1] == 0x40ul && v9x_dw[i + 3] == 0x08080000ul &&
          v9x_dw[i + 6] == 0x1f000001ul && v9x_dw[i + 7] == 0x00040000ul);
    /* PS_BLEND: writeable, blend, SRC_ALPHA / INV_SRC_ALPHA for colour and
     * alpha, alpha test. PS_EXTRA: valid, attributes, kills pixel. */
    i = v9x_find(at, count, 0x784d0000ul);
    CHECK(v9x_dw[i + 1] == ((1ul << 30) | (1ul << 29) | (3ul << 24) |
                            (0x13ul << 19) | (3ul << 14) | (0x13ul << 9) |
                            (1ul << 8)));
    i = v9x_find(at, count, 0x784f0000ul);
    CHECK(v9x_dw[i + 1] == 0x90000100ul);
    /* Depth: test and write, LEQUAL (4) at 7:5; the buffer 2D, written,
     * D16 (5) at 20:18, pitch - 1, address, 479/639, MOCS. */
    i = v9x_find(at, count, 0x784e0000ul);
    CHECK(v9x_dw[i + 1] == 0x83ul);
    i = v9x_find(at, count, 0x78050000ul);
    CHECK(v9x_dw[i + 1] == ((1ul << 29) | (1ul << 28) | (5ul << 18) | 1279ul) &&
          v9x_dw[i + 2] == 0x00400000ul && v9x_dw[i + 3] == 0ul &&
          v9x_dw[i + 4] == ((479ul << 18) | (639ul << 4)) &&
          v9x_dw[i + 5] == 0x78ul);
    /* Drawing rectangle: the scissor. */
    i = v9x_find(at, count, 0x79000000ul);
    CHECK(v9x_dw[i + 1] == ((20ul << 16) | 10ul) &&
          v9x_dw[i + 2] == ((200ul << 16) | 300ul));
    /* Vertex buffer: 40-byte pitch with the address modify bit, six
     * vertices; elements: header, position, the colours at 16 and 20, the
     * pairs at 24 and 32. */
    i = v9x_find(at, count, 0x78080000ul);
    CHECK(v9x_dw[i + 1] == 0x00004028ul && v9x_dw[i + 2] == 0x10008000ul &&
          v9x_dw[i + 4] == 240ul);
    i = v9x_find(at, count, 0x78090000ul);
    CHECK(v9x_dw[i + 1] == 0x02000000ul && v9x_dw[i + 2] == 0x22220000ul &&
          v9x_dw[i + 3] == 0x02000000ul && v9x_dw[i + 4] == 0x11110000ul &&
          v9x_dw[i + 5] == 0x02c00010ul && v9x_dw[i + 7] == 0x02c00014ul &&
          v9x_dw[i + 9] == 0x02850018ul && v9x_dw[i + 10] == 0x11230000ul &&
          v9x_dw[i + 11] == 0x02850020ul);
    i = v9x_find(at, count, 0x7b000000ul);
    CHECK(v9x_dw[i + 1] == 0ul && v9x_dw[i + 2] == 6ul &&
          v9x_dw[i + 4] == 1ul);

    /* Without a depth buffer: a NULL surface and no test. */
    draw.depth = 0ul;
    v9x_intel_hsw_batch_init(&batch, v9x_dw, 2048ul);
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_OK);
    count = v9x_walk(v9x_dw, batch.used, at, 128u);
    i = v9x_find(at, count, 0x78050000ul);
    CHECK(v9x_dw[i + 1] == 0xe0040000ul);
    i = v9x_find(at, count, 0x784e0000ul);
    CHECK(v9x_dw[i + 1] == 0ul);

    /* Refusals: an unaligned kernel, a non-list count, a scissor past the
     * target, a depth pitch that is not whole tiles. */
    v9x_base_draw(&draw);
    draw.kernel = 0x44ul;
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_INVALID_ARGUMENT);
    v9x_base_draw(&draw);
    draw.vertex_count = 4ul;
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_INVALID_ARGUMENT);
    v9x_base_draw(&draw);
    draw.x1 = 640u;
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_INVALID_ARGUMENT);
    v9x_base_draw(&draw);
    draw.depth = 0x00400000ul;
    draw.depth_pitch = 1000ul;
    draw.depth_format = V9X_GEN8_DEPTH_D16_UNORM;
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_INVALID_ARGUMENT);
}

/* State blocks against the reference's, where they describe the same. */
static void test_state_blocks(void)
{
    struct v9x_gen8_blend blend;
    v9x_u32 surface[16];
    v9x_u32 block[6];
    v9x_u32 sf_clip[16];
    v9x_u32 sampler[4];

    /* The reference's render target: B5G6R5 640x480, pitch 1280. */
    CHECK(v9x_intel_gen8_surface_2d(surface, V9X_GEN8_FMT_B5G6R5_UNORM, 640u,
                                    480u, 1280ul, 0x30000000ul, 1u, 1u) ==
          V9X_STATUS_OK);
    CHECK(surface[0] == 0x24014100ul && surface[1] == 0x78000000ul &&
          surface[2] == 0x01df027ful && surface[3] == 0x000004fful &&
          surface[5] == 0ul && surface[7] == 0x09770000ul &&
          surface[8] == 0x30000000ul && surface[9] == 0ul);
    /* A texture: no render-cache bit, the mip count. */
    CHECK(v9x_intel_gen8_surface_2d(surface, V9X_GEN8_FMT_B8G8R8A8_UNORM, 64u,
                                    64u, 256ul, 0x00100000ul, 7u, 0u) ==
          V9X_STATUS_OK);
    CHECK(surface[0] == 0x23014000ul && surface[5] == 6ul);
    CHECK(v9x_intel_gen8_surface_2d(surface, V9X_GEN8_FMT_B8G8R8A8_UNORM, 64u,
                                    64u, 256ul, 0ul, 2u, 1u) ==
          V9X_STATUS_INVALID_ARGUMENT);

    /* The reference's blend: off, ONE/ZERO, pre-blend clamp. */
    blend.enable = 0u;
    blend.src = 0u;
    blend.dst = 0u;
    blend.alpha_test = 0u;
    blend.alpha_func = 0u;
    blend.write_disable = 0u;
    CHECK(v9x_intel_gen8_blend(block, &blend) == V9X_STATUS_OK);
    CHECK(block[0] == 0ul && block[1] == 0x06200000ul && block[2] == 2ul);
    blend.enable = 1u;
    blend.src = V9X_GEN8_BLEND_SRC_ALPHA;
    blend.dst = V9X_GEN8_BLEND_INV_SRC_ALPHA;
    blend.alpha_test = 1u;
    blend.alpha_func = V9X_GEN8_CMP_GEQUAL;
    blend.write_disable = 8u;
    CHECK(v9x_intel_gen8_blend(block, &blend) == V9X_STATUS_OK);
    CHECK(block[0] == 0x0f000000ul &&
          block[1] == ((1ul << 31) | (3ul << 26) | (0x13ul << 21) |
                       (3ul << 13) | (0x13ul << 8) | 8ul));

    CHECK(v9x_intel_gen8_cc(block, 0x80u) == V9X_STATUS_OK);
    CHECK(block[0] == 0ul && block[1] == 0x80ul && block[5] == 0ul);

    v9x_intel_gen8_viewports(block, sf_clip);
    CHECK(block[0] == 0xf99a130cul && block[1] == 0x799a130cul);
    CHECK(sf_clip[8] == 0ul && sf_clip[9] == 0x3f800000ul &&
          sf_clip[10] == 0ul && sf_clip[11] == 0x3f800000ul);

    /* Bilinear, mip nearest, wrap, 7 levels, border at 0x4240. */
    CHECK(v9x_intel_gen8_sampler(sampler, V9X_GEN8_FILTER_LINEAR,
                                 V9X_GEN8_FILTER_LINEAR, V9X_GEN8_MIP_NEAREST,
                                 V9X_GEN8_TC_WRAP, 7u, 0x4240ul) ==
          V9X_STATUS_OK);
    CHECK(sampler[0] == ((1ul << 20) | (1ul << 17) | (1ul << 14)) &&
          sampler[1] == (6ul << 16) && sampler[2] == 0x4240ul &&
          sampler[3] == 0x0007e000ul);
    CHECK(v9x_intel_gen8_sampler(sampler, V9X_GEN8_FILTER_NEAREST,
                                 V9X_GEN8_FILTER_NEAREST, V9X_GEN8_MIP_NONE,
                                 V9X_GEN8_TC_CLAMP, 1u, 0ul) == V9X_STATUS_OK);
    CHECK(sampler[0] == 0ul && sampler[1] == 0ul &&
          sampler[3] == ((2ul << 6) | (2ul << 3) | 2ul));
}

/* 64 x 64 at 16 bpp, seven levels, laid out by hand with i = j = 4:
 * level 0 at (0,0), 1 at (0,64), 2 at (32,64), then down 16, 8, 4, 4. */
static void test_miptree(void)
{
    struct v9x_hsw_miptree tree;
    static const v9x_u32 offsets[7] = {
        0ul, 8192ul, 8256ul, 10304ul, 11328ul, 11840ul, 12352ul
    };
    unsigned int level;
    int same = 1;

    CHECK(v9x_intel_gen8_miptree(64u, 64u, 7u, 2u, &tree) == V9X_STATUS_OK);
    CHECK(tree.pitch == 128ul && tree.rows == 100ul);
    for (level = 0u; level < 7u; ++level) {
        if (tree.level_offset[level] != offsets[level]) {
            same = 0;
        }
    }
    CHECK(same);
    /* One level is the surface itself; more levels than halvings refused. */
    CHECK(v9x_intel_gen8_miptree(64u, 64u, 1u, 2u, &tree) == V9X_STATUS_OK);
    CHECK(tree.pitch == 128ul && tree.rows == 64ul);
    CHECK(v9x_intel_gen8_miptree(64u, 64u, 8u, 2u, &tree) ==
          V9X_STATUS_INVALID_ARGUMENT);
    /* 256 x 32 at 32 bpp: level 1 and 2 side by side are narrower. */
    CHECK(v9x_intel_gen8_miptree(256u, 32u, 4u, 4u, &tree) == V9X_STATUS_OK);
    CHECK(tree.pitch == 1024ul && tree.level_offset[1] == 32ul * 1024ul &&
          tree.level_offset[2] == 32ul * 1024ul + 128ul * 4ul &&
          tree.level_offset[3] == 40ul * 1024ul + 128ul * 4ul);
}

static v9x_u16 v9x_depth_linear[65536];
static v9x_u16 v9x_depth_tiled[65536];
static v9x_u16 v9x_depth_roundtrip[65536];

static void test_depth_band(void)
{
    static const v9x_u32 pitches[] = { 128ul, 256ul, 1280ul, 4096ul };
    unsigned int p;
    v9x_u32 i;
    v9x_u32 words;
    int same;

    for (p = 0u; p < 4u; ++p) {
        words = pitches[p] * 16ul;
        for (i = 0ul; i < words; ++i) {
            v9x_depth_linear[i] = (v9x_u16)i;
        }
        CHECK(v9x_intel_gen8_depth_band(v9x_depth_tiled, v9x_depth_linear,
                                         pitches[p], 0) == V9X_STATUS_OK);
        /* First tile, interior strip boundary, last row and next tile:
         * independently computed byte addresses from the Y-tile bit layout. */
        CHECK(v9x_depth_tiled[8] == pitches[p] / 2ul);
        CHECK(v9x_depth_tiled[256] == 8u);
        CHECK(v9x_depth_tiled[2047] ==
              (v9x_u16)(31ul * pitches[p] / 2ul + 63ul));
        if (pitches[p] > 128ul) {
            CHECK(v9x_depth_tiled[2048] == 64u);
        }
        CHECK(v9x_intel_gen8_depth_band(v9x_depth_roundtrip, v9x_depth_tiled,
                                         pitches[p], 1) == V9X_STATUS_OK);
        same = 1;
        for (i = 0ul; i < words; ++i) {
            if (v9x_depth_roundtrip[i] != v9x_depth_linear[i]) {
                same = 0;
            }
        }
        CHECK(same);
    }
    CHECK(v9x_intel_gen8_depth_band(v9x_depth_tiled, v9x_depth_linear,
                                     127ul, 0) == V9X_STATUS_INVALID_ARGUMENT);
    CHECK(v9x_intel_gen8_depth_band(v9x_depth_tiled, v9x_depth_tiled,
                                     128ul, 0) == V9X_STATUS_INVALID_ARGUMENT);
}

static void test_color_key(void)
{
    struct v9x_gen8_draw draw;
    struct v9x_hsw_batch batch;
    v9x_u32 at[128];
    v9x_u32 key[2];
    v9x_u32 i;
    unsigned int count;

    CHECK(v9x_intel_gen8_color_key(key, V9X_GEN8_FMT_B5G6R5_UNORM,
                                    0xf81ful) == V9X_STATUS_OK);
    CHECK(key[0] == 0x00ff00fful && key[1] == 0xffff00fful);
    /* Midpoints expose zero-fill instead of MSB replication. */
    CHECK(v9x_intel_gen8_color_key(key, V9X_GEN8_FMT_B5G6R5_UNORM,
                                    0x8410ul) == V9X_STATUS_OK);
    CHECK(key[0] == 0x00848284ul && key[1] == 0xff848284ul);
    CHECK(v9x_intel_gen8_color_key(key, V9X_GEN8_FMT_B5G5R5A1_UNORM,
                                    0xfc1ful) == V9X_STATUS_OK);
    CHECK(key[0] == 0x00ff00fful && key[1] == 0xffff00fful);
    CHECK(v9x_intel_gen8_color_key(key, V9X_GEN8_FMT_B4G4R4A4_UNORM,
                                    0x8123ul) == V9X_STATUS_OK);
    CHECK(key[0] == 0x00112233ul && key[1] == 0xff112233ul);
    CHECK(v9x_intel_gen8_color_key(key, V9X_GEN8_FMT_B8G8R8A8_UNORM,
                                    0x80123456ul) == V9X_STATUS_OK);
    CHECK(key[0] == 0x00123456ul && key[1] == 0xff123456ul);
    CHECK(v9x_intel_gen8_color_key(key, V9X_GEN8_FMT_R32G32_FLOAT,
                                    0ul) == V9X_STATUS_INVALID_ARGUMENT);

    v9x_base_draw(&draw);
    draw.color_key = 1u;
    draw.color_key_low = 0x00ff00fful;
    draw.color_key_high = 0xffff00fful;
    v9x_intel_hsw_batch_init(&batch, v9x_dw, 2048ul);
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_OK);
    count = v9x_walk(v9x_dw, batch.used, at, 128u);
    i = v9x_find(at, count, 0x79040000ul);
    CHECK(i != 0xfffffffful);
    if (i != 0xfffffffful) {
        CHECK(v9x_dw[i] == 0x79040002ul && v9x_dw[i + 1] == 0ul &&
              v9x_dw[i + 2] == 0x00ff00fful &&
              v9x_dw[i + 3] == 0xffff00fful);
    }
    i = v9x_find(at, count, 0x784c0000ul);
    CHECK(i != 0xfffffffful && v9x_dw[i + 1] == 0x80000000ul);
    /* Reusing the builder after a keyed draw must disable key killing. */
    draw.color_key = 0u;
    v9x_intel_hsw_batch_init(&batch, v9x_dw, 2048ul);
    CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_OK);
    count = v9x_walk(v9x_dw, batch.used, at, 128u);
    CHECK(v9x_find(at, count, 0x79040000ul) == 0xfffffffful);
    i = v9x_find(at, count, 0x784c0000ul);
    CHECK(i != 0xfffffffful && v9x_dw[i + 1] == 0ul);
}

static void test_batch_template(void)
{
    struct v9x_gen8_draw draw, relocated;
    struct v9x_hsw_batch batch, reference;
    struct v9x_gen8_batch_layout layout, bad;
    v9x_u32 copy[512], expected[512], key[37], other[37];
    v9x_u32 original[512], variant, i, saved, attempt, end_at;
    int same;

    for (variant = 0ul; variant < 256ul; ++variant) {
        v9x_base_draw(&draw);
        draw.uv1 = (v9x_u8)(variant & 1ul);
        draw.flat = (v9x_u8)((variant >> 1) & 1ul);
        draw.cull = (v9x_u8)((variant >> 2) % 3ul);
        draw.color_key = (v9x_u8)((variant >> 4) & 1ul);
        /* Opcode-valued payloads must never be mistaken for headers. */
        draw.color_key_low = 0x6101000eul;
        draw.color_key_high = 0x78080003ul;
        draw.fragment.enable = (v9x_u8)((variant >> 5) & 1ul);
        draw.fragment.src = 2u;
        draw.fragment.dst = 3u;
        draw.fragment.alpha_test = (v9x_u8)((variant >> 6) & 1ul);
        draw.fragment.alpha_func = 4u;
        if ((variant & 128ul) != 0ul) {
            draw.depth = 0x30000000ul;
            draw.depth_pitch = 1280ul;
            draw.depth_format = V9X_GEN8_DEPTH_D16_UNORM;
            draw.depth_test = draw.depth_write = 1u;
            draw.depth_func = 3u;
        }
        v9x_intel_hsw_batch_init(&batch, copy, 512ul);
        CHECK(v9x_intel_gen8_draw(&batch, &draw) == V9X_STATUS_OK);
        CHECK(v9x_gen8_batch_layout(copy, batch.used, &layout));
        relocated = draw;
        relocated.state_base += (variant + 1ul) * 0x40000ul;
        relocated.vertices = 0x78080000ul;
        relocated.vertex_count = (variant + 1ul) * 3ul;
        key[36] = other[36] = 0xfeedbeeful;
        v9x_gen8_batch_key(key, &draw);
        v9x_gen8_batch_key(other, &relocated);
        for (i = 0ul; i < 37ul; ++i) {
            CHECK(key[i] == other[i]);
        }
        CHECK(key[36] == 0xfeedbeeful);
        for (attempt = 0ul; attempt < 4ul; ++attempt) {
            relocated.state_base += 0x40000ul;
            relocated.vertices += 4096ul;
            relocated.vertex_count += 3ul;
            CHECK(v9x_gen8_batch_relocate(copy, batch.used, &relocated, &layout));
            v9x_intel_hsw_batch_init(&reference, expected, 512ul);
            CHECK(v9x_intel_gen8_draw(&reference, &relocated) == V9X_STATUS_OK);
            same = batch.used == reference.used;
            for (i = 0ul; i < reference.used; ++i) {
                if (copy[i] != expected[i]) { same = 0; }
            }
            CHECK(same);
        }
        for (i = 0ul; i < batch.used; ++i) { original[i] = copy[i]; }
        saved = copy[0];
        CHECK(!v9x_gen8_batch_layout(copy, batch.used - 2ul, &bad));
        CHECK(bad.used == 0ul);
        copy[layout.sba] = 0x6100000eul;
        CHECK(!v9x_gen8_batch_layout(copy, batch.used, &bad));
        copy[layout.sba] = original[layout.sba];
        copy[layout.vb] = 0x6101000eul;
        CHECK(!v9x_gen8_batch_layout(copy, batch.used, &bad));
        copy[layout.vb] = original[layout.vb];
        end_at = batch.used - 1ul;
        if (copy[end_at] == 0ul) { --end_at; }
        copy[end_at] = 0ul;
        CHECK(!v9x_gen8_batch_layout(copy, batch.used, &bad));
        copy[end_at] = original[end_at];
        CHECK(!v9x_gen8_batch_relocate(copy, batch.used - 2ul, &relocated, &layout));
        CHECK(copy[0] == saved);
        bad = layout; bad.sba = 0xfffffffful;
        CHECK(!v9x_gen8_batch_relocate(copy, batch.used, &relocated, &bad));
        bad = layout; bad.vb = batch.used - 4ul;
        CHECK(!v9x_gen8_batch_relocate(copy, batch.used, &relocated, &bad));
        bad = layout; bad.primitive = batch.used - 6ul;
        CHECK(!v9x_gen8_batch_relocate(copy, batch.used, &relocated, &bad));
        ++relocated.state_base;
        CHECK(!v9x_gen8_batch_relocate(copy, batch.used, &relocated, &layout));
        --relocated.state_base;
        ++relocated.vertices;
        CHECK(!v9x_gen8_batch_relocate(copy, batch.used, &relocated, &layout));
        --relocated.vertices;
        relocated.vertex_count = 2ul;
        CHECK(!v9x_gen8_batch_relocate(copy, batch.used, &relocated, &layout));
        relocated.vertex_count = 0ul;
        CHECK(!v9x_gen8_batch_relocate(copy, batch.used, &relocated, &layout));
        for (i = 0ul; i < batch.used; ++i) { CHECK(copy[i] == original[i]); }
        relocated.vertex_count = 3ul;
        copy[layout.vb] ^= 1ul;
        original[layout.vb] = copy[layout.vb];
        CHECK(!v9x_gen8_batch_relocate(copy, batch.used, &relocated, &layout));
        for (i = 0ul; i < batch.used; ++i) { CHECK(copy[i] == original[i]); }
    }
}

unsigned int v9x_run_intel_gen8_3d_tests(void)
{
    failures = 0u;
    test_miptree();
    test_sequence();
    test_fields();
    test_state_blocks();
    test_color_key();
    test_depth_band();
    test_batch_template();
    return failures;
}
