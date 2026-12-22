/*
 * The Voodoo2 GPU back end (pc/voodoo2_gpu.c) against the CPU renderer: the
 * same random triangles in many modes, once drawn by the 86Box core, once by
 * the generated Gen8 pixel shaders on the simulator (gen8_sim.c), and the
 * whole frame buffer compared. Exact where the shader repeats the core's
 * integer arithmetic; perspective textures (float S/T/W, GPU math) within a
 * small fraction of pixels.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../pc/voodoo2.h"
#include "../../pc/voodoo2_gpu.h"
#include "../../pc/voodoo/voodoo_port.h"
#include <86box/vid_voodoo_common.h>
#include <86box/vid_voodoo_regs.h>
#include <86box/vid_voodoo_render.h>
#include "../../pc/voodoo2_gpu_test.h"
#include "gen8_sim.h"
#include "gen4_v2_sim.h"

#define ENTRY_ELEMS V2G_DECODED_TEXTURE_ELEMENTS
#define DATA_DWORDS (1u << 20)

static uint64_t test_time_us;

uint64_t time_us_64(void) { return test_time_us; }

#ifdef _WIN32
__declspec(dllimport) void *__stdcall VirtualAlloc(void *address, size_t size, unsigned long type, unsigned long protect);
__declspec(dllimport) int __stdcall VirtualFree(void *address, size_t size, unsigned long type);
void *voodoo2_platform_alloc_exec(size_t size) { return VirtualAlloc(NULL, size, 0x3000, 0x40); }
void voodoo2_platform_free_exec(void *pointer, size_t size) { (void)size; VirtualFree(pointer, 0, 0x8000); }
#endif

/* ---- the simulated GPU ---- */

typedef struct {
    voodoo_t *dev;
    uint32_t data[DATA_DWORDS];
    unsigned used, allocation_limit;
    const uint8_t *tables;
    unsigned table_bytes;
    const V2gDraw *draw;
    uint8_t *private_fb;
    uint16_t *fragment_results;
    V2gDrawStatus isolated_status;
    unsigned isolated_calls, texture_updates;
    bool corrupt_qualification, wrong_texel;
    unsigned texture_words[2];
    uint64_t threads, draws, written;
    bool failed;
} Host;

static Host host;

static uint32_t *host_alloc(void *ctx, unsigned dwords, unsigned align, uint32_t *index)
{
    Host *h = ctx;
    unsigned at = (h->used + align - 1) / align * align;
    const unsigned limit = h->allocation_limit ? h->allocation_limit : DATA_DWORDS;
    if (at + dwords > limit) return NULL;
    h->used = at + dwords;
    *index = at;
    return h->data + at;
}

static uint32_t host_tex_index(void *ctx, unsigned tmu, unsigned entry)
{
    (void)ctx;
    return (tmu * TEX_CACHE_MAX + entry) * ENTRY_ELEMS;
}

static void host_finish(void *ctx) { ((Host *)ctx)->used = 0; }

static uint8_t *host_framebuffer(Host *host)
{
    return host->private_fb ? host->private_fb : host->dev->fb_mem;
}

static uint32_t element(Host *h, unsigned bt, int32_t index, uint32_t out[4])
{
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    if (index < 0) return 0;
    uint32_t i = (uint32_t)index;
    switch (bt) {
    case V2G_BT_FB:
        if (i < (h->dev->fb_mask + 1) / 2) out[0] = ((uint16_t *)host_framebuffer(h))[i];
        break;
    case V2G_BT_TEX: {
        uint32_t entry = i / ENTRY_ELEMS, at = i % ENTRY_ELEMS;
        if (entry < 2*TEX_CACHE_MAX && at >= h->texture_words[entry/TEX_CACHE_MAX]) return 0;
        if (h->wrong_texel) at = 0;
        if (entry < 2 * TEX_CACHE_MAX) out[0] = h->dev->texture_cache[entry / TEX_CACHE_MAX][entry % TEX_CACHE_MAX].data[at];
        break;
    }
    case V2G_BT_TABLES:
        if (i < h->table_bytes) out[0] = h->tables[i];
        break;
    case V2G_BT_DATA:
        if (i < h->used) out[0] = h->data[i];
        break;
    case V2G_BT_DATA4:
        if (i * 4 + 3 < h->used) memcpy(out, h->data + i * 4, 16);
        break;
    default:
        h->failed = true;
        printf("ld from binding table entry %u\n", bt);
    }
    return out[0];
}

static uint32_t reg32(Gen8Thread *t, unsigned reg, unsigned channel)
{
    uint32_t v;
    memcpy(&v, &t->grf[reg + channel / 8][(channel % 8) * 4], 4);
    return v;
}

static void host_send(void *ctx, Gen8Thread *t, unsigned sfid, uint32_t desc, unsigned src, unsigned dst,
                      uint16_t mask)
{
    Host *h = ctx;
    unsigned bt = desc & 0xff;
    if (sfid == GEN8_SFID_SAMPLER) {
        if (((desc >> 12) & 0x1f) != 7 || ((desc >> 17) & 3) != 2 || ((desc >> 25) & 0xf) != 4 ||
            ((desc >> 20) & 0x1f) != 8 || (desc & (1u << 19))) {
            snprintf(t->error, sizeof t->error, "unexpected sampler message %08x", desc);
            return;
        }
        for (unsigned e = 0; e < 16; e++) {
            if (!((mask >> e) & 1)) continue;
            uint32_t out[4];
            element(h, bt, (int32_t)reg32(t, src, e), out);
            for (unsigned c = 0; c < 4; c++) memcpy(&t->grf[dst + 2 * c + e / 8][(e % 8) * 4], &out[c], 4);
        }
        return;
    }
    if (sfid == GEN8_SFID_RENDER) {
        if (((desc >> 14) & 0xf) != 12 || !(desc & (1u << 19)) || ((desc >> 25) & 0xf) != 10 || ((desc >> 8) & 7)) {
            snprintf(t->error, sizeof t->error, "unexpected render message %08x", desc);
            return;
        }
        uint16_t pixels;
        memcpy(&pixels, &t->grf[src + 1][28], 2);
        const V2gDraw *d = h->draw;
        const bool fragment = bt == V2G_BT_FRAGMENT && d->fragment_spans && h->fragment_results;
        uint32_t base = 0;
        if (bt == V2G_BT_COLOR) base = d->draw_offset;
        else if (bt == V2G_BT_AUX) base = d->aux_offset;
        else if (!fragment) { snprintf(t->error, sizeof t->error, "render target %u", bt); return; }
        uint8_t *target = fragment ? (uint8_t *)h->fragment_results : host_framebuffer(h);
        for (unsigned e = 0; e < 16; e++) {
            if (!((mask >> e) & (pixels >> e) & 1)) continue;
            uint32_t xy;
            memcpy(&xy, &t->grf[src + 1][8 + (e / 4) * 4], 4);
            unsigned x = (xy & 0xffff) + (e & 1), y = (xy >> 16) + ((e >> 1) & 1);
            if (y >= d->rows || x >= d->row_width / 2) { snprintf(t->error, sizeof t->error, "write outside the target"); return; }
            uint32_t v = reg32(t, src + 2, e);
            uint32_t offset = base + y * d->row_width + x * 2;
            uint16_t px = (uint16_t)v;
            if (bt == V2G_BT_COLOR) h->written++;
            memcpy(target + offset, &px, 2);
        }
        return;
    }
    snprintf(t->error, sizeof t->error, "message to sfid %u", sfid);
}

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static int rnd_range(int lo, int hi) { return lo + (int)(rnd() % (uint32_t)(hi - lo + 1)); }

