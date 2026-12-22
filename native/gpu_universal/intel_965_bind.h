/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INTEL_965_BIND_H
#define FENIX86_INTEL_965_BIND_H

#include "intel_965_submit.h"

/* Page-aligned dirty byte spans within dst (relative to dst_phys).
 * When valid on I965_DRAW, i965_sync_draw_pages flushes only the
 * touched regions instead of the entire allocation on every batch. */
typedef struct {
    unsigned color_start, color_end;
    unsigned tex_start, tex_end;
    unsigned z_start, z_end;
    bool valid;
} I965DirtySpan;

static inline bool i965_dirty_span_safe(const I965DirtySpan *d, unsigned dst_bytes)
{
    return d && d->valid &&
           d->color_start <= d->color_end && d->color_end <= dst_bytes &&
           d->tex_start <= d->tex_end && d->tex_end <= dst_bytes &&
           d->z_start <= d->z_end && d->z_end <= dst_bytes;
}

/* Values recorded when the graphics allocator exclusively reserved these
 * ring, state, target span and the engine. Never derive ownership by scanning for a
 * repeated firmware PTE. The owner remains responsible for DMA isolation. */
typedef struct {
    uint32_t previous[3], previous_hws;
    uint32_t pci;
    /* Hand off cached CPU aliases before GTT binding and reclaim them
     * only after the engine has stopped and every mapping is restored.
     * Coherent platforms must also explicitly acknowledge ownership. */
    bool (*transfer)(void *owner, const I965Probe *p, bool to_gpu);
    /* Additional contiguous target pages, explicitly reserved by owner.
     * Each must have the same previous PTE as the first target page. */
    unsigned extra_target_pages;
} I965Reservation;

/* Identity mapped BIOS RAM only. Caller checks CPUID CLFLUSH, 64-byte
 * lines and SSE2, and excludes concurrent CPU access during the lease.
 * HWS uses a separate coherent mapping and is not an aperture alias.
 * External linkage ensures one canonical address across translation units
 * (never compare the address of a static inline helper across TUs). */
bool i965_sync_identity_pages(void *owner, const I965Probe *p, bool to_gpu);

static inline void i965_clflush_range(uintptr_t base, unsigned start, unsigned end, unsigned limit)
{
    if (start >= limit || start >= end) return;
    if (end > limit) end = limit;
    start &= ~63u;
    end = (end + 63u) & ~63u;
    if (end > limit) end = limit;
    for (unsigned i = start; i < end; i += 64u)
        __asm__ volatile ("clflush (%0)" :: "r"(base + i) : "memory");
}

static inline bool i965_sync_draw_pages_ex(void *owner, const I965Probe *p, bool to_gpu,
                                           const I965DirtySpan *dirty, bool skip_ring_src)
{
    if (!p || p->primitive != I965_DRAW || !p->draw || p->draw->v2)
        return i965_sync_identity_pages(owner, p, to_gpu);
    uintptr_t base = (uintptr_t)owner;
    unsigned pages = i965_target_pages(p);
    unsigned dst_bytes = pages * 4096u;
    if (dirty && dirty->valid && dirty->tex_end > dst_bytes)
        dst_bytes = (dirty->tex_end + 4095u) & ~4095u;
    unsigned bytes = dst_bytes + 8192u;
    if (!pages || !base || (base & 4095u) || base > UINTPTR_MAX - (bytes - 1u) ||
        p->ring_phys != base || p->src_phys != base + 4096u || p->dst_phys != base + 8192u)
        return false;
    if (!i965_dirty_span_safe(dirty, dst_bytes))
        return i965_sync_identity_pages(owner, p, to_gpu);
    __asm__ volatile ("mfence" ::: "memory");
    if (to_gpu) {
        /* Flush ring + state page unless caller guarantees UC-only access,
         * then only touched dst regions. */
        if (!skip_ring_src)
            i965_clflush_range(base, 0, 8192u, bytes);
        if (dirty->tex_end > dirty->tex_start)
            i965_clflush_range(base, 8192u + dirty->tex_start, 8192u + dirty->tex_end, bytes);
    }
    if (dirty->color_end > dirty->color_start)
        i965_clflush_range(base, 8192u + dirty->color_start, 8192u + dirty->color_end, bytes);
    if (dirty->z_end > dirty->z_start)
        i965_clflush_range(base, 8192u + dirty->z_start, 8192u + dirty->z_end, bytes);
    __asm__ volatile ("mfence" ::: "memory");
    return true;
}

static inline bool i965_sync_draw_pages(void *owner, const I965Probe *p, bool to_gpu,
                                        const I965DirtySpan *dirty)
{
    return i965_sync_draw_pages_ex(owner, p, to_gpu, dirty, false);
}

static inline bool i965_probe_idle(const volatile uint32_t *r, uint32_t table)
{
    return r[I965_PGETBL_CTL / 4] == table && !r[I965_RING_CONTROL / 4] &&
           !r[I965_RING_START / 4] && !r[I965_RING_HEAD / 4] && !r[I965_RING_TAIL / 4] &&
           !r[I965_EIR / 4] && !r[I965_IPEIR / 4] && !r[I965_PGTBL_ER / 4] &&
           !(r[I965_INSTPM / 4] & 0x28u);
}

static inline uint32_t i965_dma_bits(uint64_t dma)
{
    return (uint32_t)dma | (uint32_t)((dma >> 32) << 4);
}

/* Check both primary scanouts independently, including a plane which is
 * enabled while its connector is dark. Reject unrecognized layouts. */
