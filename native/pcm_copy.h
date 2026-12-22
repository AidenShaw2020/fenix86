/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_PCM_COPY_H
#define FENIX86_PCM_COPY_H
#include <stdint.h>
#include <string.h>

/* One mixer clock. A secondary USB endpoint has different packet sizes
 * and its own clock. Run both FIFO operations on the BSP. Never let a
 * disconnected DAC stop the primary stream or replay an old backlog. */
enum { COPY_FRAMES = 2048 };
typedef struct {
    int16_t samples[COPY_FRAMES][2];
    unsigned first, count;
} BarePcmCopy;

static inline void pcm_copy_push(BarePcmCopy *q, const int16_t *src, unsigned frames)
{
    while (frames--) {
        unsigned i = (q->first + q->count) % COPY_FRAMES;
        q->samples[i][0] = *src++;
        q->samples[i][1] = *src++;
        if (q->count < COPY_FRAMES) ++q->count;
        else q->first = (q->first + 1) % COPY_FRAMES;
    }
}
static inline void pcm_copy_read(BarePcmCopy *q, int16_t *dst, unsigned frames)
{
    while (frames && q->count) {
        *dst++ = q->samples[q->first][0];
        *dst++ = q->samples[q->first][1];
        q->first = (q->first + 1) % COPY_FRAMES;
        --q->count;
        --frames;
    }
    if (frames) memset(dst, 0, frames * 2 * sizeof(*dst));
}
#endif
