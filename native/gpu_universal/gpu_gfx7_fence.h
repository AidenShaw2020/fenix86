/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GPU_GFX7_FENCE_H
#define FENIX86_GPU_GFX7_FENCE_H

/* GFX7 graphics queue, not MEC. The first timestamp primes the cache
 * flush (see amdgpu gfx_v7_0_ring_emit_fence_gfx). Only the second
 * timestamp may satisfy our nonzero completion sequence. */
enum { GFX7_FENCE_DWORDS = 12 };
static inline void gfx7_fence(uint32_t *out, uint64_t address, uint32_t seq)
{
    for (unsigned i = 0; i < 2; ++i) {
        *out++ = 0xc0044700u; /* EVENT_WRITE_EOP */
        *out++ = 0x14u | (5u << 8) | (3u << 16); /* flush/invalidate L1 and L2 */
        *out++ = (uint32_t)address;
        *out++ = (1u << 29) | (uint32_t)(address >> 32);
        *out++ = seq - 1u + i;
        *out++ = 0;
    }
}
#endif
