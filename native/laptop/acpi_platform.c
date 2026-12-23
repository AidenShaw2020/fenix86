/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bootstrap-CPU callbacks for the laptop ACPI service. */
#include "acpi_platform.h"
#include "pci_host.h"
#include "../computer_info.h"
#include "x86.h"
#include <stdlib.h>
#include <string.h>
#include <uacpi/acpi.h>
#include <uacpi/tables.h>
#include <uacpi/kernel_api.h>
#include <uacpi/uacpi.h>

typedef struct {
    uint16_t base;
    unsigned size;
} IoRange;

/* Accessed only by the bootstrap CPU. The SCI stub never calls AML. */
static const BareBoot *platform_boot;

/* Some Cherryview firmware reads a hidden LPSS function at table
 * load time. Reject unknown layouts. Never hand AML a pointer into this
 * PCI configuration page: it only needs the two declared DWORDs. */
static bool loading_lps2;
static bool dell_lid_layout;
static uint32_t dell_lid_shadow;

bool bare_laptop_early_ec_mode(void)
{
    return dell_lid_layout;
}
static uint32_t loading_pcr;
static bool hp_lid_layout, sampling_lid, lid_mapped;
static uint8_t lid_snapshot[255];

/* uACPI can retain the mapping across calls. Refresh the single CLID bit
 * on the bootstrap CPU only for a power snapshot or a lid notification.
 * AML ReservedField 40 05 skips 80 bits, then 07 skips another 7. */
void bare_laptop_lid_sample(bool start)
{
    sampling_lid = start && hp_lid_layout;
    if (sampling_lid && lid_mapped)
        lid_snapshot[0x0a] = *(const volatile uint8_t *)(uintptr_t)0xfedf100au & 0x80;
}

bool bare_laptop_has_maio_lid(void)
{
    return lid_mapped && hp_lid_layout;
}

static uint32_t pcr_snapshot;
static bool hp_power_layout, sampling_power;
static uint32_t power_snapshot[2];

/* The identified firmware can enter S3 but has no verified wake path.
 * Keep S5 and lid notifications independent of host suspend eligibility. */
bool bare_laptop_s3_blocked(void)
{
    return hp_power_layout;
}

/* Only _PTS on the identified HP firmware needs these GPIO samples.
 * Never pass a chipset mapping to AML. Refresh on retries, not on a timer. */
void bare_laptop_power_sample(bool start)
{
    sampling_power = start && hp_power_layout;
    if (sampling_power) {
        power_snapshot[0] = *(const volatile uint32_t *)(uintptr_t)0xfdae0508u;
        power_snapshot[1] = *(const volatile uint32_t *)(uintptr_t)0xfdaf04e0u;
    }
}

