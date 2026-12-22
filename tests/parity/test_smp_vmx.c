/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Independent behavioral & negative tests for ACTIVE native/smp.c (IA-32 & x64) and native/vmx.c (x64). */
#include "smp.h"
#include "boot.h"
#include "laptop/suspend.h"
#if defined(__x86_64__)
#include "pc.h"
#include "../efi/src/vm.h"
#include "../efi/src/vmx_session.h"
#endif
#include <stdint.h>
#include <stddef.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i)
        p[i] = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    return 0;
}

/* Stubs for native/smp.c */
bool bare_timer_fast(void) { return false; }
const uint8_t bare_ap_begin[64] = {0};
const uint8_t bare_ap_end[1] = {0};
const struct { uint32_t gdt_base, gdt, far32, start32, far64, start64, root, stack, entry, slot, segment; }
bare_ap_offsets = {0, 4, 8, 12, 16, 20, 24, 28, 36, 44, 52};

void bare_serial(const char *s) { (void)s; }
void bare_serial_hex(uint64_t v) { (void)v; }
void bare_halt(void) { ExitProcess(99); for (;;) {} }
void bare_load_idt(void) {}
void bare_scanout_cache_init(void) {} /* PAT writes require a physical AP. */
uint64_t bare_time_us(void) { return 1000; }
uintptr_t bare_page_root(void) { return 0x2000; }
uint32_t bare_timer_sync_limit(void) { return 0; }
void bare_timer_before_workers(void) {}
void bare_timer_enable_shared(uint32_t l) { (void)l; }
bool bare_timer_retry_without_audio_after_s3(const BareBoot *b) { (void)b; return false; }
int printf(const char *fmt, ...) { (void)fmt; return 0; }

#if defined(__x86_64__)
/* Stubs for native/vmx.c */
int vmx_vmxon(uint64_t *p) { (void)p; return 1; }
int vmx_vmxoff(void) { return 0; }
int vmx_vmclear(uint64_t *p) { (void)p; return 0; }
int vmx_vmptrld(uint64_t *p) { (void)p; return 0; }
int vmx_vmwrite(uint64_t f, uint64_t v) { (void)f; (void)v; return 0; }
uint64_t vmx_vmread(uint64_t f) { (void)f; return 0; }
const char *vmx_host_init(void) { return "stub"; }
const char *vm_create(vm_t *vm, void *m, uint64_t s) { (void)vm; (void)m; (void)s; return "stub"; }
void bare_vmx_bind_pc_cpu(vm_t *vm, CPUI386 *cpu) { (void)vm; (void)cpu; }
BareVmxSliceResult bare_vmx_run_slice(vm_t *vm, const struct PC *pc, uint32_t t)
{ (void)vm; (void)pc; (void)t; return BARE_VMX_SLICE_FAILED; }
bool bare_vmx_host_irq_ready(void) { return false; }
bool bare_vmx_rebind_host(vm_t *vm) { (void)vm; return false; }
bool bare_vmx_reset_guest(vm_t *vm) { (void)vm; return false; }

bool bare_vmx_start(PC *pc);
bool bare_vmx_step(PC *pc);
bool bare_vmx_reset_pc(PC *pc);
const char *bare_vmx_close(void);
#endif

static void fail(unsigned code) { ExitProcess(code); }

static uint8_t acpi_fix_checksum(uint8_t *buf, size_t len, size_t csum_off)
{
    buf[csum_off] = 0;
    uint8_t sum = 0;
    for (size_t i = 0; i < len; ++i)
        sum += buf[i];
    buf[csum_off] = (uint8_t)(0u - sum);
    return buf[csum_off];
}

/* Keep synthetic ACPI tables in static memory (on IA-32 always <4GiB; on x64 check <4GiB). */
static _Alignas(16) uint8_t g_acpi_arena[512];

static BareBoot g_boot;

