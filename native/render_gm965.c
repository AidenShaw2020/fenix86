/* SPDX-License-Identifier: GPL-3.0-or-later */
/* GM965 Voodoo2, single producer. No device addresses come from the board. */
#include "gpu_universal/intel_965_window.h"
#include "boot.h"
#include "pci_host.h"
#include "x86.h"
#include "render.h"
#include "../pc/pc.h"
#include "../pc/voodoo2.h"
#include "../pc/voodoo/voodoo_port.h"
#include "../pc/wgpu.h"
#include <86box/vid_voodoo_common.h>
#include <86box/vid_voodoo_render.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    I965Window *w;
    voodoo_t *dev;
    uint32_t *data;
    unsigned words, used, entry[2];
    unsigned cached[2], cached_words[2], cached_sequence;
    bool invalid, qualified, failed, reuse, superseded;
    unsigned queued, span, texture[2];
    I965V2Layout layout[I965_V2_MAX];
    struct {
        V2gDraw d;
        voodoo_params_t params;
        uint32_t spans[4096];
        unsigned bias;
    } job[I965_V2_MAX];
} GM965Board;

static void clear_draw(void *opaque)
{
    GM965Board *h = opaque;
    h->used = 0;
    h->invalid = false;
    h->entry[0] = h->entry[1] = TEX_CACHE_MAX;
}

static uint32_t *draw_data(void *opaque, unsigned n, unsigned align, uint32_t *index)
{
    GM965Board *h = opaque;
    if (!align || (align & (align-1)) || align > h->words) return NULL;
    unsigned start = (h->used+align-1)&~(align-1);
    if (start > h->words || n > h->words-start) return NULL;
    h->used = start+n;
    *index = start;
    return h->data+start;
}

static void decoded(void *opaque, unsigned unit, unsigned entry, uint32_t first, uint32_t end)
{
    GM965Board *h = opaque;
    (void)first;
    (void)end;
    if (unit < 2 && h->queued && h->texture[unit] == entry) h->superseded = true;
    if (unit < 2 && h->cached[unit] == entry) h->cached_sequence = 0;
}

static uint32_t texture_index(void *opaque, unsigned unit, unsigned entry)
{
    GM965Board *h = opaque;
    if (unit >= 2 || entry >= TEX_CACHE_MAX || !h->dev->texture_cache[unit][entry].data ||
        (h->entry[unit] != TEX_CACHE_MAX && h->entry[unit] != entry)) {
        h->invalid = true;
        return 0;
    }
    h->entry[unit] = entry;
    return unit*V2G_DECODED_TEXTURE_ELEMENTS;
}

/* The Gen4 dispatch carries no inline constants. Populate the same
 * registers as the Gen8 shader, rebasing framebuffer reads into two
 * private, tightly pitched planes. Pixel coordinates remain absolute. */
static void draw_program(uint32_t *program, const I965V2Layout *l, const V2gDraw *d)
{
    unsigned origin = d->x0+d->y0*(l->pitch/2);
    for (unsigned j=0; j<V2G_RECORD_DWORDS+2; ++j) {
        uint32_t value;
        if (!(d->constants[j/32] & (1u << (j%32)))) continue;
        switch (j) {
        case 6: value = 0u-origin; break;
        case 7: value = l->plane/2-origin; break;
        case 8: value = l->pitch/2; break;
        case 80: value = d->x0; break;
        case 81: value = d->y0; break;
        default: value = d->record[j]; break;
        }
        *program++ = 0x00000201;
        *program++ = 0x20000061 | ((6*32+4*j)<<16);
        *program++ = 0;
        *program++ = value;
    }
    memcpy(program,d->code,d->code_bytes);
}

static void gm965_reset_dx5_cache(I965Window *w)
{
    w->surf_valid = w->surf_dirty = w->depth_valid = w->depth_dirty = false;
    w->tex_valid_mask = 0;
    w->session.state_shadow_valid = false;
    w->session.pipe_shadow_valid = 0;
}

