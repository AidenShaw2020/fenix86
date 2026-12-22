#ifndef VELOCITY9X_WGPU_DIRTY_H
#define VELOCITY9X_WGPU_DIRTY_H

#include "velocity9x/types.h"

/* Two disjoint half-open ranges. A third disjoint range conservatively
 * collapses them into one: storage is bounded and no dirty byte is lost. */
static void v9x_wgpu_dirty_add(v9x_u32 *ranges, v9x_u32 start, v9x_u32 end)
{
    unsigned int slot;
    unsigned int other;

    if (end <= start) {
        return;
    }
    for (slot = 0u; slot < 4u; slot += 2u) {
        if (ranges[slot + 1u] != 0ul && start <= ranges[slot + 1u] &&
            end >= ranges[slot]) {
            if (start > ranges[slot]) { start = ranges[slot]; }
            if (end < ranges[slot + 1u]) { end = ranges[slot + 1u]; }
            other = slot ^ 2u;
            if (ranges[other + 1u] != 0ul && start <= ranges[other + 1u] &&
                end >= ranges[other]) {
                if (start > ranges[other]) { start = ranges[other]; }
                if (end < ranges[other + 1u]) { end = ranges[other + 1u]; }
                ranges[other] = ranges[other + 1u] = 0ul;
            }
            ranges[slot] = start;
            ranges[slot + 1u] = end;
            return;
        }
    }
    for (slot = 0u; slot < 4u; slot += 2u) {
        if (ranges[slot + 1u] == 0ul) {
            ranges[slot] = start;
            ranges[slot + 1u] = end;
            return;
        }
    }
    for (slot = 0u; slot < 4u; slot += 2u) {
        if (start > ranges[slot]) { start = ranges[slot]; }
        if (end < ranges[slot + 1u]) { end = ranges[slot + 1u]; }
    }
    ranges[0] = start;
    ranges[1] = end;
    ranges[2] = ranges[3] = 0ul;
}

#endif
