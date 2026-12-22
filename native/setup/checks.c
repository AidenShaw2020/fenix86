/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Fenix86 diagnostic floppy. All I/O below runs in the virtual PC. */
#include <stdint.h>
#include <stdbool.h>
#include "font8x16.h"
#include "info-report.h"

enum { BASE, DIM, GRID, PHOSPHOR, LIGHT, AMBER, RED, BLUE, WHITE, GREEN, SLATE };
enum { WAITING, PASS, FAIL, SKIP, UNAVAILABLE };
enum { ESC = 1, SPACE = 57, ENTER = 28 };
volatile unsigned ticks;
static volatile uint8_t *vga;
static unsigned pci(unsigned a);

static void vbe(uint16_t index, uint16_t value)
{
    __asm__ volatile("outw %0,%1" :: "a"(index), "d"((uint16_t)0x1ce));
    __asm__ volatile("outw %0,%1" :: "a"(value), "d"((uint16_t)0x1cf));
}

/* The diagnostic guest has Fenix86's PCI VGA with the Bochs VBE registers. */
static bool screen(void)
{
    unsigned addr = 0x80000000;
    while (addr < 0x80010000 && pci(addr) != 0x11111234)
        addr += 0x800;
    if (addr == 0x80010000) return false;
    unsigned base = pci(addr+16) & ~15u;
    if (base < 0x2000000 || base > 0xfff00000) return false;
    unsigned cmd = pci(addr+4);
    __asm__ volatile("outw %w0,%1" :: "a"(cmd | 2), "d"((uint16_t)0xcfc));
    vga = (void *)base;
    vbe(4, 0);
    vbe(1, 640);
    vbe(2, 480);
    vbe(3, 8);
    vbe(4, 0x41);
    return true;
}
enum { TEST_COUNT = 13, RUN_ALL = TEST_COUNT, RESTART = RUN_ALL + 1 };
static unsigned results[TEST_COUNT];
static bool automatic;

static inline void out(unsigned short port, uint8_t v)
{
    __asm__ volatile("outb %0,%1" :: "a"(v), "Nd"(port));
}
static inline uint8_t in(unsigned short port)
{
    uint8_t v;
    __asm__ volatile("inb %1,%0" : "=a"(v) : "Nd"(port));
    return v;
}
static void log_line(const char *s)
{
    while (*s)
        out(0x3f8, *s++);
    out(0x3f8, '\n');
}
static bool debug_mode;
static int debug_poll(void);
static int poll(void)
{
    if (debug_mode) return debug_poll();
    unsigned status = in(0x64);
    if (!(status & 1))
        return 0;
    unsigned c = in(0x60);
    return (status & 32) || (c & 128) ? 0 : (int)c;
}
static bool skip(int c) { return c == ESC || c == SPACE; }
static bool pause_ticks(unsigned n)
{
    unsigned start = ticks;
    while (ticks - start < n) {
        if (skip(poll()))
            return false;
        __asm__ volatile("hlt");
    }
    return true;
}
static void fill(int x, int y, int w, int h, unsigned color)
{
    for (int j = 0; j < h; ++j) {
        volatile uint8_t *p = vga + (y + j) * 640 + x;
        int n = w;
        __asm__ volatile("rep stosb" : "+D"(p), "+c"(n) : "a"(color) : "memory");
    }
}
static void label(int x, int y, const char *s, unsigned color)
{
    for (; *s && x <= 632; x += 8, ++s)
        for (int j = 0; j < 16; ++j) {
            uint8_t b = font_8x16[16 * (unsigned char)*s + j];
            for (int i = 0; i < 8; ++i)
                if (b & (1 << i))
                    vga[(y + j) * 640 + x + i] = color;
        }
}
static void center(int y, const char *s, unsigned color)
{
    int len = 0;
    while (s[len]) ++len;
    label(320 - 4*len, y, s, color);
}

/* Draw the test patterns in a double-size viewport with native text. */
static void box(int x, int y, int w, int h, unsigned color)
{
    fill(x*2, 40+y*2, w*2, h*2, color);
}
static void text(int x, int y, const char *s, unsigned color)
{
    label(2*x, 40+2*y, s, color);
}
/* Radius in pixels, evaluated at pixel centres. Anti-alias the edge
 * against the panel colour using the four extra palette ramps. */
static void arc_rect(int x, int y, int w, int h, int r, unsigned color)
{
    if (2*r > h) r = h/2;
    if (2*r > w) r = w/2;
    fill(x,y+r,w,h-2*r,color);
    int d = r;
    for (int j = 0; j < r; ++j) {
        int dy = 2*(r-j)-1;
        while (d && (2*(r-d)+1)*(2*(r-d)+1) + dy*dy <= 4*r*r) --d;
        for (int k = 0; k < 2; ++k) {
            int yy = y + (k ? h-1-j : j);
            fill(x+d,yy,w-2*d,1,color);
            if (r < 5 || (color != BLUE && color != GRID && color != DIM && color != SLATE)) continue;
            int edge = d;
            int dx = 2*(r-d)+1;
            int error = dx*dx+dy*dy-4*r*r;
            if (error <= 2*r) { --edge; }
            else { dx -= 2; error = dx*dx+dy*dy-4*r*r; }
            if (edge < 0 || error < -2*r || error > 2*r) continue;
            int ramp = color == BLUE ? 0 : color == GRID ? 1 : color == DIM ? 2 : 3;
            uint8_t c = 128 + ramp*16 + (2*r-error)*15/(4*r);
            vga[yy*640+x+edge] = vga[yy*640+x+w-1-edge] = c;
        }
    }
}
static void rounded(int x, int y, int w, int h, unsigned color)
{
    arc_rect(x,y,w,h,10,color);
}
static void pill(int x, int y, int w, int h, unsigned color)
{
    arc_rect(x,y,w,h,h/2,color);
}
static void panel(int x, int y, int h, const char *title)
{
    int w = 640 - x*2, len = 0;
    while (title[len]) ++len;
    arc_rect(x, y, w, h, 13, GRID);
    arc_rect(x+1, y+1, w-2, h-2, 12, DIM);
    rounded(x+1, y+1, w-2, 32, SLATE);
    rounded(308-4*len, y+5, len*8+24, 24, DIM);
    center(y+9, title, WHITE);
}
/* Same 2x font, placement and fading rules as pc/osd.c::draw_wordmark. */
static void backdrop(void)
{
    fill(0,0,640,480,BASE);
    for (unsigned i = 0; i < 7; ++i) {
        const uint8_t *glyph = font_8x16 + 16*(unsigned)"Fenix86"[i];
        for (int j = 0; j < 16; ++j)
            for (int k = 0; k < 8; ++k)
                if (glyph[j] & (1u<<k)) fill(264+16*i+2*k,444+2*j,2,2,i<5 ? LIGHT : 11);
    }
    for (int i = 0; i < 96; ++i)
        vga[460*640+246-i] = vga[460*640+394+i] = 192+i/2;
}

