/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_DEBUG_HOST_H
#define FENIX86_DEBUG_HOST_H
#include "setup/debug-report.h"
#include <string.h>
#include <stdio.h>

/* Inactive outside a timed phase of the bundled diagnostic floppy. */
extern bool bare_debug_measuring;
extern uint64_t bare_debug_cpu_us;
static uint64_t debug_pc_us;

static bool debug_events_seen;
static InfoReport info;
static uint8_t log_marker[32];

static void save_debug_log(DebugReport *r, unsigned selection, bool high)
{
    static const char *const phases[] = {"ALU", "Random", "REP MOVS", "Backrefs", "CRC32"};
    static char text[16384];
    size_t used = 0;
    bool all = selection == 5;
    r->saved = 0;
    strcpy(r->result, "Run the selected test first");
#define LINE(...) do { \
    int n = snprintf(text+used, sizeof(text)-used, __VA_ARGS__); \
    if (n <= 0 || (size_t)n >= sizeof(text)-used) return; \
    used += n; \
} while (0)
    if ((!selection || all) && info.count) {
        LINE("[Computer Info]\r\n");
        for (unsigned i = 0; i < info.count; ++i)
            LINE("%s  %s\r\n", info.line[i].key, info.line[i].value);
    }
    if ((selection == 1 || all) && r->rate)
        LINE("[CPU]\r\n%u iterations/s\r\n", r->rate);
    if ((selection == 2 || all) && r->times[4].us) {
        LINE("[RAM performance]\r\n");
        for (unsigned i = 0; i < 5; ++i) {
            DebugTiming t = r->times[i];
            LINE("%s  %u us  CPU %u%%  PC %u%%  Host %u%%\r\n", phases[i], t.us, t.cpu, t.pc, t.host);
        }
        LINE("Checksum %u  expected 3963011221\r\n", r->checksum);
    }
    if ((selection == 3 || all) && (r->elapsed || r->gaps))
        LINE("[Timer]\r\nSource %s  4096 reads  %u us  repeats %u  backwards %u  max gap %u us\r\n",
             r->fast ? "TSC":"Reference", r->elapsed, r->gaps, r->regressions, r->longest);
    if ((selection == 4 || all) && debug_events_seen) {
        const DebugEvents *e = &r->events;
        LINE("[ACPI]\r\nSCI active %u  interrupts %u  Notify %u  GPEs %u  last GPE %u  EC %02x  mask %x\r\n",
             e->active, e->interrupts, e->notifications, e->gpes, e->last_gpe, e->ec_code, e->changes);
    }
#undef LINE
    if (used) r->saved = bare_export_log(high, log_marker, text, r->result);
    bare_serial(r->saved ? "Fenix86: debug log verified\n" : "Fenix86: debug log not saved\n");
}

static void service_debug(PC *pc, bool high)
{
    static DebugReport snapshot;
    static uint64_t start;
    static unsigned phase;
    if (!pc->phys_mem || (size_t)pc->phys_mem_size < DEBUG_ADDR + sizeof(DebugReport)) return;
    DebugReport *out = (void *)((uint8_t *)pc->phys_mem + DEBUG_ADDR);
    unsigned cmd = __atomic_load_n(&out->state, __ATOMIC_ACQUIRE);
    if (cmd >= DBG_SAVE && cmd <= DBG_SAVE+5) {
        save_debug_log(&snapshot, cmd-DBG_SAVE, high);
    } else if (cmd == DBG_STOP+1) {
        snapshot.rate = out->rate;
    } else if (cmd == DBG_EVENTS) {
        debug_events_seen = true;
        bare_events_snapshot(&snapshot.events);
    } else if (cmd == DBG_CLOCK) {
        uint64_t first = bare_time_us(), prev = first;
        snapshot.fast = bare_timer_fast();
        snapshot.gaps = snapshot.regressions = snapshot.longest = 0;
        for (unsigned i = 0; i < 4096; ++i) {
            uint64_t now = bare_time_us();
            if (now < prev) ++snapshot.regressions;
            else if (now == prev) ++snapshot.gaps;
            else if (now - prev > snapshot.longest) snapshot.longest = (unsigned)(now - prev);
            prev = now;
        }
        snapshot.elapsed = (unsigned)(prev - first);
        bare_serial("Fenix86: debug timer sampled\n");
    } else if (cmd == DBG_STOP) {
        bare_debug_measuring = false;
        phase = 0;
    } else if (cmd >= DBG_START && cmd <= DBG_END) {
        unsigned next = cmd - DBG_START + 1;
        if (next != 1 && next != phase+1) return;
        uint64_t now = bare_time_us();
        if (next == 1) memset(snapshot.times, 0, sizeof(snapshot.times));
        else {
            uint64_t us = now - start;
            uint64_t core = debug_pc_us > us ? us : debug_pc_us;
            uint64_t cpu = bare_debug_cpu_us > core ? core : bare_debug_cpu_us;
            DebugTiming *t = &snapshot.times[phase-1];
            t->us = us > UINT32_MAX ? UINT32_MAX : (unsigned)us;
            t->cpu = us ? (unsigned)(cpu*100/us) : 0;
            t->pc = us ? (unsigned)((core-cpu)*100/us) : 0;
            t->host = us ? (unsigned)((us-core)*100/us) : 0;
        }
        if (next == 6) snapshot.checksum = out->checksum;
        start = now;
        debug_pc_us = bare_debug_cpu_us = 0;
        phase = next == 6 ? 0 : next;
        bare_debug_measuring = phase != 0;
    } else {
        if (bare_debug_measuring && bare_time_us()-start > 120000000) {
            bare_debug_measuring = false;
            phase = 0;
        }
        return;
    }
    memcpy((uint8_t *)out+4, (uint8_t *)&snapshot+4, sizeof(snapshot)-4);
    __atomic_store_n(&out->state, DBG_READY, __ATOMIC_RELEASE);
}
#endif
