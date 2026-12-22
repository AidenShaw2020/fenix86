/*
 * 3dfx Voodoo2 PCI add-in board around the synchronous 86Box Voodoo core.
 *
 * The register front end (fbiInit/initEnable gating, status, DAC/PLL, CLUT,
 * video timing, command FIFO hole tracking and the V1/V2 buffer layout) is
 * adapted from 86Box src/video/vid_voodoo.c and vid_voodoo_display.c at
 * revision a1e92633baf178ff0791cb5624e406da3e8eb257 (GPL-2.0-or-later, see
 * pc/voodoo/86box/COPYING).  Rendering, textures and LFB access are the
 * imported core under pc/voodoo/86box.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "voodoo2.h"
#include "voodoo2_gpu.h"
#include "voodoo2_virgl.h"
#include "voodoo/voodoo_port.h"
#include <86box/vid_voodoo_common.h>
#include <86box/vid_voodoo_regs.h>
#include <86box/vid_voodoo_reg.h>
#include <86box/vid_voodoo_render.h>
#include <86box/vid_voodoo_texture.h>
#include <86box/vid_voodoo_fb.h>

int tris;
int changeframecount = 1;
extern int voodoo_recomp;

#define VOODOO2_TEX_STAGE_OFFSET VOODOO2_FB_SIZE
#define VOODOO2_TEX_STAGE_BYTES  (128u * 1024u)
#define FB_BYTES (VOODOO2_FB_SIZE + VOODOO2_TEX_STAGE_BYTES + 8192)
#define FRAME_US 16667u
#define RETRACE_US 1200u

/* One guest write waiting for the worker core: initEnable is captured when
 * the guest writes, because Glide opens and closes it around fbiInit writes. */
typedef struct {
    uint32_t offset, value, init;
    uint8_t width, swap, pad[2];
} Voodoo2Command;

#define RING_ENTRIES (1u << 17)
#define SCANOUT_US 16000u

#define VOODOO2_MAX_SUB 128u

typedef struct Voodoo2ClipPt {
    int32_t x;
    int32_t y;
} Voodoo2ClipPt;

typedef struct {
    Voodoo2ClipPt sub_tris[VOODOO2_MAX_SUB][3];
    WgpuTriangleCommand tris1[VOODOO2_MAX_SUB];
    WgpuTriangleTexture texs1[VOODOO2_MAX_SUB];
    bool out_use_tex1[VOODOO2_MAX_SUB];
    WgpuTriangleCommand tris2[VOODOO2_MAX_SUB];
    WgpuTriangleTexture texs2[VOODOO2_MAX_SUB];
    bool out_use_tex2[VOODOO2_MAX_SUB];
    WgpuTriangleCommand tris_fmul[VOODOO2_MAX_SUB];
    WgpuTriangleTexture texs_fmul[VOODOO2_MAX_SUB];
    bool out_use_tex_fmul[VOODOO2_MAX_SUB];
    WgpuTriangleCommand tris3[VOODOO2_MAX_SUB];
    WgpuTriangleTexture texs3[VOODOO2_MAX_SUB];
    bool out_use_tex3[VOODOO2_MAX_SUB];
} Voodoo2VirglScratch;

struct Voodoo2State {
    voodoo_t device;
    PCIDevice *pci;
    uint32_t base;
    bool enabled;
    uint8_t *fb, *fb_block, *tex[2];   /* fb: page-aligned inside fb_block (GPU render targets) */
    uint8_t changed[FB_BYTES / 4096 + 1];
    mutex_t swap_mutex;
    event_t wake_main;
    uint8_t lock;
    const uint32_t *packet_words;
    unsigned packet_count, packet_index;
    bool packet_fault, fifo_running, fifo_fault;
    uint32_t discarded;
    Voodoo2Stats stats;
    uint16_t last_command;
    uint32_t command_changes;
    Voodoo2CommandChange changes[VOODOO2_COMMAND_HISTORY];
    /* Scanout cache: what the last conversion showed. */
    bool display_dirty;
    uint32_t shown_front;
    unsigned shown_width, shown_height;
    /* Span recompiler code buffer (survives resets) and whether it is used. */
    void *codegen;
    bool jit;
    uint32_t tex_bytes;        /* per texture unit: 2 or 4 MB */
    /* Asynchronous mode: the guest core queues writes, a worker core runs
     * them (voodoo2_worker_poll) and converts finished frames for scanout.
     * ring_head is written only by the guest core, ring_tail only by the
     * worker. */
    Voodoo2Command *ring;
    volatile uint32_t ring_head, ring_tail;
    volatile bool async, want_lock, reconvert;
    volatile uint32_t queued_swaps;
    bool strict_reads, command_init_valid, queue_busy;
    uint32_t command_init;
    uint64_t guest_reads, guest_writes, ring_full_waits;
    uint64_t sync_reads, sync_wait_us, status_pending_reads;
    uint32_t sync_by_register[258];
    /* live reads: status outside/inside retrace, vRetrace, hvRetrace, FIFO */
    uint64_t live_counts[5];
    uint32_t *volatile target;
    volatile unsigned target_capacity;
    volatile bool published_valid;
    volatile unsigned published_width, published_height;
    volatile uint32_t published_seq;
    uint32_t main_seq;
    uint64_t last_convert_us;
    /* Split rendering: the odd lines of each triangle are offered to a helper
     * core (voodoo2_helper_poll).  helper_job: 0 idle, 1 offered, 2 taken,
     * 3 done. */
    volatile bool helper_online;
    bool split;
    volatile int helper_job;
    voodoo_params_t *volatile helper_params;
    uint64_t split_helped, split_local;
    /* Intel GPU back end (voodoo2_set_gpu): triangles it can draw go there */
    V2gState *gpu;
    /* Optional VirGL/WGPU 3D offload callback (voodoo2_set_virgl_submit) */
    Voodoo2VirglSubmitFn virgl_submit;
    bool textured_w_workaround;
    /* Texture writes and reset invalidate every entry. The palette
     * is compared separately because it can change independently. */
    struct {
        uint32_t base, w, h, shift, key, format, unit;
        rgba_u palette[256];
        uint16_t *pixels;
        unsigned decision;
    } ck_cache[16];
    unsigned ck_valid;
    void (*buffer_notify)(uint8_t *, size_t);
    uint32_t virgl_offloaded;
    uint32_t cpu_triangles;
    Voodoo2VirglScratch virgl_scratch;
    /* P211/P213/P215: Reusable color/depth bounding-box rollback, Z-stipple & post-Pass-1 depth buffers */
    uint16_t *rollback_color;
    uint16_t *rollback_depth;
    uint16_t *rollback_post_depth;
    uint32_t rollback_cap;
    /* GPU only once the board has swapped since it was attached: Glide's
     * start-up draws test triangles without swapping and reads them back
     * through the LFB, where the CPU renderer's exact pixels and counters are
     * what it checks (the DOS Glide game crashed at start with the GPU on) */
    bool gpu_wait_swap;
#ifdef FENIX86_BUILD
    bool gpu_start_after_swap;
#endif
    int gpu_from_frame;
#ifdef FENIX86_BUILD
    VoodooRasterCounters *helper_counters;
#endif
};

void *plat_mmap(size_t size, uint8_t executable, void *unused)
{
    (void)unused;
    return executable ? voodoo2_platform_alloc_exec(size) : NULL;
}

void plat_munmap(void *pointer, size_t size)
{
    if (pointer) voodoo2_platform_free_exec(pointer, size);
}

static Voodoo2CallerSource *caller_source;

/* ---- port hooks required by the imported core ---- */

void fatal(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    pclog_ex(format, arguments);
    va_end(arguments);
    __builtin_trap();
}

void pclog_ex(const char *format, va_list arguments)
{
    char message[256];
    vsnprintf(message, sizeof(message), format, arguments);
    printf("Voodoo2 core: %s", message);
}

void thread_set_event(event_t *event) { if (event) event->signaled = true; }
void thread_reset_event(event_t *event) { if (event) event->signaled = false; }

void thread_wait_event(event_t *event, int timeout)
{
    (void)timeout;
    if (!event || !event->signaled)
        fatal("unexpected asynchronous wait in synchronous renderer\n");
}

void thread_wait_mutex(mutex_t *mutex)
{
    if (!mutex || mutex->locked) fatal("invalid synchronous renderer lock\n");
    mutex->locked = true;
}

void thread_release_mutex(mutex_t *mutex)
{
    if (!mutex || !mutex->locked) fatal("invalid synchronous renderer unlock\n");
    mutex->locked = false;
}

uint64_t plat_timer_read(void)
{
    return time_us_64();
}

/* Buffer layout of SST-1/CVG (86Box voodoo_recalc). */
void voodoo_recalc(voodoo_t *voodoo)
{
    uint32_t buffer_offset = ((voodoo->fbiInit2 >> 11) & 511) * 4096;
    voodoo->params.front_offset = voodoo->disp_buffer * buffer_offset;
    voodoo->back_offset = voodoo->draw_buffer * buffer_offset;
    voodoo->buffer_cutoff = TRIPLE_BUFFER ? buffer_offset * 4 : buffer_offset * 3;
    voodoo->params.aux_offset = buffer_offset * (TRIPLE_BUFFER ? 3 : 2);
    switch (voodoo->lfbMode & LFB_WRITE_MASK) {
    case LFB_WRITE_BACK:
        voodoo->fb_write_offset = voodoo->back_offset;
        voodoo->fb_write_buffer = voodoo->draw_buffer;
        break;
    case LFB_WRITE_FRONT:
        voodoo->fb_write_buffer = voodoo->disp_buffer;
        /* fallthrough */
    default:
        voodoo->fb_write_offset = voodoo->params.front_offset;
        break;
    }
    switch (voodoo->lfbMode & LFB_READ_MASK) {
    case LFB_READ_FRONT: voodoo->fb_read_offset = voodoo->params.front_offset; break;
    case LFB_READ_BACK: voodoo->fb_read_offset = voodoo->back_offset; break;
    case LFB_READ_AUX: voodoo->fb_read_offset = voodoo->params.aux_offset; break;
    default: voodoo->fb_read_offset = voodoo->fb_mask + 1; break;
    }
    if ((voodoo->params.fbzMode & FBZ_DRAW_MASK) == FBZ_DRAW_FRONT) {
        voodoo->params.draw_offset = voodoo->params.front_offset;
        voodoo->fb_draw_buffer = voodoo->disp_buffer;
    } else {
        voodoo->params.draw_offset = voodoo->back_offset;
        voodoo->fb_draw_buffer = voodoo->draw_buffer;
    }
    voodoo->block_width = ((voodoo->fbiInit1 >> 4) & 15) * 2;
    if (voodoo->fbiInit6 & (1u << 30)) voodoo->block_width += 1;
    if (voodoo->fbiInit1 & (1u << 24)) voodoo->block_width += 32;
    voodoo->row_width = voodoo->block_width * 32 * 2;
    voodoo->params.row_width = voodoo->row_width;
    voodoo->aux_row_width = voodoo->row_width;
    voodoo->params.aux_row_width = voodoo->aux_row_width;
}

void banshee_set_overlay_addr(void *opaque, uint32_t address)
{
    (void)opaque; (void)address;
    fatal("Banshee overlay requested on a Voodoo2\n");
}

/* Swaps complete at once: there is no asynchronous retrace in this model. */
void voodoo_wait_for_swap_complete(voodoo_t *device)
{
    if (!device->swap_pending) return;
    device->front_offset = device->swap_offset;
    device->swap_pending = 0;
    if (device->swap_count > 0) device->swap_count--;
    device->frame_count++;
}

void voodoo_port_vram_written(voodoo_t *device, uint32_t address, unsigned length)
{
    Voodoo2State *state = device->priv;
    if (state->gpu && length) voodoo2_gpu_cpu_wrote(state->gpu, address, address + length);
    /* Only writes into the visible front buffer change the picture. */
    uint64_t front = device->front_offset;
    uint64_t visible = (uint64_t)device->v_disp * device->row_width;
    if (length && address < front + visible && (uint64_t)address + length > front)
        state->display_dirty = true;
    for (uint32_t page = address >> 12; length && page <= (address + length - 1) >> 12 &&
         page < sizeof(state->changed); page++)
        state->changed[page] = changeframecount;
}

uint8_t *voodoo_port_vram_pointer(voodoo_t *device, uint32_t address, unsigned width)
{
    if (address <= device->fb_mask && width && width - 1 <= device->fb_mask - address)
        return device->fb_mem + address;
    Voodoo2State *state = device->priv;
    state->discarded = UINT32_MAX;
    return (uint8_t *)&state->discarded;
}

void voodoo_triangle(voodoo_t *voodoo, voodoo_params_t *params, int odd_even);

/* The CPU is about to write (or has written) the draw and aux buffers. */
static void cpu_draws(Voodoo2State *state)
{
    if (!state->gpu) return;
    voodoo_t *device = &state->device;
    uint32_t size = (uint32_t)(device->v_disp > 0 ? device->v_disp : 1) * device->row_width;
    voodoo2_gpu_cpu_wrote(state->gpu, device->params.draw_offset, device->params.draw_offset + size);
    voodoo2_gpu_cpu_wrote(state->gpu, device->params.aux_offset, device->params.aux_offset + size);
}

void voodoo_port_render_idle(voodoo_t *device)
{
    Voodoo2State *state = device->priv;
    if (state && state->gpu) voodoo2_gpu_finish(state->gpu, device);
}

void voodoo_port_texture_written(voodoo_t *device)
{
    Voodoo2State *state = device->priv;
    if (state) state->ck_valid = 0;
}

void voodoo_port_texture_decoded(voodoo_t *device, int tmu, int entry, uint32_t first, uint32_t end)
{
    Voodoo2State *state = device->priv;
    if (state && state->gpu) voodoo2_gpu_texture_decoded(state->gpu, (unsigned)tmu, (unsigned)entry, first, end);
}

/* One triangle.  Split: the helper core may take the odd lines while this core
 * draws the even ones; if it has not taken them by then, this core draws them
 * too.  Either way both halves are done before the next command. */
static uint32_t voodoo2_eval_argb_at(const voodoo_params_t *params, int32_t dx12_4, int32_t dy12_4)
{
    const int64_t r = ((int64_t)params->startR + ((int64_t)params->dRdX * dx12_4 + (int64_t)params->dRdY * dy12_4) / 16) >> 12;
    const int64_t g = ((int64_t)params->startG + ((int64_t)params->dGdX * dx12_4 + (int64_t)params->dGdY * dy12_4) / 16) >> 12;
    const int64_t b = ((int64_t)params->startB + ((int64_t)params->dBdX * dx12_4 + (int64_t)params->dBdY * dy12_4) / 16) >> 12;
    const int64_t a = ((int64_t)params->startA + ((int64_t)params->dAdX * dx12_4 + (int64_t)params->dAdY * dy12_4) / 16) >> 12;
    const uint32_t cr = (r < 0) ? 0u : (r > 255) ? 255u : (uint32_t)r;
    const uint32_t cg = (g < 0) ? 0u : (g > 255) ? 255u : (uint32_t)g;
    const uint32_t cb = (b < 0) ? 0u : (b > 255) ? 255u : (uint32_t)b;
    const uint32_t ca = (a < 0) ? 0u : (a > 255) ? 255u : (uint32_t)a;
    return (ca << 24) | (cr << 16) | (cg << 8) | cb;
}

static uint16_t voodoo2_eval_w_depth(int64_t w)
{
    if (w & INT64_C(0xffff00000000))
        return 0u;
    if (!(w & INT64_C(0xffff0000)))
        return 0xf001u;
    uint16_t val = (uint16_t)((uint32_t)w >> 16);
    int exp = 0;
    if (!(val & 0xff00u)) { exp += 8; val <<= 8; }
    if (!(val & 0xf000u)) { exp += 4; val <<= 4; }
    if (!(val & 0xc000u)) { exp += 2; val <<= 2; }
    if (!(val & 0x8000u)) { exp += 1; }
    const int mant = (int)((~(uint32_t)w >> (19 - exp)) & 0xfffu);
    const int32_t wd = (exp << 12) + mant + 1;
    return (wd > 0xffff) ? 0xffffu : (uint16_t)wd;
}

static uint16_t voodoo2_eval_z16_at(const voodoo_params_t *params, int32_t dx12_4, int32_t dy12_4)
{
    if (params->fbzMode & FBZ_DEPTH_SOURCE)
        return (uint16_t)(params->zaColor & 0xffffu);
    int32_t depth;
    if (params->fbzMode & FBZ_W_BUFFER) {
        const int64_t w = params->startW + (params->dWdX * (int64_t)dx12_4 + params->dWdY * (int64_t)dy12_4) / 16;
        depth = (int32_t)voodoo2_eval_w_depth(w);
    } else {
        const int64_t z = ((int64_t)params->startZ + ((int64_t)params->dZdX * dx12_4 + (int64_t)params->dZdY * dy12_4) / 16) >> 12;
        depth = (z < 0) ? 0 : (z > 65535) ? 65535 : (int32_t)z;
    }
    if (params->fbzMode & FBZ_DEPTH_BIAS) {
        depth += (int16_t)(params->zaColor & 0xffffu);
        if (depth < 0) depth = 0;
        if (depth > 65535) depth = 65535;
    }
    return (uint16_t)depth;
}

static uint32_t voodoo2_eval_fog_w_at(const voodoo_params_t *params, int32_t dx12_4, int32_t dy12_4, uint32_t *out_idx)
{
    const int64_t w = params->startW + (params->dWdX * (int64_t)dx12_4 + params->dWdY * (int64_t)dy12_4) / 16;
    const uint16_t wd = voodoo2_eval_w_depth(w);
    const uint32_t idx = (wd >> 10) & 0x3fu;
    if (out_idx) *out_idx = idx;
    int32_t fa = params->fogTable[idx].fog + ((params->fogTable[idx].dfog * ((wd >> 2) & 0xff)) >> 10);
    if (fa < 0) fa = 0;
    if (fa > 255) fa = 255;
    return (uint32_t)fa;
}

static bool voodoo2_eval_tmu_uvq(const voodoo_params_t *params, int tmu, uint32_t w, uint32_t h,
                                 const int32_t dxs[3], const int32_t dys[3],
                                 Voodoo2TriPacket *pkt)
{
    const bool persp = (params->textureMode[tmu] & TEXTUREMODE_TPERSP_ST) != 0u;
    int64_t ws[3] = { 1, 1, 1 };
    int64_t w_max = 1;
    if (persp) {
        for (unsigned i = 0u; i < 3u; ++i) {
            ws[i] = params->tmu[tmu].startW +
                    (params->tmu[tmu].dWdX * (int64_t)dxs[i] + params->tmu[tmu].dWdY * (int64_t)dys[i]) / 16;
            if (ws[i] <= 0)
                return false;
            if (i == 0u || ws[i] > w_max)
                w_max = ws[i];
        }
    }
    for (unsigned i = 0u; i < 3u; ++i) {
        const int64_t s_at = params->tmu[tmu].startS +
                             (params->tmu[tmu].dSdX * (int64_t)dxs[i] + params->tmu[tmu].dSdY * (int64_t)dys[i]) / 16;
        const int64_t t_at = params->tmu[tmu].startT +
                             (params->tmu[tmu].dTdX * (int64_t)dxs[i] + params->tmu[tmu].dTdY * (int64_t)dys[i]) / 16;
        int64_t u16 = 0, v16 = 0;
        uint32_t q16 = 65535u;
        if (persp) {
            /* s_at = (S/W)*2^32, ws[i] = (1/W)*2^32 -> S in [0..256], u16 = (S/256)*65536 = (s_at*256)/ws[i] */
            u16 = (s_at * 256) / ws[i];
            v16 = (t_at * 256) / ws[i];
            q16 = (uint32_t)((ws[i] * 65535) / w_max);
            if (q16 == 0u) q16 = 1u;
            if (q16 > 65535u) q16 = 65535u;
        } else {
            /* Affine: s_at = S*2^32 where S in [0..256] -> u16 = (S/256)*65536 = s_at >> 24 */
            u16 = s_at >> 24;
            v16 = t_at >> 24;
        }
        if (w < h) u16 = (u16 * (int64_t)h) / (int64_t)w;
        if (h < w) v16 = (v16 * (int64_t)w) / (int64_t)h;
        if (u16 < 0 || v16 < 0 || u16 > (int64_t)WGPU_TEXTURE_REPEAT_MAX || v16 > (int64_t)WGPU_TEXTURE_REPEAT_MAX)
            return false;
        pkt->v[i].u16_16 = (uint32_t)u16;
        pkt->v[i].v16_16 = (uint32_t)v16;
        pkt->v[i].q16    = q16;
    }
    return true;
}

static inline uint16_t voodoo2_pack_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)((((uint16_t)(r >> 3)) << 11) | (((uint16_t)(g >> 2)) << 5) | (uint16_t)(b >> 3));
}

static inline uint16_t voodoo2_pack_argb4444(uint8_t a, uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)((((uint16_t)(a >> 4)) << 12) | (((uint16_t)(r >> 4)) << 8) |
                      (((uint16_t)(g >> 4)) << 4) | (uint16_t)(b >> 4));
}

static bool voodoo2_select_tmu_lod(const voodoo_params_t *params, int tmu,
                                   int32_t dxB, int32_t dyB, int32_t dxC, int32_t dyC,
                                   bool allow_split_trilin,
                                   uint32_t *out_lod, uint32_t *out_trilin_frac)
{
    const uint32_t tlod = params->tLOD[tmu];
    const bool trilin = (params->textureMode[tmu] & TEXTUREMODE_TRILINEAR) != 0u;
    if (out_trilin_frac) *out_trilin_frac = 0u;
    /* P98b/P201: Allow LOD_TMULTIBASEADDR, non-trilinear LOD_SPLIT/LOD_ODD, and 2-TMU split trilinear
     * (allow_split_trilin=true when TMU0 holds even LODs and TMU1 holds odd LODs); fail closed on
     * single-TMU TRILINEAR|LOD_SPLIT (missing alternate parity mip) or unsupported bit 23. */
    if ((trilin && (tmu != 0 || !out_trilin_frac || (!allow_split_trilin && (tlod & (LOD_ODD | LOD_SPLIT))))) ||
        (tlod & (1u << 23)))
        return false;

    uint32_t lod_min = (tlod >> 2) & 15u;
    uint32_t lod_max = (tlod >> 8) & 15u;
    if (lod_min > 8u) lod_min = 8u;
    if (lod_max > 8u) lod_max = 8u;
    if (lod_min > lod_max)
        return false;
    if (lod_min == lod_max) {
        *out_lod = lod_min;
        return true;
    }

    /* Multi-LOD mipmap selection (lod_min < lod_max): compute integer log2 texel footprint. */
    const bool persp = (params->textureMode[tmu] & TEXTUREMODE_TPERSP_ST) != 0u;
    int64_t w_scale = (int64_t)1 << 32;
    if (persp) {
        const int32_t dxs[3] = { 0, dxB, dxC };
        const int32_t dys[3] = { 0, dyB, dyC };
        int64_t w_min = 0, w_max = 0, w_sum = 0;
        for (unsigned i = 0u; i < 3u; ++i) {
            const int64_t wv = params->tmu[tmu].startW +
                               (params->tmu[tmu].dWdX * (int64_t)dxs[i] + params->tmu[tmu].dWdY * (int64_t)dys[i]) / 16;
            if (wv <= 0)
                return false;
            if (i == 0u || wv < w_min) w_min = wv;
            if (i == 0u || wv > w_max) w_max = wv;
            w_sum += wv;
        }
        /* Fail closed to 86Box per-pixel mipmap selection when perspective W varies >2x (or >1.25x for trilinear). */
        if (w_max > w_min * 2 || (trilin && w_max * 4 > w_min * 5))
            return false;
        w_scale = w_sum / 3;
        if (w_scale <= 0)
            return false;
    }

    const int32_t bias_raw = (int32_t)((int8_t)(((tlod >> 12) & 0x3Fu) << 2)) >> 2;
    if (!persp) {
        /* P208: Use 86Box's exact 8.8 fixed-point voodoo_triangle_lod_base() so affine
         * integer LOD and 8-bit trilinear lod_frac match 86Box CPU bit-for-bit! */
        int32_t lod_8 = voodoo_triangle_lod_base(params, tmu) + bias_raw * 64;
        if (lod_8 < (int32_t)(lod_min << 8)) lod_8 = (int32_t)(lod_min << 8);
        if (lod_8 > (int32_t)(lod_max << 8)) lod_8 = (int32_t)(lod_max << 8);
        *out_lod = (uint32_t)(lod_8 >> 8);
        if (trilin)
            *out_trilin_frac = (uint32_t)(lod_8 & 0xFFu);
        return true;
    }
    int64_t grads[4] = {
        params->tmu[tmu].dSdX, params->tmu[tmu].dTdX,
        params->tmu[tmu].dSdY, params->tmu[tmu].dTdY
    };
    uint64_t max_g = 0u;
    for (unsigned i = 0u; i < 4u; ++i) {
        const uint64_t ag = (grads[i] < 0) ? (uint64_t)(-grads[i]) : (uint64_t)grads[i];
        if (ag > max_g) max_g = ag;
    }
    if (trilin) {
        /* 8.8 fixed-point LOD with 8-bit fractional blend between lod and lod+1 (P97). */
        uint64_t step_8 = (w_scale >= 256) ? (max_g / (uint64_t)(w_scale >> 8)) : (256u << 8);
        int32_t lod = 0;
        uint32_t frac = 0u;
        if (step_8 > 256u) {
            while (step_8 >= (512u << lod) && lod < 8)
                lod++;
            if (lod < 8) {
                const uint64_t base = (uint64_t)256u << lod;
                frac = (uint32_t)((step_8 - base) >> lod);
                if (frac > 255u) frac = 255u;
            }
        }
        int32_t lod_8 = (lod << 8) + (int32_t)frac + bias_raw * 64;
        if (lod_8 < (int32_t)(lod_min << 8)) lod_8 = (int32_t)(lod_min << 8);
        if (lod_8 > (int32_t)(lod_max << 8)) lod_8 = (int32_t)(lod_max << 8);
        *out_lod = (uint32_t)(lod_8 >> 8);
        *out_trilin_frac = (uint32_t)(lod_8 & 0xFFu);
        return true;
    }
    /* Convert 32.32 gradient to texels/pixel (integer floor): perspective / w_scale. */
    uint64_t step = max_g / (uint64_t)w_scale;
    int32_t lod = 0;
    while (step > 1u && lod < 8) {
        step >>= 1;
        lod++;
    }
    /* Apply 6-bit signed tLOD bias (4.2 fixed point in bits [17:12]). */
    lod += (bias_raw >> 2);
    if (lod < (int32_t)lod_min) lod = (int32_t)lod_min;
    if (lod > (int32_t)lod_max) lod = (int32_t)lod_max;
    *out_lod = (uint32_t)lod;
    return true;
}

static inline uint16_t voodoo2_pack_argb1555(bool opaque, uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)((opaque ? 0x8000u : 0u) | (((uint16_t)(r >> 3)) << 10) |
                      (((uint16_t)(g >> 3)) << 5) | (uint16_t)(b >> 3));
}

static inline bool voodoo2_format_has_alpha(int fmt)
{
    return fmt == TEX_A8 || fmt == TEX_AI8 || fmt == TEX_APAL8 ||
           fmt == TEX_ARGB8332 || fmt == TEX_A8Y4I2Q2 ||
           fmt == TEX_ARGB1555 || fmt == TEX_ARGB4444 ||
           fmt == TEX_A8I8 || fmt == TEX_APAL88;
}

