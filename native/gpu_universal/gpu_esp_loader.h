/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Freestanding Read-Only FAT16/FAT32 ESP GPUFW.PAK Loader for BIOS & Runtime.
 *
 * Allows legacy BIOS (after protected/long-mode handoff into high RAM) to load
 * large per-device GPU firmware bundles (>16 MiB, e.g. NVIDIA Turing 28.6 MiB
 * GPUFW/NV_TUR.PAK or NVIDIA Ampere/Ada/Blackwell 61.2 MiB GPUFW/NV_LIB3.PAK)
 * directly from the boot medium's FAT32 EFI System Partition (MBR type 0xEF)
 * within strict RAM ceilings, without violating the 16 MiB BIOS pre-boot limit. */
#ifndef FENIX86_GPU_ESP_LOADER_H
#define FENIX86_GPU_ESP_LOADER_H

#include "gpu_arch.h"
#include "gpu_fw_loader.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*BareEspReadSectorsFn)(void *ctx, uint32_t lba, unsigned sectors, uint8_t *buf);
typedef void *(*BareEspAllocFn)(size_t bytes);
typedef void (*BareEspFreeFn)(void *ptr);

typedef enum {
    BARE_ESP_FW_OK = 0,
    BARE_ESP_FW_NOT_FOUND,
    BARE_ESP_FW_BAD_FS,
    BARE_ESP_FW_BAD_HEADER,
    BARE_ESP_FW_OVER_RAM_LIMIT,
    BARE_ESP_FW_TRUNCATED,
    BARE_ESP_FW_IO_ERROR,
    BARE_ESP_FW_OOM,
} BareEspFwStatus;

/* Map a detected BareGpuArch (or full BareGpuProfile with fw_chip) to its exact 8.3 ESP path:
 *   - Turing & Ampere GA100 -> GPUFW/NV_TUR.PAK  (LibOS2)
 *   - Ampere GA102+/Ada/BW  -> GPUFW/NV_LIB3.PAK (LibOS3)
 *   - AMD RDNA 1 / RDNA 2   -> GPUFW/AMD_R12.PAK (<= 16 MiB)
 *   - AMD RDNA 3 / RDNA 4   -> GPUFW/AMD_R34.PAK (<= 16 MiB)
 *   - All other archs       -> GPUFW.PAK (root, <= 16 MiB) */
void bare_gpu_fw_esp_path_for_arch(BareGpuArch arch, bool *has_subdir,
                                   char subdir_83[11], char file_83[11]);
void bare_gpu_fw_esp_path_for_profile(const BareGpuProfile *prof, bool *has_subdir,
                                      char subdir_83[11], char file_83[11]);

/* Read and header-validate a single GPUFW .PAK file from a FAT16/FAT32 ESP partition
 * into caller-allocated memory, strictly enforcing max_ram_bytes <= BARE_GPU_FW_BUNDLE_MAX_BYTES.
 * Caller must still run bare_gpu_fw_load_bundle*() to verify every entry's SHA-256! */
BareEspFwStatus bare_gpu_esp_load_pak(BareEspReadSectorsFn read_fn, void *read_ctx,
                                      BareEspAllocFn alloc_fn, BareEspFreeFn free_fn,
                                      bool has_subdir, const char subdir_83[11], const char file_83[11],
                                      size_t max_ram_bytes,
                                      uint8_t **out_buf, size_t *out_bytes);

#endif
