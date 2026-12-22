#ifndef VELOCITY9X_WGPU_CLEAN_H
#define VELOCITY9X_WGPU_CLEAN_H
#include "velocity9x/types.h"

/* Exact CPU-clean interval; never derive it from a conservative dirty union.
 * Return only parts needing writeback, without treating disjoint gaps as clean.
 * The caller must clear clean at every CPU-facing idle before CPU access. */
static unsigned int v9x_wgpu_clean_prepare(v9x_u32 *clean, v9x_u32 start,
                                          v9x_u32 end, v9x_u32 *flush)
{
    unsigned int count = 0u;
    v9x_u32 old_start = clean[0], old_end = clean[1];
    if (end <= start) { return 0u; }
    if (old_end <= old_start || end < old_start || start > old_end) {
        flush[0] = start; flush[1] = end;
        clean[0] = start; clean[1] = end;
        return 1u;
    }
    if (start < old_start) {
        flush[count * 2u] = start;
        flush[count * 2u + 1u] = old_start;
        ++count;
    }
    if (end > old_end) {
        flush[count * 2u] = old_end;
        flush[count * 2u + 1u] = end;
        ++count;
    }
    clean[0] = start < old_start ? start : old_start;
    clean[1] = end > old_end ? end : old_end;
    return count;
}
#endif