static bool host_draw(void *ctx, const V2gDraw *d)
{
    Host *h = ctx;
    h->draw = d;
    h->draws++;
    int qx0 = d->x0 & ~1, qy0 = d->y0 & ~1;
    int qw = (d->x1 - qx0) / 2 + 1, qh = (d->y1 - qy0) / 2 + 1;
    int quads = qw * qh;
    for (unsigned u=0; u<2; ++u)
        h->texture_words[u] = test_gm965 ? d->texture_words[u] : ENTRY_ELEMS;
    static Gen8Inst decoded[3200];
    const Gen8Inst *shader = (const Gen8Inst *)d->code;
    unsigned instructions = d->code_bytes / 16;
    if (test_gm965) {
        instructions = decode_v4(shader, instructions, decoded);
        shader = decoded;
    }
    for (int first = 0; first < quads; first += 4) {
        Gen8Thread t;
        for (unsigned i = 0; i < sizeof t.grf; i++) (&t.grf[0][0])[i] = (uint8_t)rnd();
        t.flag[0] = (uint16_t)rnd();
        t.flag[1] = (uint16_t)rnd();
        uint16_t mask = 0;
        for (int k = 0; k < 4; k++) {
            int q = first + k;
            uint32_t xy = 0;
            if (q < quads) {
                int qx = qx0 + (q % qw) * 2, qy = qy0 + (q / qw) * 2;
                xy = (uint32_t)qx | (uint32_t)qy << 16;
                for (int j = 0; j < 4; j++) {
                    int x = qx + (j & 1), y = qy + (j >> 1);
                    if (x >= d->x0 && x <= d->x1 && y >= d->y0 && y <= d->y1) mask |= (uint16_t)(1u << (k * 4 + j));
                }
            }
            memcpy(&t.grf[1][8 + k * 4], &xy, 4);
        }
        uint32_t m32 = mask;
        memcpy(&t.grf[1][28], &m32, 4);
        if (test_gm965) {
            /* Keep unused scalars random so a missing dependency is observable. */
            for (unsigned j=0; j<V2G_RECORD_DWORDS+2; ++j) {
                if (!(d->constants[j/32] & (1u << (j%32)))) continue;
                uint32_t v = j < V2G_RECORD_DWORDS ? d->record[j] : 0;
                memcpy(&t.grf[6+j/8][4*(j%8)], &v, 4);
            }
        } else memcpy(&t.grf[6][0], d->record, V2G_RECORD_DWORDS * 4);
        t.exec_mask = mask;
        if (!mask) continue;
        h->threads++;
        static bool traced;
        if (getenv("V2TRACE") && !traced) {
            int tx = 0, ty = 0;
            sscanf(getenv("V2TRACE"), "%d,%d", &tx, &ty);
            for (int k = 0; k < 4; k++) {
                uint32_t xy;
                memcpy(&xy, &t.grf[1][8 + k * 4], 4);
                if ((int)(xy & 0xffff) == (tx & ~1) && (int)(xy >> 16) == (ty & ~1)) {
                    traced = true;
                    gen8_sim_trace = 1 + k * 4 + (tx & 1) + (ty & 1) * 2;
                    printf("trace: subspan %d lane %d\n", k, gen8_sim_trace - 1);
                }
            }
        }
        bool ran = gen8_sim_run(&t, shader, instructions, host_send, h);
        gen8_sim_trace = 0;
        if (!ran) {
            printf("simulator: %s (kernel %u, %u instructions)\n", t.error, d->key_id, d->code_bytes / 16);
            h->failed = true;
            return true;
        }
    }
    if (getenv("V2DEBUG")) {
        uint64_t expected = 0;
        for (uint32_t y = d->record[2]; (int32_t)y < (int32_t)d->record[3]; y++) {
            uint32_t span = h->data[d->record[4] + y - d->record[2]];
            if ((span & 0xffff) <= (span >> 16)) expected += (span >> 16) - (span & 0xffff) + 1;
        }
        printf("draw %llu: rect %d,%d-%d,%d lines %d..%d, span pixels %llu, colour writes %llu\n",
               (unsigned long long)h->draws, d->x0, d->y0, d->x1, d->y1, (int)d->record[2], (int)d->record[3],
               (unsigned long long)expected, (unsigned long long)h->written);
    }
    h->written = 0;
    return true;
}

static V2gDrawStatus isolated_draw(void *opaque, const V2gDraw *draw, V2gDrawCounters *counts)
{
    Host *h = opaque;
    h->isolated_calls++;
    if (!draw->no_fragment_rejection || h->isolated_status == V2G_DRAW_DECLINED)
        return V2G_DRAW_DECLINED;
    uint32_t bytes = h->dev->fb_mask + 1;
    assert(voodoo2_gpu_copy_targets(draw, h->private_fb, h->dev->fb_mem, bytes));
    if (h->isolated_status == V2G_DRAW_FAILED) {
        /* Model a GPU that modified both private planes but never fenced. */
        memset(h->private_fb, 0xab, bytes);
        counts->pixels_in = 0x1234;
        return V2G_DRAW_FAILED;
    }
    assert(host_draw(h, draw) && !h->failed);
    assert(voodoo2_gpu_copy_targets(draw, h->dev->fb_mem, h->private_fb, bytes));
    for (uint32_t y = draw->record[2]; y < draw->record[3]; ++y) {
        uint32_t span = h->data[draw->record[4] + y - draw->record[2]];
        if ((span >> 16) >= (span & 0xffff))
            counts->pixels_in += (span >> 16) - (span & 0xffff) + 1;
    }
    counts->pixels_out = counts->pixels_in;
    if (h->corrupt_qualification) h->dev->fb_mem[0] ^= 0xff;
    return V2G_DRAW_COMPLETE;
}

static void count_texture_update(void *opaque, unsigned tmu, unsigned entry,
                                 uint32_t first, uint32_t end)
{
    (void)tmu; (void)entry; (void)first; (void)end;
    ((Host *)opaque)->texture_updates++;
}

static void flat_triangle(Voodoo2State *board, uint32_t fbz_flags)
{
    const uint32_t settings[][2] = {
        {SST_nopCMD, 1}, {SST_fbzColorPath, 0}, {SST_alphaMode, 0},
        {SST_fbzMode, FBZ_RGB_WMASK | FBZ_DEPTH_WMASK | FBZ_DEPTH_ENABLE |
                      (DEPTHOP_ALWAYS << 5) | FBZ_DRAW_BACK | fbz_flags},
        {SST_vertexAx, 8 * 16}, {SST_vertexAy, 8 * 16},
        {SST_vertexBx, 56 * 16}, {SST_vertexBy, 8 * 16},
        {SST_vertexCx, 8 * 16}, {SST_vertexCy, 56 * 16},
        {SST_startR, 255 << 12}, {SST_startA, 0},
        {SST_startZ, 0x1234 << 12}, {SST_triangleCMD, 0},
    };
    for (unsigned i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i)
        assert(voodoo2_write(board, 0xe0000000u + settings[i][0], 4, settings[i][1]));
}

static unsigned delayed_pixels, delayed_draws;

static bool defer_test(void *ctx, const V2gDraw *d, const voodoo_params_t *params)
{
    assert(ctx == &host && params && d->covered_pixels);
    delayed_pixels += d->covered_pixels;
    ++delayed_draws;
    return true;
}

static void drain_test(void *ctx)
{
    Host *h = ctx;
    h->dev->fbiPixelsOut += delayed_pixels;
    delayed_pixels = 0;
}

static void check_deferred_barriers(void)
{
    Voodoo2State *board = voodoo2_gpu_test_board();
    assert(board);
    memset(&host,0,sizeof(host));
    host.dev = voodoo2_device(board);
    host.tables = voodoo2_gpu_tables(&host.table_bytes);
    V2gBackend b = {.ctx=&host,.alloc_data=host_alloc,.tex_index=host_tex_index,
        .finish=host_finish,.draw_isolated=isolated_draw,.fragment_results=true,
        .defer=defer_test,.drain=drain_test};
    V2gState *gpu = voodoo2_gpu_create_gm965(&b);
    assert(gpu && voodoo2_set_gpu(board,gpu) && voodoo2_batched_renderer(board));
    flat_triangle(board,0);
    uint32_t first = delayed_pixels, value;
    assert(first && voodoo2_gpu_pending(gpu) && host.dev->fbiPixelsIn==first);
    assert(voodoo2_write(board,0xe0000000u+SST_triangleCMD,4,0));
    assert(delayed_draws==2 && delayed_pixels==first*2);
    assert(voodoo2_read(board,0xe0000000u+SST_fbiPixelsOut,4,&value));
    assert(value==first*2 && !voodoo2_gpu_pending(gpu) && !delayed_pixels);
    flat_triangle(board,0);
    assert(delayed_pixels && voodoo2_write(board,0xe0000000u+SST_nopCMD,4,1));
    assert(!delayed_pixels && !host.dev->fbiPixelsOut && !voodoo2_gpu_pending(gpu));
    assert(voodoo2_set_gpu(board,NULL));
    voodoo2_gpu_destroy(gpu);
    voodoo2_free(board);
    puts("GM965 deferred coverage, counter read and reset barriers PASS");
}