static uint32_t pcr_layout(const BareBoot *boot)
{
    dell_lid_layout = hp_lid_layout = hp_power_layout = false;
    dell_lid_shadow = 0;
    if (boot->firmware != BARE_UEFI)
        return 0;
    const bool skylake = bare_pci_read((BarePci){0x80001000u}, 0) == 0x19168086u;
    const bool prodesk_lpc = bare_pci_read((BarePci){0x8000f800u}, 0) == 0xa3088086u;
    if (!skylake && !prodesk_lpc)
        return 0;
    uacpi_table table;
    if (uacpi_table_find_by_signature("DSDT", &table) != UACPI_STATUS_OK)
        return 0;
    static const unsigned char layout[] = {
        0x50,0x43,0x52,0x52,0x0a,0x72,0x79,0x68,0x0a,0x10,0x00,0x69,
        0x60,0x72,0x53,0x42,0x52,0x47,0x60,0x60,0x5b,0x80,0x50,0x43,
        0x52,0x30,0x00,0x60,0x0a,0x04,0x5b,0x81,0x0b,0x50,0x43,0x52,
        0x30,0x13,0x44,0x41,0x54,0x30,0x20,0xa4,0x44,0x41,0x54,0x30
    };
    static const unsigned char lid_field[] = {
        0x5b,0x81,0x1f,'M','A','I','O',1,0,0x40,0x05,0,7,'C','L','I','D',1
    };
    const uint8_t *p = table.ptr;
    size_t size = table.hdr->length;
    bool found = false;
    /* The ProDesk and Skylake AML use the same PCRR code at distinct chipset addresses.
     * The MAIO lid and power GPIO snapshots belong only to the HP layout. */
    const bool prodesk = prodesk_lpc && size >= sizeof(*table.hdr) && !memcmp(p + 10, "HPQOEM83F0", 10);
    const bool hp = skylake && size >= sizeof(*table.hdr) && !memcmp(p + 10, "HPQOEM8079", 10);
    const bool dell = skylake && size >= sizeof(*table.hdr) && !memcmp(p + 10, "DELL  CBX3   ", 14);
    if ((hp || dell || prodesk) && size >= sizeof(*table.hdr) + sizeof(layout))
        for (size_t i = sizeof(*table.hdr); i <= size - sizeof(layout); ++i)
            if (p[i] == 'P' && !memcmp(p + i, layout, sizeof(layout))) {
                found = true;
                break;
            }
    static const unsigned char pdw[] = {
        0x5b,0x80,'P','D','W','0',0,0x62,0x0a,4,
        0x5b,0x81,0x0b,'P','D','W','0',0,'T','E','M','P',0x20
    };
    /* CBX3 NEVT sets a single output bit before EV6 sends Notify(LID0).
     * Keep AML's field in RAM. The display driver owns the actual panel. */
    static const unsigned char lid_output[] = {
        0x5b,0x80,'P','D','W','0',0,0x0c,0xb8,5,0xae,0xfd,0x0a,4,
        0x5b,0x81,0x0d,'P','D','W','0',0,'T','E','M','P',1,0,0x1f
    };
    if (found && dell)
        for (size_t i = sizeof(*table.hdr); i <= size - sizeof(lid_output); ++i)
            if (p[i] == 0x5b && !memcmp(p + i, lid_output, sizeof(lid_output))) {
                dell_lid_layout = true;
                break;
            }
    if (found && hp)
        for (size_t i = sizeof(*table.hdr); i <= size - sizeof(lid_field); ++i)
            if (p[i] == 0x5b && !memcmp(p + i, lid_field, sizeof(lid_field))) {
                hp_lid_layout = true;
                break;
            }
    if (hp_lid_layout) {
        for (size_t i = sizeof(*table.hdr); i + sizeof(pdw) <= size; ++i)
            if (p[i] == 0x5b && !memcmp(p + i, pdw, sizeof(pdw))) {
                hp_power_layout = true;
                break;
            }
    }
    uacpi_table_unref(&table);
    return found ? (prodesk ? 0xfd882778u : 0xfdef2778u) : 0;
}

static uint32_t lps2_snapshot[64];

static bool known_lps2_layout(const BareBoot *boot)
{
    if (boot->firmware != BARE_UEFI || !bare_board_ssp_ready())
        return false;
    uacpi_table table;
    if (uacpi_table_find_by_signature("DSDT", &table) != UACPI_STATUS_OK)
        return false;
    static const unsigned char layout[] = {
        0x5b,0x80,'L','P','S','2',0,'P','1','1','A',0x0b,0,1,
        0x5b,0x81,0x16,'L','P','S','2',0x43,0,0x40,8,'B','R','0','P',32,
        0,0x40,0x38,'P','S','A','T',32
    };
    const uint8_t *bytes = table.ptr;
    const size_t size = table.hdr->length;
    bool found = false;
    if (size >= sizeof(*table.hdr) + sizeof(layout))
        for (size_t i = sizeof(*table.hdr); i <= size - sizeof(layout); ++i)
            if (bytes[i] == 0x5b && !memcmp(bytes + i, layout, sizeof(layout))) {
                found = true;
                break;
            }
    uacpi_table_unref(&table);
    return found;
}