static void hud(const char *title)
{
    backdrop();
    panel(10, 48, 386, title + 7);
    log_line(title);
}
static unsigned confirm(const char *s)
{
    box(6, 144, 308, 28, DIM);
    center(344, s, PHOSPHOR);
    int choice = 0, painted = 0;
    log_line("B86 confirm");
    for (;;) {
        static const char *const labels[] = {"Yes", "No", "Skip"};
        if (painted != choice+1) {
            for (int i = 0; i < 3; ++i) {
                pill(202+i*82, 384, 72, 28, choice == i ? BLUE : GRID);
                label(226+i*82, 390, labels[i], WHITE);
            }
            painted = choice+1;
        }
        int c = poll();
        if (c == 0x4b || c == 0x48) choice = (choice+2)%3;
        if (c == 0x4d || c == 0x50) choice = (choice+1)%3;
        if (c == ENTER) return choice+1;
        if (skip(c)) return SKIP;
        __asm__ volatile("hlt");
    }
}
static unsigned video(void)
{
    hud("01  /  VGA 2D");
    log_line("VGA 2D CPU");
    for (int i = 0; i < 7; ++i)
        box(13 + i * 42, 34, 42, 48, ((int[]){WHITE, AMBER, PHOSPHOR, GREEN, BLUE, RED, BASE})[i]);
    for (int i = 0; i < 32; ++i)
        box(16 + i * 9, 86, 9, 18, 32 + i);
    for (int x = 0; x < 36; ++x)
        for (int y = 0; y < 4; ++y)
            box(16 + 8*x, 108 + 8*y, 8, 8, (x+y)&1 ? WHITE : BASE);
    if (vga[120*640+46] != WHITE || vga[120*640+480] != RED)
        return FAIL;
    return confirm("Color bars, gray ramp and checker?");
}

static unsigned pci(unsigned a)
{
    __asm__ volatile("outl %0,%1" :: "a"(a), "d"((uint16_t)0xcf8));
    __asm__ volatile("inl %1,%0" : "=a"(a) : "d"((uint16_t)0xcfc));
    return a;
}

/* Same emulated Voodoo2 path as native/tests/voodoo2.S. Leave VGA
 * selected and inspect the back buffer without swapping it on screen. */
static unsigned triangle(unsigned x, DrawReport *preview)
{
    unsigned addr = 0x80000000;
    while (addr < 0x80010000 && pci(addr) != 0x0002121a)
        addr += 0x800;
    if (addr == 0x80010000)
        return UNAVAILABLE;
    unsigned base = pci(addr + 16) & 0xff000000;
    if (!base)
        return UNAVAILABLE;
    unsigned command = pci(addr + 4);
    __asm__ volatile("outw %w0,%1" :: "a"(command | 2), "d"((uint16_t)0xcfc));
    pci(addr + 0x40);
    out(0xcfc, 1);
    volatile uint32_t *r = (void *)base;
    r[0x214/4] = 160;
    r[0x218/4] = 150 << 11;
    r[0x20c/4] = 639 | (480 << 16);
    r[0x210/4] = 0x1c12;
    r[0x210/4] = 0x1c10;
    r[0x118/4] = 640;
    r[0x11c/4] = 480;
    r[0x114/4] = 0x40;
    r[0x148/4] = 0xff0000;
    r[0x130/4] = 0xffff;
    r[0x110/4] = 0x4600;
    r[0x124/4] = 0;
    r[0x104/4] = 0x4100;
    r[0x110/4] = 0x4630;
    r[2] = 128+x*16; r[3] = 128; r[4] = 896+x*16;
    r[5] = 128; r[6] = 128+x*16; r[7] = 896;
    r[9] = 255 << 12;
    r[11] = 0x1234 << 12;
    r[0x080/4] = 0;
    volatile uint16_t *p = (void *)(base + 0x400000);
    if (p[16*1024+16+x] != 0x07e0 || p[60*1024+60+x] != 0xf800) return FAIL;
    for (unsigned j = 0; j < DRAW_ROWS; ++j)
        for (unsigned i = 0; i < DRAW_COLS; ++i)
            preview->sample[j][i] = (p[2*j*1024+2*i] >> 5) & 63;
    return PASS;
}

static const char *routes[2], *engine;
static unsigned win_result;
static unsigned draw_request(unsigned request)
{
    DiskReport *report = (void *)REPORT_ADDR;
    __atomic_store_n(&report->state, request, __ATOMIC_RELEASE);
    unsigned start = ticks;
    while (__atomic_load_n(&report->state, __ATOMIC_ACQUIRE) != REPORT_READY) {
        if (ticks - start > 18) return DRAW_UNKNOWN;
        __asm__ volatile("hlt" ::: "memory");
    }
    return report->count;
}