static void check_isolated_backend(void)
{
    Voodoo2State *board = voodoo2_gpu_test_board();
    assert(board);
    Host *h = &host;
    memset(h, 0, sizeof(*h));
    h->dev = voodoo2_device(board);
    h->tables = voodoo2_gpu_tables(&h->table_bytes);
    uint32_t bytes = h->dev->fb_mask + 1;
    h->private_fb = malloc(bytes);
    uint8_t *expected = malloc(bytes);
    assert(expected && h->private_fb);
    memset(h->dev->fb_mem, 0x31, bytes);
    flat_triangle(board, 0);
    memcpy(expected, h->dev->fb_mem, bytes);
    Voodoo2Stats cpu = voodoo2_stats(board);
    assert(cpu.pixels_in && cpu.pixels_out && cpu.pixels_in == cpu.pixels_out);
    V2gBackend backend = {.ctx=h, .alloc_data=host_alloc, .tex_index=host_tex_index,
                          .finish=host_finish, .texture_written=count_texture_update,
                          .draw_isolated=isolated_draw};
    V2gState *gpu = voodoo2_gpu_create(&backend);
    assert(gpu && voodoo2_set_gpu(board, gpu));

    memset(h->dev->fb_mem, 0x31, bytes);
    h->isolated_status = V2G_DRAW_COMPLETE;
    flat_triangle(board, FBZ_ALPHA_MASK);
    Voodoo2Stats masked = voodoo2_stats(board);
    assert(masked.pixels_in == cpu.pixels_in && masked.pixels_out == 0);
    assert(!masked.chroma_fail && !masked.depth_fail && !masked.alpha_fail);
    assert(voodoo2_gpu_stats(gpu).last_fallback == V2G_WHY_ISOLATED_DECLINE);
    for (uint32_t i = 0; i < bytes; ++i) assert(h->dev->fb_mem[i] == 0x31);
    assert(h->isolated_calls == 1 && !voodoo2_gpu_pending(gpu));
    h->isolated_calls = 0;

    const V2gDrawStatus outcomes[] = {V2G_DRAW_DECLINED, V2G_DRAW_COMPLETE,
                                      V2G_DRAW_FAILED, V2G_DRAW_COMPLETE};
    for (unsigned test = 0; test < sizeof(outcomes) / sizeof(outcomes[0]); ++test) {
        h->isolated_status = outcomes[test];
        memset(h->dev->fb_mem, 0x31, bytes);
        Voodoo2Stats before = voodoo2_stats(board);
        flat_triangle(board, 0);
        Voodoo2Stats actual = voodoo2_stats(board);
        assert(actual.triangles == before.triangles + 1);
        assert(actual.pixels_in == cpu.pixels_in && actual.pixels_out == cpu.pixels_out);
        assert(!memcmp(expected, h->dev->fb_mem, bytes));
        assert(!voodoo2_gpu_pending(gpu) && h->used == 0);
        assert(h->isolated_calls == (test < 3 ? test + 1 : 3));
        unsigned updates = h->texture_updates;
        voodoo2_gpu_texture_decoded(gpu, 0, 0, 0, 1);
        assert(h->texture_updates == updates + (test < 2));
    }
    V2gStats stats = voodoo2_gpu_stats(gpu);
    assert(stats.draws == 1 && stats.cpu_triangles == 4 && stats.last_fallback == V2G_WHY_DEVICE);
    assert(voodoo2_set_gpu(board, NULL));
    voodoo2_gpu_destroy(gpu);
    free(expected);
    free(h->private_fb);
    h->private_fb = NULL;
    voodoo2_free(board);
    puts("Voodoo2 isolated draw: success, partial private write, CPU recovery and sticky failure: PASS");
}

static void check_qualification(void)
{
    Host *h = &host;
    memset(h, 0, sizeof(*h));
    h->dev = calloc(1, sizeof(*h->dev));
    h->private_fb = malloc(V2G_QUALIFICATION_BYTES);
    assert(h->dev && h->private_fb);
    h->dev->fb_mem = malloc(V2G_QUALIFICATION_BYTES);
    h->dev->texture_cache[0][0].data = malloc(ENTRY_ELEMS * sizeof(uint32_t));
    assert(h->dev->fb_mem && h->dev->texture_cache[0][0].data);
    h->dev->fb_mask = V2G_QUALIFICATION_BYTES - 1;
    h->tables = voodoo2_gpu_tables(&h->table_bytes);
    V2gBackend backend = {.ctx=h, .alloc_data=host_alloc, .tex_index=host_tex_index,
                          .finish=host_finish, .draw_isolated=isolated_draw};
    V2gState *gpu = voodoo2_gpu_create(&backend);
    assert(gpu);
    h->isolated_status = V2G_DRAW_COMPLETE;
    assert(voodoo2_gpu_qualify(gpu, h->dev));
    assert(h->isolated_calls == 2);
    h->wrong_texel = true;
    assert(!voodoo2_gpu_qualify(gpu, h->dev));
    assert(h->isolated_calls == 4);
    h->wrong_texel = false;
    h->corrupt_qualification = true;
    assert(!voodoo2_gpu_qualify(gpu, h->dev));
    assert(h->isolated_calls == 5);
    voodoo2_gpu_destroy(gpu);
    free(h->dev->texture_cache[0][0].data);
    free(h->dev->fb_mem);
    free(h->dev);
    free(h->private_fb);
    puts("Voodoo2 first-use qualification: flat and textured shader images, wrong texel and corrupted guard PASS");
}

static V2gDrawStatus inspect_fragments(void *opaque, const V2gDraw *draw, V2gDrawCounters *counts)
{
    Host *h = opaque;
    if (!draw->fragment_spans) return isolated_draw(opaque, draw, counts);
    if (h->private_fb) {
        memset(h->fragment_results, 0, 64 * 32 * sizeof(uint16_t));
        assert(voodoo2_gpu_copy_targets(draw, h->private_fb, h->dev->fb_mem, h->dev->fb_mask + 1));
    }
    assert(!draw->no_fragment_rejection && host_draw(h, draw) && !h->failed);
    const uint32_t bytes = 64 * 32 * sizeof(uint16_t);
    assert(voodoo2_gpu_count_fragments(draw, h->fragment_results, bytes, counts));
    const V2gDrawCounters saved = *counts;
    uint16_t tile[32][67];
    unsigned width = draw->x1-draw->x0+1, height = draw->y1-draw->y0+1;
    assert(width <= 64 && height <= 32);
    memset(tile, 0xee, sizeof(tile));
    for (unsigned y=0; y<height; ++y)
        memcpy(tile[y], h->fragment_results+(y+draw->y0)*64+draw->x0, 2*width);
    unsigned limit = (height-1)*sizeof(tile[0])+2*width;
    V2gDrawCounters local;
    assert(voodoo2_gpu_count_region(draw,&tile[0][0],limit,draw->x0,draw->y0,sizeof(tile[0]),&local));
    assert(!memcmp(&saved,&local,sizeof(local)));
    assert(!voodoo2_gpu_count_region(draw,&tile[0][0],limit-1,draw->x0,draw->y0,sizeof(tile[0]),&local));
    assert(!voodoo2_gpu_count_region(draw,&tile[0][0],limit,draw->x0+1,draw->y0,sizeof(tile[0]),&local));
    assert(!voodoo2_gpu_count_region(draw,&tile[0][0],limit,draw->x0,draw->y0,2*width-2,&local));
    const unsigned row = (unsigned)draw->fragment_first_row;
    uint16_t *inside = &h->fragment_results[row * 64 + 4];
    const unsigned last = (unsigned)(draw->fragment_first_row + 14 * draw->fragment_row_step);
    uint16_t *outside = &h->fragment_results[last * 64 + 18];
    const uint16_t original = *inside;
    *inside = V2G_FRAGMENT_UNCOVERED;
    assert(!voodoo2_gpu_count_fragments(draw, h->fragment_results, bytes, counts));
    *inside = V2G_FRAGMENT_COUNT;
    assert(!voodoo2_gpu_count_fragments(draw, h->fragment_results, bytes, counts));
    *inside = original;
    *outside = V2G_FRAGMENT_WRITTEN;
    assert(!voodoo2_gpu_count_fragments(draw, h->fragment_results, bytes, counts));
    *outside = V2G_FRAGMENT_UNCOVERED;
    assert(!voodoo2_gpu_count_fragments(draw, h->fragment_results, 128, counts));
    assert(!memcmp(&saved, counts, sizeof(saved)));
    if (h->private_fb)
        assert(voodoo2_gpu_copy_targets(draw, h->dev->fb_mem, h->private_fb, h->dev->fb_mask + 1));
    return V2G_DRAW_COMPLETE;
}

