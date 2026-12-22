/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "efi_final_map_exit.h"

enum { PAGE_BYTES = 4096 };
#define EFI_RUNTIME_ATTRIBUTE (UINT64_C(1) << 63)

_Static_assert(sizeof(EFI_MEMORY_DESCRIPTOR) == 40 &&
               offsetof(EFI_MEMORY_DESCRIPTOR, PhysicalStart) == 8 &&
               offsetof(EFI_MEMORY_DESCRIPTOR, Attribute) == 32, "UEFI descriptor layout");

static struct {
    const BareBoot *origin;
    BareEfiFinalMap view;
    uint32_t checksum;
} published;

static unsigned range_kind(uint32_t type)
{
    switch (type) {
    case EfiConventionalMemory:
    case EfiBootServicesCode:
    case EfiBootServicesData:
        return BARE_USABLE;
    case EfiACPIReclaimMemory:
        return BARE_ACPI_RECLAIM;
    case EfiACPIMemoryNVS:
        return BARE_ACPI_NVS;
    case EfiMemoryMappedIO:
        return BARE_MMIO;
    default:
        return BARE_RESERVED;
    }
}

static bool desc_at(const BareEfiFinalMap *view, size_t i, EFI_MEMORY_DESCRIPTOR *desc)
{
    const uint8_t *raw = (const uint8_t *)view->descriptors + i * view->stride;
    uint8_t *copy = (uint8_t *)desc;
    for (size_t j = 0; j < sizeof(*desc); ++j)
        copy[j] = raw[j];
    return desc->NumberOfPages <= (UINT64_MAX - desc->PhysicalStart) / PAGE_BYTES;
}

static bool map_shape(BareEfiFinalMap view, size_t capacity)
{
    const uintptr_t start = (uintptr_t)view.descriptors;
    return start && capacity <= UINTPTR_MAX - start && view.bytes <= capacity &&
           view.stride >= sizeof(EFI_MEMORY_DESCRIPTOR) && !(view.bytes % view.stride) &&
           view.bytes / view.stride <= BARE_MAX_RANGES;
}

static bool collect_ranges(BareBoot *boot, const BareEfiFinalMap *view)
{
    boot->range_count = 0;
    for (size_t i = 0; i < view->bytes / view->stride; ++i) {
        EFI_MEMORY_DESCRIPTOR desc;
        if (!desc_at(view, i, &desc))
            return false;
        boot->ranges[boot->range_count++] = (BareRange){
            {desc.PhysicalStart, desc.NumberOfPages * PAGE_BYTES}, range_kind(desc.Type), 0,
        };
    }
    return true;
}

static bool span_valid(BareSpan span)
{
    return span.size && span.base <= UINT64_MAX - span.size;
}

static bool clashes(BareSpan storage, BareSpan other)
{
    return other.size && (!span_valid(other) ||
           (storage.base < other.base + other.size && other.base < storage.base + storage.size));
}

static bool payload_clear(const BareBoot *boot, BareSpan storage)
{
    const BareSpan used[] = {boot->image, boot->memory, boot->framebuffer.span, boot->disk,
                             boot->rom, boot->video_rom, boot->ap_pages, boot->wake_page};
    for (size_t i = 0; i < sizeof(used) / sizeof(*used); ++i)
        if (clashes(storage, used[i]))
            return false;
    for (size_t i = 0; i < BARE_DISK_OVERLAY_SPANS; ++i)
        if (clashes(storage, boot->disk_overlay[i]))
            return false;
    return true;
}

static bool eligible(const BareBoot *boot, const BareEfiFinalMap *view)
{
    const BareSpan storage = view->reservation;
    if (boot->magic != BARE_BOOT_MAGIC || boot->version != BARE_BOOT_VERSION ||
        boot->size != sizeof(*boot) || boot->firmware != BARE_UEFI ||
        boot->cpu_bits != sizeof(uintptr_t) * 8 || !span_valid(storage) ||
        ((storage.base | storage.size) & (PAGE_BYTES - 1)) ||
        (uintptr_t)view->descriptors != storage.base || !view->bytes || view->bytes > storage.size ||
        view->version != 1 || boot->range_count != view->bytes / view->stride ||
        !payload_clear(boot, storage))
        return false;
    bool contained = false;
    for (size_t i = 0; i < boot->range_count; ++i) {
        const BareRange *range = &boot->ranges[i];
        EFI_MEMORY_DESCRIPTOR desc;
        if (!desc_at(view, i, &desc) || !span_valid(range->span) ||
            (range->span.base & (PAGE_BYTES - 1)) || range->span.base != desc.PhysicalStart ||
            range->span.size != desc.NumberOfPages * PAGE_BYTES || range->kind != range_kind(desc.Type))
            return false;
        if (!clashes(storage, range->span))
            continue;
        if (contained || desc.Type != EfiLoaderData || (desc.Attribute & EFI_RUNTIME_ATTRIBUTE) ||
            range->span.base > storage.base ||
            range->span.base + range->span.size < storage.base + storage.size)
            return false;
        contained = true;
    }
    return contained;
}

static uint32_t snapshot_checksum(const BareEfiFinalMap *view)
{
    const uint8_t *raw = view->descriptors;
    uint32_t value = UINT32_C(2166136261);
    for (size_t i = 0; i < view->bytes; ++i)
        value = (value ^ raw[i]) * UINT32_C(16777619);
    return value;
}

bool bare_efi_final_map(const BareBoot *boot, BareEfiFinalMap *out)
{
    if (!boot || !out || published.origin != boot || !eligible(boot, &published.view) ||
        snapshot_checksum(&published.view) != published.checksum)
        return false;
    *out = published.view;
    return true;
}

EFI_STATUS bare_efi_exit_with_memory_map(EFI_BOOT_SERVICES *services, EFI_HANDLE image,
                                         BareBoot *boot, void *map, size_t capacity,
                                         BareSpan reservation, void (*before_exit)(void *),
                                         void *context, bool *exit_attempted)
{
    published.origin = NULL;
    if (exit_attempted)
        *exit_attempted = false;
    if (!services || !services->GetMemoryMap || !services->ExitBootServices ||
        !boot || !map || !exit_attempted)
        return EFI_INVALID_PARAMETER;
    EFI_STATUS status = EFI_LOAD_ERROR;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        size_t key;
        BareEfiFinalMap captured = {.descriptors = map, .bytes = capacity, .reservation = reservation};
        status = services->GetMemoryMap(&captured.bytes, map, &key, &captured.stride, &captured.version);
        if (EFI_ERROR(status))
            return status;
        if (!map_shape(captured, capacity) || !collect_ranges(boot, &captured))
            return EFI_LOAD_ERROR;
        if (before_exit)
            before_exit(context);
        const bool keep = eligible(boot, &captured);
        const uint32_t checksum = keep ? snapshot_checksum(&captured) : 0;
        *exit_attempted = true;
        status = services->ExitBootServices(image, key);
        if (!EFI_ERROR(status)) {
            if (keep && checksum == snapshot_checksum(&captured)) {
                published.view = captured;
                published.checksum = checksum;
                published.origin = boot;
            }
            return status;
        }
        if (status != EFI_INVALID_PARAMETER)
            return status;
    }
    return status;
}