static V2gDrawStatus submit(GM965Board *h, V2gDrawCounters *counts)
{
    I965Window *w = h->w;
    if (w->session.pinned && !i965_window_end(w)) goto failed;
    gm965_reset_dx5_cache(w);
    I965Draw info = {.count=h->queued,.v2=h->layout,.resident_texture=h->reuse};
    I965Probe p = w->plan;
    p.primitive = I965_DRAW;
    p.draw = &info;
    p.bpp = 2;
    if (!++w->plan.sequence) ++w->plan.sequence;
    p.sequence = w->plan.sequence;
    I965ProbeRun run = {0};
    I965ProbeResult r = i965_probe_transaction(&p,&w->io,&w->lease,&run);
    w->submitted += run.submitted;
    w->completed += run.completed;
    if (r == I965_DECLINED && !run.pinned && !run.submitted) {
        gm965_reset_dx5_cache(w);
        w->declined++;
        w->busy = false;
        return V2G_DRAW_DECLINED;
    }
    if (!run.pinned && !run.submitted) goto failed_v2;
    if (r != I965_COMPLETED || run.pinned || run.submitted != 1 || run.completed != 1) goto failed;
    /* Validate the entire batch before publishing any pixels. */
    for (unsigned pass=0; pass<2; ++pass) {
        for (unsigned i=0; i<h->queued; ++i) {
            I965V2Layout l = h->layout[i];
            const V2gDraw *d = &h->job[i].d;
            unsigned start = (unsigned)d->y0*d->row_width+2*(unsigned)d->x0;
            uint8_t *fb = h->dev->fb_mem+start;
            uint8_t *mem = w->target + h->job[i].bias;
            if (!pass) {
                V2gDrawCounters c = {.pixels_in=d->covered_pixels,.pixels_out=d->covered_pixels};
                if (d->fragment_spans) {
                    if (!voodoo2_gpu_count_region(d,(const uint16_t *)(mem+l.fragments),
                            l.plane,d->x0,d->y0,l.pitch,&c)) goto failed_v2;
                }
                counts[i] = c;
                continue;
            }
            if (!counts[i].pixels_out) continue;
            for (unsigned y=0; y<l.height; ++y) {
                /* Do not undo a neighbouring draw in the same bounding box. */
                unsigned lo,hi;
                if (!i965_v2_row(d,d->y0+(int)y,&lo,&hi)) continue;
                unsigned offset = (lo-(unsigned)d->x0)*2, size = (hi-lo+1)*2;
                uint8_t *dst = fb+y*d->row_width+offset;
                if (d->write_color) memcpy(dst+d->draw_offset,mem+l.color+y*l.pitch+offset,size);
                if (d->write_aux) memcpy(dst+d->aux_offset,mem+l.aux+y*l.pitch+offset,size);
            }
        }
    }
    h->cached_sequence = h->superseded ? 0 : p.sequence;
    memcpy(h->cached_words,h->job[0].d.texture_words,sizeof(h->cached_words));
    h->cached[0] = h->texture[0];
    h->cached[1] = h->texture[1];
    w->draws += h->queued;
    gm965_reset_dx5_cache(w);
    w->busy = false;
    return V2G_DRAW_COMPLETE;
failed_v2:
    /* Non-hung V2 failure after clean unpin (or before submission): disable V2
     * without poisoning the shared I965Window used by DirectX 5. */
    gm965_reset_dx5_cache(w);
    w->busy = false;
    h->failed = true;
    return V2G_DRAW_FAILED;
failed:
    gm965_reset_dx5_cache(w);
    w->busy = false;
    h->failed = true;
    w->quarantined = true;
    w->faults++;
    return V2G_DRAW_FAILED;
}

static void drain(void *opaque)
{
    GM965Board *h = opaque;
    if (!h->queued) return;
    V2gDrawCounters result[I965_V2_MAX];
    bool ok = submit(h,result) == V2G_DRAW_COMPLETE;
    voodoo_t *v = h->dev;
    for (unsigned i=0; i<h->queued; ++i) {
        V2gDrawCounters c;
        if (ok) c = result[i];
        else {
            /* The private DMA window is no longer touched on failure.
             * Replay with the same texture references while still held. */
            voodoo_params_t *params = &h->job[i].params;
            VoodooRasterCounters cpu;
            unsigned parity = v->odd_even_mask;
            v->odd_even_mask = 0;
            voodoo_triangle_counted(v,params,0,&cpu);
            v->odd_even_mask = parity;
            for (unsigned u=0; u<2; ++u)
                v->texture_cache[u][params->tex_entry[u]].refcount_r[0]--;
            c = (V2gDrawCounters){cpu.pixels_in,cpu.pixels_out,cpu.chroma_fail,
                                  cpu.depth_fail,cpu.alpha_fail};
            v->fbiPixelsIn += c.pixels_in-h->job[i].d.covered_pixels;
        }
        v->fbiPixelsOut += c.pixels_out;
        v->fbiChromaFail += c.chroma_fail;
        v->fbiZFuncFail += c.depth_fail;
        v->fbiAFuncFail += c.alpha_fail;
    }
    h->queued = 0;
}

