/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "acpi_platform.h"
#include "x86.h"
#include <string.h>
#include <uacpi/acpi.h>
#include <uacpi/internal/context.h>
#include <uacpi/internal/mutex.h>
#include <uacpi/internal/namespace.h>
#include <uacpi/tables.h>

enum {
    LOCK_PENDING = 1, LOCK_OWNED = 2,
    PM1_GLOBAL_STATUS = 1u << 5, PM1_GLOBAL_RELEASE = 1u << 2,
    PM1_SLEEP_ENABLE = 1u << 13, LOCK_TIMEOUT_US = 100000,
};

static struct {
    uint32_t *word;
    struct acpi_gas status[2], control[2];
} global_lock;

static bool in_platform_range(const BareBoot *boot, uint64_t base, uint64_t size, unsigned kind)
{
    if (!size || base < 0x400 || base > UINT32_MAX || size - 1 > UINT32_MAX - base)
        return false;
    bool contained = false;
    for (unsigned i = 0; i < boot->range_count; ++i) {
        const BareRange *range = &boot->ranges[i];
        if (!range->span.size || (base < range->span.base
                ? range->span.base - base >= size
                : base - range->span.base >= range->span.size))
            continue;
        if (range->kind != kind)
            return false;
        contained |= base >= range->span.base && size <= range->span.size - (base - range->span.base);
    }
    return contained;
}

static bool spans_overlap(uint64_t base, uint64_t size, BareSpan span)
{
    return span.size && (base < span.base ? span.base - base < size : base - span.base < span.size);
}

static bool facs_reserved(const BareBoot *boot, uint64_t base, uint64_t size)
{
    const bool nvs = in_platform_range(boot, base, size, BARE_ACPI_NVS);
    /* SeaBIOS and some legacy firmware place the FACS in reserved low RAM. */
    const bool bios_reserved = boot->firmware == BARE_BIOS &&
        base >= 0x100000 && base < UINT32_C(0xc0000000) &&
        size <= UINT32_C(0xc0000000) - base &&
        in_platform_range(boot, base, size, BARE_RESERVED);
    if (!nvs && !bios_reserved)
        return false;
    const BareSpan owned[] = {boot->image, boot->memory, boot->rom, boot->video_rom,
                             boot->disk, boot->ap_pages, boot->wake_page, boot->framebuffer.span};
    for (unsigned i = 0; i < sizeof(owned) / sizeof(*owned); ++i) {
        if (spans_overlap(base, size, owned[i]))
            return false;
    }
    for (unsigned i = 0; i < BARE_DISK_OVERLAY_SPANS; ++i) {
        if (spans_overlap(base, size, boot->disk_overlay[i]))
            return false;
    }
    return true;
}

/* uACPI's reduced profile leaves the legacy FADT addresses unconverted. */
static struct acpi_gas pm1_address(struct acpi_gas extended, uint32_t legacy, unsigned bytes)
{
    if (extended.address || !legacy || bytes > UINT8_MAX / 8)
        return extended;
    return (struct acpi_gas){.address_space_id = ACPI_AS_ID_SYS_IO,
                             .register_bit_width = (uint8_t)(bytes * 8), .address = legacy};
}

static bool valid_pm1(const BareBoot *boot, struct acpi_gas reg, unsigned bits)
{
    if ((reg.address & 1) || reg.register_bit_offset ||
        reg.register_bit_width != bits || reg.access_size > ACPI_ACCESS_WORD)
        return false;
    if (reg.address_space_id == ACPI_AS_ID_SYS_IO)
        return reg.address >= 0x100 && reg.address <= UINT16_MAX - bits / 8 + 1;
    return reg.address_space_id == ACPI_AS_ID_SYS_MEM && reg.address >= UINT32_C(0xc0000000) &&
           in_platform_range(boot, reg.address, bits / 8, BARE_MMIO);
}

static uint16_t pm1_read(struct acpi_gas reg)
{
    if (reg.address_space_id == ACPI_AS_ID_SYS_IO)
        return reg.access_size == ACPI_ACCESS_BYTE ? in8((uint16_t)reg.address) : in16((uint16_t)reg.address);
    return reg.access_size == ACPI_ACCESS_BYTE ? *(volatile uint8_t *)(uintptr_t)reg.address
                                               : *(volatile uint16_t *)(uintptr_t)reg.address;
}

static void pm1_write(struct acpi_gas reg, uint16_t value)
{
    if (reg.address_space_id == ACPI_AS_ID_SYS_IO) {
        if (reg.access_size == ACPI_ACCESS_BYTE)
            out8((uint16_t)reg.address, (uint8_t)value);
        else
            out16((uint16_t)reg.address, value);
    } else if (reg.access_size == ACPI_ACCESS_BYTE) {
        *(volatile uint8_t *)(uintptr_t)reg.address = (uint8_t)value;
    } else {
        *(volatile uint16_t *)(uintptr_t)reg.address = value;
    }
}

static bool pm1_present(struct acpi_gas reg)
{
    return pm1_read(reg) != (reg.access_size == ACPI_ACCESS_BYTE ? UINT8_MAX : UINT16_MAX);
}