static void check_fragment_results(void)
{
    Host *h = &host;
    memset(h, 0, sizeof(*h));
    h->dev = calloc(1, sizeof(*h->dev));
    h->fragment_results = calloc(64 * 32, sizeof(uint16_t));
    assert(h->dev && h->fragment_results);
    h->dev->fb_mem = malloc(V2G_QUALIFICATION_BYTES);
    assert(h->dev->fb_mem);
    h->dev->fb_mask = V2G_QUALIFICATION_BYTES - 1;
    h->dev->v_disp = 32;
    V2gBackend backend = {.ctx=h, .alloc_data=host_alloc, .tex_index=host_tex_index,
                          .finish=host_finish, .draw_isolated=inspect_fragments,
                          .fragment_results=true};
    V2gState *gpu = voodoo2_gpu_create(&backend);
    assert(gpu);
    voodoo_params_t sample = {
        .vertexAx = 4 * 16, .vertexAy = 4 * 16, .vertexBx = 20 * 16, .vertexBy = 4 * 16,
        .vertexCx = 4 * 16, .vertexCy = 20 * 16, .startR = 255u << 12, .startZ = 0x1234u << 12,
        .draw_offset = 0, .aux_offset = 4096, .row_width = 128, .aux_row_width = 128,
    };
    const unsigned base = FBZ_RGB_WMASK | FBZ_DEPTH_WMASK | FBZ_DEPTH_ENABLE;
    const unsigned tests[] = {
        FBZ_CHROMAKEY | FBZ_ALPHA_MASK | (DEPTHOP_NEVER << 5),
        FBZ_CHROMAKEY | FBZ_ALPHA_MASK | (DEPTHOP_ALWAYS << 5),
        FBZ_ALPHA_MASK | (DEPTHOP_ALWAYS << 5),
        (DEPTHOP_ALWAYS << 5),
        (DEPTHOP_ALWAYS << 5),
        (DEPTHOP_ALWAYS << 5) | (1u << 17),
        (DEPTHOP_LESSTHAN << 5),
    };
    sample.chromaKey_r = 255;
    uint16_t *fb = (uint16_t *)h->dev->fb_mem;
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        memset(h->dev->fb_mem, 0x31, V2G_QUALIFICATION_BYTES);
        memset(h->fragment_results, 0, 64 * 32 * sizeof(uint16_t));
        const bool mixed = i == 6;
        if (mixed)
            for (unsigned y = 0; y < 32; ++y)
                for (unsigned x = 0; x < 12; ++x) fb[64 * 32 + y * 64 + x] = 0x0030;
        h->dev->fbiPixelsIn = h->dev->fbiPixelsOut = 0;
        h->dev->fbiZFuncFail = h->dev->fbiChromaFail = h->dev->fbiAFuncFail = 0;
        sample.fbzMode = base | tests[i];
        sample.alphaMode = 1 | (i >= 4 ? 7u << 1 : 0);
        assert(voodoo2_gpu_triangle(gpu, h->dev, &sample));
        assert(h->dev->fbiPixelsIn == 120);
        assert(h->dev->fbiPixelsOut == (mixed ? 28u : i >= 4 ? 120u : 0));
        assert(h->dev->fbiZFuncFail == (mixed ? 92u : i == 0 ? 120u : 0));
        assert(h->dev->fbiChromaFail == (i == 1 ? 120u : 0));
        assert(h->dev->fbiAFuncFail == (i == 3 ? 120u : 0));
        static const uint16_t expected[] = {V2G_FRAGMENT_DEPTH, V2G_FRAGMENT_CHROMA,
            V2G_FRAGMENT_ALPHA_MASK, V2G_FRAGMENT_ALPHA_TEST, V2G_FRAGMENT_WRITTEN, V2G_FRAGMENT_WRITTEN};
        for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 64; ++x) {
                const unsigned logical_y = i == 5 ? 31 - y : y;
                const bool inside = x >= 4 && logical_y >= 4 && x + logical_y <= 22;
                const unsigned pixel = y * 64 + x;
                const bool written = inside && i >= 4 && (!mixed || x >= 12);
                const uint16_t result = mixed ? (written ? V2G_FRAGMENT_WRITTEN : V2G_FRAGMENT_DEPTH) : expected[i];
                assert(h->fragment_results[pixel] == (inside ? result : V2G_FRAGMENT_UNCOVERED));
                assert(fb[pixel] == (written ? 0xf800 : 0x3131));
                const uint16_t old_depth = mixed && x < 12 ? 0x0030 : 0x3131;
                assert(fb[64 * 32 + pixel] == (written ? 0x1234 : old_depth));
            }
    }
    assert(h->draws == 7);
    sample.fbzMode = base | FBZ_ALPHA_ENABLE | (DEPTHOP_ALWAYS << 5);
    sample.alphaMode = 1u | (AFUNC_ALWAYS << 1) | (1u << 4) |
        (AFUNC_ADST_ALPHA << 8) | (AFUNC_AOMDST_ALPHA << 12);
    sample.aux_offset = sample.draw_offset;
    assert(!voodoo2_gpu_triangle(gpu, h->dev, &sample));
    assert(voodoo2_gpu_stats(gpu).last_fallback == V2G_WHY_RANGE);
    sample.aux_offset = 4096;
    sample.aux_row_width = 256;
    assert(!voodoo2_gpu_triangle(gpu, h->dev, &sample));
    assert(voodoo2_gpu_stats(gpu).last_fallback == V2G_WHY_RANGE);
    assert(h->draws == 7);
    h->private_fb = malloc(V2G_QUALIFICATION_BYTES);
    h->dev->texture_cache[0][0].data = malloc(ENTRY_ELEMS * sizeof(uint32_t));
    assert(h->private_fb && h->dev->texture_cache[0][0].data);
    h->tables = voodoo2_gpu_tables(&h->table_bytes);
    h->isolated_status = V2G_DRAW_COMPLETE;
    h->dev->texture_cache[1][0].data = malloc(ENTRY_ELEMS * sizeof(uint32_t));
    assert(h->dev->texture_cache[1][0].data);
    h->dev->dual_tmus = true;
    assert(voodoo2_gpu_qualify(gpu, h->dev));
    assert(h->draws == 29 && h->isolated_calls == 2);
    free(h->private_fb);
    free(h->dev->texture_cache[0][0].data);
    free(h->dev->texture_cache[1][0].data);
    voodoo2_gpu_destroy(gpu);
    free(h->dev->fb_mem);
    free(h->dev);
    free(h->fragment_results);
    puts("Voodoo2 fragment results: coverage, first reject and color/depth masks PASS");
}

static V2gDrawStatus register_fragments(void *opaque, const V2gDraw *draw, V2gDrawCounters *counts)
{
    Host *h = opaque;
    if (!draw->fragment_spans) return V2G_DRAW_DECLINED;
    const uint32_t bytes = h->dev->fb_mask + 1;
    for (int y = draw->y0; y <= draw->y1; ++y)
        memset(h->fragment_results + (unsigned)y * (draw->row_width / 2) + draw->x0,
               0xff, (unsigned)(draw->x1 - draw->x0 + 1) * sizeof(uint16_t));
    assert(voodoo2_gpu_copy_targets(draw, h->private_fb, h->dev->fb_mem, bytes));
    assert(host_draw(h, draw) && !h->failed);
    if (draw->patterned_stipple || draw->rotating_stipple) {
        const unsigned pitch = draw->row_width / 2;
        bool tested = false;
        for (int row = draw->y0; !tested && row <= draw->y1; ++row)
            for (int x = draw->x0; x <= draw->x1; ++x) {
                uint16_t *value = h->fragment_results + (unsigned)row * pitch + x;
                if (*value == V2G_FRAGMENT_UNCOVERED) continue;
                const uint16_t correct = *value;
                *value = correct == V2G_FRAGMENT_STIPPLE ? V2G_FRAGMENT_WRITTEN : V2G_FRAGMENT_STIPPLE;
                V2gDrawCounters unchanged = {.pixels_in=UINT32_MAX};
                assert(!voodoo2_gpu_count_fragments(draw, h->fragment_results, bytes, &unchanged));
                assert(unchanged.pixels_in == UINT32_MAX);
                *value = correct;
                tested = true;
                break;
            }
        assert(tested);
    }
    assert(voodoo2_gpu_count_fragments(draw, h->fragment_results, bytes, counts));
    assert(voodoo2_gpu_copy_targets(draw, h->dev->fb_mem, h->private_fb, bytes));
    return V2G_DRAW_COMPLETE;
}

typedef struct {
    uint32_t fbz, color_path, alpha, chroma, zacolor, color1, fog_mode, fog_color, stipple, color0;
    int32_t z, dz, a, da, r, dr;
    uint32_t command, clip_x, clip_y, fraction_x, fraction_y;
    uint32_t texture_mode, lod, texture_mode1, lod1;
    int32_t s, t, dsdx, dsdy, dtdx, dtdy;
    int32_t w, dwdx, dwdy;
    bool fallback, floating_w;
    unsigned allocation_limit, pattern;
} RegisterScene;

