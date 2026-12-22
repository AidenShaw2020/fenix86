/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Separate entry point on the diagnostic floppy, selected by the installer. */
#include "debug-report.h"
static DebugReport *const report = (void *)DEBUG_ADDR;
static const char *const debug_names[] = {"Computer Info", "CPU speed", "RAM performance",
    "Host timer", "ACPI events", "Run all", "Export selected", "Export all", "Restart computer"};

static bool request(unsigned cmd)
{
    unsigned start = ticks;
    __atomic_store_n(&report->state, cmd, __ATOMIC_RELEASE);
    while (__atomic_load_n(&report->state, __ATOMIC_ACQUIRE) != DBG_READY) {
        if (ticks - start > 18*12) return false;
        __asm__ volatile("" ::: "memory");
    }
    return true;
}

static void debug_panel(const char *title)
{
    debug_cursor(false);
    backdrop();
    panel(78,48,386,title);
    log_line(title);
}
static bool debug_back(int key)
{
    return key == ENTER || skip(key) ||
        (key == 256 && debug_pointer.x >= 237 && debug_pointer.x < 403 &&
         debug_pointer.y >= 377 && debug_pointer.y < 412);
}

static void debug_wait(void)
{
    pill(237,377,166,35,BLUE);
    center(386,"Back",WHITE);
    debug_cursor(true);
    log_line("Debug result ready");
    for (;;) {
        if (debug_back(poll())) { debug_cursor(false); return; }
        __asm__ volatile("hlt");
    }
}

/* Preserve the same guest workload, iteration counts and checksum as the
 * calibration fixture. Time each phase on the host, outside the guest PIT. */
static unsigned benchmark(bool batch)
{
    debug_panel("RAM PERFORMANCE");
    center(163,"Running five workloads...",PHOSPHOR);
    debug_cursor(true);
    unsigned x = 123;
    uint8_t *buf = (void *)0x200000;
    for (unsigned n=0; n<65536; ++n) buf[n]=(n*37u)^(n>>6);
    for (unsigned phase=1; phase<=6; ++phase) {
        if (phase == 6) report->checksum = x;
        if (!request(DBG_START+phase-1)) { request(DBG_STOP); return FAIL; }
        if (phase==1) {
            for (unsigned n=0;n<500000;n++) x=(x^(x>>7))*1664525u+1013904223u;
        }
        if (phase==2) {
            for (unsigned n=0;n<180000;n++) {
                x^=buf[x&65535]; x+=n;
                buf[(n*177)&65535]=x;
            }
        }
        if (phase==3) {
            for (unsigned n=0;n<128;n++) {
                unsigned char *s=buf,*d=buf+65536;
                unsigned count=16384;
                __asm__ volatile("rep movsl":"+S"(s),"+D"(d),"+c"(count)::"memory");
            }
        }
        if (phase==4) {
            for (unsigned n=0;n<262144;n++) {
                unsigned c=buf[n&65535];
                unsigned p=n-(1+(x&32767));
                for (unsigned j=0;j<4;j++) buf[(n*4+j)&65535]=buf[(p+j)&65535];
                x=(x>>1)^(c*127);
            }
        }
        if (phase==5) {
            for (unsigned n=0;n<128*1024;n++) {
                x^=buf[n&65535];
                for (int j=0;j<8;j++) x=(x>>1)^(0xedb88320u & -(x&1));
            }
        }
        __asm__ volatile("" : "+r"(x)::"memory");
        if (skip(poll())) { request(DBG_STOP); return SKIP; }
    }
    debug_cursor(false);
    static const char *const names[] = {"ALU", "Random", "REP MOVS", "Backrefs", "CRC32"};
    fill(90,105,460,256,DIM);
    label(114,112,"Workload        Time (us)     CPU %    PC %   Host %",PHOSPHOR);
    for (unsigned i=0; i<5; ++i) {
        int y = 153 + i*30;
        DebugTiming t = report->times[i];
        label(114,y,names[i],WHITE);
        quantity(242,y,t.us);
        quantity(355,y,t.cpu);
        quantity(426,y,t.pc);
        quantity(489,y,t.host);
    }
    bool ok = x == 3963011221u;
    center(326,ok ? "Checksum verified" : "Checksum mismatch",ok ? GREEN : RED);
    log_line(ok ? "RAM benchmark verified" : "RAM benchmark failed");
    if (!batch) debug_wait();
    return ok ? PASS : FAIL;
}

static void reading(int row, const char *name, unsigned value)
{
    int y = 112+row*32;
    label(126,y,name,PHOSPHOR);
    char str[12], *p = str+11;
    *p = 0;
    do { *--p = '0'+value%10; value/=10; } while (value);
    fill(380,y,126,16,DIM);
    label(380,y,p,WHITE);
}

static unsigned debug_clock(bool batch)
{
    debug_panel("HOST TIMER");
    if (!request(DBG_CLOCK)) return FAIL;
    label(126,112,"Clock source",PHOSPHOR);
    label(380,112,report->fast ? "TSC":"Reference",WHITE);
    reading(1,"Samples",4096);
    reading(2,"Elapsed (us)",report->elapsed);
    reading(3,"Equal timestamps",report->gaps);
    reading(4,"Backwards steps",report->regressions);
    reading(5,"Longest gap (us)",report->longest);
    bool ok = report->elapsed && !report->regressions;
    center(333,ok ? "Monotonic clock" : "Check timer",ok ? GREEN : AMBER);
    if (!batch) debug_wait();
    return ok ? PASS : FAIL;
}