static unsigned scene(unsigned win)
{
    static const char *const paths[] = {"Unknown", "SW", "HW", "Mixed", "Virtual"};
    DrawReport *preview = (void *)REPORT_ADDR;
    hud(win ? "02  /  WINDOWS 3D" : "02  /  3D PIPELINE");
    label(52, 126, win ? "D3D / Glide backend" : "Voodoo2", AMBER);
    label(52, 156, win ? "Texture / RGB565" : "Flat / RGB565", LIGHT);
    rounded(278, 82, 316, 244, BASE);
    unsigned route = DRAW_UNKNOWN;
    for (unsigned frame = 0; frame < 16; ++frame) {
        unsigned path, check = PASS;
        if (win) {
            preview->frame = frame;
            path = draw_request(REPORT_WIN3D);
            if (path == DRAW_ABSENT) return UNAVAILABLE;
            if (path == DRAW_ERROR) return FAIL;
        } else {
            draw_request(REPORT_DRAW_BEGIN);
            check = triangle(frame, preview);
            path = draw_request(REPORT_DRAW_END);
            if (check != PASS) return check;
        }
        if (path > DRAW_VIRTUAL || !path) return FAIL;
        if (!frame) route = path;
        else if (route != path) route = DRAW_MIXED;
        if (routes[win] != paths[route]) {
            routes[win] = paths[route];
            fill(52, 208, 180, 18, DIM);
            label(52, 208, routes[win], PHOSPHOR);
            log_line(win ? "Windows 3D D3D / Glide backend" : "Voodoo2 renderer");
            log_line(routes[win]);
        }
        /* Display only sampled pixels from this frame, in the UI palette. */
        for (unsigned j = 0; j < DRAW_ROWS; ++j) {
            unsigned start = 0;
            while (start < DRAW_COLS) {
                unsigned v = preview->sample[j][start], end = start+1;
                while (end < DRAW_COLS && preview->sample[j][end] == v) ++end;
                fill(292+6*start, 96+6*j, 6*(end-start), 6, v > 48 ? AMBER : v > 19 ? BLUE : BASE);
                start = end;
            }
        }
        if (!pause_ticks(2)) return SKIP;
    }
    log_line(win ? "Windows RGB565 OK" : "Voodoo2 RGB565 OK");
    return confirm(win ? "Did the checkered triangle move?" : "Did the solid triangle move?");
}

static unsigned graphics(void)
{
    routes[0] = routes[1] = 0;
    unsigned first = scene(0);
    win_result = scene(1);
    return first;
}

static bool dsp(unsigned b)
{
    for (unsigned i = 0; i < 4096; ++i)
        if (!(in(0x22c) & 128)) {
            out(0x22c, b);
            return true;
        }
    return false;
}
/* The graph shows source data, not a claim about host speaker output. */
static void audio_panel(const char *title, const char *format)
{
    rounded(38, 101, 46, 40, BLUE);
    fill(48, 117, 6, 9, WHITE);
    for (int i = 0; i < 7; ++i) fill(54+i, 117-i, 1, 9+i*2, WHITE);
    for (int i = 0; i < 2; ++i) {
        int x = 65+i*5, y = 116-i*4;
        fill(x, y, 2, 11+i*8, PHOSPHOR);
        fill(x-2, y-2, 2, 2, PHOSPHOR);
        fill(x-2, y+11+i*8, 2, 2, PHOSPHOR);
    }
    label(100, 113, title, WHITE);
    label(412, 113, format, PHOSPHOR);
    rounded(38, 156, 564, 140, BASE);
    for (int i = 1; i < 8; ++i) fill(64+i*64, 164, 1, 124, DIM);
    for (int j = 0; j < 5; ++j) fill(54, 170+j*28, 532, 1, DIM);
    fill(64, 310, 512, 5, GRID);
}
static unsigned sound(void)
{
    hud("03  /  SOUND BLASTER");
    audio_panel("Arcade launch", "PCM    8 kHz    Mono");
    volatile uint8_t *wave = (void *)0x10000;
    unsigned phase = 0, noise = 231;
    for (int i = 0; i < 12288; ++i) {
        /* Rising motor, burst of air and a decaying twin echo. */
        phase += i < 4400 ? 800 + i : 1300 - (i - 4400) / 8;
        noise = noise * 1664525u + 1013904223u;
        int saw = ((phase >> 8) & 255) - 128;
        int hiss = (int)(noise >> 24) - 128;
        int body = (saw * (i < 4400 ? 3 : 1) + hiss * (i < 4400 ? 1 : 4)) / 9;
        int level = i < 4400 ? i + 1200 : 12288 - i;
        int echo = i > 1400 ? ((int)wave[i-1400] - 128) / 3 : 0;
        wave[i] = 128 + body * level / 7900 + echo;
    }
    /* Each bar covers exactly 96 samples of the effect. */
    unsigned char peaks[128];
    for (int i = 0; i < 128; ++i) {
        int peak = 0;
        for (int j = 0; j < 96; ++j) {
            int sample = (int)wave[i*96+j] - 128;
            if (sample < 0) sample = -sample;
            if (sample > peak) peak = sample;
        }
        peaks[i] = 1 + peak/2;
        fill(64+i*4, 226-peaks[i], 3, 2*peaks[i], GRID);
    }
    log_line("PCM waveform ready");
    out(0x226, 1);
    if (!pause_ticks(1)) { out(0x226, 0); return SKIP; }
    out(0x226, 0);
    if (!pause_ticks(1)) return SKIP;
    if (!(in(0x22e) & 128) || in(0x22a) != 0xaa)
        return UNAVAILABLE;
    out(10, 5); out(12, 0); out(2, 0); out(2, 0); out(3, 255);
    out(3, 47); out(0x83, 1); out(11, 0x49); out(10, 1);
    bool ok = dsp(0xd1) && dsp(0x41) && dsp(31) && dsp(64) && dsp(0xc0) &&
              dsp(0) && dsp(255) && dsp(47);
    bool done = ok;
    unsigned began = ticks;
    int painted = 0;
    while (done && painted < 128) {
        unsigned elapsed = ticks-began;
        int target = elapsed >= 28 ? 128 : (int)(elapsed*128/28);
        for (; painted < target; ++painted) {
            int h = peaks[painted], x = 64+4*painted;
            fill(x, 226-h, 3, 2*h, PHOSPHOR);
            fill(x, 226-h, 3, 2, WHITE);
            fill(x, 310, 4, 5, BLUE);
        }
        if (painted < 128) done = pause_ticks(1);
    }
    unsigned duration = ticks-began;
    if (done && duration < 31) done = pause_ticks(31-duration);
    dsp(0xd0); dsp(0xd3); out(10, 5); in(0x22e);
    return !ok ? FAIL : !done ? SKIP : confirm("Did you hear the launch effect?");
}

