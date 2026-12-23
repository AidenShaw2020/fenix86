/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "laptop/suspend.h"
#include "smp.h"
#ifdef FENIX86_CLASSIC_VMX
#include "vmx_guest.h"
#endif
#include "x86.h"
#include <stdio.h>
#include <string.h>

#define APIC_BASE_MSR 0x1b
#define APIC_ENABLE (1u << 11)
#define APIC_X2 (1u << 10)
#define APIC_DEFAULT 0xfee00000u
#define AP_SIZE 4096u
#define SDT_SIZE 36u
#define MAX_TABLE_SIZE (1u << 20)

typedef struct {
    uint32_t apic, package, core, thread, core_key;
    bool known;
} Cpu;

typedef struct {
    Cpu cpu;
    unsigned state;
    void (*worker)(void);
    unsigned clock_request, clock_response;
    uint64_t clock_sample;
    bool clock_capable, parked;
} Ap;

enum { AP_WAITING, AP_ONLINE, AP_REJECTED };

typedef struct {
    uint32_t gdt_base, gdt, far32, start32, far64, start64, root, stack, entry, slot, segment;
} TrampolineOffsets;

extern const uint8_t bare_ap_begin[], bare_ap_end[];
extern const TrampolineOffsets bare_ap_offsets;

static Cpu bsp;
static bool have_smp;
static volatile uint32_t *lapic;
static bool x2apic;
static uint32_t enabled_ids[256];
static unsigned enabled_count, advertised_count;
static Ap helpers[BARE_AP_PAGES];
static _Alignas(16) uint8_t stacks[BARE_AP_PAGES][32768];
static unsigned helper_count;
static uintptr_t trampoline_base;
static Ap *late_audio_core;
static bool suspend_requested;
static uint64_t suspend_apic_base;

bool bare_s3_park_requested(void)
{
    return __atomic_load_n(&suspend_requested, __ATOMIC_ACQUIRE);
}

static uint32_t get32(const void *address)
{
    uint32_t value;
    memcpy(&value, address, sizeof(value));
    return value;
}

static uint64_t get64(const void *address)
{
    uint64_t value;
    memcpy(&value, address, sizeof(value));
    return value;
}

static bool valid_checksum(const uint8_t *data, size_t size)
{
    uint8_t sum = 0;
    for (size_t i = 0; i < size; ++i)
        sum += data[i];
    return !sum;
}

static bool mapped(const BareBoot *boot, uint64_t address, size_t size)
{
    if (address < 0x400 || address > UINT32_MAX || size > UINT32_MAX - address)
        return false;
    for (unsigned i = 0; i < boot->range_count; ++i) {
        const BareRange *range = &boot->ranges[i];
        if (range->kind != BARE_MMIO && address >= range->span.base) {
            uint64_t offset = address - range->span.base;
            if (offset <= range->span.size && size <= range->span.size - offset)
                return true;
        }
    }
    return false;
}

static const uint8_t *sdt(const BareBoot *boot, uint64_t address, const char *signature)
{
    if (!mapped(boot, address, SDT_SIZE))
        return NULL;
    const uint8_t *table = (const void *)(uintptr_t)address;
    size_t length = get32(table + 4);
    if (memcmp(table, signature, 4) || length < SDT_SIZE || length > MAX_TABLE_SIZE ||
        !mapped(boot, address, length) || !valid_checksum(table, length))
        return NULL;
    return table;
}

const uint8_t *bare_acpi_table(const BareBoot *boot, const char *signature)
{
    if (!boot || !signature || !boot->rsdp || boot->rsdp >= UINT32_MAX - 36)
        return NULL;
    /* BIOS has already checked the signature and the v1 checksum. */
    if (boot->firmware != BARE_BIOS && !mapped(boot, boot->rsdp, 20))
        return NULL;
    const uint8_t *root = (const void *)(uintptr_t)boot->rsdp;
    if (memcmp(root, "RSD PTR ", 8) || !valid_checksum(root, 20))
        return NULL;
    for (size_t step = 8; step >= 4; step -= 4) {
        uint64_t address;
        if (step == 8) {
            if (root[15] < 2 || !mapped(boot, boot->rsdp, 36) ||
                get32(root + 20) != 36 || !valid_checksum(root, 36))
                continue;
            address = get64(root + 24);
        } else {
            address = get32(root + 16);
        }
        const uint8_t *table = sdt(boot, address, step == 8 ? "XSDT" : "RSDT");
        if (!table)
            continue;
        size_t length = get32(table + 4);
        for (size_t offset = SDT_SIZE; offset + step <= length; offset += step) {
            uint64_t child = step == 8 ? get64(table + offset) : get32(table + offset);
            const uint8_t *candidate = sdt(boot, child, signature);
            if (candidate)
                return candidate;
        }
    }
    return NULL;
}