static inline bool i965_probe_clear_of_planes(const I965Display *d, uint32_t page)
{
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t plane = d->pipe[i].plane;
        if (!(plane & 0x80000000u)) continue;
        unsigned pipe = (plane >> 24) & 3u;
        uint32_t pitch = d->pipe[i].stride;
        if (pipe > 1 || (plane & 0x3c008400u) != 0x18000000u ||
            !pitch || pitch > 16384 || (pitch & 63u))
            return false;
        uint32_t source = d->pipe[pipe].source;
        uint64_t base = (uint64_t)d->pipe[i].surface + d->pipe[i].offset;
        uint64_t end = base + (uint64_t)pitch * ((source & 65535u) + 1u);
        if (((source >> 16) + 1u) * 4 > pitch || end > (UINT64_C(1) << 32) ||
            (page < end && page + 4096ull > base))
            return false;
    }
    return true;
}

/* The DMA addresses have already been granted to this PCI function
 * by the platform. Program only GTTADR, never the backing table in RAM.
 * On uncertain readback, keep every page pinned for platform recovery. */
static inline I965ProbeResult i965_probe_transaction_dirty(const I965Probe *p, const I965ProbeIo *io,
                                                            const I965Reservation *lease, I965ProbeRun *run,
                                                            const I965DirtySpan *dirty)
{
    if (!run) return I965_DECLINED;
    if (run->result != I965_UNTRIED) return run->result;
    run->result = I965_DECLINED;
    if (!p || !io || !lease || !lease->transfer || lease->pci != 0x2a028086u || !io->owns || !io->sync ||
        !io->now_us || !i965_probe_pages(io) || !io->owns(io->owner, p) ||
        !p->sequence || !i965_format_valid(p) ||
        !p->aperture || p->aperture > (256u << 20) || (p->aperture & 4095u))
        return run->result;
    volatile uint32_t *r = io->bar;
    const uint32_t va[] = {p->ring, p->src, p->dst};
    const uint64_t dma[] = {p->ring_phys, p->src_phys, p->dst_phys, p->hws_phys};
    const unsigned pages = i965_target_pages(p);
    const unsigned span = pages * 4096;
    if (pages-1 > lease->extra_target_pages || p->dst >= p->aperture ||
        span > p->aperture - p->dst || p->dst_phys > (UINT64_C(1)<<36) - span ||
        p->ring - p->dst < span || p->src - p->dst < span ||
        p->ring_phys - p->dst_phys < span || p->src_phys - p->dst_phys < span ||
        p->hws_phys - p->dst_phys < span) return run->result;
    uint32_t index[3], pte[3];
    uint64_t previous_hws;
    I965Display display;
    if (!i965_probe_idle(r, p->table) || r[I965_HWS_PGA / 4] != lease->previous_hws ||
        !i965_page_address(lease->previous_hws, true, &previous_hws) ||
        !i965_display_snapshot(lease->pci, r, io->bytes, &display))
        return run->result;
    if (previous_hws - p->dst_phys < span) return run->result;
    for (unsigned i = 0; i < 4; ++i) {
        if (!dma[i] || (dma[i] & 4095u) || dma[i] >> 36 || dma[i] == previous_hws)
            return run->result;
        for (unsigned j = 0; j < i; ++j)
            if (dma[i] == dma[j]) return run->result;
    }
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t off;
        if (!va[i] || (va[i] & 4095u) || va[i] >= p->aperture ||
            !i965_probe_clear_of_planes(&display, va[i]) ||
            !i965_gtt_span(lease->pci, p->table, io->bytes, va[i] >> 12, 1, &off))
            return run->result;
        index[i] = off / 4;
        for (unsigned j = 0; j < i; ++j)
            if (index[i] == index[j]) return run->result;
        if (r[index[i]] != lease->previous[i]) return run->result;
        if (lease->previous[i]) {
            uint64_t old;
            if (!i965_page_address(lease->previous[i], false, &old)) return run->result;
            if (old - p->dst_phys < span) return run->result;
            for (unsigned k = 0; k < 4; ++k)
                if (old == dma[k]) return run->result;
        }
        pte[i] = i965_dma_bits(dma[i]) | 1u;
    }
    uint32_t off;
    if (!i965_gtt_span(lease->pci, p->table, io->bytes, p->dst >> 12, pages, &off))
        return run->result;
    for (unsigned i = 1; i < pages; ++i)
        if (!i965_probe_clear_of_planes(&display, p->dst + i*4096) ||
            r[index[2]+i] != lease->previous[2]) return run->result;
    if (!io->owns(io->owner, p) || !i965_probe_idle(r, p->table)) return run->result;
    run->pinned = true;
    run->result = I965_RUNNING;
    if (dirty && dirty->valid && lease->transfer == i965_sync_identity_pages) {
        if (!i965_sync_draw_pages(io->owner, p, true, dirty)) return run->result = I965_FAULT;
    } else if (!lease->transfer(io->owner, p, true)) {
        return run->result = I965_FAULT;
    }
    if (!io->owns(io->owner, p) || !i965_probe_idle(r, p->table))
        return run->result = I965_FAULT;
    for (unsigned i = 0; i < 3; ++i) {
        if (r[index[i]] != lease->previous[i]) return run->result = I965_FAULT;
        r[index[i]] = pte[i];
        if (r[index[i]] != pte[i]) return run->result = I965_FAULT;
    }
    for (unsigned i = 1; i < pages; ++i) {
        uint32_t value = i965_dma_bits(p->dst_phys + i*4096) | 1u;
        if (r[index[2]+i] != lease->previous[2]) return run->result = I965_FAULT;
        r[index[2]+i] = value;
        if (r[index[2]+i] != value) return run->result = I965_FAULT;
    }
    if (r[I965_HWS_PGA / 4] != lease->previous_hws) return run->result = I965_FAULT;
    r[I965_HWS_PGA / 4] = i965_dma_bits(p->hws_phys);
    io->sync(io->owner);
    if (!i965_probe_mappings(p, r, io->bytes)) return run->result = I965_FAULT;

    I965ProbeRun engine = {0};
    I965ProbeResult result = i965_probe_submit(p, io, &engine);
    run->submitted = engine.submitted;
    run->completed = engine.completed;
    if (result == I965_TIMEOUT || result == I965_FAULT) return run->result = result;
    if (!io->owns(io->owner, p) || !i965_probe_idle(r, p->table))
        return run->result = I965_FAULT;
    r[I965_HWS_PGA / 4] = lease->previous_hws;
    if (r[I965_HWS_PGA / 4] != lease->previous_hws) return run->result = I965_FAULT;
    for (unsigned i = pages; i-- > 1;) {
        if (r[index[2]+i] != (i965_dma_bits(p->dst_phys + i*4096) | 1u))
            return run->result = I965_FAULT;
        r[index[2]+i] = lease->previous[2];
        if (r[index[2]+i] != lease->previous[2]) return run->result = I965_FAULT;
    }
    for (unsigned i = 3; i-- > 0;) {
        if (r[index[i]] != pte[i]) return run->result = I965_FAULT;
        r[index[i]] = lease->previous[i];
        if (r[index[i]] != lease->previous[i]) return run->result = I965_FAULT;
    }
    io->sync(io->owner);
    if (!i965_probe_idle(r, p->table) || r[I965_HWS_PGA / 4] != lease->previous_hws)
        return run->result = I965_FAULT;
    for (unsigned i = 0; i < 3; ++i)
        if (r[index[i]] != lease->previous[i]) return run->result = I965_FAULT;
    for (unsigned i = 1; i < pages; ++i)
        if (r[index[2]+i] != lease->previous[2]) return run->result = I965_FAULT;
    if (dirty && dirty->valid && lease->transfer == i965_sync_identity_pages) {
        if (!i965_sync_draw_pages(io->owner, p, false, dirty)) return run->result = I965_FAULT;
    } else if (!lease->transfer(io->owner, p, false)) {
        return run->result = I965_FAULT;
    }
    run->pinned = false;
    return run->result = result;
}