static void fm(unsigned reg, unsigned value)
{
    unsigned port = reg >= 256 ? 0x38a : 0x388;
    out(port, reg);
    for (int i = 0; i < 6; ++i) in(0x388);
    out(port+1, value);
    for (int i = 0; i < 35; ++i) in(0x388);
}
static unsigned music(void)
{
    hud("04  /  OPL3 STEREO");
    audio_panel("Night drive", "OPL3    FM    Stereo");
    static const unsigned tune[] = {435,517,581,0,690,651,581,517, 387,435,517,0,581,0,517,387,
                                    345,435,517,581,651,0,581,517, 435,387,345,0,345,0,0,0};
    static const unsigned bass[] = {435,651,387,581,345,517,387,345};
    for (int i = 0; i < 32; ++i) {
        int x = 64+16*i;
        if (tune[i]) rounded(x, 257-tune[i]/8, 14, 8, GRID);
        if (!(i&1)) rounded(x, 298-bass[i/4]/12, 30, 8, GRID);
    }
    label(72, 333, "Left   Melody", PHOSPHOR);
    label(448, 333, "Right   Bass", AMBER);
    log_line("FM score ready");
    /* YMF262 NEW mode. Melody in bank 0 on the left, bass in bank 1
     * on the right. OPL2 register aliasing cannot produce this duet. */
    fm(0x105, 1);
    fm(0x104, 0);
    for (int ch = 0; ch < 2; ++ch) {
        unsigned bank = ch << 8;
        fm(0x20+bank, 0x21+ch); fm(0x23+bank, 0x21);
        fm(0x40+bank, ch ? 0x1e : 0x26); fm(0x43+bank, ch ? 0x0c : 9);
        fm(0x60+bank, 0xf4); fm(0x63+bank, 0xf4);
        fm(0x80+bank, 0x48); fm(0x83+bank, 0x48);
        fm(0xc0+bank, ch ? 0x22 : 0x12);
    }
    for (int i = 0; i < 32; ++i) {
        unsigned n = tune[i], b = bass[i/4];
        if (n) {
            rounded(64+16*i, 257-n/8, 14, 8, PHOSPHOR);
            fm(0xa0, n);
            fm(0xb0, 0x30 | (n >> 8));
        }
        if (!(i & 1)) {
            rounded(64+16*i, 298-b/12, 30, 8, AMBER);
            fm(0x1a0, b);
            fm(0x1b0, 0x28 | (b >> 8));
        }
        fill(64+16*i, 310, 16, 5, BLUE);
        bool done = pause_ticks(3);
        fm(0xb0, 0x10 | (n >> 8));
        if (!done || (i & 1)) fm(0x1b0, 0x08 | (b >> 8));
        if (!done) { fm(0x105, 0); return SKIP; }
    }
    fm(0x105, 0);
    return confirm("Melody on the left and bass on the right?");
}
static unsigned keyboard(void)
{
    hud("05  /  KEYBOARD");
    center(140, "Press these keys in order", PHOSPHOR);
    static const char *const labels[] = {"A", "B", "C", "Enter"};
    for (int i = 0; i < 4; ++i) {
        rounded(84+120*i, 195, 110, 82, SLATE);
        label((i == 3 ? 119 : 135)+120*i, 228, labels[i], LIGHT);
    }
    const unsigned keys[] = {30,48,46,ENTER};
    for (unsigned i = 0; i < 4; ++i) {
        rounded(84+120*i, 195, 110, 82, BLUE);
        label((i == 3 ? 119 : 135)+120*i, 228, labels[i], WHITE);
        unsigned start = ticks;
        for (;;) {
            int c = poll();
            if (skip(c)) return SKIP;
            if (c == (int)keys[i]) break;
            if (ticks - start > 182) return FAIL;
            __asm__ volatile("hlt");
        }
        fill(100+120*i, 295, 78, 4, GREEN);
    }
    return PASS;
}
static unsigned mouse(void)
{
    hud("06  /  MOUSE");
    center(109, "Move the pointer, then click the left button", PHOSPHOR);
    rounded(19, 143, 602, 244, GRID);
    rounded(21, 145, 598, 240, DIM);
    out(0x64, 0xa8); out(0x64, 0xd4); out(0x60, 0xf4);
    int x = 160, y = 100, p = 0;
    bool moved = false;
    uint8_t packet[3];
    unsigned start = ticks, result = UNAVAILABLE;
    box(x, y, 5, 5, AMBER);
    log_line("Mouse ready");
    while (ticks-start < 218) {
        int status = in(0x64);
        if (!(status & 1)) { __asm__ volatile("hlt"); continue; }
        uint8_t c = in(0x60);
        if (!(status & 32)) {
            if (skip(c)) { result = SKIP; break; }
            continue;
        }
        if (!p && (c == 0xfa || !(c & 8))) continue;
        packet[p++] = c;
        if (p != 3) continue;
        p = 0;
        result = FAIL;
        box(x, y, 5, 5, DIM);
        x += (int8_t)packet[1];
        y -= (int8_t)packet[2];
        if (x < 12) x = 12;
        if (x > 303) x = 303;
        if (y < 56) y = 56;
        if (y > 163) y = 163;
        box(x, y, 5, 5, AMBER);
        moved |= packet[1] || packet[2];
        if (moved && (packet[0]&1)) { result = PASS; break; }
    }
    out(0x64, 0xd4); out(0x60, 0xf5);
    return result;
}


static unsigned rate, tested;
static void metric(int x, int y, unsigned n, const char *unit)
{
    char buf[12];
    char *end = buf + 11;
    *end = 0;
    do { *--end = '0' + n % 10; n /= 10; } while (n);
    text(x, y, end, WHITE);
    text(x + (buf + 12 - end)*4, y, unit, PHOSPHOR);
    log_line(end);
    log_line(unit);
}

static void debug_cursor(bool show);
static unsigned processor(void)
{
    hud("07  /  CPU SPEED");
    static const char *const modes[] = {"Unknown", "SW", "VT-x", "AMD-V"};
    unsigned mode = draw_request(REPORT_CPU_ENGINE);
    engine = modes[mode <= 3 ? mode : 0];
    center(130, engine, PHOSPHOR);
    log_line(engine);
    center(161, "Integer benchmark", WHITE);
    rounded(82, 202, 476, 74, BASE);
    center(231, "Measuring...", LIGHT);
    center(325, "Shift, XOR and multiply", LIGHT);
    if (debug_mode) debug_cursor(true);
    rate = 0;
    if (!pause_ticks(1)) return SKIP;
    unsigned start = ticks, total = 0, x = 1;
    do {
        for (int j = 0; j < 256; ++j)
            x = (x ^ (x >> 7)) * 1664525u + 1013904223u;
        __asm__ volatile("" : "+r"(x));
        total += 256;
        if (skip(poll())) return SKIP;
    } while (ticks - start < 18 && total < 0x0fffffff);
    if (debug_mode) debug_cursor(false);
    unsigned elapsed = ticks - start;
    if (!elapsed) return FAIL;
    rate = (total / elapsed * 182u) / 10u;
    fill(102, 222, 436, 40, BASE);
    metric(118, 95, rate, "iterations/s");
    return debug_mode || pause_ticks(24) ? PASS : SKIP;
}

