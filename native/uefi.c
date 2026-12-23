/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "framebuffer.h"
#include "efi_final_map_exit.h"
#include "computer_info.h"
#include "payload.h"
#include "render_universal.h"
#include "gpu_universal/gpu_arch.h"
#include "gpu_universal/gpu_fw_loader.h"
#include "ethernet.h"
#include "hda.h"
#include "pci_host.h"
#include "emmc.h"
#include "storage_pci.h"
#include "render_virgl.h"
#include "x86.h"
#include "xhci.h"
#include "ehci.h"
#include "ohci.h"
#include <string.h>

#define PAGE_SIZE 4096u
#define LARGE_PAGE (2u * 1024u * 1024u)
#define TABLE_COUNT 64
#define TABLE_FLAGS 3u
#define LARGE_FLAGS 0x83u
#define CACHE_DISABLE 0x18u

static const EFI_GUID loaded_image_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static const EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
static const EFI_GUID pci_io_guid =
    {0x4cf5b200, 0x68b8, 0x4ca5, {0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a}};
static const EFI_GUID edid_active_guid =
    {0xbd8c1056, 0x9f36, 0x44ec, {0x92, 0xa8, 0xa6, 0x33, 0x7f, 0x81, 0x79, 0x86}};
static const EFI_GUID acpi_guid = ACPI_20_TABLE_GUID;
static const EFI_GUID acpi1_guid =
    {0xeb9d2d30, 0x2d88, 0x11d3, {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}};

static BareBoot boot;
#if UINTPTR_MAX > UINT32_MAX
static _Alignas(4096) uint64_t tables[TABLE_COUNT][512];
static size_t used_tables = 1;
#endif
static _Alignas(16) uint8_t stack[64 * 1024];

typedef struct EfiFile {
    uint64_t revision;
    EFI_STATUS (*open)(struct EfiFile *, struct EfiFile **, const CHAR16 *, uint64_t, uint64_t);
    EFI_STATUS (*close)(struct EfiFile *);
    void *delete_file;
    EFI_STATUS (*read)(struct EfiFile *, size_t *, void *);
} EfiFile;

typedef struct EfiFilesystem {
    uint64_t revision;
    EFI_STATUS (*open_volume)(struct EfiFilesystem *, EfiFile **);
} EfiFilesystem;

static EFI_STATUS reserve_pages(EFI_BOOT_SERVICES *services, size_t bytes, BareSpan *span)
{
    EFI_PHYSICAL_ADDRESS base = UINT32_MAX;
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    EFI_STATUS status = services->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, &base);
    if (!EFI_ERROR(status))
        *span = (BareSpan){base, pages * PAGE_SIZE};
    return status;
}

static void release_pages(EFI_BOOT_SERVICES *services, BareSpan span)
{
    if (span.size)
        services->FreePages(span.base, (size_t)(span.size / PAGE_SIZE));
}

static EFI_STATUS reserve_disk_overlay(EFI_BOOT_SERVICES *services, size_t bytes)
{
    const size_t mib = 1u << 20;
    for (unsigned i = 0; bytes && i < BARE_DISK_OVERLAY_SPANS; ++i) {
        size_t chunk = bytes < 8 * mib ? bytes : 8 * mib;
        for (;;) {
            EFI_STATUS status = reserve_pages(services, chunk, &boot.disk_overlay[i]);
            if (!EFI_ERROR(status))
                break;
            if (status != EFI_OUT_OF_RESOURCES || chunk <= mib)
                return status;
            chunk /= 2;
        }
        bytes -= boot.disk_overlay[i].size;
    }
    return bytes ? EFI_OUT_OF_RESOURCES : EFI_SUCCESS;
}

static BareSpan reserve_low_pages(EFI_BOOT_SERVICES *services, size_t pages)
{
    EFI_PHYSICAL_ADDRESS base = 0x9ffff;
    EFI_STATUS status = services->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, &base);
    if (EFI_ERROR(status))
        return (BareSpan){0};
    if (base < 0x10000) {
        services->FreePages(base, pages);
        return (BareSpan){0};
    }
    return (BareSpan){base, pages * PAGE_SIZE};
}

static void reserve_ap_pages(EFI_BOOT_SERVICES *services)
{
    for (size_t pages = BARE_AP_PAGES; pages != 0; pages /= 2) {
        boot.ap_pages = reserve_low_pages(services, pages);
        if (boot.ap_pages.size)
            break;
    }
}