static inline I965ProbeResult i965_probe_transaction(const I965Probe *p, const I965ProbeIo *io,
                                                      const I965Reservation *lease, I965ProbeRun *run)
{
    return i965_probe_transaction_dirty(p, io, lease, run, NULL);
}

/* Persistent GGTT session for repeated I965_DRAW batches.
 * Performs display snapshot, plane checks, GGTT binding and HWS programming
 * once on begin, then executes batches without per-draw bind/unbind or
 * redundant PTE readback loops. Any fault or timeout leaves pages pinned. */
typedef struct {
    uint32_t index[3], pte[3];
    unsigned bound_pages;
    uint32_t table, ring, src, dst, aperture;
    uint64_t ring_phys, src_phys, dst_phys, hws_phys;
    uint32_t ring_tail;
    bool ring_running;
    bool active, pinned, faulted;
    uint32_t err_stage; /* 0 = ok; non-zero = exact failure point in begin/draw/end */
    bool state_shadow_valid;
    bool profile;
    bool uc_only_ring_src;
    uint32_t *state_shadow; /* optional caller-provided 1024-dword WB shadow (0 B .bss) */
    unsigned pipe_depth;     /* 0/1 = legacy sync; 2..4 = async pipelined */
    uint32_t pipe_src_off;   /* 4 KB-aligned offset within dst for src[1..pipe_depth-1] */
    uint32_t *pipe_shadows;  /* optional caller-provided pipe_depth * 1024 WB shadows */
    uint32_t pipe_seq[4], pipe_tail[4];
    bool pipe_active[4];
    uint8_t pipe_shadow_valid;
    unsigned pipe_next, pipe_inflight;
    uint32_t pipe_last_seq;
    uint64_t pipe_drains;
    uint64_t us_prep_uc, us_wait_hw, src_uc_dwords;
} I965Session;

static inline bool i965_seq_reached(uint32_t cur, uint32_t target)
{
    return (int32_t)(cur - target) >= 0;
}

static inline bool i965_session_wait_slot(I965Session *sess, const I965ProbeIo *io,
                                          unsigned slot, unsigned *completed_out)
{
    if (!sess || slot >= 4u || !sess->pipe_active[slot]) return true;
    if (!sess->active || !sess->pinned || sess->faulted || !io || !io->now_us || !i965_probe_pages(io)) {
        if (sess) { sess->faulted = true; sess->err_stage = 28; }
        return false;
    }
    volatile uint32_t *r = io->bar;
    const bool prof = sess->profile;
    const uint64_t start = io->now_us(io->owner);
    const uint32_t target = sess->pipe_seq[slot];
    for (unsigned i = 0; i < 1000000; ++i) {
        if ((i & 63u) == 0u) {
            if (r[I965_RING_TAIL / 4] != sess->ring_tail || r[I965_RING_START / 4] != sess->ring ||
                r[I965_RING_CONTROL / 4] != 1u || r[I965_PGTBL_ER / 4] || r[I965_EIR / 4] ||
                r[I965_IPEIR / 4] || r[I965_PGETBL_CTL / 4] != sess->table) {
                sess->faulted = true;
                sess->state_shadow_valid = false;
                sess->pipe_shadow_valid = 0;
                sess->err_stage = 27;
                return false;
            }
            if (io->now_us(io->owner) - start >= 100000u) break;
        }
        if (i965_seq_reached(io->hws[I965_PROBE_INDEX], target) &&
            r[I965_RING_HEAD / 4] >= sess->pipe_tail[slot]) {
            if (r[I965_RING_TAIL / 4] != sess->ring_tail || r[I965_RING_START / 4] != sess->ring ||
                r[I965_RING_CONTROL / 4] != 1u || r[I965_PGTBL_ER / 4] || r[I965_EIR / 4] ||
                r[I965_IPEIR / 4] || r[I965_PGETBL_CTL / 4] != sess->table) {
                sess->faulted = true;
                sess->state_shadow_valid = false;
                sess->pipe_shadow_valid = 0;
                sess->err_stage = 28;
                return false;
            }
            sess->pipe_active[slot] = false;
            if (sess->pipe_inflight) sess->pipe_inflight--;
            if (completed_out) (*completed_out)++;
            if (prof) sess->us_wait_hw += io->now_us(io->owner) - start;
            return true;
        }
    }
    sess->faulted = true;
    sess->state_shadow_valid = false;
    sess->pipe_shadow_valid = 0;
    sess->err_stage = 31;
    return false;
}