static unsigned memory(void)
{
    hud("08  /  GUEST RAM");
    center(116, "32 MiB guest memory", WHITE);
    center(144, "30 MiB tested, first and last MiB reserved", PHOSPHOR);
    for (int i = 0; i < 4; ++i) {
        label(58, 194+i*34, ((const char *[]){"Write", "Verify", "Invert", "Verify"})[i], LIGHT);
        for (int j = 0; j < 30; ++j) fill(154+j*14, 195+i*34, 11, 14, GRID);
    }
    tested = 0;
    /* Write all pages before the read pass to catch mirrored blocks. */
    for (unsigned pass = 0; pass < 4; ++pass) {
        for (unsigned i = 0; i < 480; ++i) {
            unsigned *p = (void *)(0x100000 + (i << 16));
            unsigned n = 16384, pattern = (pass & 2 ? 0x55555555 : 0xaaaaaaaa) ^ i;
            if (skip(poll())) return SKIP;
            if (pass & 1) {
                unsigned char ok;
                __asm__ volatile("cld; repe scasl; sete %0" : "=q"(ok), "+D"(p), "+c"(n)
                                 : "a"(pattern) : "memory", "cc");
                if (!ok) return FAIL;
            } else {
                __asm__ volatile("cld; rep stosl" : "+D"(p), "+c"(n) : "a"(pattern) : "memory");
            }
            if ((i & 15) == 15) {
                fill(154+(i/16)*14, 195+pass*34, 11, 14, pass&1 ? GREEN : BLUE);
                if (pass == 3) ++tested;
            }
        }
    }
    metric(129, 158, tested, "MiB verified");
    return pause_ticks(18) ? PASS : SKIP;
}

static bool ready(unsigned mask)
{
    unsigned start = ticks;
    do {
        unsigned s = in(0x1f7);
        if (!(s & 0x80))
            return !(s & 1) && (s & mask) == mask;
    } while (ticks - start < 18);
    return false;
}

static unsigned disk(void)
{
    hud("09  /  IDE DISK");
    center(130, "Temporary 2 MiB RAM disk", PHOSPHOR);
    center(160, "32 sectors    /    16 KiB", WHITE);
    label(62, 224, "Write", LIGHT);
    label(62, 274, "Read", LIGHT);
    for (int i = 0; i < 32; ++i) {
        fill(138+14*i, 222, 11, 20, GRID);
        fill(138+14*i, 272, 11, 20, GRID);
    }
    if (!pause_ticks(9)) return SKIP;
    out(0x1f6, 0xe0);
    if (in(0x1f7) == 255 || !ready(0x40)) return UNAVAILABLE;
    uint16_t sector[256];
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned lba = 1; lba <= 32; ++lba) {
            if (skip(poll())) return SKIP;
            out(0x1f2, 1); out(0x1f3, lba); out(0x1f4, 0); out(0x1f5, 0);
            out(0x1f7, pass ? 0x20 : 0x30);
            if (!ready(8)) return FAIL;
            uint16_t *p = sector;
            unsigned n = 256;
            if (!pass) {
                for (unsigned j = 0; j < 256; ++j) sector[j] = (lba << 8) | j;
                __asm__ volatile("rep outsw" : "+S"(p), "+c"(n) : "d"((uint16_t)0x1f0) : "memory");
            } else {
                __asm__ volatile("rep insw" : "+D"(p), "+c"(n) : "d"((uint16_t)0x1f0) : "memory");
                for (unsigned j = 0; j < 256; ++j)
                    if (sector[j] != ((lba << 8) | j)) return FAIL;
            }
            if (!ready(0x40)) return FAIL;
            fill(138+(lba-1)*14, 222+pass*50, 11, 20, pass ? GREEN : BLUE);
        }
    }
    center(352, "Readback verified", GREEN);
    log_line("IDE readback OK");
    return pause_ticks(15) ? PASS : SKIP;
}

static void quantity(int x, int y, unsigned value)
{
    char buf[12], *p = buf + 11;
    *p = 0;
    if (!value) *--p = '-';
    while (value) { *--p = '0' + value % 10; value /= 10; }
    label(x, y, p, WHITE);
}

