/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "acpi_platform.h"
#include "pci_host.h"
#include <uacpi/acpi.h>
#include <uacpi/tables.h>
#include <uacpi/kernel_api.h>
#include <string.h>

/* Kabini firmware uses SystemMemory for PCI configuration in _PTS(5).
 * The two regions are 32 MiB (PCFG) and 4 KiB (D18F5). Never give AML
 * either mapping. Validate the host and service individual bytes only. */
#define ECAM UINT32_C(0xe0000000)
#define NB_CONFIG (ECAM + 0xc5000u)
#define NB_CONTROL (NB_CONFIG + 0x171u)
#define NB_HIGH (1u << 6) /* AMD BKDG 48751 D18F5x170[14] SwNbPstateLoDis */
static bool preparing, restore_low, restore_route, route_original;
static unsigned index_bytes;

/* D0F0xFC_x00[4] routes masked interrupts back to the FCH. The AML
 * BankField selects index 0 one byte at a time. Never forward a partial
 * selector, keep the index/data pair together and restore the old index. */
#define SB_ROUTE (1u << 4)
static uacpi_status ioapic_feature(bool write, bool cancel, uacpi_u64 *value)
{
    const BarePci host = { 0x80000000u };
    uacpi_status result = UACPI_STATUS_OK;
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    const uint32_t index = bare_pci_read(host, 0xf8);
    bare_pci_write(host, 0xf8, 0);
    uint32_t data = bare_pci_read(host, 0xfc);
    if (data == UINT32_MAX)
        result = UACPI_STATUS_MAPPING_FAILED;
    else if (cancel) {
        bare_pci_write(host, 0xf8, 0);
        bare_pci_write(host, 0xfc, (data & ~SB_ROUTE) | (route_original ? SB_ROUTE : 0));
    } else if (!write)
        *value = data;
    else if (*value != data && *value != (data ^ SB_ROUTE))
        result = UACPI_STATUS_MAPPING_FAILED;
    else if (*value != data) {
        if (!restore_route)
            route_original = (data & SB_ROUTE) != 0;
        restore_route = ((*value & SB_ROUTE) != 0) != route_original;
        bare_pci_write(host, 0xf8, 0);
        bare_pci_write(host, 0xfc, data ^ SB_ROUTE);
    }
    bare_pci_write(host, 0xf8, index);
    uacpi_kernel_restore_interrupts(flags);
    return result;
}

static bool kabini(void)
{
    return bare_pci_read((BarePci){0x80000000u}, 0) == 0x15361022u &&
           bare_pci_read((BarePci){0x80000800u}, 0) == 0x98371002u &&
           bare_pci_read((BarePci){0x8000a000u}, 0) == 0x780b1022u &&
           bare_pci_read((BarePci){0x8000c500u}, 0) == 0x15351022u;
}

void bare_s5_pci_begin(void)
{
    preparing = false;
    index_bytes = 0;
    if (!kabini())
        return;
    uacpi_table table;
    if (uacpi_table_find_by_signature("MCFG", &table) != UACPI_STATUS_OK)
        return;
    /* Single allocation, segment zero, buses 0..255 at e0000000. */
    static const uint32_t allocation[] = { ECAM, 0, 0xff000000u, 0 };
    if (table.hdr->length == 44 + sizeof(allocation) &&
        !memcmp((const uint8_t *)table.ptr + 44, allocation, sizeof(allocation)) &&
        *(const volatile uint32_t *)(uintptr_t)NB_CONFIG == 0x15351022u)
        preparing = true;
    uacpi_table_unref(&table);
}

void bare_s5_pci_end(void)
{
    preparing = false;
}

void bare_s5_pci_cancel(void)
{
    if (restore_route) {
        ioapic_feature(false, true, NULL);
        restore_route = false;
    }
    if (restore_low) {
        volatile uint8_t *reg = (volatile uint8_t *)(uintptr_t)NB_CONTROL;
        *reg &= (uint8_t)~NB_HIGH;
        restore_low = false;
    }
}

uacpi_bool bare_s5_pci_region(uacpi_phys_addr base, uacpi_size size)
{
    return preparing && ((base == ECAM && (size == 0x2000000u || size == 4096)) ||
                         (base == NB_CONFIG && size == 4096));
}

uacpi_status bare_s5_pci_access(uacpi_phys_addr base, uacpi_phys_addr address,
                                uacpi_size width, uacpi_bool write, uacpi_u64 *value)
{
    if (!preparing)
        return UACPI_STATUS_MAPPING_FAILED;
    if (base == ECAM && address >= ECAM + 0xf8 && address <= ECAM + 0xfb &&
        write && width == 1 && *value == 0) {
        if (address == ECAM + 0xf8)
            index_bytes = 0;
        if (address != ECAM + 0xf8 + index_bytes)
            return UACPI_STATUS_MAPPING_FAILED;
        ++index_bytes;
        return UACPI_STATUS_OK;
    }
    if (base == ECAM && address == ECAM + 0xfc && width == 4 && index_bytes == 4)
        return ioapic_feature(write, false, value);
    if (width != 1)
        return UACPI_STATUS_MAPPING_FAILED;
    if (base == ECAM && address == ECAM + 0xa4004 &&
        bare_pci_read((BarePci){0x8000a400u}, 0) == UINT32_MAX) {
        /* PCMD on an absent 00:14.4. PCI reads return ones, writes vanish. */
        if (!write)
            *value = 0xff;
        return UACPI_STATUS_OK;
    }
    if (base == NB_CONFIG && address == NB_CONTROL) {
        volatile uint8_t *reg = (volatile uint8_t *)(uintptr_t)NB_CONTROL;
        const uint8_t old = *reg;
        if (!write) {
            *value = old;
            return UACPI_STATUS_OK;
        }
        if (*value == (unsigned)(old | NB_HIGH)) {
            if (!(old & NB_HIGH)) {
                restore_low = true;
                *reg = (uint8_t)*value;
            }
            return UACPI_STATUS_OK;
        }
    }
    return UACPI_STATUS_MAPPING_FAILED;
}