void bare_laptop_acpi_prepare_global_lock(const BareBoot *boot)
{
    global_lock.word = NULL;
    struct acpi_fadt *fadt;
    if (uacpi_table_fadt(&fadt) != UACPI_STATUS_OK || (fadt->flags & ACPI_HW_REDUCED_ACPI))
        return;

    const uint64_t base = fadt->x_firmware_ctrl;
    if (base & 63 || !facs_reserved(boot, base, sizeof(struct acpi_facs)))
        return;
    struct acpi_facs *facs = (void *)(uintptr_t)base;
    if (memcmp(facs->signature, ACPI_FACS_SIGNATURE, 4) || facs->length < sizeof(*facs) ||
        !facs_reserved(boot, base, facs->length))
        return;

    const struct acpi_gas blocks[] = {
        pm1_address(fadt->x_pm1a_evt_blk, fadt->pm1a_evt_blk, fadt->pm1_evt_len),
        pm1_address(fadt->x_pm1b_evt_blk, fadt->pm1b_evt_blk, fadt->pm1_evt_len),
        pm1_address(fadt->x_pm1a_cnt_blk, fadt->pm1a_cnt_blk, fadt->pm1_cnt_len),
        pm1_address(fadt->x_pm1b_cnt_blk, fadt->pm1b_cnt_blk, fadt->pm1_cnt_len),
    };
    for (unsigned i = 0; i < sizeof(blocks) / sizeof(*blocks); ++i) {
        const struct acpi_gas reg = blocks[i];
        if ((i & 1) && !reg.address)
            continue;
        const unsigned bits = i < 2 ? 32 : 16;
        if (!valid_pm1(boot, reg, bits))
            return;
        for (unsigned j = 0; j < i; ++j) {
            const struct acpi_gas other = blocks[j];
            if (other.address && other.address_space_id == reg.address_space_id &&
                spans_overlap(reg.address, bits / 8,
                              (BareSpan){other.address, other.register_bit_width / 8}))
                return;
        }
    }

    /* Read the registers only once every descriptor and address pair is valid. */
    for (unsigned i = 0; i < sizeof(blocks) / sizeof(*blocks); ++i) {
        if (blocks[i].address && !pm1_present(blocks[i]))
            return;
    }
    for (unsigned i = 0; i < 2; ++i) {
        global_lock.status[i] = blocks[i];
        global_lock.control[i] = blocks[i + 2];
    }
    global_lock.word = &facs->global_lock;
    bare_serial("Fenix86: host ACPI global lock FACS ");
    bare_serial_hex(base);
    bare_serial("\n");
}

bool bare_laptop_acpi_has_global_lock(void)
{
    return global_lock.word != NULL;
}

static bool read_release_event(void)
{
    bool signaled = false;
    for (unsigned i = 0; i < 2; ++i) {
        const struct acpi_gas reg = global_lock.status[i];
        if (reg.address && (pm1_read(reg) & PM1_GLOBAL_STATUS)) {
            pm1_write(reg, PM1_GLOBAL_STATUS);
            signaled = true;
        }
    }
    return signaled;
}

/* Called by the pinned uACPI mutex code for both AML and EC transactions. */
uacpi_status bare_laptop_acpi_acquire_firmware_lock(void)
{
    uint32_t *word = global_lock.word;
    if (!word)
        return UACPI_STATUS_OK; /* AML still holds its own software mutex. */

    const uint64_t start = bare_time_us();
    bool waiting = false;
    do {
        if (waiting && !read_release_event()) {
            cpu_pause();
            continue;
        }
        waiting = false;
        uint32_t old = __atomic_load_n(word, __ATOMIC_RELAXED);
        const bool busy = (old & LOCK_OWNED) != 0;
        if (busy)
            read_release_event(); /* Discard stale status before setting Pending. */
        const uint32_t next = (old & ~(uint32_t)(LOCK_OWNED | LOCK_PENDING)) |
                              LOCK_OWNED | (busy ? LOCK_PENDING : 0);
        if (!__atomic_compare_exchange_n(word, &old, next, false,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            continue;
        if (!busy)
            return UACPI_STATUS_OK;
        waiting = true;
    } while (bare_time_us() - start < LOCK_TIMEOUT_US);
    return UACPI_STATUS_HARDWARE_TIMEOUT;
}

void bare_laptop_acpi_release_firmware_lock(void)
{
    uint32_t *word = global_lock.word;
    if (!word)
        return;
    const uint32_t old = __atomic_fetch_and(word, ~(uint32_t)(LOCK_OWNED | LOCK_PENDING), __ATOMIC_RELEASE);
    if (!(old & LOCK_PENDING))
        return;

    for (unsigned i = 0; i < 2; ++i) {
        const struct acpi_gas reg = global_lock.control[i];
        if (reg.address)
            pm1_write(reg, (pm1_read(reg) & ~(PM1_SLEEP_ENABLE | PM1_GLOBAL_RELEASE)) | PM1_GLOBAL_RELEASE);
    }
}

uacpi_status bare_laptop_acpi_lock_ec(void)
{
    uacpi_status status = uacpi_namespace_write_lock();
    if (status != UACPI_STATUS_OK)
        return status;
    status = uacpi_acquire_aml_mutex(g_uacpi_rt_ctx.global_lock_mutex, 0);
    uacpi_namespace_write_unlock();
    return status;
}

void bare_laptop_acpi_unlock_ec(void)
{
    uacpi_release_aml_mutex(g_uacpi_rt_ctx.global_lock_mutex);
}