static unsigned storage_report(unsigned request)
{
    DiskReport *report = (void *)REPORT_ADDR;
    bool disk = request == REPORT_REQUEST, floppy = request == REPORT_FLOPPY;
    hud(disk ? "10  /  NATIVE DISK TEST" : floppy ? "11  /  FLOPPY" : "12  /  CD-ROM");
    center(220, disk ? "Checking physical disks..." : "Checking host drives and media...", PHOSPHOR);
    __asm__ volatile("hlt" ::: "memory");
    __atomic_store_n(&report->state, request, __ATOMIC_RELEASE);
    unsigned start = ticks;
    while (__atomic_load_n(&report->state, __ATOMIC_ACQUIRE) != REPORT_READY) {
        if (skip(poll())) return SKIP;
        if (ticks - start > 18*60) return UNAVAILABLE;
        __asm__ volatile("hlt" ::: "memory");
    }
    unsigned n = report->count, pos = 0;
    if (n > DISK_RESULTS) return FAIL;
    while (pos+1 < n && report->failed && !report->results[pos].reason[0]) ++pos;
    if (!disk && !report->failed)
        while (pos+1 < n && !report->results[pos].reads) ++pos;
    unsigned status = !n || (!disk && !report->installed) ? UNAVAILABLE : report->failed ? FAIL : PASS;
    fill(16, 90, 608, 280, DIM);
    rounded(22, 98, 596, 26, SLATE);
    label(32, 103, disk ? "Disk" : "Drive", LIGHT);
    label(140, 103, floppy ? "KiB" : "MiB", LIGHT);
    label(232, 103, "Sector", LIGHT);
    label(308, 103, "First", LIGHT);
    label(374, 103, "Middle", LIGHT);
    label(440, 103, "Last", LIGHT);
    if (disk) label(496, 103, "Fenix86", LIGHT);
    label(560, 103, "Result", LIGHT);
    pill(230, 388, 180, 30, BLUE);
    center(395, "Back", WHITE);
    if (!n) center(212, "No native disk detected", AMBER);
    unsigned painted = ~0u;
    start = ticks;
    for (;;) {
        if (painted != pos) {
            unsigned first = pos < 8 ? 0 : pos-7;
            for (unsigned j = first; j < n && j < first+8; ++j) {
                DiskResult *r = &report->results[j];
                int y = 134 + 24*(j-first);
                rounded(22, y-4, 596, 23, j == pos ? BLUE : DIM);
                label(32, y, r->drive, WHITE);
                quantity(140, y, r->mib);
                bool absent = !disk && !r->reads && !r->reason[0];
                quantity(232, y, absent ? 0 : r->sector);
                for (unsigned k = 0; k < 3; ++k)
                    label(312+66*k, y, r->reads > k ? "OK" : "-", r->reads > k ? GREEN : LIGHT);
                if (disk) label(504, y, r->installed ? "Yes" : "-", PHOSPHOR);
                label(566, y, absent ? "N/A" : r->reason[0] ? "FAIL" : "PASS", absent ? LIGHT : r->reason[0] ? AMBER : GREEN);
            }
            fill(22, 328, 596, 48, DIM);
            if (n) {
                DiskResult *r = &report->results[pos];
                if (!disk && !r->reads && !r->reason[0])
                    center(335, "No readable medium or drive available", AMBER);
                else center(335, r->reason[0] ? r->reason : r->installed ?
                       "Fenix86 header verified" : "Disk read completed", r->reason[0] ? AMBER : GREEN);
                if (n > 8) center(357, "More drives available", LIGHT);
            }
            if (painted == ~0u) log_line(disk ? "native disk table ready" : floppy ? "floppy table ready" : "CD table ready");
            painted = pos;
        }
        int c = poll();
        if (c == ENTER || c == ESC || (automatic && ticks-start >= 54)) return status;
        if (c == SPACE) return SKIP;
        if (c == 0x48 && pos) --pos;
        if (c == 0x50 && pos+1 < n) ++pos;
        __asm__ volatile("hlt");
    }
}

/* The pointer is a small saved rectangle, restored before repainting a page. */
typedef struct {
    int x, y, bytes;
    bool visible, pressed;
    uint8_t packet[3], saved[9*13];
} Pointer;

static void cursor(Pointer *p, bool show)
{
    if (p->visible == show) return;
    p->visible = show;
    for (int j = 0; j < 13; ++j) {
        for (int i = 0; i < 9; ++i) {
            unsigned k = j*9+i, at = (p->y+j)*640 + p->x+i;
            if (!show) vga[at] = p->saved[k];
            else {
                p->saved[k] = vga[at];
                if (i <= j && (j < 9 || i <= 12-j))
                    vga[at] = i == 0 || i == j || j >= 9 ? BASE : WHITE;
            }
        }
    }
}

static Pointer debug_pointer = {.x=320, .y=240};
static void debug_cursor(bool show) { cursor(&debug_pointer, show); }

static int pointer_poll(Pointer *p)
{
    for (int i = 0; i < 32; ++i) {
        unsigned status = in(0x64);
        if (!(status & 1)) break;
        uint8_t c = in(0x60);
        if (!(status & 32)) {
            if (!(c & 128)) return c;
            continue;
        }
        if (!p->bytes && (c == 0xfa || !(c & 8))) continue;
        p->packet[p->bytes++] = c;
        if (p->bytes != 3) continue;
        p->bytes = 0;
        cursor(p, false);
        p->x += (int8_t)p->packet[1];
        p->y -= (int8_t)p->packet[2];
        if (p->x < 0) p->x = 0;
        if (p->x > 631) p->x = 631;
        if (p->y < 0) p->y = 0;
        if (p->y > 467) p->y = 467;
        cursor(p, true);
        bool click = !p->pressed && (p->packet[0]&1);
        p->pressed = p->packet[0]&1;
        if (click) return 256;
    }
    return 0;
}


static int debug_poll(void) { return pointer_poll(&debug_pointer); }

/* Present complete scanlines from guest scratch RAM. Never erase a visible
 * cell before its replacement is ready. This screen runs outside RAM tests. */
static void present(volatile uint8_t *screen, int x, int y, int width, int height)
{
    for (int j = 0; j < height; ++j) {
        unsigned offset = (y+j)*640+x, words = width/4;
        volatile uint8_t *dst = screen+offset, *src = vga+offset;
        __asm__ volatile("rep movsl" : "+S"(src), "+D"(dst), "+c"(words) :: "memory");
    }
}

