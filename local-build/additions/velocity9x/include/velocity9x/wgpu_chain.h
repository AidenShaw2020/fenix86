#ifndef V9X_WGPU_CHAIN_H
#define V9X_WGPU_CHAIN_H

#include "types.h"

/* Replace an unsubmitted Gen8 batch's END with the monitor's original
 * post-flush/pre-invalidate pair and a first-level GGTT chain. The next
 * batch remains immutable until the chain's one final fence completes.
 * Command fields: Mesa gen80.xml / Intel Gen8 PIPE_CONTROL and MI BBS. */
static void v9x_wgpu_chain_tail(v9x_u32 out[16], v9x_u32 next_gfx)
{
    unsigned int i;
    for (i = 0; i < 16; ++i) out[i] = 0;
    out[0] = 0x7a000004ul;
    out[1] = (1ul << 20) | (1ul << 12) | (1ul << 5) | 1ul;
    out[6] = 0x7a000004ul;
    out[7] = (1ul << 20) | (1ul << 11) | (1ul << 10) |
             (1ul << 4) | (1ul << 3) | (1ul << 2);
    out[12] = 0x18800001ul;
    out[13] = next_gfx;
}

#endif
