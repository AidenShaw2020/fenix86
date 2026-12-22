#include <stdio.h>
#include "velocity9x/wgpu_dirty.h"
#include "velocity9x/wgpu_clean.h"
#include "velocity9x/wgpu_chain.h"
#include "velocity9x/wgpu_texture_clean.h"
#include "velocity9x/wgpu_access.h"
#include "velocity9x/wyse_wgpu.h"
typedef char v9x_wgpu_slot_groups[
    V9X_WGPU_DRAW_SLOTS % V9X_WGPU_DRAW_QUEUE == 0ul ? 1 : -1];
typedef char v9x_wgpu_slot_boundary[V9X_WGPU_DRAW_END == 0x900000ul ? 1 : -1];

unsigned int v9x_run_wgpu_dirty_tests(void)
{
    v9x_u32 r[4] = {0ul, 0ul, 0ul, 0ul};
    unsigned int failures = 0u;
    unsigned int a, b, c, x;
    int covered;
    v9x_u32 chain[16];
    struct v9x_wgpu_texture_clean textures;

    if (v9x_wgpu_access_actions(V9X_WGPU_ACCESS_GPU) != 0ul ||
        v9x_wgpu_access_actions(V9X_WGPU_ACCESS_SCANOUT) !=
            V9X_WGPU_ACCESS_INVALIDATE ||
        v9x_wgpu_access_actions(V9X_WGPU_ACCESS_CPU) !=
            (V9X_WGPU_ACCESS_INVALIDATE | V9X_WGPU_ACCESS_FORGET_CLEAN) ||
        v9x_wgpu_access_actions(0xfffffffful) !=
            v9x_wgpu_access_actions(V9X_WGPU_ACCESS_CPU)) {
        puts("FAIL WGPU access visibility/writeback ownership");
        ++failures;
    }

    /* Every in-flight slot is disjoint, all four groups fit before depth
     * scratch, and an arena lap ends on a submission boundary. */
    for (a = 0u; a < V9X_WGPU_DRAW_SLOTS; ++a) {
        v9x_u32 first = V9X_WGPU_DRAW_FIRST + a * V9X_WGPU_DRAW_BYTES;
        if (first < 0x90000ul || first + V9X_WGPU_DRAW_BYTES > V9X_WGPU_DRAW_END)
            ++failures;
        for (b = 0u; b < a; ++b) {
            v9x_u32 other = V9X_WGPU_DRAW_FIRST + b * V9X_WGPU_DRAW_BYTES;
            if (first < other + V9X_WGPU_DRAW_BYTES) ++failures;
        }
    }

    v9x_wgpu_texture_clean_reset(&textures);
    if (!v9x_wgpu_texture_clean_prepare(&textures, 0ul, 4096ul) ||
        v9x_wgpu_texture_clean_prepare(&textures, 0ul, 4096ul) ||
        v9x_wgpu_texture_clean_prepare(&textures, 32ul, 64ul) ||
        !v9x_wgpu_texture_clean_prepare(&textures, 4000ul, 5000ul) ||
        !v9x_wgpu_texture_clean_prepare(&textures, 9000ul, 10000ul))
        ++failures;
    v9x_wgpu_texture_clean_reset(&textures);
    if (!v9x_wgpu_texture_clean_prepare(&textures, 0ul, 4096ul)) ++failures;
    for (a = 0u; a < V9X_WGPU_TEXTURE_CLEAN_SLOTS; ++a)
        if (!v9x_wgpu_texture_clean_prepare(&textures,
                0x10000ul + a * 128ul, 0x10040ul + a * 128ul)) ++failures;
    if (!v9x_wgpu_texture_clean_prepare(&textures, 0ul, 4096ul) ||
        v9x_wgpu_texture_clean_prepare(&textures, 5ul, 5ul)) ++failures;

    v9x_wgpu_chain_tail(chain, 0x5015a000ul);
    if (chain[0] != 0x7a000004ul || chain[1] != 0x101021ul ||
        chain[6] != 0x7a000004ul || chain[7] != 0x100c1cul ||
        chain[12] != 0x18800001ul || chain[13] != 0x5015a000ul ||
        chain[14] != 0ul || chain[15] != 0ul) {
        puts("FAIL WGPU chain lost flush/invalidate/GGTT address");
        ++failures;
    }

    v9x_wgpu_dirty_add(r, 1280ul, 2560ul);
    v9x_wgpu_dirty_add(r, 7000000ul, 7010000ul);
    if (r[0] != 1280ul || r[1] != 2560ul ||
        r[2] != 7000000ul || r[3] != 7010000ul) {
        puts("FAIL WGPU invalidates the color/depth gap");
        ++failures;
    }
    v9x_wgpu_dirty_add(r, 2560ul, 7000000ul);
    if (r[0] != 1280ul || r[1] != 7010000ul || r[3] != 0ul) {
        puts("FAIL WGPU bridge merge");
        ++failures;
    }
    /* Exhaust all triples of short intervals, including a third disjoint
     * interval and empty/reversed intervals. No input dirty byte may vanish. */
    for (a = 0u; a < 8u; ++a) {
        for (b = 0u; b < 8u; ++b) {
            for (c = 0u; c < 8u; ++c) {
                r[0] = r[1] = r[2] = r[3] = 0ul;
                v9x_wgpu_dirty_add(r, a, a + 1u);
                v9x_wgpu_dirty_add(r, b, b + 1u);
                v9x_wgpu_dirty_add(r, c, c + 1u);
                v9x_wgpu_dirty_add(r, 7ul, 7ul);
                v9x_wgpu_dirty_add(r, 7ul, 2ul);
                for (x = 0u; x < 8u; ++x) {
                    covered = (x >= r[0] && x < r[1]) ||
                              (x >= r[2] && x < r[3]);
                    if ((x == a || x == b || x == c) && !covered) {
                        puts("FAIL WGPU lost dirty byte");
                        return failures + 1u;
                    }
                }
            }
        }
    }
    /* Exhaust exact clean coverage: every requested byte must already be
     * clean or appear in a writeback range, and the updated cache must not
     * contain any untouched gap. Include both interval orders and empties. */
    for (a = 0u; a < 8u; ++a) {
        for (b = a; b < 8u; ++b) {
            for (c = 0u; c < 8u; ++c) {
                unsigned int end, count, i;
                v9x_u32 clean[2], flush[4];
                for (end = c; end < 8u; ++end) {
                    clean[0] = a; clean[1] = b;
                    count = v9x_wgpu_clean_prepare(clean, c, end, flush);
                    if (count > 2u) { return failures + 1u; }
                    for (x = 0u; x < 8u; ++x) {
                        covered = x >= a && x < b;
                        for (i = 0u; i < count; ++i) {
                            if (flush[i * 2u] >= flush[i * 2u + 1u]) {
                                return failures + 1u;
                            }
                            if (x >= flush[i * 2u] &&
                                x < flush[i * 2u + 1u]) { covered = 1; }
                        }
                        if ((x >= c && x < end && !covered) ||
                            (x >= clean[0] && x < clean[1] && !covered)) {
                            puts("FAIL WGPU clean interval skipped CPU bytes");
                            return failures + 1u;
                        }
                    }
                    /* A CPU access invalidates the optimization, including
                     * a prior GPU-clean interval containing the new draw. */
                    clean[0] = clean[1] = 0ul;
                    count = v9x_wgpu_clean_prepare(clean, c, end, flush);
                    if (end > c && (count != 1u || flush[0] != c ||
                                    flush[1] != end)) {
                        return failures + 1u;
                    }
                }
            }
        }
    }
    return failures;
}