static void computer_info(bool batch)
{
    InfoReport *info = (void *)REPORT_ADDR;
    backdrop();
    panel(64, 48, 386, "COMPUTER INFO");
    log_line("COMPUTER INFO");
    center(207, "Reading host information...", PHOSPHOR);
    __atomic_store_n(&info->state, REPORT_INFO, __ATOMIC_RELEASE);
    const unsigned start = ticks;
    while (__atomic_load_n(&info->state, __ATOMIC_ACQUIRE) != REPORT_READY) {
        if (skip(poll())) return;
        if (ticks - start > 18*60) break;
        __asm__ volatile("hlt" ::: "memory");
    }
    unsigned n = info->state == REPORT_READY && info->count <= INFO_LINES ? info->count : 0;
    if (batch) return;
    int focus = 1, focus_drawn = -1;
    /* Keep a device and its details on one page whenever they fit. */
    enum { ROWS = 12 };
    uint8_t offsets[INFO_LINES + 2] = {0};
    unsigned pages = 0, page = 0, painted = ~0u;
    do {
        unsigned end = offsets[pages] + ROWS;
        if (end > n) end = n;
        if (end < n) {
            unsigned group = end;
            while (group > offsets[pages] &&
                   (!info->line[group].key[0] || info->line[group].key[0] == ' ')) --group;
            if (group > offsets[pages]) end = group;
        }
        offsets[++pages] = end;
    } while (offsets[pages] < n);
    for (;;) {
        bool repaint = page != painted;
        bool visible = true;
        volatile uint8_t *screen = vga;
        if (repaint || focus_drawn != focus) {
            cursor(&debug_pointer, false);
            vga = (void *)0x300000;
        }
        if (repaint) {
            fill(68, 88, 504, 339, DIM);
            rounded(74, 93, 492, 25, SLATE);
            label(83, 97, "Host", LIGHT);
            label(212, 97, "Detected value", LIGHT);
            if (n) {
                label(460, 97, "Page", LIGHT);
                quantity(500, 97, page+1);
                label(520, 97, "/", LIGHT);
                quantity(538, 97, pages);
            } else center(209, "Host information unavailable", AMBER);
            for (unsigned i = offsets[page]; i < offsets[page+1]; ++i) {
                InfoLine *line = &info->line[i];
                line->key[sizeof(line->key)-1] = 0;
                line->value[44] = 0;
                int y = 124 + 21*(i-offsets[page]);
                bool pci = line->value[2] == ':' && line->value[5] == '.' && line->value[13] == ':';
                label(83, y, line->key, pci ? AMBER : PHOSPHOR);
                label(212, y, line->value, WHITE);
            }
            focus_drawn = -1;
        }
        if (focus != focus_drawn) {
            fill(84,382,472,38,DIM);
            static const char *const labels[] = {"Previous", "Back", "Next"};
            for (int j = 0; j < 3; ++j) {
                bool enabled = j == 0 ? page > 0 : j == 1 || page+1 < pages;
                int x = 88+j*161;
                pill(x,385,142,32,focus == j ? BLUE : GRID);
                label(x+(j ? 55 : 39),393,labels[j], enabled ? WHITE : 12);
            }
            if (painted == ~0u) present(screen,68,88,504,339);
            else {
                if (repaint) {
                    present(screen,496,96,24,18);
                    for (int i=0; i<ROWS; ++i) present(screen,80,124+i*21,488,16);
                }
                for (int i=0; i<3; ++i)
                    if (repaint || i == focus || i == focus_drawn) present(screen,88+161*i,385,144,32);
            }
            vga = screen;
            cursor(&debug_pointer, visible);
            focus_drawn = focus;
            painted = page;
            if (repaint) log_line("Computer info page");
        }
        int k = pointer_poll(&debug_pointer);
        if (k == 256 && debug_pointer.y >= 385 && debug_pointer.y < 417) {
            for (int i = 0; i < 3; ++i) {
                int x = 88+i*161;
                if (debug_pointer.x >= x && debug_pointer.x < x+142 &&
                    (i == 0 ? page > 0 : i == 1 || page+1 < pages)) {
                    focus = i;
                    k = ENTER;
                }
            }
        }
        if (k == ESC || (k == ENTER && focus == 1)) break;
        if (k == 0x48 || k == 0x4b || k == 0x50 || k == 0x4d || k == 15) {
            int dir = k == 0x48 || k == 0x4b ? 2 : 1;
            do { focus = (focus+dir)%3; }
            while ((!focus && !page) || (focus == 2 && page+1 == pages));
        }
        if ((k == 0x49 || (k == ENTER && focus == 0)) && page) --page;
        if ((k == 0x51 || (k == ENTER && focus == 2)) && page+1 < pages) ++page;
        if ((!page && !focus) || (page+1 == pages && focus == 2)) focus = 1;
        __asm__ volatile("hlt" ::: "memory");
    }
    cursor(&debug_pointer, false);
}

static unsigned native_disk(void) { return storage_report(REPORT_REQUEST); }
static unsigned floppy_drive(void) { return storage_report(REPORT_FLOPPY); }
static unsigned cd_drive(void) { return storage_report(REPORT_CD); }
static bool nic_present(void) { return *(volatile uint8_t *)0x7df4 == 1; }

static unsigned ethernet(void)
{
    hud("13  /  ETHERNET");
    center(120, "NE2000 packet memory", WHITE);
    center(151, "Offline test. No frames sent.", LIGHT);
    rounded(58, 200, 524, 44, SLATE);
    rounded(58, 253, 524, 44, SLATE);
    label(80, 214, "Host driver", WHITE);
    label(80, 267, "Packet RAM", WHITE);
    bool bound = nic_present();
    label(382, 214, bound ? "Attached" : "Unavailable", bound ? GREEN : AMBER);
    log_line(bound ? "Host NIC attached" : "Host NIC unavailable");
    if (!bound) {
        label(382, 267, "N/A", AMBER);
        center(349, "No supported Ethernet controller", AMBER);
        return pause_ticks(28) ? UNAVAILABLE : SKIP;
    }
    if (!pause_ticks(10)) return SKIP;
    out(0x300, 0x21);
    out(0x30e, 0x48);
    out(0x30c, 0x20);
    out(0x300, 0x22);
    bool ok = true;
    for (int pass = 0; pass < 2; ++pass) {
        out(0x307, 0x40);
        out(0x308, 0); out(0x309, 0x40);
        out(0x30a, 0); out(0x30b, 1);
        out(0x300, pass ? 0x0a : 0x12);
        for (unsigned j = 0; j < 256; ++j) {
            if (!pass) out(0x310, j ^ 0x5a);
            else ok &= in(0x310) == (j ^ 0x5a);
        }
        ok &= !!(in(0x307) & 0x40);
    }
    out(0x300, 0x21);
    log_line(ok ? "NE2000 RAM OK" : "NE2000 RAM mismatch");
    label(382, 267, ok ? "256 bytes verified" : "Readback error", ok ? GREEN : RED);
    center(349, "Cable and network untested", LIGHT);
    if (!pause_ticks(30)) return SKIP;
    return ok ? PASS : FAIL;
}

