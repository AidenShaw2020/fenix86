/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include "efi.h"
#include "install-copy.h"
#include "install-fs.h"
#include <string.h>

enum { CHUNK = 64 * 1024, PAGE = 4096, MAX_TARGETS = 9 };
static const EFI_GUID loaded_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static const EFI_GUID block_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
static const EFI_GUID path_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static const EFI_GUID fs_guid =
    {0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
typedef struct {
    EFI_BLOCK_IO_PROTOCOL *block;
    EFI_DEVICE_PATH *path;
    uint32_t media_id, sector_bytes;
    uint64_t last;
    unsigned bundle_index;
} Target;

typedef struct {
    EfiInstallFile *file;
    unsigned sector_bytes;
} InstallSource;

typedef struct {
    EfiInstallFile *file;
    InstallImage header;
    unsigned sector_bytes;
    uint8_t *mbr;
} InstallBundle;

static void install_show(EFI_SYSTEM_TABLE *system, const CHAR16 *text)
{
    if (system->ConOut)
        system->ConOut->OutputString(system->ConOut, text);
}

#include "font8x16.h"
#include "install-ui.h"
extern const uint8_t bare_logo_pixels[];

static EFI_SYSTEM_TABLE *console;
static volatile uint32_t *pixels;
static unsigned stride, scale, left, top;
static bool rgb;

static uint32_t device_color(uint32_t c)
{
    return rgb ? (c >> 16) | (c & 0xff00) | ((c & 255) << 16) : c;
}

static void fill(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t color)
{
    volatile uint32_t *row = pixels + (top + y * scale) * stride + left + x * scale;
    for (unsigned j = 0; j < h * scale; ++j) {
        for (unsigned i = 0; i < w * scale; ++i)
            row[i] = color;
        row += stride;
    }
}

static const uint32_t palette[] = {0x0d0908, 0x71402b, 0xf6e5c4, 0xffc079, 0xffffff, 0xffcf64, 0x281a16, 0x40251a, 0xad3b0d, [ERROR_INK] = 0xff6356};

static void rectangle(unsigned x, unsigned y, unsigned w, unsigned h, unsigned color)
{
    if (!pixels) return;
    for (unsigned j = 0; j < h; ++j) {
        unsigned d = x ? corner(j, h) : 0;
        fill(x*8+d, y+j, w*8-2*d, 1, device_color(palette[color]));
    }
}

static void caption(unsigned row, unsigned center, const char *text, unsigned color)
{
    unsigned len = 0;
    while (text[len] && len < 78)
        ++len;
    if (!pixels) {
        if (row == 432 && text[0] >= '0' && text[0] <= '9')
            return;
        CHAR16 str[81];
        for (unsigned i = 0; i < len; ++i)
            str[i] = (uint8_t)text[i];
        str[len] = '\r';
        str[len+1] = '\n';
        str[len+2] = 0;
        install_show(console, str);
        return;
    }
    unsigned x = (center * 2 - len) / 2 * 8;
    for (unsigned k = 0; k < len; ++k)
        for (unsigned j = 0; j < 16; ++j)
            for (unsigned i = 0; i < 8; ++i)
                if (font_8x16[(uint8_t)text[k] * 16 + j] & (1u << i))
                    fill(x + k * 8 + i, row + j, 1, 1, device_color(palette[color]));
}

static void setup_screen(EFI_SYSTEM_TABLE *system)
{
    static const EFI_GUID guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
    console = system;
    if (EFI_ERROR(system->BootServices->LocateProtocol(&guid, NULL, (void **)&gop)) ||
        !gop || !gop->Mode || !gop->Mode->Info)
        return;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *m = gop->Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *i = m->Info;
    unsigned w = i->HorizontalResolution, h = i->VerticalResolution;
    stride = i->PixelsPerScanLine;
    if (w < 640 || h < 480 || stride < w || i->PixelFormat > 1 || !m->FrameBufferBase ||
        m->FrameBufferBase > UINTPTR_MAX || m->FrameBufferSize > UINTPTR_MAX - m->FrameBufferBase ||
        (uint64_t)stride * h > m->FrameBufferSize / 4)
        return;
    pixels = (void *)(uintptr_t)m->FrameBufferBase;
    rgb = !i->PixelFormat;
    scale = w >= 1280 && h >= 960 ? 2 : 1;
    left = (w - 640 * scale) / 2;
    top = (h - 480 * scale) / 2;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
            pixels[y * stride + x] = device_color(0x0d0908);
    for (unsigned y = 0; y < 318; ++y)
        for (unsigned x = 0; x < 480; ++x) {
            const uint8_t *p = bare_logo_pixels + (y * 424 / 318 * 640 + x * 640 / 480) * 3;
            fill(80 + x, y + 1, 1, 1, device_color(p[0] << 16 | p[1] << 8 | p[2]));
        }
}

static unsigned key(void) { return install_key(console); }
static void trace(const char *text) { bare_serial(text); }

static bool update_done;

static void finish_update(EFI_SYSTEM_TABLE *system)
{
    if (!update_done) {
        key();
        return;
    }
    while (key() != 13) { }
    system->RuntimeServices->ResetSystem(0, EFI_SUCCESS, 0, NULL);
}

void update_screen(const char *title, const char *detail, unsigned percent)
{
    if (percent == 100) {
        popup(title);
        line(24, "Remove the USB drive before restarting.", WHITE);
        button(40, "Restart computer", true);
        update_done = true;
    } else if (detail) {
        message(title, detail, percent);
    } else {
        clear_panel();
        line(20, title, WHITE);
    }
}

static DiskRow update_names[9];

unsigned update_select(unsigned count)
{
    return select_update(update_names, count, true);
}

unsigned update_confirm(unsigned index, bool update, bool restore)
{
    return update_action(&update_names[index], update, restore, true);
}

static bool exact(EfiInstallFile *file, void *output, size_t length)
{
    uint8_t *bytes = output;
    while (length) {
        size_t count = length;
        if (EFI_ERROR(file->read(file, &count, bytes)) || !count || count > length)
            return false;
        bytes += count;
        length -= count;
    }
    return true;
}

/* A filesystem handle often names a partition. Exclude its containing disk
 * by comparing complete device path nodes through the end of the disk path. */
static bool source_disk(const EFI_DEVICE_PATH *disk, const EFI_DEVICE_PATH *source)
{
    unsigned remaining = 4096;
    while (remaining >= sizeof(*disk) && !dp_end(disk) && !dp_end(source)) {
        if (disk->Length < sizeof(*disk) || disk->Length > remaining ||
            disk->Length != source->Length || memcmp(disk, source, disk->Length))
            return false;
        remaining -= disk->Length;
        disk = (const void *)((const uint8_t *)disk + disk->Length);
        source = (const void *)((const uint8_t *)source + source->Length);
    }
    return dp_end(disk);
}

/* Keep the controller and port instead of the trailing, often zero, EUI.
 * The enumeration number also distinguishes identical USB bridges. */
static void device_name(char name[80], unsigned index, const EFI_DEVICE_PATH *node)
{
    const char *bus = "Disk";
    unsigned port = UINT32_MAX, pci = UINT32_MAX, function = 0, esp = 0;
    for (unsigned left = 4096; left >= sizeof(*node) && !dp_end(node);) {
        const uint8_t *p = (const void *)node;
        if (node->Length < sizeof(*node) || node->Length > left) break;
        if (node->Type == DP_HARDWARE && node->SubType == 1 && node->Length >= 6) {
            pci = p[5];
            function = p[4];
        } else if (node->Type == DP_MESSAGING && node->Length >= 6) {
            switch (node->SubType) {
            case 1: bus = "ATA"; port = 2*p[4]+p[5]; break;
            case DP_MSG_USB: bus = "USB"; port = p[4]; break;
            case 18: bus = "SATA"; port = p[4] + 256u*p[5]; break;
            case 23:
                if (node->Length >= 8) { bus = "NVMe"; port = volume_word(p+4); }
                break;
            case DP_MSG_SD: bus = "SD"; port = p[4]; break;
            case DP_MSG_EMMC: bus = "eMMC"; port = p[4]; break;
            }
        } else if (node->Type == DP_MEDIA && node->SubType == DP_MEDIA_HARDDRIVE) {
            if (node->Length >= sizeof(HARDDRIVE_DEVICE_PATH)) esp = volume_word(p+4);
            break;
        }
        left -= node->Length;
        node = (const void *)(p + node->Length);
    }
    char *end = append(append(number_text(name, index), ". "), bus);
    if (port != UINT32_MAX) end = number_text(append(end, " "), port);
    if (pci != UINT32_MAX) {
        end = number_text(append(end, "  PCI "), pci);
        end = number_text(append(end, "."), function);
    }
    if (esp) number_text(append(end, "  ESP "), esp);
}

/* Partition Block I/O may report 512-byte logical sectors even on 4Kn.
 * Use only the exact parent for display. Selection and writes continue
 * to use the independently validated EFI filesystem handle. */
void update_target(unsigned index, const EFI_DEVICE_PATH *partition, bool pending, bool restore)
{
    char name[80];
    device_name(name, index, partition);
    DiskRow *row = &update_names[index-1];
    const char *state = pending ? "Interrupted" : restore ? "Restore available" : "Installed";
    disk_fields(row, name, "--", "--", state);
    EFI_BOOT_SERVICES *bs = console->BootServices;
    EFI_HANDLE *handles;
    size_t count;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &block_guid, NULL, &count, &handles))) return;
    for (size_t i = 0; i < count; ++i) {
        EFI_BLOCK_IO_PROTOCOL *block;
        EFI_DEVICE_PATH *path;
        if (EFI_ERROR(bs->HandleProtocol(handles[i], &block_guid, (void **)&block)) ||
            EFI_ERROR(bs->HandleProtocol(handles[i], &path_guid, (void **)&path)) || !path ||
            !block || !block->Media || block->Media->LogicalPartition || !block->Media->MediaPresent)
            continue;
        const EFI_DEVICE_PATH *p = partition, *d = path;
        unsigned left = 4096;
        while (left >= sizeof(*p) && !dp_end(d) && p->Type != DP_MEDIA &&
               p->Length >= sizeof(*p) && p->Length <= left &&
               d->Length == p->Length && !memcmp(d, p, p->Length)) {
            left -= p->Length;
            p = (const void *)((const uint8_t *)p + p->Length);
            d = (const void *)((const uint8_t *)d + d->Length);
        }
        if (left < sizeof(*p) || !dp_end(d) || p->Type != DP_MEDIA ||
            p->SubType != DP_MEDIA_HARDDRIVE) continue;
        unsigned bytes = block->Media->BlockSize;
        if (bytes == 512 || bytes == 4096)
            disk_info(row, name, block->Media->LastBlock, bytes == 4096, state);
        break;
    }
    bs->FreePool(handles);
}

