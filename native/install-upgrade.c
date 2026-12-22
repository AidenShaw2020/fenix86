/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include "install-copy.h"
#include "install-fs.h"
#include "payload.h"
#include <string.h>

enum { CHUNK = 32768, MAX_EFI_BYTES = 16 * 1024 * 1024, MACHINE_IA32 = 0x14c, MACHINE_X64 = 0x8664 };
enum { FILE_READ = 1, FILE_WRITE = 2, FILE_DIRECTORY = 16 };
#define FILE_CREATE (UINT64_C(1) << 63)

static const EFI_GUID file_info_guid =
    {0x09576e92, 0x6d3f, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID path_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static const EFI_GUID block_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
static const CHAR16 journal_name[] = L"\\EFI\\BOOT\\BAREUPG.DAT";
static const char journal_magic[8] = {'B', '8', '6', 'U', 'P', 'G', '0', '1'};
static const char rollback_magic[8] = {'B', '8', '6', 'R', 'L', 'B', '0', '1'};
static const struct {
    unsigned machine;
    const CHAR16 *source, *live, *staged, *backup, *live_leaf, *backup_leaf;
} images[] = {
    {MACHINE_IA32, L"\\UEFI32.EFI", L"\\EFI\\BOOT\\BOOTIA32.EFI", L"\\EFI\\BOOT\\B86IA32.NEW",
     L"\\EFI\\BOOT\\B86IA32.BAK", L"BOOTIA32.EFI", L"B86IA32.BAK"},
    {MACHINE_X64, L"\\UEFI64.EFI", L"\\EFI\\BOOT\\BOOTX64.EFI", L"\\EFI\\BOOT\\B86X64.NEW",
     L"\\EFI\\BOOT\\B86X64.BAK", L"BOOTX64.EFI", L"B86X64.BAK"},
};

typedef struct {
    uint64_t size, bytes, allocated;
    EFI_TIME created, accessed, modified;
    uint64_t attributes;
    CHAR16 name[128];
} FileInfo;

typedef struct { uint32_t size, crc; } Fingerprint;
typedef struct {
    char magic[8];
    Fingerprint previous[2], next[2];
    uint32_t crc;
} Journal;

typedef struct {
    EFI_BLOCK_IO_PROTOCOL *block;
    EfiInstallFile *root;
    Journal journal;
    uint8_t *buffer;
    bool pending, can_update, can_rollback;
} Upgrade;

static bool read_bytes(EfiInstallFile *file, void *data, size_t size)
{
    size_t read = size;
    return file->read(file, &read, data) == EFI_SUCCESS && read == size;
}

static bool write_bytes(EfiInstallFile *file, const void *data, size_t size)
{
    size_t wrote = size;
    return file->write(file, &wrote, data) == EFI_SUCCESS && wrote == size;
}

static bool file_info(EfiInstallFile *file, FileInfo *info)
{
    size_t size = sizeof(*info);
    return file->get_info(file, &file_info_guid, &size, info) == EFI_SUCCESS &&
           size > offsetof(FileInfo, name) && !(info->attributes & FILE_DIRECTORY);
}

static unsigned get16(const uint8_t *bytes)
{
    return bytes[0] | (unsigned)bytes[1] << 8;
}

static uint32_t get32(const uint8_t *bytes)
{
    return get16(bytes) | (uint32_t)get16(bytes + 2) << 16;
}

/* Return SUCCESS for a complete Fenix86 application, NOT_FOUND for an absent
 * name, and an error for an unrelated, truncated or unreadable file. */
static EFI_STATUS fingerprint(EfiInstallFile *root, const CHAR16 *name, unsigned machine,
                              uint8_t *buffer, Fingerprint *result)
{
    static const char identity[] = "Fenix86: native UEFI loader\n";
    EfiInstallFile *file;
    EFI_STATUS status = root->open(root, &file, name, FILE_READ, 0);
    if (status != EFI_SUCCESS)
        return status;
    status = EFI_LOAD_ERROR;
    FileInfo info;
    if (!file_info(file, &info) || info.bytes < 128 || info.bytes > MAX_EFI_BYTES ||
        !read_bytes(file, buffer, 64) || get16(buffer) != 0x5a4d)
        goto done;
    uint32_t pe = get32(buffer + 60);
    if (pe > info.bytes - 94 || file->set_position(file, pe) != EFI_SUCCESS ||
        !read_bytes(file, buffer, 94) || get32(buffer) != 0x4550 ||
        get16(buffer + 4) != machine || get16(buffer + 20) < 70 ||
        get16(buffer + 24) != (machine == MACHINE_IA32 ? 0x10b : 0x20b) ||
        get16(buffer + 92) != 10 || file->set_position(file, 0) != EFI_SUCCESS)
        goto done;
    uint32_t crc = UINT32_MAX;
    unsigned match = 0;
    for (uint32_t left = (uint32_t)info.bytes; left;) {
        unsigned count = left < CHUNK ? left : CHUNK;
        if (!read_bytes(file, buffer, count))
            goto done;
        crc = install_crc_update(crc, buffer, count);
        for (unsigned i = 0; match < sizeof(identity) - 1 && i < count; ++i)
            match = buffer[i] == identity[match] ? match + 1 : (buffer[i] == identity[0]);
        left -= count;
    }
    if (match == sizeof(identity) - 1) {
        *result = (Fingerprint){(uint32_t)info.bytes, ~crc};
        status = EFI_SUCCESS;
    }
done:
    file->close(file);
    return status;
}

static bool equal(Fingerprint a, Fingerprint b)
{
    return a.size == b.size && a.crc == b.crc;
}

static bool payload_present(EfiInstallFile *root)
{
    EfiInstallFile *file;
    if (root->open(root, &file, L"\\FENIX86.PAK", FILE_READ, 0) != EFI_SUCCESS &&
        root->open(root, &file, L"\\BARE86.PAK", FILE_READ, 0) != EFI_SUCCESS)
        return false;
    BarePayload payload;
    FileInfo info;
    bool valid = file_info(file, &info) && read_bytes(file, &payload, sizeof(payload)) &&
                 bare_payload_bytes(&payload) == info.bytes;
    file->close(file);
    return valid;
}

static bool close_flushed(EfiInstallFile *file)
{
    const bool flushed = file->flush(file) == EFI_SUCCESS;
    return file->close(file) == EFI_SUCCESS && flushed;
}

static bool flush_volume(const Upgrade *upgrade)
{
    return upgrade->block->FlushBlocks(upgrade->block) == EFI_SUCCESS;
}

static bool remove_file(const Upgrade *upgrade, const CHAR16 *name)
{
    EfiInstallFile *file;
    EFI_STATUS status = upgrade->root->open(upgrade->root, &file, name, FILE_READ | FILE_WRITE, 0);
    if (status == EFI_NOT_FOUND)
        return true;
    return status == EFI_SUCCESS && file->delete_file(file) == EFI_SUCCESS && flush_volume(upgrade);
}

static bool rename_file(const Upgrade *upgrade, const CHAR16 *from, const CHAR16 *leaf)
{
    EfiInstallFile *file;
    if (upgrade->root->open(upgrade->root, &file, from, FILE_READ | FILE_WRITE, 0) != EFI_SUCCESS)
        return false;
    FileInfo info;
    bool ok = file_info(file, &info);
    if (ok) {
        unsigned i = 0;
        do {
            info.name[i] = leaf[i];
        } while (leaf[i++]);
        size_t bytes = offsetof(FileInfo, name) + i * sizeof(CHAR16);
        info.size = bytes;
        ok = file->set_info(file, &file_info_guid, bytes, &info) == EFI_SUCCESS;
    }
    return close_flushed(file) && ok && flush_volume(upgrade);
}

static uint32_t journal_crc(const Journal *journal)
{
    return ~install_crc_update(UINT32_MAX, (const uint8_t *)journal, offsetof(Journal, crc));
}

static bool read_journal(Upgrade *upgrade, const Fingerprint package[2], bool rollback)
{
    EfiInstallFile *file;
    Journal *journal = &upgrade->journal;
    const char *magic = rollback ? rollback_magic : journal_magic;
    EFI_STATUS status = upgrade->root->open(upgrade->root, &file, journal_name, FILE_READ, 0);
    upgrade->pending = status == EFI_SUCCESS;
    if (status == EFI_NOT_FOUND) {
        memcpy(journal->magic, magic, sizeof(journal->magic));
        if (!rollback)
            memcpy(journal->next, package, sizeof(journal->next));
        return true;
    }
    if (status != EFI_SUCCESS)
        return false;
    FileInfo info;
    const Fingerprint *version = rollback ? journal->previous : journal->next;
    bool ok = file_info(file, &info) && info.bytes == sizeof(*journal) &&
              read_bytes(file, journal, sizeof(*journal)) &&
              !memcmp(journal->magic, magic, sizeof(journal->magic)) &&
              journal->crc == journal_crc(journal) &&
              equal(version[0], package[0]) && equal(version[1], package[1]);
    file->close(file);
    return ok;
}

static bool save_journal(Upgrade *upgrade)
{
    EfiInstallFile *file;
    upgrade->journal.crc = journal_crc(&upgrade->journal);
    if (upgrade->root->open(upgrade->root, &file, journal_name, FILE_READ | FILE_WRITE | FILE_CREATE, 0) != EFI_SUCCESS)
        return false;
    bool ok = write_bytes(file, &upgrade->journal, sizeof(upgrade->journal));
    return close_flushed(file) && ok && flush_volume(upgrade);
}

static bool inspect(Upgrade *upgrade, const Fingerprint package[2], bool rollback)
{
    if (!payload_present(upgrade->root) || !read_journal(upgrade, package, rollback))
        return false;
    bool differs = false;
    for (unsigned i = 0; i < 2; ++i) {
        Fingerprint live, backup, temporary;
        unsigned machine = images[i].machine;
        EFI_STATUS running = fingerprint(upgrade->root, images[i].live, machine, upgrade->buffer, &live);
        EFI_STATUS archived = fingerprint(upgrade->root, images[i].backup, machine, upgrade->buffer, &backup);
        if (archived != EFI_SUCCESS && archived != EFI_NOT_FOUND)
            return false;
        if (!upgrade->pending) {
            if (running != EFI_SUCCESS ||
                fingerprint(upgrade->root, images[i].staged, machine, upgrade->buffer, &temporary) != EFI_NOT_FOUND)
                return false;
            upgrade->journal.previous[i] = live;
            if (rollback) {
                if (!equal(live, package[i]) || archived != EFI_SUCCESS)
                    return false;
                upgrade->journal.next[i] = backup;
                differs |= !equal(live, backup);
            }
        } else {
            const Fingerprint previous = upgrade->journal.previous[i];
            const Fingerprint next = upgrade->journal.next[i];
            const bool recoverable = archived == EFI_SUCCESS && equal(backup, previous);
            const bool published = running == EFI_SUCCESS && equal(live, next);
            if (running == EFI_SUCCESS) {
                if (!equal(live, previous) && !(published && recoverable))
                    return false;
            } else if (running != EFI_NOT_FOUND || !recoverable) {
                return false;
            }
            if (rollback && !published && !(archived == EFI_SUCCESS && equal(backup, next)) &&
                (fingerprint(upgrade->root, images[i].staged, machine,
                             upgrade->buffer, &temporary) != EFI_SUCCESS || !equal(temporary, next)))
                return false;
        }
    }
    return !rollback || upgrade->pending || differs;
}

static bool matches(const Upgrade *upgrade, const CHAR16 *name, unsigned i, Fingerprint expected)
{
    Fingerprint actual;
    return fingerprint(upgrade->root, name, images[i].machine, upgrade->buffer, &actual) == EFI_SUCCESS &&
           equal(actual, expected);
}

static bool stage_file(const Upgrade *upgrade, EfiInstallFile *source, unsigned i, bool rollback)
{
    const Fingerprint next = upgrade->journal.next[i];
    if (matches(upgrade, images[i].live, i, next) || matches(upgrade, images[i].staged, i, next))
        return true;
    const CHAR16 *name = images[i].source;
    if (rollback) {
        source = upgrade->root;
        name = images[i].backup;
        if (!matches(upgrade, name, i, next))
            return false;
    }
    if (!remove_file(upgrade, images[i].staged))
        return false;
    EfiInstallFile *input, *output;
    if (source->open(source, &input, name, FILE_READ, 0) != EFI_SUCCESS)
        return false;
    bool ok = upgrade->root->open(upgrade->root, &output, images[i].staged,
                                 FILE_READ | FILE_WRITE | FILE_CREATE, 0) == EFI_SUCCESS;
    if (ok) {
        for (uint32_t left = next.size; ok && left;) {
            unsigned count = left < CHUNK ? left : CHUNK;
            ok = read_bytes(input, upgrade->buffer, count) && write_bytes(output, upgrade->buffer, count);
            left -= count;
        }
        ok = close_flushed(output) && ok;
    }
    input->close(input);
    return ok && flush_volume(upgrade) && matches(upgrade, images[i].staged, i, next);
}

static bool publish(const Upgrade *upgrade, unsigned i)
{
    Fingerprint next = upgrade->journal.next[i], previous = upgrade->journal.previous[i];
    if (matches(upgrade, images[i].live, i, next))
        return true;
    if (!matches(upgrade, images[i].staged, i, next))
        return false;
    if (matches(upgrade, images[i].live, i, previous) &&
        (!remove_file(upgrade, images[i].backup) ||
         !rename_file(upgrade, images[i].live, images[i].backup_leaf)))
        return false;
    if (!matches(upgrade, images[i].backup, i, previous))
        return false;
    bare_serial(i ? "Fenix86 updater: x64 backup verified\n" : "Fenix86 updater: IA-32 backup verified\n");
    return rename_file(upgrade, images[i].staged, images[i].live_leaf) &&
           matches(upgrade, images[i].live, i, next);
}

/* Compare the complete disk prefix before the hard-drive partition node. */
static unsigned partition_prefix(const EFI_DEVICE_PATH *path)
{
    unsigned bytes = 0;
    while (path && bytes < 4096 && !dp_end(path) &&
           path->Length >= sizeof(*path) && path->Length <= 4096 - bytes) {
        if (path->Type == 4 && path->SubType == 1)
            return bytes;
        bytes += path->Length;
        path = (const void *)((const uint8_t *)path + path->Length);
    }
    return 0;
}

EFI_STATUS bare_upgrade(EFI_SYSTEM_TABLE *system, EfiInstallFile *source,
                        const EFI_DEVICE_PATH *source_path, const EFI_GUID *fs_guid, bool probe)
{
    EFI_BOOT_SERVICES *bs = system->BootServices;
    unsigned source_prefix = partition_prefix(source_path);
    void *buffer;
    if (!source_prefix || EFI_ERROR(bs->AllocatePool(EfiLoaderData, CHUNK, &buffer)))
        return EFI_LOAD_ERROR;
    EFI_STATUS status = EFI_LOAD_ERROR;
    if (!probe) update_screen("UEFI update", "Finding Fenix86 installations...", 0);
    Fingerprint next[2];
    bool package_ready = false;
    EFI_HANDLE *handles;
    size_t count;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, fs_guid, 0, &count, &handles)))
        goto release;

    Upgrade targets[9];
    unsigned found = 0;
    for (size_t i = 0; i < count && found < 9; ++i) {
        Upgrade target = {.buffer = buffer};
        EfiInstallFs *fs;
        EFI_DEVICE_PATH *path;
        if (EFI_ERROR(bs->HandleProtocol(handles[i], fs_guid, (void **)&fs)) ||
            EFI_ERROR(bs->HandleProtocol(handles[i], &block_guid, (void **)&target.block)) ||
            EFI_ERROR(bs->HandleProtocol(handles[i], &path_guid, (void **)&path)))
            continue;
        const EFI_BLOCK_IO_MEDIA *media = target.block->Media;
        unsigned prefix = partition_prefix(path);
        if (!media || !media->LogicalPartition || !media->MediaPresent || media->ReadOnly ||
            !prefix || (prefix == source_prefix && !memcmp(path, source_path, prefix)) ||
            fs->open_volume(fs, &target.root) != EFI_SUCCESS)
            continue;
        /* Do not scan the USB runtime files on a normal first install. */
        if (!package_ready) {
            if (!payload_present(target.root)) {
                target.root->close(target.root);
                continue;
            }
            for (unsigned j = 0; j < 2; ++j) {
                if (fingerprint(source, images[j].source, images[j].machine, buffer, &next[j]) != EFI_SUCCESS) {
                    target.root->close(target.root);
                    bs->FreePool(handles);
                    goto release;
                }
            }
            package_ready = true;
        }
        target.can_update = inspect(&target, next, false);
        const bool update_pending = target.can_update && target.pending;
        if (!update_pending)
            target.can_rollback = inspect(&target, next, true);
        if (target.can_update || target.can_rollback) {
            targets[found++] = target;
            if (probe) break;
            update_target(found, path, target.pending, target.can_rollback);
            if (target.pending)
                bare_serial("Fenix86 updater: resumable target\n");
        } else {
            target.root->close(target.root);
        }
    }
    bs->FreePool(handles);
    status = EFI_NOT_FOUND;
    if (probe) {
        if (found) status = EFI_SUCCESS;
        goto close_targets;
    }
    if (!found) {
        update_screen("No matching Fenix86 EFI partition", "Press a key to exit.", 0);
        bare_serial("Fenix86 updater: no eligible target\n");
        goto release;
    }
    bare_serial("Fenix86 updater: select target\n");
    unsigned chosen = update_select(found);
    if (chosen == found) goto canceled;
    Upgrade *target = &targets[chosen];
    bare_serial("Fenix86 updater: select action\n");
    unsigned action = update_confirm(chosen, target->can_update, target->can_rollback);
    if (!action) goto canceled;
    const bool rollback = action == 2;
    status = EFI_DEVICE_ERROR;
    update_screen("", "Checking and staging the EFI files...", 50);
    if (inspect(target, next, rollback)) {
        bool current = !rollback && !target->pending && equal(target->journal.previous[0], next[0]) &&
                       equal(target->journal.previous[1], next[1]);
        if (current || ((target->pending || save_journal(target)) &&
                        stage_file(target, source, 0, rollback) && stage_file(target, source, 1, rollback) &&
                        publish(target, 0) && publish(target, 1) &&
                        remove_file(target, images[0].staged) && remove_file(target, images[1].staged) &&
                        remove_file(target, journal_name))) {
            update_screen(rollback ? "UEFI rollback verified" : "UEFI update verified",
                          "Remove the USB drive before restarting.", 100);
            bare_serial(rollback ? "Fenix86 updater: rollback verified\n" : "Fenix86 updater: update verified\n");
            status = EFI_SUCCESS;
        }
    }
    if (status != EFI_SUCCESS) {
        update_screen("Update stopped", "Restart with the same USB drive to resume. Press a key to exit.", 0);
        bare_serial("Fenix86 updater: update failed\n");
    }
    goto close_targets;
canceled:
    update_screen("Update canceled", "Press a key to exit.", 0);
    status = EFI_SUCCESS;
    bare_serial("Fenix86 updater: canceled\n");
close_targets:
    for (unsigned i = 0; i < found; ++i)
        targets[i].root->close(targets[i].root);
release:
    if (!probe && status == EFI_LOAD_ERROR)
        update_screen("Update unavailable", "Check the USB drive. Press a key to exit.", 0);
    bs->FreePool(buffer);
    return status;
}