static void test_smp_acpi(void)
{
    BareBoot *bootp = &g_boot;
    memset(bootp, 0, sizeof(*bootp));

    /* NULL guards */
    if (bare_acpi_table(NULL, "APIC") != NULL) fail(10);
    if (bare_acpi_table(bootp, NULL) != NULL) fail(11);

#if defined(__i386__)
    /* Trampoline negative tests (on x64 bare_prepare_trampoline reads CR3 via bare_page_root) */
    if (bare_prepare_trampoline(0x20000, 0x30000, NULL, NULL)) fail(12);
    if (bare_prepare_trampoline(0x8000, 0x30000, (void (*)(void *))0x1000, NULL)) fail(13);
    if (bare_prepare_trampoline(0x20001, 0x30000, (void (*)(void *))0x1000, NULL)) fail(14);
    if (bare_prepare_trampoline(0x100000, 0x30000, (void (*)(void *))0x1000, NULL)) fail(15);
#endif

    /* Late audio NULL worker guard & no-helper S3 no-op */
    if (bare_smp_start_late_audio(NULL)) fail(16);
    if (!bare_s3_park_workers()) fail(17);
    if (!bare_s3_restart_workers(bootp)) fail(18);

    /* If static arena is below 4 GiB, test authentic RSDP -> RSDT -> MADT parsing & checksum rejection */
    uintptr_t base = (uintptr_t)g_acpi_arena;
    if (base >= 0x400 && (uint64_t)base + sizeof(g_acpi_arena) <= UINT32_MAX) {
        memset(g_acpi_arena, 0, sizeof(g_acpi_arena));
        uint8_t *rsdp = g_acpi_arena + 0;
        uint8_t *rsdt = g_acpi_arena + 64;
        uint8_t *madt = g_acpi_arena + 128;

        /* MADT (44 bytes) */
        memcpy(madt, "APIC", 4);
        uint32_t madt_len = 44;
        memcpy(madt + 4, &madt_len, 4);
        acpi_fix_checksum(madt, madt_len, 9);

        /* RSDT (40 bytes = 36 header + 1 entry) */
        memcpy(rsdt, "RSDT", 4);
        uint32_t rsdt_len = 40;
        memcpy(rsdt + 4, &rsdt_len, 4);
        uint32_t madt_addr = (uint32_t)(uintptr_t)madt;
        memcpy(rsdt + 36, &madt_addr, 4);
        acpi_fix_checksum(rsdt, rsdt_len, 9);

        /* RSDP v1 (20 bytes) */
        memcpy(rsdp, "RSD PTR ", 8);
        uint32_t rsdt_addr = (uint32_t)(uintptr_t)rsdt;
        memcpy(rsdp + 16, &rsdt_addr, 4);
        acpi_fix_checksum(rsdp, 20, 8);

        bootp->firmware = BARE_UEFI;
        bootp->rsdp = (uint64_t)(uintptr_t)rsdp;
        bootp->range_count = 1;
        bootp->ranges[0].kind = BARE_RESERVED;
        bootp->ranges[0].span.base = (uint64_t)base;
        bootp->ranges[0].span.size = sizeof(g_acpi_arena);

        if (bare_acpi_table(bootp, "APIC") != madt) fail(20);
        if (bare_acpi_table(bootp, "FACP") != NULL) fail(21);

        /* Corrupt MADT checksum -> must reject */
        madt[10] ^= 1u;
        if (bare_acpi_table(bootp, "APIC") != NULL) fail(22);
        madt[10] ^= 1u;

        /* Corrupt RSDP checksum -> must reject */
        rsdp[8] ^= 1u;
        if (bare_acpi_table(bootp, "APIC") != NULL) fail(23);
        rsdp[8] ^= 1u;

        /* Unmapped (BARE_MMIO) range -> must reject */
        bootp->ranges[0].kind = BARE_MMIO;
        if (bare_acpi_table(bootp, "APIC") != NULL) fail(24);
    }
}

#if defined(__x86_64__)
static void test_vmx_null_safety(void)
{
    /* Previously bare_vmx_step(NULL) and bare_vmx_reset_pc(NULL) matched live_vmx.pc == NULL and crashed! */
    if (bare_vmx_step(NULL)) fail(30);
    if (bare_vmx_reset_pc(NULL)) fail(31);
    if (bare_vmx_start(NULL)) fail(32);
    if (bare_vmx_close() != NULL) fail(33);
}
#endif

void start(void)
{
    test_smp_acpi();
#if defined(__x86_64__)
    test_vmx_null_safety();
#endif
    ExitProcess(0);
}