static bool read_image(void *context, uint64_t lba, unsigned sectors, void *buffer)
{
    InstallSource *source = context;
    EfiInstallFile *file = source->file;
    return !EFI_ERROR(file->set_position(file, sizeof(InstallImage) + lba * source->sector_bytes)) &&
           exact(file, buffer, (size_t)sectors * source->sector_bytes);
}

static bool read_target(void *context, uint64_t lba, unsigned sectors, void *buffer)
{
    Target *disk = context;
    return !EFI_ERROR(disk->block->ReadBlocks(disk->block, disk->media_id, lba,
                                               (size_t)sectors * disk->sector_bytes, buffer));
}

static bool write_target(void *context, uint64_t lba, unsigned sectors, const void *buffer)
{
    Target *disk = context;
    return !EFI_ERROR(disk->block->WriteBlocks(disk->block, disk->media_id, lba,
                                                (size_t)sectors * disk->sector_bytes, buffer));
}

static bool flush_target(void *context)
{
    Target *disk = context;
    return !EFI_ERROR(disk->block->FlushBlocks(disk->block));
}

static unsigned find_targets(EFI_BOOT_SERVICES *bs, const EFI_DEVICE_PATH *source,
                             const InstallBundle *bundles, unsigned bundle_count,
                             uint8_t *scratch, Target targets[MAX_TARGETS], Choice items[MAX_TARGETS])
{
    size_t handles_count;
    EFI_HANDLE *handles;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &block_guid, NULL, &handles_count, &handles)))
        return 0;
    unsigned count = 0;
    for (size_t i = 0; i < handles_count && count < MAX_TARGETS; ++i) {
        Target candidate;
        if (EFI_ERROR(bs->HandleProtocol(handles[i], &block_guid, (void **)&candidate.block)) ||
            EFI_ERROR(bs->HandleProtocol(handles[i], &path_guid, (void **)&candidate.path)))
            continue;
        EFI_BLOCK_IO_MEDIA *m = candidate.block->Media;
        if (!m || !candidate.path || !m->MediaPresent || m->LogicalPartition || m->ReadOnly ||
            m->IoAlign > PAGE || source_disk(candidate.path, source))
            continue;
        unsigned matched = bundle_count;
        for (unsigned b = 0; b < bundle_count; ++b) {
            if (m->BlockSize == bundles[b].sector_bytes) {
                matched = b;
                break;
            }
        }
        if (matched >= bundle_count || m->LastBlock < (uint64_t)bundles[matched].header.sectors - 1)
            continue;
        candidate.media_id = m->MediaId;
        candidate.sector_bytes = bundles[matched].sector_bytes;
        candidate.last = m->LastBlock;
        candidate.bundle_index = matched;
        InstallIo target = {.context = &candidate, .read = read_target};
        char name[80];
        device_name(name, count+1, candidate.path);
        if (describe(&items[count], &target, &bundles[matched].header, candidate.last, scratch, name))
        {
            targets[count] = candidate;
            items[count].disk.context = &targets[count];
            ++count;
        }
    }
    bs->FreePool(handles);
    return count;
}