static bool voodoo2_stage_tmu_texture(const Voodoo2State *state, const voodoo_t *device,
                                      const voodoo_params_t *params, int tmu, uint32_t lod,
                                      bool chromakey,
                                      uint32_t *out_w, uint32_t *out_h, uint32_t *out_flags)
{
    if ((tmu != 0 && tmu != 1) || !device->tex_mem[tmu] ||
        state->tex_bytes < 4096u || (state->tex_bytes & (state->tex_bytes - 1u)) != 0u)
        return false;
    const uint32_t tex_w = (uint32_t)(params->tex_w_mask[tmu][lod] + 1);
    const uint32_t tex_h = (uint32_t)(params->tex_h_mask[tmu][lod] + 1);
    if (tex_w == 0u || tex_h == 0u || tex_w > 256u || tex_h > 256u ||
        (tex_w & (tex_w - 1u)) != 0u || (tex_h & (tex_h - 1u)) != 0u)
        return false;
    if (tex_w * tex_h * 2u > VOODOO2_TEX_STAGE_BYTES)
        return false;

    const int fmt = params->tformat[tmu];
    if (chromakey && voodoo2_format_has_alpha(fmt))
        return false;
    const uint8_t ck_r = (uint8_t)params->chromaKey_r;
    const uint8_t ck_g = (uint8_t)params->chromaKey_g;
    const uint8_t ck_b = (uint8_t)params->chromaKey_b;

    const uint32_t tex_mask = state->tex_bytes - 1u;
    uint32_t tex_addr = params->tex_base[tmu][lod] & tex_mask;
    const uint32_t shift = (uint32_t)params->tex_shift[tmu][lod];
    if (shift > 10u)
        return false;
    const uint32_t row_stride = 1u << (shift + ((fmt & 8) ? 1u : 0u));
    const uint8_t *tmem = device->tex_mem[tmu];
    uint16_t *dst = (uint16_t *)(device->fb_mem + VOODOO2_TEX_STAGE_OFFSET);
    uint32_t fmt_flags = chromakey ? (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_SAMPLE_ALPHA) : 0u;

    if (fmt == 0x0A || fmt == TEX_ARGB1555 || fmt == TEX_ARGB4444) {
        if (!chromakey) {
            if (fmt == TEX_ARGB1555)      fmt_flags = WGPU_TEXTURE_ARGB1555;
            else if (fmt == TEX_ARGB4444) fmt_flags = WGPU_TEXTURE_ARGB4444;
        }
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint32_t off = (tex_addr + x * 2u) & tex_mask;
                const uint16_t v16 = (uint16_t)tmem[off] | ((uint16_t)tmem[(off + 1u) & tex_mask] << 8);
                if (chromakey) {
                    const uint8_t r5 = (uint8_t)((v16 >> 11) & 0x1Fu);
                    const uint8_t g6 = (uint8_t)((v16 >> 5) & 0x3Fu);
                    const uint8_t b5 = (uint8_t)(v16 & 0x1Fu);
                    const uint8_t r = (uint8_t)((r5 << 3) | (r5 >> 2));
                    const uint8_t g = (uint8_t)((g6 << 2) | (g6 >> 4));
                    const uint8_t b = (uint8_t)((b5 << 3) | (b5 >> 2));
                    const bool match = (r == ck_r && g == ck_g && b == ck_b);
                    dst[y * tex_w + x] = voodoo2_pack_argb1555(!match, r, g, b);
                } else {
                    dst[y * tex_w + x] = v16;
                }
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_PAL8) {
        const rgba_u *pal = device->palette[tmu];
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint8_t idx = tmem[(tex_addr + x) & tex_mask];
                const uint8_t r = pal[idx].rgba.r, g = pal[idx].rgba.g, b = pal[idx].rgba.b;
                dst[y * tex_w + x] = chromakey
                    ? voodoo2_pack_argb1555(!(r == ck_r && g == ck_g && b == ck_b), r, g, b)
                    : voodoo2_pack_rgb565(r, g, b);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_APAL88) {
        const rgba_u *pal = device->palette[tmu];
        fmt_flags = WGPU_TEXTURE_ARGB4444;
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint32_t off = (tex_addr + x * 2u) & tex_mask;
                const uint8_t idx = tmem[off];
                const uint8_t a   = tmem[(off + 1u) & tex_mask];
                dst[y * tex_w + x] = voodoo2_pack_argb4444(a, pal[idx].rgba.r, pal[idx].rgba.g, pal[idx].rgba.b);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_RGB332) {
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint8_t dat = tmem[(tex_addr + x) & tex_mask];
                const uint8_t r = (uint8_t)(((dat >> 5) & 7u) * 255u / 7u);
                const uint8_t g = (uint8_t)(((dat >> 2) & 7u) * 255u / 7u);
                const uint8_t b = (uint8_t)((dat & 3u) * 255u / 3u);
                dst[y * tex_w + x] = chromakey
                    ? voodoo2_pack_argb1555(!(r == ck_r && g == ck_g && b == ck_b), r, g, b)
                    : voodoo2_pack_rgb565(r, g, b);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_I8) {
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint8_t dat = tmem[(tex_addr + x) & tex_mask];
                dst[y * tex_w + x] = chromakey
                    ? voodoo2_pack_argb1555(!(dat == ck_r && dat == ck_g && dat == ck_b), dat, dat, dat)
                    : voodoo2_pack_rgb565(dat, dat, dat);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_Y4I2Q2) {
        const rgba_u *pal = device->ncc_lookup[tmu][(params->textureMode[tmu] & TEXTUREMODE_NCC_SEL) ? 1 : 0];
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint8_t idx = tmem[(tex_addr + x) & tex_mask];
                const uint8_t r = pal[idx].rgba.r, g = pal[idx].rgba.g, b = pal[idx].rgba.b;
                dst[y * tex_w + x] = chromakey
                    ? voodoo2_pack_argb1555(!(r == ck_r && g == ck_g && b == ck_b), r, g, b)
                    : voodoo2_pack_rgb565(r, g, b);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_A8) {
        fmt_flags = WGPU_TEXTURE_ARGB4444;
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint8_t dat = tmem[(tex_addr + x) & tex_mask];
                dst[y * tex_w + x] = voodoo2_pack_argb4444(dat, dat, dat, dat);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_AI8) {
        fmt_flags = WGPU_TEXTURE_ARGB4444;
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint8_t dat = tmem[(tex_addr + x) & tex_mask];
                const uint16_t a4 = (uint16_t)((dat >> 4) & 0xFu);
                const uint16_t i4 = (uint16_t)(dat & 0xFu);
                dst[y * tex_w + x] = (uint16_t)((a4 << 12) | (i4 << 8) | (i4 << 4) | i4);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_APAL8) {
        const rgba_u *pal = device->palette[tmu];
        fmt_flags = WGPU_TEXTURE_ARGB4444;
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint8_t dat = tmem[(tex_addr + x) & tex_mask];
                const uint8_t pr = pal[dat].rgba.r, pg = pal[dat].rgba.g, pb = pal[dat].rgba.b;
                const uint8_t r = (uint8_t)(((pr & 3u) << 6) | ((pg & 0xf0u) >> 2) | (pr & 3u));
                const uint8_t g = (uint8_t)(((pg & 0xfu) << 4) | ((pb & 0xc0u) >> 4) | ((pg & 0xfu) >> 2));
                const uint8_t b = (uint8_t)(((pb & 0x3fu) << 2) | ((pb & 0x30u) >> 4));
                const uint8_t a = (uint8_t)((pr & 0xfcu) | ((pr & 0xc0u) >> 6));
                dst[y * tex_w + x] = voodoo2_pack_argb4444(a, r, g, b);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_ARGB8332) {
        fmt_flags = WGPU_TEXTURE_ARGB4444;
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint32_t off = (tex_addr + x * 2u) & tex_mask;
                const uint8_t lo = tmem[off];
                const uint8_t a  = tmem[(off + 1u) & tex_mask];
                const uint8_t r = (uint8_t)(((lo >> 5) & 7u) * 255u / 7u);
                const uint8_t g = (uint8_t)(((lo >> 2) & 7u) * 255u / 7u);
                const uint8_t b = (uint8_t)((lo & 3u) * 255u / 3u);
                dst[y * tex_w + x] = voodoo2_pack_argb4444(a, r, g, b);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_A8Y4I2Q2) {
        const rgba_u *pal = device->ncc_lookup[tmu][(params->textureMode[tmu] & TEXTUREMODE_NCC_SEL) ? 1 : 0];
        fmt_flags = WGPU_TEXTURE_ARGB4444;
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint32_t off = (tex_addr + x * 2u) & tex_mask;
                const uint8_t idx = tmem[off];
                const uint8_t a   = tmem[(off + 1u) & tex_mask];
                dst[y * tex_w + x] = voodoo2_pack_argb4444(a, pal[idx].rgba.r, pal[idx].rgba.g, pal[idx].rgba.b);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else if (fmt == TEX_A8I8) {
        fmt_flags = WGPU_TEXTURE_ARGB4444;
        for (uint32_t y = 0u; y < tex_h; ++y) {
            for (uint32_t x = 0u; x < tex_w; ++x) {
                const uint32_t off = (tex_addr + x * 2u) & tex_mask;
                const uint8_t i = tmem[off];
                const uint8_t a = tmem[(off + 1u) & tex_mask];
                dst[y * tex_w + x] = voodoo2_pack_argb4444(a, i, i, i);
            }
            tex_addr = (tex_addr + row_stride) & tex_mask;
        }
    } else {
        return false;
    }

    *out_w = tex_w;
    *out_h = tex_h;
    *out_flags = fmt_flags;
    return true;
}

static void voodoo2_bake_stage_alpha4(uint16_t *stage, uint32_t count, uint32_t fmt_flags, uint32_t a4)
{
    const uint16_t a_bits = (uint16_t)((a4 & 0xFu) << 12);
    for (uint32_t p = 0u; p < count; ++p) {
        const uint16_t v = stage[p];
        if (fmt_flags & WGPU_TEXTURE_ARGB4444) {
            stage[p] = (uint16_t)(a_bits | (v & 0x0FFFu));
        } else if (fmt_flags & WGPU_TEXTURE_ARGB1555) {
            const uint16_t r4 = (v >> 11) & 0xFu;
            const uint16_t g4 = (v >> 6) & 0xFu;
            const uint16_t b4 = (v >> 1) & 0xFu;
            stage[p] = (uint16_t)(a_bits | (r4 << 8) | (g4 << 4) | b4);
        } else {
            const uint16_t r4 = (v >> 12) & 0xFu;
            const uint16_t g4 = (v >> 7) & 0xFu;
            const uint16_t b4 = (v >> 1) & 0xFu;
            stage[p] = (uint16_t)(a_bits | (r4 << 8) | (g4 << 4) | b4);
        }
    }
}

static uint32_t voodoo2_clip_tri_rect(const voodoo_params_t *params, Voodoo2ClipPt out_poly[7])
{
    out_poly[0].x = params->vertexAx; out_poly[0].y = params->vertexAy;
    out_poly[1].x = params->vertexBx; out_poly[1].y = params->vertexBy;
    out_poly[2].x = params->vertexCx; out_poly[2].y = params->vertexCy;
    if (!(params->fbzMode & 1u))
        return 3u;
    if ((int32_t)params->clipLeft >= (int32_t)params->clipRight ||
        (int32_t)params->clipLowY >= (int32_t)params->clipHighY)
        return 0u;
    const int32_t x_min = (int32_t)params->clipLeft << 4;
    const int32_t x_max = (int32_t)params->clipRight << 4;
    const int32_t y_min = (int32_t)params->clipLowY << 4;
    const int32_t y_max = (int32_t)params->clipHighY << 4;
    bool all_in = true;
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (out_poly[i].x < x_min || out_poly[i].x > x_max ||
            out_poly[i].y < y_min || out_poly[i].y > y_max) {
            all_in = false;
            break;
        }
    }
    if (all_in)
        return 3u;

    Voodoo2ClipPt buf_a[7], buf_b[7];
    for (uint32_t i = 0u; i < 3u; ++i) buf_a[i] = out_poly[i];
    uint32_t n = 3u;
    for (uint32_t edge = 0u; edge < 4u && n >= 3u; ++edge) {
        const Voodoo2ClipPt *in = (edge & 1u) ? buf_b : buf_a;
        Voodoo2ClipPt *out = (edge & 1u) ? buf_a : buf_b;
        uint32_t out_n = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            const Voodoo2ClipPt p0 = in[(i == 0u) ? (n - 1u) : (i - 1u)];
            const Voodoo2ClipPt p1 = in[i];
            const bool in0 = (edge == 0u) ? (p0.x >= x_min) :
                             (edge == 1u) ? (p0.x <= x_max) :
                             (edge == 2u) ? (p0.y >= y_min) : (p0.y <= y_max);
            const bool in1 = (edge == 0u) ? (p1.x >= x_min) :
                             (edge == 1u) ? (p1.x <= x_max) :
                             (edge == 2u) ? (p1.y >= y_min) : (p1.y <= y_max);
            if (in0 != in1) {
                Voodoo2ClipPt pt;
                if (edge == 0u || edge == 1u) {
                    const int32_t bx = (edge == 0u) ? x_min : x_max;
                    const int64_t denom = (int64_t)p1.x - (int64_t)p0.x;
                    pt.x = bx;
                    pt.y = (denom != 0)
                        ? (p0.y + (int32_t)(((int64_t)(p1.y - p0.y) * (int64_t)(bx - p0.x)) / denom))
                        : p0.y;
                } else {
                    const int32_t by = (edge == 2u) ? y_min : y_max;
                    const int64_t denom = (int64_t)p1.y - (int64_t)p0.y;
                    pt.y = by;
                    pt.x = (denom != 0)
                        ? (p0.x + (int32_t)(((int64_t)(p1.x - p0.x) * (int64_t)(by - p0.y)) / denom))
                        : p0.x;
                }
                if (out_n < 7u && (out_n == 0u || out[out_n - 1u].x != pt.x || out[out_n - 1u].y != pt.y))
                    out[out_n++] = pt;
            }
            if (in1 && out_n < 7u && (out_n == 0u || out[out_n - 1u].x != p1.x || out[out_n - 1u].y != p1.y))
                out[out_n++] = p1;
        }
        if (out_n > 1u && out[out_n - 1u].x == out[0].x && out[out_n - 1u].y == out[0].y)
            out_n--;
        n = out_n;
    }
    if (n < 3u)
        return 0u;
    for (uint32_t i = 0u; i < n; ++i)
        out_poly[i] = buf_a[i];
    return n;
}

static uint32_t voodoo2_tmu_addr_flags(const voodoo_params_t *params, int tmu)
{
    const bool clamp_s = (params->textureMode[tmu] & TEXTUREMODE_TCLAMPS) != 0u;
    const bool clamp_t = (params->textureMode[tmu] & TEXTUREMODE_TCLAMPT) != 0u;
    const bool mirror_s = !clamp_s && ((params->tLOD[tmu] & LOD_TMIRROR_S) != 0u);
    const bool mirror_t = !clamp_t && ((params->tLOD[tmu] & LOD_TMIRROR_T) != 0u);
    uint32_t f = 0u;
    if (mirror_s) f |= WGPU_TEXTURE_MIRROR_U;
    if (mirror_t) f |= WGPU_TEXTURE_MIRROR_V;
    if (!clamp_s && !mirror_s && !clamp_t && !mirror_t) {
        f |= WGPU_TEXTURE_REPEAT;
    } else {
        if (!clamp_s && !mirror_s) f |= WGPU_TEXTURE_REPEAT_U;
        if (!clamp_t && !mirror_t) f |= WGPU_TEXTURE_REPEAT_V;
    }
    return f;
}

static void voodoo2_invert_stage_alpha(uint16_t *dst, uint32_t count, uint32_t fmt_flags)
{
    if (fmt_flags & WGPU_TEXTURE_ARGB1555) {
        for (uint32_t k = 0u; k < count; ++k)
            dst[k] ^= 0x8000u;
    } else if (fmt_flags & WGPU_TEXTURE_ARGB4444) {
        for (uint32_t k = 0u; k < count; ++k) {
            const uint16_t a = (uint16_t)(15u - ((dst[k] >> 12) & 0xFu));
            dst[k] = (uint16_t)((a << 12) | (dst[k] & 0x0FFFu));
        }
    }
}

/* P201/P208: Exact classification of bilinear chromakey against 86Box's 4-bit
 * truncating >> 8 bilinear filter (vid_voodoo_render.c:428, 1389).
 *   - ALL_KEY: every staged texel equals chromaKey -> 0 pixels drawn.
 *   - NONE_POSSIBLE: chromaKey lies strictly outside the full-texture RGB888 bbox ->
 *     no bilinear pixel can ever equal chromaKey (disable chromakey safely).
 *   - SEPARABLE: key texels exist AND for at least one non-empty channel subset
 *     M in {R, G, B, R+G, R+B, G+B, R+G+B}, max_{nonkey}(sum_M) < sum_M(ck).
 *     Because floor(A/256) + floor(B/256) <= floor((A+B)/256), ANY 2x2 quad with
 *     >= 1 active non-key corner satisfies sum_M(tex) <= sum_M(ck) - 1 < sum_M(ck),
 *     so staging key texels as ARGB1555(A=0, ck_rgb) and non-key as ARGB1555(A=1, rgb)
 *     with WGPU_TEXTURE_FILTER_LINEAR | WGPU_TEXTURE_SAMPLE_ALPHA + ALPHA_TEST(GREATER, 0)
 *     is mathematically exact against 86Box.
 *   - INTERIOR_CPU: chromaKey lies inside S_nonkey's bbox (or below min_nonkey where
 *     >> 8 truncation can round a tiny non-key contribution down to chromaKey) -> CPU fallback. */
typedef enum {
    V2_CK_NONE_POSSIBLE = 0,
    V2_CK_ALL_KEY       = 1,
    V2_CK_SEPARABLE     = 2,
    V2_CK_INTERIOR_CPU  = 3
} Voodoo2BilinearCkKind;

static Voodoo2BilinearCkKind voodoo2_analyze_bilinear_ck(const uint16_t *dst, uint32_t count,
                                                         uint32_t fmt_flags,
                                                         uint8_t ck_r, uint8_t ck_g, uint8_t ck_b)
{
    if ((fmt_flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444)) != 0u || count == 0u)
        return V2_CK_INTERIOR_CPU;
    uint8_t min_r = 255u, max_r = 0u, min_g = 255u, max_g = 0u, min_b = 255u, max_b = 0u;
    uint32_t nk_max[7] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    bool has_key = false, has_nonkey = false;
    for (uint32_t k = 0u; k < count; ++k) {
        const uint16_t v = dst[k];
        const uint8_t r5 = (uint8_t)((v >> 11) & 0x1Fu);
        const uint8_t g6 = (uint8_t)((v >> 5) & 0x3Fu);
        const uint8_t b5 = (uint8_t)(v & 0x1Fu);
        const uint8_t r8 = (uint8_t)((r5 << 3) | (r5 >> 2));
        const uint8_t g8 = (uint8_t)((g6 << 2) | (g6 >> 4));
        const uint8_t b8 = (uint8_t)((b5 << 3) | (b5 >> 2));
        if (r8 < min_r) min_r = r8;
        if (r8 > max_r) max_r = r8;
        if (g8 < min_g) min_g = g8;
        if (g8 > max_g) max_g = g8;
        if (b8 < min_b) min_b = b8;
        if (b8 > max_b) max_b = b8;
        if (r8 == ck_r && g8 == ck_g && b8 == ck_b) {
            has_key = true;
        } else {
            has_nonkey = true;
            const uint32_t s[7] = {
                r8, g8, b8,
                (uint32_t)r8 + g8, (uint32_t)r8 + b8, (uint32_t)g8 + b8,
                (uint32_t)r8 + g8 + b8
            };
            for (unsigned m = 0u; m < 7u; ++m) {
                if (s[m] > nk_max[m]) nk_max[m] = s[m];
            }
        }
    }
    if (!has_nonkey)
        return V2_CK_ALL_KEY;
    if (ck_r < min_r || ck_r > max_r ||
        ck_g < min_g || ck_g > max_g ||
        ck_b < min_b || ck_b > max_b)
        return V2_CK_NONE_POSSIBLE;
    if (!has_key)
        return V2_CK_INTERIOR_CPU;
    const uint32_t ck_s[7] = {
        ck_r, ck_g, ck_b,
        (uint32_t)ck_r + ck_g, (uint32_t)ck_r + ck_b, (uint32_t)ck_g + ck_b,
        (uint32_t)ck_r + ck_g + ck_b
    };
    for (unsigned m = 0u; m < 7u; ++m) {
        if (nk_max[m] < ck_s[m])
            return V2_CK_SEPARABLE;
    }
    return V2_CK_INTERIOR_CPU;
}

static uint32_t voodoo2_abs_diff_u32(uint32_t a, uint32_t b)
{
    return (a > b) ? (a - b) : (b - a);
}

/* P201/P208: Adaptive longest-W-error edge bisection for steep or oscillating FOG_W.
 * Splits only the single worst edge into 2 children (up to depth 7 / VOODOO2_MAX_SUB = 128),
 * checking both edge/centroid fog errors AND intermediate fogTable[lo..hi] extrema so
 * oscillating peaks/valleys between vertices are always detected and subdivided cleanly. */
static bool voodoo2_subdivide_fog_w(const voodoo_params_t *params, const Voodoo2ClipPt tri[3],
                                    int depth, Voodoo2ClipPt out[][3], uint32_t *out_count, uint32_t max_out)
{
    uint32_t f[3], idx[3];
    for (unsigned i = 0u; i < 3u; ++i)
        f[i] = voodoo2_eval_fog_w_at(params, tri[i].x - params->vertexAx, tri[i].y - params->vertexAy, &idx[i]);
    uint32_t lo = idx[0], hi = idx[0];
    uint32_t f_min = f[0], f_max = f[0];
    for (unsigned i = 1u; i < 3u; ++i) {
        if (idx[i] < lo) lo = idx[i];
        if (idx[i] > hi) hi = idx[i];
        if (f[i] < f_min) f_min = f[i];
        if (f[i] > f_max) f_max = f[i];
    }

    bool zero_mismatch = false;
    bool interior_extremum = false;
    if (f[0] == 0u && f[1] == 0u && f[2] == 0u) {
        for (uint32_t ti = lo; ti <= hi; ++ti) {
            if (params->fogTable[ti].fog != 0 || params->fogTable[ti].dfog != 0) {
                zero_mismatch = true;
                break;
            }
        }
        if (!zero_mismatch) {
            if (*out_count >= max_out) return false;
            out[*out_count][0] = tri[0];
            out[*out_count][1] = tri[1];
            out[*out_count][2] = tri[2];
            (*out_count)++;
            return true;
        }
    } else if (hi == lo) {
        if (*out_count >= max_out) return false;
        out[*out_count][0] = tri[0];
        out[*out_count][1] = tri[1];
        out[*out_count][2] = tri[2];
        (*out_count)++;
        return true;
    } else if (hi - lo > 1u) {
        for (uint32_t ti = lo + 1u; ti < hi; ++ti) {
            const uint32_t tf = (uint32_t)(params->fogTable[ti].fog < 0 ? 0 : params->fogTable[ti].fog);
            if (tf + 2u < f_min || tf > f_max + 2u) {
                interior_extremum = true;
                break;
            }
        }
    }

    const Voodoo2ClipPt m[3] = {
        { (tri[0].x + tri[1].x) >> 1, (tri[0].y + tri[1].y) >> 1 },
        { (tri[1].x + tri[2].x) >> 1, (tri[1].y + tri[2].y) >> 1 },
        { (tri[2].x + tri[0].x) >> 1, (tri[2].y + tri[0].y) >> 1 }
    };
    const Voodoo2ClipPt mc = { (tri[0].x + tri[1].x + tri[2].x) / 3, (tri[0].y + tri[1].y + tri[2].y) / 3 };
    uint32_t e_edge[3];
    uint32_t max_err = 0u;
    for (unsigned e = 0u; e < 3u; ++e) {
        const unsigned a = e, b = (e + 1u) % 3u;
        const uint32_t fm = voodoo2_eval_fog_w_at(params, m[e].x - params->vertexAx, m[e].y - params->vertexAy, NULL);
        e_edge[e] = voodoo2_abs_diff_u32(fm, (f[a] + f[b] + 1u) >> 1);
        if (e_edge[e] > max_err) max_err = e_edge[e];
    }
    const uint32_t fmc = voodoo2_eval_fog_w_at(params, mc.x - params->vertexAx, mc.y - params->vertexAy, NULL);
    const uint32_t ec = voodoo2_abs_diff_u32(fmc, (f[0] + f[1] + f[2] + 1u) / 3u);
    if (ec > max_err) max_err = ec;

    if (!zero_mismatch && !interior_extremum && max_err <= 2u) {
        if (*out_count >= max_out) return false;
        out[*out_count][0] = tri[0];
        out[*out_count][1] = tri[1];
        out[*out_count][2] = tri[2];
        (*out_count)++;
        return true;
    }

    /* Choose the single best edge to bisect (highest W-index span / midpoint fog error). */
    int best_e = -1;
    uint64_t best_score = 0u;
    for (unsigned e = 0u; e < 3u; ++e) {
        const unsigned a = e, b = (e + 1u) % 3u;
        if ((m[e].x == tri[a].x && m[e].y == tri[a].y) ||
            (m[e].x == tri[b].x && m[e].y == tri[b].y))
            continue; /* Edge reached 1/16 px resolution */
        const uint32_t span = voodoo2_abs_diff_u32(idx[a], idx[b]);
        const uint32_t dx = (uint32_t)((tri[a].x > tri[b].x) ? (tri[a].x - tri[b].x) : (tri[b].x - tri[a].x));
        const uint32_t dy = (uint32_t)((tri[a].y > tri[b].y) ? (tri[a].y - tri[b].y) : (tri[b].y - tri[a].y));
        const uint64_t score = ((uint64_t)span << 32) | ((uint64_t)e_edge[e] << 20) | (uint64_t)(dx + dy);
        if (best_e < 0 || score > best_score) {
            best_e = (int)e;
            best_score = score;
        }
    }
    if (best_e < 0) {
        /* Triangle is sub-pixel degenerate: emit as single leaf. */
        if (*out_count >= max_out) return false;
        out[*out_count][0] = tri[0];
        out[*out_count][1] = tri[1];
        out[*out_count][2] = tri[2];
        (*out_count)++;
        return true;
    }
    if (depth >= 16 || *out_count + 2u > max_out)
        return false;

    const unsigned a = (unsigned)best_e;
    const unsigned b = (a + 1u) % 3u;
    const unsigned c = (a + 2u) % 3u;
    const Voodoo2ClipPt sub0[3] = { tri[a], m[a], tri[c] };
    const Voodoo2ClipPt sub1[3] = { m[a], tri[b], tri[c] };
    return voodoo2_subdivide_fog_w(params, sub0, depth + 1, out, out_count, max_out) &&
           voodoo2_subdivide_fog_w(params, sub1, depth + 1, out, out_count, max_out);
}

/* P211: Reusable color & depth snapshot buffers for atomic rollback on mid-draw failure. */
static bool voodoo2_ensure_rollback(Voodoo2State *state, uint32_t need_px)
{
    if (need_px <= state->rollback_cap)
        return true;
    uint32_t cap = state->rollback_cap ? state->rollback_cap : 4096u;
    while (cap < need_px) {
        if (cap > (1u << 22))
            return false;
        cap <<= 1;
    }
    uint16_t *nc = (uint16_t *)calloc(cap, sizeof(uint16_t));
    uint16_t *nd = (uint16_t *)calloc(cap, sizeof(uint16_t));
    uint16_t *np = (uint16_t *)calloc(cap, sizeof(uint16_t));
    if (!nc || !nd || !np) {
        free(nc);
        free(nd);
        free(np);
        return false;
    }
    free(state->rollback_color);
    free(state->rollback_depth);
    free(state->rollback_post_depth);
    state->rollback_color = nc;
    state->rollback_depth = nd;
    state->rollback_post_depth = np;
    state->rollback_cap = cap;
    return true;
}