static unsigned debug_acpi(bool batch)
{
    debug_panel("ACPI EVENTS");
    unsigned last = ticks-10;
    DebugEvents previous = {0};
    bool first = true;
    pill(237,377,166,35,BLUE);
    center(386,"Back",WHITE);
    for (;;) {
        if (ticks-last >= 5) {
            last = ticks;
            if (!request(DBG_EVENTS)) return FAIL;
            DebugEvents e = report->events;
            if (!first && previous.active == e.active && previous.interrupts == e.interrupts &&
                previous.notifications == e.notifications && previous.gpes == e.gpes &&
                previous.ec_code == e.ec_code && previous.changes == e.changes) continue;
            debug_cursor(false);
            if (first) log_line("Debug result ready");
            first = false;
            previous = e;
            fill(115,112,420,16,DIM);
            label(126,112,e.active ? "SCI active" : "SCI unavailable - startup snapshot",
                  e.active ? GREEN : AMBER);
            reading(1,"SCI interrupts",e.interrupts);
            reading(2,"Notify messages",e.notifications);
            reading(3,"GPE events",e.gpes);
            reading(4,"Last GPE",e.last_gpe);
            reading(5,"Last EC query (decimal)",e.ec_code);
            reading(6,"Last change mask",e.changes);
            center(342,"Lid 1    AC 2    Button 4    Battery 8",LIGHT);
            if (batch) break;
            debug_cursor(true);
        }
        int k = poll();
        if (debug_back(k)) { debug_cursor(false); break; }
        __asm__ volatile("hlt");
    }
    return report->events.active ? PASS : UNAVAILABLE;
}

static unsigned debug_run(unsigned i, bool batch)
{
    if (!i) {
        computer_info(batch);
        InfoReport *data = (void *)REPORT_ADDR;
        return data->state == REPORT_READY && data->count ? PASS : SKIP;
    }
    if (i == 1) {
        unsigned r = processor();
        if (r == PASS) {
            report->rate = rate;
            if (!request(DBG_STOP+1)) return FAIL;
            if (!batch) debug_wait();
        }
        return r;
    }
    if (i == 2) return benchmark(batch);
    if (i == 3) return debug_clock(batch);
    return debug_acpi(batch);
}

static void debug_state(int y, unsigned state, bool focused)
{
    static const char *const labels[] = {"", "PASS", "FAIL", "SKIP", "N/A"};
    if (!state) return;
    unsigned ink = state == PASS ? GREEN : state == FAIL ? RED : AMBER;
    fill(456, y+5, 6, 6, ink);
    label(475, y, labels[state], focused ? WHITE : ink);
}

static void debug_menu(void)
{
    int sel = 0, selected = 0, old = -1;
    unsigned status[5] = {0};
    debug_mode = true;
    out(0x64, 0xa8);
    out(0x64, 0xd4);
    out(0x60, 0xf4);
    for (;;) {
        if (old < 0) {
            debug_panel("DEBUG");
            fill(107,264,426,1,GRID);
        }
        cursor(&debug_pointer,false);
        for (int i=0; i<9; ++i) {
            if (old >= 0 && i != old && i != sel) continue;
            int y = 95 + 32*i + (i>=5 ? 19 : 0);
            pill(100,y,440,28,i == sel ? BLUE : DIM);
            label(123,y+6,debug_names[i], i == sel ? WHITE : LIGHT);
            if (i<5) debug_state(y+6,status[i],i==sel);
            if (i==6) label(331,y+6,debug_names[selected],PHOSPHOR);
        }
        debug_cursor(true);
        if (old < 0) log_line("Debug menu ready");
        old = sel;
        int k;
        do { __asm__ volatile("hlt"); k = pointer_poll(&debug_pointer); } while (!k);
        if (k == 256 && debug_pointer.x >= 100 && debug_pointer.x < 540) {
            for (int i=0; i<9; ++i) {
                int y = 95 + 32*i + (i>=5 ? 19 : 0);
                if (debug_pointer.y >= y && debug_pointer.y < y+28) { sel = i; k = ENTER; }
            }
        }
        if (k == ESC) sel = 8;
        if (k == 0x48 || k == 0x50) sel = (sel + (k == 0x48 ? 8 : 1))%9;
        if (sel == 6 && (k == 0x4b || k == 0x4d)) selected = (selected+(k==0x4b?4:1))%5;
        if (k != ENTER) continue;
        cursor(&debug_pointer,false);
        old = -1;
        if (sel < 5) {
            selected = sel;
            status[sel] = debug_run(sel,false);
        } else if (sel == 5) {
            for (unsigned i = 0; i < 5; ++i) {
                debug_cursor(false);
                status[i] = debug_run(i,true);
                if (status[i] == SKIP || poll() == ESC) break;
            }
            log_line("Debug run finished");
        } else if (sel == 8) restart_dialog();
        else {
            debug_panel("EXPORT LOGS");
            center(181,sel == 6 ? debug_names[selected] : "All available results",PHOSPHOR);
            center(229,"Checking installer USB...",LIGHT);
            debug_cursor(true);
            bool ok = request(DBG_SAVE+(sel == 6 ? selected : 5));
            debug_cursor(false);
            report->result[47] = 0;
            fill(90,218,460,46,DIM);
            center(229,ok ? report->result : "Export timed out",ok && report->saved ? GREEN : AMBER);
            debug_wait();
        }
    }
}