static void restart_dialog(void)
{
    panel(116, 161, 158, "Restart computer?");
    center(216, "Remove USB to boot the normal disk.", LIGHT);
    int focus = 0, painted = -1;
    log_line("Restart computer");
    for (unsigned start = ticks; ticks - start < 455;) {
        if (painted != focus) {
            if (debug_mode) debug_cursor(false);
            pill(150, 260, 160, 34, focus ? GRID : BLUE);
            pill(330, 260, 160, 34, focus ? BLUE : GRID);
            label(206, 269, "Cancel", WHITE);
            label(382, 269, "Restart", WHITE);
            painted = focus;
        }
        if (debug_mode) debug_cursor(true);
        int answer = poll();
        if (answer == 256 && debug_pointer.y >= 260 && debug_pointer.y < 294) {
            if (debug_pointer.x >= 150 && debug_pointer.x < 310) break;
            if (debug_pointer.x >= 330 && debug_pointer.x < 490) { focus = 1; answer = ENTER; }
        }
        if (answer == ESC) break;
        if (answer == 0x4b || answer == 0x48) focus = 0;
        if (answer == 0x4d || answer == 0x50) focus = 1;
        if (answer == ENTER) {
            if (focus) out(0x64, 0xfe);
            break;
        }
        __asm__ volatile("hlt");
    }
}

#include "debug-menu.h"

static void hardware_tests(void)
{
    static const char *const names[] = {"VGA graphics  /  2D", "3D graphics", "Sound Blaster",
        "OPL3 stereo", "Keyboard", "Mouse", "CPU speed", "Guest RAM", "IDE disk (RAM)",
        "Native disk test", "Floppy", "CD-ROM", "Ethernet"};
    static const char *const states[] = {"READY", "PASS", "FAIL", "SKIP", "N/A"};
    static unsigned (*const tests[])(void) = {video, graphics, sound, music, keyboard, mouse,
                                              processor, memory, disk, native_disk, floppy_drive, cd_drive, ethernet};
    if (!nic_present()) results[TEST_COUNT-1] = UNAVAILABLE;
    static int sel;
    int old = -1;
    for (;;) {
        /* Navigation touches only the former and current highlights. */
        if (old < 0) {
            backdrop();
            panel(86, 32, 416, "HARDWARE TEST");
            fill(100, 383, 440, 1, GRID);
        }
        for (int i = 0; i <= RESTART; ++i) {
            if (old >= 0 && i != old && i != sel) continue;
            if (i >= RUN_ALL) {
                int x = i == RUN_ALL ? 100 : 326;
                pill(x, 396, 214, 36, sel == i ? BLUE : GRID);
                label(x + (i == RUN_ALL ? 55 : 43), 406, i == RUN_ALL ? "Run all tests" :
                      "Restart computer", sel == i ? WHITE : LIGHT);
                continue;
            }
            bool split = win_result != 0;
            for (int sub = 0; sub <= (i == 1 && split); ++sub) {
                int y = 80 + (split ? 21 : 23)*(i + (split && i > 1) + sub);
                unsigned fg = i == sel ? WHITE : PHOSPHOR;
                rounded(99, y-3, 442, split ? 20 : 21, i == sel ? BLUE : DIM);
                const char *name = i == 1 && split ? (sub ? "Windows 3D" : "Voodoo2") : names[i];
                label(120, y, name, i == sel ? WHITE : LIGHT);
                unsigned r = sub ? win_result : results[i];
                unsigned ink = r == PASS ? GREEN : r == FAIL ? RED : r ? AMBER : PHOSPHOR;
                fill(460, y+5, 6, 6, ink);
                label(479, y, states[r], ink);
                if (i == 0 && r == PASS) label(292, y, "CPU", fg);
                if (i == 1 && routes[sub]) label(292, y, routes[sub], fg);
                if (i == 6 && engine) label(213, y, engine, fg);
                if (i == 6 && rate) metric(146, (y-40)/2, rate, "iter/s");
                if (i == 7 && tested) metric(146, (y-40)/2, tested, "MiB");
            }
        }
        if (old < 0) log_line("HARDWARE TEST");
        old = sel;
        int k;
        do { __asm__ volatile("hlt"); k = poll(); } while (!k);
        if (k == 0x48 || k == 0x50 || k == 0x4b || k == 0x4d) {
            sel = (sel + (k == 0x48 || k == 0x4b ? RESTART : 1)) % (RESTART + 1);
            continue;
        }
        if (k == ESC) { sel = RESTART; continue; }
        if (k != ENTER) continue;
        old = -1;
        if (sel == RESTART) { restart_dialog(); continue; }
        automatic = sel == RUN_ALL;
        for (int i = 0; i < TEST_COUNT; ++i) {
            if (!automatic && i != sel) continue;
            results[i] = tests[i]();
            log_line(states[results[i]]);
        }
    }
}

void diagnostic_main(void)
{
    out(0x3fb, 3);
    if (!screen()) {
        log_line("VBE framebuffer unavailable");
        for (;;) __asm__ volatile("hlt");
    }
    const uint8_t colors[][3] = {{3,2,2},{10,6,5},{28,16,11},{63,48,30},{61,57,49},
                                 {63,52,25},{63,24,21},{43,15,3},{63,63,63},{36,55,38},{16,9,6},{63,30,0},{42,37,33}};
    out(0x3c8, 0);
    for (unsigned i = 0; i < sizeof(colors); ++i)
        out(0x3c9, ((const uint8_t *)colors)[i]);
    out(0x3c8, 32);
    for (int i = 0; i < 96; ++i)
        out(0x3c9, i/3*2);
    out(0x3c8,128);
    static const uint8_t ramps[4] = {BLUE, GRID, DIM, SLATE};
    for (int i = 0; i < 4; ++i)
        for (int t = 0; t < 16; ++t)
            for (int c = 0; c < 3; ++c)
                out(0x3c9,(colors[DIM][c]*(15-t)+colors[ramps[i]][c]*t+7)/15);
    out(0x3c8,192);
    for (int i = 0; i < 48; ++i) {
        int t = 200 - i*200/48;
        for (int c = 0; c < 3; ++c)
            out(0x3c9,(colors[BASE][c]*(255-t)+colors[BLUE][c]*t)/255);
    }
    if (*(volatile uint8_t *)0x7df3 == 1) debug_menu();
    hardware_tests();
    for (;;) __asm__ volatile("hlt");
}

/* Freestanding diagnostics can lower aggregate initialization to memset. */
void *memset(void *dst, int value, __SIZE_TYPE__ count) {
    volatile unsigned char *ptr = dst;
    while (count--) *ptr++ = (unsigned char)value;
    return dst;
}
