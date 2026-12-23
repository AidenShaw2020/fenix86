/* SPDX-License-Identifier: GPL-3.0-or-later */
#define INSTALL_GRAPHICS 1
#include "bios-install-io.h"
#include "bios.h"
#include "install-ui.h"

/* 32-sector loader, standard updater body, splash planes, updater stage,
 * diagnostic runtime, then the install header and the 512B and optional 4Kn disk layouts. */
extern const uint32_t install_header_lba, diagnostic_lba;
#define HEADER_LBA install_header_lba
#define IMAGE_LBA (HEADER_LBA + 1u)
#define UPDATE_LBA (diagnostic_lba - 32u)
#define LOGO_LBA (UPDATE_LBA - 200u)
typedef struct {
    InstallImage image512, image4k;
    uint64_t image4k_lba;
    uint32_t updater_crc;
    uint8_t palette[48];
    uint32_t diag_crc;
} BiosInstallHeader;
_Static_assert(__builtin_offsetof(BiosInstallHeader, palette) == 44, "setup palette offset");

static uint8_t *const mbr = (void *)0x1000;
static uint8_t *const data = (void *)0x2000;
static uint8_t *const verify = (void *)0xc000;

extern void bios_stage_enter(unsigned drive, unsigned manifest) __attribute__((noreturn));
#include "bios-display.h"

static void trace(const char *text) { show(text); }
static unsigned key(void) { return bios_install_key(); }

static void splash(const Drive *boot, const uint8_t *palette)
{
    __asm__ volatile("int $0x10" : : "a"(0x90) : "memory", "cc");
    rectangle(0, 0, 80, 480, BACKGROUND);
    for (unsigned i = 0; i < 16; ++i) {
        /* Standard mode 10h maps color 6 and high-intensity DAC indices. */
        out(0x3c8, i == 6 ? 20 : i < 8 ? i : i + 48);
        for (unsigned c = 0; c < 3; ++c)
            out(0x3c9, *palette++ >> 2);
    }
    for (unsigned p = 0; p < 4; ++p) {
        for (unsigned start = 0; start < 50; start += 25) {
            if (!disk_io(boot, LOGO_LBA + p * 50 + start, 25, data, EDD_READ))
                return;
            plane(1u << p);
            unsigned src = (uintptr_t)data, dest = start * 512, count = 25 * 512;
            __asm__ volatile("pushw %%es; pushw $0xa000; popw %%es; rep movsb; popw %%es"
                             : "+D"(dest), "+S"(src), "+c"(count) : : "memory");
            plane(15);
        }
    }
}

