/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Startup artwork over the same dark status strip as the wyseDOS installer.
 * Both firmware adapters draw an logical grid with firmware-specific cell heights. */
#ifndef FENIX86_INSTALL_UI_H
#define FENIX86_INSTALL_UI_H
#include "install-display.h"

typedef struct {
    DiskRow row;
    InstallTarget kind;
    uint32_t identity;
    bool is4k;
    InstallIo disk;
    uint64_t last;
} Choice;

static unsigned key(void);
static void trace(const char *text);

static bool describe(Choice *item, const InstallIo *io, const InstallImage *image,
                     uint64_t last, uint8_t *scratch, const char *name)
{
    unsigned bytes = install_sector_size(image);
    item->disk = *io;
    item->last = last;
    if (install_local(image) && !volume_fits(bytes, image->sectors, last))
        return false;
    item->is4k = bytes == INSTALL_SECTOR_4K;
    if (!install_identity(io, last, bytes, scratch, &item->identity))
        return false;
    item->kind = install_target_kind(io, image, last, scratch);
    if (item->kind == INSTALL_INELIGIBLE)
        item->kind = INSTALL_OCCUPIED;
    disk_info(&item->row, name, last, item->is4k, item->kind == INSTALL_BLANK ? "Blank" :
              item->kind == INSTALL_RESUME ? "Interrupted" : "Contains data");
    return true;
}

static void progress_ui(bool checking, unsigned percent)
{
    if (!percent)
        message(checking ? "Checking the destination" : "Installing Fenix86",
                checking ? "Checking for existing data" : "Writing and verifying the new filesystem", 0);
    char value[8];
    append(number_text(value, percent), "%");
    rectangle(37, 432, 6, 16, PANEL);
    line(27, value, CYAN);
    bar(percent);
}

/* Keep the selected row visible and redraw only the changed labels. */
static unsigned menu(const char *const *labels, unsigned n, unsigned row, unsigned step, unsigned sel)
{
    for (unsigned i = 0; i < n; ++i)
        choice_line(row + step*i, labels[i], i == sel);
    for (;;) {
        unsigned c = key();
        if (!c || c == 27) return CANCEL;
        if (c == 13) return sel;
        if (c != KEY_UP && c != KEY_DOWN) continue;
        choice_line(row + step*sel, labels[sel], false);
        sel = (sel + (c == KEY_UP ? n-1 : 1)) % n;
        choice_line(row + step*sel, labels[sel], true);
    }
}

static void installed_screen(void)
{
    popup("Installation verified");
    line(24, "Remove the USB drive before restarting.", WHITE);
    button(40, "Restart computer", true);
    trace("Fenix86 installer: target installed and verified\n");
    while (key() != 13) { }
    trace("Fenix86 installer: restart requested\n");
}

#include "setup/host.h"

static bool setup_ftp;

static unsigned choose(Choice *items, unsigned count, bool installed)
{
    unsigned order[9], n = 0;
    for (unsigned pass = 0; pass < 2; ++pass)
        for (unsigned i = 0; i < count; ++i)
            if ((items[i].kind == INSTALL_OCCUPIED) == pass) {
                if (items[i].kind == INSTALL_RESUME)
                    trace("Fenix86 installer: resumable target\n");
                order[n++] = i;
            }
    const char *labels[6];
    unsigned total = 0;
    labels[total++] = "Install Fenix86";
    if (installed) labels[total++] = "Update or restore";
    labels[total++] = "Hardware test";
    labels[total++] = "Debug";
    labels[total++] = "FTP server";
    labels[total++] = "Restart computer";
    for (;;) {
        clear_panel();
        if (installed) trace("Fenix86 installer: update available\n");
        trace("Fenix86 installer: main menu\n");
        if (!count) trace("Fenix86 installer: no eligible target\n");
        unsigned page = menu(labels, total, installed ? 332 : 344, 24, 0);
        if (page == CANCEL) return CANCEL;
        if (page == 0) {
            unsigned selected = 0, painted = 99;
            for (;;) {
                unsigned start = (selected == count && count ? count-1 : selected) / 4 * 4;
                if (painted != start) {
                    clear_panel();
                    heading(21, "Choose a destination disk");
                    if (count) disk_heading(false);
                    else line(24, "No supported destination detected", WHITE);
                    painted = start;
                }
                for (unsigned i = start; i < count && i < start+4; ++i)
                    disk_entry(&items[order[i]].row, i-start, selected == i);
                button(40, "Back", selected == count);
                trace("Fenix86 installer: select target\n");
                unsigned c = key();
                if (!c || c == 27 || (c == 13 && selected == count)) break;
                if (c == KEY_UP || c == KEY_DOWN) {
                    selected = (selected + (c == KEY_UP ? count : 1)) % (count+1);
                    continue;
                }
                if (c != 13) continue;
                Choice *item = &items[order[selected]];
                trace(item->is4k ? "Fenix86 installer: selected 4Kn target\n" :
                                   "Fenix86 installer: selected 512B target\n");
                bool format = item->kind == INSTALL_OCCUPIED;
                popup(format ? "Format disk and install Fenix86?" :
                      item->kind == INSTALL_RESUME ? "Resume installation?" : "Install Fenix86?");
                disk_heading(false);
                disk_entry(&item->row, 0, false);
                if (format) {
                    line(25, "All partitions and data on this disk will be lost.", WARNING);
                    trace("Fenix86 installer: format option\n");
                }
                trace("Fenix86 installer: confirm target\n");
                if (buttons("Cancel", format ? "Format and install" : "Install", 0))
                    return order[selected];
                trace("Fenix86 installer: canceled\n");
                painted = 99;
            }
        } else if (page == total-1) {
            popup("Restart computer?");
            line(24, "Remove USB to boot from disk.", WHITE);
            trace("Fenix86 installer: restart dialog\n");
            if (buttons("Cancel", "Restart", 0)) return RESTART;
        } else if (page == total-2) return FTP_SETUP;
        else if (page == total-3) return DEBUG_SETUP;
        else return page == total-4 ? DIAGNOSTICS : UPDATE;
    }
}
#endif