static bool independent(const GM965Board *h, const V2gDraw *d)
{
    if (h->superseded || h->queued == I965_V2_MAX ||
        memcmp(h->job[0].d.texture_words,d->texture_words,sizeof(d->texture_words)) ||
        h->texture[0]!=h->entry[0] ||
        h->texture[1]!=h->entry[1]) return false;
    for (unsigned i=0; i<h->queued; ++i) {
        const V2gDraw *a = &h->job[i].d;
        if (a->row_width!=d->row_width || a->draw_offset!=d->draw_offset ||
            a->aux_offset!=d->aux_offset || a->rows!=d->rows ||
            i965_v2_intersect(a,d))
            return false;
    }
    return true;
}

static V2gDrawStatus stage_draw(GM965Board *h, const V2gDraw *d,
                                const voodoo_params_t *params)
{
    I965Window *w = h->w;
    if (h->failed || w->quarantined) return V2G_DRAW_FAILED;
    if ((w->busy && !h->queued) || h->invalid || !d || !d->code || !d->code_bytes ||
        (d->code_bytes & 15) || d->code_bytes > 1600*16 ||
        (!d->fragment_spans && !d->no_fragment_rejection) ||
        d->x0 < 0 || d->y0 < 0 || d->x1 < d->x0 || d->y1 < d->y0 ||
        (unsigned)d->x1 >= d->row_width/2 || (unsigned)d->y1 >= d->rows ||
        ((d->draw_offset|d->aux_offset|d->row_width)&1u)) return V2G_DRAW_DECLINED;
    uint64_t end = (uint64_t)d->y1*d->row_width+2*((unsigned)d->x1+1);
    uint64_t bytes = (uint64_t)h->dev->fb_mask+1;
    if (end+d->draw_offset > bytes || end+d->aux_offset > bytes ||
        !h->dev->fb_mem) return V2G_DRAW_DECLINED;
    unsigned tables;
    voodoo2_gpu_tables(&tables);
    unsigned words = 0;
    for (unsigned i=0; i<2; ++i) {
        unsigned n = d->texture_words[i];
        if (n > V2G_DECODED_TEXTURE_ELEMENTS || (!!n != (h->entry[i]<TEX_CACHE_MAX)))
            return V2G_DRAW_DECLINED;
        if (n) words = i*V2G_DECODED_TEXTURE_ELEMENTS+n;
    }
    I965V2Layout l;
    if (!i965_v2_layout(&l,d->x1-d->x0+1,d->y1-d->y0+1,h->used,tables,
                        words) ||
        l.bytes > w->capacity || l.bytes/4096-1 > w->lease.extra_target_pages)
        return V2G_DRAW_DECLINED;
    if (d->fragment_span_count > 4096) return V2G_DRAW_DECLINED;
    if (params) i965_v2_bands(&l,d);
    if (h->queued && (!params || !independent(h,d) ||
        h->span+4096+l.textures+l.bytes-l.data > w->capacity ||
        h->span+4096+l.textures+l.bytes-l.data > (w->lease.extra_target_pages+1)*4096u))
        drain(h);
    if (h->failed || w->quarantined) return V2G_DRAW_FAILED;
    unsigned index = h->queued;
    uint8_t *mem = w->target;
    if (!index) {
        if (w->session.pinned || w->surf_dirty || w->depth_dirty) {
            if (!i965_window_end(w)) return V2G_DRAW_FAILED;
        }
        gm965_reset_dx5_cache(w);
        w->busy = true;
        h->reuse = h->qualified && words && h->cached_sequence &&
                   h->cached_sequence == w->plan.sequence &&
                   !memcmp(h->cached_words,d->texture_words,sizeof(h->cached_words)) &&
                   h->cached[0] == h->entry[0] && h->cached[1] == h->entry[1];
        h->cached_sequence = 0;
        const uint8_t *lookup = voodoo2_gpu_tables(&tables);
        h->superseded = false;
        if (!h->reuse) memcpy(mem+l.tables,lookup,tables);
        for (unsigned i=0; i<2; ++i) {
            h->texture[i] = h->entry[i];
            if (h->reuse || h->entry[i] == TEX_CACHE_MAX) continue;
            memcpy(mem+l.textures+i*V2G_DECODED_TEXTURE_ELEMENTS*4,
                   h->dev->texture_cache[i][h->entry[i]].data,d->texture_words[i]*4);
        }
        h->job[index].bias = 0;
        h->span = l.bytes;
        draw_program((void *)mem,&l,d);
    } else {
        i965_v2_extra_state(&l,(void *)(mem+h->span),w->plan.dst+h->span,w->plan.dst);
        draw_program((void *)(mem+h->span+4096),&l,d);
        unsigned bias = h->span+4096+l.textures-l.data;
        h->job[index].bias = bias;
        h->span = bias+l.bytes;
        mem += bias;
    }
    memcpy(mem+l.data,h->data,h->used*4);
    unsigned start = (unsigned)d->y0*d->row_width+2*(unsigned)d->x0;
    uint8_t *fb = h->dev->fb_mem+start;
    for (unsigned y=0; y<l.height; ++y) {
        uint8_t *src = fb+y*d->row_width;
        unsigned o = y*l.pitch;
        if (d->read_color) memcpy(mem+l.input+o,src+d->draw_offset,l.width*2);
        if (d->read_aux) memcpy(mem+l.input+l.plane+o,src+d->aux_offset,l.width*2);
        if (d->write_color) memcpy(mem+l.color+o,src+d->draw_offset,l.width*2);
        if (d->write_aux) memcpy(mem+l.aux+o,src+d->aux_offset,l.width*2);
        if (d->fragment_spans) memset(mem+l.fragments+o,l.strips ? V2G_FRAGMENT_UNCOVERED : 0xff,l.width*2);
    }
    h->layout[index] = l;
    h->job[index].d = *d;
    h->job[index].d.code = NULL;
    if (params) h->job[index].params = *params;
    if (d->fragment_spans) {
        memcpy(h->job[index].spans,d->fragment_spans,d->fragment_span_count*4);
        h->job[index].d.fragment_spans = h->job[index].spans;
    }
    h->queued++;
    return V2G_DRAW_COMPLETE;
}