/* P215/P218: Configure follow-up pass (Pass 2/3/4) depth test so it modifies ONLY fragments accepted by Pass 1. */
static void voodoo2_setup_followup_depth(Voodoo2TriPacket *p, bool use_exact_z_mask)
{
    if (!(p->fbzmode & VOODOO2_FBZMODE_DEPTH_EN))
        return;
    if (use_exact_z_mask) {
        p->v[0].z16 = 1u;
        p->v[1].z16 = 1u;
        p->v[2].z16 = 1u;
        p->depth_cmp = WGPU_DEPTH_EQUAL;
        p->fbzmode &= ~VOODOO2_FBZMODE_DEPTH_WR;
        return;
    }
    if (p->fbzmode & VOODOO2_FBZMODE_DEPTH_WR) {
        if (p->depth_cmp == WGPU_DEPTH_NEVER) {
            p->fbzmode &= ~VOODOO2_FBZMODE_DEPTH_WR;
        } else if (p->depth_cmp == WGPU_DEPTH_LESS ||
                   p->depth_cmp == WGPU_DEPTH_GREATER ||
                   p->depth_cmp == WGPU_DEPTH_NOT_EQUAL) {
            /* Strict/irreflexive comparators cannot reuse DEPTH_EQUAL on raw Z because pre-existing
             * Z == incoming Z was rejected by Pass 1. Between Pass 1 and Pass 2+, aux_offset is masked
             * to 0x0000 (Pass 1 wrote Z) / 0xFFFF (Pass 1 rejected), so follow-up passes test z16=0
             * against that exact hardware Pass-1 acceptance mask. */
            p->v[0].z16 = 0u;
            p->v[1].z16 = 0u;
            p->v[2].z16 = 0u;
            p->depth_cmp = WGPU_DEPTH_EQUAL;
            p->fbzmode &= ~VOODOO2_FBZMODE_DEPTH_WR;
        } else {
            p->depth_cmp = WGPU_DEPTH_EQUAL;
            p->fbzmode &= ~VOODOO2_FBZMODE_DEPTH_WR;
        }
    }
}

/* P218/P219: Exact 86Box pixel-center-adjusted vertex Z16 evaluator.
 * Returns true iff the affine Z plane evaluated at WGPU's pixel-center-shifted vertex coordinate
 * maps to an exact integer uint16_t with zero remainder and no vertex clamping distortion. */
static bool voodoo2_eval_exact_vtx_z16(const voodoo_params_t *params,
                                       int32_t z_x_orig, int32_t z_y_orig,
                                       int64_t z_base_20_12, int64_t w_base_32_32,
                                       int32_t vx12_4, int32_t vy12_4,
                                       uint16_t *out_z16)
{
    const bool depth_wr = (params->fbzMode & FBZ_DEPTH_WMASK) != 0u;
    if (params->fbzMode & FBZ_DEPTH_SOURCE) {
        if (depth_wr)
            return false; /* Depth test uses zaColor while depth write uses new_depth */
        *out_z16 = (uint16_t)(params->zaColor & 0xFFFFu);
        return true;
    }
    int64_t zv;
    if (params->fbzMode & FBZ_W_BUFFER) {
        if (params->dWdX != 0 || params->dWdY != 0)
            return false; /* Non-linear log2(W) depth requires per-pixel exact evaluation */
        zv = (int64_t)voodoo2_eval_w_depth(w_base_32_32);
    } else if (params->dZdX == 0 && params->dZdY == 0) {
        zv = z_base_20_12 >> 12;
        if (zv < 0) zv = 0;
        if (zv > 65535) zv = 65535;
    } else {
        if ((z_base_20_12 & 0xFFF) != 0 ||
            (params->dZdX & 0xFFF) != 0 ||
            (params->dZdY & 0xFFF) != 0)
            return false;
        /* P221: Under continuous Y reflection Y_screen = (v_disp << 4) - Y_voodoo, pixel center
         * (16*y_screen + 8) maps back to Y_voodoo = 16*y + 8, so the affine pixel-center shift is
         * (vy12_4 - 8) identically for both FBZ_Y_ORIGIN = 0 and FBZ_Y_ORIGIN = 1. */
        const int32_t dx_adj = (vx12_4 - 8) - (z_x_orig << 4);
        const int32_t dy_adj = (vy12_4 - 8) - (z_y_orig << 4);
        const int64_t dnum = (int64_t)params->dZdX * (int64_t)dx_adj +
                             (int64_t)params->dZdY * (int64_t)dy_adj;
        if ((dnum & 0xFFFF) != 0)
            return false;
        zv = (z_base_20_12 >> 12) + (dnum >> 16);
        if (zv < 0 || zv > 65535)
            return false;
    }
    if (params->fbzMode & FBZ_DEPTH_BIAS) {
        zv += (int16_t)(params->zaColor & 0xFFFFu);
        if (params->dZdX != 0 || params->dZdY != 0) {
            if (zv < 0 || zv > 65535)
                return false;
        } else {
            if (zv < 0) zv = 0;
            if (zv > 65535) zv = 65535;
        }
    }
    *out_z16 = (uint16_t)zv;
    return true;
}

static void voodoo2_copy_box_from_fb(const uint8_t *fb_mem, uint32_t offset, uint32_t pitch,
                                     uint32_t bx0, uint32_t by0, uint32_t bw, uint32_t bh,
                                     uint16_t *dst)
{
    for (uint32_t r = 0u; r < bh; ++r) {
        const uint16_t *src_row = (const uint16_t *)(fb_mem + offset + (by0 + r) * pitch);
        memcpy(dst + r * bw, src_row + bx0, (size_t)bw * sizeof(uint16_t));
    }
}

static void voodoo2_copy_box_to_fb(uint8_t *fb_mem, uint32_t offset, uint32_t pitch,
                                   uint32_t bx0, uint32_t by0, uint32_t bw, uint32_t bh,
                                   const uint16_t *src)
{
    for (uint32_t r = 0u; r < bh; ++r) {
        uint16_t *dst_row = (uint16_t *)(fb_mem + offset + (by0 + r) * pitch);
        memcpy(dst_row + bx0, src + r * bw, (size_t)bw * sizeof(uint16_t));
    }
}

/* P212: Exact 86Box-matching fragment & rejection counters for VirGL/WGPU offload. */
typedef struct {
    uint32_t pixels_in;
    uint32_t pixels_out;
    uint32_t chroma_fail;
    uint32_t depth_fail;
    uint32_t alpha_fail;
    int32_t  bx0, bx1, by0, by1;
} Voodoo2VirglCounts;

static inline bool voodoo2_cmp_u32(uint32_t op, uint32_t a, uint32_t b)
{
    switch (op & 7u) {
        case 0u: return false;
        case 1u: return a < b;
        case 2u: return a == b;
        case 3u: return a <= b;
        case 4u: return a > b;
        case 5u: return a != b;
        case 6u: return a >= b;
        default: return true;
    }
}

static uint32_t voodoo2_sample_stage_alpha(const uint16_t *stage, uint32_t tex_w, uint32_t tex_h,
                                           uint32_t fmt_flags, const voodoo_params_t *params,
                                           int tmu, uint32_t lod, bool bilinear,
                                           int64_t s64, int64_t t64, int64_t w64)
{
    const bool persp = (params->textureMode[tmu] & TEXTUREMODE_TPERSP_ST) != 0u;
    int32_t tex_s, tex_t;
    if (persp) {
        if (w64 <= 0) return 255u;
        tex_s = (int32_t)((s64 * 16) / w64);
        tex_t = (int32_t)((t64 * 16) / w64);
    } else {
        tex_s = (int32_t)(s64 >> 28);
        tex_t = (int32_t)(t64 >> 28);
    }
    if ((params->tLOD[tmu] & LOD_TMIRROR_S) && (tex_s & 0x1000)) tex_s = ~tex_s;
    if ((params->tLOD[tmu] & LOD_TMIRROR_T) && (tex_t & 0x1000)) tex_t = ~tex_t;
    const int tex_lod = params->tex_lod[tmu][lod];
    const int w_mask = (int)(tex_w - 1u);
    const int h_mask = (int)(tex_h - 1u);
    const bool clamp_s = (params->textureMode[tmu] & TEXTUREMODE_TCLAMPS) != 0u;
    const bool clamp_t = (params->textureMode[tmu] & TEXTUREMODE_TCLAMPT) != 0u;
    if (!bilinear) {
        int sx = tex_s >> (4 + tex_lod);
        int ty = tex_t >> (4 + tex_lod);
        if (sx & ~w_mask) sx = clamp_s ? (sx < 0 ? 0 : w_mask) : (sx & w_mask);
        if (ty & ~h_mask) ty = clamp_t ? (ty < 0 ? 0 : h_mask) : (ty & h_mask);
        const uint16_t v = stage[(uint32_t)ty * tex_w + (uint32_t)sx];
        if (fmt_flags & WGPU_TEXTURE_ARGB1555) return (v & 0x8000u) ? 255u : 0u;
        if (fmt_flags & WGPU_TEXTURE_ARGB4444) { const uint32_t a4 = (v >> 12) & 0xFu; return (a4 << 4) | a4; }
        return 255u;
    }
    tex_s -= 1 << (3 + tex_lod);
    tex_t -= 1 << (3 + tex_lod);
    const int s_sh = tex_s >> tex_lod;
    const int t_sh = tex_t >> tex_lod;
    const int ds = s_sh & 0xf;
    const int dt = t_sh & 0xf;
    const int s0 = s_sh >> 4;
    const int t0 = t_sh >> 4;
    const int d[4] = { (16 - ds) * (16 - dt), ds * (16 - dt), (16 - ds) * dt, ds * dt };
    uint32_t acc = 0u;
    for (int c = 0; c < 4; ++c) {
        int sx = s0 + (c & 1);
        int ty = t0 + ((c >> 1) & 1);
        if (sx & ~w_mask) sx = clamp_s ? (sx < 0 ? 0 : w_mask) : (sx & w_mask);
        if (ty & ~h_mask) ty = clamp_t ? (ty < 0 ? 0 : h_mask) : (ty & h_mask);
        const uint16_t v = stage[(uint32_t)ty * tex_w + (uint32_t)sx];
        uint32_t a8 = 255u;
        if (fmt_flags & WGPU_TEXTURE_ARGB1555) a8 = (v & 0x8000u) ? 255u : 0u;
        else if (fmt_flags & WGPU_TEXTURE_ARGB4444) { const uint32_t a4 = (v >> 12) & 0xFu; a8 = (a4 << 4) | a4; }
        acc += a8 * (uint32_t)d[c];
    }
    return acc >> 8;
}

static void voodoo2_virgl_count_fragments(const voodoo_t *device, const voodoo_params_t *params,
                                          bool y_flip, bool use_tex, int pass1_tmu, uint32_t pass1_lod,
                                          uint32_t tex_w, uint32_t tex_h, uint32_t staged_fmt_flags,
                                          bool pass1_bilinear, bool ck_active, bool ck_all_key,
                                          bool alpha_test, bool a_is_tex,
                                          bool use_const_alpha_val, uint32_t const_alpha_byte,
                                          Voodoo2VirglCounts *out)
{
    memset(out, 0, sizeof(*out));
    out->bx0 = 1 << 30;
    out->bx1 = -1;
    out->by0 = 1 << 30;
    out->by1 = -1;

    const int32_t Ax = (int32_t)(int16_t)(params->vertexAx & 0xFFFFu);
    const int32_t Ay = (int32_t)(int16_t)(params->vertexAy & 0xFFFFu);
    const int32_t Bx = (int32_t)(int16_t)(params->vertexBx & 0xFFFFu);
    const int32_t By = (int32_t)(int16_t)(params->vertexBy & 0xFFFFu);
    const int32_t Cx = (int32_t)(int16_t)(params->vertexCx & 0xFFFFu);
    const int32_t Cy = (int32_t)(int16_t)(params->vertexCy & 0xFFFFu);

    int ystart = (Ay + 7) >> 4;
    int yend   = (Cy + 7) >> 4;
    const int dxAB = (By - Ay) ? (int)(((((int64_t)Bx << 12) - ((int64_t)Ax << 12)) << 4) / (By - Ay)) : 0;
    const int dxAC = (Cy - Ay) ? (int)(((((int64_t)Cx << 12) - ((int64_t)Ax << 12)) << 4) / (Cy - Ay)) : 0;
    const int dxBC = (Cy - By) ? (int)(((((int64_t)Cx << 12) - ((int64_t)Bx << 12)) << 4) / (Cy - By)) : 0;
    const int xdir = params->sign ? -1 : 1;
    const uint32_t fbz = params->fbzMode;
    const bool depth_en = (fbz & FBZ_DEPTH_ENABLE) != 0u;
    const uint32_t z_cmp_op = (fbz >> 5) & 7u;
    const uint32_t a_cmp_op = (params->alphaMode >> 1) & 7u;
    const uint32_t a_ref_val = (params->alphaMode >> 24) & 0xFFu;
    const bool need_tests = ((fbz & FBZ_STIPPLE) != 0u) ||
                            (depth_en && z_cmp_op != 7u) ||
                            ck_active || alpha_test;

    int32_t base_a = params->startA;
    int32_t base_z = params->startZ;
    int64_t base_w = params->startW;
    int64_t base_s = use_tex ? params->tmu[pass1_tmu].startS : 0;
    int64_t base_t = use_tex ? params->tmu[pass1_tmu].startT : 0;
    int64_t base_tw = use_tex ? params->tmu[pass1_tmu].startW : 0;
    if (need_tests && (params->fbzColorPath & FBZ_PARAM_ADJUST)) {
        int pdx = 8 - (params->vertexAx & 0xf);
        if ((params->vertexAx & 0xf) > 8) pdx += 16;
        int pdy = 8 - (params->vertexAy & 0xf);
        if ((params->vertexAy & 0xf) > 8) pdy += 16;
        base_a += (int32_t)(((int64_t)pdx * params->dAdX + (int64_t)pdy * params->dAdY) >> 4);
        base_z += (int32_t)(((int64_t)pdx * params->dZdX + (int64_t)pdy * params->dZdY) >> 4);
        base_w += ((int64_t)pdx * params->dWdX + (int64_t)pdy * params->dWdY) >> 4;
        if (use_tex) {
            base_s  += ((int64_t)pdx * params->tmu[pass1_tmu].dSdX + (int64_t)pdy * params->tmu[pass1_tmu].dSdY) >> 4;
            base_t  += ((int64_t)pdx * params->tmu[pass1_tmu].dTdX + (int64_t)pdy * params->tmu[pass1_tmu].dTdY) >> 4;
            base_tw += ((int64_t)pdx * params->tmu[pass1_tmu].dWdX + (int64_t)pdy * params->tmu[pass1_tmu].dWdY) >> 4;
        }
    }
    if ((fbz & 1u) && ystart < (int)params->clipLowY) {
        const int dy = (int)params->clipLowY - ystart;
        if (need_tests) {
            base_a += params->dAdY * dy;
            base_z += params->dZdY * dy;
            base_w += params->dWdY * (int64_t)dy;
            if (use_tex) {
                base_s  += params->tmu[pass1_tmu].dSdY * (int64_t)dy;
                base_t  += params->tmu[pass1_tmu].dTdY * (int64_t)dy;
                base_tw += params->tmu[pass1_tmu].dWdY * (int64_t)dy;
            }
        }
        ystart = (int)params->clipLowY;
    }
    if ((fbz & 1u) && yend >= (int)params->clipHighY)
        yend = (int)params->clipHighY;

    const int y_origin = (device->v_disp > 0) ? (device->v_disp - 1) : 0;
    const int clip_left  = (fbz & 1u) ? (int)params->clipLeft  : 0;
    const int clip_right = (fbz & 1u) ? (int)params->clipRight : 4096;
    const uint16_t *stage = (const uint16_t *)(device->fb_mem + VOODOO2_TEX_STAGE_OFFSET);

    for (int y = ystart; y < yend; ++y) {
        const int real_y12 = (y << 4) + 8;
        int x = (Ax << 12) + ((int)((int64_t)dxAC * (real_y12 - Ay)) >> 4);
        int x2 = (real_y12 < By)
            ? ((Ax << 12) + ((int)((int64_t)dxAB * (real_y12 - Ay)) >> 4))
            : ((Bx << 12) + ((int)((int64_t)dxBC * (real_y12 - By)) >> 4));
        const int real_y = y_flip ? (y_origin - y) : y;
        if (xdir > 0) x2 -= (1 << 16);
        else          x  -= (1 << 16);
        const int dx0 = ((x + 0x7000) >> 16) - (((Ax << 12) + 0x7000) >> 16);
        x  = (x + 0x7000) >> 16;
        x2 = (x2 + 0x7000) >> 16;

        int32_t ia = 0, z = 0;
        int64_t w = 0, s = 0, t = 0, tw = 0;
        if (need_tests) {
            ia = base_a + params->dAdX * dx0;
            z  = base_z + params->dZdX * dx0;
            w  = base_w + params->dWdX * (int64_t)dx0;
            if (use_tex) {
                s  = base_s  + params->tmu[pass1_tmu].dSdX * (int64_t)dx0;
                t  = base_t  + params->tmu[pass1_tmu].dTdX * (int64_t)dx0;
                tw = base_tw + params->tmu[pass1_tmu].dWdX * (int64_t)dx0;
            }
        }
        if ((fbz & 1u) || ((x | x2) & ~0xfff)) {
            if (xdir > 0) {
                if (x < clip_left) {
                    const int cdx = clip_left - x;
                    if (need_tests) {
                        ia += params->dAdX * cdx; z += params->dZdX * cdx; w += params->dWdX * (int64_t)cdx;
                        if (use_tex) {
                            s  += params->tmu[pass1_tmu].dSdX * (int64_t)cdx;
                            t  += params->tmu[pass1_tmu].dTdX * (int64_t)cdx;
                            tw += params->tmu[pass1_tmu].dWdX * (int64_t)cdx;
                        }
                    }
                    x = clip_left;
                }
                if (x2 >= clip_right) x2 = clip_right - 1;
            } else {
                if (x >= clip_right) {
                    const int cdx = (clip_right - 1) - x;
                    if (need_tests) {
                        ia += params->dAdX * cdx; z += params->dZdX * cdx; w += params->dWdX * (int64_t)cdx;
                        if (use_tex) {
                            s  += params->tmu[pass1_tmu].dSdX * (int64_t)cdx;
                            t  += params->tmu[pass1_tmu].dTdX * (int64_t)cdx;
                            tw += params->tmu[pass1_tmu].dWdX * (int64_t)cdx;
                        }
                    }
                    x = clip_right - 1;
                }
                if (x2 < clip_left) x2 = clip_left;
            }
        }

        if (!((x2 < x && xdir > 0) || (x2 > x && xdir < 0))) {
            const int lo = (x < x2) ? x : x2;
            const int hi = (x < x2) ? x2 : x;
            if (lo < out->bx0) out->bx0 = lo;
            if (hi > out->bx1) out->bx1 = hi;
            if (real_y < out->by0) out->by0 = real_y;
            if (real_y > out->by1) out->by1 = real_y;
            if (!need_tests) {
                const uint32_t n = (uint32_t)(hi - lo + 1);
                out->pixels_in  += n;
                out->pixels_out += n;
            } else {
                const uint16_t *aux_row = (const uint16_t *)&device->fb_mem[
                    (params->aux_offset + (uint32_t)real_y * params->row_width) & device->fb_mask];
                const int px_end = x2 + xdir;
                for (int px = x; px != px_end; px += xdir) {
                    out->pixels_in++;
                    if (fbz & FBZ_STIPPLE) {
                        if (fbz & FBZ_STIPPLE_PATT) {
                            const uint32_t bit = (((uint32_t)real_y & 3u) << 3) | ((~(uint32_t)px) & 7u);
                            if (!(params->stipple & (1u << bit)))
                                goto next_px;
                        } else if (params->stipple == 0u) {
                            goto next_px;
                        }
                    }
                    if (depth_en) {
                        int32_t nd;
                        if (fbz & FBZ_DEPTH_SOURCE) {
                            nd = (int32_t)(params->zaColor & 0xFFFFu);
                        } else {
                            nd = (fbz & FBZ_W_BUFFER) ? (int32_t)voodoo2_eval_w_depth(w) : (z >> 12);
                            if (nd < 0) nd = 0;
                            if (nd > 65535) nd = 65535;
                            if (fbz & FBZ_DEPTH_BIAS) {
                                nd += (int16_t)(params->zaColor & 0xFFFFu);
                                if (nd < 0) nd = 0;
                                if (nd > 65535) nd = 65535;
                            }
                        }
                        const uint32_t old_z = aux_row[px];
                        if (!voodoo2_cmp_u32(z_cmp_op, (uint32_t)nd, old_z)) {
                            out->depth_fail++;
                            goto next_px;
                        }
                    }
                    if (ck_active) {
                        if (ck_all_key) {
                            out->chroma_fail++;
                            goto next_px;
                        }
                        const uint32_t cka = voodoo2_sample_stage_alpha(
                            stage, tex_w, tex_h, staged_fmt_flags, params, pass1_tmu, pass1_lod,
                            pass1_bilinear, s, t, tw);
                        if (cka == 0u) {
                            out->chroma_fail++;
                            goto next_px;
                        }
                    }
                    if (alpha_test) {
                        uint32_t src_a;
                        if (use_const_alpha_val) {
                            src_a = const_alpha_byte;
                        } else if (a_is_tex && use_tex) {
                            src_a = voodoo2_sample_stage_alpha(
                                stage, tex_w, tex_h, staged_fmt_flags, params, pass1_tmu, pass1_lod,
                                pass1_bilinear, s, t, tw);
                        } else {
                            int32_t a8 = ia >> 12;
                            if (a8 < 0) a8 = 0;
                            if (a8 > 255) a8 = 255;
                            src_a = (uint32_t)a8;
                        }
                        if (!voodoo2_cmp_u32(a_cmp_op, src_a, a_ref_val)) {
                            out->alpha_fail++;
                            goto next_px;
                        }
                    }
                    out->pixels_out++;
next_px:
                    if (xdir > 0) {
                        ia += params->dAdX; z += params->dZdX; w += params->dWdX;
                        if (use_tex) { s += params->tmu[pass1_tmu].dSdX; t += params->tmu[pass1_tmu].dTdX; tw += params->tmu[pass1_tmu].dWdX; }
                    } else {
                        ia -= params->dAdX; z -= params->dZdX; w -= params->dWdX;
                        if (use_tex) { s -= params->tmu[pass1_tmu].dSdX; t -= params->tmu[pass1_tmu].dTdX; tw -= params->tmu[pass1_tmu].dWdX; }
                    }
                }
            }
        }
        if (need_tests) {
            base_a += params->dAdY;
            base_z += params->dZdY;
            base_w += params->dWdY;
            if (use_tex) {
                base_s  += params->tmu[pass1_tmu].dSdY;
                base_t  += params->tmu[pass1_tmu].dTdY;
                base_tw += params->tmu[pass1_tmu].dWdY;
            }
        }
    }
}

static void voodoo2_virgl_commit_counts(Voodoo2State *state, voodoo_t *device,
                                        const voodoo_params_t *params,
                                        const Voodoo2VirglCounts *c)
{
    device->fbiPixelsIn   += c->pixels_in;
    device->fbiPixelsOut  += c->pixels_out;
    device->fbiChromaFail += c->chroma_fail;
    device->fbiZFuncFail  += c->depth_fail;
    device->fbiAFuncFail  += c->alpha_fail;
    device->tri_count++;
    if (params->draw_offset == params->front_offset && c->bx1 >= 0) {
        const int y0 = c->by0 < 0 ? 0 : c->by0;
        const int y1 = c->by1 >= 2048 ? 2047 : c->by1;
        for (int y = y0; y <= y1; ++y)
            device->dirty_line[y] = 1;
    }
    state->virgl_offloaded++;
}

