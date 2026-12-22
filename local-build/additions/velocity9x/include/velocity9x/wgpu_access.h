#ifndef VELOCITY9X_WGPU_ACCESS_H
#define VELOCITY9X_WGPU_ACCESS_H
#include "velocity9x/types.h"

#define V9X_WGPU_ACCESS_CPU 0ul
#define V9X_WGPU_ACCESS_GPU 1ul
#define V9X_WGPU_ACCESS_SCANOUT 2ul
#define V9X_WGPU_ACCESS_INVALIDATE 1ul
#define V9X_WGPU_ACCESS_FORGET_CLEAN 2ul

/* A read-only consumer needs GPU visibility but cannot dirty CPU lines.
 * Unknown reasons conservatively grant CPU access, including writes. */
static v9x_u32 v9x_wgpu_access_actions(v9x_u32 reason)
{
    if (reason == V9X_WGPU_ACCESS_GPU) {
        return 0ul;
    }
    if (reason == V9X_WGPU_ACCESS_SCANOUT) {
        return V9X_WGPU_ACCESS_INVALIDATE;
    }
    return V9X_WGPU_ACCESS_INVALIDATE | V9X_WGPU_ACCESS_FORGET_CLEAN;
}
#endif