static bool defer_draw(void *opaque, const V2gDraw *d, const voodoo_params_t *params)
{
    GM965Board *h = opaque;
    if (!h->qualified || !params || !d || !d->rows || !d->row_width ||
        (unsigned)params->tex_entry[0]>=TEX_CACHE_MAX ||
        (unsigned)params->tex_entry[1]>=TEX_CACHE_MAX) return false;
    uint64_t stride = ((uint64_t)d->y1+1)*d->row_width;
    unsigned distance = d->draw_offset > d->aux_offset ?
        d->draw_offset-d->aux_offset : d->aux_offset-d->draw_offset;
    if (distance < stride) return false;
    return stage_draw(h,d,params) == V2G_DRAW_COMPLETE;
}

static V2gDrawStatus draw_v2(void *opaque, const V2gDraw *d, V2gDrawCounters *counts)
{
    GM965Board *h = opaque;
    drain(h);
    if (!counts) return V2G_DRAW_DECLINED;
    V2gDrawStatus status = stage_draw(h,d,NULL);
    if (status != V2G_DRAW_COMPLETE) return status;
    status = submit(h,counts);
    h->queued = 0;
    return status;
}

/* Called only by a platform owning a reserved, idle GM965 window.
 * Validate the same private qualification scenes as the Gen8 backend
 * before letting a single guest draw reach the engine. */
bool bare_gm965_v2_attach(I965Window *w, Voodoo2State *board)
{
    voodoo_t *dev = board ? voodoo2_device(board) : NULL;
    if (!dev || !w || w->busy || w->quarantined || !w->target ||
        ((uintptr_t)w->target&4095) || !dev->fb_mem || dev->fb_mask >= (16u<<20) ||
        dev->fb_mask < V2G_QUALIFICATION_BYTES-1 ||
        i965_overlap((uintptr_t)dev->fb_mem,dev->fb_mask+1,(uintptr_t)w->target,w->capacity))
        return false;
    GM965Board *h = calloc(1,sizeof(*h));
    if (!h) return false;
    h->w = w;
    h->words = 1u<<20;
    h->data = malloc(h->words*4);
    V2gBackend backend = {.ctx=h,.alloc_data=draw_data,.tex_index=texture_index,
        .defer=defer_draw,.drain=drain,.texture_written=decoded,.finish=clear_draw,.draw_isolated=draw_v2,.fragment_results=true};
    V2gState *gpu = voodoo2_gpu_create_gm965(&backend);
    voodoo_t *probe = calloc(1,sizeof(*probe));
    uint32_t *texture = calloc(2*V2G_DECODED_TEXTURE_ELEMENTS,sizeof(uint32_t));
    uint8_t *image = malloc(V2G_QUALIFICATION_BYTES);
    bool ready = false;
    if (h->data && gpu && probe && texture && image) {
        clear_draw(h);
        probe->fb_mem = image;
        probe->fb_mask = V2G_QUALIFICATION_BYTES-1;
        probe->dual_tmus = dev->dual_tmus;
        probe->texture_cache[0][0].data = texture;
        probe->texture_cache[1][0].data = texture+V2G_DECODED_TEXTURE_ELEMENTS;
        h->dev = probe;
        ready = voodoo2_gpu_qualify(gpu,probe);
        h->dev = dev;
        h->qualified = ready;
        h->cached_sequence = 0;
        clear_draw(h);
    }
    free(image);
    free(texture);
    free(probe);
    if (ready && !h->failed && !w->quarantined && voodoo2_set_gpu_after_swap(board,gpu)) return true;
    if (gpu) voodoo2_gpu_destroy(gpu);
    free(h->data);
    free(h);
    return false;
}