static void submit_register_scene(Voodoo2State *board, const RegisterScene *scene)
{
    const int ax = scene->command ? 24 : 8;
    const int edge = scene->command ? 8 : 24;
    const uint32_t settings[][2] = {
        {SST_nopCMD, 1}, {SST_fbzColorPath, scene->color_path}, {SST_fbzMode, scene->fbz},
        {SST_alphaMode, scene->alpha}, {SST_chromaKey, scene->chroma}, {SST_zaColor, scene->zacolor},
        {SST_color0, scene->color0}, {SST_color1, scene->color1}, {SST_fogMode, scene->fog_mode}, {SST_fogColor, scene->fog_color},
        {SST_stipple, scene->stipple},
        {SST_textureMode | 0x800, scene->texture_mode}, {SST_tLOD | 0x800, scene->lod},
        {SST_textureMode | 0x1000, scene->texture_mode1}, {SST_tLOD | 0x1000, scene->lod1},
        {SST_startS, scene->s}, {SST_startT, scene->t}, {SST_dSdX, scene->dsdx},
        {SST_dSdY, scene->dsdy}, {SST_dTdX, scene->dtdx}, {SST_dTdY, scene->dtdy},
        {scene->floating_w ? SST_fstartW : SST_startW, scene->w},
        {SST_dWdX, scene->dwdx}, {SST_dWdY, scene->dwdy},
        {SST_clipLeftRight, scene->clip_x}, {SST_clipLowYHighY, scene->clip_y},
        {SST_vertexAx, ax * 16 + scene->fraction_x}, {SST_vertexAy, 8 * 16 + scene->fraction_y},
        {SST_vertexBx, edge * 16 + scene->fraction_x}, {SST_vertexBy, 8 * 16 + scene->fraction_y},
        {SST_vertexCx, ax * 16 + scene->fraction_x}, {SST_vertexCy, 24 * 16 + scene->fraction_y},
        {SST_startZ, scene->z}, {SST_dZdX, scene->dz},
        {SST_startA, scene->a}, {SST_dAdX, scene->da},
        {SST_startR, scene->r}, {SST_dRdX, scene->dr},
        {SST_triangleCMD, scene->command},
    };
    for (unsigned i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i)
        assert(voodoo2_write(board, 0xe0000000u + settings[i][0], 4, settings[i][1]));
}

static void compare_register_scene(Voodoo2State *board, V2gState *gpu, uint16_t *reference,
                                   const RegisterScene *scene, unsigned index)
{
    voodoo_t *dev = voodoo2_device(board);
    const unsigned bytes = dev->fb_mask + 1;
    uint16_t *image = (uint16_t *)dev->fb_mem;
    static const uint32_t counters[] = {
        SST_fbiPixelsIn, SST_fbiPixelsOut, SST_fbiChromaFail, SST_fbiZFuncFail, SST_fbiAFuncFail,
    };
    uint32_t returned[2][sizeof(counters) / sizeof(counters[0])];
    uint32_t stipple[2];
    for (unsigned run = 0; run < 2; ++run) {
        assert(voodoo2_set_gpu(board, run ? gpu : NULL));
        for (unsigned pixel = 0; pixel < bytes / sizeof(*image); ++pixel)
            image[pixel] = scene->pattern ? (uint16_t)((pixel * 0x9e3779b9u + scene->pattern) >> 16) : 0x1234;
        const uint64_t draws = voodoo2_gpu_stats(gpu).draws;
        host.allocation_limit = scene->allocation_limit;
        submit_register_scene(board, scene);
        host.allocation_limit = 0;
        if (run && scene->allocation_limit)
            assert(voodoo2_gpu_stats(gpu).last_fallback == V2G_WHY_BATCH);
        for (unsigned i = 0; i < sizeof(counters) / sizeof(counters[0]); ++i)
            assert(voodoo2_read(board, 0xe0000000u + counters[i], 4, &returned[run][i]));
        assert(voodoo2_read(board, 0xe0000000u + SST_stipple, 4, &stipple[run]));
        if (!run) memcpy(reference, image, bytes);
        else if (voodoo2_gpu_stats(gpu).draws != draws + !scene->fallback || voodoo2_gpu_pending(gpu)) {
            fprintf(stderr, "register scene %u took the wrong renderer, last fallback %u\n", index,
                    voodoo2_gpu_stats(gpu).last_fallback);
            assert(!"register scene took the wrong renderer");
        }
    }
    if (!returned[0][0] || stipple[0] != stipple[1] || memcmp(reference, image, bytes) ||
        memcmp(returned[0], returned[1], sizeof(returned[0]))) {
        printf("register fragment scene %u: CPU %u/%u/%u/%u/%u, GPU %u/%u/%u/%u/%u\n", index,
               returned[0][0], returned[0][1], returned[0][2], returned[0][3], returned[0][4],
               returned[1][0], returned[1][1], returned[1][2], returned[1][3], returned[1][4]);
        fflush(stdout);
        assert(!"register fragment scene differs");
    }
}

