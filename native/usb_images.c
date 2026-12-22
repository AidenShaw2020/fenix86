/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../efi/fatfs/rename.h"
#include "../efi/fatfs/ff.h"
#include "../efi/fatfs/diskio.h"
#include "usb_storage.h"
#include "storage_pci.h"
#include "ftp/volumes.h"
#include "usb_images.h"
#include "floppy_geometry.h"
#include <string.h>

/* This volume is private to the OSD. Never pass it to the guest as a disk.
 * Pin an open ISO to the selected transport. Floppies are copied to RAM. */
static FATFS volume;
static FIL files[IMAGE_SLOTS];
static bool active[IMAGE_SLOTS], mounted;
static struct { char name[256]; bool folder; } entries[256];
static char directory[512];
static unsigned count;
static bool listing_floppy;

/* Debug uses FatFs drive 2 only during the USB ESP visitor. The image
 * browser stays read-only and the FTP volume stays on its own drive. */
static struct {
    BareEspBlockRead read;
    BareStoragePage *page;
    uint32_t first, sectors;
    bool write;
} log_volume;

typedef struct {
    const uint8_t *marker;
    unsigned matches;
    const char *text;
    char *result;
    bool commit, saved;
} LogRequest;

static bool log_range(LBA_t at, UINT count)
{
    return log_volume.page && count && at < log_volume.sectors && count <= log_volume.sectors-at;
}

DSTATUS disk_status(BYTE drive)
{
    if (drive == 2) return !log_volume.page ? STA_NOINIT : log_volume.write ? 0 : STA_PROTECT;
    if (drive) return !bare_ftp_sector_size(drive) ? STA_NOINIT :
                      bare_ftp_writable(drive) ? 0 : STA_PROTECT;
    return !drive && bare_usb_images_ready() ? STA_PROTECT : STA_NOINIT;
}
DSTATUS disk_initialize(BYTE drive) { return disk_status(drive); }
DRESULT disk_read(BYTE drive, BYTE *dst, LBA_t lba, UINT n)
{
    if (drive == 2)
        return log_range(lba,n) && log_volume.read(log_volume.page, log_volume.first+lba,n,dst)
               ? RES_OK : RES_ERROR;
    if (drive) return bare_ftp_io(drive, lba, n, dst, false) ? RES_OK : RES_ERROR;
    return bare_usb_images_read(lba, n, dst) ? RES_OK : RES_ERROR;
}
DRESULT disk_write(BYTE drive, const BYTE *src, LBA_t lba, UINT n)
{
    if (drive == 2) {
        if (!log_volume.write || !log_range(lba,n)) return RES_WRPRT;
        log_volume.page->blocks = 0;
        for (UINT i = 0; i < n; ++i)
            if (!bare_usb_log_sector(log_volume.first+lba+i, src+i*512)) {
                log_volume.write = false;
                return RES_ERROR;
            }
        return RES_OK;
    }
    if (bare_ftp_writable(drive))
        return bare_ftp_io(drive, lba, n, (uint8_t *)src, true) ? RES_OK : RES_ERROR;
    return RES_WRPRT;
}
DRESULT disk_ioctl(BYTE drive, BYTE cmd, void *arg)
{
    if (drive == 2) {
        if (!log_volume.page) return RES_NOTRDY;
        if (cmd == CTRL_SYNC) return RES_OK;
        if (cmd != GET_SECTOR_SIZE || !arg) return RES_PARERR;
        *(WORD *)arg = 512;
        return RES_OK;
    }
    if (cmd == GET_SECTOR_SIZE && arg) {
        *(WORD *)arg = drive ? bare_ftp_sector_size(drive) : 512;
        return *(WORD *)arg ? RES_OK : RES_ERROR;
    }
    if (cmd == CTRL_SYNC && bare_ftp_writable(drive)) return RES_OK;
    return RES_PARERR;
}
DWORD get_fattime(void) { return 0; }

