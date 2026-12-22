/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INTEL_965_WINDOW_H
#define FENIX86_INTEL_965_WINDOW_H
#include "intel_965_bind.h"

/* Single producer. The platform owns the private allocation and all
 * mappings until shutdown. A failed transfer quarantines that allocation
 * even if the guest immediately submits another draw. */
typedef struct I965Window {
    I965Probe plan;
    I965ProbeIo io;
    I965Reservation lease;
    uint8_t *target;
    unsigned capacity;
    unsigned submitted, completed, draws, declined, faults;
    bool busy, quarantined;
    bool persistent;
    bool profile;
    bool lazy_surface;
    bool uc_only_ring_src;
    unsigned pipe_depth;
    uint32_t pipe_src_off;
    uint32_t pipe_tex_base;
    unsigned pipe_tex_slots;
    uint32_t tex_off_meta[4], tex_w[4], tex_h[4], tex_pitch[4];
    uint8_t tex_valid_mask;
    uint8_t pipe_tex_owner[4];
    uint64_t tex_hits, tex_misses;
    bool surf_valid, surf_dirty, depth_valid, depth_dirty;
    uint8_t *cached_lfb;
    uint32_t surf_offset, surf_width, surf_height, surf_pitch, surf_bpp;
    uint32_t depth_offset, depth_pitch, depth_base;
    unsigned dirty_left, dirty_top, dirty_right, dirty_bottom;
    unsigned z_dirty_left, z_dirty_top, z_dirty_right, z_dirty_bottom;
    unsigned flushes;
    uint64_t us_copy_in, us_gpu_sync, us_copy_out, bytes_tex_in;
    I965Session session;
} I965Window;

static inline bool i965_window_flush(I965Window *w)
{
    if (!w) return true;
    if (w->quarantined) return false;
    if (w->session.pipe_inflight) {
        unsigned drained = 0;
        if (!i965_session_drain(&w->session, &w->io, &w->lease, &drained)) {
            w->quarantined = true;
            w->surf_valid = w->surf_dirty = w->depth_valid = w->depth_dirty = false;
            w->tex_valid_mask = 0;
            for (unsigned j = 0; j < 4u; ++j) w->pipe_tex_owner[j] = 0xffu;
            w->faults++;
            return false;
        }
        w->completed += drained;
        for (unsigned j = 0; j < 4u; ++j) w->pipe_tex_owner[j] = 0xffu;
    }
    if (!w->surf_valid || (!w->surf_dirty && !w->depth_dirty))
        return true;
    if (!w->cached_lfb || !w->target)
        return false;
    unsigned dst_bytes = w->capacity & ~4095u;
    if (w->surf_dirty && w->dirty_bottom > w->dirty_top && w->dirty_right > w->dirty_left) {
        if (w->lease.transfer == i965_sync_identity_pages && w->io.owner) {
            uintptr_t base = (uintptr_t)w->io.owner;
            unsigned c0 = (w->dirty_top * w->surf_pitch) & ~4095u;
            unsigned c1 = (w->dirty_bottom * w->surf_pitch + 4095u) & ~4095u;
            if (c1 > dst_bytes) c1 = dst_bytes;
            __asm__ volatile ("mfence" ::: "memory");
            i965_clflush_range(base, 8192u + c0, 8192u + c1, 8192u + dst_bytes);
            __asm__ volatile ("mfence" ::: "memory");
        }
        unsigned row = (w->dirty_right - w->dirty_left) * w->surf_bpp;
        uint8_t *dst = w->cached_lfb + w->surf_offset + w->dirty_left * w->surf_bpp;
        const uint8_t *src = w->target + w->dirty_left * w->surf_bpp;
        for (unsigned y = w->dirty_top; y < w->dirty_bottom; ++y)
            __builtin_memcpy(dst + y * w->surf_pitch, src + y * w->surf_pitch, row);
    }
    if (w->depth_dirty && w->depth_valid &&
        w->z_dirty_bottom > w->z_dirty_top && w->z_dirty_right > w->z_dirty_left) {
        unsigned zstride = w->surf_width * 2u;
        if (w->lease.transfer == i965_sync_identity_pages && w->io.owner) {
            uintptr_t base = (uintptr_t)w->io.owner;
            unsigned z0 = (w->depth_base + w->z_dirty_top * zstride) & ~4095u;
            unsigned z1 = (w->depth_base + w->z_dirty_bottom * zstride + 4095u) & ~4095u;
            if (z1 > dst_bytes) z1 = dst_bytes;
            __asm__ volatile ("mfence" ::: "memory");
            i965_clflush_range(base, 8192u + z0, 8192u + z1, 8192u + dst_bytes);
            __asm__ volatile ("mfence" ::: "memory");
        }
        unsigned zrow = (w->z_dirty_right - w->z_dirty_left) * 2u;
        uint8_t *guest_z = w->cached_lfb + w->depth_offset + w->z_dirty_left * 2u;
        const uint8_t *scratch_z = w->target + w->depth_base + w->z_dirty_left * 2u;
        for (unsigned y = w->z_dirty_top; y < w->z_dirty_bottom; ++y)
            __builtin_memcpy(guest_z + y * w->depth_pitch, scratch_z + y * zstride, zrow);
    }
    w->surf_dirty = false;
    w->depth_dirty = false;
    w->dirty_left = w->surf_width;
    w->dirty_top = w->surf_height;
    w->dirty_right = 0;
    w->dirty_bottom = 0;
    w->z_dirty_left = w->surf_width;
    w->z_dirty_top = w->surf_height;
    w->z_dirty_right = 0;
    w->z_dirty_bottom = 0;
    w->flushes++;
    return true;
}

