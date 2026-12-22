/* Exact texture intervals already published by the CPU since its last
 * access to a surface. GPU-only fences do not invalidate this knowledge.
 * Eviction only causes another flush; it can never hide a dirty byte. */
#ifndef V9X_WGPU_TEXTURE_CLEAN_H
#define V9X_WGPU_TEXTURE_CLEAN_H
#include "velocity9x/types.h"
#define V9X_WGPU_TEXTURE_CLEAN_SLOTS 64u
struct v9x_wgpu_texture_clean {
    v9x_u32 start[V9X_WGPU_TEXTURE_CLEAN_SLOTS];
    v9x_u32 end[V9X_WGPU_TEXTURE_CLEAN_SLOTS];
    unsigned int count, next;
};
static void v9x_wgpu_texture_clean_reset(struct v9x_wgpu_texture_clean *c)
{
    c->count = c->next = 0u;
}
/* True means the caller must publish [start,end) before sampling it. */
static int v9x_wgpu_texture_clean_prepare(struct v9x_wgpu_texture_clean *c,
                                         v9x_u32 start, v9x_u32 end)
{
    unsigned int i;
    if (end <= start) return 0;
    for (i = 0u; i < c->count; ++i)
        if (start >= c->start[i] && end <= c->end[i]) return 0;
    i = c->next;
    c->start[i] = start; c->end[i] = end;
    c->next = (i + 1u) % V9X_WGPU_TEXTURE_CLEAN_SLOTS;
    if (c->count < V9X_WGPU_TEXTURE_CLEAN_SLOTS) ++c->count;
    return 1;
}
#endif