bool bare_laptop_acpi_load(const BareBoot *boot)
{
    if (!boot->rsdp || platform_boot)
        return false;
    platform_boot = boot;
    if (uacpi_initialize(UACPI_FLAG_NO_ACPI_MODE | UACPI_FLAG_BAD_CSUM_FATAL) == UACPI_STATUS_OK) {
        bare_laptop_acpi_prepare_global_lock(boot);
        loading_pcr = pcr_layout(boot);
        loading_lps2 = known_lps2_layout(boot);
        const uacpi_status loaded = uacpi_namespace_load();
        loading_pcr = 0;
        loading_lps2 = false;
        if (loaded == UACPI_STATUS_OK)
            return true;
    }
    uacpi_state_reset();
    platform_boot = NULL;
    return false;
}

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *address)
{
    if (!platform_boot)
        return UACPI_STATUS_NOT_FOUND;
    *address = platform_boot->rsdp;
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr address, uacpi_size size)
{
    if (!platform_boot || !size || address < 0x400 || address > UINT32_MAX || size - 1 > UINT32_MAX - address)
        return UACPI_MAP_FAILED;
    if (platform_boot->firmware == BARE_BIOS && address == platform_boot->rsdp && size <= 36)
        return (void *)(uintptr_t)address;
    /* During DSDT load, PCRR reads one DMI register to resolve TCBS.
     * Expose a copy only, never the chipset register or the rest of the page. */
    if (dell_lid_layout && address == 0xfdae05b8u && size == sizeof(dell_lid_shadow))
        return &dell_lid_shadow;
    if (sampling_power && size == sizeof(uint32_t)) {
        if (address == 0xfdae0508u) return &power_snapshot[0];
        if (address == 0xfdaf04e0u) return &power_snapshot[1];
    }
    if (sampling_lid && address == 0xfedf1000u && size == sizeof(lid_snapshot)) {
        lid_mapped = true;
        bare_laptop_lid_sample(true);
        return lid_snapshot;
    }
    if (loading_pcr && address == loading_pcr && size == sizeof(pcr_snapshot)) {
        pcr_snapshot = *(const volatile uint32_t *)(uintptr_t)loading_pcr;
        return &pcr_snapshot;
    }
    if (loading_lps2 && address == 0x9151a000u && size == sizeof(lps2_snapshot)) {
        const volatile uint32_t *config = (const volatile uint32_t *)(uintptr_t)address;
        memset(lps2_snapshot, 0, sizeof(lps2_snapshot));
        lps2_snapshot[0x10 / 4] = config[0x10 / 4];
        lps2_snapshot[0x84 / 4] = config[0x84 / 4];
        return lps2_snapshot;
    }
    for (unsigned i = 0; i < platform_boot->range_count; ++i) {
        const BareSpan span = platform_boot->ranges[i].span;
        if (address >= span.base && address - span.base < span.size && size <= span.size - (address - span.base))
            return (void *)(uintptr_t)address;
    }
    return UACPI_MAP_FAILED;
}

void uacpi_kernel_unmap(void *address, uacpi_size size)
{
    (void)address;
    (void)size;
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *line)
{
    if (level <= UACPI_LOG_WARN)
        bare_serial(line);
}

void *uacpi_kernel_alloc(uacpi_size size)
{
    return malloc(size);
}

void uacpi_kernel_free(void *memory)
{
    free(memory);
}

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void)
{
    return bare_time_us() * 1000;
}

static void stall(uint64_t usec)
{
    const uint64_t start = bare_time_us();
    while (bare_time_us() - start < usec)
        cpu_pause();
}

void uacpi_kernel_stall(uacpi_u8 usec)
{
    stall(usec);
}

void uacpi_kernel_sleep(uacpi_u64 msec)
{
    stall(msec * 1000);
}

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units)
{
    uacpi_u32 *units = malloc(sizeof(*units));
    if (units)
        *units = initial_units;
    return units;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle)
{
    free(handle);
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout)
{
    uacpi_u32 *units = handle;
    if (*units) {
        --*units;
        return UACPI_STATUS_OK;
    }
    if (timeout == UINT16_MAX)
        return UACPI_STATUS_INTERNAL_ERROR;
    stall((uint32_t)timeout * 1000);
    return UACPI_STATUS_TIMEOUT;
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle)
{
    uacpi_u32 *units = handle;
    if (*units != UINT32_MAX)
        ++*units;
}

uacpi_thread_id uacpi_kernel_get_thread_id(void)
{
    return (uacpi_thread_id)(uintptr_t)1;
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void)
{
    uintptr_t flags;
#ifdef __x86_64__
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
#else
    __asm__ volatile ("pushfl; popl %0; cli" : "=r"(flags) :: "memory");
#endif
    return flags;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state flags)
{
    if (flags & (1u << 9))
        __asm__ volatile ("sti" ::: "memory");
}