static void check_register_fragment_parity(void)
{
    Voodoo2State *board = voodoo2_gpu_test_board();
    assert(board);
    Host *h = &host;
    memset(h, 0, sizeof(*h));
    h->dev = voodoo2_device(board);
    const unsigned bytes = h->dev->fb_mask + 1;
    h->private_fb = malloc(bytes);
    h->fragment_results = malloc(bytes);
    uint16_t *reference = malloc(bytes);
    assert(h->private_fb && h->fragment_results && reference);
    h->tables = voodoo2_gpu_tables(&h->table_bytes);
    const V2gBackend backend = {.ctx=h, .alloc_data=host_alloc, .tex_index=host_tex_index,
        .finish=host_finish, .draw_isolated=register_fragments, .fragment_results=true};
    V2gState *gpu = test_gm965 ? voodoo2_gpu_create_gm965(&backend) : voodoo2_gpu_create(&backend);
    assert(gpu);
    const uint32_t fbz = FBZ_RGB_WMASK | FBZ_DEPTH_WMASK | FBZ_DEPTH_ENABLE | FBZ_DRAW_BACK;
    unsigned index = 0;
    for (unsigned op = 0; op < 8; ++op) {
        for (int offset = -1; offset <= 1; ++offset) {
            RegisterScene depth = {.fbz=fbz | (op << 5), .z=(0x1234 << 12) + offset,
                .dz=4096, .a=127 << 12, .r=255 << 12};
            /* Alpha always passes but keeps the result path active when Z always passes. */
            depth.alpha = 1u | (7u << 1);
            compare_register_scene(board, gpu, reference, &depth, index++);
            RegisterScene alpha = {.fbz=fbz | (DEPTHOP_ALWAYS << 5),
                .alpha=1u | (op << 1) | (127u << 24), .z=0x5678 << 12,
                .a=(127 << 12) + offset, .da=4096, .r=255 << 12};
            compare_register_scene(board, gpu, reference, &alpha, index++);
        }
    }
    const int32_t w_boundaries[] = {0, 0x4000, 0x8000, 0x20000000, 0x40000000};
    for (unsigned range = 0; range < sizeof(w_boundaries) / sizeof(w_boundaries[0]); ++range)
        for (unsigned op = 0; op < 8; ++op)
            for (int offset = -1; offset <= 1; ++offset) {
                RegisterScene depth = {
                    .fbz=fbz | FBZ_W_BUFFER | (op << 5),
                    .alpha=1u | (AFUNC_ALWAYS << 1), .r=255 << 12,
                    .w=w_boundaries[range] + offset, .dwdx=1, .dwdy=-1,
                    .fraction_x=4, .fraction_y=12, .color_path=FBZ_PARAM_ADJUST,
                };
                compare_register_scene(board, gpu, reference, &depth, index++);
            }
    const int32_t w_aliases[] = {0x47800000, (int32_t)0xc7800000u};
    for (unsigned w = 0; w < sizeof(w_aliases) / sizeof(w_aliases[0]); ++w) {
        RegisterScene alias = {
            .fbz=fbz | FBZ_W_BUFFER | (DEPTHOP_ALWAYS << 5),
            .alpha=1u | (AFUNC_ALWAYS << 1),
            .r=255 << 12, .w=w_aliases[w], .floating_w=true, .dwdx=-2, .dwdy=1,
        };
        compare_register_scene(board, gpu, reference, &alias, index++);
    }
    const RegisterScene special[] = {
        {.fbz=fbz | (DEPTHOP_LESSTHAN << 5) | FBZ_DEPTH_BIAS, .z=(0x1234 << 12) + 1,
         .dz=4096, .zacolor=0xfffe, .r=255 << 12},
        {.fbz=fbz | (DEPTHOP_EQUAL << 5) | FBZ_DEPTH_SOURCE, .z=0x5678 << 12,
         .zacolor=0x1234, .r=255 << 12},
        {.fbz=fbz | (DEPTHOP_EQUAL << 5) | FBZ_CHROMAKEY | FBZ_ALPHA_MASK,
         .alpha=1u | (6u << 1) | (126u << 24), .z=(0x1234 << 12) - 1, .dz=1024,
         .r=255 << 12, .dr=-4096, .chroma=0xff0000, .a=124 << 12, .da=4096},
        {.fbz=fbz | (DEPTHOP_LESSTHANEQUAL << 5) | (1u << 17) | 1u, .z=(0x1234 << 12) + 1,
         .dz=-4096, .r=255 << 12, .clip_x=(10u << 16) | 20u, .clip_y=(10u << 16) | 21u},
        {.fbz=fbz | (DEPTHOP_GREATERTHAN << 5), .z=0x1234 << 12, .dz=-4096, .r=255 << 12,
         .command=1u << 31},
    };
    for (unsigned i = 0; i < sizeof(special) / sizeof(special[0]); ++i)
        compare_register_scene(board, gpu, reference, &special[i], index++);

    for (unsigned paths = 1; paths < 8; ++paths)
        for (int offset = -1; offset <= 1; ++offset) {
            RegisterScene combined = {
                .fbz=fbz | (DEPTHOP_LESSTHANEQUAL << 5) | FBZ_ALPHA_MASK | FBZ_CHROMAKEY,
                .alpha=1u | (6u << 1) | (127u << 24),
                .z=(0x1234 << 12) + offset, .dz=-1024,
                .a=(126 << 12) + offset, .da=4096,
                .r=255 << 12, .dr=-4096, .chroma=0xfd0000,
                .color1=0x81d0a060, .fraction_x=4, .fraction_y=12,
            };
            if (paths & 1) combined.color_path |= C_SEL_COLOR1;
            if (paths & 2) combined.color_path |= A_SEL_COLOR1 << 2;
            if (paths & 4) combined.color_path |= FBZ_PARAM_ADJUST;
            compare_register_scene(board, gpu, reference, &combined, index++);
        }

    assert(h->dev->bilinear_enabled);
    /* Distinct known data for both TMUs and both mips. */
    for (unsigned tmu = 0; tmu < 2; ++tmu) {
        assert(voodoo2_write(board, 0xe0000000u + (SST_textureMode | (0x800u << tmu)), 4,
                             TEXTUREMODE_LOCAL | (TEX_ARGB4444 << 8)));
        for (unsigned mip = 0; mip < 2; ++mip)
            for (unsigned t = 0; t < (256u >> mip); ++t)
                for (unsigned s = 0; s < (256u >> mip); s += 2) {
                    unsigned texel = (s + t + mip) & 2 ? 0x1f00 : 0xf0ff;
                    texel ^= tmu ? 0x0693 : 0;
                    unsigned address = 0xe0800000u + (tmu << 21) + (mip << 17) + (t << 9) + (s << 1);
                    assert(voodoo2_write(board, address, 4, texel | ((texel ^ 0xfafa) << 16)));
                }
    }
    const uint32_t modes[] = {0, TEXTUREMODE_TCLAMPS | TEXTUREMODE_TCLAMPT, LOD_TMIRROR_S | LOD_TMIRROR_T};
    const uint32_t rejects[] = {FBZ_CHROMAKEY, FBZ_ALPHA_MASK, 0};
    for (unsigned address = 0; address < 3; ++address)
        for (unsigned mip = 0; mip < 2; ++mip)
            for (unsigned reject = 0; reject < 3; ++reject)
                for (int delta = -1; delta <= 1; ++delta) {
                    const int unit = 1 << 18;
                    RegisterScene texture = {
                        .fbz=fbz | (DEPTHOP_ALWAYS << 5) | rejects[reject],
                        .color_path=FBZCP_TEXTURE_ENABLED | C_SEL_TEX | (A_SEL_TEX << 2),
                        .alpha=reject == 2 ? 1u | (AFUNC_GREATERTHAN << 1) | (127u << 24) : 0,
                        .texture_mode=TEXTUREMODE_LOCAL | (TEX_ARGB4444 << 8),
                        .lod=(mip << 2) | (mip << 8), .z=0x4567 << 12,
                        .s=(address == 0 ? 8190 : -2048) * unit + delta,
                        .t=6 * unit - delta, .dsdx=unit / 2 + delta, .dsdy=-unit / 4 - 1,
                        .dtdx=-unit / 8 + 1, .dtdy=unit / 4 + delta,
                        .chroma=0, .command=address == 0 ? 0 : 1u << 31,
                    };
                    if (address == 1) texture.texture_mode |= modes[address];
                    if (address == 2) texture.lod |= modes[address];
                    if (delta == 1) {
                        texture.color_path |= FBZ_PARAM_ADJUST;
                        texture.fraction_x = 4;
                        texture.fraction_y = 12;
                    }
                    compare_register_scene(board, gpu, reference, &texture, index++);
                    texture.texture_mode |= 6;
                    compare_register_scene(board, gpu, reference, &texture, index++);
                    texture.texture_mode |= TEXTUREMODE_TPERSP_ST;
                    texture.w = 1 << 30;
                    compare_register_scene(board, gpu, reference, &texture, index++);
                    texture.w = address == 2 ? -(1 << 27) : 1 << 29;
                    texture.dwdx = (address == 1 ? -1 : 1) * (1 << 26);
                    texture.dwdy = 1 << 23;
                    texture.lod = (8u << 6) | (texture.lod & (LOD_TMIRROR_S | LOD_TMIRROR_T));
                    texture.fbz |= 1u | (1u << 17);
                    texture.clip_x = (9u << 16) | 22u;
                    texture.clip_y = (9u << 16) | 23u;
                    compare_register_scene(board, gpu, reference, &texture, index++);
                    texture.texture_mode &= ~TEXTUREMODE_TPERSP_ST;
                    texture.fbz |= FBZ_W_BUFFER;
                    texture.w = (1 << 30) - 1;
                    texture.dwdx = 1;
                    texture.dwdy = -1;
                    compare_register_scene(board, gpu, reference, &texture, index++);
                }

    for (unsigned rgb = CC_MSELECT_ZERO; rgb <= CC_MSELECT_TEXRGB; ++rgb)
        for (unsigned alpha = CCA_MSELECT_ZERO; alpha <= CCA_MSELECT_TEX; ++alpha)
            for (unsigned local = 0; local < 4; ++local)
                for (unsigned sampled = 0; sampled < 2; ++sampled) {
                    RegisterScene modulation = {
                        .fbz=fbz | (DEPTHOP_LESSTHANEQUAL << 5) | FBZ_CHROMAKEY | FBZ_ALPHA_MASK,
                        .color_path=FBZCP_TEXTURE_ENABLED | (rgb << 10) | (alpha << 19) | (local << 4) |
                                    ((sampled ? 1u : 0u) << 13) | (((local ^ sampled) & 1u) << 22) |
                                    (sampled ? C_SEL_TEX : (A_SEL_TEX << 2)),
                        .color0=0x9aac5317, .alpha=1u | (AFUNC_GREATERTHAN << 1) | (0x38u << 24),
                        .texture_mode=TEXTUREMODE_LOCAL | (TEX_ARGB4444 << 8),
                        .z=(0x1234 << 12) + 32, .dz=-16, .chroma=0xe00000,
                        .a=(137 << 12) + 5, .da=-3 * 4096,
                        .r=(224 << 12) + 7, .dr=-2 * 4096, .s=5 << 18, .t=6 << 18,
                        .dsdx=1 << 17, .dtdy=1 << 16, .pattern=13,
                    };
                    if (sampled) {
                        modulation.texture_mode |= 6 | TEXTUREMODE_TPERSP_ST;
                        modulation.w = 1 << 29;
                        modulation.dwdx = 1 << 25;
                        modulation.command = 1u << 31;
                    }
                    compare_register_scene(board, gpu, reference, &modulation, index++);
                }

    /* Adjacent signed gradients choose different mips at a power-of-two
     * footprint. Check point and filtered alpha comparisons at both signs. */
    for (unsigned filtered = 0; filtered < 2; ++filtered)
        for (int sign = -1; sign <= 1; sign += 2)
            for (int delta = -1; delta <= 1; ++delta) {
                RegisterScene varying = {
                    .fbz=fbz | (DEPTHOP_ALWAYS << 5),
                    .color_path=FBZCP_TEXTURE_ENABLED | C_SEL_TEX | (A_SEL_TEX << 2),
                    .alpha=1u | (AFUNC_GREATERTHAN << 1) | (127u << 24),
                    .texture_mode=TEXTUREMODE_LOCAL | (TEX_ARGB4444 << 8) | (filtered ? 6 : 0),
                    .lod=8u << 6, .z=0x4567 << 12, .s=4 << 18, .t=(7 << 18) + delta,
                    .dsdx=sign * ((2 << 18) + delta),
                };
                compare_register_scene(board, gpu, reference, &varying, index++);
            }
    /* The board fixture uploads a different pattern to each TMU. */
    for (unsigned combine = 0; combine < 2; ++combine)
        for (unsigned perspective = 0; perspective < 2; ++perspective)
            for (unsigned filtered = 0; filtered < 2; ++filtered)
                for (unsigned op = 0; op < 8; ++op) {
                    const uint32_t format = TEX_ARGB4444 << 8;
                    RegisterScene multi = {
                        .fbz=fbz | (DEPTHOP_ALWAYS << 5) | FBZ_CHROMAKEY,
                        .color_path=FBZCP_TEXTURE_ENABLED | C_SEL_TEX | (A_SEL_TEX << 2),
                        .texture_mode=format | TEXTUREMODE_PASSTHROUGH,
                        .texture_mode1=format | TEXTUREMODE_LOCAL |
                            (perspective ? TEXTUREMODE_TPERSP_ST : 0) | (filtered ? 6 : 0),
                        .alpha=1u | (op << 1) | (127u << 24),
                        .lod=8u << 6, .lod1=(8u << 6) | LOD_TMIRROR_S,
                        .w=(1 << 29), .dwdx=1 << 25, .dwdy=-1,
                        .s=(3 << 18) - 1, .dsdx=(1 << 18) + 1,
                        .t=6 << 18, .dtdy=(1 << 17) - 3,
                    };
                    if (combine)
                        multi.texture_mode = format | (TC_MSELECT_CLOCAL << 14) | (1u << 17) |
                            (TCA_MSELECT_CLOCAL << 23) | (1u << 26);
                    compare_register_scene(board, gpu, reference, &multi, index++);
                    if (combine && perspective) {
                        multi.texture_mode |= TEXTUREMODE_TPERSP_ST;
                        compare_register_scene(board, gpu, reference, &multi, index++);
                    }
                }
    for (unsigned index = 0; index < 32; ++index) {
        const uint32_t fog = (index * 0x1b034f21u) ^ 0x572f34d2u;
        assert(voodoo2_write(board, 0xe0000000u + SST_fogTable00 + (index << 2), 4, fog));
    }
    const unsigned fog_modes[] = {FOG_CONSTANT, 0, FOG_Z, FOG_ALPHA, FOG_W};
    for (unsigned mode = 0; mode < sizeof(fog_modes) / sizeof(fog_modes[0]); ++mode)
        for (unsigned flags = 0; flags < 4; ++flags)
            for (unsigned boundary = 0; boundary < 5; ++boundary)
                for (unsigned blend = 0; blend < 2; ++blend) {
                    const int32_t w[] = {0, 0x3801ffff, 0x40000000, 0x7fffffff, -1};
                    RegisterScene fog = {
                        .fbz=fbz | FBZ_CHROMAKEY | (DEPTHOP_ALWAYS << 5) |
                            (boundary & 1 ? FBZ_W_BUFFER : 0),
                        .color_path=C_SEL_COLOR1, .color1=0xf65951d4u,
                        .fog_mode=FOG_ENABLE | fog_modes[mode] |
                            (flags & 1 ? FOG_ADD : 0) | (flags & 2 ? FOG_MULT : 0),
                        .fog_color=0x5c3019, .w=w[boundary], .dwdx=2, .dwdy=-1,
                        .a=124 << 12, .da=4096, .z=0xabcd << 12, .dz=4096,
                        .alpha=1u | (AFUNC_GREATERTHAN << 1) | (127u << 24) |
                            (blend ? (1u << 4) | (AFUNC_ASRC_ALPHA << 8) | (AFUNC_ACOLORBEFOREFOG << 12) : 0),
                        .pattern=0x12bd8921u,
                    };
                    compare_register_scene(board, gpu, reference, &fog, index++);
                }

    const uint32_t masks[] = {0, 0xffffffffu, 0x80000001u, 0x80402010u, 0xaa55aa55u, 0x08732ac5u};
    const int previous_height = h->dev->v_disp;
    h->dev->v_disp = 32;
    for (unsigned mode = 0; mode < 4; ++mode)
        for (unsigned mask = 0; mask < sizeof(masks) / sizeof(masks[0]); ++mask)
            for (unsigned direction = 0; direction < 2; ++direction)
                for (unsigned origin = 0; origin < 2; ++origin)
                    for (unsigned fraction = 0; fraction < 2; ++fraction) {
                        RegisterScene stipple = {
                            .fbz=fbz | FBZ_STIPPLE | FBZ_STIPPLE_PATT | (origin << 17) |
                                ((mode == 1 ? DEPTHOP_NEVER : DEPTHOP_ALWAYS) << 5),
                            .stipple=masks[mask], .z=0xabcd << 12, .dz=4096,
                            .color_path=C_SEL_COLOR1, .color1=0xf65951d4u,
                            .a=124 << 12, .da=4096,
                            .command=direction ? 1u << 31 : 0, .fraction_x=fraction ? 5 : 0,
                            .fraction_y=fraction ? 9 : 0, .pattern=0x5ca12207u,
                        };
                        if (mode == 2) {
                            stipple.fbz |= FBZ_CHROMAKEY;
                            stipple.chroma = 0x5951d4;
                        }
                        if (mode == 3)
                            stipple.alpha = 1u | (AFUNC_GREATERTHAN << 1) | (127u << 24);
                        compare_register_scene(board, gpu, reference, &stipple, index++);
                    }
    for (unsigned mode = 0; mode < 4; ++mode)
        for (unsigned mask = 0; mask < sizeof(masks) / sizeof(masks[0]); ++mask)
            for (unsigned direction = 0; direction < 2; ++direction)
                for (unsigned origin = 0; origin < 2; ++origin)
                    for (unsigned clip = 0; clip < 2; ++clip) {
                        RegisterScene rotate = {
                            .fbz=fbz | FBZ_STIPPLE | (origin << 17) |
                                ((mode == 1 ? DEPTHOP_NEVER : DEPTHOP_ALWAYS) << 5),
                            .stipple=masks[mask], .z=0x789a << 12, .dz=4096,
                            .color_path=C_SEL_COLOR1, .color1=0xf65951d4u,
                            .a=124 << 12, .da=4096,
                            .command=direction ? 1u << 31 : 0, .pattern=0xf2a3716cu,
                        };
                        if (clip) {
                            rotate.fbz |= 1u;
                            rotate.clip_x = 10u << 16 | 21u;
                            rotate.clip_y = origin ? (11u << 16 | 22u) : (9u << 16 | 21u);
                        }
                        if (mode == 2) {
                            rotate.fbz |= FBZ_CHROMAKEY;
                            rotate.chroma = 0x5951d4;
                        }
                        if (mode == 3)
                            rotate.alpha = 1u | (AFUNC_GREATERTHAN << 1) | (127u << 24);
                        compare_register_scene(board, gpu, reference, &rotate, index++);
                    }
    h->dev->v_disp = previous_height;

    h->dev->dithersub_enabled = true;
    const unsigned extra_factors[] = {AFUNC_AZERO, AFUNC_ASRC_ALPHA, AFUNC_A_COLOR, AFUNC_ADST_ALPHA,
        AFUNC_AONE, AFUNC_AOMSRC_ALPHA, AFUNC_AOM_COLOR, AFUNC_AOMDST_ALPHA, AFUNC_ASATURATE};
    for (unsigned alpha_plane = 0; alpha_plane < 2; ++alpha_plane)
        for (unsigned pair = 0; pair < 3; ++pair)
            for (unsigned si = 0; si < sizeof(extra_factors) / sizeof(extra_factors[0]); ++si)
                for (unsigned di = 0; di < sizeof(extra_factors) / sizeof(extra_factors[0]); ++di) {
                    RegisterScene blend = {
                        .fbz=fbz | (DEPTHOP_ALWAYS << 5) | (alpha_plane ? FBZ_ALPHA_ENABLE : 0),
                        .color_path=C_SEL_COLOR1,
                        .alpha=1u | (AFUNC_GREATERTHAN << 1) | (1u << 4) | (127u << 24) |
                            (extra_factors[si] << 8) | (extra_factors[di] << 12) |
                            (pair == 0 ? 0 : AFUNC_AONE << 16) | (pair == 2 ? AFUNC_AONE << 20 : 0),
                        .color1=0xc8eb3315, .pattern=0x5ca12207u,
                        .a=124 << 12, .da=4096, .z=0xabcd << 12,
                    };
                    if (pair) blend.fbz |= FBZ_DITHER | FBZ_DITHER_SUB;
                    if (pair == 2) blend.fbz |= FBZ_DITHER_2x2;
                    compare_register_scene(board, gpu, reference, &blend, index++);
                }

    /* Voodoo2 trilinear texture stages use odd/even mip selection and
     * parity-dependent LOD-fraction blend factors. */
    for (unsigned split = 0; split < 2; ++split)
        for (unsigned reverse = 0; reverse < 2; ++reverse)
            for (unsigned level = 0; level < 8; ++level)
                for (unsigned perspective = 0; perspective < 2; ++perspective) {
                    const uint32_t format = (TEX_ARGB4444 << 8) | 6 | TEXTUREMODE_TRILINEAR |
                        (perspective ? TEXTUREMODE_TPERSP_ST : 0);
                    const uint32_t lod = (level << 2) | (level << 8);
                    RegisterScene trilinear = {
                        .fbz=fbz | (DEPTHOP_ALWAYS << 5) | FBZ_CHROMAKEY,
                        .color_path=FBZCP_TEXTURE_ENABLED | C_SEL_TEX | (A_SEL_TEX << 2),
                        .texture_mode=format | (1u << 13) | (TC_MSELECT_LOD_FRAC << 14) |
                            (reverse << 17) | (1u << 18) | (1u << 22) |
                            (TCA_MSELECT_LOD_FRAC << 23) | (reverse << 26) | (1u << 27),
                        .texture_mode1=format | TEXTUREMODE_LOCAL,
                        .alpha=1u | (AFUNC_GREATERTHAN << 1) | (127u << 24),
                        .lod=lod | (split ? LOD_SPLIT : 0),
                        .lod1=lod | (split ? LOD_SPLIT | LOD_ODD : 0),
                        .w=1 << 29, .dwdx=1 << 24, .dwdy=-1,
                        .s=(3 << 18) - 1, .dsdx=(1 << 18) + 1,
                        .t=6 << 18, .dtdy=(1 << 17) - 3,
                    };
                    compare_register_scene(board, gpu, reference, &trilinear, index++);
                    trilinear.fbz |= FBZ_ALPHA_ENABLE;
                    trilinear.pattern = 0xfe13a452u;
                    trilinear.alpha |= (1u << 4) | (AFUNC_ASRC_ALPHA << 8) | (AFUNC_AOMSRC_ALPHA << 12) |
                        (AFUNC_AONE << 16);
                    compare_register_scene(board, gpu, reference, &trilinear, index++);
                }
    /* Independent alpha replacement plus RGB modulation. Preserved
     * blend factors must have no effect when blending is switched off. */
    for (unsigned textured = 0; textured < 2; ++textured) {
        RegisterScene combine = {
            .fbz=fbz | FBZ_CHROMAKEY | FBZ_W_BUFFER | FBZ_DITHER |
                 FBZ_DEPTH_BIAS | FBZ_DITHER_SUB | (DEPTHOP_LESSTHAN << 5),
            .color_path=FBZ_PARAM_ADJUST | (A_SEL_COLOR1 << 2) |
                (CCA_LOCALSELECT_COLOR0 << 5) | (1u << 13) | (1u << 17) |
                (1u << 22) | (2u << 23) |
                (textured ? FBZCP_TEXTURE_ENABLED | C_SEL_TEX | (CC_MSELECT_CLOCAL << 10) :
                            C_SEL_COLOR1 | (1u << 8) | (CC_ADD_CLOCAL << 14)),
            .alpha=(AFUNC_ASRC_ALPHA << 8) | (AFUNC_ASRC_ALPHA << 16),
            .texture_mode=TEXTUREMODE_LOCAL | (TEX_R5G6B5 << 8) | TEXTUREMODE_TPERSP_ST | 6,
            .w=1 << 29, .dwdx=1 << 20, .r=100 << 12, .dr=2 << 12,
            .s=5 << 18, .t=6 << 18, .dsdx=1 << 17, .dtdy=1 << 17,
            .color0=0xff000000, .color1=0xff448822, .chroma=0x123456,
        };
        compare_register_scene(board, gpu, reference, &combine, index++);
    }
    RegisterScene unsupported = {
        .fbz=fbz | (DEPTHOP_ALWAYS << 5) | FBZ_CHROMAKEY,
        .color_path=FBZCP_TEXTURE_ENABLED | C_SEL_TEX,
        .texture_mode=TEXTUREMODE_LOCAL | (TEX_R5G6B5 << 8) | TEXTUREMODE_TPERSP_ST,
        .s=5 << 18, .t=6 << 18, .fallback=true,
    };
    unsupported.texture_mode |= TEXTUREMODE_TRILINEAR;
    unsupported.fallback = false;
    compare_register_scene(board, gpu, reference, &unsupported, index++);
    unsupported.fallback = true;
    unsupported.texture_mode &= ~(TEXTUREMODE_TPERSP_ST | TEXTUREMODE_TRILINEAR);
    unsupported.lod = 8u;
    compare_register_scene(board, gpu, reference, &unsupported, index++);
    unsupported.lod = 8u << 6;
    unsupported.texture_mode |= TEXTUREMODE_TPERSP_ST;
    unsupported.w = 1 << 29;
    unsupported.dwdx = 1 << 25;
    unsupported.allocation_limit = 128;
    compare_register_scene(board, gpu, reference, &unsupported, index++);
    unsupported.allocation_limit = 0;
    unsupported.fallback = false;
    compare_register_scene(board, gpu, reference, &unsupported, index++);

    assert(voodoo2_set_gpu(board, NULL));
    voodoo2_gpu_destroy(gpu);
    free(reference);
    free(h->private_fb);
    free(h->fragment_results);
    voodoo2_free(board);
    printf("Voodoo2 register fragment parity: %u exact framebuffer and FBI counter comparisons PASS\n", index);
}