static inline bool i965_session_drain(I965Session *sess, const I965ProbeIo *io,
                                      const I965Reservation *lease, unsigned *completed_out)
{
    if (!sess || !sess->pipe_inflight) return true;
    if (!sess->active || !sess->pinned || sess->faulted || !io || !lease ||
        !io->now_us || !i965_probe_pages(io)) {
        sess->faulted = true;
        sess->err_stage = 28;
        return false;
    }
    volatile uint32_t *r = io->bar;
    const bool prof = sess->profile;
    const uint64_t start = io->now_us(io->owner);
    for (unsigned i = 0; i < 1000000; ++i) {
        if ((i & 63u) == 0u) {
            if (r[I965_RING_TAIL / 4] != sess->ring_tail || r[I965_RING_START / 4] != sess->ring ||
                r[I965_RING_CONTROL / 4] != 1u || r[I965_PGTBL_ER / 4] || r[I965_EIR / 4] ||
                r[I965_IPEIR / 4] || r[I965_PGETBL_CTL / 4] != sess->table) {
                sess->faulted = true;
                sess->state_shadow_valid = false;
                sess->pipe_shadow_valid = 0;
                sess->err_stage = 27;
                return false;
            }
            if (io->now_us(io->owner) - start >= 100000u) break;
        }
        if (i965_seq_reached(io->hws[I965_PROBE_INDEX], sess->pipe_last_seq) &&
            r[I965_RING_HEAD / 4] == sess->ring_tail) {
            if (r[I965_RING_TAIL / 4] != sess->ring_tail || r[I965_RING_START / 4] != sess->ring ||
                r[I965_RING_CONTROL / 4] != 1u || r[I965_PGTBL_ER / 4] || r[I965_EIR / 4] ||
                r[I965_IPEIR / 4] || r[I965_PGETBL_CTL / 4] != sess->table) {
                sess->faulted = true;
                sess->state_shadow_valid = false;
                sess->pipe_shadow_valid = 0;
                sess->err_stage = 28;
                return false;
            }
            for (unsigned s = 0; s < 4u; ++s) sess->pipe_active[s] = false;
            if (completed_out) *completed_out += sess->pipe_inflight;
            sess->pipe_inflight = 0;
            sess->pipe_drains++;
            if (prof) sess->us_wait_hw += io->now_us(io->owner) - start;
            return true;
        }
    }
    sess->faulted = true;
    sess->state_shadow_valid = false;
    sess->pipe_shadow_valid = 0;
    sess->err_stage = 31;
    return false;
}

static inline bool i965_session_ring_idle(const volatile uint32_t *r, const I965Session *sess)
{
    return r[I965_PGETBL_CTL / 4] == sess->table &&
           r[I965_RING_CONTROL / 4] == 1u &&
           r[I965_RING_START / 4] == sess->ring &&
           r[I965_RING_HEAD / 4] == sess->ring_tail &&
           r[I965_RING_TAIL / 4] == sess->ring_tail &&
           !r[I965_EIR / 4] && !r[I965_IPEIR / 4] && !r[I965_PGTBL_ER / 4] &&
           !(r[I965_INSTPM / 4] & 0x28u);
}