static bool voodoo2_try_virgl_triangle(Voodoo2State *state, voodoo_t *device, voodoo_params_t *params)
{
    if (!state->virgl_submit || state->gpu || !device->fb_mem || !device->row_width ||
        device->col_tiled || device->aux_tiled)
        return false;
    /* Gen9 can drop horizontal spans on constant-W textured surfaces.
     * Reject before translation so the original rasterizer handles color
     * and depth together. Varying W and untextured draws stay eligible. */
    if (state->textured_w_workaround &&
        (params->fbzColorPath & FBZCP_TEXTURE_ENABLED) &&
        (params->fbzMode & (FBZ_W_BUFFER | FBZ_DEPTH_ENABLE)) == (FBZ_W_BUFFER | FBZ_DEPTH_ENABLE) &&
        !params->dWdX && !params->dWdY)
        return false;
    /* WGPU always writes RGB and does not support auxiliary alpha-plane modes. */
    if (!(params->fbzMode & FBZ_RGB_WMASK) ||
        (params->fbzMode & (FBZ_ALPHA_MASK | FBZ_ALPHA_ENABLE)) != 0u)
        return false;
    /* P99c: Support Y-origin flip (fbzMode bit 17) when v_disp > 0 (y_screen = (v_disp - 1) - y_voodoo). */
    const bool y_flip = (params->fbzMode & (1u << 17)) != 0u;
    if (y_flip && device->v_disp <= 0)
        return false;
    /* P98a: Exact 2D Sutherland-Hodgman clipping against [clipLeft..clipRight, clipLowY..clipHighY]. */
    Voodoo2ClipPt poly[7];
    const uint32_t poly_n = voodoo2_clip_tri_rect(params, poly);
    if (poly_n < 3u) {
        Voodoo2VirglCounts empty_c;
        memset(&empty_c, 0, sizeof(empty_c));
        empty_c.bx1 = -1;
        voodoo2_virgl_commit_counts(state, device, params, &empty_c);
        return true; /* Entire triangle lies outside clip rectangle -> 0 pixels drawn! */
    }
    if (y_flip) {
        const int32_t y_max_12_4 = (int32_t)device->v_disp << 4;
        for (uint32_t i = 0u; i < poly_n; ++i) {
            if (poly[i].y < 0 || poly[i].y > y_max_12_4)
                return false;
            const Voodoo2ClipPt next = poly[(i + 1u) % poly_n];
            if (poly[i].y == next.y && (poly[i].y & 15) == 8)
                return false; /* Vertical reflection swaps top/bottom tie-break on exact .5 horizontal edge */
        }
    }
    const bool use_fog = (params->fogMode & FOG_ENABLE) != 0u;
    const bool fog_const = use_fog && ((params->fogMode & FOG_CONSTANT) != 0u);
    const bool fog_add = use_fog && !fog_const && ((params->fogMode & FOG_ADD) != 0u);
    const bool fog_mult = use_fog && !fog_const && ((params->fogMode & FOG_MULT) != 0u);
    const uint32_t fsrc_global = params->fogMode & (FOG_Z | FOG_ALPHA);

    Voodoo2VirglScratch *sc = &state->virgl_scratch;
    uint32_t n_sub = 0u;
    for (uint32_t i = 0u; i < poly_n - 2u; ++i) {
        const Voodoo2ClipPt tri[3] = { poly[0], poly[i + 1u], poly[i + 2u] };
        if (use_fog && !fog_const && fsrc_global == 0u) {
            if (!voodoo2_subdivide_fog_w(params, tri, 0, sc->sub_tris, &n_sub, VOODOO2_MAX_SUB))
                return false;
        } else {
            if (n_sub >= VOODOO2_MAX_SUB)
                return false;
            sc->sub_tris[n_sub][0] = tri[0];
            sc->sub_tris[n_sub][1] = tri[1];
            sc->sub_tris[n_sub][2] = tri[2];
            n_sub++;
        }
    }

    const int32_t dxB = params->vertexBx - params->vertexAx;
    const int32_t dyB = params->vertexBy - params->vertexAy;
    const int32_t dxC = params->vertexCx - params->vertexAx;
    const int32_t dyC = params->vertexCy - params->vertexAy;

    const bool use_tex = (params->fbzColorPath & FBZCP_TEXTURE_ENABLED) != 0u;
    const bool raw_chromakey = (params->fbzMode & FBZ_CHROMAKEY) != 0u;
    bool use_chromakey = raw_chromakey;
    /* Voodoo compares C_OTHER before combining colours. A single
     * constant component different from the key proves no rejection. */
    if (use_chromakey && !use_tex) {
        const unsigned source = params->fbzColorPath & 3u;
        if (source == CC_LOCALSELECT_COLOR1) {
            if (((params->color1 >> 16) & 255u) != (unsigned)params->chromaKey_r ||
                ((params->color1 >> 8) & 255u) != (unsigned)params->chromaKey_g ||
                (params->color1 & 255u) != (unsigned)params->chromaKey_b)
                use_chromakey = false;
        } else if (source == CC_LOCALSELECT_ITER_RGB &&
                   ((!params->dRdX && !params->dRdY && CLAMP((int32_t)params->startR >> 12) != params->chromaKey_r) ||
                    (!params->dGdX && !params->dGdY && CLAMP((int32_t)params->startG >> 12) != params->chromaKey_g) ||
                    (!params->dBdX && !params->dBdY && CLAMP((int32_t)params->startB >> 12) != params->chromaKey_b))) {
            use_chromakey = false;
        }
    }
    const bool raw_stipple = (params->fbzMode & FBZ_STIPPLE) != 0u;
    if (raw_stipple && params->stipple == 0u) {
        Voodoo2VirglCounts sc0;
        voodoo2_virgl_count_fragments(device, params, y_flip, false, 0, 0u, 0u, 0u, 0u, false,
                                      false, false, false, false, false, 255u, &sc0);
        voodoo2_virgl_commit_counts(state, device, params, &sc0);
        return true; /* All-zero stipple mask rejects every pixel (still advances fbiPixelsIn & stipple!) */
    }
    const bool use_stipple_mask = raw_stipple && (params->stipple != 0xFFFFFFFFu);
    if (use_stipple_mask && !(params->fbzMode & FBZ_STIPPLE_PATT))
        return false; /* Non-trivial rotating stipple -> exact serial 86Box CPU fallback */
    /* tmu1_mode:
     *  0 = TMU0 only
     *  1 = TMU0 * TMU1 multiply
     *  2 = TMU0 + TMU1 additive (incl. post-clamp modulate & non-constant fog!)
     *  3 = lerp(TMU0, TMU1, a_TMU1)
     *  4 = TEXTUREMODE_PASSTHROUGH (TMU1 only, single pass!)
     *  5 = lerp(TMU0, TMU1, 1 - a_TMU1)
     *  6 = lerp(TMU0, TMU1, a_TMU0)
     *  7 = lerp(TMU0, TMU1, 1 - a_TMU0)
     *  8 = 2-TMU split hardware trilinear (TMU0 even LOD_SPLIT + TMU1 odd LOD_SPLIT|LOD_ODD + LOD_FRAC)
     *  9 = TC_MSELECT_DETAIL detail texturing (lerp(TMU0, TMU1, clamp((detail_bias-lod)<<scale, detail_max))) */
    int tmu1_mode = 0;
    int pass1_tmu = 0, pass2_tmu = 1;
    bool invert_pass2_alpha = false;
    uint32_t detail_alpha = 0u;
    bool use_1tmu_trilin_scale = false;
    uint32_t trilin_1tmu_scale = 255u;
    bool use_bilinear_ck = false;
    bool pass1_bilinear = false;
    uint32_t tex_w = 0u, tex_h = 0u, tex_flags = 0u, staged_fmt_flags = 0u;
    uint32_t lod0 = 0u, lod1 = 0u, trilin_frac = 0u, trilin_a4 = 0u;
    uint32_t pass1_lod = 0u, pass2_lod = 0u;
    bool modulate = false;
    bool defer_modulate_to_mul_pass = false;
    if (use_chromakey) {
        if (!use_tex || (params->alphaMode & VOODOO2_ALPHAMODE_TEST) != 0u)
            return false;
    }
    if (use_tex) {
        const uint32_t tm0 = params->textureMode[0];
        const uint32_t tm_local_mask = (1u << 12) | (1u << 13) | (1u << 18) | (1u << 19) | (1u << 20);
        const uint32_t tm_local_val  = (1u << 12) | (1u << 18); /* tc_zero_other=1, tc_add_clocal=1 -> c_local */
        if ((tm0 & (1u << 12)) == 0u) {
            const bool is_passthrough = ((tm0 & TEXTUREMODE_MASK) == TEXTUREMODE_PASSTHROUGH);
            const bool is_mul_combiner = ((tm0 >> 13) & 1u) == 0u &&
                                         ((tm0 >> 14) & 7u) == 1u &&
                                         ((tm0 >> 17) & 0xFu) == 0x1u;
            const bool is_add_combiner = ((tm0 >> 13) & 1u) == 0u &&
                                         ((tm0 >> 14) & 7u) == 0u &&
                                         ((tm0 >> 17) & 0xFu) == 0x2u;
            const bool is_a1_lerp      = ((tm0 >> 13) & 1u) == 1u &&
                                         ((tm0 >> 14) & 7u) == 2u &&
                                         ((tm0 >> 17) & 0xFu) == 0x3u &&
                                         voodoo2_format_has_alpha(params->tformat[1]);
            const bool is_a1_inv_lerp  = ((tm0 >> 13) & 1u) == 1u &&
                                         ((tm0 >> 14) & 7u) == 2u &&
                                         ((tm0 >> 17) & 0xFu) == 0x2u &&
                                         voodoo2_format_has_alpha(params->tformat[1]);
            const bool is_a0_lerp      = ((tm0 >> 13) & 1u) == 1u &&
                                         ((tm0 >> 14) & 7u) == 3u &&
                                         ((tm0 >> 17) & 0xFu) == 0x3u &&
                                         voodoo2_format_has_alpha(params->tformat[0]);
            const bool is_a0_inv_lerp  = ((tm0 >> 13) & 1u) == 1u &&
                                         ((tm0 >> 14) & 7u) == 3u &&
                                         ((tm0 >> 17) & 0xFu) == 0x2u &&
                                         voodoo2_format_has_alpha(params->tformat[0]);
            const bool is_2tmu_trilin  = ((tm0 & TEXTUREMODE_TRILINEAR) != 0u) &&
                                         ((tm0 >> 13) & 1u) == 1u &&
                                         ((tm0 >> 14) & 7u) == 5u &&
                                         (((tm0 >> 18) & 7u) == 0x1u) && /* tc_add_clocal=1, add_alocal=0, inv=0 */
                                         ((params->tLOD[0] & (LOD_SPLIT | LOD_ODD)) == LOD_SPLIT) &&
                                         ((params->tLOD[1] & (LOD_SPLIT | LOD_ODD)) == (LOD_SPLIT | LOD_ODD));
            const bool is_detail_lerp  = ((tm0 & TEXTUREMODE_TRILINEAR) == 0u) &&
                                         ((tm0 >> 13) & 1u) == 1u &&
                                         ((tm0 >> 14) & 7u) == 4u && /* TC_MSELECT_DETAIL */
                                         (((tm0 >> 18) & 7u) == 0x1u);
            if (!device->dual_tmus || !device->tex_mem[1] ||
                (params->textureMode[1] & tm_local_mask) != tm_local_val)
                return false;
            if (is_passthrough) {
                tmu1_mode = 4;
                pass1_tmu = 1;
            } else {
                if (use_chromakey ||
                    (params->alphaMode & (VOODOO2_ALPHAMODE_TEST | VOODOO2_ALPHAMODE_BLEND)) != 0u)
                    return false;
                if (is_mul_combiner)      { tmu1_mode = 1; pass1_tmu = 0; pass2_tmu = 1; }
                else if (is_add_combiner) { tmu1_mode = 2; pass1_tmu = 0; pass2_tmu = 1; }
                else if (is_a1_lerp)      { tmu1_mode = 3; pass1_tmu = 0; pass2_tmu = 1; }
                else if (is_a1_inv_lerp)  { tmu1_mode = 5; pass1_tmu = 0; pass2_tmu = 1; invert_pass2_alpha = true; }
                else if (is_a0_lerp)      { tmu1_mode = 6; pass1_tmu = 1; pass2_tmu = 0; invert_pass2_alpha = true; }
                else if (is_a0_inv_lerp)  { tmu1_mode = 7; pass1_tmu = 1; pass2_tmu = 0; }
                else if (is_2tmu_trilin)  { tmu1_mode = 8; }
                else if (is_detail_lerp)  { tmu1_mode = 9; pass1_tmu = 0; pass2_tmu = 1; }
                else return false;
            }
        } else {
            /* P208: Also support Glide 1-TMU 2-pass trilinear scale pass:
             * tc_zero_other=1, tc_sub_clocal=1, tc_mselect=5 (LOD_FRAC), tc_add_clocal=1, TRILINEAR. */
            const bool is_1tmu_trilin_pass = ((tm0 & TEXTUREMODE_TRILINEAR) != 0u) &&
                                             ((tm0 >> 13) & 1u) == 1u &&
                                             ((tm0 >> 14) & 7u) == 5u &&
                                             (((tm0 >> 18) & 7u) == 0x1u);
            if (is_1tmu_trilin_pass) {
                use_1tmu_trilin_scale = true;
            } else if ((tm0 & tm_local_mask) != tm_local_val) {
                return false;
            }
        }
        /* P125: Verified against 86Box vid_voodoo_render.c lines 1520-1535 & 3dfx Voodoo2 spec:
         *   cc_reverse_blend (bit 13): 0 = (1 - msel), 1 = msel.
         *   - DECAL (c_tex * 1):    cc_mselect=0 (ZERO),   cc_reverse_blend=0 -> c_tex * (1 - 0)
         *   - MODULATE (c_tex * C): cc_mselect=1 (CLOCAL), cc_reverse_blend=1 -> c_tex * c_local */
        const uint32_t v_cc_rgb_sel = params->fbzColorPath & 3u;
        const bool v_cc_zero_other = (params->fbzColorPath & (1u << 8)) != 0u;
        const bool v_cc_sub_clocal = (params->fbzColorPath & (1u << 9)) != 0u;
        const uint32_t v_cc_mselect = (params->fbzColorPath >> 10) & 7u;
        const bool v_cc_rev_blend = (params->fbzColorPath & (1u << 13)) != 0u;
        const uint32_t v_cc_add = (params->fbzColorPath >> 14) & 3u;
        const bool v_cc_invert = (params->fbzColorPath & (1u << 16)) != 0u;
        const bool v_cc_override = (params->fbzColorPath & (1u << 7)) != 0u;
        if (v_cc_invert || v_cc_override || v_cc_zero_other || v_cc_sub_clocal ||
            v_cc_add != 0u || v_cc_rgb_sel != 1u)
            return false;
        if (v_cc_mselect == 1u && v_cc_rev_blend) {
            modulate = true;
            if (tmu1_mode == 2) {
                /* P201: Preserve exact pre-multiply RGB565 clamp on (T0+T1)*C via Pass 3 multiply! */
                defer_modulate_to_mul_pass = true;
            } else {
                tex_flags |= WGPU_TEXTURE_MODULATE;
            }
        } else if (v_cc_mselect == 0u && !v_cc_rev_blend) {
            /* Standard 3dfx Glide decal: c_other * (1 - 0) = c_texture */
        } else {
            return false;
        }
        if (tmu1_mode == 4) {
            if (!voodoo2_select_tmu_lod(params, 1, dxB, dyB, dxC, dyC, false, &lod1, NULL))
                return false;
            pass1_lod = lod1;
        } else if (tmu1_mode == 8) {
            if (!voodoo2_select_tmu_lod(params, 0, dxB, dyB, dxC, dyC, true, &lod0, &trilin_frac))
                return false;
            trilin_a4 = (trilin_frac + 8u) >> 4;
            const bool tc_rev = ((tm0 >> 17) & 1u) != 0u;
            const bool swap_order = (((lod0 & 1u) != 0u) ^ (!tc_rev));
            pass1_tmu = swap_order ? 1 : 0;
            pass2_tmu = swap_order ? 0 : 1;
            pass1_lod = lod0;
            pass2_lod = lod0;
            if (trilin_a4 == 0u) {
                tmu1_mode = 4; /* Single pass on pass1_tmu[lod0]! */
                trilin_frac = 0u;
            } else if (trilin_a4 >= 16u) {
                pass1_tmu = pass2_tmu;
                tmu1_mode = 4; /* Single pass on pass2_tmu[lod0]! */
                trilin_frac = 0u;
                trilin_a4 = 0u;
            }
        } else {
            const bool split_tmu0 = ((params->tLOD[0] & (LOD_SPLIT | LOD_ODD)) != 0u);
            const bool allow_split0 = use_1tmu_trilin_scale || (tmu1_mode == 0 && split_tmu0);
            if (!voodoo2_select_tmu_lod(params, 0, dxB, dyB, dxC, dyC, allow_split0, &lod0, &trilin_frac))
                return false;
            if (use_1tmu_trilin_scale) {
                /* P208: Match 86Box vid_voodoo_render.c:737-796 exact 1-TMU LOD_FRAC scale weight. */
                const bool tc_rev = ((tm0 >> 17) & 1u) != 0u;
                const bool c_reverse = (lod0 & 1u) ? tc_rev : !tc_rev;
                trilin_1tmu_scale = c_reverse ? ((trilin_frac * 255u) >> 8)
                                              : (((255u - trilin_frac) * 255u) >> 8);
                trilin_frac = 0u;
                trilin_a4 = 0u;
                tex_flags |= WGPU_TEXTURE_MODULATE;
            } else if (split_tmu0) {
                /* Single-TMU TEXTUREMODE_LOCAL | TRILINEAR | LOD_SPLIT/ODD fetches only TMU0[lod0]. */
                trilin_frac = 0u;
                trilin_a4 = 0u;
            } else if (trilin_frac != 0u) {
                trilin_a4 = (trilin_frac + 8u) >> 4;
                if (trilin_a4 == 0u) {
                    trilin_frac = 0u;
                } else if (trilin_a4 >= 16u && lod0 < 8u) {
                    lod0++;
                    trilin_frac = 0u;
                    trilin_a4 = 0u;
                } else if (lod0 >= 8u || tmu1_mode != 0 || use_chromakey) {
                    return false;
                }
            }
            if (tmu1_mode != 0 && !voodoo2_select_tmu_lod(params, 1, dxB, dyB, dxC, dyC, false, &lod1, NULL))
                return false;
            if (tmu1_mode == 9) {
                /* P208: Exact 86Box TC_MSELECT_DETAIL weight (vid_voodoo_render.c:772-797). */
                if (params->detail_bias[0] < (int)lod0)
                    return false;
                int df = (params->detail_bias[0] - (int)lod0) << params->detail_scale[0];
                if (df > params->detail_max[0])
                    df = params->detail_max[0];
                if (df < 0 || df > 255)
                    return false;
                const bool tc_rev = ((tm0 >> 17) & 1u) != 0u;
                detail_alpha = tc_rev ? (uint32_t)df : (uint32_t)((uint32_t)df ^ 0xFFu);
                if (detail_alpha == 0u) {
                    tmu1_mode = 0;
                    pass1_tmu = 0;
                } else if (detail_alpha == 255u) {
                    tmu1_mode = 4;
                    pass1_tmu = 1;
                }
            }
            pass1_lod = (pass1_tmu == 0) ? lod0 : lod1;
            pass2_lod = (pass2_tmu == 0) ? lod0 : lod1;
        }
        pass1_bilinear = (params->textureMode[pass1_tmu] & 0x06u) != 0u;
        if (use_chromakey && pass1_bilinear) {
            const unsigned unit = (unsigned)pass1_tmu, lod = pass1_lod;
            const uint32_t base = params->tex_base[unit][lod];
            const unsigned slot = ((base >> 12) ^ (base >> 16) ^ (base >> 19) ^ lod ^ unit) & 15u;
            const uint32_t fmt = params->tformat[unit];
            const uint32_t key = ((uint32_t)(uint8_t)params->chromaKey_r << 16) |
                                 ((uint32_t)(uint8_t)params->chromaKey_g << 8) |
                                 (uint8_t)params->chromaKey_b;
            const uint32_t w = params->tex_w_mask[unit][lod], h = params->tex_h_mask[unit][lod];
            const uint32_t shift = params->tex_shift[unit][lod];
            const bool cacheable = fmt == 0x0au || fmt == TEX_PAL8 || fmt == TEX_RGB332 || fmt == TEX_I8;
            if (voodoo2_format_has_alpha(fmt)) return false;
            Voodoo2BilinearCkKind ck_kind;
            if (cacheable && (state->ck_valid & (1u << slot)) &&
                state->ck_cache[slot].base == base && state->ck_cache[slot].unit == unit &&
                state->ck_cache[slot].key == key && state->ck_cache[slot].format == fmt &&
                state->ck_cache[slot].w == w && state->ck_cache[slot].h == h &&
                state->ck_cache[slot].shift == shift &&
                (fmt != TEX_PAL8 || !memcmp(state->ck_cache[slot].palette, device->palette[unit],
                                            sizeof(state->ck_cache[slot].palette)))) {
                ck_kind = state->ck_cache[slot].decision;
                if (ck_kind == V2_CK_INTERIOR_CPU) return false;
                tex_w = w + 1u;
                tex_h = h + 1u;
                staged_fmt_flags = 0;
                memcpy(device->fb_mem + VOODOO2_TEX_STAGE_OFFSET,
                       state->ck_cache[slot].pixels, tex_w * tex_h * 2u);
            } else {
                if (!voodoo2_stage_tmu_texture(state, device, params, pass1_tmu, pass1_lod, false,
                                               &tex_w, &tex_h, &staged_fmt_flags))
                    return false;
                const uint16_t *src = (const uint16_t *)(device->fb_mem + VOODOO2_TEX_STAGE_OFFSET);
                ck_kind = voodoo2_analyze_bilinear_ck(src, tex_w * tex_h, staged_fmt_flags,
                    (uint8_t)params->chromaKey_r, (uint8_t)params->chromaKey_g, (uint8_t)params->chromaKey_b);
                if (cacheable && ck_kind != V2_CK_INTERIOR_CPU && !state->ck_cache[slot].pixels)
                    state->ck_cache[slot].pixels = malloc(VOODOO2_TEX_STAGE_BYTES);
                if (cacheable && (ck_kind == V2_CK_INTERIOR_CPU || state->ck_cache[slot].pixels)) {
                    if (ck_kind != V2_CK_INTERIOR_CPU)
                        memcpy(state->ck_cache[slot].pixels, src, tex_w * tex_h * 2u);
                    state->ck_cache[slot].decision = ck_kind;
                    state->ck_cache[slot].base = base;
                    state->ck_cache[slot].unit = unit;
                    state->ck_cache[slot].key = key;
                    state->ck_cache[slot].format = fmt;
                    state->ck_cache[slot].w = w;
                    state->ck_cache[slot].h = h;
                    state->ck_cache[slot].shift = shift;
                    if (fmt == TEX_PAL8)
                        memcpy(state->ck_cache[slot].palette, device->palette[unit],
                               sizeof(state->ck_cache[slot].palette));
                    state->ck_valid |= 1u << slot;
                }
            }
            if (ck_kind == V2_CK_ALL_KEY) {
                Voodoo2VirglCounts ck_c;
                voodoo2_virgl_count_fragments(device, params, y_flip, true, pass1_tmu, pass1_lod,
                                              tex_w, tex_h, staged_fmt_flags, pass1_bilinear,
                                              true, true, false, false, false, 255u, &ck_c);
                voodoo2_virgl_commit_counts(state, device, params, &ck_c);
                return true; /* Every staged texel == chromaKey -> 0 pixels drawn! */
            } else if (ck_kind == V2_CK_NONE_POSSIBLE) {
                use_chromakey = false;
            } else if (ck_kind == V2_CK_SEPARABLE) {
                if ((params->alphaMode & VOODOO2_ALPHAMODE_BLEND) != 0u)
                    return false;
                if (!voodoo2_stage_tmu_texture(state, device, params, pass1_tmu, pass1_lod, true,
                                               &tex_w, &tex_h, &staged_fmt_flags))
                    return false;
                use_bilinear_ck = true;
            } else {
                return false;
            }
        } else {
            if (!voodoo2_stage_tmu_texture(state, device, params, pass1_tmu, pass1_lod, use_chromakey,
                                           &tex_w, &tex_h, &staged_fmt_flags))
                return false;
        }
        tex_flags |= staged_fmt_flags;
        if (pass1_bilinear)
            tex_flags |= WGPU_TEXTURE_FILTER_LINEAR;
        tex_flags |= voodoo2_tmu_addr_flags(params, pass1_tmu);
    }

    Voodoo2TriPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.fb_color_offset = params->draw_offset;
    pkt.fb_depth_offset = params->aux_offset;
    pkt.row_pitch_bytes = (uint32_t)device->row_width;
    pkt.width  = device->h_disp;
    pkt.height = device->v_disp;
    pkt.fbzmode = params->fbzMode;
    pkt.fogmode = params->fogMode;
    pkt.alphamode = params->alphaMode;
    pkt.depth_cmp = (uint8_t)(((params->fbzMode >> 5) & 7u) + 1u);
    pkt.alpha_cmp = (uint8_t)(((params->alphaMode >> 1) & 7u) + 1u);
    pkt.alpha_ref  = (uint8_t)((params->alphaMode >> 24) & 0xFFu);
    pkt.gouraud = (params->dRdX != 0 || params->dRdY != 0 ||
                   params->dGdX != 0 || params->dGdY != 0 ||
                   params->dBdX != 0 || params->dBdY != 0 ||
                   params->dAdX != 0 || params->dAdY != 0);

    const bool cc_local_color0 = (params->fbzColorPath & (1u << 4)) != 0u;
    bool alpha_blend = (params->alphaMode & VOODOO2_ALPHAMODE_BLEND) != 0u;
    const bool alpha_test  = (params->alphaMode & VOODOO2_ALPHAMODE_TEST) != 0u;
    const bool tex_has_alpha = use_tex && ((tex_flags & (WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_ARGB4444)) != 0u);
    const uint32_t v_cc_a_sel = (params->fbzColorPath >> 2) & 3u;
    const uint32_t v_cca_local = (params->fbzColorPath >> 5) & 3u;
    /* P127: Verified against 86Box vid_voodoo_regs.h:648-653 & vid_voodoo_render.c:1394-1427:
     *   - cca_passthrough: cca_zero_other=0, cca_sub=0, cca_mselect=0, cca_rev=0, cca_add=0, cca_inv=0 -> src_a = aother
     *       where a_sel=0 is iterA, a_sel=1 is texA, a_sel=2 is color1.a (NOT color0.a!).
     *   - cca_local_only:  cca_zero_other=1, cca_sub=0, cca_add!=0, cca_inv=0 -> src_a = alocal
     *       where cca_localselect=0 is iterA, cca_localselect=1 is color0.a. */
    const bool cca_passthrough = ((params->fbzColorPath & 0x03FE0000u) == 0u);
    const bool cca_local_only  = ((params->fbzColorPath & ((1u << 17) | (1u << 18) | (1u << 25))) == (1u << 17)) &&
                                 (((params->fbzColorPath >> 23) & 3u) != 0u);
    const bool a_is_tex    = cca_passthrough && v_cc_a_sel == 1u;
    const bool a_is_color1 = cca_passthrough && v_cc_a_sel == 2u;
    const bool a_is_color0 = cca_local_only  && v_cca_local == 1u;
    const bool a_is_iter   = (cca_passthrough && v_cc_a_sel == 0u) || (cca_local_only && v_cca_local == 0u);
    bool use_const_alpha_val = false;
    bool use_diffuse_alpha_on_tex = false;
    bool use_diffuse_blend = false;
    uint32_t const_alpha_byte = 255u;
    if (alpha_blend) {
        const uint32_t src_f = (params->alphaMode >> 8) & 0xFu;
        const uint32_t dst_f = (params->alphaMode >> 12) & 0xFu;
        if (src_f == AFUNC_AONE && dst_f == AFUNC_AZERO) {
            /* P208: 1*src + 0*dst == opaque overwrite. */
            pkt.alphamode &= ~VOODOO2_ALPHAMODE_BLEND;
            alpha_blend = false;
        } else if (src_f == AFUNC_AZERO && dst_f == AFUNC_AONE) {
            /* P208/P212: 0*src + 1*dst == color no-op (exact offload & counter accounting when no depth write). */
            if (!(params->fbzMode & VOODOO2_FBZMODE_DEPTH_WR)) {
                Voodoo2VirglCounts noop_c;
                const bool noop_const_a = a_is_color1 || a_is_color0;
                const uint32_t noop_a_byte = a_is_color1 ? ((params->color1 >> 24) & 0xFFu)
                                                         : (a_is_color0 ? ((params->color0 >> 24) & 0xFFu) : 255u);
                voodoo2_virgl_count_fragments(device, params, y_flip, use_tex, pass1_tmu, pass1_lod,
                                              tex_w, tex_h, staged_fmt_flags, pass1_bilinear,
                                              use_chromakey, false, alpha_test, a_is_tex,
                                              noop_const_a, noop_a_byte, &noop_c);
                voodoo2_virgl_commit_counts(state, device, params, &noop_c);
                return true;
            }
            return false;
        } else if (src_f == AFUNC_AONE && dst_f == AFUNC_AONE) {
            pkt.additive_blend = true;
        } else if ((src_f == AFUNC_A_COLOR && dst_f == AFUNC_AZERO) ||
                   (src_f == AFUNC_AZERO && dst_f == AFUNC_A_COLOR)) {
            pkt.multiply_blend = true;
        } else if (src_f == AFUNC_ASRC_ALPHA && dst_f == AFUNC_AOMSRC_ALPHA) {
            if (!cca_passthrough && !cca_local_only)
                return false;
            if (tex_has_alpha && a_is_tex && !use_chromakey) {
                tex_flags |= WGPU_TEXTURE_BLEND_ALPHA;
            } else if (use_tex && (a_is_color1 || a_is_color0 || a_is_iter)) {
                /* P195: Exact 8-bit WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA for textured triangles
                 * (supports BOTH constant color0.a/color1.a AND varying interpolated iterA!). */
                if (alpha_test || (tmu1_mode != 0 && tmu1_mode != 4) || trilin_a4 != 0u)
                    return false;
                pkt.gouraud = true;
                use_diffuse_alpha_on_tex = true;
                use_diffuse_blend = true;
                if (a_is_color1) {
                    use_const_alpha_val = true;
                    const_alpha_byte = (params->color1 >> 24) & 0xFFu;
                } else if (a_is_color0) {
                    use_const_alpha_val = true;
                    const_alpha_byte = (params->color0 >> 24) & 0xFFu;
                }
            } else if (!use_tex && (a_is_color1 || a_is_color0 || a_is_iter)) {
                /* P100b/P127: Flat or Gouraud untextured translucent triangle via Gouraud alpha! */
                pkt.gouraud = true;
                use_diffuse_blend = true;
                if (a_is_color1) {
                    use_const_alpha_val = true;
                    const_alpha_byte = (params->color1 >> 24) & 0xFFu;
                } else if (a_is_color0) {
                    use_const_alpha_val = true;
                    const_alpha_byte = (params->color0 >> 24) & 0xFFu;
                }
            } else {
                return false;
            }
        } else {
            return false; /* Unsupported hardware blend factors -> fail closed to 86Box CPU */
        }
    }
    if (raw_stipple && !use_stipple_mask) {
        pkt.fbzmode &= ~VOODOO2_FBZMODE_STIPPLE; /* 0xFFFFFFFF stipple passes every pixel */
    }
    uint32_t stip_x0 = 0u, stip_y0 = 0u, stip_w = 0u, stip_h = 0u;
    bool use_tex_stipple_mask = false;
    bool use_z_stipple = false;
    bool z_stipple_replace_all_aux = false;
    uint16_t z_stipple_sentinel = 0xFFFFu;
    uint16_t z_stipple_zmin = 0xFFFFu, z_stipple_zmax = 0u;
    if (use_stipple_mask) {
        if (!use_tex && !alpha_test) {
            uint32_t min_x = device->h_disp, max_x = 0u, min_y = device->v_disp, max_y = 0u;
            const int32_t y_orig = (int32_t)device->v_disp << 4;
            for (uint32_t i = 0u; i < poly_n; ++i) {
                const int32_t sx_12_4 = poly[i].x;
                const int32_t sy_12_4 = y_flip ? (y_orig - poly[i].y) : poly[i].y;
                const int32_t sx_lo = sx_12_4 >> 4;
                const int32_t sx_hi = (sx_12_4 + 15) >> 4;
                const int32_t sy_lo = sy_12_4 >> 4;
                const int32_t sy_hi = (sy_12_4 + 15) >> 4;
                const uint32_t ux_lo = sx_lo < 0 ? 0u : (uint32_t)sx_lo;
                const uint32_t ux_hi = sx_hi < 0 ? 0u : (uint32_t)sx_hi;
                const uint32_t uy_lo = sy_lo < 0 ? 0u : (uint32_t)sy_lo;
                const uint32_t uy_hi = sy_hi < 0 ? 0u : (uint32_t)sy_hi;
                if (ux_lo < min_x) min_x = ux_lo;
                if (ux_hi > max_x) max_x = ux_hi;
                if (uy_lo < min_y) min_y = uy_lo;
                if (uy_hi > max_y) max_y = uy_hi;
            }
            stip_x0 = min_x & ~7u;
            stip_y0 = min_y & ~3u;
            uint32_t need_w = (max_x > stip_x0) ? (max_x - stip_x0) : 8u;
            uint32_t need_h = (max_y > stip_y0) ? (max_y - stip_y0) : 4u;
            stip_w = 8u; while (stip_w < need_w && stip_w < 256u) stip_w <<= 1;
            stip_h = 4u; while (stip_h < need_h && stip_h < 256u) stip_h <<= 1;
            if (stip_w >= need_w && stip_h >= need_h) {
                use_tex_stipple_mask = true;
                pkt.fbzmode &= ~VOODOO2_FBZMODE_STIPPLE;
                pkt.alphamode |= VOODOO2_ALPHAMODE_TEST;
                pkt.alpha_cmp = WGPU_DEPTH_GREATER;
                pkt.alpha_ref = use_diffuse_blend ? 0u : 128u;
                pkt.gouraud = true;
            }
        }
        if (!use_tex_stipple_mask) {
            /* P213: Exact fixed 8x4 FBZ_STIPPLE|FBZ_STIPPLE_PATT for textured (and large/alpha-tested)
             * triangles via hardware Z16 depth sentinel mask (preserves exact RGB565, Z16, filtering,
             * chromakey, alpha-test, blending, TMU0+TMU1, and fog without WGPU ABI changes!). */
            const uint64_t fb_bytes = (uint64_t)pkt.row_pitch_bytes * (uint64_t)pkt.height;
            const uint64_t c0 = pkt.fb_color_offset, c1 = c0 + fb_bytes;
            const uint64_t d0 = pkt.fb_depth_offset, d1 = d0 + fb_bytes;
            if (d1 > VOODOO2_FB_MAX_BYTES || (c0 < d1 && d0 < c1))
                return false;
            for (uint32_t sub = 0u; sub < n_sub; ++sub) {
                for (unsigned i = 0u; i < 3u; ++i) {
                    const uint16_t zv = voodoo2_eval_z16_at(params,
                        sc->sub_tris[sub][i].x - params->vertexAx,
                        sc->sub_tris[sub][i].y - params->vertexAy);
                    if (zv < z_stipple_zmin) z_stipple_zmin = zv;
                    if (zv > z_stipple_zmax) z_stipple_zmax = zv;
                }
            }
            const bool orig_depth_en = (pkt.fbzmode & VOODOO2_FBZMODE_DEPTH_EN) != 0u;
            const bool orig_depth_wr = (pkt.fbzmode & VOODOO2_FBZMODE_DEPTH_WR) != 0u;
            if (!orig_depth_en || (pkt.depth_cmp == WGPU_DEPTH_ALWAYS && !orig_depth_wr)) {
                z_stipple_replace_all_aux = true;
                z_stipple_sentinel = 0xFFFFu;
                pkt.fbzmode |= VOODOO2_FBZMODE_DEPTH_EN;
                pkt.fbzmode &= ~VOODOO2_FBZMODE_DEPTH_WR;
                pkt.depth_cmp = WGPU_DEPTH_EQUAL;
            } else if (pkt.depth_cmp == WGPU_DEPTH_LESS) {
                z_stipple_sentinel = 0x0000u;
            } else if (pkt.depth_cmp == WGPU_DEPTH_GREATER) {
                z_stipple_sentinel = 0xFFFFu;
            } else if (pkt.depth_cmp == WGPU_DEPTH_LEQUAL && z_stipple_zmin > 0u) {
                z_stipple_sentinel = 0x0000u;
            } else if (pkt.depth_cmp == WGPU_DEPTH_GEQUAL && z_stipple_zmax < 0xFFFFu) {
                z_stipple_sentinel = 0xFFFFu;
            } else if (pkt.depth_cmp == WGPU_DEPTH_EQUAL) {
                if (z_stipple_zmin > 0u) z_stipple_sentinel = 0x0000u;
                else if (z_stipple_zmax < 0xFFFFu) z_stipple_sentinel = 0xFFFFu;
                else return false;
            } else if (pkt.depth_cmp == WGPU_DEPTH_NEVER) {
                z_stipple_sentinel = 0x0000u;
            } else {
                return false; /* ALWAYS+DEPTH_WR, NOT_EQUAL, or full-range Z -> safe CPU fallback */
            }
            use_z_stipple = true;
            pkt.fbzmode &= ~VOODOO2_FBZMODE_STIPPLE;
        }
    }
    if (raw_chromakey && !use_chromakey) {
        pkt.fbzmode &= ~VOODOO2_FBZMODE_CHROMA; /* Bilinear chromakey proved impossible by RGB bbox */
    }
    if (use_chromakey) {
        /* Lowered to ARGB1555 cutout alpha-test in voodoo2_stage_tmu_texture(). */
        pkt.fbzmode &= ~VOODOO2_FBZMODE_CHROMA;
        pkt.alphamode |= VOODOO2_ALPHAMODE_TEST;
        pkt.alpha_cmp = WGPU_DEPTH_GREATER;
        pkt.alpha_ref = (use_diffuse_blend || use_bilinear_ck) ? 0u : 128u;
        pkt.gouraud = true;
    } else if (alpha_test) {
        if (tex_has_alpha && a_is_tex) {
            tex_flags |= WGPU_TEXTURE_SAMPLE_ALPHA;
        } else if (use_tex && (a_is_color1 || a_is_color0 || a_is_iter)) {
            /* P195: Non-texture alpha-test (iterA / color0.a / color1.a) on a textured triangle! */
            pkt.gouraud = true;
            use_diffuse_alpha_on_tex = true;
            if (a_is_color1) {
                use_const_alpha_val = true;
                const_alpha_byte = (params->color1 >> 24) & 0xFFu;
            } else if (a_is_color0) {
                use_const_alpha_val = true;
                const_alpha_byte = (params->color0 >> 24) & 0xFFu;
            }
        } else if (use_tex) {
            return false;
        }
    }

    /* P218/P219: Compute 86Box's exact integer pixel origin, FBZ_PARAM_ADJUST base Z/W, and check whether
     * direct pixel-center-adjusted WGPU vertex Z16 is mathematically exact at every pixel or needs the
     * 3-sentinel hardware Z-mask (for odd/fractional/negative-fractional/clamped-vertex/W-buffer gradients). */
    const int32_t z_x_orig = ((int32_t)(int16_t)(params->vertexAx & 0xFFFFu) + 7) >> 4;
    const int32_t z_y_orig = ((int32_t)(int16_t)(params->vertexAy & 0xFFFFu) + 7) >> 4;
    int64_t z_base_20_12 = (int64_t)params->startZ;
    int64_t w_base_32_32 = params->startW;
    if (params->fbzColorPath & FBZ_PARAM_ADJUST) {
        int pdx = 8 - (params->vertexAx & 0xf);
        if ((params->vertexAx & 0xf) > 8) pdx += 16;
        int pdy = 8 - (params->vertexAy & 0xf);
        if ((params->vertexAy & 0xf) > 8) pdy += 16;
        z_base_20_12 += ((int64_t)pdx * (int64_t)params->dZdX + (int64_t)pdy * (int64_t)params->dZdY) >> 4;
        w_base_32_32 += ((int64_t)pdx * params->dWdX + (int64_t)pdy * params->dWdY) >> 4;
    }
    const bool orig_depth_en_all = (params->fbzMode & FBZ_DEPTH_ENABLE) != 0u;
    const bool orig_depth_wr_all = (params->fbzMode & FBZ_DEPTH_WMASK) != 0u;
    const uint32_t orig_z_cmp_op = (params->fbzMode >> 5) & 7u;
    bool exact_vtx_z_ok = true;
    if (orig_depth_en_all && !z_stipple_replace_all_aux) {
        for (uint32_t sub = 0u; sub < n_sub && exact_vtx_z_ok; ++sub) {
            for (unsigned i = 0u; i < 3u; ++i) {
                uint16_t tmp_z = 0u;
                if (!voodoo2_eval_exact_vtx_z16(params, z_x_orig, z_y_orig, z_base_20_12, w_base_32_32,
                                                sc->sub_tris[sub][i].x, sc->sub_tris[sub][i].y, &tmp_z)) {
                    exact_vtx_z_ok = false;
                    break;
                }
            }
        }
    }
    const bool use_exact_z_mask = orig_depth_en_all && !z_stipple_replace_all_aux && !exact_vtx_z_ok;
    if (use_exact_z_mask) {
        const uint64_t fb_bytes = (uint64_t)pkt.row_pitch_bytes * (uint64_t)pkt.height;
        const uint64_t c0 = pkt.fb_color_offset, c1 = c0 + fb_bytes;
        const uint64_t d0 = pkt.fb_depth_offset, d1 = d0 + fb_bytes;
        if (d1 > VOODOO2_FB_MAX_BYTES || (c0 < d1 && d0 < c1))
            return false;
        pkt.fbzmode |= VOODOO2_FBZMODE_DEPTH_EN | VOODOO2_FBZMODE_DEPTH_WR;
        pkt.depth_cmp = WGPU_DEPTH_LESS;
    }

    /* Pre-validate ALL clipped/subdivided sub-triangles (1..VOODOO2_MAX_SUB) and Pass 2/3/4 BEFORE submitting Pass 1! */
    bool any_fog_mul_pass = false;
    bool any_fog_add_pass = false;
    bool any_trilin_pass = false;
    const bool has_tmu1_pass2 = (tmu1_mode != 0 && tmu1_mode != 4 && tmu1_mode != 8);
    const bool has_rgb_scale = modulate || use_1tmu_trilin_scale;
    const uint32_t base_tex_flags = tex_flags;
    const Voodoo2TriPacket base_pkt = pkt;
    const int32_t y_origin_12_4 = (int32_t)device->v_disp << 4;

    for (uint32_t sub = 0u; sub < n_sub; ++sub) {
        Voodoo2TriPacket spkt = base_pkt;
        if (y_flip)
            spkt.fbzmode &= ~(1u << 17);
        uint32_t stex_flags = base_tex_flags;
        const Voodoo2ClipPt sv[3] = { sc->sub_tris[sub][0], sc->sub_tris[sub][1], sc->sub_tris[sub][2] };
        const int32_t sdxs[3] = {
            sv[0].x - params->vertexAx, sv[1].x - params->vertexAx, sv[2].x - params->vertexAx
        };
        const int32_t sdys[3] = {
            sv[0].y - params->vertexAy, sv[1].y - params->vertexAy, sv[2].y - params->vertexAy
        };
        uint16_t raw_z16[3];
        for (unsigned i = 0u; i < 3u; ++i) {
            spkt.v[i].x12_4 = sv[i].x;
            spkt.v[i].y12_4 = y_flip ? (y_origin_12_4 - sv[i].y) : sv[i].y;
            raw_z16[i]      = voodoo2_eval_z16_at(params, sdxs[i], sdys[i]);
            if (z_stipple_replace_all_aux) {
                spkt.v[i].z16 = 0x0000u;
            } else if (use_exact_z_mask) {
                spkt.v[i].z16 = 0x0001u;
            } else if (orig_depth_en_all) {
                uint16_t ez = raw_z16[i];
                (void)voodoo2_eval_exact_vtx_z16(params, z_x_orig, z_y_orig, z_base_20_12, w_base_32_32,
                                                 sv[i].x, sv[i].y, &ez);
                spkt.v[i].z16 = ez;
            } else {
                spkt.v[i].z16 = raw_z16[i];
            }
            if (use_tex && !modulate) {
                uint32_t a = 0xFF000000u;
                if (use_diffuse_alpha_on_tex) {
                    a = use_const_alpha_val
                        ? (const_alpha_byte << 24)
                        : (voodoo2_eval_argb_at(params, sdxs[i], sdys[i]) & 0xFF000000u);
                }
                spkt.v[i].argb = a | 0x00FFFFFFu;
            } else {
                uint32_t argb = cc_local_color0 ? params->color0 : voodoo2_eval_argb_at(params, sdxs[i], sdys[i]);
                if (use_const_alpha_val)
                    argb = (const_alpha_byte << 24) | (argb & 0x00FFFFFFu);
                else if (cc_local_color0 && (use_diffuse_blend || alpha_test) && a_is_iter)
                    argb = (voodoo2_eval_argb_at(params, sdxs[i], sdys[i]) & 0xFF000000u) | (argb & 0x00FFFFFFu);
                if ((use_chromakey || use_tex_stipple_mask) && !use_diffuse_blend)
                    argb = 0xFF000000u | (argb & 0x00FFFFFFu);
                spkt.v[i].argb = argb;
            }
            if (use_1tmu_trilin_scale) {
                const uint32_t c = spkt.v[i].argb;
                const uint32_t r = (((c >> 16) & 0xFFu) * trilin_1tmu_scale + 127u) / 255u;
                const uint32_t g = (((c >> 8) & 0xFFu) * trilin_1tmu_scale + 127u) / 255u;
                const uint32_t b = ((c & 0xFFu) * trilin_1tmu_scale + 127u) / 255u;
                spkt.v[i].argb = (c & 0xFF000000u) | (r << 16) | (g << 8) | b;
            }
            if ((use_chromakey || use_tex_stipple_mask) && use_diffuse_blend &&
                ((spkt.v[i].argb >> 24) == 0u) && (spkt.fbzmode & VOODOO2_FBZMODE_DEPTH_WR))
                return false; /* A=0 with depth-write must not be skipped by A>0 cutout test */
        }

        bool use_fog_mul_pass = false;
        bool use_fog_add_pass = false;
        bool fog_modulate_pass2 = false;
        bool drop_tex_for_fog_mult = false;
        uint32_t fog_mul_rgb[3] = { 0u, 0u, 0u };
        uint32_t fog_add_rgb[3] = { 0u, 0u, 0u };
        if (defer_modulate_to_mul_pass) {
            for (unsigned i = 0u; i < 3u; ++i)
                fog_mul_rgb[i] = 0xFF000000u | (spkt.v[i].argb & 0x00FFFFFFu);
            use_fog_mul_pass = true;
        }
        if (fog_const) {
            const uint32_t fr = params->fogColor.r, fg = params->fogColor.g, fb = params->fogColor.b;
            if (fr == 0u && fg == 0u && fb == 0u) {
                spkt.fogmode = 0u;
            } else if (!use_tex) {
                for (unsigned i = 0u; i < 3u; ++i) {
                    const uint32_t c = spkt.v[i].argb;
                    uint32_t r = ((c >> 16) & 0xFFu) + fr; if (r > 255u) r = 255u;
                    uint32_t g = ((c >> 8) & 0xFFu) + fg;  if (g > 255u) g = 255u;
                    uint32_t b = (c & 0xFFu) + fb;         if (b > 255u) b = 255u;
                    spkt.v[i].argb = (c & 0xFF000000u) | (r << 16) | (g << 8) | b;
                }
                spkt.fogmode = 0u;
            } else if (!alpha_blend && !alpha_test) {
                /* P96/P99/P124/P195/P201: FOG_CONSTANT on textured (incl. chromakey, modulated, TMU1 & trilinear): final additive Pass + fogColor! */
                for (unsigned i = 0u; i < 3u; ++i)
                    fog_add_rgb[i] = 0xFF000000u | (fr << 16) | (fg << 8) | fb;
                spkt.fogmode = 0u;
                use_fog_add_pass = true;
            } else {
                return false;
            }
        } else if (use_fog) {
            const uint32_t fsrc = fsrc_global;
            uint32_t f[3];
            if (fsrc == FOG_ALPHA) {
                for (unsigned i = 0u; i < 3u; ++i)
                    f[i] = (voodoo2_eval_argb_at(params, sdxs[i], sdys[i]) >> 24) & 0xFFu;
            } else if (fsrc == FOG_Z) {
                for (unsigned i = 0u; i < 3u; ++i)
                    f[i] = (raw_z16[i] >> 8) & 0xFFu;
            } else if (fsrc == (FOG_Z | FOG_ALPHA)) {
                for (unsigned i = 0u; i < 3u; ++i) {
                    const int64_t w = params->startW + (params->dWdX * (int64_t)sdxs[i] + params->dWdY * (int64_t)sdys[i]) / 16;
                    int32_t fa = (int32_t)((w >> 32) & 0xFF);
                    if (fa < 0) fa = 0;
                    if (fa > 255) fa = 255;
                    f[i] = (uint32_t)fa;
                }
            } else {
                for (unsigned i = 0u; i < 3u; ++i)
                    f[i] = voodoo2_eval_fog_w_at(params, sdxs[i], sdys[i], NULL);
            }
            const uint32_t fr = fog_add ? 0u : (uint32_t)params->fogColor.r;
            const uint32_t fg = fog_add ? 0u : (uint32_t)params->fogColor.g;
            const uint32_t fb = fog_add ? 0u : (uint32_t)params->fogColor.b;
            if (fog_mult) {
                if (use_tex && (use_chromakey || alpha_test || alpha_blend))
                    return false;
                for (unsigned i = 0u; i < 3u; ++i) {
                    const uint32_t r = (fr * (f[i] + 1u)) >> 8;
                    const uint32_t g = (fg * (f[i] + 1u)) >> 8;
                    const uint32_t b = (fb * (f[i] + 1u)) >> 8;
                    spkt.v[i].argb = (spkt.v[i].argb & 0xFF000000u) | (r << 16) | (g << 8) | b;
                }
                drop_tex_for_fog_mult = true;
                use_fog_mul_pass = false;
                spkt.gouraud = true;
                spkt.fogmode = 0u;
            } else if (f[0] == 0u && f[1] == 0u && f[2] == 0u) {
                spkt.fogmode = 0u;
            } else {
                const bool color_const = ((spkt.v[0].argb & 0xFFFFFFu) == (spkt.v[1].argb & 0xFFFFFFu) &&
                                          (spkt.v[0].argb & 0xFFFFFFu) == (spkt.v[2].argb & 0xFFFFFFu));
                const bool fog_const_tri = (f[0] == f[1] && f[0] == f[2]);
                if (!use_tex) {
                    if (color_const || fog_const_tri) {
                        for (unsigned i = 0u; i < 3u; ++i) {
                            const uint32_t c = spkt.v[i].argb;
                            const uint32_t inv = 255u - f[i];
                            const uint32_t r = (((c >> 16) & 0xFFu) * inv + fr * f[i]) / 255u;
                            const uint32_t g = (((c >> 8) & 0xFFu) * inv + fg * f[i]) / 255u;
                            const uint32_t b = ((c & 0xFFu) * inv + fb * f[i]) / 255u;
                            spkt.v[i].argb = (c & 0xFF000000u) | (r << 16) | (g << 8) | b;
                        }
                        spkt.gouraud = true;
                        spkt.fogmode = 0u;
                    } else if (!alpha_blend && !alpha_test) {
                        /* P125: Exact multi-pass C(x,y)*(1-f(x,y)) + C_fog*f(x,y) when BOTH color and fog vary. */
                        for (unsigned i = 0u; i < 3u; ++i) {
                            const uint32_t inv = 255u - f[i];
                            fog_mul_rgb[i] = 0xFF000000u | (inv << 16) | (inv << 8) | inv;
                            const uint32_t ar = (fr * f[i]) / 255u;
                            const uint32_t ag = (fg * f[i]) / 255u;
                            const uint32_t ab = (fb * f[i]) / 255u;
                            fog_add_rgb[i] = 0xFF000000u | (ar << 16) | (ag << 8) | ab;
                        }
                        spkt.gouraud = true;
                        spkt.fogmode = 0u;
                        use_fog_mul_pass = true;
                        use_fog_add_pass = (fr != 0u || fg != 0u || fb != 0u);
                    } else {
                        return false;
                    }
                } else if (tmu1_mode == 2) {
                    /* P201: Exact post-clamp (clamp(T0+T1) * C?) * (1-f) + C_fog*f via Pass 3 mul + Pass 4 add! */
                    if (alpha_blend || alpha_test || (defer_modulate_to_mul_pass && !color_const && !fog_const_tri))
                        return false;
                    for (unsigned i = 0u; i < 3u; ++i) {
                        const uint32_t inv = 255u - f[i];
                        const uint32_t cr = defer_modulate_to_mul_pass ? ((((fog_mul_rgb[i] >> 16) & 0xFFu) * inv) / 255u) : inv;
                        const uint32_t cg = defer_modulate_to_mul_pass ? ((((fog_mul_rgb[i] >> 8) & 0xFFu) * inv) / 255u) : inv;
                        const uint32_t cb = defer_modulate_to_mul_pass ? (((fog_mul_rgb[i] & 0xFFu) * inv) / 255u) : inv;
                        fog_mul_rgb[i] = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
                        const uint32_t ar = (fr * f[i]) / 255u;
                        const uint32_t ag = (fg * f[i]) / 255u;
                        const uint32_t ab = (fb * f[i]) / 255u;
                        fog_add_rgb[i] = 0xFF000000u | (ar << 16) | (ag << 8) | ab;
                    }
                    spkt.gouraud = true;
                    spkt.fogmode = 0u;
                    use_fog_mul_pass = true;
                    use_fog_add_pass = (fr != 0u || fg != 0u || fb != 0u);
                } else {
                    const bool mod_fog_exact = !has_rgb_scale || color_const || fog_const_tri;
                    if (mod_fog_exact && fr == 0u && fg == 0u && fb == 0u) {
                        /* Black fog / FOG_ADD: exact on TMU0, TMU0*TMU1, TMU1-alpha, trilinear, detail, passthrough, and modulated! */
                        stex_flags |= WGPU_TEXTURE_MODULATE;
                        for (unsigned i = 0u; i < 3u; ++i) {
                            const uint32_t inv = 255u - f[i];
                            const uint32_t cr = has_rgb_scale ? ((((spkt.v[i].argb >> 16) & 0xFFu) * inv) / 255u) : inv;
                            const uint32_t cg = has_rgb_scale ? ((((spkt.v[i].argb >> 8) & 0xFFu) * inv) / 255u) : inv;
                            const uint32_t cb = has_rgb_scale ? (((spkt.v[i].argb & 0xFFu) * inv) / 255u) : inv;
                            spkt.v[i].argb = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
                        }
                        fog_modulate_pass2 = true;
                        spkt.gouraud = true;
                        spkt.fogmode = 0u;
                    } else if (mod_fog_exact && !alpha_blend && !alpha_test) {
                        /* P94/P99/P124/P195: Colored textured fog on TMU0 (incl. chromakey), TMU0*TMU1, TMU1-alpha, trilinear, detail, passthrough, AND modulated! */
                        stex_flags |= WGPU_TEXTURE_MODULATE;
                        for (unsigned i = 0u; i < 3u; ++i) {
                            const uint32_t inv = 255u - f[i];
                            const uint32_t cr = has_rgb_scale ? ((((spkt.v[i].argb >> 16) & 0xFFu) * inv) / 255u) : inv;
                            const uint32_t cg = has_rgb_scale ? ((((spkt.v[i].argb >> 8) & 0xFFu) * inv) / 255u) : inv;
                            const uint32_t cb = has_rgb_scale ? (((spkt.v[i].argb & 0xFFu) * inv) / 255u) : inv;
                            spkt.v[i].argb = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
                            const uint32_t ar = (fr * f[i]) / 255u;
                            const uint32_t ag = (fg * f[i]) / 255u;
                            const uint32_t ab = (fb * f[i]) / 255u;
                            fog_add_rgb[i] = 0xFF000000u | (ar << 16) | (ag << 8) | ab;
                        }
                        fog_modulate_pass2 = true;
                        spkt.gouraud = true;
                        spkt.fogmode = 0u;
                        use_fog_add_pass = true;
                    } else if (!mod_fog_exact && !alpha_blend && !alpha_test) {
                        /* P125/P195: Exact multi-pass (tex*C(x,y))*(1-f(x,y)) + C_fog*f(x,y) when BOTH color and fog vary (incl. chromakey)! */
                        for (unsigned i = 0u; i < 3u; ++i) {
                            const uint32_t inv = 255u - f[i];
                            fog_mul_rgb[i] = 0xFF000000u | (inv << 16) | (inv << 8) | inv;
                            const uint32_t ar = (fr * f[i]) / 255u;
                            const uint32_t ag = (fg * f[i]) / 255u;
                            const uint32_t ab = (fb * f[i]) / 255u;
                            fog_add_rgb[i] = 0xFF000000u | (ar << 16) | (ag << 8) | ab;
                        }
                        spkt.gouraud = true;
                        spkt.fogmode = 0u;
                        use_fog_mul_pass = true;
                        use_fog_add_pass = (fr != 0u || fg != 0u || fb != 0u);
                    } else {
                        return false;
                    }
                }
            }
        }

        if (use_tex && !drop_tex_for_fog_mult) {
            if (!voodoo2_eval_tmu_uvq(params, pass1_tmu, tex_w, tex_h, sdxs, sdys, &spkt))
                return false;
            spkt.has_tmu0 = true;
            spkt.tex_offset = VOODOO2_TEX_STAGE_OFFSET;
            spkt.tex_width = tex_w;
            spkt.tex_height = tex_h;
            spkt.tex_pitch = tex_w * 2u;
            spkt.tex_flags = stex_flags;
        } else if (use_tex_stipple_mask) {
            /* P195: Stage aligned power-of-2 8x4 stipple mask as ARGB1555 texture (u,v in [0,1], no REPEAT needed!). */
            for (unsigned i = 0u; i < 3u; ++i) {
                const int32_t rel_x = spkt.v[i].x12_4 - (int32_t)(stip_x0 << 4);
                const int32_t rel_y = spkt.v[i].y12_4 - (int32_t)(stip_y0 << 4);
                if (rel_x < 0 || rel_y < 0)
                    return false;
                const uint32_t u = ((uint32_t)rel_x << 12) / stip_w;
                const uint32_t v = ((uint32_t)rel_y << 12) / stip_h;
                if (u > WGPU_TEXTURE_ONE || v > WGPU_TEXTURE_ONE)
                    return false;
                spkt.v[i].u16_16 = u;
                spkt.v[i].v16_16 = v;
                spkt.v[i].q16 = 1u;
            }
            spkt.has_tmu0 = true;
            spkt.tex_offset = VOODOO2_TEX_STAGE_OFFSET;
            spkt.tex_width = stip_w;
            spkt.tex_height = stip_h;
            spkt.tex_pitch = stip_w * 2u;
            spkt.tex_flags = WGPU_TEXTURE_MODULATE | WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_SAMPLE_ALPHA;
        }

        sc->out_use_tex1[sub] = false;
        sc->out_use_tex2[sub] = false;
        sc->out_use_tex_fmul[sub] = false;
        sc->out_use_tex3[sub] = false;
        if (!bare_voodoo2_to_wgpu_triangle(&spkt, &sc->tris1[sub], &sc->texs1[sub], &sc->out_use_tex1[sub]))
            return false;

        const bool use_trilin_pass = (use_tex && !drop_tex_for_fog_mult && trilin_a4 != 0u);
        if (use_trilin_pass && ((tmu1_mode != 0 && tmu1_mode != 8) || alpha_blend || alpha_test || use_chromakey))
            return false;
        if (sub > 0u && use_trilin_pass != any_trilin_pass)
            return false;
        if (use_bilinear_ck && (use_fog_mul_pass || use_fog_add_pass))
            return false; /* Bilinear boundary alpha < 255 would attenuate additive/multiply fog pass */
        any_fog_mul_pass |= use_fog_mul_pass;
        any_fog_add_pass |= use_fog_add_pass;
        any_trilin_pass = use_trilin_pass;

        if (has_tmu1_pass2 && !drop_tex_for_fog_mult) {
            const uint32_t t2_w = (uint32_t)(params->tex_w_mask[pass2_tmu][pass2_lod] + 1);
            const uint32_t t2_h = (uint32_t)(params->tex_h_mask[pass2_tmu][pass2_lod] + 1);
            if (t2_w == 0u || t2_h == 0u || t2_w > 256u || t2_h > 256u ||
                (t2_w & (t2_w - 1u)) != 0u || (t2_h & (t2_h - 1u)) != 0u)
                return false;
            Voodoo2TriPacket pkt2 = spkt;
            if (!voodoo2_eval_tmu_uvq(params, pass2_tmu, t2_w, t2_h, sdxs, sdys, &pkt2))
                return false;
            uint32_t t2_flags = voodoo2_tmu_addr_flags(params, pass2_tmu);
            if (params->textureMode[pass2_tmu] & 0x06u) t2_flags |= WGPU_TEXTURE_FILTER_LINEAR;
            pkt2.alphamode = VOODOO2_ALPHAMODE_BLEND;
            if (tmu1_mode == 1)      pkt2.multiply_blend = true;
            else if (tmu1_mode == 2) pkt2.additive_blend = true;
            else if (tmu1_mode == 9) {
                /* P208: Full 8-bit constant detail blend via WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA. */
                pkt2.gouraud = true;
                for (unsigned i = 0u; i < 3u; ++i)
                    pkt2.v[i].argb = (detail_alpha << 24) | (spkt.v[i].argb & 0x00FFFFFFu);
                if (fog_modulate_pass2 || modulate) t2_flags |= WGPU_TEXTURE_MODULATE;
            } else {
                t2_flags |= WGPU_TEXTURE_BLEND_ALPHA;
                if (fog_modulate_pass2 || modulate) t2_flags |= WGPU_TEXTURE_MODULATE;
            }
            voodoo2_setup_followup_depth(&pkt2, use_exact_z_mask);
            pkt2.tex_width = t2_w;
            pkt2.tex_height = t2_h;
            pkt2.tex_pitch = t2_w * 2u;
            pkt2.tex_flags = t2_flags;
            if (!bare_voodoo2_to_wgpu_triangle(&pkt2, &sc->tris2[sub], &sc->texs2[sub], &sc->out_use_tex2[sub]))
                return false;
        } else if (use_trilin_pass) {
            const int trilin_tmu2 = (tmu1_mode == 8) ? pass2_tmu : 0;
            const uint32_t trilin_lod2 = (tmu1_mode == 8) ? pass2_lod : (lod0 + 1u);
            const uint32_t t2_w = (uint32_t)(params->tex_w_mask[trilin_tmu2][trilin_lod2] + 1);
            const uint32_t t2_h = (uint32_t)(params->tex_h_mask[trilin_tmu2][trilin_lod2] + 1);
            if (t2_w == 0u || t2_h == 0u || t2_w > 256u || t2_h > 256u ||
                (t2_w & (t2_w - 1u)) != 0u || (t2_h & (t2_h - 1u)) != 0u)
                return false;
            Voodoo2TriPacket pkt2 = spkt;
            if (!voodoo2_eval_tmu_uvq(params, trilin_tmu2, t2_w, t2_h, sdxs, sdys, &pkt2))
                return false;
            pkt2.alphamode = VOODOO2_ALPHAMODE_BLEND;
            voodoo2_setup_followup_depth(&pkt2, use_exact_z_mask);
            pkt2.tex_width = t2_w;
            pkt2.tex_height = t2_h;
            pkt2.tex_pitch = t2_w * 2u;
            uint32_t tr2_flags = voodoo2_tmu_addr_flags(params, trilin_tmu2);
            if (params->textureMode[trilin_tmu2] & 0x06u) tr2_flags |= WGPU_TEXTURE_FILTER_LINEAR;
            pkt2.tex_flags = tr2_flags | WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_BLEND_ALPHA |
                             ((fog_modulate_pass2 || modulate) ? WGPU_TEXTURE_MODULATE : 0u);
            if (!bare_voodoo2_to_wgpu_triangle(&pkt2, &sc->tris2[sub], &sc->texs2[sub], &sc->out_use_tex2[sub]))
                return false;
        }

        if (use_fog_mul_pass) {
            Voodoo2TriPacket pkt_fmul = spkt;
            const bool mask_pass = use_chromakey || use_tex_stipple_mask;
            for (unsigned i = 0u; i < 3u; ++i) {
                pkt_fmul.v[i].argb = fog_mul_rgb[i];
                if (!mask_pass) {
                    pkt_fmul.v[i].u16_16 = 0u;
                    pkt_fmul.v[i].v16_16 = 0u;
                    pkt_fmul.v[i].q16 = 65535u;
                }
            }
            pkt_fmul.gouraud = true;
            pkt_fmul.alphamode = VOODOO2_ALPHAMODE_BLEND | (mask_pass ? VOODOO2_ALPHAMODE_TEST : 0u);
            pkt_fmul.multiply_blend = true;
            pkt_fmul.additive_blend = false;
            voodoo2_setup_followup_depth(&pkt_fmul, use_exact_z_mask);
            pkt_fmul.has_tmu0 = true;
            pkt_fmul.tex_offset = VOODOO2_TEX_STAGE_OFFSET;
            if (mask_pass) {
                pkt_fmul.tex_flags = (spkt.tex_flags & (WGPU_TEXTURE_REPEAT | WGPU_TEXTURE_MIXED_AXES | WGPU_TEXTURE_MIRROR_AXES)) |
                                     WGPU_TEXTURE_MODULATE | WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_SAMPLE_ALPHA;
            } else {
                pkt_fmul.tex_width = 2u;
                pkt_fmul.tex_height = 2u;
                pkt_fmul.tex_pitch = 4u;
                pkt_fmul.tex_flags = WGPU_TEXTURE_MODULATE;
            }
            if (!bare_voodoo2_to_wgpu_triangle(&pkt_fmul, &sc->tris_fmul[sub], &sc->texs_fmul[sub], &sc->out_use_tex_fmul[sub]))
                return false;
        }

        if (use_fog_add_pass) {
            Voodoo2TriPacket pkt3 = spkt;
            const bool mask_pass = use_chromakey || use_tex_stipple_mask;
            for (unsigned i = 0u; i < 3u; ++i) {
                pkt3.v[i].argb = fog_add_rgb[i];
                if (!mask_pass) {
                    pkt3.v[i].u16_16 = 0u;
                    pkt3.v[i].v16_16 = 0u;
                    pkt3.v[i].q16 = 65535u;
                }
            }
            pkt3.gouraud = true;
            pkt3.alphamode = VOODOO2_ALPHAMODE_BLEND | (mask_pass ? VOODOO2_ALPHAMODE_TEST : 0u);
            pkt3.additive_blend = true;
            voodoo2_setup_followup_depth(&pkt3, use_exact_z_mask);
            pkt3.has_tmu0 = true;
            pkt3.tex_offset = VOODOO2_TEX_STAGE_OFFSET;
            if (mask_pass) {
                pkt3.tex_flags = (spkt.tex_flags & (WGPU_TEXTURE_REPEAT | WGPU_TEXTURE_MIXED_AXES | WGPU_TEXTURE_MIRROR_AXES)) |
                                 WGPU_TEXTURE_MODULATE | WGPU_TEXTURE_ARGB1555 | WGPU_TEXTURE_SAMPLE_ALPHA;
            } else {
                pkt3.tex_width = 2u;
                pkt3.tex_height = 2u;
                pkt3.tex_pitch = 4u;
                pkt3.tex_flags = WGPU_TEXTURE_MODULATE;
            }
            if (!bare_voodoo2_to_wgpu_triangle(&pkt3, &sc->tris3[sub], &sc->texs3[sub], &sc->out_use_tex3[sub]))
                return false;
        }
    }

    /* P213/P215/P218: Determine whether Pass 2/3/4 use exact Pass-1 Z-change acceptance mask (strict comparators). */
    const bool multi_pass_after_p1 = (has_tmu1_pass2 && sc->out_use_tex2[0]) ||
                                     any_trilin_pass || any_fog_mul_pass || any_fog_add_pass;
    const bool use_p1_zmask = !use_exact_z_mask && multi_pass_after_p1 &&
                              (pkt.fbzmode & VOODOO2_FBZMODE_DEPTH_EN) != 0u &&
                              (pkt.fbzmode & VOODOO2_FBZMODE_DEPTH_WR) != 0u &&
                              (pkt.depth_cmp == WGPU_DEPTH_LESS ||
                               pkt.depth_cmp == WGPU_DEPTH_GREATER ||
                               pkt.depth_cmp == WGPU_DEPTH_NOT_EQUAL);
    if (use_z_stipple && !z_stipple_replace_all_aux && !use_exact_z_mask && multi_pass_after_p1 && !use_p1_zmask &&
        (pkt.fbzmode & VOODOO2_FBZMODE_DEPTH_WR)) {
        if ((z_stipple_sentinel == 0x0000u && z_stipple_zmin == 0x0000u) ||
            (z_stipple_sentinel == 0xFFFFu && z_stipple_zmax == 0xFFFFu))
            return false;
    }

    /* P212: Compute exact 86Box-matching fragment counters BEFORE any GPU submit mutates aux_offset
     * or stages a different texture into VOODOO2_TEX_STAGE_OFFSET. */
    Voodoo2VirglCounts counts;
    voodoo2_virgl_count_fragments(device, params, y_flip, use_tex, pass1_tmu, pass1_lod,
                                  tex_w, tex_h, staged_fmt_flags, pass1_bilinear,
                                  use_chromakey, false, alpha_test, a_is_tex,
                                  use_const_alpha_val, const_alpha_byte, &counts);

    /* P211: Compute exact union bounding box across all WGPU sub-triangles & 86Box spans and
     * snapshot pre-draw color (+ depth if written or used by Z-stipple) BEFORE any virgl_submit(). */
    int32_t rb_x0 = counts.bx1 >= 0 ? counts.bx0 : (int32_t)device->h_disp;
    int32_t rb_x1 = counts.bx1 >= 0 ? counts.bx1 : -1;
    int32_t rb_y0 = counts.bx1 >= 0 ? counts.by0 : (int32_t)device->v_disp;
    int32_t rb_y1 = counts.bx1 >= 0 ? counts.by1 : -1;
    for (uint32_t sub = 0u; sub < n_sub; ++sub) {
        for (unsigned i = 0u; i < 3u; ++i) {
            const int32_t xlo = (int32_t)(sc->tris1[sub].vertices[i].x / WGPU_TRIANGLE_SUBPIXEL);
            const int32_t xhi = (int32_t)((sc->tris1[sub].vertices[i].x + WGPU_TRIANGLE_SUBPIXEL - 1u) / WGPU_TRIANGLE_SUBPIXEL);
            const int32_t ylo = (int32_t)(sc->tris1[sub].vertices[i].y / WGPU_TRIANGLE_SUBPIXEL);
            const int32_t yhi = (int32_t)((sc->tris1[sub].vertices[i].y + WGPU_TRIANGLE_SUBPIXEL - 1u) / WGPU_TRIANGLE_SUBPIXEL);
            if (xlo < rb_x0) rb_x0 = xlo;
            if (xhi > rb_x1) rb_x1 = xhi;
            if (ylo < rb_y0) rb_y0 = ylo;
            if (yhi > rb_y1) rb_y1 = yhi;
        }
    }
    if (rb_x0 < 0) rb_x0 = 0;
    if (rb_y0 < 0) rb_y0 = 0;
    if (rb_x1 >= (int32_t)device->h_disp) rb_x1 = (int32_t)device->h_disp - 1;
    if (rb_y1 >= (int32_t)device->v_disp) rb_y1 = (int32_t)device->v_disp - 1;
    const bool has_rb_box = (rb_x0 <= rb_x1 && rb_y0 <= rb_y1);
    const uint32_t rb_bw = has_rb_box ? (uint32_t)(rb_x1 - rb_x0 + 1) : 0u;
    const uint32_t rb_bh = has_rb_box ? (uint32_t)(rb_y1 - rb_y0 + 1) : 0u;
    const bool save_depth = has_rb_box && (((params->fbzMode & (FBZ_DEPTH_ENABLE | FBZ_DEPTH_WMASK)) ==
                                           (FBZ_DEPTH_ENABLE | FBZ_DEPTH_WMASK)) || use_z_stipple || use_exact_z_mask);
    if (has_rb_box) {
        if (!voodoo2_ensure_rollback(state, rb_bw * rb_bh))
            return false;
        voodoo2_copy_box_from_fb(device->fb_mem, params->draw_offset, (uint32_t)device->row_width,
                                 (uint32_t)rb_x0, (uint32_t)rb_y0, rb_bw, rb_bh, state->rollback_color);
        if (save_depth) {
            voodoo2_copy_box_from_fb(device->fb_mem, params->aux_offset, (uint32_t)device->row_width,
                                     (uint32_t)rb_x0, (uint32_t)rb_y0, rb_bw, rb_bh, state->rollback_depth);
        }
        if (use_exact_z_mask) {
            /* P218/P219: Pre-populate aux_offset with 3-sentinel hardware Z-mask (0x0002=eligible,
             * 0x0000=rejected). Pass 1 runs LESS with z16=1 and DEPTH_WR=1 so accepted pixels become
             * 0x0001, rejected depth stays 0x0000, and alpha/chroma/coverage-rejected pixels stay 0x0002. */
            const int y_origin = (device->v_disp > 0) ? (device->v_disp - 1) : 0;
            const bool is_wbuf = (params->fbzMode & FBZ_W_BUFFER) != 0u;
            const bool has_bias = (params->fbzMode & FBZ_DEPTH_BIAS) != 0u;
            const bool has_src_z = (params->fbzMode & FBZ_DEPTH_SOURCE) != 0u;
            const int32_t z_bias = (int16_t)(params->zaColor & 0xFFFFu);
            const uint32_t src_z_val = params->zaColor & 0xFFFFu;
            for (uint32_t r = 0u; r < rb_bh; ++r) {
                const uint32_t row = (uint32_t)rb_y0 + r;
                const uint32_t row_bits = (row & 3u) << 3;
                const int unflipped_y = y_flip ? (y_origin - (int)row) : (int)row;
                const int64_t dy_px = (int64_t)(unflipped_y - z_y_orig);
                const int64_t row_z = z_base_20_12 + (int64_t)params->dZdY * dy_px;
                const int64_t row_w = w_base_32_32 + params->dWdY * dy_px;
                uint16_t *aux_row = (uint16_t *)(device->fb_mem + params->aux_offset + row * (uint32_t)device->row_width);
                const uint16_t *saved_row = state->rollback_depth + r * rb_bw;
                uint16_t *post_row = state->rollback_post_depth + r * rb_bw;
                for (uint32_t c = 0u; c < rb_bw; ++c) {
                    const uint32_t col = (uint32_t)rb_x0 + c;
                    const int64_t dx_px = (int64_t)((int)col - z_x_orig);
                    int32_t nd;
                    if (is_wbuf) {
                        nd = (int32_t)voodoo2_eval_w_depth(row_w + params->dWdX * dx_px);
                    } else {
                        const int64_t z20_12 = row_z + (int64_t)params->dZdX * dx_px;
                        nd = (int32_t)(z20_12 >> 12);
                        if (nd < 0) nd = 0;
                        if (nd > 65535) nd = 65535;
                    }
                    if (has_bias) {
                        nd += z_bias;
                        if (nd < 0) nd = 0;
                        if (nd > 65535) nd = 65535;
                    }
                    post_row[c] = (uint16_t)nd;
                    const bool stip_out = use_z_stipple && !z_stipple_replace_all_aux &&
                                          (((params->stipple >> (row_bits | ((~col) & 7u))) & 1u) == 0u);
                    const uint32_t test_z = has_src_z ? src_z_val : (uint32_t)nd;
                    const bool z_pass = !stip_out && voodoo2_cmp_u32(orig_z_cmp_op, test_z, saved_row[c]);
                    aux_row[col] = z_pass ? 0x0002u : 0x0000u;
                }
            }
        } else if (use_z_stipple) {
            for (uint32_t r = 0u; r < rb_bh; ++r) {
                const uint32_t row = (uint32_t)rb_y0 + r;
                const uint32_t row_bits = (row & 3u) << 3;
                uint16_t *aux_row = (uint16_t *)(device->fb_mem + params->aux_offset + row * (uint32_t)device->row_width);
                for (uint32_t c = 0u; c < rb_bw; ++c) {
                    const uint32_t col = (uint32_t)rb_x0 + c;
                    const uint32_t bit = row_bits | ((~col) & 7u);
                    const bool pass = ((params->stipple >> bit) & 1u) != 0u;
                    if (z_stipple_replace_all_aux)
                        aux_row[col] = pass ? 0x0000u : 0xFFFFu;
                    else if (!pass)
                        aux_row[col] = z_stipple_sentinel;
                }
            }
        }
    }

    if (use_tex_stipple_mask) {
        uint16_t *stex = (uint16_t *)(device->fb_mem + VOODOO2_TEX_STAGE_OFFSET);
        for (uint32_t y = 0u; y < stip_h; ++y) {
            const uint32_t row_bits = ((stip_y0 + y) & 3u) << 3;
            for (uint32_t x = 0u; x < stip_w; ++x) {
                const uint32_t bit = row_bits | (((stip_x0 + x) & 7u) ^ 7u);
                stex[y * stip_w + x] = ((params->stipple >> bit) & 1u) ? 0xFFFFu : 0x0000u;
            }
        }
    }
    for (uint32_t sub = 0u; sub < n_sub; ++sub) {
        if (!state->virgl_submit(device->fb_mem, &sc->tris1[sub], sc->out_use_tex1[sub] ? &sc->texs1[sub] : NULL))
            goto rollback_fail;
    }
    if (use_exact_z_mask && has_rb_box) {
        /* P218/P219: Finalize exact post-Pass-1 depth: aux==0x0001 iff accepted by Pass 1.
         * Leave aux untouched as 0x0001 vs {0x0000,0x0002} so Pass 2/3/4 (EQUAL 1) match Pass 1 exactly. */
        for (uint32_t r = 0u; r < rb_bh; ++r) {
            const uint32_t row = (uint32_t)rb_y0 + r;
            const uint16_t *aux_row = (const uint16_t *)(device->fb_mem + params->aux_offset + row * (uint32_t)device->row_width);
            const uint16_t *saved_row = state->rollback_depth + r * rb_bw;
            uint16_t *post_row = state->rollback_post_depth + r * rb_bw;
            for (uint32_t c = 0u; c < rb_bw; ++c) {
                const uint32_t col = (uint32_t)rb_x0 + c;
                const bool accepted = (aux_row[col] == 0x0001u);
                if (!orig_depth_wr_all || !accepted)
                    post_row[c] = saved_row[c];
            }
        }
    } else if (use_p1_zmask && has_rb_box) {
        /* P215: Snapshot exact post-Pass-1 depth and replace aux_offset with a 0x0000/0xFFFF
         * Pass-1 acceptance mask so Pass 2/3/4 DEPTH_EQUAL modifies ONLY pixels accepted by Pass 1. */
        for (uint32_t r = 0u; r < rb_bh; ++r) {
            const uint32_t row = (uint32_t)rb_y0 + r;
            const uint32_t row_bits = (row & 3u) << 3;
            uint16_t *aux_row = (uint16_t *)(device->fb_mem + params->aux_offset + row * (uint32_t)device->row_width);
            const uint16_t *saved_row = state->rollback_depth + r * rb_bw;
            uint16_t *post_row = state->rollback_post_depth + r * rb_bw;
            for (uint32_t c = 0u; c < rb_bw; ++c) {
                const uint32_t col = (uint32_t)rb_x0 + c;
                const bool stip_out = use_z_stipple && !z_stipple_replace_all_aux &&
                                      (((params->stipple >> (row_bits | ((~col) & 7u))) & 1u) == 0u);
                const uint16_t z_before = saved_row[c];
                const uint16_t z_after = aux_row[col];
                const bool accepted = !stip_out && (z_after != z_before);
                post_row[c] = stip_out ? z_before : z_after;
                aux_row[col] = accepted ? 0x0000u : 0xFFFFu;
            }
        }
    }
    if (has_tmu1_pass2 && sc->out_use_tex2[0]) {
        uint32_t t2_w = 0u, t2_h = 0u, t2_fmt = 0u;
        if (!voodoo2_stage_tmu_texture(state, device, params, pass2_tmu, pass2_lod, false, &t2_w, &t2_h, &t2_fmt))
            goto rollback_fail;
        if (invert_pass2_alpha)
            voodoo2_invert_stage_alpha((uint16_t *)(device->fb_mem + VOODOO2_TEX_STAGE_OFFSET), t2_w * t2_h, t2_fmt);
        for (uint32_t sub = 0u; sub < n_sub; ++sub) {
            sc->texs2[sub].flags |= t2_fmt;
            if (!state->virgl_submit(device->fb_mem, &sc->tris2[sub], &sc->texs2[sub]))
                goto rollback_fail;
        }
    } else if (any_trilin_pass) {
        const int trilin_tmu2 = (tmu1_mode == 8) ? pass2_tmu : 0;
        const uint32_t trilin_lod2 = (tmu1_mode == 8) ? pass2_lod : (lod0 + 1u);
        uint32_t t2_w = 0u, t2_h = 0u, t2_fmt = 0u;
        if (!voodoo2_stage_tmu_texture(state, device, params, trilin_tmu2, trilin_lod2, false, &t2_w, &t2_h, &t2_fmt))
            goto rollback_fail;
        voodoo2_bake_stage_alpha4((uint16_t *)(device->fb_mem + VOODOO2_TEX_STAGE_OFFSET),
                                  t2_w * t2_h, t2_fmt, trilin_a4);
        for (uint32_t sub = 0u; sub < n_sub; ++sub) {
            if (!state->virgl_submit(device->fb_mem, &sc->tris2[sub], &sc->texs2[sub]))
                goto rollback_fail;
        }
    }
    if (any_fog_mul_pass || any_fog_add_pass) {
        if (use_chromakey) {
            uint16_t *ck = (uint16_t *)(device->fb_mem + VOODOO2_TEX_STAGE_OFFSET);
            const uint32_t ntex = tex_w * tex_h;
            for (uint32_t k = 0u; k < ntex; ++k)
                ck[k] = (ck[k] & 0x8000u) ? 0xFFFFu : 0x0000u;
        } else if (!use_tex_stipple_mask) {
            uint16_t *w2 = (uint16_t *)(device->fb_mem + VOODOO2_TEX_STAGE_OFFSET);
            w2[0] = 0xFFFFu; w2[1] = 0xFFFFu; w2[2] = 0xFFFFu; w2[3] = 0xFFFFu;
        }
    }
    if (any_fog_mul_pass) {
        for (uint32_t sub = 0u; sub < n_sub; ++sub) {
            if (sc->out_use_tex_fmul[sub] &&
                !state->virgl_submit(device->fb_mem, &sc->tris_fmul[sub], &sc->texs_fmul[sub]))
                goto rollback_fail;
        }
    }
    if (any_fog_add_pass) {
        for (uint32_t sub = 0u; sub < n_sub; ++sub) {
            if (sc->out_use_tex3[sub] &&
                !state->virgl_submit(device->fb_mem, &sc->tris3[sub], &sc->texs3[sub]))
                goto rollback_fail;
        }
    }
    if ((use_exact_z_mask || use_p1_zmask) && has_rb_box) {
        voodoo2_copy_box_to_fb(device->fb_mem, params->aux_offset, (uint32_t)device->row_width,
                               (uint32_t)rb_x0, (uint32_t)rb_y0, rb_bw, rb_bh, state->rollback_post_depth);
    } else if (use_z_stipple && has_rb_box) {
        if (z_stipple_replace_all_aux) {
            voodoo2_copy_box_to_fb(device->fb_mem, params->aux_offset, (uint32_t)device->row_width,
                                   (uint32_t)rb_x0, (uint32_t)rb_y0, rb_bw, rb_bh, state->rollback_depth);
        } else {
            /* Restore only stippled-out aux pixels so stippled-in pixels keep their GPU-written Z16. */
            for (uint32_t r = 0u; r < rb_bh; ++r) {
                const uint32_t row = (uint32_t)rb_y0 + r;
                const uint32_t row_bits = (row & 3u) << 3;
                uint16_t *aux_row = (uint16_t *)(device->fb_mem + params->aux_offset + row * (uint32_t)device->row_width);
                const uint16_t *saved_row = state->rollback_depth + r * rb_bw;
                for (uint32_t c = 0u; c < rb_bw; ++c) {
                    const uint32_t col = (uint32_t)rb_x0 + c;
                    const uint32_t bit = row_bits | ((~col) & 7u);
                    if (((params->stipple >> bit) & 1u) == 0u)
                        aux_row[col] = saved_row[c];
                }
            }
        }
    }
    voodoo2_virgl_commit_counts(state, device, params, &counts);
    return true;

rollback_fail:
    if (has_rb_box) {
        voodoo2_copy_box_to_fb(device->fb_mem, params->draw_offset, (uint32_t)device->row_width,
                               (uint32_t)rb_x0, (uint32_t)rb_y0, rb_bw, rb_bh, state->rollback_color);
        if (save_depth) {
            voodoo2_copy_box_to_fb(device->fb_mem, params->aux_offset, (uint32_t)device->row_width,
                                   (uint32_t)rb_x0, (uint32_t)rb_y0, rb_bw, rb_bh, state->rollback_depth);
        }
    }
    return false;
}