static void check_target_copy(void)
{
    uint8_t src[128], dst[128] = {0};
    memset(src, 0x7e, sizeof(src));
    V2gDraw draw = {.x0=1, .x1=2, .y0=1, .y1=2, .draw_offset=0,
                    .aux_offset=64, .row_width=8, .rows=4};
    assert(voodoo2_gpu_copy_targets(&draw, dst, src, sizeof(src)));
    for (unsigned i=0; i < sizeof(dst); ++i) {
        unsigned off = i % 64;
        assert(dst[i] == ((off >= 10 && off < 14) || (off >= 18 && off < 22) ? 0x7e : 0));
    }
    memset(dst, 0, sizeof(dst));
    draw.aux_offset = 112;
    assert(!voodoo2_gpu_copy_targets(&draw, dst, src, sizeof(src)));
    assert(!voodoo2_gpu_copy_targets(&draw, src + 4, src, sizeof(src) - 4));
    for (unsigned i=0; i < sizeof(dst); ++i) assert(!dst[i]);
}

int main(int argc, char **argv)
{
    unsigned triangles = argc > 1 ? (unsigned)atoi(argv[1]) : 24;
    Voodoo2State *board = voodoo2_gpu_test_board();
    assert(board);
    host.dev = voodoo2_device(board);
    host.tables = voodoo2_gpu_tables(&host.table_bytes);
    V2gBackend backend = {.ctx=&host, .alloc_data=host_alloc, .tex_index=host_tex_index,
                          .draw=host_draw, .finish=host_finish};
    V2gState *gpu = voodoo2_gpu_create(&backend);
    assert(gpu);
    V2gTestResult r = voodoo2_gpu_test_run(board, gpu, triangles, getenv("V2MODE") ? atoi(getenv("V2MODE")) : -1,
                                           getenv("V2DEBUG") != NULL);
    V2gStats st = voodoo2_gpu_stats(gpu);
    printf("%u of %u modes pass (%u exact); simulator threads %llu, kernels %llu (%llu bytes), draws %llu, barriers %llu\n",
           r.passed, r.modes, r.exact, (unsigned long long)host.threads, (unsigned long long)st.kernels,
           (unsigned long long)st.kernel_bytes, (unsigned long long)st.draws, (unsigned long long)st.barriers);
    bool pass = r.passed == r.modes && !host.failed;
    voodoo2_gpu_destroy(gpu);
    voodoo2_free(board);
    puts(pass ? "Voodoo2 Gen8 pixel shaders match the CPU renderer: PASS" : "Voodoo2 Gen8 pixel shaders: FAIL");
    check_target_copy();
    check_isolated_backend();
    check_deferred_barriers();
    check_qualification();
    check_fragment_results();
    check_register_fragment_parity();
    test_gm965 = true;
    printf("GM965 host model: ");
    check_register_fragment_parity();
    return pass ? 0 : 1;
}