static inline bool i965_session_begin(I965Session *sess, const I965Probe *p,
                                      const I965ProbeIo *io, const I965Reservation *lease,
                                      unsigned pages)
{
    if (!sess) return false;
    if (sess->active || sess->pinned || sess->faulted) { sess->err_stage = 1; return false; }
    if (!p || !io || !lease || !lease->transfer || lease->pci != 0x2a028086u ||
        !io->owns || !io->sync || !io->now_us || !i965_probe_pages(io) ||
        !pages || pages > I965_MAX_TARGET_PAGES || pages - 1u > lease->extra_target_pages ||
        !p->aperture || p->aperture > (256u << 20) || (p->aperture & 4095u))
        { sess->err_stage = 2; return false; }
    volatile uint32_t *r = io->bar;
    const uint32_t va[] = {p->ring, p->src, p->dst};
    const uint64_t dma[] = {p->ring_phys, p->src_phys, p->dst_phys, p->hws_phys};
    const unsigned span = pages * 4096u;
    if (p->dst >= p->aperture || span > p->aperture - p->dst ||
        p->dst_phys > (UINT64_C(1) << 36) - span ||
        p->ring - p->dst < span || p->src - p->dst < span ||
        p->ring_phys - p->dst_phys < span || p->src_phys - p->dst_phys < span ||
        p->hws_phys - p->dst_phys < span)
        { sess->err_stage = 3; return false; }
    uint64_t previous_hws;
    I965Display display;
    if (!i965_probe_idle(r, p->table) || r[I965_HWS_PGA / 4] != lease->previous_hws ||
        !i965_page_address(lease->previous_hws, true, &previous_hws) ||
        !i965_display_snapshot(lease->pci, r, io->bytes, &display))
        { sess->err_stage = 4; return false; }
    if (previous_hws - p->dst_phys < span)
        { sess->err_stage = 5; return false; }
    for (unsigned i = 0; i < 4; ++i) {
        if (!dma[i] || (dma[i] & 4095u) || (dma[i] >> 36) || dma[i] == previous_hws)
            { sess->err_stage = 6; return false; }
        for (unsigned j = 0; j < i; ++j)
            if (dma[i] == dma[j]) { sess->err_stage = 6; return false; }
    }
    uint32_t index[3], pte[3];
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t off;
        if (!va[i] || (va[i] & 4095u) || va[i] >= p->aperture ||
            !i965_probe_clear_of_planes(&display, va[i]) ||
            !i965_gtt_span(lease->pci, p->table, io->bytes, va[i] >> 12, 1, &off))
            { sess->err_stage = 7; return false; }
        index[i] = off / 4;
        for (unsigned j = 0; j < i; ++j)
            if (index[i] == index[j]) { sess->err_stage = 7; return false; }
        if (r[index[i]] != lease->previous[i]) { sess->err_stage = 8; return false; }
        if (lease->previous[i]) {
            uint64_t old;
            if (!i965_page_address(lease->previous[i], false, &old)) { sess->err_stage = 9; return false; }
            if (old - p->dst_phys < span) { sess->err_stage = 9; return false; }
            for (unsigned k = 0; k < 4; ++k)
                if (old == dma[k]) { sess->err_stage = 9; return false; }
        }
        pte[i] = i965_dma_bits(dma[i]) | 1u;
    }
    uint32_t off;
    if (!i965_gtt_span(lease->pci, p->table, io->bytes, p->dst >> 12, pages, &off))
        { sess->err_stage = 10; return false; }
    for (unsigned i = 1; i < pages; ++i)
        if (!i965_probe_clear_of_planes(&display, p->dst + i * 4096u) ||
            r[index[2] + i] != lease->previous[2])
            { sess->err_stage = 11; return false; }
    if (!i965_probe_idle(r, p->table))
        { sess->err_stage = 12; return false; }
    sess->pinned = true;
    /* Flush cached CPU aliases before binding GGTT & calling io->sync()
     * (matches i965_probe_transaction_dirty ordering for platform checks). */
    if (!lease->transfer(io->owner, p, true)) { sess->faulted = true; sess->err_stage = 13; return false; }
    if (lease->transfer == i965_sync_identity_pages && io->owner) {
        uintptr_t base = (uintptr_t)io->owner;
        unsigned total = 8192u + pages * 4096u;
        if (!(base & 4095u) && base <= UINTPTR_MAX - (total - 1u) &&
            p->ring_phys == base && p->src_phys == base + 4096u && p->dst_phys == base + 8192u) {
            __asm__ volatile ("mfence" ::: "memory");
            i965_clflush_range(base, 0u, total, total);
            __asm__ volatile ("mfence" ::: "memory");
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (r[index[i]] != lease->previous[i]) { sess->faulted = true; sess->err_stage = 14; return false; }
        r[index[i]] = pte[i];
        if (r[index[i]] != pte[i]) { sess->faulted = true; sess->err_stage = 14; return false; }
    }
    for (unsigned i = 1; i < pages; ++i) {
        uint32_t value = i965_dma_bits(p->dst_phys + i * 4096u) | 1u;
        if (r[index[2] + i] != lease->previous[2]) { sess->faulted = true; sess->err_stage = 15; return false; }
        r[index[2] + i] = value;
        if (r[index[2] + i] != value) { sess->faulted = true; sess->err_stage = 15; return false; }
    }
    if (r[I965_HWS_PGA / 4] != lease->previous_hws) { sess->faulted = true; sess->err_stage = 16; return false; }
    uint32_t new_hws = i965_dma_bits(p->hws_phys);
    r[I965_HWS_PGA / 4] = new_hws;
    io->sync(io->owner);
    if (r[I965_HWS_PGA / 4] != new_hws || !i965_probe_idle(r, p->table)) {
        sess->faulted = true;
        sess->err_stage = 17;
        return false;
    }
    for (unsigned i = 0; i < 3; ++i) {
        sess->index[i] = index[i];
        sess->pte[i] = pte[i];
    }
    sess->bound_pages = pages;
    sess->table = p->table;
    sess->ring = p->ring;
    sess->src = p->src;
    sess->dst = p->dst;
    sess->aperture = p->aperture;
    sess->ring_phys = p->ring_phys;
    sess->src_phys = p->src_phys;
    sess->dst_phys = p->dst_phys;
    sess->hws_phys = p->hws_phys;
    /* Start the 4 KB circular ring once for the entire session. */
    r[I965_RING_START / 4] = p->ring;
    if (r[I965_RING_START / 4] != p->ring || r[I965_RING_HEAD / 4] || r[I965_RING_TAIL / 4]) {
        sess->faulted = true;
        sess->err_stage = 18;
        return false;
    }
    r[I965_RING_CONTROL / 4] = 1;
    if (r[I965_RING_CONTROL / 4] != 1) {
        sess->faulted = true;
        sess->err_stage = 18;
        return false;
    }
    sess->ring_tail = 0;
    sess->ring_running = true;
    sess->state_shadow_valid = false;
    sess->pipe_shadow_valid = 0;
    for (unsigned s = 0; s < 4u; ++s) sess->pipe_active[s] = false;
    sess->pipe_next = 0;
    sess->pipe_inflight = 0;
    sess->pipe_last_seq = 0;
    sess->pipe_drains = 0;
    io->hws[I965_PROBE_INDEX] = 0;
    sess->err_stage = 0;
    sess->active = true;
    return true;
}