static inline bool i965_window_end(I965Window *w)
{
    if (!w) return true;
    if (!i965_window_flush(w)) return false;
    if (!w->session.pinned) return true;
    bool ok = i965_session_end(&w->session, &w->io, &w->lease);
    w->tex_valid_mask = 0;
    for (unsigned j = 0; j < 4u; ++j) w->pipe_tex_owner[j] = 0xffu;
    if (!ok) {
        w->quarantined = true;
        w->surf_valid = false;
        w->surf_dirty = false;
        w->depth_valid = false;
        w->depth_dirty = false;
        w->faults++;
    }
    return ok;
}

static inline bool i965_overlap(uintptr_t a, unsigned na, uintptr_t b, unsigned nb)
{
    return a <= b ? b-a < na : a-b < nb;
}

/* List has already been snapshotted and validated by WGPU. Recheck
 * eligibility and surface bounds before touching any GPU state. Never
 * publish scratch rows when the completion or unbind failed. */
static inline bool i965_window_batch(I965Window *w, uint8_t *lfb, unsigned bytes,
                                    const WgpuTextureTriangleCommand *list, unsigned count)
{
    if (!w || w->busy || w->quarantined || !lfb || !list || !count ||
        count > WGPU_TEXTURE_BATCH_LARGE_MAX || !w->target || !bytes ||
        (uintptr_t)lfb > UINTPTR_MAX - (bytes-1u))
        return false;
    const WgpuTriangleCommand *c = &list[0].triangle;
    I965Draw draw = {list, count, c->width, c->height, c->color_pitch, NULL, NULL, false, 0u};
    const WgpuTriangleTexture *tex = &list->texture;
    uint32_t tile[128];
    I965Probe p = w->plan;
    p.primitive = I965_DRAW;
    p.draw = &draw;
    p.bpp = c->pixel_bytes;
    unsigned pages = i965_target_pages(&p);
    if (!pages || pages > w->capacity / 4096 || pages-1 > w->lease.extra_target_pages ||
        (uintptr_t)w->target > UINTPTR_MAX - (w->capacity-1) ||
        ((uintptr_t)w->target & 4095u) || i965_overlap((uintptr_t)lfb, bytes,
            (uintptr_t)w->target, w->capacity) ||
        c->color_offset > bytes || (draw.height-1)*draw.pitch + draw.width*p.bpp > bytes-c->color_offset ||
        !i965_batch_valid(list, count, draw.width, draw.height, draw.pitch, p.bpp, tex->pixel_bytes != 0)) {
        w->declined++;
        return false;
    }

    bool depth = i965_uses_depth(c->flags);
    bool depth_write = i965_writes_depth(c->flags);
    unsigned zstride = draw.width*2;
    if (depth && (c->depth_offset > bytes ||
                  (draw.height-1)*c->depth_pitch + zstride > bytes-c->depth_offset ||
                  !wgpu_triangle_surfaces_disjoint(c->color_offset, draw.pitch, draw.width*p.bpp, draw.height,
                                                  c->depth_offset, c->depth_pitch, zstride, draw.height))) {
        if (w->lazy_surface) (void)i965_window_flush(w);
        w->declined++;
        return false;
    }

    const bool lazy = w->lazy_surface && w->persistent;
    const bool use_pipe = lazy && w->pipe_depth >= 2u;
    bool surf_loaded = false, depth_loaded = false;
    const unsigned zbase = depth ? i965_depth_offset(&draw) : 0u;
    if (lazy) {
        bool surf_match = w->surf_valid && w->cached_lfb == lfb &&
                          w->surf_offset == c->color_offset &&
                          w->surf_width == draw.width && w->surf_height == draw.height &&
                          w->surf_pitch == draw.pitch && w->surf_bpp == p.bpp;
        bool depth_conflict = depth && w->depth_valid &&
                              (w->depth_offset != c->depth_offset ||
                               w->depth_pitch != c->depth_pitch ||
                               w->depth_base != zbase);
        bool tex_overlaps_z = !(use_pipe && w->pipe_tex_slots >= w->pipe_depth) &&
                              !depth && w->depth_dirty && tex->pixel_bytes &&
                              (tex->width > 16 || tex->height > 16) &&
                              ((draw.height * draw.pitch + 4095u) & ~4095u) < w->depth_base + draw.height * zstride;
        if (!surf_match || depth_conflict || tex_overlaps_z) {
            if (!i965_window_flush(w)) {
                w->quarantined = true;
                w->faults++;
                return false;
            }
            if (!surf_match) {
                if (w->cached_lfb != lfb) w->tex_valid_mask = 0;
                w->surf_valid = false;
                w->depth_valid = false;
            } else if (depth_conflict) {
                w->depth_valid = false;
            }
        }
    }

    const bool prof = w->profile && w->io.now_us != NULL;
    const uint64_t t_in0 = prof ? w->io.now_us(w->io.owner) : 0;
    if (w->persistent && !w->session.active) {
        w->tex_valid_mask = 0;
        for (unsigned k = 0; k < 4u; ++k) w->pipe_tex_owner[k] = 0xffu;
    }
    uint32_t ext_tex_off = 0u;
    bool tex_cache_hit = false;
    uint8_t chosen_tex_slot = 0xffu;
    if (tex->pixel_bytes) {
        unsigned row_bytes = tex->width * 2;
        if (tex->offset > bytes || (tex->height-1)*tex->pitch+row_bytes > bytes-tex->offset ||
            (depth && !wgpu_triangle_surfaces_disjoint(c->depth_offset, c->depth_pitch, zstride, draw.height,
                                                       tex->offset, tex->pitch, row_bytes, tex->height)) ||
            !wgpu_triangle_surfaces_disjoint(c->color_offset, draw.pitch, draw.width*p.bpp, draw.height,
                                             tex->offset, tex->pitch, row_bytes, tex->height)) {
            w->declined++;
            return false;
        }
        uint8_t *snapshot = NULL;
        if (tex->width <= 16 && tex->height <= 16 &&
            tex->width * tex->height * 2u <= sizeof(tile)) {
            snapshot = (uint8_t *)tile;
        } else if (use_pipe && w->pipe_tex_slots >= w->pipe_depth && w->pipe_tex_slots <= 4u) {
            unsigned tbytes = tex->width * tex->height * 2u;
            uint32_t tex_limit = w->pipe_src_off ? w->pipe_src_off : w->capacity;
            /* Check bounds for all slots up front so cache hits and misses share one check. */
            uint32_t last_off = w->pipe_tex_base + (w->pipe_tex_slots - 1u) * 131072u;
            if ((w->pipe_tex_base & 4095u) || last_off > tex_limit || tbytes > tex_limit - last_off ||
                (depth && w->pipe_tex_base < zbase + draw.height * zstride) ||
                w->pipe_tex_base < ((draw.height * draw.pitch + 4095u) & ~4095u)) {
                (void)i965_window_flush(w);
                w->declined++;
                return false;
            }
            /* Exact memcmp cache lookup across resident external texture slots (no partial hashes). */
            for (unsigned m = 0; m < w->pipe_tex_slots; ++m) {
                if (!(w->tex_valid_mask & (1u << m)) ||
                    w->tex_off_meta[m] != tex->offset || w->tex_w[m] != tex->width ||
                    w->tex_h[m] != tex->height || w->tex_pitch[m] != tex->pitch)
                    continue;
                uint32_t cand_off = w->pipe_tex_base + m * 131072u;
                bool match = true;
                for (unsigned y = 0; y < tex->height; ++y) {
                    if (__builtin_memcmp(w->target + cand_off + y * row_bytes,
                                         lfb + tex->offset + y * tex->pitch, row_bytes) != 0) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    ext_tex_off = cand_off;
                    draw.tex_offset = cand_off;
                    snapshot = w->target + cand_off;
                    chosen_tex_slot = (uint8_t)m;
                    tex_cache_hit = true;
                    if (prof) w->tex_hits++;
                    break;
                }
            }
            if (!tex_cache_hit) {
                /* Prefer an unreferenced slot; fall back to pipe_next. */
                unsigned tslot = w->session.pipe_next;
                for (unsigned m = 0; m < w->pipe_tex_slots; ++m) {
                    bool busy_slot = false;
                    for (unsigned j = 0; j < 4u; ++j) {
                        if (w->session.pipe_active[j] && w->pipe_tex_owner[j] == m) {
                            busy_slot = true;
                            break;
                        }
                    }
                    if (!busy_slot) {
                        tslot = m;
                        break;
                    }
                }
                /* Wait for every in-flight reader of tslot before overwriting its memory. */
                for (unsigned j = 0; j < 4u; ++j) {
                    if (w->session.pipe_active[j] && w->pipe_tex_owner[j] == tslot) {
                        if (!i965_session_wait_slot(&w->session, &w->io, j, &w->completed)) {
                            w->quarantined = true;
                            w->surf_valid = w->surf_dirty = w->depth_valid = w->depth_dirty = false;
                            w->tex_valid_mask = 0;
                            for (unsigned k = 0; k < 4u; ++k) w->pipe_tex_owner[k] = 0xffu;
                            w->faults++;
                            return false;
                        }
                        w->pipe_tex_owner[j] = 0xffu;
                    }
                }
                uint32_t tex_off = w->pipe_tex_base + tslot * 131072u;
                ext_tex_off = tex_off;
                draw.tex_offset = tex_off;
                snapshot = w->target + tex_off;
                chosen_tex_slot = (uint8_t)tslot;
                w->tex_off_meta[tslot] = tex->offset;
                w->tex_w[tslot] = tex->width;
                w->tex_h[tslot] = tex->height;
                w->tex_pitch[tslot] = tex->pitch;
                w->tex_valid_mask |= (uint8_t)(1u << tslot);
                if (prof) w->tex_misses++;
            }
        } else {
            if (use_pipe && w->session.pipe_inflight) {
                unsigned drained = 0;
                if (!i965_session_drain(&w->session, &w->io, &w->lease, &drained)) {
                    w->quarantined = true;
                    w->surf_valid = w->surf_dirty = w->depth_valid = w->depth_dirty = false;
                    w->tex_valid_mask = 0;
                    for (unsigned k = 0; k < 4u; ++k) w->pipe_tex_owner[k] = 0xffu;
                    w->faults++;
                    return false;
                }
                w->completed += drained;
                for (unsigned k = 0; k < 4u; ++k) w->pipe_tex_owner[k] = 0xffu;
            }
            ext_tex_off = (draw.height * draw.pitch + 4095u) & ~4095u;
            snapshot = w->target + ext_tex_off;
        }
        if (!tex_cache_hit) {
            for (unsigned y = 0; y < tex->height; ++y)
                __builtin_memcpy(snapshot+y*row_bytes, lfb+tex->offset+y*tex->pitch, row_bytes);
            if (prof) w->bytes_tex_in += (uint64_t)tex->height * row_bytes;
        }
        draw.tile = (const uint32_t *)snapshot;
    }

    /* Screen coordinates are validated unsigned 12.4 values. Preserve
     * pixels between primitives but avoid two full surface copies for a
     * small batch. Include a pixel of guard space for edge rounding. */
    unsigned left = draw.width, top = draw.height, right = 0, bottom = 0;
    for (unsigned i = 0; i < count; ++i) {
        const WgpuTriangleVertex *v = list[i].triangle.vertices;
        for (unsigned j = 0; j < 3; ++j) {
            unsigned x = v[j].x >> 4, y = v[j].y >> 4;
            if (x < left) left = x;
            if (y < top) top = y;
            x = (v[j].x + 15u) >> 4;
            y = (v[j].y + 15u) >> 4;
            if (x > right) right = x;
            if (y > bottom) bottom = y;
        }
    }
    if (left) --left;
    if (top) --top;
    if (right < draw.width) ++right;
    if (bottom < draw.height) ++bottom;
    w->busy = true;
    unsigned row = (right-left)*p.bpp;
    unsigned zrow = (right-left)*2;
    uint8_t *base = lfb + c->color_offset + left*p.bpp;
    uint8_t *scratch = w->target + left*p.bpp;
    uint8_t *guest_z = NULL, *scratch_z = NULL;
    if (lazy) {
        if (!w->surf_valid) {
            __builtin_memcpy(w->target, lfb + c->color_offset, (size_t)draw.height * draw.pitch);
            w->surf_valid = true;
            w->surf_dirty = false;
            w->cached_lfb = lfb;
            w->surf_offset = c->color_offset;
            w->surf_width = draw.width;
            w->surf_height = draw.height;
            w->surf_pitch = draw.pitch;
            w->surf_bpp = p.bpp;
            w->dirty_left = draw.width;
            w->dirty_top = draw.height;
            w->dirty_right = 0;
            w->dirty_bottom = 0;
            w->z_dirty_left = draw.width;
            w->z_dirty_top = draw.height;
            w->z_dirty_right = 0;
            w->z_dirty_bottom = 0;
            surf_loaded = true;
        }
        if (depth && !w->depth_valid) {
            guest_z = lfb + c->depth_offset;
            scratch_z = w->target + zbase;
            for (unsigned y = 0; y < draw.height; ++y)
                __builtin_memcpy(scratch_z + y * zstride, guest_z + y * c->depth_pitch, zstride);
            w->depth_valid = true;
            w->depth_dirty = false;
            w->depth_offset = c->depth_offset;
            w->depth_pitch = c->depth_pitch;
            w->depth_base = zbase;
            w->z_dirty_left = draw.width;
            w->z_dirty_top = draw.height;
            w->z_dirty_right = 0;
            w->z_dirty_bottom = 0;
            depth_loaded = true;
        }
    } else {
        for (unsigned y = top; y < bottom; ++y)
            __builtin_memcpy(scratch + y*draw.pitch, base + y*draw.pitch, row);
        if (depth) {
            guest_z = lfb + c->depth_offset + left*2;
            scratch_z = w->target + zbase + left*2;
            for (unsigned y = top; y < bottom; ++y)
                __builtin_memcpy(scratch_z + y*zstride, guest_z + y*c->depth_pitch, zrow);
        }
    }
    const uint64_t t_gpu0 = prof ? w->io.now_us(w->io.owner) : 0;
    if (prof) w->us_copy_in += t_gpu0 - t_in0;
    if (!++w->plan.sequence) ++w->plan.sequence;
    p.sequence = w->plan.sequence;
    unsigned dst_bytes = pages * 4096u;
    unsigned c0 = 0, c1 = 0;
    if (!lazy) {
        c0 = (top * draw.pitch) & ~4095u;
        c1 = (bottom * draw.pitch + 4095u) & ~4095u;
    } else if (surf_loaded) {
        c0 = 0;
        c1 = (draw.height * draw.pitch + 4095u) & ~4095u;
    }
    if (c1 > dst_bytes) c1 = dst_bytes;
    unsigned t0 = 0, t1 = 0;
    if (tex->pixel_bytes && (tex->width > 16 || tex->height > 16) && !tex_cache_hit) {
        t0 = ext_tex_off ? ext_tex_off : ((draw.height * draw.pitch + 4095u) & ~4095u);
        unsigned span_limit = (use_pipe && ext_tex_off && w->pipe_src_off) ? w->pipe_src_off :
                              ((use_pipe && ext_tex_off) ? w->capacity : dst_bytes);
        t1 = (t0 + tex->width * tex->height * 2u + 4095u) & ~4095u;
        if (t1 > span_limit) t1 = span_limit;
    }
    unsigned z0 = 0, z1 = 0;
    if (depth && !lazy) {
        z0 = (zbase + top * zstride) & ~4095u;
        z1 = (zbase + bottom * zstride + 4095u) & ~4095u;
        if (z1 > dst_bytes) z1 = dst_bytes;
    } else if (depth_loaded) {
        z0 = zbase & ~4095u;
        z1 = (zbase + draw.height * zstride + 4095u) & ~4095u;
        if (z1 > dst_bytes) z1 = dst_bytes;
    }
    I965DirtySpan dirty = {c0, c1, t0, t1, z0, z1, bottom > top};
    I965ProbeRun run = {0};
    I965ProbeResult r = I965_DECLINED;
    bool ok = false;
    if (w->persistent) {
        if (!w->session.active) {
            unsigned bind_pages = w->capacity / 4096u;
            unsigned lease_pages = w->lease.extra_target_pages + 1u;
            if (bind_pages > lease_pages) bind_pages = lease_pages;
            if (bind_pages > I965_MAX_TARGET_PAGES) bind_pages = I965_MAX_TARGET_PAGES;
            if (!i965_session_begin(&w->session, &p, &w->io, &w->lease, bind_pages)) {
                if (w->session.faulted) {
                    w->quarantined = true;
                    w->surf_valid = w->surf_dirty = w->depth_valid = w->depth_dirty = false;
                    w->tex_valid_mask = 0;
                    for (unsigned j = 0; j < 4u; ++j) w->pipe_tex_owner[j] = 0xffu;
                    w->faults++;
                } else {
                    if (lazy) (void)i965_window_flush(w);
                    w->declined++;
                }
                w->busy = false;
                return false;
            }
        }
        w->session.profile = prof;
        w->session.uc_only_ring_src = w->uc_only_ring_src;
        w->session.pipe_depth = use_pipe ? w->pipe_depth : 0u;
        w->session.pipe_src_off = w->pipe_src_off;
        unsigned rslot = w->session.pipe_next;
        r = i965_session_draw(&w->session, &p, &w->io, &w->lease, &dirty, &run);
        const uint64_t t_out0 = prof ? w->io.now_us(w->io.owner) : 0;
        if (prof) w->us_gpu_sync += t_out0 - t_gpu0;
        w->submitted += run.submitted;
        w->completed += run.completed;
        ok = r == I965_COMPLETED && run.submitted == 1 &&
             (use_pipe || run.completed == 1) && !w->session.faulted;
        if (ok) {
            if (use_pipe) {
                for (unsigned j = 0; j < 4u; ++j)
                    if (!w->session.pipe_active[j]) w->pipe_tex_owner[j] = 0xffu;
                w->pipe_tex_owner[rslot] = chosen_tex_slot;
            }
            if (lazy) {
                if (left < w->dirty_left) w->dirty_left = left;
                if (top < w->dirty_top) w->dirty_top = top;
                if (right > w->dirty_right) w->dirty_right = right;
                if (bottom > w->dirty_bottom) w->dirty_bottom = bottom;
                w->surf_dirty = true;
                if (depth && depth_write) {
                    if (left < w->z_dirty_left) w->z_dirty_left = left;
                    if (top < w->z_dirty_top) w->z_dirty_top = top;
                    if (right > w->z_dirty_right) w->z_dirty_right = right;
                    if (bottom > w->z_dirty_bottom) w->z_dirty_bottom = bottom;
                    w->depth_dirty = true;
                }
            } else {
                for (unsigned y = top; y < bottom; ++y)
                    __builtin_memcpy(base + y*draw.pitch, scratch + y*draw.pitch, row);
                if (depth && depth_write)
                    for (unsigned y = top; y < bottom; ++y)
                        __builtin_memcpy(guest_z + y*c->depth_pitch, scratch_z + y*zstride, zrow);
            }
            if (prof) w->us_copy_out += w->io.now_us(w->io.owner) - t_out0;
            w->draws += count;
        } else if (r == I965_DECLINED && !run.submitted && !w->session.faulted) {
            if (lazy) (void)i965_window_flush(w);
            w->declined++;
        } else {
            w->quarantined = true;
            w->surf_valid = w->surf_dirty = w->depth_valid = w->depth_dirty = false;
            w->tex_valid_mask = 0;
            for (unsigned j = 0; j < 4u; ++j) w->pipe_tex_owner[j] = 0xffu;
            w->faults++;
        }
        w->busy = false;
        return ok;
    }
    r = i965_probe_transaction_dirty(&p, &w->io, &w->lease, &run, &dirty);
    w->submitted += run.submitted;
    w->completed += run.completed;
    ok = r == I965_COMPLETED && !run.pinned && run.submitted == 1 && run.completed == 1;
    if (ok) {
        for (unsigned y = top; y < bottom; ++y)
            __builtin_memcpy(base + y*draw.pitch, scratch + y*draw.pitch, row);
        if (depth && depth_write)
            for (unsigned y = top; y < bottom; ++y)
                __builtin_memcpy(guest_z + y*c->depth_pitch, scratch_z + y*zstride, zrow);
        w->draws += count;
    } else if (r == I965_DECLINED && !run.pinned && !run.submitted) {
        w->declined++;
    } else {
        w->quarantined = true;
        w->faults++;
    }
    w->busy = false;
    return ok;
}
#endif
