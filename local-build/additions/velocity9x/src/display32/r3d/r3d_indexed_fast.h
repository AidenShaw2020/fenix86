/* Bounded indexed expansion for an engine that culls on the GPU.
 * Decline before writing anything unless the core's clipping is unnecessary.
 * Flat shading and secondary UVs must be rejected by the caller. */
#ifndef V9X_R3D_INDEXED_FAST_H
#define V9X_R3D_INDEXED_FAST_H
#include "r3d.h"

static v9x_u32 v9x_r3d_indexed_fast(
    V9X_R3D_VERTEX *out, v9x_u32 capacity,
    const V9X_R3D_VERTEX *pool, v9x_u32 pool_count,
    const v9x_u16 *indices, v9x_u32 count, int strip,
    float width, float height, float centre)
{
    v9x_u32 i, triangles, corner, at, source;
    float x, y;
    union { float f; v9x_u32 bits; } finite;
    if (!out || !pool || !indices || count < 3ul ||
        (!strip && count % 3ul != 0ul)) return 0ul;
    triangles = strip ? count - 2ul : count / 3ul;
    if (triangles > capacity / 3ul) return 0ul;
    for (i = 0ul; i < count; ++i) {
        source = indices[i];
        if (source >= pool_count) return 0ul;
        finite.f = pool[source].sx;
        if ((finite.bits & 0x7f800000ul) == 0x7f800000ul) return 0ul;
        finite.f = pool[source].sy;
        if ((finite.bits & 0x7f800000ul) == 0x7f800000ul) return 0ul;
        x = pool[source].sx + centre;
        y = pool[source].sy + centre;
        finite.f = x;
        if ((finite.bits & 0x7f800000ul) == 0x7f800000ul) return 0ul;
        finite.f = y;
        if ((finite.bits & 0x7f800000ul) == 0x7f800000ul) return 0ul;
        /* Explicit bit tests avoid compiler-dependent NaN comparisons.
         * Target edges included, matching r3d_triangle_on_target exactly. */
        if (!(x >= 0.0f && x <= width && y >= 0.0f && y <= height))
            return 0ul;
    }
    for (i = 0ul; i < triangles; ++i) {
        at = strip ? i : i * 3ul;
        for (corner = 0ul; corner < 3ul; ++corner) {
            source = corner;
            if (strip && (i & 1ul) && corner < 2ul) source ^= 1ul;
            out[i * 3ul + corner] = pool[indices[at + source]];
            out[i * 3ul + corner].sx += centre;
            out[i * 3ul + corner].sy += centre;
        }
    }
    return triangles;
}
#endif
