/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "transport.h"
#include "panel.h"
#include "extras_disk.h"
#include "osd.h"

static ExtrasConfig cfg;
static bool running, confirm, leave;
static unsigned row, length;
static char notice[56];

static void draw(void)
{
    char mask[33], list[56] = "";
    memset(mask, '*', length);
    mask[length] = 0;
    osd_clear();
    osd_draw_box_titled(8, 2, 64, 21, "FTP server", OSD_ATTR_NORMAL);
    osd_print(12, 4, "Network", OSD_ATTR_HIGHLIGHT);
    osd_print(13, 5, "IPv4", OSD_ATTR_NORMAL);
    osd_print(44, 5, "DHCP", OSD_ATTR_VALUE);
    osd_print(13, 6, "Username", OSD_ATTR_NORMAL);
    osd_print(44, 6, "fenix86", OSD_ATTR_VALUE);
    const char *labels[] = {"Temporary password", "Write to Fenix86", running ? "Stop FTP" : "Start FTP", "Restart computer"};
    for (unsigned i = 0; i < 4; ++i) {
        int y = i < 2 ? 7+i : 15+i;
        uint8_t attr = i == row ? OSD_ATTR_SELECTED : OSD_ATTR_NORMAL;
        osd_fill(12, y, 56, 1, ' ', attr);
        osd_print(13, y, labels[i], attr);
        if (i < 2) osd_print(35, y, i ? (cfg.esp_write ? "enabled for this session" : "read only") :
                              length ? mask : "12-32 lowercase or digits", i == row ? attr : OSD_ATTR_VALUE);
    }
    osd_print(12, 10, "Shared volumes", OSD_ATTR_HIGHLIGHT);
    if (running) {
        for (unsigned i = 0; extras_disk_name(i); ++i) {
            const char *name = extras_disk_name(i);
            if (strlen(list)+strlen(name) > 48) { strcat(list, "..."); break; }
            if (i) strcat(list, "  ");
            strcat(list, name);
        }
        osd_print(13, 11, *list ? list : "No mounted volumes", OSD_ATTR_VALUE);
    } else osd_print(13, 11, "Guest disks allow reading and writing", OSD_ATTR_VALUE);
    osd_print(12, 13, "Status", OSD_ATTR_HIGHLIGHT);
    osd_print(13, 14, extras_ftp_status(), OSD_ATTR_VALUE);
    osd_print(12, 16, "Unencrypted FTP. Use a trusted local network only.", OSD_ATTR_HINT);
    osd_print(12, 20, notice, OSD_ATTR_HIGHLIGHT);
    osd_print(12, 21, "Arrows choose    Enter select    Esc restart", OSD_ATTR_HINT);
    if (confirm) {
        osd_draw_box_titled(13, 8, 54, 7, "Confirm", OSD_ATTR_NORMAL);
        osd_print(16, 10, row == 1 ? "Allow writes to all Fenix86 system partitions?" :
                                     "Stop FTP and restart the computer?", OSD_ATTR_HIGHLIGHT);
        osd_print(16, 12, "Y  Confirm               Esc  Cancel", OSD_ATTR_NORMAL);
    }
}

void bare_ftp_open(void)
{
    strcpy(cfg.user, "fenix86");
    cfg.enabled = cfg.dhcp = true;
    osd_init();
    osd_show();
    draw();
    bare_serial("Fenix86: FTP panel ready\n");
}

static void stop(void)
{
    extras_ftp_stop();
    running = cfg.esp_write = false;
    memset(cfg.password, 0, sizeof(cfg.password));
    length = 0;
    bare_serial("Fenix86: FTP stopped\n");
}

void bare_ftp_key(unsigned key)
{
    static const char keys[] = "  1234567890    qwertyuiop    asdfghjkl    " " zxcvbnm";
    unsigned k = key & 127;
    notice[0] = 0;
    if (confirm) {
        if (k == 0x15) {
            if (row == 1) cfg.esp_write = true;
            else { stop(); leave = true; }
        }
        confirm = false;
    } else if (k == 1) { row = 3; confirm = true; }
    else if (k == 0x48) row = (row+3)%4;
    else if (k == 0x50 || k == 15) row = (row+1)%4;
    else if (row == 0 && !running) {
        if (k == 14 && length) cfg.password[--length] = 0;
        else if (k == 28) row = 1;
        else if (k < sizeof(keys)-1 && keys[k] != ' ' && length < 32)
            cfg.password[length++] = keys[k];
    } else if (k == 28 || (row == 1 && (k == 75 || k == 77))) {
        if (row == 3) confirm = true;
        else if (row == 2 && running) { stop(); row = 0; }
        else if (running) strcpy(notice, "Stop FTP before changing access");
        else if (row == 1) {
            if (cfg.esp_write) cfg.esp_write = false;
            else confirm = true;
        } else if (length < 12) { row = 0; strcpy(notice, "Use at least 12 lowercase letters or digits"); }
        else {
            bare_ftp_access(cfg.esp_write);
            extras_ftp_start(&cfg);
            running = true;
            bare_serial("Fenix86: FTP requested\n");
        }
    }
    draw();
}

bool bare_ftp_step(void)
{
    if (running) {
        bare_net_poll();
        if (extras_ftp_poll()) {
            if (extras_ftp_lease()) bare_serial("Fenix86: FTP network ready\n");
            draw();
        }
    }
    return !leave;
}