typedef struct {
    uint32_t *mem;
    volatile uint32_t *bar;
    uintptr_t ap_ring;
    uint32_t table;
    unsigned syncs;
    bool mapped;
} GM965PcState;

static GM965PcState gm965_pc_state;

static void gm965_pc_sync(void *owner)
{
    GM965PcState *st = &gm965_pc_state;
    __asm__ volatile ("mfence" ::: "memory");
    (void)st->bar[I965_PGETBL_CTL / 4];
    if (owner && st->mapped && ++st->syncs == 1u) {
        for (unsigned i = 0; i < 3u; ++i) {
            uint32_t expected = (uint32_t)((uintptr_t)owner + 4096u * i) | 1u;
            if (st->bar[I965_GTT_OFFSET / 4 + 4096u + i] != expected)
                st->mapped = false;
        }
    }
    __asm__ volatile ("mfence" ::: "memory");
}

static uint64_t gm965_pc_tick(void *owner)
{
    (void)owner;
    return bare_time_us();
}

static bool gm965_pc_owns(void *owner, const I965Probe *p)
{
    GM965PcState *st = &gm965_pc_state;
    if (!st->mapped || !st->mem || !st->bar || !p || owner != st->mem ||
        p->ring_phys != (uintptr_t)st->mem)
        return false;
    return st->bar[I965_PGETBL_CTL / 4] == p->table &&
           !st->bar[0x7019c / 4] && !st->bar[0x7119c / 4];
}

static bool gm965_pc_mtrr_uc(uint64_t base, unsigned pages)
{
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    /* Require CLFLUSH (bit 19) + MTRR (bit 12), 64-byte cache lines. */
    if ((cpu[3] & 0x00081000u) != 0x00081000u || ((cpu[1] >> 8) & 255u) != 8u)
        return false;
    uint64_t def = rdmsr(0x2ffu);
    if (!(def & 0x800u))
        return false;
    unsigned vcnt = (unsigned)(rdmsr(0xfeu) & 255u);
    if (vcnt > 16u) vcnt = 16u;
    for (unsigned n = 0; n < pages; ++n) {
        uint64_t addr = base + (uint64_t)n * 4096ull;
        bool uc = false;
        for (unsigned i = 0; i < vcnt; ++i) {
            uint64_t mask = rdmsr(0x201u + i * 2u);
            uint64_t mbase = rdmsr(0x200u + i * 2u);
            if (!(mask & 0x800u)) continue;
            mask &= 0x000ffffffffffff000ull;
            if ((mbase & mask) == (addr & mask) && (mbase & 0xffu) == 0u) {
                uc = true;
                break;
            }
        }
        if (!uc) return false;
    }
    return true;
}

/* Attach an isolated, pixel-qualified Intel GM965 I965Window to pc->wgpu.
 * Uses only dynamic heap allocations (0 large .bss arrays) and works from
 * both PXE and local disk boots when BIOS + !IOMMU + GM965 are verified. */
