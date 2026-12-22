/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INSTALL_DISPLAY_H
#define FENIX86_INSTALL_DISPLAY_H
enum { BACKGROUND = 0, TRACK = 1, MUTED = 2, CYAN = 3, WHITE = 4, WARNING = 5, PANEL, SLATE, BLUE,
       ERROR_INK = 15, KEY_UP = 256, KEY_DOWN, UPDATE = 100, CANCEL = 101, DIAGNOSTICS = 102, RESTART = 103, FTP_SETUP = 104, DEBUG_SETUP = 105 };
static void rectangle(unsigned x, unsigned y, unsigned w, unsigned h, unsigned color);
static void caption(unsigned row, unsigned center, const char *text, unsigned color);
static void line(unsigned row, const char *text, unsigned color)
{
    caption(row*16, 40, text, color);
}
static char *append(char *p, const char *text)
{
    while (*text)
        *p++ = *text++;
    *p = 0;
    return p;
}

static char *number_text(char *p, unsigned value)
{
    if (value >= 10)
        p = number_text(p, value / 10);
    *p++ = '0' + value % 10;
    *p = 0;
    return p;
}

static void clear_panel(void)
{
    rectangle(0, 320, 80, 160, BACKGROUND);
    rectangle(2, 320, 76, 158, PANEL);
}

/* Inset in pixels at either end of a rounded scanline. */
static unsigned corner(unsigned row, unsigned h)
{
    static const unsigned char inset[] = {5, 3, 2, 1, 1};
    static const unsigned char ends[] = {8, 6, 5, 4, 3, 2, 1, 1, 1};
    unsigned d = row < h/2 ? row : h-1-row;
    if (h >= 20 && h <= 26) return d < sizeof(ends) ? ends[d] : 0;
    return h >= 14 && d < sizeof(inset) ? inset[d] : 0;
}

static void heading(unsigned row, const char *name)
{
    rectangle(3, row*16, 74, 16, SLATE);
    unsigned n = 0;
    while (name[n]) ++n;
    if (n < 70) rectangle(39-n/2, row*16, 2+2*(n/2), 16, PANEL);
    line(row, name, WHITE);
}

static inline void choice_line(unsigned y, const char *name, bool focus)
{
    unsigned ink = focus ? BLUE : PANEL;
    unsigned x = y % 16 ? 12 : 3;
    rectangle(x, y, 80-2*x, 16, ink);
    caption(y, 40, name, focus ? WHITE : MUTED);
}

static void bar(unsigned percent)
{
    rectangle(3, 458, 74, 8, TRACK);
    if (percent)
        rectangle(3, 458, (74 * percent + 50) / 100, 8, CYAN);
}

static void message(const char *title, const char *detail, unsigned percent)
{
    clear_panel();
    if (*title) line(23, title, WHITE);
    line(*title ? 25 : 24, detail, *title ? MUTED : WHITE);
    bar(percent);
}

static unsigned key(void);

static void popup(const char *title)
{
    clear_panel();
    heading(21, title);
}

static void button(unsigned center, const char *name, bool focus)
{
    unsigned ink = focus ? BLUE : TRACK;
    rectangle(center - 11, 443, 22, 26, ink);
    caption(448, center, name, WHITE);
}

/* No letter accelerators. Every confirmation starts with Cancel selected. */
static unsigned buttons(const char *first, const char *second, const char *third)
{
    unsigned n = third ? 3 : second ? 2 : 1;
    unsigned sel = 0;
    const char *names[] = {first, second, third};
    for (;;) {
        for (unsigned i = 0; i < n; ++i)
            button(40 + 24*i - (n-1)*12, names[i], i == sel);
        unsigned c = key();
        if (!c || c == 27) return 0;
        if (c == 13) return sel;
        if (c == KEY_UP && sel) --sel;
        if (c == KEY_DOWN && sel+1 < n) ++sel;
    }
}

/* A fixed 72-column row keeps headers aligned in VGA, GOP and text mode. */
typedef struct { char text[73]; } DiskRow;

static inline void field(DiskRow *row, unsigned col, unsigned width, const char *value)
{
    while (width-- && *value) row->text[col++] = *value++;
}

static inline void disk_fields(DiskRow *row, const char *name, const char *size,
                               const char *sector, const char *state)
{
    for (unsigned i = 0; i < 72; ++i) row->text[i] = ' ';
    row->text[72] = 0;
    field(row, 1, 28, name);
    field(row, 31, 11, size);
    field(row, 44, 8, sector);
    field(row, 54, 18, state);
}

static inline void disk_info(DiskRow *row, const char *name, uint64_t last,
                             bool four, const char *state)
{
    char size[12];
    uint64_t mib = (last >> (four ? 8 : 11)) + ((last & (four ? 255u : 2047u)) == (four ? 255u : 2047u));
    if (mib > UINT32_MAX) append(size, ">4294967295");
    else number_text(size, (unsigned)mib);
    disk_fields(row, name, size, four ? "4Kn" : "512B", state);
}

static inline void disk_heading(bool esp)
{
    DiskRow row;
    disk_fields(&row, esp ? "Disk / EFI partition" : "Disk", "Size (MiB)", "Sector", "Status");
    caption(360, 40, row.text, CYAN);
    rectangle(4, 376, 72, 2, TRACK);
}

static inline void disk_entry(const DiskRow *row, unsigned index, bool selected)
{
    unsigned y = 378 + 16 * index;
    rectangle(3, y, 74, 16, selected ? BLUE : PANEL);
    caption(y, 40, row->text, WARNING);
}

static inline void failure_screen(const char *title, const char *detail)
{
    clear_panel();
    line(23, title, ERROR_INK);
    line(25, detail, WHITE);
}

static inline unsigned select_update(const DiskRow *names, unsigned count, bool esp)
{
    unsigned sel = 0;
    for (;;) {
        clear_panel();
        heading(21, "Choose a Fenix86 installation");
        disk_heading(esp);
        unsigned first = (sel == count ? count-1 : sel) / 4 * 4;
        for (unsigned i = first; i < count && i < first+4; ++i)
            disk_entry(&names[i], i-first, i == sel);
        button(40, "Cancel", sel == count);
        unsigned c = key();
        if (c == 27 || !c) return count;
        if (c == 13) return sel;
        if (c == KEY_UP || c == KEY_DOWN)
            sel = (sel + (c == KEY_UP ? count : 1)) % (count+1);
    }
}

static inline unsigned update_action(const DiskRow *name, bool update, bool restore, bool esp)
{
    popup("Choose an action");
    disk_heading(esp);
    disk_entry(name, 0, false);
    unsigned action = buttons("Cancel", update ? "Update" : "Restore", update && restore ? "Restore" : 0);
    if (!action) return 0;
    bool rollback = !update || action == 2;
    popup(rollback ? "Restore the previous runtime?" : "Update the Fenix86 runtime?");
    disk_heading(esp);
    disk_entry(name, 0, false);
    return buttons("Cancel", rollback ? "Restore" : "Update", 0) ? (rollback ? 2 : 1) : 0;
}

#endif