uacpi_handle uacpi_kernel_create_spinlock(void)
{
    /* With one ACPI thread and no interrupt handlers, IRQ masking suffices. */
    return (uacpi_handle)(uintptr_t)1;
}

void uacpi_kernel_free_spinlock(uacpi_handle lock) { (void)lock; }

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle lock)
{
    (void)lock;
    return uacpi_kernel_disable_interrupts();
}

void uacpi_kernel_unlock_spinlock(uacpi_handle lock, uacpi_cpu_flags flags)
{
    (void)lock;
    uacpi_kernel_restore_interrupts(flags);
}

uacpi_handle uacpi_kernel_create_work_item(void) { return (uacpi_handle)(uintptr_t)1; }
void uacpi_kernel_free_work_item(uacpi_handle item) { (void)item; }

void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle item,
                                uacpi_work_handler handler, uacpi_handle context)
{
    (void)type;
    (void)item;
    handler(context);
}

uacpi_status uacpi_kernel_wait_for_work_completion(void) { return UACPI_STATUS_OK; }

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *request)
{
    if (request->type == UACPI_FIRMWARE_REQUEST_TYPE_BREAKPOINT)
        return UACPI_STATUS_OK;
    bare_serial("Fenix86: ACPI firmware reported a fatal request\n");
    return UACPI_STATUS_INTERNAL_ERROR;
}

uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size size, uacpi_handle *handle)
{
    if (!size || base > UINT16_MAX || size - 1 > UINT16_MAX - base)
        return UACPI_STATUS_INVALID_ARGUMENT;
    IoRange *range = malloc(sizeof(*range));
    if (!range)
        return UACPI_STATUS_OUT_OF_MEMORY;
    *range = (IoRange){(uint16_t)base, (unsigned)size};
    *handle = range;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle) { free(handle); }

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address device, uacpi_handle *handle)
{
    if (device.segment || device.device >= 32 || device.function >= 8)
        return UACPI_STATUS_NOT_FOUND;
    uint32_t address = 0x80000000u | ((uint32_t)device.bus << 16) |
                       ((uint32_t)device.device << 11) | ((uint32_t)device.function << 8);
    if ((uint16_t)bare_pci_read((BarePci){address}, 0) == UINT16_MAX)
        return UACPI_STATUS_NOT_FOUND;
    *handle = (uacpi_handle)(uintptr_t)address;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle) { (void)handle; }

static bool fits(uacpi_size offset, unsigned size, unsigned width)
{
    return offset < size && width <= size - offset;
}

#define WIDTH_ACCESS(bits, type, input, output) \
uacpi_status uacpi_kernel_io_read##bits(uacpi_handle handle, uacpi_size offset, type *value) \
{ \
    const IoRange *range = handle; \
    if (!fits(offset, range->size, sizeof(type))) \
        return UACPI_STATUS_INVALID_ARGUMENT; \
    *value = input(range->base + offset); \
    return UACPI_STATUS_OK; \
} \
uacpi_status uacpi_kernel_io_write##bits(uacpi_handle handle, uacpi_size offset, type value) \
{ \
    const IoRange *range = handle; \
    if (!fits(offset, range->size, sizeof(type))) \
        return UACPI_STATUS_INVALID_ARGUMENT; \
    output(range->base + offset, value); \
    return UACPI_STATUS_OK; \
} \
uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle handle, uacpi_size offset, type *value) \
{ \
    if (!fits(offset, 256, sizeof(type)) || offset % sizeof(type)) \
        return UACPI_STATUS_INVALID_ARGUMENT; \
    out32(0xcf8, (uint32_t)(uintptr_t)handle | (offset & 0xfc)); \
    *value = input(0xcfc + (offset & 3)); \
    return UACPI_STATUS_OK; \
} \
uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle handle, uacpi_size offset, type value) \
{ \
    if (!fits(offset, 256, sizeof(type)) || offset % sizeof(type)) \
        return UACPI_STATUS_INVALID_ARGUMENT; \
    out32(0xcf8, (uint32_t)(uintptr_t)handle | (offset & 0xfc)); \
    output(0xcfc + (offset & 3), value); \
    return UACPI_STATUS_OK; \
}

WIDTH_ACCESS(8, uacpi_u8, in8, out8)
WIDTH_ACCESS(16, uacpi_u16, in16, out16)
WIDTH_ACCESS(32, uacpi_u32, in32, out32)
