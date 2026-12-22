/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_DEBUG_REPORT_H
#define FENIX86_DEBUG_REPORT_H
#include <stdint.h>
/* Separate from the setup disk and inventory mailbox. No guest pointers. */
enum { DEBUG_ADDR = 0x54000, DBG_CLOCK = 0x42430000, DBG_EVENTS, DBG_STOP,
       DBG_START = 0x42500001, DBG_END = DBG_START+5, DBG_SAVE = 0x42530000, DBG_READY = 0x42524f4b };
typedef struct {
    uint32_t active, interrupts, notifications, last_gpe, gpes, ec_code, changes;
} DebugEvents;
typedef struct { uint32_t us, cpu, pc, host; } DebugTiming;
typedef struct {
    uint32_t state, fast, elapsed, gaps, regressions, longest;
    uint32_t rate, checksum, saved;
    char result[48];
    DebugEvents events;
    DebugTiming times[5];
} DebugReport;
#endif