uint16_t install_key(EFI_SYSTEM_TABLE *system)
{
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input = system->ConIn;
    if (!input)
        return 0;
    for (;;) {
        size_t index;
        EFI_EVENT event = input->WaitForKey;
        if (EFI_ERROR(system->BootServices->WaitForEvent(1, &event, &index)))
            return 0;
        EFI_INPUT_KEY pressed;
        EFI_STATUS status = input->ReadKeyStroke(input, &pressed);
        if (status == EFI_NOT_READY)
            continue;
        if (EFI_ERROR(status)) return 0;
        if (pressed.ScanCode == 0x17) return 27;
        if (pressed.ScanCode == 1 || pressed.ScanCode == 4) return KEY_UP;
        if (pressed.ScanCode == 2 || pressed.ScanCode == 3) return KEY_DOWN;
        if (pressed.UnicodeChar) return pressed.UnicodeChar;
    }
}

bool bare_setup_ftp, bare_setup_debug;
extern EFI_STATUS setup_diagnostics(EFI_HANDLE image, EFI_SYSTEM_TABLE *system);

EFI_STATUS bare_install_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system)
{
    EFI_BOOT_SERVICES *bs = system->BootServices;
    EFI_LOADED_IMAGE_PROTOCOL *loaded;
    EfiInstallFs *fs;
    EFI_DEVICE_PATH *source;
    bare_serial_init();
    if (EFI_ERROR(bs->HandleProtocol(image, &loaded_guid, (void **)&loaded)) ||
        EFI_ERROR(bs->HandleProtocol(loaded->DeviceHandle, &fs_guid, (void **)&fs)) ||
        EFI_ERROR(bs->HandleProtocol(loaded->DeviceHandle, &path_guid, (void **)&source)))
        return EFI_LOAD_ERROR;
    EfiInstallFile *root, *file;
    if (EFI_ERROR(fs->open_volume(fs, &root)))
        return EFI_LOAD_ERROR;
    EFI_STATUS status = root->open(root, &file, L"\\UPGRADE.TAG", 1, 0);
    if (status != EFI_NOT_FOUND) {
        if (status == EFI_SUCCESS) {
            char marker[8];
            size_t extra = 1;
            const bool valid = exact(file, marker, sizeof(marker)) && !memcmp(marker, "B86UPG01", sizeof(marker)) &&
                               file->read(file, &extra, marker) == EFI_SUCCESS && !extra;
            file->close(file);
            status = valid ? bs->SetWatchdogTimer(0, 0, 0, NULL) : EFI_LOAD_ERROR;
            if (status == EFI_SUCCESS) {
                setup_screen(system);
                status = bare_upgrade(system, root, source, &fs_guid, false);
                root->close(root);
                finish_update(system);
                return status;
            }
        }
        root->close(root);
        return status;
    }
    InstallBundle bundles[2];
    memset(bundles, 0, sizeof(bundles));
    unsigned bundle_count = 0;
    status = root->open(root, &bundles[0].file, L"\\INSTALL.PAK", 1, 0);
    if (EFI_ERROR(status)) {
        root->close(root);
        return status;
    }
    bundle_count = 1;
    EFI_STATUS st4k = root->open(root, &bundles[1].file, L"\\INST4K.PAK", 1, 0);
    root->close(root);
    if (st4k == EFI_SUCCESS) {
        bundle_count = 2;
    } else if (st4k != EFI_NOT_FOUND) {
        bundles[0].file->close(bundles[0].file);
        return st4k;
    }

    EFI_PHYSICAL_ADDRESS allocation = UINT32_MAX;
    const size_t pages = (2 * CHUNK + 2 * PAGE) / PAGE;
    status = EFI_LOAD_ERROR;
    for (unsigned b = 0; b < bundle_count; ++b) {
        if (!exact(bundles[b].file, &bundles[b].header, sizeof(bundles[b].header)))
            goto close;
        bundles[b].sector_bytes = install_sector_size(&bundles[b].header);
        if (!bundles[b].sector_bytes)
            goto close;
        if (b == 1 && (bundles[1].sector_bytes != INSTALL_SECTOR_4K ||
                       bundles[1].sector_bytes == bundles[0].sector_bytes))
            goto close;
    }
    if (EFI_ERROR(bs->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, &allocation)))
        goto close;
    bundles[0].mbr = (void *)(uintptr_t)allocation;
    bundles[1].mbr = bundles[0].mbr + PAGE;
    uint8_t *data = bundles[1].mbr + PAGE, *verify = data + CHUNK;
    status = bs->SetWatchdogTimer(0, 0, 0, NULL);
    if (EFI_ERROR(status))
        goto release;
    setup_screen(system);
    message("Fenix86    /    UEFI setup", "Finding disks...", 0);
    Target targets[MAX_TARGETS];
    Choice items[MAX_TARGETS];
    unsigned count = find_targets(bs, source, bundles, bundle_count, verify, targets, items);
    status = EFI_SUCCESS;
    unsigned selected;
    bool installed = false;
    if (fs->open_volume(fs, &root) == EFI_SUCCESS) {
        installed = bare_upgrade(system, root, source, &fs_guid, true) == EFI_SUCCESS;
        root->close(root);
    }
    for (;;) {
        selected = choose(items, count, installed);
        if (selected != DIAGNOSTICS && selected != FTP_SETUP && selected != DEBUG_SETUP) break;
        setup_ftp = selected == FTP_SETUP;
        if (selected != DIAGNOSTICS || host_tests((void *)data, items, count)) {
            if (setup_ftp) {
                trace("Fenix86 installer: FTP selected\n");
                message("FTP server", "Starting network services...", 0);
            } else message(selected == DEBUG_SETUP ? "DEBUG" : "HARDWARE TEST", "Starting the diagnostic PC...", 0);
            for (unsigned i = 0; i < bundle_count; ++i)
                bundles[i].file->close(bundles[i].file);
            bs->FreePages(allocation, pages);
            bare_setup_ftp = setup_ftp;
            bare_setup_debug = selected == DEBUG_SETUP;
            EFI_STATUS ret = setup_diagnostics(image, system);
            message("Diagnostic PC could not start", "Press a key to exit.", 0);
            key();
            return ret;
        }
        setup_screen(system);
    }
    if (selected == RESTART) {
        system->RuntimeServices->ResetSystem(0, EFI_SUCCESS, 0, NULL);
        goto release;
    }
    if (selected == CANCEL)
        goto canceled;
    if (selected == UPDATE) {
        status = fs->open_volume(fs, &root);
        if (!EFI_ERROR(status)) {
            status = bare_upgrade(system, root, source, &fs_guid, false);
            root->close(root);
            finish_update(system);
        }
        goto release;
    }
    Target *disk = &targets[selected];
    const Choice *choice = &items[selected];
    InstallBundle *bundle = &bundles[disk->bundle_index];
    InstallSource chosen_source = {.file = bundle->file, .sector_bytes = bundle->sector_bytes};
    InstallIo chosen_input = {.context = &chosen_source, .read = read_image};
    InstallIo target = {.context = disk, .read = read_target, .write = write_target, .flush = flush_target};
    EFI_BLOCK_IO_MEDIA *m = disk->block->Media;
    if (m && m->MediaPresent && !m->LogicalPartition && !m->ReadOnly &&
        m->MediaId == disk->media_id && m->BlockSize == disk->sector_bytes &&
        m->LastBlock == disk->last && m->IoAlign <= PAGE && !source_disk(disk->path, source) &&
        read_image(&chosen_source, bundle->header.sectors - 1, 1, data) &&
        install_probe(&chosen_input, &bundle->header, bundle->mbr, data) &&
        install_run(&chosen_input, &target, &bundle->header, disk->last, choice->kind,
                    bundle->mbr, data, verify, CHUNK / bundle->sector_bytes,
                    choice->kind == INSTALL_OCCUPIED, choice->identity, progress_ui)) {
        /* Release every handle before inviting removal of the install USB. */
        for (unsigned i = 0; i < bundle_count; ++i)
            bundles[i].file->close(bundles[i].file);
        bs->FreePages(allocation, pages);
        installed_screen();
        system->RuntimeServices->ResetSystem(0, EFI_SUCCESS, 0, NULL);
        return EFI_DEVICE_ERROR;
    } else {
        status = EFI_DEVICE_ERROR;
        failure_screen("Installation stopped", "Disk or verification error. Press any key to exit.");
        bare_serial("Fenix86 installer: installation failed\n");
    }
    key();
    goto release;
canceled:
    message("Installation canceled", "No changes made.", 0);
    bare_serial("Fenix86 installer: canceled\n");
release:
    bs->FreePages(allocation, pages);
close:
    for (unsigned b = 0; b < bundle_count; ++b) {
        if (bundles[b].file)
            bundles[b].file->close(bundles[b].file);
    }
    return status;
}
