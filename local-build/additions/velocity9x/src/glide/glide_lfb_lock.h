/* One device mapping can serve the independent Glide read and write locks.
 * Keep it mapped until both owners release it; a second lock must never
 * silently switch to an unrelated shadow allocation. Pure, host-testable. */
#ifndef VELOCITY9X_GLIDE_LFB_LOCK_H
#define VELOCITY9X_GLIDE_LFB_LOCK_H

#include "velocity9x/types.h"

typedef struct {
    v9x_u32 buffer_plus_one;
    v9x_u32 owners;
    v9x_u32 info[5];
} V9X_GLIDE_LFB_LOCK;

static void v9x_glide_lfb_lock_save(V9X_GLIDE_LFB_LOCK *lock,
                                   v9x_u32 type, v9x_u32 buffer,
                                   const v9x_u32 *info)
{
    unsigned int i;

    lock->buffer_plus_one = buffer + 1ul;
    lock->owners = 1ul << (type & 1ul);
    for (i = 1u; i < 5u; ++i) {
        lock->info[i] = info[i];
    }
}

static int v9x_glide_lfb_lock_share(V9X_GLIDE_LFB_LOCK *lock,
                                   v9x_u32 type, v9x_u32 buffer,
                                   v9x_u32 mode, v9x_u32 origin,
                                   v9x_u32 *info)
{
    v9x_u32 owner = 1ul << (type & 1ul);
    unsigned int i;

    if (lock->buffer_plus_one != buffer + 1ul ||
        (lock->owners & owner) != 0ul || origin != lock->info[4] ||
        ((type & 1ul) != 0ul && mode != 0xfful && mode != lock->info[3])) {
        return 0;
    }
    lock->owners |= owner;
    for (i = 1u; i < 5u; ++i) {
        info[i] = lock->info[i];
    }
    return 1;
}

/* 0: invalid owner, 1: still shared, 2: last owner (caller unmaps). */
static int v9x_glide_lfb_lock_release(V9X_GLIDE_LFB_LOCK *lock,
                                     v9x_u32 type, v9x_u32 buffer)
{
    v9x_u32 owner = 1ul << (type & 1ul);

    if (lock->buffer_plus_one != buffer + 1ul ||
        (lock->owners & owner) == 0ul) {
        return 0;
    }
    lock->owners &= ~owner;
    return lock->owners != 0ul ? 1 : 2;
}

#endif
