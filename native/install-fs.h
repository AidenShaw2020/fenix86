/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_INSTALL_FS_H
#define FENIX86_INSTALL_FS_H
#include "efi.h"

typedef struct EfiInstallFile {
    uint64_t revision;
    EFI_STATUS (*open)(struct EfiInstallFile *, struct EfiInstallFile **, const CHAR16 *, uint64_t, uint64_t);
    EFI_STATUS (*close)(struct EfiInstallFile *);
    EFI_STATUS (*delete_file)(struct EfiInstallFile *);
    EFI_STATUS (*read)(struct EfiInstallFile *, size_t *, void *);
    EFI_STATUS (*write)(struct EfiInstallFile *, size_t *, const void *);
    void *get_position;
    EFI_STATUS (*set_position)(struct EfiInstallFile *, uint64_t);
    EFI_STATUS (*get_info)(struct EfiInstallFile *, const EFI_GUID *, size_t *, void *);
    EFI_STATUS (*set_info)(struct EfiInstallFile *, const EFI_GUID *, size_t, const void *);
    EFI_STATUS (*flush)(struct EfiInstallFile *);
} EfiInstallFile;

typedef struct EfiInstallFs {
    uint64_t revision;
    EFI_STATUS (*open_volume)(struct EfiInstallFs *, EfiInstallFile **);
} EfiInstallFs;

void update_screen(const char *title, const char *detail, unsigned percent);
void update_target(unsigned index, const EFI_DEVICE_PATH *partition, bool pending, bool restore);
unsigned update_select(unsigned count);
unsigned update_confirm(unsigned index, bool update, bool restore);
uint16_t install_key(EFI_SYSTEM_TABLE *system);

EFI_STATUS bare_upgrade(EFI_SYSTEM_TABLE *system, EfiInstallFile *source,
                        const EFI_DEVICE_PATH *source_path, const EFI_GUID *fs_guid, bool probe);
#endif