static bool matches(const char *name, bool floppy)
{
    const char *ext = strrchr(name, '.');
    if (!ext || strlen(ext) != 4)
        return false;
    char suffix[] = {(char)(ext[1] | 32), (char)(ext[2] | 32), (char)(ext[3] | 32), 0};
    return floppy ? (!strcmp(suffix, "img") || !strcmp(suffix, "ima") || !strcmp(suffix, "flp"))
                  : (!strcmp(suffix, "iso") || !strcmp(suffix, "img") ||
                     !strcmp(suffix, "hdd") || !strcmp(suffix, "raw") || !strcmp(suffix, "vhd"));
}

bool bare_images_scan(bool high, bool floppy, const char *path)
{
    DIR dir;
    FILINFO info;
    count = 0;
    listing_floppy = floppy;
    if (!path || path[0] != '/' || strlen(path) >= sizeof(directory))
        return false;
    bool pinned = false;
    for (unsigned i = 0; i < IMAGE_SLOTS; ++i) pinned |= active[i];
    if (!pinned && (!mounted || !strcmp(path, "/"))) {
        f_mount(NULL, "0:", 0);
        mounted = false;
        if (!bare_usb_images_start(high) || f_mount(&volume, "0:", 1) != FR_OK)
            return false;
        mounted = true;
    }
    if (!mounted || !bare_usb_images_ready() || f_opendir(&dir, path) != FR_OK)
        return false;
    strcpy(directory, path);
    FRESULT result = FR_OK;
    for (unsigned i = 0; i < 8192 && count < 256; ++i) {
        result = f_readdir(&dir, &info);
        if (result != FR_OK || !info.fname[0])
            break;
        bool folder = (info.fattrib & AM_DIR) != 0;
        if ((info.fattrib & (AM_HID | AM_SYS)) || info.fname[0] == '.' ||
            (!folder && !matches(info.fname, floppy)))
            continue;
        strcpy(entries[count].name, info.fname);
        entries[count++].folder = folder;
    }
    f_closedir(&dir);
    return result == FR_OK;
}
unsigned bare_images_count(void) { return count; }
const char *bare_image_name(unsigned i) { return i < count ? entries[i].name : ""; }
bool bare_image_folder(unsigned i) { return i < count && entries[i].folder; }

bool bare_image_iso(unsigned i)
{
    if (i >= count || entries[i].folder) return false;
    const char *suffix = strrchr(entries[i].name, '.');
    return suffix && !strcasecmp(suffix, ".iso");
}

uint32_t bare_image_open(unsigned slot, unsigned i)
{
    char path[768];
    bool floppy = slot < IMAGE_IDE1;
    if (slot >= IMAGE_SLOTS || active[slot] || floppy != listing_floppy || i >= count || entries[i].folder ||
        !bare_usb_images_ready())
        return 0;
    strcpy(path, directory);
    strcpy(path + strlen(path), entries[i].name);
    FIL *file = &files[slot];
    if (f_open(file, path, FA_READ) != FR_OK)
        return 0;
    uint32_t size = f_size(file);
    if (floppy ? !floppy_image_geometry(size).drive_type : (bare_image_iso(i) ? (!size || size % 2048) : (size < 368640 || size % 512))) {
        f_close(file);
        return 0;
    }
    active[slot] = true;
    return size;
}

bool bare_image_read(unsigned slot, uint32_t at, void *data, unsigned size)
{
    if (slot >= IMAGE_SLOTS) return false;
    FIL *file = &files[slot];
    UINT done;
    return active[slot] && bare_usb_images_ready() && at <= f_size(file) &&
           size <= f_size(file) - at && f_lseek(file, at) == FR_OK &&
           f_read(file, data, size, &done) == FR_OK && done == size;
}

