/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Independent behavioral & negative tests for ACTIVE native/efi_final_map.c (IA-32 & x64). */
#include "efi_final_map_exit.h"
#include <stdint.h>
#include <stddef.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c;
    return dst;
}

static _Alignas(4096) uint8_t g_map_page[4096];
static BareBoot g_boot;
static unsigned g_exit_calls;
static unsigned g_fail_first_exits;
static bool g_inject_page_overflow;
static uint64_t g_loader_attr;

static EFI_STATUS mock_get_memory_map(size_t *size, EFI_MEMORY_DESCRIPTOR *map,
                                      size_t *key, size_t *desc_size, uint32_t *desc_ver)
{
    if (*size < 2 * sizeof(EFI_MEMORY_DESCRIPTOR)) {
        *size = 2 * sizeof(EFI_MEMORY_DESCRIPTOR);
        return EFI_BUFFER_TOO_SMALL;
    }
    memset(map, 0, 2 * sizeof(EFI_MEMORY_DESCRIPTOR));
    map[0].Type = EfiLoaderData;
    map[0].PhysicalStart = (uint64_t)(uintptr_t)g_map_page;
    map[0].NumberOfPages = g_inject_page_overflow ? (UINT64_MAX / 4096u) : 1;
    map[0].Attribute = g_loader_attr;

    map[1].Type = EfiConventionalMemory;
    map[1].PhysicalStart = 0x100000;
    map[1].NumberOfPages = 16;
    map[1].Attribute = 0;

    *size = 2 * sizeof(EFI_MEMORY_DESCRIPTOR);
    *key = 0x1234 + g_exit_calls;
    *desc_size = sizeof(EFI_MEMORY_DESCRIPTOR);
    *desc_ver = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS mock_exit_boot_services(EFI_HANDLE image, size_t key)
{
    (void)image; (void)key;
    ++g_exit_calls;
    if (g_exit_calls <= g_fail_first_exits)
        return EFI_INVALID_PARAMETER;
    return EFI_SUCCESS;
}

static void fail(unsigned code) { ExitProcess(code); }

static void init_boot(void)
{
    memset(&g_boot, 0, sizeof(g_boot));
    g_boot.magic = BARE_BOOT_MAGIC;
    g_boot.version = BARE_BOOT_VERSION;
    g_boot.size = sizeof(g_boot);
    g_boot.firmware = BARE_UEFI;
    g_boot.cpu_bits = sizeof(uintptr_t) * 8;
}

void start(void)
{
    EFI_BOOT_SERVICES bs;
    memset(&bs, 0, sizeof(bs));
    bs.GetMemoryMap = mock_get_memory_map;
    bs.ExitBootServices = mock_exit_boot_services;
    BareSpan res = {(uint64_t)(uintptr_t)g_map_page, sizeof(g_map_page)};
    bool attempted = false;
    BareEfiFinalMap view;

    /* 1. NULL guards */
    init_boot();
    if (bare_efi_exit_with_memory_map(NULL, NULL, &g_boot, g_map_page, sizeof(g_map_page), res, NULL, NULL, &attempted) != EFI_INVALID_PARAMETER) fail(10);
    if (bare_efi_exit_with_memory_map(&bs, NULL, NULL, g_map_page, sizeof(g_map_page), res, NULL, NULL, &attempted) != EFI_INVALID_PARAMETER) fail(11);
    if (bare_efi_exit_with_memory_map(&bs, NULL, &g_boot, NULL, sizeof(g_map_page), res, NULL, NULL, &attempted) != EFI_INVALID_PARAMETER) fail(12);
    if (bare_efi_exit_with_memory_map(&bs, NULL, &g_boot, g_map_page, sizeof(g_map_page), res, NULL, NULL, NULL) != EFI_INVALID_PARAMETER) fail(13);

    /* 2. UEFI 2.10 retry on first EFI_INVALID_PARAMETER -> second succeeds and publishes final map */
    g_exit_calls = 0;
    g_fail_first_exits = 1;
    g_inject_page_overflow = false;
    g_loader_attr = 0;
    if (bare_efi_exit_with_memory_map(&bs, NULL, &g_boot, g_map_page, sizeof(g_map_page), res, NULL, NULL, &attempted) != EFI_SUCCESS) fail(14);
    if (!attempted || g_exit_calls != 2) fail(15);
    if (!bare_efi_final_map(&g_boot, &view) || view.bytes != 2 * sizeof(EFI_MEMORY_DESCRIPTOR)) fail(16);

    /* 3. Post-exit corruption of descriptor memory must fail FNV-1a checksum verification! */
    g_map_page[0] ^= 0xFFu;
    if (bare_efi_final_map(&g_boot, &view)) fail(17);
    g_map_page[0] ^= 0xFFu;
    if (!bare_efi_final_map(&g_boot, &view)) fail(18);

    /* 4. Runtime attribute on EfiLoaderData reservation must NOT publish final map */
    g_exit_calls = 0;
    g_fail_first_exits = 0;
    g_loader_attr = UINT64_C(1) << 63; /* EFI_RUNTIME_ATTRIBUTE */
    if (bare_efi_exit_with_memory_map(&bs, NULL, &g_boot, g_map_page, sizeof(g_map_page), res, NULL, NULL, &attempted) != EFI_SUCCESS) fail(19);
    if (bare_efi_final_map(&g_boot, &view)) fail(20);

    /* 5. NumberOfPages overflow must return EFI_LOAD_ERROR before ExitBootServices */
    g_exit_calls = 0;
    g_loader_attr = 0;
    g_inject_page_overflow = true;
    if (bare_efi_exit_with_memory_map(&bs, NULL, &g_boot, g_map_page, sizeof(g_map_page), res, NULL, NULL, &attempted) != EFI_LOAD_ERROR) fail(21);
    if (attempted || g_exit_calls != 0) fail(22);

    ExitProcess(0);
}