bool bare_gm965_attach_pc(const BareBoot *boot, PC *pc)
{
    enum {
        GM_PAGES_V2 = I965_MAX_TARGET_PAGES,
        GM_PAGES_DX5 = 640u,
        GM_SLOT = 4096u,
        GM_VA_RING = 0x1000000u,
        GM_AP_BYTES = 0x8000000u,
        GM_COLOR_OFF = 0x12c000u,
        GM_DEPTH_OFF = 0x258000u,
        GM_TEX_OFF = 0x38ef00u,
        GM_BACKUP_BYTES = GM_TEX_OFF + 64u * 64u * 2u
    };
    if (!boot || !pc || !pc->wgpu || !pc->vga_mem || boot->firmware != BARE_BIOS ||
        bare_acpi_table(boot, "DMAR") || bare_acpi_table(boot, "IVRS") ||
        (unsigned)pc->vga_mem_capacity < GM_BACKUP_BYTES)
        return false;
    if (gm965_pc_state.mem)
        return false;
    BarePci gpu = {0x80001000u};
    if (bare_pci_read(gpu, 0) != 0x2a028086u)
        return false;
    if ((bare_pci_read(gpu, 4) & 6u) != 6u)
        return false;
    uint32_t gmadr_raw = bare_pci_read(gpu, 0x18u);
    uint32_t gmadr_hi = bare_pci_read(gpu, 0x1cu);
    if (!gmadr_raw || gmadr_hi || (gmadr_raw & 1u) || ((gmadr_raw & 6u) == 2u))
        return false;
    uint32_t gmadr = gmadr_raw & 0xfffffff0u;
    if ((gmadr & (GM_AP_BYTES - 1u)) != 0u)
        return false;
    if (bare_pci_mmio32(gpu, 0x18u, GM_AP_BYTES) != gmadr)
        return false;
    uintptr_t bar_addr = bare_pci_mmio32(gpu, 0x10u, I965_BAR_BYTES);
    if (!bar_addr)
        return false;
    volatile uint32_t *bar = (volatile uint32_t *)bar_addr;
    uint32_t table = bar[I965_PGETBL_CTL / 4];
    uint32_t entries = i965_gtt_entries(0x2a028086u, table);
    if (!entries || !i965_probe_idle(bar, table) ||
        bar[0x7019c / 4] || bar[0x7119c / 4])
        return false;
    uint32_t prev_hws = bar[I965_HWS_PGA / 4];
    uint64_t prev_hws_phys = 0;
    if (!i965_page_address(prev_hws, true, &prev_hws_phys))
        return false;
    uintptr_t ap_ring = (uintptr_t)gmadr + GM_VA_RING;
    /* Try 1024 target pages first (full-screen Voodoo2 V2 capacity);
     * fall back safely to 640 pages if MTRR/GGTT/RAM cannot fit 1024. */
    unsigned gm_pages = 0u, gm_total = 0u;
    uint32_t scratch_pte = 0u;
    void *raw = NULL;
    uintptr_t addr = 0u;
    unsigned scan_limit = entries < 65536u ? entries : 65536u;
    const unsigned candidates[2] = { GM_PAGES_V2, GM_PAGES_DX5 };
    for (unsigned ci = 0u; ci < 2u; ++ci) {
        unsigned cp = candidates[ci];
        unsigned ct = cp + 3u;
        uint32_t gtt_off = 0u;
        if (!gm965_pc_mtrr_uc((uint64_t)ap_ring, cp + 2u))
            continue;
        if (!i965_gtt_span(0x2a028086u, table, I965_BAR_BYTES, GM_SLOT, ct - 1u, &gtt_off))
            continue;
        uint32_t pte = bar[gtt_off / 4];
        if (pte == 0xffffffffu)
            continue;
        bool uniform = true;
        for (unsigned i = 1u; i < ct - 1u; ++i) {
            if (bar[gtt_off / 4 + i] != pte) { uniform = false; break; }
        }
        if (!uniform)
            continue;
        void *try_raw = malloc((ct + 1u) * 4096u);
        if (!try_raw)
            continue;
        uintptr_t try_addr = ((uintptr_t)try_raw + 4095u) & ~4095u;
        if (try_addr < (uintptr_t)boot->memory.base ||
            (uint64_t)try_addr + (uint64_t)ct * 4096ull > boot->memory.base + boot->memory.size ||
            try_addr > 0xb0000000u) {
            free(try_raw);
            continue;
        }
        bool clash = false;
        for (unsigned i = 0; i < scan_limit; ++i) {
            uint32_t x = bar[I965_GTT_OFFSET / 4 + i];
            if (x == 0xffffffffu ||
                ((x & 1u) && (((uint64_t)(x & 0xfffff000u) - (uint64_t)try_addr) < (uint64_t)ct * 4096ull))) {
                clash = true;
                break;
            }
        }
        if (clash) {
            free(try_raw);
            continue;
        }
        gm_pages = cp;
        gm_total = ct;
        scratch_pte = pte;
        raw = try_raw;
        addr = try_addr;
        break;
    }
    if (!raw)
        return false;

    I965Window *w = calloc(1, sizeof(*w));
    uint32_t *shadow = calloc(1024u, sizeof(uint32_t));
    uint8_t *backup = malloc(GM_BACKUP_BYTES);
    uint32_t ap_size = 0;
    uint32_t *ap = (uint32_t *)wgpu_aperture(pc->wgpu, &ap_size);
    uint32_t ap_need = 32u + (uint32_t)sizeof(WgpuTextureTriangleCommand);
    uint8_t *ap_backup = (ap && ap_size >= ap_need) ? malloc(ap_need) : NULL;
    if (!w || !shadow || !backup || !ap || ap_size < ap_need || !ap_backup) {
        free(ap_backup);
        free(backup);
        free(shadow);
        free(w);
        free(raw);
        return false;
    }

    uint32_t *mem = (uint32_t *)addr;
    for (unsigned i = 0; i < gm_total * 1024u; ++i)
        mem[i] = 0u;
    gm965_pc_state = (GM965PcState){
        .mem = mem, .bar = bar, .ap_ring = ap_ring,
        .table = table, .syncs = 0u, .mapped = true
    };
    gm965_pc_sync(NULL);

    *w = (I965Window){
        .plan = {
            .ring = GM_VA_RING, .src = GM_VA_RING + 4096u, .dst = GM_VA_RING + 8192u,
            .aperture = GM_AP_BYTES, .sequence = 0xa1000000u, .table = table,
            .ring_phys = addr, .src_phys = addr + 4096u, .dst_phys = addr + 8192u,
            .hws_phys = addr + (gm_total - 1u) * 4096u, .bpp = 2u, .primitive = I965_BLT
        },
        .io = {
            .bar = bar,
            .ring = (volatile uint32_t *)ap_ring,
            .src = (volatile uint32_t *)(ap_ring + 4096u),
            .dst = (volatile uint32_t *)(ap_ring + 8192u),
            .hws = mem + (gm_total - 1u) * 1024u,
            .bytes = I965_BAR_BYTES, .owner = mem,
            .owns = gm965_pc_owns, .sync = gm965_pc_sync, .now_us = gm965_pc_tick
        },
        .lease = {
            .previous = {scratch_pte, scratch_pte, scratch_pte},
            .previous_hws = prev_hws, .pci = 0x2a028086u,
            .transfer = i965_sync_identity_pages, .extra_target_pages = gm_pages - 1u
        },
        .target = (uint8_t *)(addr + 8192u),
        .capacity = gm_pages * 4096u,
        /* Retain the binding but synchronize surfaces before returning to the guest. */
        .persistent = true,
        .lazy_surface = false,
        .uc_only_ring_src = true,
        .pipe_depth = 0u,
        .pipe_tex_base = 482u * 4096u,
        .pipe_tex_slots = 0u,
        .pipe_src_off = 610u * 4096u
    };
    w->session.state_shadow = shadow;

    uint8_t *fb = (uint8_t *)pc->vga_mem;
    memcpy(backup, fb, GM_BACKUP_BYTES);
    memcpy(ap_backup, ap, ap_need);
    if (!bare_render_gm965_attach(w, fb)) {
        memcpy(ap, ap_backup, ap_need);
        gm965_pc_state.mem = NULL;
        gm965_pc_state.mapped = false;
        free(ap_backup);
        free(backup);
        free(shadow);
        free(w);
        free(raw);
        return false;
    }

    bool ok = true;
    for (unsigned m = 0; m < 4u && ok; ++m) {
        WgpuTextureTriangleCommand cmd;
        memset(&cmd, 0, sizeof(cmd));
        WgpuTriangleCommand *c = &cmd.triangle;
        WgpuTriangleTexture *tx = &cmd.texture;
        c->width = 640u;
        c->height = 480u;
        c->color_offset = GM_COLOR_OFF;
        if (m != 0u) {
            c->depth_offset = GM_DEPTH_OFF;
            c->depth_pitch = 1280u;
        }
        c->color = c->color1 = c->color2 = 0xff72667cu;
        tx->flags = 0x2fu;
        tx->offset = GM_TEX_OFF;
        tx->pixel_bytes = 2u;
        if (m == 0u) {
            c->flags = 0x2cc0u;
            c->pixel_bytes = 2u;
            c->color_pitch = 1280u;
            c->vertices[0] = (WgpuTriangleVertex){16u * 16u, 16u * 16u, 0};
            c->vertices[1] = (WgpuTriangleVertex){80u * 16u, 16u * 16u, 0};
            c->vertices[2] = (WgpuTriangleVertex){16u * 16u, 80u * 16u, 0};
            tx->width = 16u;
            tx->height = 16u;
            tx->pitch = 32u;
            tx->vertices[0] = (WgpuTextureVertex){0x1000u, 0x1000u, 0xffffu};
            tx->vertices[1] = (WgpuTextureVertex){0xe000u, 0x1000u, 0xffffu};
            tx->vertices[2] = (WgpuTextureVertex){0x1000u, 0xe000u, 0xffffu};
        } else if (m == 1u || m == 2u) {
            c->flags = 0x2cd1u;
            c->pixel_bytes = 4u;
            c->color_pitch = 2560u;
            uint32_t zv = (m == 1u) ? 0x8000u : 0x4000u;
            c->vertices[0] = (WgpuTriangleVertex){16u * 16u, 16u * 16u, zv};
            c->vertices[1] = (WgpuTriangleVertex){80u * 16u, 16u * 16u, zv};
            c->vertices[2] = (WgpuTriangleVertex){16u * 16u, 80u * 16u, zv};
            tx->width = 16u;
            tx->height = 16u;
            tx->pitch = 32u;
            tx->vertices[0] = (WgpuTextureVertex){0x1000u, 0x1000u, 0xffffu};
            tx->vertices[1] = (WgpuTextureVertex){0xe000u, 0x1000u, 0xffffu};
            tx->vertices[2] = (WgpuTextureVertex){0x1000u, 0xe000u, 0xffffu};
        } else {
            /* Projective triangle at the right edge of the viewport. */
            c->flags = 0x2cd1u;
            c->pixel_bytes = 4u;
            c->color_pitch = 2560u;
            c->vertices[0] = (WgpuTriangleVertex){0x2800u, 0x1767u, 0xf4f5u};
            c->vertices[1] = (WgpuTriangleVertex){0x2800u, 0x1773u, 0xf4f1u};
            c->vertices[2] = (WgpuTriangleVertex){0x25f5u, 0x1822u, 0xf530u};
            tx->width = 64u;
            tx->height = 64u;
            tx->pitch = 128u;
            tx->vertices[0] = (WgpuTextureVertex){0xc668u, 0xc8e4u, 0xffacu};
            tx->vertices[1] = (WgpuTextureVertex){0xc927u, 0xc927u, 0xffffu};
            tx->vertices[2] = (WgpuTextureVertex){0xfe00u, 0xfe00u, 0xfa49u};
        }
        memset(fb + GM_COLOR_OFF, 0x22, 480u * c->color_pitch);
        memset(fb + GM_DEPTH_OFF, 0xff, 480u * 1280u);
        memset(fb + GM_TEX_OFF, (m == 2u) ? 0x00 : 0xff, tx->height * tx->pitch);
        ap[0] = 0u;
        ap[4] = 32u;
        ap[5] = (uint32_t)sizeof(cmd);
        ap[6] = 1500u + m;
        ap[7] = WGPU_FLAG_TEXTURE_BATCH;
        memcpy(ap + 8, &cmd, sizeof(cmd));
        if (!wgpu_probe_sync(pc->wgpu, 16u)) { ok = false; break; }
        if (ap[4] != WGPU_SYNC_RESULT_TAG || ap[0] != 1500u + m ||
            w->quarantined || w->faults || w->declined) {
            ok = false;
            break;
        }
        if (m == 0u) {
            uint16_t px = 0;
            memcpy(&px, fb + GM_COLOR_OFF + 24u * 1280u + 24u * 2u, 2);
            if (px != 0x732fu) ok = false;
        } else if (m == 1u) {
            uint32_t px = 0;
            uint16_t zv = 0;
            memcpy(&px, fb + GM_COLOR_OFF + 24u * 2560u + 24u * 4u, 4);
            memcpy(&zv, fb + GM_DEPTH_OFF + 24u * 1280u + 24u * 2u, 2);
            if (px != 0xff72667cu || zv != 0x8000u) ok = false;
        } else if (m == 2u) {
            uint32_t px = 0;
            uint16_t zv = 0;
            memcpy(&px, fb + GM_COLOR_OFF + 24u * 2560u + 24u * 4u, 4);
            memcpy(&zv, fb + GM_DEPTH_OFF + 24u * 1280u + 24u * 2u, 2);
            if (px != 0x22222222u || zv != 0xffffu) ok = false;
            /* Verify alpha-test kill against an already-populated D16=0x8000. */
            memset(fb + GM_DEPTH_OFF, 0x00, 480u * 1280u);
            fb[GM_DEPTH_OFF + 24u * 1280u + 24u * 2u + 1u] = 0x80u;
            ap[0] = 0u;
            ap[4] = 32u;
            ap[5] = (uint32_t)sizeof(cmd);
            ap[6] = 1510u;
            ap[7] = WGPU_FLAG_TEXTURE_BATCH;
            memcpy(ap + 8, &cmd, sizeof(cmd));
            if (!wgpu_probe_sync(pc->wgpu, 16u)) { ok = false; break; }
            memcpy(&zv, fb + GM_DEPTH_OFF + 24u * 1280u + 24u * 2u, 2);
            if (ap[4] != WGPU_SYNC_RESULT_TAG || ap[0] != 1510u ||
                w->quarantined || w->faults || w->declined || zv != 0x8000u)
                ok = false;
        }
    }

    memcpy(fb, backup, GM_BACKUP_BYTES);
    memcpy(ap, ap_backup, ap_need);
    free(ap_backup);
    free(backup);
    if (!ok) {
        bare_render_gm965_attach(NULL, fb);
        (void)i965_window_end(w);
        if (!w->session.pinned) {
            gm965_pc_state.mem = NULL;
            gm965_pc_state.mapped = false;
            free(shadow);
            free(w);
            free(raw);
        }
        return false;
    }
    w->tex_valid_mask = 0;
    w->surf_valid = w->surf_dirty = w->depth_valid = w->depth_dirty = false;
    w->session.state_shadow_valid = false;
    return true;
}