void bare_image_close(unsigned slot)
{
    if (slot >= IMAGE_SLOTS) return;
    if (active[slot])
        f_close(&files[slot]);
    active[slot] = false;
}

static uint32_t log_word(const uint8_t *p)
{
    return p[0] | p[1]<<8 | p[2]<<16 | (uint32_t)p[3]<<24;
}

static bool export_visit(BareEspBlockRead read, void *disk, void *ctx)
{
    LogRequest *r = ctx;
    BareStoragePage *page = disk;
    uint8_t sector[512], marker[32];
    if (page->block_bytes != 512 || !read(disk, 0, 1, sector) ||
        sector[510] != 85 || sector[511] != 170 || sector[450] != 0xef)
        return false;
    uint32_t first = log_word(sector+454), size = log_word(sector+458);
    if (first < 2048 || !size || first > UINT32_MAX-size ||
        (uint64_t)(first+size)*512 > page->size || !read(disk, first, 1, sector) ||
        sector[11] || sector[12] != 2 || memcmp(sector+82, "FAT32   ", 8) ||
        log_word(sector+32) != size) return false;
    static FATFS fs;
    FIL f;
    UINT n;
    log_volume.read = read;
    log_volume.page = page;
    log_volume.first = first;
    log_volume.sectors = size;
    bool found = false;
    if (f_mount(&fs, "2:", 1) == FR_OK &&
        (f_open(&f, "2:/LOGS/FENIX86.ID", FA_READ) == FR_OK ||
         f_open(&f, "2:/LOGS/BARE86.ID", FA_READ) == FR_OK)) {
        found = f_size(&f) == 32 && f_read(&f, marker, 32, &n) == FR_OK && n == 32 &&
                !memcmp(marker, r->marker, 32);
        if (f_close(&f) != FR_OK) found = false;
    }
    if (found) ++r->matches;
    if (found && r->commit) {
        log_volume.write = true;
        char path[] = "2:/LOGS/B8600000.TXT";
        for (unsigned i = 1; i <= 9999; ++i) {
            unsigned k = i;
            for (int j = 15; j >= 12; --j) { path[j] = '0' + k%10; k /= 10; }
            FRESULT opened = f_open(&f, path, FA_WRITE | FA_CREATE_NEW);
            if (opened == FR_EXIST) continue;
            if (opened != FR_OK) break;
            UINT bytes = (UINT)strlen(r->text);
            bool ok = f_write(&f, r->text, bytes, &n) == FR_OK && n == bytes;
            if (f_close(&f) != FR_OK) ok = false;
            log_volume.write = false;
            if (ok && f_open(&f, path, FA_READ) == FR_OK) {
                ok = f_size(&f) == bytes;
                for (unsigned off = 0; ok && off < bytes; off += 512) {
                    unsigned len = bytes-off < 512 ? bytes-off : 512;
                    ok = f_read(&f, sector, len, &n) == FR_OK && n == len &&
                         !memcmp(sector, r->text+off, len);
                }
                r->saved = f_close(&f) == FR_OK && ok;
                if (r->saved) strcpy(r->result, path+2);
            }
            break;
        }
    }
    log_volume.write = false;
    f_mount(NULL, "2:", 0);
    log_volume.page = NULL;
    return found && r->commit;
}

bool bare_export_log(bool high, const uint8_t *marker, const char *text, char result[48])
{
    if (!marker || memcmp(marker, "B86LOG01", 8) || !*text) {
        strcpy(result, "No installer USB identity");
        return false;
    }
    LogRequest r = {.marker=marker, .text=text, .result=result};
    bare_usb_storage_probe_esp(high, export_visit, &r);
    if (r.matches != 1) {
        strcpy(result, r.matches ? "Multiple matching installers" : "Installer USB not found");
        return false;
    }
    r.commit = true;
    bare_usb_storage_probe_esp(high, export_visit, &r);
    if (!r.saved) strcpy(result, "Write or verification failed");
    return r.saved;
}