static bool apic_can_route(uint32_t id)
{
    /* An all-ones physical destination broadcasts in either APIC mode. */
    return id < (x2apic ? UINT32_MAX : UINT8_MAX);
}

static void add_cpu(uint32_t id, uint32_t flags)
{
    ++advertised_count;
    if (!(flags & 1) || id == bsp.apic || !apic_can_route(id) ||
        enabled_count == sizeof(enabled_ids) / sizeof(enabled_ids[0]))
        return;
    for (unsigned i = 0; i < enabled_count; ++i) {
        if (enabled_ids[i] == id)
            return;
    }
    enabled_ids[enabled_count++] = id;
}

static void enumerate_cpus(const uint8_t *madt)
{
    size_t length = get32(madt + 4);
    for (size_t offset = 44; offset + 2 <= length;) {
        const uint8_t *entry = madt + offset;
        unsigned size = entry[1];
        if (size < 2 || size > length - offset)
            break;
        if (entry[0] == 0 && size >= 8)
            add_cpu(entry[3], get32(entry + 4));
        else if (entry[0] == 9 && size >= 16)
            add_cpu(get32(entry + 4), get32(entry + 8));
        offset += size;
    }
}

static unsigned shift_for(unsigned count)
{
    unsigned shift = 0;
    while (count > 1) {
        count = (count + 1) >> 1;
        ++shift;
    }
    return shift;
}

static uint32_t low_mask(unsigned bits)
{
    return bits >= 32 ? UINT32_MAX : ((uint32_t)1 << bits) - 1;
}

static Cpu topology(void)
{
    uint32_t regs[4], first[4];
    cpuid(0, 0, regs);
    uint32_t max = regs[0];
    bool amd = regs[1] == 0x68747541 && regs[3] == 0x69746e65 && regs[2] == 0x444d4163;
    cpuid(1, 0, first);
    Cpu cpu = {.apic = first[1] >> 24};
    unsigned thread_shift = 0, package_shift = 0;

    for (unsigned i = 0; i < 2 && !cpu.known; ++i) {
        unsigned leaf = i == 0 ? 0x1f : 0xb;
        if (max < leaf)
            continue;
        for (unsigned sub = 0; sub < 12; ++sub) {
            cpuid(leaf, sub, regs);
            unsigned type = (regs[2] >> 8) & 255;
            if (!type || !(regs[1] & 0xffff))
                break;
            cpu.apic = regs[3];
            package_shift = regs[0] & 31;
            if (type == 1)
                thread_shift = package_shift;
            cpu.known = true;
        }
    }
    if (!cpu.known && amd) {
        cpuid(0x80000000, 0, regs);
        if (regs[0] >= 0x8000001e) {
            cpuid(0x8000001e, 0, regs);
            cpu.apic = regs[0];
            thread_shift = shift_for(((regs[1] >> 8) & 255) + 1);
            cpuid(0x80000008, 0, regs);
            package_shift = (regs[2] >> 12) & 15;
            if (!package_shift)
                package_shift = shift_for((regs[2] & 255) + 1);
            cpu.known = true;
        }
    }
    if (!cpu.known && !(first[3] & (1u << 28)))
        cpu.known = true;
    if (!cpu.known && !amd && max >= 4) {
        cpuid(4, 0, regs);
        unsigned logical = (first[1] >> 16) & 255;
        unsigned cores = (regs[0] >> 26) + 1;
        if ((regs[0] & 31) && logical >= cores && logical % cores == 0) {
            thread_shift = shift_for(logical / cores);
            package_shift = shift_for(logical);
            cpu.known = true;
        }
    }

    if (cpu.known && package_shift >= thread_shift) {
        cpu.thread = cpu.apic & low_mask(thread_shift);
        cpu.core_key = cpu.apic >> thread_shift;
        cpu.core = cpu.core_key & low_mask(package_shift - thread_shift);
        cpu.package = cpu.apic >> package_shift;
    } else {
        cpu.known = false;
    }
    return cpu;
}

