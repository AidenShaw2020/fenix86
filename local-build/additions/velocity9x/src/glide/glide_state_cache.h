#ifndef VELOCITY9X_GLIDE_STATE_CACHE_H
#define VELOCITY9X_GLIDE_STATE_CACHE_H

#include "glide_state.h"

/* Only the pure state mapping is cached. Texture residency and surface
 * loss must still be checked by the caller for every draw. */
typedef struct v9x_glide_state_cache {
    V9X_GLIDE_STATE key;
    V9X_GLIDE_DRAW_SETUP mapped;
    v9x_u32 valid;
} V9X_GLIDE_STATE_CACHE;

static const V9X_GLIDE_DRAW_SETUP *v9x_glide_state_cached(V9X_GLIDE_STATE_CACHE *cache,
                                    const V9X_GLIDE_STATE *state)
{
    const v9x_u32 *a = (const v9x_u32 *)&cache->key;
    const v9x_u32 *b = (const v9x_u32 *)state;
    unsigned int i;

    if (cache->valid) {
        i = 0u;
        while (i + 4u <= sizeof(*state) / sizeof(v9x_u32)) {
            if (a[i] != b[i] || a[i + 1u] != b[i + 1u] ||
                a[i + 2u] != b[i + 2u] || a[i + 3u] != b[i + 3u]) {
                break;
            }
            i += 4u;
        }
        while (i < sizeof(*state) / sizeof(v9x_u32)) {
            if (a[i] != b[i]) {
                break;
            }
            ++i;
        }
        if (i == sizeof(*state) / sizeof(v9x_u32)) {
            return &cache->mapped;
        }
    }
    v9x_glide_state_map(state, &cache->mapped);
    cache->key = *state;
    cache->valid = 1ul;
    return &cache->mapped;
}

#endif