static inline I965ProbeResult i965_session_draw(I965Session *sess, const I965Probe *p,
                                                const I965ProbeIo *io, const I965Reservation *lease,
                                                const I965DirtySpan *dirty, I965ProbeRun *run)
{
    if (!run) return I965_DECLINED;
    if (run->result != I965_UNTRIED) return run->result;
    run->result = I965_DECLINED;
    if (!sess) return run->result;
    if (!sess->active || !sess->pinned || sess->faulted) { sess->err_stage = 20; return run->result; }
    if (!p || !io || !lease || !lease->transfer || !io->owns || !io->sync || !io->now_us ||
        p->primitive != I965_DRAW || !i965_probe_pages(io) || !io->owns(io->owner, p))
        { sess->err_stage = 21; return run->result; }
    unsigned pages = i965_target_pages(p);
    if (!pages || pages > sess->bound_pages ||
        p->table != sess->table || p->ring != sess->ring || p->src != sess->src ||
        p->dst != sess->dst || p->aperture != sess->aperture ||
        p->ring_phys != sess->ring_phys || p->src_phys != sess->src_phys ||
        p->dst_phys != sess->dst_phys || p->hws_phys != sess->hws_phys)
        { sess->err_stage = 22; return run->result; }
    volatile uint32_t *r = io->bar;
    const bool piped = sess->pipe_depth >= 2u;
    if (piped) {
        const unsigned span_bytes = sess->bound_pages * 4096u;
        const unsigned extra_src = (sess->pipe_depth - 1u) * 4096u;
        if (sess->pipe_depth > 4u || (sess->pipe_src_off & 4095u) ||
            sess->pipe_src_off < pages * 4096u || sess->pipe_src_off > span_bytes ||
            extra_src > span_bytes - sess->pipe_src_off)
            { sess->err_stage = 22; return run->result; }
        if (p->draw && p->draw->tex_offset) {
            unsigned tw = p->draw->list->texture.width, th = p->draw->list->texture.height;
            unsigned tbytes = tw * th * 2u;
            unsigned toff = p->draw->tex_offset;
            if ((toff & 4095u) || toff > span_bytes || tbytes > span_bytes - toff ||
                (toff < sess->pipe_src_off + extra_src && toff + tbytes > sess->pipe_src_off))
                { sess->err_stage = 22; return run->result; }
        }
        if (!sess->ring_running || r[I965_PGETBL_CTL / 4] != sess->table ||
            r[I965_RING_CONTROL / 4] != 1u || r[I965_RING_START / 4] != sess->ring ||
            r[I965_RING_TAIL / 4] != sess->ring_tail ||
            r[I965_EIR / 4] || r[I965_IPEIR / 4] || r[I965_PGTBL_ER / 4] ||
            (r[I965_INSTPM / 4] & 0x28u) || !i965_format_valid(p))
            { sess->err_stage = 23; return run->result; }
    } else if (!sess->ring_running || !i965_session_ring_idle(r, sess) || !i965_format_valid(p)) {
        sess->err_stage = 23;
        return run->result;
    }
    const uint32_t cmd_bytes = i965_tail(p);
    const uint32_t cmd_dwords = cmd_bytes / 4u;
    if (!cmd_bytes || (cmd_bytes & 7u) || cmd_dwords > 256u || cmd_bytes >= 4096u)
        { sess->err_stage = 23; return run->result; }
    run->pinned = true;
    const bool prof = sess->profile && io->now_us != NULL;
    const uint64_t t_prep0 = prof ? io->now_us(io->owner) : 0;
    unsigned slot = 0;
    if (piped) {
        slot = sess->pipe_next;
        if (sess->pipe_active[slot]) {
            if (!i965_session_wait_slot(sess, io, slot, &run->completed))
                return run->result = (sess->err_stage == 31 ? I965_TIMEOUT : I965_FAULT);
        }
    }
    /* Flush dirty WB cache lines (e.g. ring/src aliases) strictly BEFORE
     * writing commands via the UC aperture. */
    if (dirty && dirty->valid && lease->transfer == i965_sync_identity_pages) {
        if (!i965_sync_draw_pages_ex(io->owner, p, true, dirty, sess->uc_only_ring_src)) {
            sess->faulted = true;
            sess->state_shadow_valid = false;
            sess->pipe_shadow_valid = 0;
            sess->err_stage = 24;
            return run->result = I965_FAULT;
        }
    } else if (!lease->transfer(io->owner, p, true)) {
        sess->faulted = true;
        sess->state_shadow_valid = false;
        sess->pipe_shadow_valid = 0;
        sess->err_stage = 24;
        return run->result = I965_FAULT;
    }
    I965Probe p_slot = *p;
    volatile uint32_t *slot_src_ptr = io->src;
    if (piped && slot > 0u) {
        const uint32_t off = sess->pipe_src_off + (slot - 1u) * 4096u;
        p_slot.src = p->dst + off;
        slot_src_ptr = io->dst + off / 4u;
        /* Flush any dirty WB lines for this slot strictly BEFORE writing
         * state via the UC aperture. */
        if (!sess->uc_only_ring_src && lease->transfer == i965_sync_identity_pages && io->owner) {
            uintptr_t base = (uintptr_t)io->owner;
            unsigned s0 = 8192u + off;
            __asm__ volatile ("mfence" ::: "memory");
            i965_clflush_range(base, s0, s0 + 4096u, 8192u + sess->bound_pages * 4096u);
            __asm__ volatile ("mfence" ::: "memory");
        }
    }
    uint32_t cmd_buf[1024];
    uint32_t state_buf[1024];
    if (!i965_probe_prepare_commands_ex(&p_slot, cmd_buf, state_buf, io->dst, io->hws, !piped)) {
        sess->faulted = true;
        sess->state_shadow_valid = false;
        sess->pipe_shadow_valid = 0;
        sess->err_stage = 23;
        return run->result = I965_FAULT;
    }
    /* Diff-write only changed state dwords from WB shadow into UC slot_src_ptr. */
    uint64_t uc_written = 0;
    if (piped && sess->pipe_shadows) {
        uint32_t *sh = sess->pipe_shadows + slot * 1024u;
        uint8_t bit = (uint8_t)(1u << slot);
        if (!(sess->pipe_shadow_valid & bit)) {
            for (unsigned k = 0; k < 1024u; ++k) {
                slot_src_ptr[k] = state_buf[k];
                sh[k] = state_buf[k];
            }
            uc_written = 1024u;
            sess->pipe_shadow_valid |= bit;
        } else {
            for (unsigned k = 0; k < 1024u; ++k) {
                uint32_t val = state_buf[k];
                if (val != sh[k]) {
                    slot_src_ptr[k] = val;
                    sh[k] = val;
                    ++uc_written;
                }
            }
        }
    } else if (piped && slot > 0u) {
        for (unsigned k = 0; k < 1024u; ++k)
            slot_src_ptr[k] = state_buf[k];
        uc_written = 1024u;
    } else if (!sess->state_shadow) {
        for (unsigned k = 0; k < 1024u; ++k)
            slot_src_ptr[k] = state_buf[k];
        uc_written = 1024u;
        sess->state_shadow_valid = false;
    } else if (!sess->state_shadow_valid) {
        for (unsigned k = 0; k < 1024u; ++k) {
            slot_src_ptr[k] = state_buf[k];
            sess->state_shadow[k] = state_buf[k];
        }
        uc_written = 1024u;
        sess->state_shadow_valid = true;
    } else {
        for (unsigned k = 0; k < 1024u; ++k) {
            uint32_t val = state_buf[k];
            if (val != sess->state_shadow[k]) {
                slot_src_ptr[k] = val;
                sess->state_shadow[k] = val;
                ++uc_written;
            }
        }
    }
    if (prof) sess->src_uc_dwords += uc_written;
    /* Append position-independent commands to the 4 KB ring.
     * When the end is reached, rewind cleanly while idle instead of relying
     * on hardware MI_NOOP wrap. */
    uint32_t pos = sess->ring_tail;
    if (pos + cmd_bytes + 8u > 4096u) {
        if (piped && sess->pipe_inflight) {
            if (!i965_session_drain(sess, io, lease, &run->completed))
                return run->result = (sess->err_stage == 31 ? I965_TIMEOUT : I965_FAULT);
        }
        if (!i965_session_ring_idle(r, sess)) {
            sess->faulted = true;
            sess->state_shadow_valid = false;
            sess->pipe_shadow_valid = 0;
            sess->err_stage = 25;
            return run->result = I965_FAULT;
        }
        r[I965_RING_CONTROL / 4] = 0;
        if (r[I965_RING_CONTROL / 4]) {
            sess->faulted = true;
            sess->state_shadow_valid = false;
            sess->pipe_shadow_valid = 0;
            sess->err_stage = 25;
            return run->result = I965_FAULT;
        }
        r[I965_RING_TAIL / 4] = 0;
        r[I965_RING_START / 4] = 0;
        io->sync(io->owner);
        if (!i965_probe_idle(r, sess->table)) {
            sess->faulted = true;
            sess->state_shadow_valid = false;
            sess->pipe_shadow_valid = 0;
            sess->err_stage = 25;
            return run->result = I965_FAULT;
        }
        r[I965_RING_START / 4] = sess->ring;
        if (r[I965_RING_START / 4] != sess->ring || r[I965_RING_HEAD / 4] || r[I965_RING_TAIL / 4]) {
            sess->faulted = true;
            sess->state_shadow_valid = false;
            sess->pipe_shadow_valid = 0;
            sess->err_stage = 25;
            return run->result = I965_FAULT;
        }
        r[I965_RING_CONTROL / 4] = 1;
        if (r[I965_RING_CONTROL / 4] != 1u) {
            sess->faulted = true;
            sess->state_shadow_valid = false;
            sess->pipe_shadow_valid = 0;
            sess->err_stage = 25;
            return run->result = I965_FAULT;
        }
        sess->ring_tail = 0u;
        pos = 0u;
    }
    for (unsigned k = 0; k < cmd_dwords; ++k)
        io->ring[pos / 4u + k] = cmd_buf[k];
    const uint32_t new_tail = pos + cmd_bytes;
    io->sync(io->owner);
    if ((!piped && (io->hws[I965_PROBE_INDEX] || r[I965_RING_HEAD / 4] != sess->ring_tail)) ||
        r[I965_RING_CONTROL / 4] != 1u ||
        r[I965_RING_START / 4] != sess->ring ||
        r[I965_RING_TAIL / 4] != sess->ring_tail) {
        sess->faulted = true;
        sess->state_shadow_valid = false;
        sess->pipe_shadow_valid = 0;
        sess->err_stage = 25;
        return run->result = I965_FAULT;
    }
    run->result = I965_RUNNING;
    const uint64_t start = io->now_us(io->owner);
    if (prof) sess->us_prep_uc += start - t_prep0;
    r[I965_RING_TAIL / 4] = new_tail;
    run->submitted++;
    if (piped) {
        sess->ring_tail = new_tail;
        sess->pipe_seq[slot] = p->sequence;
        sess->pipe_tail[slot] = new_tail;
        sess->pipe_active[slot] = true;
        sess->pipe_inflight++;
        sess->pipe_last_seq = p->sequence;
        sess->pipe_next = (slot + 1u) % sess->pipe_depth;
        sess->err_stage = 0;
        return run->result = I965_COMPLETED;
    }
    for (unsigned i = 0; i < 1000000; ++i) {
        if ((i & 63u) == 0u) {
            if (r[I965_RING_TAIL / 4] != new_tail || r[I965_RING_START / 4] != sess->ring ||
                r[I965_RING_CONTROL / 4] != 1u || r[I965_PGTBL_ER / 4] || r[I965_EIR / 4] ||
                r[I965_IPEIR / 4] || r[I965_PGETBL_CTL / 4] != sess->table) {
                sess->faulted = true;
                sess->state_shadow_valid = false;
                sess->err_stage = 27;
                return run->result = I965_FAULT;
            }
            if (io->now_us(io->owner) - start >= 100000u) break;
        }
        if (io->hws[I965_PROBE_INDEX] == p->sequence && r[I965_RING_HEAD / 4] == new_tail) {
            if (r[I965_RING_TAIL / 4] != new_tail || r[I965_RING_START / 4] != sess->ring ||
                r[I965_RING_CONTROL / 4] != 1u || r[I965_PGTBL_ER / 4] || r[I965_EIR / 4] ||
                r[I965_IPEIR / 4] || r[I965_PGETBL_CTL / 4] != sess->table) {
                sess->faulted = true;
                sess->state_shadow_valid = false;
                sess->err_stage = 28;
                return run->result = I965_FAULT;
            }
            run->completed++;
            sess->ring_tail = new_tail;
            if (dirty && dirty->valid && lease->transfer == i965_sync_identity_pages) {
                if (!i965_sync_draw_pages(io->owner, p, false, dirty)) {
                    sess->faulted = true;
                    sess->state_shadow_valid = false;
                    sess->err_stage = 30;
                    return run->result = I965_FAULT;
                }
            } else if (!lease->transfer(io->owner, p, false)) {
                sess->faulted = true;
                sess->state_shadow_valid = false;
                sess->err_stage = 30;
                return run->result = I965_FAULT;
            }
            if (prof) sess->us_wait_hw += io->now_us(io->owner) - start;
            sess->err_stage = 0;
            return run->result = I965_COMPLETED;
        }
    }
    sess->faulted = true;
    sess->state_shadow_valid = false;
    sess->err_stage = 31;
    return run->result = I965_TIMEOUT;
}