static bool invariant_tsc(void)
{
    uint32_t regs[4];
    cpuid(1, 0, regs);
    if (!(regs[3] & (1u << 4)))
        return false;
    cpuid(0x80000000, 0, regs);
    if (regs[0] < 0x80000007)
        return false;
    cpuid(0x80000007, 0, regs);
    return (regs[3] & (1u << 8)) != 0;
}

static void serialize_cpu(void)
{
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                             : "a"(0u), "c"(0u) : "memory");
}

static bool intel_lfence(void)
{
    uint32_t regs[4];
    cpuid(0, 0, regs);
    if (regs[1] != 0x756e6547 || regs[3] != 0x49656e69 || regs[2] != 0x6c65746e)
        return false;
    cpuid(1, 0, regs);
    return (regs[3] & (1u << 26)) != 0;
}

static uint64_t ordered_tsc(bool fence)
{
    uint32_t low, high;
    if (fence) {
        __asm__ volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) :: "memory");
    } else {
        serialize_cpu();
        __asm__ volatile("rdtsc" : "=a"(low), "=d"(high) :: "memory");
        serialize_cpu();
    }
    return (uint64_t)high << 32 | low;
}

static bool clock_matches(Ap *ap, uint32_t limit, bool fence)
{
    if (!ap)
        return true;
    if (!ap->clock_capable) {
        bare_serial("Fenix86: shared clock AP lacks invariant TSC\n");
        return false;
    }
    unsigned accepted = 0, timeouts = 0;
    uint64_t shortest = UINT64_MAX;
    for (unsigned probe = 1; probe <= 8; ++probe) {
        const uint64_t before = ordered_tsc(fence);
        __atomic_store_n(&ap->clock_request, probe, __ATOMIC_RELEASE);
        unsigned wait = 0;
        while (__atomic_load_n(&ap->clock_response, __ATOMIC_ACQUIRE) != probe &&
               wait < 65536) {
            ++wait;
            cpu_pause();
        }
        if (__atomic_load_n(&ap->clock_response, __ATOMIC_ACQUIRE) != probe) {
            /* A delayed AP may miss this request or answer after the next
             * one is published. Only a matching response can qualify. */
            ++timeouts;
            continue;
        }
        const uint64_t after = ordered_tsc(fence);
        const uint64_t remote = ap->clock_sample;
        if (after < before || (remote < before && before - remote > limit) ||
            (remote > after && remote - after > limit)) {
            bare_serial("Fenix86: shared clock AP has an unmatched timestamp\n");
            return false;
        }
        if (after - before < shortest)
            shortest = after - before;
        /* A remote sample between these two reads bounds clock skew by the bracket. */
        if (after - before <= limit && remote >= before && remote <= after)
            ++accepted;
    }
    if (timeouts)
        printf("Fenix86: shared clock AP response timeouts %u on APIC %u\n", timeouts, ap->cpu.apic);
    bare_serial("Fenix86: shared clock accepted probes, shortest, max ticks ");
    bare_serial_hex(accepted);
    bare_serial(" / ");
    bare_serial_hex(shortest);
    bare_serial(" / ");
    bare_serial_hex(limit);
    bare_serial("\n");
    return accepted >= 2;
}

