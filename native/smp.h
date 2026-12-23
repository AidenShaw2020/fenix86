/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_SMP_H
#define FENIX86_SMP_H

#include "boot.h"

/* The caller owns a reserved 4 KiB page in conventional low memory. */
bool bare_prepare_trampoline(uintptr_t page, uintptr_t stack, void (*entry)(void *), void *context);
void bare_smp_init(const BareBoot *boot);
enum {
    BARE_WORKER_AUDIO = 1, BARE_WORKER_DISPLAY = 2,
    BARE_WORKER_DISPLAY_PHYSICAL = 4, BARE_WORKER_RENDER = 8
};
enum { BARE_RENDER_HELPERS = 3 };
typedef struct {
    void (*poll[BARE_RENDER_HELPERS])(void);
    unsigned assigned;
} BareRenderPool;

unsigned bare_smp_workers(void (*audio)(void), void (*display)(void), bool allow_smt_display,
                          void (*render)(void), BareRenderPool *pool);
bool bare_smp_start_late_audio(void (*worker)(void));
unsigned bare_cpu_slot(void);

#endif
