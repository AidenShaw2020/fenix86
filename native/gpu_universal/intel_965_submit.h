/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INTEL_965_SUBMIT_H
#define FENIX86_INTEL_965_SUBMIT_H

#include "intel_965_probe.h"

/* Single bootstrap CPU. The owner must pin all four pages, reserve the
 * engine and GGTT slots exclusively, and provide uncached linear mappings
 * for ring and surfaces. HWS is a separate coherent physical status page.
 * The probe never takes over firmware mappings or releases the lease. */
typedef struct {
    volatile uint32_t *bar, *ring, *src, *dst, *hws;
    uint32_t bytes;
    void *owner;
    bool (*owns)(void *, const I965Probe *);
    void (*sync)(void *);
    uint64_t (*now_us)(void *);
} I965ProbeIo;

typedef enum {
    I965_UNTRIED,
    I965_DECLINED,
    I965_RUNNING,
    I965_VERIFIED,
    I965_BAD_PIXELS,
    I965_TIMEOUT,
    I965_FAULT,
    I965_COMPLETED /* fence and mappings, no pixel comparison */
} I965ProbeResult;

typedef struct {
    I965ProbeResult result;
    unsigned submitted, completed;
    bool pinned;
} I965ProbeRun;

static inline bool i965_probe_pages(const I965ProbeIo *io)
{
    const uintptr_t pages[] = {(uintptr_t)io->ring, (uintptr_t)io->src,
                               (uintptr_t)io->dst, (uintptr_t)io->hws};
    uintptr_t base = (uintptr_t)io->bar;
    if (!base || (base & 4095u) || io->bytes < I965_BAR_BYTES ||
        base > UINTPTR_MAX - (io->bytes - 1u))
        return false;
    for (unsigned i = 0; i < 4; ++i) {
        if (!pages[i] || (pages[i] & 4095u) ||
            (pages[i] >= base && pages[i] - base < io->bytes))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (pages[i] == pages[j]) return false;
    }
    return true;
}

/* PRM 12.3.4.2: never disable a nonempty ring. Even after an error,
 * leave the resources pinned if the engine might still access them.
 * One attempt per run. A second call cannot resubmit a timed-out job. */
static inline I965ProbeResult i965_probe_submit(const I965Probe *p, const I965ProbeIo *io,
                                                I965ProbeRun *run)
{
    if (!run) return I965_DECLINED;
    if (run->result != I965_UNTRIED) return run->result;
    run->result = I965_DECLINED;
    if (!io || !p || !io->owns || !io->sync || !io->now_us ||
        !i965_probe_pages(io) || !io->owns(io->owner, p))
        return run->result;

    volatile uint32_t *r = io->bar;
    if (r[I965_RING_START / 4] ||
        !i965_probe_prepare(p, r, io->bytes, io->ring, io->src, io->dst, io->hws))
        return run->result;
    io->sync(io->owner);
    if (!io->owns(io->owner, p) || !i965_probe_mappings(p, r, io->bytes) ||
        io->hws[I965_PROBE_INDEX] || r[I965_RING_CONTROL / 4] || r[I965_RING_START / 4] ||
        r[I965_RING_HEAD / 4] || r[I965_RING_TAIL / 4])
        return run->result;

    run->pinned = true;
    run->result = I965_RUNNING;
    r[I965_RING_START / 4] = p->ring;
    if (r[I965_RING_START / 4] != p->ring || r[I965_RING_HEAD / 4] || r[I965_RING_TAIL / 4])
        return run->result = I965_FAULT;
    r[I965_RING_CONTROL / 4] = 1;
    if (r[I965_RING_CONTROL / 4] != 1 || !i965_probe_mappings(p, r, io->bytes))
        return run->result = I965_FAULT;

    const uint32_t tail = i965_tail(p);
    const uint64_t start = io->now_us(io->owner);
    r[I965_RING_TAIL / 4] = tail;
    run->submitted++;
    for (unsigned i = 0; i < 1000000; ++i) {
        if ((i & 63u) == 0u) {
            if (r[I965_RING_TAIL / 4] != tail || r[I965_RING_START / 4] != p->ring ||
                r[I965_RING_CONTROL / 4] != 1 || r[I965_PGTBL_ER / 4] || r[I965_EIR / 4] ||
                r[I965_IPEIR / 4] || r[I965_PGETBL_CTL / 4] != p->table)
                return run->result = I965_FAULT;
        }
        if (io->hws[I965_PROBE_INDEX] == p->sequence && r[I965_RING_HEAD / 4] == tail) {
            if (r[I965_RING_TAIL / 4] != tail || r[I965_RING_START / 4] != p->ring ||
                r[I965_RING_CONTROL / 4] != 1 || r[I965_PGTBL_ER / 4] || r[I965_EIR / 4] ||
                r[I965_IPEIR / 4] || r[I965_PGETBL_CTL / 4] != p->table)
                return run->result = I965_FAULT;
            io->sync(io->owner);
            if (!io->owns(io->owner, p))
                return run->result = I965_FAULT;
            bool ok = i965_probe_complete(p, r, io->bytes, io->src, io->dst, io->hws);
            if (!i965_probe_mappings(p, r, io->bytes) || r[I965_RING_HEAD / 4] != tail ||
                r[I965_RING_TAIL / 4] != tail || r[I965_RING_START / 4] != p->ring ||
                r[I965_RING_CONTROL / 4] != 1 || io->hws[I965_PROBE_INDEX] != p->sequence)
                return run->result = I965_FAULT;
            run->completed++;
            r[I965_RING_CONTROL / 4] = 0;
            if (r[I965_RING_CONTROL / 4]) return run->result = I965_FAULT;
            r[I965_RING_TAIL / 4] = 0;
            r[I965_RING_START / 4] = 0;
            io->sync(io->owner);
            if (r[I965_RING_START / 4] || r[I965_RING_TAIL / 4] || r[I965_RING_HEAD / 4] ||
                r[I965_RING_CONTROL / 4] || !i965_probe_mappings(p, r, io->bytes))
                return run->result = I965_FAULT;
            /* HWS still points at the allocated page. The owner must
             * restore it and GGTT before returning pages to the allocator. */
            if (!ok) return run->result = I965_BAD_PIXELS;
            return run->result = p->primitive == I965_DRAW ? I965_COMPLETED : I965_VERIFIED;
        }
        if (io->now_us(io->owner) - start >= 100000u) break;
    }
    return run->result = I965_TIMEOUT;
}
#endif