static inline bool i965_session_end(I965Session *sess, const I965ProbeIo *io,
                                    const I965Reservation *lease)
{
    if (!sess || !sess->pinned) return true;
    if (sess->faulted || !io || !lease || !i965_probe_pages(io)) return false;
    volatile uint32_t *r = io->bar;
    if (sess->pipe_inflight && !i965_session_drain(sess, io, lease, NULL))
        return false;
    if (sess->ring_running) {
        if (!i965_session_ring_idle(r, sess)) {
            sess->faulted = true;
            sess->err_stage = 40;
            return false;
        }
        r[I965_RING_CONTROL / 4] = 0;
        if (r[I965_RING_CONTROL / 4]) {
            sess->faulted = true;
            sess->err_stage = 40;
            return false;
        }
        r[I965_RING_TAIL / 4] = 0;
        r[I965_RING_START / 4] = 0;
        io->sync(io->owner);
        sess->ring_running = false;
        sess->ring_tail = 0;
    }
    if (!i965_probe_idle(r, sess->table)) {
        sess->faulted = true;
        sess->err_stage = 40;
        return false;
    }
    r[I965_HWS_PGA / 4] = lease->previous_hws;
    if (r[I965_HWS_PGA / 4] != lease->previous_hws) {
        sess->faulted = true;
        sess->err_stage = 41;
        return false;
    }
    for (unsigned i = sess->bound_pages; i-- > 1;) {
        uint32_t expected = i965_dma_bits(sess->dst_phys + i * 4096u) | 1u;
        if (r[sess->index[2] + i] != expected) { sess->faulted = true; sess->err_stage = 42; return false; }
        r[sess->index[2] + i] = lease->previous[2];
        if (r[sess->index[2] + i] != lease->previous[2]) { sess->faulted = true; sess->err_stage = 42; return false; }
    }
    for (unsigned i = 3; i-- > 0;) {
        if (r[sess->index[i]] != sess->pte[i]) { sess->faulted = true; sess->err_stage = 43; return false; }
        r[sess->index[i]] = lease->previous[i];
        if (r[sess->index[i]] != lease->previous[i]) { sess->faulted = true; sess->err_stage = 43; return false; }
    }
    io->sync(io->owner);
    if (!i965_probe_idle(r, sess->table) || r[I965_HWS_PGA / 4] != lease->previous_hws) {
        sess->faulted = true;
        sess->err_stage = 44;
        return false;
    }
    for (unsigned i = 0; i < 3; ++i)
        if (r[sess->index[i]] != lease->previous[i]) { sess->faulted = true; sess->err_stage = 45; return false; }
    for (unsigned i = 1; i < sess->bound_pages; ++i)
        if (r[sess->index[2] + i] != lease->previous[2]) { sess->faulted = true; sess->err_stage = 45; return false; }
    sess->active = false;
    sess->pinned = false;
    sess->state_shadow_valid = false;
    sess->pipe_shadow_valid = 0;
    sess->err_stage = 0;
    return true;
}
#endif