static _Noreturn void ap_entry(void *context)
{
    bare_scanout_cache_init();
    Ap *ap = context;
    bare_load_idt();
    Cpu cpu = topology();
    if (cpu.apic != ap->cpu.apic)
        bare_halt();
    ap->cpu = cpu;
    ap->clock_capable = invariant_tsc();
    unsigned expected = AP_WAITING;
    if (!__atomic_compare_exchange_n(&ap->state, &expected, AP_ONLINE, false,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        bare_halt();
    const bool fence = intel_lfence();
    unsigned answered = 0;
    for (;;) {
        const unsigned request = __atomic_load_n(&ap->clock_request, __ATOMIC_ACQUIRE);
        if (request != answered && ap->clock_capable) {
            ap->clock_sample = ordered_tsc(fence);
            __atomic_store_n(&ap->clock_response, request, __ATOMIC_RELEASE);
            answered = request;
        }
        void (*worker)(void) = __atomic_load_n(&ap->worker, __ATOMIC_ACQUIRE);
        if (bare_s3_park_requested()) {
            __atomic_store_n(&ap->parked, true, __ATOMIC_RELEASE);
            while (bare_s3_park_requested())
                cpu_pause();
            __atomic_store_n(&ap->parked, false, __ATOMIC_RELEASE);
            continue;
        }
        if (worker) {
            worker();
            continue;
        }
        cpu_pause();
    }
}

static void delay(uint32_t us)
{
    uint64_t until = bare_time_us() + us;
    while (bare_time_us() < until)
        cpu_pause();
}

static bool icr(uint32_t id, uint32_t command)
{
    if (!apic_can_route(id))
        return false;
    if (x2apic) {
        wrmsr(0x830, (uint64_t)id << 32 | command);
        return true;
    }
    lapic[0x310 / 4] = id << 24;
    lapic[0x300 / 4] = command;
    uint64_t until = bare_time_us() + 10000;
    do {
        if (!(lapic[0x300 / 4] & (1u << 12)))
            return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static void patch(void *page, unsigned offset, uint64_t value, size_t bytes)
{
    memcpy((uint8_t *)page + offset, &value, bytes);
}

bool bare_prepare_trampoline(uintptr_t page, uintptr_t stack, void (*entry)(void *), void *context)
{
    const TrampolineOffsets *o = &bare_ap_offsets;
    const size_t size = (uintptr_t)bare_ap_end - (uintptr_t)bare_ap_begin;
    const uintptr_t root = sizeof(uintptr_t) == 8 ? bare_page_root() & ~(uintptr_t)4095 : 0;
    if (!entry || page < 0x10000 || page > 0x100000 - AP_SIZE || (page & (AP_SIZE - 1)) ||
        size > AP_SIZE || root > UINT32_MAX)
        return false;

    void *code = (void *)page;
    memcpy(code, bare_ap_begin, size);
    patch(code, o->segment, page >> 4, 2);
    patch(code, o->gdt_base, page + o->gdt, 4);
    patch(code, o->far32, page + o->start32, 4);
    patch(code, o->far64, page + o->start64, 4);
    patch(code, o->root, root, 4);
    patch(code, o->stack, stack, 8);
    patch(code, o->entry, (uintptr_t)entry, 8);
    patch(code, o->slot, (uintptr_t)context, 8);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
}

static bool wake(Ap *ap, unsigned index, uintptr_t page)
{
    if (!bare_prepare_trampoline(page, (uintptr_t)(stacks[index] + sizeof(stacks[0])), ap_entry, ap))
        return false;

    uint32_t id = ap->cpu.apic;
    if (!icr(id, 0xc500))
        return false;
    delay(10000);
    if (!x2apic && !icr(id, 0x8500))
        return false;
    uint32_t sipi = 0x4600 | ((uint32_t)page >> 12);
    if (!icr(id, sipi))
        return false;
    delay(200);
    if (__atomic_load_n(&ap->state, __ATOMIC_ACQUIRE) != AP_ONLINE && !icr(id, sipi))
        return false;
    uint64_t until = bare_time_us() + 100000;
    do {
        if (__atomic_load_n(&ap->state, __ATOMIC_ACQUIRE) == AP_ONLINE)
            return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static bool start_ap(Ap *ap, unsigned index)
{
    if (wake(ap, index, trampoline_base + index * AP_SIZE))
        return true;
    unsigned expected = AP_WAITING;
    return !__atomic_compare_exchange_n(&ap->state, &expected, AP_REJECTED, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && expected == AP_ONLINE;
}

static void report_cpu(const Cpu *cpu, const char *state)
{
    printf("Fenix86: CPU apic %u %s", cpu->apic, state);
    if (cpu->known)
        printf(" package %u core %u thread %u", cpu->package, cpu->core, cpu->thread);
    else
        printf(" topology unknown");
    printf("\n");
}

void bare_smp_init(const BareBoot *boot)
{
    uint32_t first[4];
    cpuid(1, 0, first);
    bsp = topology();
    report_cpu(&bsp, "BSP");

    const uint8_t *madt = bare_acpi_table(boot, "APIC");
    if (!madt || get32(madt + 4) < 44 || !(first[3] & (1u << 9)) || !(first[3] & (1u << 5)))
        return;
    uint64_t apic_base = rdmsr(APIC_BASE_MSR);
    x2apic = (apic_base & APIC_X2) != 0;
    enumerate_cpus(madt);
    printf("Fenix86: ACPI CPUs %u, enabled helpers %u\n", advertised_count, enabled_count);
    if (!enabled_count || !boot->ap_pages.size)
        return;

    if (!(apic_base & APIC_ENABLE))
        return;
    if (!x2apic) {
        if ((apic_base & ~(uint64_t)4095) != APIC_DEFAULT)
            return;
        lapic = (void *)(uintptr_t)APIC_DEFAULT;
    }

    unsigned limit = (unsigned)(boot->ap_pages.size / AP_SIZE);
    if (limit > BARE_AP_PAGES)
        limit = BARE_AP_PAGES;
    if (limit > enabled_count)
        limit = enabled_count;
    helper_count = limit;
    trampoline_base = (uintptr_t)boot->ap_pages.base;
    for (unsigned i = 0; i < limit; ++i) {
        Ap *ap = &helpers[i];
        ap->cpu.apic = enabled_ids[i];
        if (!start_ap(ap, i)) {
            printf("Fenix86: CPU apic %u start timed out\n", enabled_ids[i]);
            continue;
        }
        have_smp = true;
        report_cpu(&ap->cpu, "online");
    }
}

static Ap *find_worker_core(const Ap *other)
{
    for (unsigned i = 0; i < helper_count; ++i) {
        Ap *ap = &helpers[i];
        if (__atomic_load_n(&ap->state, __ATOMIC_ACQUIRE) == AP_ONLINE && bsp.known &&
            ap->cpu.known && ap->cpu.core_key != bsp.core_key &&
            (!other || ap->cpu.core_key != other->cpu.core_key))
            return ap;
    }
    return NULL;
}

static Ap *find_display_sibling(void)
{
    if (!bsp.known)
        return NULL;
    for (unsigned i = 0; i < helper_count; ++i) {
        Ap *ap = &helpers[i];
        if (__atomic_load_n(&ap->state, __ATOMIC_ACQUIRE) == AP_ONLINE &&
            ap->cpu.known && ap->cpu.core_key == bsp.core_key &&
            ap->cpu.thread != bsp.thread)
            return ap;
    }
    return NULL;
}

static void qualify_worker_clock(Ap *const *workers, unsigned count)
{
    const uint32_t limit = bare_timer_sync_limit();
    if (!count || !limit)
        return;
    if (!invariant_tsc()) {
        bare_serial("Fenix86: shared clock BSP lacks invariant TSC\n");
        bare_timer_before_workers();
        return;
    }
    const bool fence = intel_lfence();
    for (unsigned i = 0; i < count; ++i) {
        if (!clock_matches(workers[i], limit, fence)) {
            bare_timer_before_workers();
            return;
        }
    }
    bare_timer_enable_shared(limit);
}

unsigned bare_smp_workers(void (*audio_worker)(void), void (*display_worker)(void),
                          bool allow_smt_display, void (*render_worker)(void), BareRenderPool *pool)
{
    Ap *audio = audio_worker ? find_worker_core(NULL) : NULL;
    Ap *display = display_worker ? find_worker_core(audio) : NULL;
    /* On a two-core host a dedicated audio thread can occupy the only
     * other physical core. Keep scanout out of the guest timer loop if
     * the BSP has a verified online sibling. A single physical core
     * still requires the explicit shared-display option. */
    if (display_worker && !display && (allow_smt_display || audio))
        display = find_display_sibling();
#ifdef FENIX86_CLASSIC_VMX
    /* On pre-EPT dual cores, keep scanout off the guest execution core.
     * The BSP already pumps audio when no audio worker is assigned. */
    if (display_worker && !display && audio && bare_vmx_classic_active()) {
        display = audio;
        audio = NULL;
    }
#endif
    late_audio_core = audio_worker ? NULL : find_worker_core(display);
    /* Leave audio, including a possible late USB handoff, and scanout
     * on their preferred cores. Never borrow an SMT sibling for draws. */
    Ap *render[BARE_RENDER_HELPERS] = {0};
    unsigned selected = 0;
    if (pool) pool->assigned = 0;
    if ((render_worker || pool) && display && bsp.known) {
        for (unsigned i = 0; i < helper_count; ++i) {
            Ap *ap = &helpers[i];
            if (__atomic_load_n(&ap->state, __ATOMIC_ACQUIRE) != AP_ONLINE || !ap->cpu.known)
                continue;
            unsigned key = ap->cpu.core_key;
            if (key == bsp.core_key || key == display->cpu.core_key ||
                (audio && key == audio->cpu.core_key) ||
                (late_audio_core && key == late_audio_core->cpu.core_key))
                continue;
            unsigned slot = 0;
            while (slot < selected && render[slot]->cpu.core_key != key)
                ++slot;
            if (slot != selected) continue;
            render[selected++] = ap;
            if (!pool || selected == BARE_RENDER_HELPERS) break;
        }
    }
    if (audio || display) {
        Ap *clock_workers[2 + BARE_RENDER_HELPERS] = {audio, display};
        for (unsigned i = 0; i < selected; ++i)
            clock_workers[2 + i] = render[i];
        qualify_worker_clock(clock_workers, sizeof(clock_workers) / sizeof(*clock_workers));
    }
    unsigned assigned = 0;
    for (unsigned i = 0; i < helper_count; ++i) {
        Ap *ap = &helpers[i];
        if (__atomic_load_n(&ap->state, __ATOMIC_ACQUIRE) != AP_ONLINE)
            continue;
        unsigned slot = 0;
        while (slot < selected && ap != render[slot])
            ++slot;
        if (ap == audio) {
            printf("Fenix86: audio output on APIC %u\n", ap->cpu.apic);
            __atomic_store_n(&ap->worker, audio_worker, __ATOMIC_RELEASE);
            assigned |= BARE_WORKER_AUDIO;
        } else if (ap == display) {
            if (ap->cpu.core_key == bsp.core_key)
                printf("Fenix86: display on SMT sibling APIC %u\n", ap->cpu.apic);
            else {
                printf("Fenix86: display on APIC %u\n", ap->cpu.apic);
                assigned |= BARE_WORKER_DISPLAY_PHYSICAL;
            }
            __atomic_store_n(&ap->worker, display_worker, __ATOMIC_RELEASE);
            assigned |= BARE_WORKER_DISPLAY;
        } else if (slot < selected && bare_timer_fast()) {
            printf("Fenix86: render worker on APIC %u\n", ap->cpu.apic);
            void (*poll)(void) = pool ? pool->poll[slot] : render_worker;
            __atomic_store_n(&ap->worker, poll, __ATOMIC_RELEASE);
            if (pool) ++pool->assigned;
            if (!pool) assigned |= BARE_WORKER_RENDER;
        } else {
            printf("Fenix86: APIC %u parked\n", ap->cpu.apic);
            __atomic_store_n(&ap->worker, bare_halt, __ATOMIC_RELEASE);
        }
    }
    if (audio_worker && !audio)
        printf("Fenix86: audio output on BSP\n");
    if (!display)
        printf("Fenix86: display on BSP\n");
    return assigned;
}

bool bare_smp_start_late_audio(void (*worker)(void))
{
    if (!worker)
        return false;
    Ap *ap = late_audio_core;
    late_audio_core = NULL;
    if (!ap)
        return false;

    const unsigned index = (unsigned)(ap - helpers);
    /* The spare was parked with interrupts disabled. Restart only its APIC
     * ID through its reserved trampoline, then publish the worker. */
    __atomic_store_n(&ap->clock_request, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ap->clock_response, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ap->worker, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&ap->state, AP_WAITING, __ATOMIC_RELEASE);
    if (!start_ap(ap, index)) {
        __atomic_store_n(&ap->worker, bare_halt, __ATOMIC_RELEASE);
        bare_serial("Fenix86: late audio AP startup failed, using BSP\n");
        return false;
    }

    /* The audio worker reads DMA positions only. It needs no shared host
     * clock and does not change the clock already in use by display. */
    printf("Fenix86: late audio output on APIC %u\n", ap->cpu.apic);
    __atomic_store_n(&ap->worker, worker, __ATOMIC_RELEASE);
    return true;
}

unsigned bare_cpu_slot(void)
{
    if (!have_smp)
        return 0;
    uint32_t id = topology().apic;
    if (id == bsp.apic)
        return 0;
    for (unsigned i = 0; i < helper_count; ++i) {
        if (enabled_ids[i] == id)
            return i + 1;
    }
    return 0;
}

bool bare_s3_park_workers(void)
{
    if (!helper_count)
        return true;
    suspend_apic_base = rdmsr(APIC_BASE_MSR);
    __atomic_store_n(&suspend_requested, true, __ATOMIC_RELEASE);
    const uint64_t start = bare_time_us();
    do {
        unsigned waiting = 0;
        for (unsigned i = 0; i < helper_count; ++i) {
            Ap *ap = &helpers[i];
            if (__atomic_load_n(&ap->state, __ATOMIC_ACQUIRE) != AP_ONLINE)
                continue;
            void (*worker)(void) = __atomic_load_n(&ap->worker, __ATOMIC_ACQUIRE);
            if (worker && worker != bare_halt && !__atomic_load_n(&ap->parked, __ATOMIC_ACQUIRE))
                ++waiting;
        }
        if (!waiting) {
            bare_serial("Fenix86: S3 ap quiesced\n");
            return true;
        }
        cpu_pause();
    } while (bare_time_us() - start < 250000);
    __atomic_store_n(&suspend_requested, false, __ATOMIC_RELEASE);
    return false;
}

bool bare_s3_restart_workers(const BareBoot *boot)
{
    if (!helper_count) {
        bare_timer_retry_without_audio_after_s3(boot);
        return true;
    }
    if (rdmsr(APIC_BASE_MSR) != suspend_apic_base)
        return false;

    void (*saved_workers[BARE_AP_PAGES])(void) = {0};
    Ap *clock_workers[BARE_AP_PAGES];
    unsigned clock_worker_count = 0;
    bool complete = true;
    for (unsigned i = 0; i < helper_count; ++i) {
        Ap *ap = &helpers[i];
        if (__atomic_load_n(&ap->state, __ATOMIC_ACQUIRE) != AP_ONLINE)
            continue;
        saved_workers[i] = __atomic_load_n(&ap->worker, __ATOMIC_ACQUIRE);
        __atomic_store_n(&ap->worker, NULL, __ATOMIC_RELEASE);
        __atomic_store_n(&ap->clock_request, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&ap->clock_response, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&ap->parked, false, __ATOMIC_RELAXED);
        __atomic_store_n(&ap->state, AP_WAITING, __ATOMIC_RELEASE);
        if (!start_ap(ap, i)) {
            complete = false;
            if (ap == late_audio_core)
                late_audio_core = NULL;
            continue;
        }
        report_cpu(&ap->cpu, "S3 restarted");
        if (saved_workers[i] && saved_workers[i] != bare_halt)
            clock_workers[clock_worker_count++] = ap;
    }
    if (!complete)
        return false;

    /* A parked AP does not answer timestamp requests. Free it to probe
       while its worker pointer is still NULL. */
    __atomic_store_n(&suspend_requested, false, __ATOMIC_RELEASE);
    if (bare_timer_retry_without_audio_after_s3(boot))
        qualify_worker_clock(clock_workers, clock_worker_count);
    for (unsigned i = 0; i < helper_count; ++i)
        if (saved_workers[i])
            __atomic_store_n(&helpers[i].worker, saved_workers[i], __ATOMIC_RELEASE);
    return true;
}

void bare_s3_unpark_workers(void)
{
    __atomic_store_n(&suspend_requested, false, __ATOMIC_RELEASE);
}