void bios_installer_main(unsigned boot)
{
    serial_init();
    trace("Fenix86 BIOS installer\n");
    DriveParameters params;
    if (!parameters(boot, &params) || params.bytes_per_sector != INSTALL_SECTOR)
        goto bad_image;
    Drive source = {.drive = boot, .sector_bytes = INSTALL_SECTOR, .sectors = params.sectors};
    if (!disk_io(&source, HEADER_LBA, 1, data, EDD_READ))
        goto bad_image;
    BiosInstallHeader hdr = *(const BiosInstallHeader *)data;
    if (install_sector_size(&hdr.image512) != INSTALL_SECTOR ||
        params.sectors < (uint64_t)IMAGE_LBA + hdr.image512.sectors)
        goto bad_image;
    bool four = install_sector_size(&hdr.image4k) == INSTALL_SECTOR_4K;
    if (four && (hdr.image4k_lba < (uint64_t)IMAGE_LBA + hdr.image512.sectors ||
                 hdr.image4k_lba > params.sectors ||
                 (uint64_t)hdr.image4k.sectors * 8 > params.sectors - hdr.image4k_lba))
        goto bad_image;
    splash(&source, hdr.palette);
    message("BIOS setup", "Finding disks...", 0);
    Drive targets[MAX_TARGETS];
    Choice items[MAX_TARGETS];
    unsigned count = 0;
    bool installed = false;
    if (!disk_io(&source, 0, 1, mbr, EDD_READ))
        goto failed;
    uint32_t boot_crc = install_crc_update(UINT32_MAX, mbr, INSTALL_SECTOR);
    for (unsigned id = HARD_DISK; id < HARD_DISK + 16 && count < MAX_TARGETS; ++id) {
        if (id == boot || !parameters(id, &params) || (params.flags & EDD_REMOVABLE))
            continue;
        bool big = params.bytes_per_sector == INSTALL_SECTOR_4K;
        const InstallImage *image = big ? &hdr.image4k : &hdr.image512;
        if ((big && !four) || !params.sectors)
            continue;
        Drive *d = &targets[count];
        *d = (Drive){.drive = id, .sector_bytes = params.bytes_per_sector, .sectors = params.sectors};
        InstallIo io = {.context = d, .read = disk_read};
        /* Some firmwares alias the boot USB under a second drive number. */
        if (!disk_read(d, 0, 1, verify) || install_crc_update(UINT32_MAX, verify, INSTALL_SECTOR) == boot_crc)
            continue;
        /* Match the embedded BIOS boot code or updater slot template,
         * and require a Fenix86 runtime manifest on the target itself. */
        if (!big && !installed && params.sectors <= UINT32_MAX &&
            verify[450] == 0xef && verify[510] == 85 && verify[511] == 170 &&
            disk_read(d, 1 + BIOS_STAGE2_SECTORS, 1, data) && volume_word(data) == BIOS_MAGIC) {
            for (unsigned i = 0; i < 3; ++i) {
                unsigned size = i == 2 ? BIOS_SLOT_OFFSET + 4 : 440;
                if (!disk_read(&source, BIOS_UPDATER_SECTORS + 2 + i, 1, data)) continue;
                unsigned j = 0;
                while (j < size && data[j] == verify[j]) ++j;
                if (j == size) installed = true;
            }
        }
        if (params.sectors < image->sectors) continue;
        char name[] = "BIOS disk 0x80";
        name[13] = "0123456789ABCDEF"[id & 15];
        if (describe(&items[count], &io, image, d->sectors - 1, verify, name))
            ++count;
    }
    unsigned selected;
    for (;;) {
        selected = choose(items, count, installed);
        if (selected != DIAGNOSTICS && selected != FTP_SETUP && selected != DEBUG_SETUP) break;
        setup_ftp = selected == FTP_SETUP;
        if (selected != DIAGNOSTICS || host_tests((void *)data, items, count)) {
            if (setup_ftp) {
                trace("Fenix86 installer: FTP selected\n");
                message("FTP server", "Starting...", 0);
            } else message(selected == DEBUG_SETUP ? "DEBUG" : "HARDWARE TEST", "Starting...", 0);
            if (!disk_io(&source, diagnostic_lba + 1, 16, data, EDD_READ) ||
                ~install_crc_update(UINT32_MAX, data, 8192) != hdr.diag_crc)
                goto failed;
            *(volatile uint32_t *)0x7c00 = setup_ftp ? 0x46543842u : selected == DEBUG_SETUP ? 0x44423842u : 0;
            bios_stage_enter(boot, diagnostic_lba + 17);
        }
        splash(&source, hdr.palette);
    }
    if (selected == RESTART) {
restart:
        out(0x64, 0xfe);
        out(0xcf9, 6);
        return;
    }
    if (selected == CANCEL) {
        message("Installation canceled", "No changes made. Remove the USB drive and restart.", 0);
        trace("Fenix86 installer: canceled\n");
        return;
    }
    if (selected == UPDATE) {
        message("", "Loading the update tool...", 0);
        if (!disk_io(&source, UPDATE_LBA, 32, data, EDD_READ) ||
            ~install_crc_update(UINT32_MAX, data, 16384) != hdr.updater_crc)
            goto failed;
        bios_stage_enter(boot, 0);
    }
    Drive *drive = &targets[selected];
    const Choice *choice = &items[selected];
    source.first = choice->is4k ? hdr.image4k_lba : IMAGE_LBA;
    source.read_as_4k = choice->is4k;
    const InstallImage *image = choice->is4k ? &hdr.image4k : &hdr.image512;
    InstallIo input = {.context = &source, .read = disk_read};
    InstallIo target = {.context = drive, .read = disk_read, .write = disk_write};
    if (!parameters(drive->drive, &params) || params.sectors != drive->sectors ||
        params.bytes_per_sector != drive->sector_bytes || (params.flags & EDD_REMOVABLE) ||
        !install_probe(&input, image, mbr, data) ||
        !install_run(&input, &target, image, drive->sectors - 1, choice->kind,
                     mbr, data, verify, choice->is4k ? CHUNK_4K : CHUNK,
                     choice->kind == INSTALL_OCCUPIED, choice->identity, progress_ui))
        goto failed;
    installed_screen();
    goto restart;
failed:
    failure_screen("Installation stopped", "Disk or verification error. Check both drives before retrying.");
    trace("Fenix86 installer: installation failed\n");
    return;
bad_image:
    bios_line(0, "Invalid Fenix86 installer header", 31, 7);
    trace("Fenix86 installer: source validation failed\n");
}