uint32_t voodoo2_cpu_triangles(const Voodoo2State *state)
{
    return state ? __atomic_load_n(&state->cpu_triangles, __ATOMIC_RELAXED) : 0;
}

void voodoo_port_triangle(voodoo_t *device, voodoo_params_t *params)
{
    Voodoo2State *state = device->priv;
    const bool rotates = !(params->fbzMode & FBZ_STIPPLE_PATT);
    const uint32_t before = device->fbiPixelsIn;
#ifndef FENIX86_BUILD
    const uint32_t cpu_before = (uint32_t)device->pixel_count[0] + (uint32_t)device->pixel_count[1];
#endif
    uint32_t pixels;
    if (state->gpu && state->gpu_wait_swap && device->frame_count != state->gpu_from_frame)
        state->gpu_wait_swap = false;
    if (state->gpu && !state->gpu_wait_swap &&
        voodoo2_gpu_triangle(state->gpu, device, params)) {
        pixels = device->fbiPixelsIn - before;
        goto done;
    }
    if (!state->gpu && state->virgl_submit &&
        voodoo2_try_virgl_triangle(state, device, params)) {
        pixels = device->fbiPixelsIn - before;
        goto done;
    }
    /* One renderer thread owns this count, including split scanline jobs. */
    __atomic_store_n(&state->cpu_triangles, voodoo2_cpu_triangles(state) + 1u, __ATOMIC_RELAXED);
    /* drawn here (after the GPU has finished): the GPU must see these pixels */
    if (state->gpu) {
        voodoo_port_render_idle(device);
        cpu_draws(state);
    }
    if (!device->odd_even_mask) {
        voodoo_triangle(device, params, 0);
    } else if (rotates && (params->fbzMode & FBZ_STIPPLE)) {
        /* Masked rotation consumes pixels in raster order. Complete the
         * helper's texture references even though no odd-line job is sent. */
        const unsigned parity = device->odd_even_mask;
        device->odd_even_mask = 0;
        voodoo_triangle(device, params, 0);
        device->odd_even_mask = parity;
        for (unsigned tmu = 0; tmu < 2; ++tmu)
            device->texture_cache[tmu][params->tex_entry[tmu]].refcount_r[1]++;
    } else {
#ifdef FENIX86_BUILD
        VoodooRasterCounters even, odd;
#else
        /* voodoo_triangle counts every half, from both cores */
        int counted = device->tri_count;
#endif
        bool offered = state->helper_online;
        if (offered) {
            state->helper_params = params;
#ifdef FENIX86_BUILD
            state->helper_counters = &odd;
#endif
            __atomic_store_n(&state->helper_job, 1, __ATOMIC_RELEASE);
        }
#ifdef FENIX86_BUILD
        voodoo_triangle_counted(device, params, 0, &even);
#else
        voodoo_triangle(device, params, 0);
#endif
        int expected = 1;
        if (!offered || __atomic_compare_exchange_n(&state->helper_job, &expected, 0, false,
                                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
#ifdef FENIX86_BUILD
            voodoo_triangle_counted(device, params, 1, &odd);
#else
            voodoo_triangle(device, params, 1);
#endif
            state->split_local++;
        } else {
            while (__atomic_load_n(&state->helper_job, __ATOMIC_ACQUIRE) != 3)
                __asm__ volatile("pause");
            __atomic_store_n(&state->helper_job, 0, __ATOMIC_RELEASE);
            state->split_helped++;
        }
#ifdef FENIX86_BUILD
        voodoo_triangle_commit(device, &even, &odd);
#else
        device->tri_count = counted + 1;
#endif
    }
#ifdef FENIX86_BUILD
    pixels = device->fbiPixelsIn - before;
#else
    pixels = (uint32_t)device->pixel_count[0] + (uint32_t)device->pixel_count[1] - cpu_before;
#endif

done:
    /* PixelsIn includes rejected pixels. Commit once after both halves or
     * an accepted GPU draw so the next command sees the same phase. */
    if (rotates)
        params->stipple = voodoo_stipple_rotate(params->stipple, pixels);
    voodoo_port_render_written(device, true);
}

bool voodoo2_helper_poll(Voodoo2State *state)
{
    if (!state || __atomic_load_n(&state->helper_job, __ATOMIC_ACQUIRE) != 1) return false;
    int expected = 1;
    if (!__atomic_compare_exchange_n(&state->helper_job, &expected, 2, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return false;
#ifdef FENIX86_BUILD
    voodoo_triangle_counted(&state->device, state->helper_params, 1, state->helper_counters);
#else
    voodoo_triangle(&state->device, state->helper_params, 1);
#endif
    __atomic_store_n(&state->helper_job, 3, __ATOMIC_RELEASE);
    return true;
}

void voodoo_port_render_written(voodoo_t *device, bool triangle)
{
    (void)triangle;
    if (device->params.draw_offset == device->front_offset)
        ((Voodoo2State *)device->priv)->display_dirty = true;
}

/* ---- locking ---- */

static void lock(Voodoo2State *state)
{
    while (__atomic_exchange_n(&state->lock, 1, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
}

static void unlock(Voodoo2State *state)
{
    __atomic_store_n(&state->lock, 0, __ATOMIC_RELEASE);
}

/* Guest core: wait until the worker has run every queued write, then hold the
 * device.  The guest core is the only producer, so the queue stays empty. */
static void quiesce(Voodoo2State *state)
{
    if (state->async)
        while (__atomic_load_n(&state->ring_tail, __ATOMIC_ACQUIRE) != state->ring_head)
            __asm__ volatile("pause");
    state->want_lock = true;
    lock(state);
    state->want_lock = false;
}

/* ---- command FIFO ---- */

static bool register_write(Voodoo2State *state, uint32_t address, uint32_t value, bool from_fifo);

static unsigned packet_length(uint32_t header)
{
    switch (header & 7) {
    case 0: {
        unsigned operation = (header >> 3) & 7;
        return operation <= 3 ? 1 : 0;
    }
    case 1: return 1 + (header >> 16);
    case 2: return 1 + __builtin_popcount(header >> 3);
    case 3: {
        unsigned mask = (header >> 10) & 255;
        unsigned width = 2;
        if (header & (1u << 28))
            width += !!(mask & (SETUPMODE_RGB | SETUPMODE_ALPHA));
        else
            width += (mask & SETUPMODE_RGB ? 3 : 0) + !!(mask & SETUPMODE_ALPHA);
        width += __builtin_popcount(mask & (SETUPMODE_Z | SETUPMODE_Wb | SETUPMODE_W0 | SETUPMODE_W1));
        width += (mask & SETUPMODE_S0_T0 ? 2 : 0) + (mask & SETUPMODE_S1_T1 ? 2 : 0);
        return 1 + width * ((header >> 6) & 15) + (header >> 29);
    }
    case 4: return 1 + __builtin_popcount((header >> 15) & 0x3fff) + (header >> 29);
    case 5: {
        unsigned space = header >> 30;
        if (space < 2) return 0;
        return 2 + (((header >> 3) & 0x7ffff) ? ((header >> 3) & 0x7ffff) : 1);
    }
    default: return 0;
    }
}

uint32_t voodoo_port_fifo_word(voodoo_t *device)
{
    Voodoo2State *state = device->priv;
    if (state->packet_index >= state->packet_count)
        fatal("command FIFO payload underflow\n");
    device->cmdfifo_rp += 4;
    if (!device->cmdfifo_in_sub) device->cmdfifo_depth_rd++;
    return state->packet_words[state->packet_index++];
}

float voodoo_port_fifo_float(voodoo_t *device)
{
    uint32_t bits = voodoo_port_fifo_word(device);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

void voodoo_port_fifo_reg(voodoo_t *device, uint32_t address, uint32_t value)
{
    register_write(device->priv, address, value, true);
}

void voodoo_port_fifo_2d(voodoo_t *device, uint32_t address, uint32_t value)
{
    (void)address; (void)value;
    ((Voodoo2State *)device->priv)->packet_fault = true;
}

void voodoo_port_fifo_raw(voodoo_t *device, uint32_t address, uint32_t value)
{
    (void)address; (void)value;
    ((Voodoo2State *)device->priv)->packet_fault = true;
}

void banshee_cmd_write(void *opaque, uint32_t address, uint32_t value)
{
    (void)address; (void)value;
    ((Voodoo2State *)opaque)->packet_fault = true;
}

/* Runs one complete packet that sits in frame buffer memory at words. */
static bool submit_packet(Voodoo2State *state, const uint32_t *words, unsigned count)
{
    voodoo_t *device = &state->device;
    if ((words[0] & 7) == 0) {
        unsigned operation = (words[0] >> 3) & 7;
        if ((operation == 1 && device->cmdfifo_in_sub) ||
            (operation == 2 && !device->cmdfifo_in_sub)) return false;
    }
    state->packet_fault = false;
    state->packet_words = words;
    state->packet_count = count;
    state->packet_index = 1;
    device->cmdfifo_rp += 4;
    if (!device->cmdfifo_in_sub) device->cmdfifo_depth_rd++;
    voodoo_port_packet(device, words[0]);
    bool complete = state->packet_index == count && !state->packet_fault;
    state->packet_words = NULL;
    state->packet_count = state->packet_index = 0;
    if (complete) state->stats.cmdfifo_packets++;
    return complete;
}

static void drain_cmdfifo(Voodoo2State *state)
{
    voodoo_t *device = &state->device;
    if (state->fifo_running || state->fifo_fault || !device->cmdfifo_enabled) return;
    state->fifo_running = true;
    for (unsigned budget = 0; budget < 65536 &&
         (device->cmdfifo_depth_rd != device->cmdfifo_depth_wr || device->cmdfifo_in_sub); budget++) {
        uint32_t address = (uint32_t)device->cmdfifo_rp;
        unsigned available = device->cmdfifo_depth_wr - device->cmdfifo_depth_rd;
        if ((address & 3) || address > VOODOO2_FB_SIZE - 4) {
            state->fifo_fault = true;
            break;
        }
        uint32_t header;
        memcpy(&header, state->fb + address, 4);
        unsigned length = packet_length(header);
        if (!length || length > (VOODOO2_FB_SIZE - address) / 4) {
            state->fifo_fault = true;
            break;
        }
        if (!device->cmdfifo_in_sub && length > available) break;
        if (!submit_packet(state, (const uint32_t *)(state->fb + address), length)) {
            state->fifo_fault = true;
            break;
        }
    }
    if (state->fifo_fault) {
        state->stats.cmdfifo_faults++;
        printf("Voodoo2 command FIFO stopped at %08x: invalid or unsupported packet\n",
               (unsigned)device->cmdfifo_rp);
    }
    state->fifo_running = false;
}

/* 86Box voodoo_cmdfifo_write: sequential writes publish words, gaps count
 * as holes until filled. */
static void cmdfifo_write(Voodoo2State *state, uint32_t offset, uint32_t value)
{
    voodoo_t *device = &state->device;
    uint32_t address = (device->cmdfifo_base + (offset & 0x3fffc)) & device->fb_mask;
    if (address > VOODOO2_FB_SIZE - 4) return;
    memcpy(state->fb + address, &value, 4);
    if (address == device->cmdfifo_base && !device->cmdfifo_holecount) {
        device->cmdfifo_amin = address;
        device->cmdfifo_amax = address;
        device->cmdfifo_depth_wr++;
    } else if (device->cmdfifo_holecount) {
        device->cmdfifo_holecount--;
        if (!device->cmdfifo_holecount) {
            device->cmdfifo_depth_wr += (device->cmdfifo_amax - device->cmdfifo_amin) >> 2;
            device->cmdfifo_amin = device->cmdfifo_amax;
        }
    } else if (address == device->cmdfifo_amax + 4) {
        device->cmdfifo_amin = address;
        device->cmdfifo_amax = address;
        device->cmdfifo_depth_wr++;
    } else {
        if (address < device->cmdfifo_amin)
            device->cmdfifo_amin = device->cmdfifo_base - 4;
        device->cmdfifo_amax = address;
        device->cmdfifo_holecount = ((device->cmdfifo_amax - device->cmdfifo_amin) >> 2) - 1;
    }
    drain_cmdfifo(state);
}

/* ---- video ---- */

static void calc_clut(voodoo_t *device)
{
    for (unsigned c = 0; c < 256; c++) {
        device->clutData256[c].r = (device->clutData[c >> 3].r * (8 - (c & 7)) + device->clutData[(c >> 3) + 1].r * (c & 7)) >> 3;
        device->clutData256[c].g = (device->clutData[c >> 3].g * (8 - (c & 7)) + device->clutData[(c >> 3) + 1].g * (c & 7)) >> 3;
        device->clutData256[c].b = (device->clutData[c >> 3].b * (8 - (c & 7)) + device->clutData[(c >> 3) + 1].b * (c & 7)) >> 3;
    }
    for (unsigned c = 0; c < 65536; c++) {
        unsigned r = (c >> 8) & 0xf8, g = (c >> 3) & 0xfc, b = (c << 3) & 0xf8;
        device->video_16to32[c] = (device->clutData256[r].r << 16) |
            (device->clutData256[g].g << 8) | device->clutData256[b].b;
    }
    device->clutData_dirty = 0;
}

static bool in_retrace(void)
{
    return time_us_64() % FRAME_US >= FRAME_US - RETRACE_US;
}

static unsigned current_line(const voodoo_t *device)
{
    unsigned total = device->v_total > 0 ? (unsigned)device->v_total : 525;
    return (unsigned)(time_us_64() % FRAME_US * total / FRAME_US);
}

/* ---- registers ---- */

static uint32_t init_enable(Voodoo2State *state)
{
    uint32_t value = 0;
    for (unsigned byte = 0; byte < 4; byte++)
        value |= (uint32_t)pci_device_get_config8(state->pci, 0x40 + byte) << (byte * 8);
    return value;
}

static uint32_t status(Voodoo2State *state)
{
    voodoo_t *device = &state->device;
    voodoo_wait_for_swap_complete(device);
    drain_cmdfifo(state);
    bool busy = device->cmdfifo_enabled &&
        (device->cmdfifo_depth_rd != device->cmdfifo_depth_wr || device->cmdfifo_in_sub);
    uint32_t value = (0xffffu << 12) | 0x3f;
    value |= (uint32_t)MIN(device->swap_count, 7) << 28;
    if (!in_retrace()) value |= 0x40;
    if (busy) value |= 0x380;
    return value;
}

static uint32_t register_read(Voodoo2State *state, uint32_t address)
{
    voodoo_t *device = &state->device;
    device->initEnable = init_enable(state);
    unsigned reg = address & 0x3fc;
    if (reg>=SST_fbiPixelsIn && reg<=SST_fbiPixelsOut) voodoo_port_render_idle(device);
    switch (reg) {
    case SST_status: return status(state);
    case SST_intrCtrl: return device->intrCtrl & VOODOO_INTRCTRL_READ_MASK;
    case SST_fbzColorPath: return device->params.fbzColorPath;
    case SST_fogMode: return device->params.fogMode;
    case SST_alphaMode: return device->params.alphaMode;
    case SST_fbzMode: return device->params.fbzMode;
    case SST_lfbMode: return device->lfbMode;
    case SST_clipLeftRight: return device->params.clipRight | (device->params.clipLeft << 16);
    case SST_clipLowYHighY: return device->params.clipHighY | (device->params.clipLowY << 16);
    case SST_stipple: return device->params.stipple;
    case SST_color0: return device->params.color0;
    case SST_color1: return device->params.color1;
    case SST_fbiPixelsIn: return device->fbiPixelsIn & 0xffffff;
    case SST_fbiChromaFail: return device->fbiChromaFail & 0xffffff;
    case SST_fbiZFuncFail: return device->fbiZFuncFail & 0xffffff;
    case SST_fbiAFuncFail: return device->fbiAFuncFail & 0xffffff;
    case SST_fbiPixelsOut: return device->fbiPixelsOut & 0xffffff;
    case SST_fbiInit0: return device->fbiInit0;
    case SST_fbiInit1: return device->fbiInit1;
    case SST_fbiInit2: return (device->initEnable & 4) ? device->dac_readdata : device->fbiInit2;
    case SST_fbiInit3: return device->fbiInit3;
    case SST_fbiInit4: return device->fbiInit4;
    case SST_fbiInit5: return (device->fbiInit5 & ~0x1ffu) | ((device->board_id & 0xf) << 5);
    case SST_fbiInit6: return device->fbiInit6;
    case SST_fbiInit7: return (device->fbiInit7 & ~0xffu) | ((device->board_id >> 4) & 1);
    case SST_vRetrace: return current_line(device) & 0x1fff;
    case SST_hvRetrace: {
        unsigned total = device->h_total > 0 ? (unsigned)device->h_total : 800;
        uint64_t within = time_us_64() % FRAME_US;
        unsigned lines = device->v_total > 0 ? (unsigned)device->v_total : 525;
        unsigned position = (unsigned)((within * lines % FRAME_US) * total / FRAME_US);
        return (current_line(device) & 0x1fff) | (position << 16);
    }
    case SST_cmdFifoBaseAddr: return (device->cmdfifo_base >> 12) | ((device->cmdfifo_end >> 12) << 16);
    case SST_cmdFifoRdPtr: return device->cmdfifo_rp;
    case SST_cmdFifoAMin: return device->cmdfifo_amin;
    case SST_cmdFifoAMax: return device->cmdfifo_amax;
    case SST_cmdFifoDepth: return device->cmdfifo_depth_wr - device->cmdfifo_depth_rd;
    case SST_cmdFifoHoles: return (uint32_t)device->cmdfifo_holecount;
    default:
        state->stats.unsupported_reads++;
        return UINT32_MAX;
    }
}

/* Registers that report the board's progress.  In asynchronous mode they are
 * read while the worker runs, as a real Voodoo2 answers them while it draws.
 * Queued swaps show as pending swaps, which bounds how far the guest runs
 * ahead.  Work still in the host queue does not show as busy (unless
 * queue_busy): every guest access is ordered behind it and every read that
 * could see its result waits for it, so a guest idling the board before LFB
 * access - Glide's grLfbLock - only loses time by waiting. */
static bool live_register(uint32_t offset)
{
    if (offset & 0xc00000) return false;
    switch (offset & 0x3fc) {
    case SST_status: case SST_vRetrace: case SST_hvRetrace:
    case SST_cmdFifoBaseAddr: case SST_cmdFifoRdPtr: case SST_cmdFifoAMin:
    case SST_cmdFifoAMax: case SST_cmdFifoDepth: case SST_cmdFifoHoles:
        return true;
    default:
        return false;
    }
}

static uint32_t live_read(Voodoo2State *state, uint32_t offset)
{
    const voodoo_t *device = &state->device;
    switch (offset & 0x3fc) {
    case SST_status: {
        state->live_counts[in_retrace() ? 1 : 0]++;
        bool queued = __atomic_load_n(&state->ring_tail, __ATOMIC_ACQUIRE) != state->ring_head;
        bool fifo = device->cmdfifo_enabled &&
            (device->cmdfifo_depth_rd != device->cmdfifo_depth_wr || device->cmdfifo_in_sub);
        unsigned pending = (unsigned)device->swap_count + __atomic_load_n(&state->queued_swaps, __ATOMIC_ACQUIRE);
        if (pending) state->status_pending_reads++;
        uint32_t value = (0xffffu << 12) | 0x3f;
        value |= (uint32_t)MIN(pending, 7u) << 28;
        if (!in_retrace()) value |= 0x40;
        if (fifo || (queued && state->queue_busy)) value |= 0x380;
        return value;
    }
    case SST_vRetrace: state->live_counts[2]++; return current_line(device) & 0x1fff;
    case SST_hvRetrace: {
        state->live_counts[3]++;
        unsigned total = device->h_total > 0 ? (unsigned)device->h_total : 800;
        uint64_t within = time_us_64() % FRAME_US;
        unsigned lines = device->v_total > 0 ? (unsigned)device->v_total : 525;
        unsigned position = (unsigned)((within * lines % FRAME_US) * total / FRAME_US);
        return (current_line(device) & 0x1fff) | (position << 16);
    }
    default: break;
    }
    state->live_counts[4]++;
    switch (offset & 0x3fc) {
    case SST_cmdFifoBaseAddr: return (device->cmdfifo_base >> 12) | ((device->cmdfifo_end >> 12) << 16);
    case SST_cmdFifoRdPtr: return device->cmdfifo_rp;
    case SST_cmdFifoAMin: return device->cmdfifo_amin;
    case SST_cmdFifoAMax: return device->cmdfifo_amax;
    case SST_cmdFifoDepth: return device->cmdfifo_depth_wr - device->cmdfifo_depth_rd;
    default: return (uint32_t)device->cmdfifo_holecount;
    }
}

static void dac_write(voodoo_t *device, uint32_t value)
{
    device->dac_reg = (value >> 8) & 7;
    device->dac_readdata = 0xff;
    if (value & 0x800) {
        if (device->dac_reg == 5) {
            switch (device->dac_data[7]) {
            case 0x01: device->dac_readdata = 0x55; break;
            case 0x07: device->dac_readdata = 0x71; break;
            case 0x0b: device->dac_readdata = 0x79; break;
            default: break;
            }
        } else {
            device->dac_readdata = device->dac_data[device->dac_readdata & 7];
        }
    } else if (device->dac_reg == 5) {
        uint16_t *pll = &device->dac_pll_regs[device->dac_data[4] & 0xf];
        if (!device->dac_reg_ff) *pll = (*pll & 0xff00) | (value & 0xff);
        else *pll = (*pll & 0xff) | ((value & 0xff) << 8);
        device->dac_reg_ff = !device->dac_reg_ff;
        if (!device->dac_reg_ff) device->dac_data[4]++;
    } else {
        device->dac_data[device->dac_reg] = value & 0xff;
        device->dac_reg_ff = 0;
    }
}

/* from_fifo: register writes carried by command FIFO packets (always applied
 * to the 3D register file, as 86Box voodoo_cmdfifo_reg_writel does). */
static bool register_write(Voodoo2State *state, uint32_t address, uint32_t value, bool from_fifo)
{
    voodoo_t *device = &state->device;
    device->initEnable = state->command_init_valid ? state->command_init : init_enable(state);
    bool init = (device->initEnable & 1) != 0;
    bool fifo_mode = (device->fbiInit7 & FBIINIT7_CMDFIFO_ENABLE) != 0;
    switch (address & 0x3fc) {
    case SST_fastfillCMD:
        if (device->params.draw_offset == device->front_offset) state->display_dirty = true;
        cpu_draws(state);
        break;
    case SST_bltCommand: case SST_bltData:
        if (state->gpu) voodoo2_gpu_cpu_wrote(state->gpu, 0, device->fb_mask + 1);
        break;
    case SST_swapbufferCMD:
    case SST_videoDimensions: case SST_hSync: case SST_vSync: case SST_backPorch:
    case SST_clutData: case SST_fbiInit0: case SST_fbiInit1: case SST_fbiInit2:
    case SST_fbiInit3: case SST_fbiInit4: case SST_fbiInit5: case SST_fbiInit6:
    case SST_fbiInit7:
        state->display_dirty = true;
        break;
    default:
        break;
    }
    switch (address & 0x3fc) {
    case SST_intrCtrl:
        if (value & VOODOO_INTRCTRL_INTERRUPT_ACTIVE)
            device->intrCtrl &= ~VOODOO_INTRCTRL_PENDING_MASK;
        device->intrCtrl = (device->intrCtrl & ~VOODOO_INTRCTRL_ENABLE_MASK) |
            (value & VOODOO_INTRCTRL_ENABLE_MASK);
        return true;
    case SST_userIntrCMD:
        return true;
    case SST_swapbufferCMD:
        if (fifo_mode && !from_fifo) return true;
        device->swap_count++;
        voodoo_reg_writel(address, value, device);
        state->stats.swaps++;
        return true;
    case SST_fbiInit4: if (init) device->fbiInit4 = value; return true;
    case SST_backPorch: device->backPorch = value; return true;
    case SST_videoDimensions:
        device->videoDimensions = value;
        device->h_disp = (value & 0xfff) + 1;
        device->v_disp = (value >> 16) & 0xfff;
        if (device->v_disp == 386 || device->v_disp == 402 ||
            device->v_disp == 482 || device->v_disp == 602)
            device->v_disp -= 2;
        if (device->h_disp > 1984) device->h_disp = 1984;
        if (device->v_disp > 2016) device->v_disp = 2016;
        return true;
    case SST_fbiInit0:
        if (!init) return true;
        device->fbiInit0 = value;
        if (value & FBIINIT0_GRAPHICS_RESET) {
            device->disp_buffer = 0;
            device->draw_buffer = 1;
            voodoo_recalc(device);
            device->front_offset = device->params.front_offset;
        }
        return true;
    case SST_fbiInit1:
        if (!init) return true;
        if ((device->fbiInit1 & FBIINIT1_VIDEO_RESET) && !(value & FBIINIT1_VIDEO_RESET)) {
            device->line = 0;
            device->swap_count = 0;
            device->retrace_count = 0;
        }
        device->fbiInit1 = (value & ~5u) | (device->fbiInit1 & 5u);
        voodoo_recalc(device);
        return true;
    case SST_fbiInit2:
        if (!init) return true;
        device->fbiInit2 = value;
        voodoo_recalc(device);
        return true;
    case SST_fbiInit3: if (init) device->fbiInit3 = value; return true;
    case SST_hSync:
        device->hSync = value;
        device->h_total = (value & 0xffff) + (value >> 16);
        return true;
    case SST_vSync:
        device->vSync = value;
        device->v_total = (value & 0xffff) + (value >> 16);
        return true;
    case SST_clutData: {
        unsigned index = (value >> 24) & 0x3f;
        if (index > 32) return true;
        rgbvoodoo_t *entry = &device->clutData[index];
        entry->b = value & 0xff;
        entry->g = (value >> 8) & 0xff;
        entry->r = (value >> 16) & 0xff;
        if (value & 0x20000000) entry->r = entry->g = entry->b = 255;
        device->clutData_dirty = 1;
        return true;
    }
    case SST_dacData: dac_write(device, value); return true;
    case SST_scrFilter: return true;
    case SST_fbiInit5:
        if (init) device->fbiInit5 = (value & ~0x41e6u) | (device->fbiInit5 & 0x41e6u);
        return true;
    case SST_fbiInit6:
        if (init) { device->fbiInit6 = value; voodoo_recalc(device); }
        return true;
    case SST_fbiInit7:
        if (init) {
            device->fbiInit7 = value;
            device->cmdfifo_enabled = value & 0x100;
            if (!device->cmdfifo_enabled) state->fifo_fault = false;
        }
        return true;
    case SST_cmdFifoBaseAddr:
        device->cmdfifo_base = (value & 0x3ff) << 12;
        device->cmdfifo_end = ((value >> 16) & 0x3ff) << 12;
        return true;
    case SST_cmdFifoRdPtr: device->cmdfifo_rp = value & ~3u; return true;
    case SST_cmdFifoAMin: device->cmdfifo_amin = value; return true;
    case SST_cmdFifoAMax: device->cmdfifo_amax = value; return true;
    case SST_cmdFifoDepth:
        device->cmdfifo_depth_rd = 0;
        device->cmdfifo_depth_wr = value & 0xffff;
        drain_cmdfifo(state);
        return true;
    case SST_cmdFifoHoles: device->cmdfifo_holecount = value & 0xffff; return true;
    default:
        if (fifo_mode && !from_fifo) {
            state->stats.unsupported_writes++;
            return true;
        }
        voodoo_reg_writel(address, value, device);
        return true;
    }
}

/* ---- device ---- */

static void initialize_device(Voodoo2State *state)
{
    voodoo_t *device = &state->device;
    device->type = VOODOO_2;
    device->priv = state;
    device->fb_mem = state->fb;
    device->fb_mask = VOODOO2_FB_SIZE - 1;
    device->fb_size = VOODOO2_FB_SIZE >> 20;
    device->changedvram = state->changed;
    device->texture_size = state->tex_bytes >> 20;
    device->texture_mask = state->tex_bytes - 1;
    device->dual_tmus = 1;
    device->render_threads = state->split ? 2 : 1;
    device->odd_even_mask = state->split ? 1 : 0;
    device->bilinear_enabled = 1;
    device->codegen_data = state->codegen;
    device->use_recompiler = state->jit;
    device->swap_mutex = &state->swap_mutex;
    device->wake_main_thread = &state->wake_main;
    state->wake_main.signaled = true;
    device->fbiInit0 = 0x00001c10;
    device->fbiInit1 = 0x00201102;
    device->fbiInit2 = 0x80000040;
    device->fbiInit3 = 0x001e4040;
    device->fbiInit4 = 0x00000001;
    device->fbiInit5 = 0x08408000;
    device->disp_buffer = 0;
    device->draw_buffer = 1;
    for (unsigned tmu = 0; tmu < 2; tmu++) {
        device->tex_mem[tmu] = state->tex[tmu];
        device->tex_mem_w[tmu] = (uint16_t *)state->tex[tmu];
        device->trexInit0[tmu] = TREXINIT0_TEXTURE_MEMORY_SECOND_RAS_ADDRESS_18 |
                                 TREXINIT0_TEXTURE_MEMORY_SECOND_RAS_ENABLE;
        for (unsigned entry = 0; entry < TEX_CACHE_MAX; entry++)
            device->texture_cache[tmu][entry].base = UINT32_MAX;
        voodoo_recalc_tex12(device, tmu);
    }
    /* Linear gamma until Glide loads its own table. */
    for (unsigned entry = 0; entry < 33; entry++) {
        unsigned level = entry * 8 > 255 ? 255 : entry * 8;
        device->clutData[entry].r = device->clutData[entry].g = device->clutData[entry].b = level;
    }
    calc_clut(device);
    voodoo_recalc(device);
    device->front_offset = device->params.front_offset;
    static bool tables;
    if (!tables) {
        voodoo_port_tables_init();
        voodoo_lod_table_init();
        tables = true;
    }
}

static void note_command(Voodoo2State *state)
{
    uint16_t command = pci_device_get_config8(state->pci, PCI_COMMAND) |
        (uint16_t)pci_device_get_config8(state->pci, PCI_COMMAND + 1) << 8;
    if (command == state->last_command) return;
    Voodoo2CommandChange *change =
        &state->changes[state->command_changes++ % VOODOO2_COMMAND_HISTORY];
    *change = (Voodoo2CommandChange){state->last_command, command, 0, 0};
    if (caller_source) change->eip = caller_source(&change->cs);
    state->last_command = command;
}

static void set_bar(void *opaque, int bar, uint32_t address, bool enabled)
{
    Voodoo2State *state = opaque;
    if (bar != 0) return;
    state->base = address;
    state->enabled = enabled;
    note_command(state);
}

/* initEnable bits 15:12 read as 5 on a CVG (86Box voodoo_pci_read).
 * Like 86Box, the registers after initEnable (busSnoop, cfgStatus, cfgScratch,
 * siProcess) are not modelled and read as zero. Glide's silicon-process probe
 * loads a PCI-clock count into siProcess (0x54) bits 27:16 and polls until the
 * board counts it down; a stored write would keep it spinning forever. */
static void config_written(void *opaque, uint8_t address)
{
    Voodoo2State *state = opaque;
    if (address == 0x41)
        pci_device_set_config8(state->pci, 0x41, 0x50 | (pci_device_get_config8(state->pci, 0x41) & 0x0f));
    else if (address >= 0x44)
        pci_device_set_config8(state->pci, address, 0);
}

static bool allocate_textures(Voodoo2State *state)
{
    for (unsigned tmu = 0; tmu < 2; tmu++)
        for (unsigned entry = 0; entry < TEX_CACHE_MAX; entry++) {
            state->device.texture_cache[tmu][entry].data = calloc(
                256 * 256 + 256 * 256 + 128 * 128 + 64 * 64 + 32 * 32 +
                16 * 16 + 8 * 8 + 4 * 4 + 2 * 2, sizeof(uint32_t));
            if (!state->device.texture_cache[tmu][entry].data) return false;
        }
    return true;
}

void voodoo2_free(Voodoo2State *state)
{
    if (!state) return;
    for (unsigned tmu = 0; tmu < 2; tmu++) {
        for (unsigned entry = 0; entry < TEX_CACHE_MAX; entry++)
            free(state->device.texture_cache[tmu][entry].data);
        free(state->tex[tmu]);
    }
#ifndef NO_CODEGEN
    if (state->codegen) {
        state->device.codegen_data = state->codegen;
        voodoo_codegen_close(&state->device);
    }
#endif
    free(state->rollback_color);
    free(state->rollback_depth);
    free(state->rollback_post_depth);
    free(state->ring);
    if (state->buffer_notify) state->buffer_notify(state->fb, 0);
    for (unsigned i = 0; i < 16; ++i) free(state->ck_cache[i].pixels);
    free(state->fb_block);
    free(state);
}

bool voodoo2_set_jit(Voodoo2State *state, bool enabled)
{
    if (!state) return false;
    quiesce(state);
    state->jit = enabled && state->codegen;
    state->device.use_recompiler = state->jit;
    bool active = state->jit;
    unlock(state);
    return active;
}

unsigned voodoo2_memory_mb(Voodoo2State *state)
{
    return state ? 4u + 2u * (state->tex_bytes >> 20) : 0;
}

Voodoo2State *voodoo2_init(PCIBus *bus, unsigned memory_mb)
{
    if (!bus) return NULL;
    Voodoo2State *state = calloc(1, sizeof(*state));
    if (!state) return NULL;
    state->tex_bytes = memory_mb == 8 ? 2u << 20 : VOODOO2_TEX_SIZE;
    state->fb_block = calloc(1, FB_BYTES + 4096);
    state->fb = state->fb_block ? (uint8_t *)(((uintptr_t)state->fb_block + 4095) & ~(uintptr_t)4095) : NULL;
    state->tex[0] = calloc(1, VOODOO2_TEX_SIZE);
    state->tex[1] = calloc(1, VOODOO2_TEX_SIZE);
    state->ring = calloc(RING_ENTRIES, sizeof(Voodoo2Command));
    if (!state->fb || !state->tex[0] || !state->tex[1] || !state->ring || !allocate_textures(state)) {
        voodoo2_free(state);
        return NULL;
    }
    state->pci = pci_register_device(bus, "Voodoo2", -1, VOODOO2_VENDOR_ID,
                                     VOODOO2_DEVICE_ID, 2, 0x0400);
    if (!state->pci) {
        voodoo2_free(state);
        return NULL;
    }
    pci_device_set_config8(state->pci, 0x41, 0x50);
    pci_register_bar(state->pci, 0, VOODOO2_BAR_SIZE, PCI_ADDRESS_SPACE_MEM, state, set_bar);
    pci_device_set_config_hook(state->pci, config_written, state);
#ifndef NO_CODEGEN
    voodoo_codegen_init(&state->device);
    state->codegen = state->device.codegen_data;
    state->jit = state->codegen != NULL;
#endif
    initialize_device(state);
    return state;
}

bool voodoo2_reset(Voodoo2State *state)
{
    if (!state) return false;
    quiesce(state);
    voodoo_port_render_idle(&state->device);
    void *textures[2][TEX_CACHE_MAX];
    for (unsigned tmu = 0; tmu < 2; tmu++)
        for (unsigned entry = 0; entry < TEX_CACHE_MAX; entry++)
            textures[tmu][entry] = state->device.texture_cache[tmu][entry].data;
    memset(&state->device, 0, sizeof(state->device));
    for (unsigned tmu = 0; tmu < 2; tmu++) {
        for (unsigned entry = 0; entry < TEX_CACHE_MAX; entry++)
            state->device.texture_cache[tmu][entry].data = textures[tmu][entry];
        memset(state->tex[tmu], 0, VOODOO2_TEX_SIZE);
    }
    state->ck_valid = 0;
    memset(state->fb, 0, FB_BYTES);
    memset(&state->stats, 0, sizeof(state->stats));
    state->guest_reads = state->guest_writes = state->ring_full_waits = 0;
    state->queued_swaps = 0;
    state->display_dirty = false;
    state->shown_front = state->shown_width = state->shown_height = 0;
    if (state->published_valid) {
        state->published_valid = false;
        __atomic_add_fetch(&state->published_seq, 1, __ATOMIC_RELEASE);
    }
    state->fifo_fault = state->packet_fault = false;
    initialize_device(state);
#ifdef FENIX86_BUILD
    state->gpu_wait_swap = state->gpu_start_after_swap;
    state->gpu_from_frame = state->device.frame_count;
#endif
    pci_device_set_config16(state->pci, PCI_COMMAND, 0);
    for (unsigned byte = 0; byte < 4; byte++) {
        pci_device_set_config8(state->pci, 0x10 + byte, 0);
        pci_device_set_config8(state->pci, 0x40 + byte, byte == 1 ? 0x50 : 0);
    }
    set_bar(state, 0, 0, false);
    unlock(state);
    return true;
}

PCIDevice *voodoo2_pci_device(Voodoo2State *state)
{
    return state ? state->pci : NULL;
}

bool voodoo2_decode(Voodoo2State *state, uint32_t address, unsigned width, uint32_t *offset)
{
    if (!state || !offset || !state->enabled || !state->base ||
        (width != 1 && width != 2 && width != 4)) return false;
    uint32_t relative = address - state->base;
    if (relative >= VOODOO2_BAR_SIZE || width > VOODOO2_BAR_SIZE - relative) return false;
    *offset = relative;
    return true;
}

static uint32_t read_locked(Voodoo2State *state, uint32_t offset, unsigned width)
{
    voodoo_t *device = &state->device;
    uint32_t aligned = offset & ~3u;
    if (offset & 0x800000) {
        state->stats.unsupported_reads++;
        return UINT32_MAX;
    }
    if (offset & 0x400000) {
        drain_cmdfifo(state);
        voodoo_port_render_idle(device);
        if (width == 2 && !(offset & 1))
            return voodoo_fb_readw(offset, device);
        uint32_t value = voodoo_fb_readl(aligned, device);
        return value >> ((offset & 3) * 8);
    }
    return register_read(state, aligned) >> ((offset & 3) * 8);
}

/* Reading the host timer can require a serialized port access. Doing it
 * twice for every register write can cost more than the write itself.
 * Keep the access counts, and opt into per-access timing for profiling. */
#ifndef VOODOO2_TIME_ACCESS
# ifdef FENIX86_BUILD
#  define VOODOO2_TIME_ACCESS 0
# else
#  define VOODOO2_TIME_ACCESS 1
# endif
#endif

bool voodoo2_read(Voodoo2State *state, uint32_t address, unsigned width, uint32_t *value)
{
    uint32_t offset;
    if (!value || !voodoo2_decode(state, address, width, &offset)) return false;
    state->guest_reads++;
    uint32_t mask = UINT32_MAX >> ((4 - width) * 8);
    if (state->async && !state->strict_reads && live_register(offset)) {
        *value = (live_read(state, offset & ~3u) >> ((offset & 3) * 8)) & mask;
        return true;
    }
    if (state->async) {
        uint64_t waited = time_us_64();
        quiesce(state);
        state->sync_wait_us += time_us_64() - waited;
        state->sync_reads++;
        state->sync_by_register[(offset & 0x800000) ? 257 : (offset & 0x400000) ? 256 : (offset & 0x3fc) >> 2]++;
    } else {
        quiesce(state);
    }
#if VOODOO2_TIME_ACCESS
    uint64_t start = time_us_64();
#endif
    *value = read_locked(state, offset, width) & mask;
#if VOODOO2_TIME_ACCESS
    state->stats.busy_us += time_us_64() - start;
#endif
    unlock(state);
    return true;
}

static void write_locked(Voodoo2State *state, uint32_t offset, unsigned width, uint32_t value)
{
    voodoo_t *device = &state->device;
    if (width != 4 && !((offset & 0x400000) && !(offset & 0x800000) && width == 2 && !(offset & 1))) {
        state->stats.unsupported_writes++;
        return;
    }
    if (offset & 0x800000) {
        voodoo_tex_writel(offset, value, device);
    } else if (offset & 0x400000) {
        voodoo_port_render_idle(device);
        if (width == 2) voodoo_fb_writew(offset, value, device);
        else voodoo_fb_writel(offset, value, device);
    } else if ((offset & 0x200000) && (device->fbiInit7 & FBIINIT7_CMDFIFO_ENABLE)) {
        cmdfifo_write(state, offset, value);
    } else {
        register_write(state, offset, value, false);
    }
}

bool voodoo2_write(Voodoo2State *state, uint32_t address, unsigned width, uint32_t value)
{
    uint32_t offset;
    if (!voodoo2_decode(state, address, width, &offset)) return false;
    value &= UINT32_MAX >> ((4 - width) * 8);
    state->guest_writes++;
    if (state->async) {
        uint32_t head = state->ring_head;
        if (head - __atomic_load_n(&state->ring_tail, __ATOMIC_ACQUIRE) >= RING_ENTRIES) {
            state->ring_full_waits++;
            while (head - __atomic_load_n(&state->ring_tail, __ATOMIC_ACQUIRE) >= RING_ENTRIES)
                __asm__ volatile("pause");
        }
        Voodoo2Command *command = &state->ring[head & (RING_ENTRIES - 1)];
        command->offset = offset;
        command->value = value;
        command->width = (uint8_t)width;
        command->init = (offset & 0xc00000) ? 0 : init_enable(state);
        command->swap = !(offset & 0xc00000) && (offset & 0x3fc) == SST_swapbufferCMD;
        if (command->swap) __atomic_add_fetch(&state->queued_swaps, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&state->ring_head, head + 1, __ATOMIC_RELEASE);
        return true;
    }
    lock(state);
#if VOODOO2_TIME_ACCESS
    uint64_t start = time_us_64();
#endif
    state->stats.writes++;
    write_locked(state, offset, width, value);
#if VOODOO2_TIME_ACCESS
    state->stats.busy_us += time_us_64() - start;
#endif
    unlock(state);
    return true;
}

/* Front buffer through the gamma CLUT into pixels (w x h, packed). */
static void convert_frame(Voodoo2State *state, uint32_t *pixels, unsigned w, unsigned h)
{
    voodoo_t *device = &state->device;
    voodoo_port_render_idle(device);     /* the GPU's pixels first (its own time) */
    uint64_t start = time_us_64();
    state->display_dirty = false;
    state->shown_front = device->front_offset;
    state->shown_width = w;
    state->shown_height = h;
    if (device->clutData_dirty) calc_clut(device);
    for (unsigned row = 0; row < h; row++) {
        const uint8_t *source = state->fb + device->front_offset + row * device->row_width;
        for (unsigned column = 0; column < w; column++) {
            uint16_t packed = source[column * 2] | (source[column * 2 + 1] << 8);
            pixels[row * w + column] = device->video_16to32[packed];
        }
    }
    state->stats.scanout_us += time_us_64() - start;
    state->stats.scanouts++;
}

static bool frame_geometry(Voodoo2State *state, unsigned *width, unsigned *height);

/* Worker, device held: publish the picture when it changed (at most every
 * SCANOUT_US unless the guest core asked for a fresh one). */
static void worker_scanout(Voodoo2State *state)
{
    voodoo_t *device = &state->device;
    unsigned w, h;
    uint32_t *target = state->target;
    bool valid = target && frame_geometry(state, &w, &h) && state->target_capacity >= w * h;
    if (!valid) {
        state->reconvert = false;
        if (state->published_valid) {
            state->published_valid = false;
            __atomic_add_fetch(&state->published_seq, 1, __ATOMIC_RELEASE);
        }
        return;
    }
    bool changed = state->reconvert || state->display_dirty || device->clutData_dirty ||
                   !state->published_valid || state->shown_front != device->front_offset ||
                   state->shown_width != w || state->shown_height != h;
    if (!changed) return;
    uint64_t now = time_us_64();
    if (!state->reconvert && state->published_valid && now - state->last_convert_us < SCANOUT_US) return;
    state->reconvert = false;
    convert_frame(state, target, w, h);
    state->last_convert_us = now;
    state->published_width = w;
    state->published_height = h;
    state->published_valid = true;
    __atomic_add_fetch(&state->published_seq, 1, __ATOMIC_RELEASE);
}

bool voodoo2_worker_poll(Voodoo2State *state)
{
    if (!state || !state->async || state->want_lock) return false;
    voodoo_t *device = &state->device;
    bool queued = __atomic_load_n(&state->ring_head, __ATOMIC_ACQUIRE) != state->ring_tail;
    bool fifo = device->cmdfifo_enabled && !state->fifo_fault &&
        (device->cmdfifo_depth_rd != device->cmdfifo_depth_wr || device->cmdfifo_in_sub);
    /* Reset and VGA pass-through can leave dirty flags set indefinitely.
     * With no usable scanout, only a previously published image needs work.
     * Keep the dirty flags for the first valid frame. */
    unsigned w, h;
    bool valid = state->target && frame_geometry(state, &w, &h) && state->target_capacity >= w * h;
    bool picture = state->published_valid != valid ||
                   (valid && (state->display_dirty || state->reconvert || device->clutData_dirty));
    if (!queued && !fifo && !picture) return false;
    lock(state);
    const bool commands = queued || fifo;
    uint64_t start = commands ? time_us_64() : 0;
    unsigned done = 0;
    while (done < 256 && !state->want_lock) {
        uint32_t tail = state->ring_tail;
        if (tail == __atomic_load_n(&state->ring_head, __ATOMIC_ACQUIRE)) break;
        Voodoo2Command command = state->ring[tail & (RING_ENTRIES - 1)];
        state->command_init = command.init;
        state->command_init_valid = !(command.offset & 0xc00000);
        state->stats.writes++;
        write_locked(state, command.offset, command.width, command.value);
        state->command_init_valid = false;
        voodoo_wait_for_swap_complete(device);
        if (command.swap) __atomic_sub_fetch(&state->queued_swaps, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&state->ring_tail, tail + 1, __ATOMIC_RELEASE);
        done++;
    }
    /* packets left behind by the drain budget or a JSR still need running */
    if (!done && fifo) drain_cmdfifo(state);
    if (commands)
        state->stats.busy_us += time_us_64() - start;
    worker_scanout(state);
    unlock(state);
    return done != 0 || fifo;
}

bool voodoo2_batched_renderer(const Voodoo2State *state)
{
    return state && voodoo2_gpu_batched(state->gpu);
}

bool voodoo2_set_gpu_after_swap(Voodoo2State *state, V2gState *gpu)
{
    if (!voodoo2_set_gpu(state, gpu)) return false;
    state->gpu_wait_swap = gpu != NULL;
#ifdef FENIX86_BUILD
    state->gpu_start_after_swap = state->gpu_wait_swap;
#endif
    return true;
}

bool voodoo2_set_gpu(Voodoo2State *state, V2gState *gpu)
{
    if (!state) return false;
    quiesce(state);
    voodoo_port_render_idle(&state->device);
    state->gpu = gpu;
    state->gpu_wait_swap = false;
#ifdef FENIX86_BUILD
    state->gpu_start_after_swap = false;
#endif
    state->gpu_from_frame = state->device.frame_count;
    if (gpu) voodoo2_gpu_cpu_wrote(gpu, 0, state->device.fb_mask + 1);
    state->reconvert = true;
    unlock(state);
    return true;
}

void voodoo2_track_buffer(Voodoo2State *state, void (*notify)(uint8_t *, size_t))
{
    if (!state) return;
    if (state->buffer_notify) state->buffer_notify(state->fb, 0);
    state->buffer_notify = notify;
    if (notify) notify(state->fb, VOODOO2_FB_SIZE + VOODOO2_TEX_STAGE_BYTES);
}

void voodoo2_set_textured_w_workaround(Voodoo2State *state, bool enabled)
{
    if (state) state->textured_w_workaround = enabled;
}

void voodoo2_set_virgl_submit(Voodoo2State *state, Voodoo2VirglSubmitFn fn)
{
    if (state) state->virgl_submit = fn;
}

static V2gStats voodoo2_gpu_stats_of(Voodoo2State *state)
{
    V2gStats none = { 0 };
    return state && state->gpu ? voodoo2_gpu_stats(state->gpu) : none;
}

voodoo_t *voodoo2_device(Voodoo2State *state)
{
    return state ? &state->device : NULL;
}

bool voodoo2_set_async(Voodoo2State *state, bool enabled)
{
    if (!state || !state->ring) return false;
    quiesce(state);
    state->async = enabled;
    state->reconvert = true;
    unlock(state);
    return true;
}

void voodoo2_set_strict_reads(Voodoo2State *state, bool strict)
{
    if (state) state->strict_reads = strict;
}

void voodoo2_set_queue_busy(Voodoo2State *state, bool busy)
{
    if (state) state->queue_busy = busy;
}

bool voodoo2_set_split(Voodoo2State *state, bool split, bool helper)
{
    if (!state) return false;
    quiesce(state);
    /* A texture cache entry stays in use until every render worker has counted
     * it (voodoo_texture_in_use).  Workers that did not run while the board
     * rendered with one thread lag behind; nothing renders now, so all entries
     * are free: bring every worker's count up to date before switching. */
    for (unsigned tmu = 0; tmu < 2; tmu++)
        for (unsigned entry = 0; entry < TEX_CACHE_MAX; entry++) {
            texture_t *texture = &state->device.texture_cache[tmu][entry];
            for (unsigned worker = 0; worker < 4; worker++)
                texture->refcount_r[worker] = texture->refcount;
        }
    state->split = split;
    state->device.render_threads = split ? 2 : 1;
    state->device.odd_even_mask = split ? 1 : 0;
    state->helper_online = split && helper;
    unlock(state);
    return true;
}

bool voodoo2_write_buffer(Voodoo2State *state, uint32_t address, const uint8_t *buffer, unsigned length)
{
    uint32_t offset;
    if (!buffer || !length || !voodoo2_decode(state, address, 1, &offset) ||
        length > VOODOO2_BAR_SIZE - offset) return false;
    for (unsigned index = 0; index < length;) {
        unsigned width = length - index >= 4 && !((address + index) & 3) ? 4 :
                         length - index >= 2 && !((address + index) & 1) ? 2 : 1;
        uint32_t value = 0;
        for (unsigned byte = 0; byte < width; byte++)
            value |= (uint32_t)buffer[index + byte] << (byte * 8);
        voodoo2_write(state, address + index, width, value);
        index += width;
    }
    return true;
}

static bool frame_geometry(Voodoo2State *state, unsigned *width, unsigned *height)
{
    voodoo_t *device = &state->device;
    if (!(device->fbiInit0 & FBIINIT0_VGA_PASS) || (device->fbiInit1 & FBIINIT1_VIDEO_RESET))
        return false;
    unsigned w = (unsigned)device->h_disp, h = (unsigned)device->v_disp;
    if (w < 320 || h < 200 || w > 1920 || h > 1200 || !device->row_width) return false;
    uint64_t end = device->front_offset + (uint64_t)(h - 1) * device->row_width + w * 2u;
    if (end > FB_BYTES) return false;
    *width = w;
    *height = h;
    return true;
}

/* Guest core: convert here, after every queued write has run. */
static bool frame_now(Voodoo2State *state, uint32_t *pixels, unsigned capacity,
                      unsigned *width, unsigned *height, bool force, bool *updated)
{
    *updated = false;
    quiesce(state);
    voodoo_wait_for_swap_complete(&state->device);
    unsigned w, h;
    bool valid = frame_geometry(state, &w, &h);
    if (valid && pixels && capacity < w * h) valid = false;
    if (valid) {
        *width = w;
        *height = h;
        voodoo_t *device = &state->device;
        bool same = !force && !state->display_dirty && !device->clutData_dirty &&
                    state->shown_front == device->front_offset &&
                    state->shown_width == w && state->shown_height == h;
        if (pixels && !same) {
            *updated = true;
            convert_frame(state, pixels, w, h);
        }
    }
    unlock(state);
    return valid;
}

bool voodoo2_frame(Voodoo2State *state, uint32_t *pixels, unsigned capacity,
                   unsigned *width, unsigned *height)
{
    bool updated;
    if (!state || !width || !height) return false;
    return frame_now(state, pixels, capacity, width, height, true, &updated);
}

bool voodoo2_frame_update(Voodoo2State *state, uint32_t *pixels, unsigned capacity,
                          unsigned *width, unsigned *height, bool force, bool *updated)
{
    if (!state || !width || !height || !updated) return false;
    if (!state->async || !pixels || state->strict_reads)
        return frame_now(state, pixels, capacity, width, height, force, updated);
    /* The worker converts finished frames into pixels; report what it published. */
    *updated = false;
    if (state->target != pixels || state->target_capacity != capacity) {
        state->target_capacity = capacity;
        state->target = pixels;
    }
    if (force) state->reconvert = true;
    uint32_t seq = __atomic_load_n(&state->published_seq, __ATOMIC_ACQUIRE);
    if (!state->published_valid) {
        state->main_seq = seq;
        return false;
    }
    *width = state->published_width;
    *height = state->published_height;
    *updated = seq != state->main_seq;
    state->main_seq = seq;
    return true;
}

Voodoo2Stats voodoo2_stats(Voodoo2State *state)
{
    if (!state) return (Voodoo2Stats){0};
    quiesce(state);
    voodoo_t *device = &state->device;
    Voodoo2Stats stats = state->stats;
    stats.reads = state->guest_reads;
    stats.async = state->async;
    stats.ring_full_waits = state->ring_full_waits;
    stats.sync_reads = state->sync_reads;
    stats.sync_wait_us = state->sync_wait_us;
    stats.status_pending_reads = state->status_pending_reads;
    stats.split_helped = state->split_helped;
    stats.split_local = state->split_local;
    stats.split = state->device.odd_even_mask != 0;
    memcpy(stats.live_counts, state->live_counts, sizeof(stats.live_counts));
    for (unsigned index = 0; index < 258; index++)
        if (state->sync_by_register[index] > stats.sync_top_count) {
            stats.sync_top_count = state->sync_by_register[index];
            stats.sync_top_offset = index == 257 ? 0x2000 : index == 256 ? 0x1000 : index << 2;
        }
    stats.triangles = device->tri_count;
    stats.frame_count = device->frame_count;
    stats.front_offset = device->front_offset;
    stats.draw_offset = device->params.draw_offset;
    stats.aux_offset = device->params.aux_offset;
    stats.row_width = device->row_width;
    stats.h_disp = device->h_disp;
    stats.v_disp = device->v_disp;
    stats.fbi_init0 = device->fbiInit0;
    stats.init_enable = init_enable(state);
    stats.pixels_in = device->fbiPixelsIn;
    stats.pixels_out = device->fbiPixelsOut;
    stats.depth_fail = device->fbiZFuncFail;
    stats.alpha_fail = device->fbiAFuncFail;
    stats.chroma_fail = device->fbiChromaFail;
    stats.pass_through = (device->fbiInit0 & FBIINIT0_VGA_PASS) != 0;
    stats.cmdfifo_enabled = device->cmdfifo_enabled != 0;
    stats.jit = state->jit;
    stats.recompiles = (uint32_t)voodoo_recomp;
    unlock(state);
    return stats;
}

bool voodoo2_owns_display(Voodoo2State *state)
{
    if (!state) return false;
    uint32_t init0 = __atomic_load_n(&state->device.fbiInit0, __ATOMIC_RELAXED);
    uint32_t init1 = __atomic_load_n(&state->device.fbiInit1, __ATOMIC_RELAXED);
    return (init0 & FBIINIT0_VGA_PASS) && !(init1 & FBIINIT1_VIDEO_RESET);
}

bool voodoo2_uses_gpu(Voodoo2State *state)
{
    return state && state->gpu != NULL;
}

void voodoo2_set_caller_source(Voodoo2CallerSource *source)
{
    caller_source = source;
}

unsigned voodoo2_command_changes(Voodoo2State *state, Voodoo2CommandChange *out, unsigned capacity)
{
    if (!state) return 0;
    uint32_t total = state->command_changes;
    unsigned kept = total < VOODOO2_COMMAND_HISTORY ? total : VOODOO2_COMMAND_HISTORY;
    unsigned count = kept < capacity ? kept : capacity;
    for (unsigned index = 0; index < count; index++)
        out[index] = state->changes[(total - count + index) % VOODOO2_COMMAND_HISTORY];
    return total;
}