static EFI_STATUS load_payload(EFI_BOOT_SERVICES *services, EFI_HANDLE device, BareSpan *span)
{
    static const EFI_GUID filesystem_guid =
        {0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
#ifdef FENIX86_DIAGNOSTICS
    static const CHAR16 filename[] = L"\\DIAG.PAK";
#else
    static const CHAR16 filename[] = L"\\FENIX86.PAK";
#endif
    EfiFilesystem *fs;
    if (!device || EFI_ERROR(services->HandleProtocol(device, &filesystem_guid, (void **)&fs)))
        return EFI_SUCCESS;
    EfiFile *root, *file;
    EFI_STATUS status = fs->open_volume(fs, &root);
    if (EFI_ERROR(status))
        return status;
    status = root->open(root, &file, filename, 1, 0);
#ifndef FENIX86_DIAGNOSTICS
    if (status == EFI_NOT_FOUND)
        status = root->open(root, &file, L"\\BARE86.PAK", 1, 0);
#endif
    root->close(root);
    if (status == EFI_NOT_FOUND)
        return EFI_SUCCESS;
    if (EFI_ERROR(status))
        return status;

    BarePayload header;
    size_t read = sizeof(header);
    status = file->read(file, &read, &header);
    size_t bytes = !EFI_ERROR(status) && read == sizeof(header) ? bare_payload_bytes(&header) : 0;
    if (!bytes) {
        status = EFI_LOAD_ERROR;
    } else {
        status = reserve_pages(services, bytes, span);
        if (!EFI_ERROR(status)) {
            BarePayload *destination = (void *)(uintptr_t)span->base;
            *destination = header;
            read = bytes - sizeof(header);
            status = file->read(file, &read, destination + 1);
            if (!EFI_ERROR(status) && (read != bytes - sizeof(header) ||
                                       !bare_payload_bind(&boot, *span)))
                status = EFI_LOAD_ERROR;
        }
    }
    file->close(file);
    return status;
}

static bool uefi_detect_pci_gpu_profile(BareGpuProfile *out)
{
    static const uint16_t classes[3] = {0x0380u, 0x0300u, 0x0302u};
    for (unsigned c = 0u; c < 3u; ++c) {
        BarePci dev;
        unsigned cursor = 0u;
        while (bare_pci_next(classes[c], &cursor, &dev)) {
            const uint32_t id = bare_pci_read(dev, 0u);
            const uint16_t vid = (uint16_t)(id & 0xFFFFu);
            const uint16_t did = (uint16_t)((id >> 16) & 0xFFFFu);
            if (vid != 0u && vid != 0xFFFFu && bare_gpu_classify(vid, did, out))
                return true;
        }
    }
    return false;
}

static EFI_STATUS load_gpu_firmware(EFI_BOOT_SERVICES *services, EFI_HANDLE device,
                                    BareSpan *span, size_t *out_bytes)
{
    *out_bytes = 0;
    static const EFI_GUID filesystem_guid =
        {0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
    static const CHAR16 fn_default[] = L"\\GPUFW.PAK";
    static const CHAR16 fn_nv_tur[]  = L"\\GPUFW\\NV_TUR.PAK";
    static const CHAR16 fn_nv_lib3[] = L"\\GPUFW\\NV_LIB3.PAK";
    static const CHAR16 fn_amd_r12[] = L"\\GPUFW\\AMD_R12.PAK";
    static const CHAR16 fn_amd_r34[] = L"\\GPUFW\\AMD_R34.PAK";
    EfiFilesystem *fs;
    if (!device || EFI_ERROR(services->HandleProtocol(device, &filesystem_guid, (void **)&fs)))
        return EFI_SUCCESS;
    EfiFile *root, *file = NULL;
    EFI_STATUS status = fs->open_volume(fs, &root);
    if (EFI_ERROR(status))
        return EFI_SUCCESS;
    BareGpuProfile prof;
    const bool have_prof = uefi_detect_pci_gpu_profile(&prof);
    const CHAR16 *preferred = fn_default;
    if (have_prof && (prof.arch == BARE_GPU_NV_TURING || prof.fw_chip == BARE_GPU_FW_CHIP_NV_GA100))
        preferred = fn_nv_tur;
    else if (have_prof && (prof.arch == BARE_GPU_NV_AMPERE || prof.arch == BARE_GPU_NV_ADA || prof.arch == BARE_GPU_NV_BLACKWELL))
        preferred = fn_nv_lib3;
    else if (have_prof && (prof.arch == BARE_GPU_AMD_RDNA1 || prof.arch == BARE_GPU_AMD_RDNA2))
        preferred = fn_amd_r12;
    else if (have_prof && (prof.arch == BARE_GPU_AMD_RDNA3 || prof.arch == BARE_GPU_AMD_RDNA4))
        preferred = fn_amd_r34;
    status = root->open(root, &file, preferred, 1, 0);
    if ((status == EFI_NOT_FOUND || EFI_ERROR(status)) && preferred != fn_default)
        status = root->open(root, &file, fn_default, 1, 0);
    root->close(root);
    if (status == EFI_NOT_FOUND || EFI_ERROR(status) || !file)
        return EFI_SUCCESS; /* Optional boot-media GPUFW.PAK: absence is not a boot error */

    BareGpuFwBundleHeader header;
    size_t read = sizeof(header);
    status = file->read(file, &read, &header);
    const size_t bytes = !EFI_ERROR(status) && read == sizeof(header) ? bare_gpu_fw_bundle_bytes(&header) : 0;
    if (!bytes) {
        bare_serial("Fenix86: UEFI rejected invalid/oversized GPUFW.PAK (CPU fallback)\n");
    } else {
        status = reserve_pages(services, bytes, span);
        if (!EFI_ERROR(status)) {
            BareGpuFwBundleHeader *dst = (void *)(uintptr_t)span->base;
            *dst = header;
            read = bytes - sizeof(header);
            status = file->read(file, &read, dst + 1);
            if (EFI_ERROR(status) || read != bytes - sizeof(header)) {
                bare_serial("Fenix86: UEFI rejected truncated GPUFW.PAK (CPU fallback)\n");
                services->FreePages(span->base, (bytes + 4095) / 4096);
                *span = (BareSpan){0};
            } else {
                *out_bytes = bytes;
            }
        }
    }
    file->close(file);
    return EFI_SUCCESS;
}

static bool guid_equal(const EFI_GUID *a, const EFI_GUID *b)
{
    const unsigned char *bytes_a = (const void *)a;
    const unsigned char *bytes_b = (const void *)b;
    for (size_t i = 0; i < sizeof(*a); ++i) {
        if (bytes_a[i] != bytes_b[i])
            return false;
    }
    return true;
}

typedef struct EfiPciIo {
    uintptr_t before_location[14];
    EFI_STATUS (*location)(struct EfiPciIo *, size_t *, size_t *, size_t *, size_t *);
    uintptr_t attributes;
    EFI_STATUS (*get_bar)(struct EfiPciIo *, uint8_t, uint64_t *, void **);
    uintptr_t set_bar;
    uint64_t rom_size;
    const void *rom_image;
} EfiPciIo;

_Static_assert(offsetof(EfiPciIo, rom_size) == sizeof(uintptr_t) * 18, "EFI PCI I/O layout");

/* Match the complete GOP scanout to a single display function. The UEFI
 * PCI I/O protocol reports host ranges without probing BAR sizes by writing
 * to live hardware. An unknown owner retains the normal discovery order. */
static uint32_t gop_owner(EFI_BOOT_SERVICES *services)
{
    size_t count = 0;
    EFI_HANDLE *handles = NULL;
    const BareSpan fb = boot.framebuffer.span;
    if (!fb.size || !fb.base || fb.size - 1 > UINT64_MAX - fb.base ||
        EFI_ERROR(services->LocateHandleBuffer(ByProtocol, &pci_io_guid, NULL, &count, &handles)))
        return 0;

    uint32_t owner = 0;
    bool ambiguous = false;
    for (size_t i = 0; i < count; ++i) {
        EfiPciIo *io = NULL;
        size_t segment, bus, slot, function;
        if (EFI_ERROR(services->HandleProtocol(handles[i], &pci_io_guid, (void **)&io)) || !io ||
            !io->location || !io->get_bar || EFI_ERROR(io->location(io, &segment, &bus, &slot, &function)) ||
            segment || bus > 255 || slot > 31 || function > 7)
            continue;
        BarePci dev = {0x80000000u | (uint32_t)(bus << 16 | slot << 11 | function << 8)};
        if ((bare_pci_read(dev, 8) >> 24) != 3 || !(bare_pci_read(dev, 4) & 2))
            continue;
        for (unsigned j = 0; j < 6; ++j) {
            void *resource = NULL;
            if (EFI_ERROR(io->get_bar(io, (uint8_t)j, NULL, &resource)) || !resource)
                continue;
            const uint8_t *r = resource;
            /* ACPI QWord Address Space descriptor, memory, identity mapped. */
            if (r[0] == 0x8a && r[1] == 43 && !r[2] && !r[3]) {
                uint64_t base, size, offset;
                memcpy(&base, r + 14, 8);
                memcpy(&offset, r + 30, 8);
                memcpy(&size, r + 38, 8);
                if (base && !offset && fb.base >= base && size >= fb.size &&
                    size - 1 <= UINT64_MAX - base && fb.base - base <= size - fb.size) {
                    if (owner && owner != dev.address)
                        ambiguous = true;
                    owner = dev.address;
                }
            }
            services->FreePool(resource);
        }
    }
    services->FreePool(handles);
    return ambiguous ? 0 : owner;
}

static void capture_atom_rom(EFI_BOOT_SERVICES *services, const BareDisplayAdapter *adapter)
{
    size_t count = 0;
    EFI_HANDLE *handles = NULL;
    if (EFI_ERROR(services->LocateHandleBuffer(ByProtocol, &pci_io_guid, NULL, &count, &handles)))
        return;
    const EfiPciIo *selected = NULL;
    const uint32_t pci = adapter->pci_address;
    for (size_t i = 0; i < count; ++i) {
        EfiPciIo *io = NULL;
        size_t segment, bus, slot, function;
        if (EFI_ERROR(services->HandleProtocol(handles[i], &pci_io_guid, (void **)&io)) || !io ||
            !io->location || !io->rom_image || !io->rom_size || io->rom_size > 4 * 1024 * 1024 ||
            EFI_ERROR(io->location(io, &segment, &bus, &slot, &function)) ||
            segment || bus != ((pci >> 16) & 255) || slot != ((pci >> 11) & 31) || function != ((pci >> 8) & 7))
            continue;
        if (selected && (selected->rom_image != io->rom_image || selected->rom_size != io->rom_size)) {
            selected = NULL;
            break;
        }
        selected = io;
    }
    if (selected)
        bare_display_atom_rom(&boot, selected->rom_image, (size_t)selected->rom_size, adapter->pci_id, 0);
    services->FreePool(handles);
}

static uint64_t find_rsdp(const EFI_SYSTEM_TABLE *system)
{
    uintptr_t acpi1 = 0;
    for (size_t i = 0; i < system->NumberOfTableEntries; ++i) {
        const EFI_CONFIGURATION_TABLE *entry = &system->ConfigurationTable[i];
        if (guid_equal(&entry->VendorGuid, &acpi_guid))
            return (uintptr_t)entry->VendorTable;
        if (guid_equal(&entry->VendorGuid, &acpi1_guid))
            acpi1 = (uintptr_t)entry->VendorTable;
    }
    return acpi1;
}

typedef struct {
    uint32_t size;
    const uint8_t *bytes;
} EdidProtocol;

static void capture_gop_edid(EFI_BOOT_SERVICES *services, const EFI_GRAPHICS_OUTPUT_PROTOCOL *selected)
{
    size_t count;
    EFI_HANDLE *handles;
    if (EFI_ERROR(services->LocateHandleBuffer(ByProtocol, &edid_active_guid, NULL, &count, &handles)))
        return;
    for (size_t i = 0; i < count; ++i) {
        EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
        EdidProtocol *edid;
        if (EFI_ERROR(services->HandleProtocol(handles[i], &gop_guid, (void **)&gop)) ||
            !gop->Mode || gop->Mode->FrameBufferBase != selected->Mode->FrameBufferBase ||
            EFI_ERROR(services->HandleProtocol(handles[i], &edid_active_guid, (void **)&edid)) ||
            !edid->bytes || edid->size < 128)
            continue;
        /* A base block and the first extension are all the guest ROM exposes. */
        boot.edid_bytes = edid->size >= 256 ? 256 : 128;
        memcpy(boot.edid, edid->bytes, boot.edid_bytes);
        break;
    }
    services->FreePool(handles);
}

static uint32_t gop_format(const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info)
{
    if (info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor)
        return BARE_PIXELS_RGBX;
    if (info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor)
        return BARE_PIXELS_BGRX;
    if (info->PixelFormat != PixelBitMask)
        return BARE_PIXELS_NONE;

    const uint32_t *mask = info->PixelInformation;
    if (!mask[3] && mask[1] == 0x07e0) {
        if (mask[0] == 0xf800 && mask[2] == 0x001f)
            return BARE_PIXELS_RGB565;
        if (mask[0] == 0x001f && mask[2] == 0xf800)
            return BARE_PIXELS_BGR565;
    }
    if (mask[3] == 0xff000000 && mask[1] == 0x0000ff00) {
        if (mask[0] == 0x00ff0000 && mask[2] == 0x000000ff)
            return BARE_PIXELS_BGRX;
        if (mask[0] == 0x000000ff && mask[2] == 0x00ff0000)
            return BARE_PIXELS_RGBX;
    }
    return BARE_PIXELS_NONE;
}

static void capture_gop(EFI_BOOT_SERVICES *services)
{
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
    if (EFI_ERROR(services->LocateProtocol(&gop_guid, NULL, (void **)&gop)) ||
        !gop->Mode || !gop->Mode->Info)
        return;

    const EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *mode = gop->Mode;
    const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = mode->Info;
    const uint32_t format = gop_format(info);
    const unsigned bytes = bare_pixel_bytes(format);
    if (!bytes || info->PixelsPerScanLine > UINT32_MAX / bytes)
        return;
    BareFramebuffer fb = {
        .span = {mode->FrameBufferBase, mode->FrameBufferSize},
        .width = info->HorizontalResolution,
        .height = info->VerticalResolution,
        .stride_bytes = info->PixelsPerScanLine * bytes,
        .format = format,
    };
    if (bare_framebuffer_valid(&fb)) {
        boot.framebuffer = fb;
        capture_gop_edid(services, gop);
    }
}

#if UINTPTR_MAX > UINT32_MAX
static uint64_t *child_table(uint64_t *parent, size_t index)
{
    if (parent[index] == 0) {
        if (used_tables == TABLE_COUNT)
            return NULL;
        parent[index] = (uintptr_t)tables[used_tables++] | TABLE_FLAGS;
    }
    return (void *)(uintptr_t)(parent[index] & ~(uint64_t)(PAGE_SIZE - 1));
}

/* The loader owns these page tables. Split only existing uncached leaves
 * for the visible part of a validated graphics aperture. PAT index 4 is
 * otherwise unused here. Keep adjacent pages and a partial last page UC. */
static void prepare_scanout_cache(uint32_t owner)
{
    const BareFramebuffer *fb = &boot.framebuffer;
    /* GP107 BAR1 is a prefetchable VRAM window. Only allow the GOP
     * owner and the complete visible pages inside its first 128 MiB. */
    const BarePci output = {owner};
    const bool gp107 = owner && bare_pci_read(output, 0) == 0x1c8210deu &&
        (bare_pci_read(output, 8) >> 16) == 0x0300u &&
        (bare_pci_read(output, 0x10) & 7) == 0 &&
        (bare_pci_read(output, 0x14) & 15) == 12;
    const unsigned bar = gp107 ? 0x14 : 0x18;
    const BarePci gpu = {gp107 ? owner : 0x80001000u};
    const uint32_t id = bare_pci_read(gpu, 0);
    const bool cherryview = (id & 0xfffcffffu) == 0x22b08086u;
    /* Use the existing DDI device list. Restrict newer parts to the low
     * 128 MiB of the prefetchable graphics BAR, never the register BAR. */
    const unsigned limit = cherryview ? 256u << 20 : 128u << 20;
    if (!bare_framebuffer_valid(fb) || (fb->span.base & (PAGE_SIZE - 1)) ||
        (!gp107 && !cherryview && !bare_display_ddi_id(id)) ||
        !(bare_pci_read(gpu, 4) & 2) || !(bare_pci_read(gpu, bar) & 8))
        return;
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    if (!(cpu[3] & (1u << 16))) return;
    const uintptr_t aperture = bare_pci_mmio32(gpu, bar, limit);
    const uint64_t start = fb->span.base;
    const uint64_t bytes = (uint64_t)fb->stride_bytes * fb->height;
    if (!aperture || start < aperture || start >= (uint64_t)aperture + limit ||
        bytes > fb->span.size || bytes > (uint64_t)aperture + limit - start) return;
    const uint64_t end = (start + bytes) & ~(uint64_t)(PAGE_SIZE - 1);
    const uint64_t first = start & ~(uint64_t)(LARGE_PAGE - 1);
    if (end <= start || (end - first + LARGE_PAGE - 1) / LARGE_PAGE > TABLE_COUNT - used_tables)
        return;

    /* Validate the whole range before changing any entry. */
    for (uint64_t a = first; a < end; a += LARGE_PAGE) {
        uint64_t *pdpt = child_table(tables[0], (a >> 39) & 511);
        uint64_t *pd = pdpt ? child_table(pdpt, (a >> 30) & 511) : NULL;
        if (!pd || pd[(a >> 21) & 511] != (a | LARGE_FLAGS | CACHE_DISABLE)) return;
    }
    for (uint64_t a = first; a < end; a += LARGE_PAGE) {
        uint64_t *pdpt = child_table(tables[0], (a >> 39) & 511);
        uint64_t *pd = child_table(pdpt, (a >> 30) & 511);
        uint64_t *pt = tables[used_tables++];
        for (unsigned j = 0; j < 512; ++j) {
            uint64_t addr = a + j * PAGE_SIZE;
            pt[j] = addr | TABLE_FLAGS | ((addr >= start && addr < end) ? 0x80u : CACHE_DISABLE);
        }
        pd[(a >> 21) & 511] = (uintptr_t)pt | TABLE_FLAGS;
    }
    bare_scanout_root = (uintptr_t)tables[0];
}

/* Copy only after the final map and scanout changes, before any AP runs. */
static uintptr_t finalize_page_root(uint64_t *low)
{
    if (!low)
        return (uintptr_t)tables[0];
    for (unsigned i = 0; i < 512; ++i)
        low[i] = tables[0][i];
    if (bare_scanout_root == (uintptr_t)tables[0])
        bare_scanout_root = (uintptr_t)low;
    return (uintptr_t)low;
}

static bool map_span(BareSpan span, uint64_t flags)
{
    const uint64_t low_canonical_end = (uint64_t)1 << 47;
    if (!span.size)
        return true;
    if (span.base >= low_canonical_end || span.size > low_canonical_end - span.base)
        return false;
    for (uint64_t address = span.base & ~(uint64_t)(LARGE_PAGE - 1);
         address < span.base + span.size; address += LARGE_PAGE) {
        uint64_t *directory_pointer = child_table(tables[0], (address >> 39) & 511);
        uint64_t *directory = directory_pointer ?
                              child_table(directory_pointer, (address >> 30) & 511) : NULL;
        if (!directory)
            return false;
        directory[(address >> 21) & 511] = address | LARGE_FLAGS | flags;
    }
    return true;
}
#else
static bool map_span(BareSpan span, uint64_t flags)
{
    (void)flags;
    return span.base <= UINTPTR_MAX && span.size <= UINTPTR_MAX - span.base;
}
#endif

#include "uefi_mirror.h"

/* Some firmware boots at 800x600 even with a native 1080p
 * monitor. Ask GOP for the known mode before mapping the framebuffer.
 * Never invent timings or change an already usable high-resolution mode. */
static bool prepare_dock_mode(EFI_BOOT_SERVICES *bs)
{
    const BarePci gpu = {0x80001000u};
    EdidProtocol sink = {.bytes = boot.edid, .size = boot.edid_bytes};
    EFI_GRAPHICS_OUTPUT_PROTOCOL *g = NULL;
    if (boot.setup_test || boot.setup_ftp || !(boot.flags & (BARE_NATIVE_DISPLAY | BARE_DISPLAY_AUDIO)) ||
        boot.framebuffer.width != 800 || boot.framebuffer.height != 600 ||
        !valid_sink(&sink) ||
        bare_pci_read(gpu, 0) != 0x19168086u || !(bare_pci_read(gpu, 4) & 2) ||
        EFI_ERROR(bs->LocateProtocol(&gop_guid, NULL, (void **)&g)) || !g || !g->Mode ||
        g->Mode->FrameBufferBase != boot.framebuffer.span.base || g->Mode->Mode != 2 ||
        !g->QueryMode || !g->SetMode)
        return true;
    const uintptr_t base = bare_pci_mmio32(gpu, 0x10, 4u << 20);
    if (!base) return true;
    const uint32_t external = *(volatile uint32_t *)(base + 0x60400);
    const uint32_t panel = *(volatile uint32_t *)(base + 0x6f400);
    if (panel == 0x82210002 && !(external & 0x80000000u)) {
        if (!panel_prefers_1080(&sink)) return true;
    } else if (external != 0xa2030006 || (panel & 0x80000000u) || !edid_has_1080p60(&sink)) {
        return true;
    }
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *m = NULL;
    size_t bytes = 0;
    if (EFI_ERROR(g->QueryMode(g, 0, &bytes, &m)) || !m) return true;
    const bool match = bytes >= sizeof(*m) && m->HorizontalResolution == 1920 &&
        m->VerticalResolution == 1080 && m->PixelsPerScanLine == 1920 &&
        gop_format(m) == BARE_PIXELS_BGRX;
    bs->FreePool(m);
    if (!match || EFI_ERROR(g->SetMode(g, 0))) return true;
    boot.framebuffer = (BareFramebuffer){0};
    capture_gop(bs);
    if (bare_framebuffer_valid(&boot.framebuffer) && boot.framebuffer.width == 1920 &&
        boot.framebuffer.height == 1080 && boot.framebuffer.stride_bytes == 7680 &&
        boot.framebuffer.format == BARE_PIXELS_BGRX)
        return true;
    if (EFI_ERROR(g->SetMode(g, 2))) return false;
    boot.framebuffer = (BareFramebuffer){0};
    capture_gop(bs);
    return bare_framebuffer_valid(&boot.framebuffer);
}

static bool map_virgl_mmio(BareSpan span)
{
    return map_span(span, CACHE_DISABLE);
}

static void finish_display(void *context)
{
    if (boot.display_kind == BARE_DISPLAY_I945 || bare_display_routes_audio(boot.display_kind))
        bare_display_firmware_tables(&boot, context);
}

/* The firmware identifies the ESP's parent by the MBR disk signature. */
static uint32_t boot_signature(EFI_BOOT_SERVICES *bs, EFI_HANDLE device)
{
    static const EFI_GUID path_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_DEVICE_PATH *node = NULL;
    if (EFI_ERROR(bs->HandleProtocol(device, &path_guid, (void **)&node)) || !node)
        return 0;
    for (unsigned left = 4096; left >= sizeof(*node) && !dp_end(node);) {
        const uint8_t *p = (const void *)node;
        if (node->Length < sizeof(*node) || node->Length > left)
            return 0;
        if (node->Type == 4 && node->SubType == 1 && node->Length == 42 &&
            p[40] == 1 && p[41] == 1) {
            uint32_t id;
            memcpy(&id, p + 24, sizeof(id));
            return id;
        }
        left -= node->Length;
        node = (void *)(p + node->Length);
    }
    return 0;
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system)
{
    EFI_BOOT_SERVICES *services = system->BootServices;
    bare_serial_init();
    bare_serial("Fenix86: native UEFI loader\n");

    uintptr_t page_root = 0;
    BareSpan low_root = {0};
#if UINTPTR_MAX > UINT32_MAX
    /* Replacing a five-level firmware map needs a standalone paging transition. */
    if (read_cr4() & (1u << 12))
        return EFI_UNSUPPORTED;
    page_root = (uintptr_t)tables[0];
#endif

    EFI_LOADED_IMAGE_PROTOCOL *loaded;
    EFI_STATUS status = services->HandleProtocol(image, &loaded_image_guid, (void **)&loaded);
    if (EFI_ERROR(status))
        return status;
    boot.magic = BARE_BOOT_MAGIC;
    boot.version = BARE_BOOT_VERSION;
    boot.size = sizeof(boot);
    boot.firmware = BARE_UEFI;
    boot.cpu_bits = sizeof(uintptr_t) * 8;
    boot.rsdp = find_rsdp(system);
    const EFI_GUID sm3 = SMBIOS3_TABLE_GUID, sm2 = SMBIOS_TABLE_GUID;
    uintptr_t ep3 = 0, ep2 = 0;
    const unsigned revision = system->Hdr.Revision;
    for (size_t i = 0; i < system->NumberOfTableEntries; ++i) {
        const EFI_CONFIGURATION_TABLE *entry = &system->ConfigurationTable[i];
        if (guid_equal(&entry->VendorGuid, &sm3)) ep3 = (uintptr_t)entry->VendorTable;
        if (guid_equal(&entry->VendorGuid, &sm2)) ep2 = (uintptr_t)entry->VendorTable;
    }
    boot.image = (BareSpan){(uintptr_t)loaded->ImageBase, loaded->ImageSize};
    capture_gop(services);

    BareSpan payload = {0}, gpu_fw = {0};
    size_t gpu_fw_bytes = 0;
    status = load_payload(services, loaded->DeviceHandle, &payload);
#ifdef FENIX86_DIAGNOSTICS
    extern bool bare_setup_ftp, bare_setup_debug;
    boot.setup_debug = bare_setup_debug;
    boot.setup_ftp = bare_setup_ftp;
    if (!payload.size || !boot.setup_test || (boot.flags & ~BARE_RENDER_RECTANGLES) != (BARE_INLINE_FDD | BARE_ETHERNET | BARE_HDA_AUDIO | BARE_USB_AUDIO |
                                       BARE_USB_KEYBOARD | BARE_USB_MOUSE | BARE_VOODOO2))
        status = EFI_LOAD_ERROR;
#endif
    if (EFI_ERROR(status))
        goto release;
    if (!prepare_dock_mode(services)) {
        status = EFI_UNSUPPORTED;
        goto release;
    }
    if (boot.local_disk)
        boot.volume_id = boot_signature(services, loaded->DeviceHandle);
    (void)load_gpu_firmware(services, loaded->DeviceHandle, &gpu_fw, &gpu_fw_bytes);
    if (gpu_fw.base && gpu_fw_bytes)
        bare_gpu_driver_set_fw_bundle((BareSpan){gpu_fw.base, gpu_fw_bytes});
    if (payload.size) {
        size_t heap_bytes = bare_payload_heap_bytes(&boot);
        status = reserve_pages(services, heap_bytes, &boot.memory);
        if (status == EFI_OUT_OF_RESOURCES && boot.disk_overlay_mib) {
            const size_t overlay_bytes = (size_t)bare_overlay_heap_mib(boot.disk_overlay_mib) << 20;
            status = reserve_pages(services, heap_bytes - overlay_bytes, &boot.memory);
            if (!EFI_ERROR(status))
                status = reserve_disk_overlay(services, overlay_bytes);
            if (!EFI_ERROR(status))
                bare_serial("Fenix86: reserved separate UEFI disk overlay arena\n");
        }
        if (EFI_ERROR(status))
            goto release;
        reserve_ap_pages(services);
        boot.wake_page = reserve_low_pages(services, 1);
    }

#if UINTPTR_MAX > UINT32_MAX
    /* The AP trampoline loads CR3 while still in 32-bit protected mode.
     * Firmware may have placed the x64 loader above 4 GiB. Only the top
     * level must be addressable by a 32-bit CR3 load. The lower levels
     * retain their full physical addresses and original permissions. */
    if (page_root > UINT32_MAX && (boot.ap_pages.size || boot.wake_page.size)) {
        if (EFI_ERROR(reserve_pages(services, PAGE_SIZE, &low_root)))
            bare_serial("Fenix86: no low page for secondary CPU startup\n");
    }
    /* The ACPI tables and xAPIC MMIO are physical addresses after handoff. */
    if (!map_span((BareSpan){0, UINT64_C(0xc0000000)}, 0) ||
        !map_span((BareSpan){UINT64_C(0xc0000000), UINT64_C(0x40000000)}, CACHE_DISABLE)) {
        status = EFI_UNSUPPORTED;
        goto release;
    }
#endif
    if (!map_span(boot.image, 0) || !map_span(boot.memory, 0) || !map_span(payload, 0) ||
        !map_span(gpu_fw, 0) || !map_span(boot.framebuffer.span, CACHE_DISABLE)) {
        status = EFI_UNSUPPORTED;
        goto release;
    }
    /* Cherryview exposes the SST aperture through ACPI after handoff.
     * Reserve uncached mappings only for the matching BAR layout. */
    const BarePci sst = {0x8000a800u}, lpc = {0x8000f800u};
    /* The same uncached LPSS window is used by ACPI during table load,
     * even if the guest has no audio device. */
    bool ssp_candidate =
        bare_pci_read(sst, 0) == 0x22a88086u &&
        bare_pci_mmio32(sst, 0x10, 2u << 20) == 0x91000000u &&
        bare_pci_mmio32(sst, 0x18, 4096) == 0x91528000u &&
        bare_pci_read(lpc, 0) == 0x229c8086u &&
        (bare_pci_read(lpc, 0x44) & 0xfffffe00u) == 0xfed03000u &&
        map_span((BareSpan){0x91000000u, 2u << 20}, CACHE_DISABLE) &&
        map_span((BareSpan){0x91524000u, 0x5000}, CACHE_DISABLE);
    if (boot.flags & BARE_DISPLAY_AUDIO) {
        const BarePci gpu = {0x80001000u};
        if ((bare_pci_read(gpu, 0) & 0xfffcffffu) == 0x22b08086u) {
            extern uintptr_t bare_lpe_mmio;
            uintptr_t mmio = bare_pci_mmio32(gpu, 0x10, 4u << 20);
            if (mmio && map_span((BareSpan){mmio, 4u << 20}, CACHE_DISABLE))
                bare_lpe_mmio = mmio;
        }
    }
    if (!prepare_mirror(services)) {
        status = EFI_UNSUPPORTED;
        goto release;
    }
    for (unsigned i = 0; i < BARE_DISK_OVERLAY_SPANS; ++i) {
        if (!map_span(boot.disk_overlay[i], 0)) {
            status = EFI_UNSUPPORTED;
            goto release;
        }
    }
    if (boot.flags & BARE_AUDIO_FLAGS) {
        BarePci device;
        unsigned cursor = 0;
        while (bare_pci_next(0x0403, &cursor, &device)) {
            uintptr_t base = bare_hda_base(device, true);
            if (base && !map_span((BareSpan){base, BARE_HDA_MMIO_BYTES}, CACHE_DISABLE)) {
                status = EFI_UNSUPPORTED;
                goto release;
            }
        }
    }
    if (boot.flags & BARE_ETHERNET) {
        BarePci device;
        unsigned cursor = 0;
        while (bare_pci_next(0x0200, &cursor, &device)) {
            uintptr_t base = bare_e1000_base(device, true);
            unsigned bytes = BARE_E1000_MMIO_BYTES;
            if (!base) {
                base = bare_atl1c_base(device, true);
                bytes = BARE_ATL1C_MMIO_BYTES;
            }
            if (!base) {
                base = bare_atl1e_base(device);
                bytes = BARE_ATL1E_MMIO_BYTES;
            }
            if (!base) {
                base = bare_rtl8168_base(device, true);
                bytes = BARE_RTL8168_MMIO_BYTES;
            }
            if (!base) {
                base = bare_igc_base(device, true);
                bytes = BARE_IGC_MMIO_BYTES;
            }
            if (!base) {
                base = bare_rtl8125_base(device, true);
                bytes = BARE_RTL8125_MMIO_BYTES;
            }
            if (!base) {
                base = bare_tg3_base(device, true);
                bytes = BARE_TG3_MMIO_BYTES;
            }
            if (base && !map_span((BareSpan){base, bytes}, CACHE_DISABLE)) {
                status = EFI_UNSUPPORTED;
                goto release;
            }
        }
    }

    if (boot.emmc_guest) {
        boot.emmc_base = (uint32_t)bare_emmc_controller();
        if (!boot.emmc_base || !map_span((BareSpan){boot.emmc_base, 4096}, CACHE_DISABLE)) {
            status = EFI_UNSUPPORTED;
            goto release;
        }
    }

    for (unsigned transport = 0; transport < 2; ++transport) {
        bool ahci = transport == 0;
        if (!boot.local_disk && !boot.setup_ftp && !boot.setup_test && !(boot.flags & ((ahci ? BARE_EXTERNAL_AHCI : BARE_EXTERNAL_NVME) | BARE_SETTINGS_DISK)))
            continue;
        BarePci device;
        unsigned cursor = 0;
        while (bare_pci_next(ahci ? 0x0106 : 0x0108, &cursor, &device)) {
            uintptr_t base = ahci ? bare_ahci_base(device) : bare_nvme_base(device, true);
            if (base && !map_span((BareSpan){base, ahci ? bare_ahci_window(device, base) : BARE_NVME_BYTES},
                                  CACHE_DISABLE)) {
                status = EFI_UNSUPPORTED;
                goto release;
            }
        }
    }

    /* The installed OSD can open USB media after ExitBootServices even
     * when no removable drive was configured at boot. */
    const bool usb_removable = boot.local_disk || boot.setup_test || boot.usb_optical || boot.usb_floppy;
    BarePci first_xhci = {0};
    uintptr_t xhci_base = 0;
    if ((boot.flags & (BARE_USE_XHCI | BARE_ETHERNET)) || usb_removable) {
        BarePci device;
        unsigned cursor = 0;
        while (bare_pci_next(0x0c03, &cursor, &device)) {
            uintptr_t base = bare_xhci_base(device, true);
            if (base && !xhci_base) {
                first_xhci = device;
                xhci_base = base;
            }
            unsigned bytes = BARE_XHCI_MMIO_BYTES;
            if (!base && ((boot.flags & BARE_EXTERNAL_USB) || usb_removable)) {
                base = bare_ehci_base(device, true);
                bytes = bare_ehci_window(base);
            }
            if (!base && ((boot.flags & (BARE_USB_KEYBOARD | BARE_USB_MOUSE)) || usb_removable)) {
                base = bare_ohci_base(device, true);
                bytes = BARE_OHCI_BYTES;
            }
            if (base && !map_span((BareSpan){base, bytes}, CACHE_DISABLE)) {
                status = EFI_UNSUPPORTED;
                goto release;
            }
        }
    }

    uint32_t scanout_owner = 0;
    if (boot.flags & (BARE_RENDER_RECTANGLES | BARE_VOODOO2)) {
        bare_virgl_prepare_uefi(map_virgl_mmio);
        scanout_owner = gop_owner(services);
        bare_gpu_driver_prepare_uefi_for(map_virgl_mmio, scanout_owner);
    }

    BareDisplayAdapter adapter = {0};
    if (boot.flags & (BARE_NATIVE_DISPLAY | BARE_DISPLAY_AUDIO)) {
        adapter = bare_display_probe(&boot.framebuffer);
        if (adapter.registers && ((boot.flags & BARE_NATIVE_DISPLAY) || bare_display_routes_audio(adapter.kind)) &&
            map_span((BareSpan){adapter.registers, adapter.bytes}, CACHE_DISABLE)) {
            boot.display_mmio = (uint32_t)adapter.registers;
            boot.display_kind = adapter.kind;
            boot.display_fb_offset = adapter.framebuffer_offset;
            boot.display_pci = adapter.pci_address;
            if (adapter.i945_gtt &&
                map_span((BareSpan){adapter.i945_gtt, BARE_I945_GTT_BYTES}, CACHE_DISABLE))
                boot.display_i945_gtt = (uint32_t)adapter.i945_gtt;
            if (adapter.ddi_ggtt &&
                map_span((BareSpan){adapter.ddi_ggtt, BARE_DDI_GGTT_BYTES}, CACHE_DISABLE))
                boot.display_ddi_ggtt = (uint32_t)adapter.ddi_ggtt;
            if (adapter.kind == BARE_DISPLAY_AMD_DCE)
                capture_atom_rom(services, &adapter);
        }
    }

    const size_t map_capacity = BARE_MAX_RANGES * 64;
    const size_t map_pages = map_capacity / PAGE_SIZE;
    _Static_assert(BARE_MAX_RANGES * 64 % PAGE_SIZE == 0, "map allocation is page aligned");
    /* This lies in the existing low identity mapping on both widths. */
    EFI_PHYSICAL_ADDRESS map_base = UINT32_C(0xbfffffff);
    BareSpan reservation = {0};
    void *map;
    status = services->AllocatePages(AllocateMaxAddress, EfiLoaderData, map_pages, &map_base);
    if (!EFI_ERROR(status) && map_base && !(map_base & (PAGE_SIZE - 1)) &&
        map_base <= UINT32_C(0xc0000000) - map_capacity) {
        reservation = (BareSpan){map_base, map_capacity};
        map = (void *)(uintptr_t)map_base;
    } else {
        if (!EFI_ERROR(status))
            services->FreePages(map_base, map_pages);
        status = services->AllocatePool(EfiLoaderData, map_capacity, &map);
        if (EFI_ERROR(status))
            goto release;
    }
    status = services->SetWatchdogTimer(0, 0, 0, NULL);
    if (!EFI_ERROR(status)) {
        if (xhci_base && services->Stall) {
            volatile uint32_t *legacy = bare_xhci_request_early(first_xhci, xhci_base);
            for (unsigned i = 0; legacy && (*legacy & (1u << 16)) && i < 1000; ++i)
                services->Stall(1000);
        }
        bool exit_attempted;
        status = bare_efi_exit_with_memory_map(services, image, &boot, map, map_capacity,
                                               reservation, finish_display, &adapter,
                                               &exit_attempted);
        if (!EFI_ERROR(status)) {
            if (ssp_candidate)
                bare_board_ssp_mapped();
            if (boot.setup_test || ssp_candidate)
                bare_info_capture(&boot, ep3, ep2, revision);
#if UINTPTR_MAX > UINT32_MAX
            prepare_scanout_cache(scanout_owner);
            page_root = finalize_page_root((uint64_t *)(uintptr_t)low_root.base);
#endif
            bare_enter(&boot, page_root, (uintptr_t)(stack + sizeof(stack)));
        }
        bare_serial("Fenix86: could not exit UEFI boot services\n");
        if (exit_attempted)
            bare_halt();
    }
    if (reservation.size)
        release_pages(services, reservation);
    else
        services->FreePool(map);
release:
    release_pages(services, low_root);
    release_pages(services, boot.wake_page);
    release_pages(services, boot.ap_pages);
    for (unsigned i = 0; i < BARE_DISK_OVERLAY_SPANS; ++i)
        release_pages(services, boot.disk_overlay[i]);
    release_pages(services, boot.memory);
    release_pages(services, gpu_fw);
    release_pages(services, payload);
    return status;
}
