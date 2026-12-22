/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include "payload.h"
#include "x86.h"
#include <string.h>

enum {
    PIT_COUNTER2 = 0x42, PIT_COMMAND = 0x43, PIT_GATE = 0x61,
    PIT_US_Q16 = 54925,
    PM_HZ = 3579545, PM_CHECK_US = 10000, PM_CHECK_CALLS = 262144,
    PM_MAX_SKEW_US = 2000, PM_BAD_SAMPLES = 3,
    PM_MAX_SAMPLE_US = 1500000, PM_MAX_RECOVERABLE_US = 2000000,
    TSC_MAX_SYNC_SKEW_US = 24
};

static bool clock_lock;
static uint16_t pit_previous;
static uint32_t pit_fraction;
static uint64_t pit_us;

static uint16_t pm_port;
static uint32_t pm_mask, pm_previous, pm_fraction;
static uint64_t pm_us;
static bool pm_qualified;
static unsigned pm_stalled;
static uint32_t tsc_us_q24;
static uint64_t tsc_start, tsc_previous, tsc_limit, tsc_start_us, clock_us;
static unsigned tsc_samples, pm_bad_samples;
static uint32_t shared_skew_ticks;
static int pm_bad_direction;
static bool startup_tsc_failed, resume_tsc_candidate;

static uint32_t acpi_u32(const uint8_t *address)
{
    uint32_t value;
    memcpy(&value, address, sizeof(value));
    return value;
}

static uint16_t acpi_pm_port(const BareBoot *boot)
{
    const uint8_t *fadt = bare_acpi_table(boot, "FACP");
    if (!fadt || acpi_u32(fadt + 4) < 116 || fadt[91] != 4)
        return 0;
    const uint32_t flags = acpi_u32(fadt + 112);
    if (flags & (1u << 20)) /* Hardware-reduced ACPI has no fixed timer. */
        return 0;

    pm_mask = flags & (1u << 8) ? UINT32_MAX : 0x00ffffffu;
    uint32_t port = acpi_u32(fadt + 76);
    if (acpi_u32(fadt + 4) >= 220) {
        const uint8_t *gas = fadt + 208;
        const uint32_t low = acpi_u32(gas + 4);
        const uint32_t high = acpi_u32(gas + 8);
        if (low || high) {
            /* Support the System I/O GAS with a 32-bit access. */
            if (gas[0] != 1 || (gas[1] != 24 && gas[1] != 32) || gas[2] ||
                (gas[3] && gas[3] != 3) || high)
                return 0;
            port = low;
        }
    }
    return port && port <= UINT16_MAX - 3 ? (uint16_t)port : 0;
}

static uint16_t pit_count(void)
{
    out8(PIT_COMMAND, 0x80);
    uint8_t low = in8(PIT_COUNTER2);
    return low | (uint16_t)in8(PIT_COUNTER2) << 8;
}

static void pit_advance(uint16_t now)
{
    uint16_t elapsed = (uint16_t)(pit_previous - now);
    pit_previous = now;
    uint32_t scaled = elapsed * (uint32_t)PIT_US_Q16 + pit_fraction;
    pit_fraction = scaled & 0xffffu;
    pit_us += scaled >> 16;
}

static uint32_t pm_count(void)
{
    return in32(pm_port) & pm_mask;
}

static uint64_t read_tsc(void)
{
    uint32_t low, high;
    __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static void try_tsc(const BareBoot *boot)
{
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    if (!(cpu[3] & (1u << 4))) {
        bare_serial("Fenix86: TSC unavailable\n");
        return;
    }

    pm_qualified = false;
    pm_port = acpi_pm_port(boot);
    if (!pm_port) {
        bare_serial("Fenix86: ACPI PM timer unavailable\n");
        return;
    }

    /* PIT channel 2 can occasionally count backwards across a latched
     * read. Its unsigned delta then looks like nearly 55 ms even within
     * a single millisecond. Never use that delta to calibrate the CPU. */
    const uint32_t pm_first = pm_count();
    const uint64_t first = read_tsc();
    uint32_t pm_ticks = 0, samples = 0;
    for (unsigned i = 0; i < 400000 && pm_ticks < PM_HZ / 60; ++i) {
        const uint32_t delta = (pm_count() - pm_first) & pm_mask;
        if (delta < pm_ticks || delta >= PM_HZ / 10)
            break;
        if (delta != pm_ticks) ++samples;
        pm_ticks = delta;
    }
    const uint64_t last = read_tsc();
    pit_previous = pit_count();
    pit_fraction = 0;
    pm_previous = pm_count();
    pm_fraction = pm_stalled = 0;
    pm_qualified = samples >= 16 && pm_ticks >= PM_HZ / 60;
    if (!pm_qualified) {
        startup_tsc_failed = true;
        bare_serial("Fenix86: ACPI PM calibration interval out of range\n");
        return;
    }
    const uint64_t duration = (uint64_t)pm_ticks * 1000000 / PM_HZ;
    pit_us += duration;
    const uint64_t ticks = last - first;
    if (last <= first || ticks < duration * 100 || ticks > duration * 12000) {
        startup_tsc_failed = true;
        bare_serial("Fenix86: TSC calibration rate out of range\n");
        return;
    }

    tsc_us_q24 = (uint32_t)((duration << 24) / ticks);
    tsc_limit = ticks * 60;
    tsc_start = read_tsc();
    tsc_previous = tsc_start;
    tsc_start_us = pit_us;
    pm_us = pit_us;
    clock_us = pit_us;
    bare_serial("Fenix86: guarded TSC uses ACPI PM reference\n");
}

static void start_pit(void)
{
    uint8_t gate = in8(PIT_GATE) & (uint8_t)~3u;
    out8(PIT_GATE, gate);
    out8(PIT_COMMAND, 0xb4); /* Channel 2, low/high, rate generator. */
    out8(PIT_COUNTER2, 0);
    out8(PIT_COUNTER2, 0);
    out8(PIT_GATE, gate | 1);
    pit_previous = pit_count();
}

void bare_timer_init(const BareBoot *boot)
{
    start_pit();
    if (boot && (boot->flags & BARE_FAST_HOST_TIMING))
        try_tsc(boot);
    else
        bare_serial("Fenix86: host timer uses PIT by configuration\n");
}

/* APs are still stopped. The saved clock epoch excludes the time asleep. */
void bare_timer_after_s3(void)
{
    resume_tsc_candidate = bare_timer_fast();
    if (clock_us > pit_us)
        pit_us = clock_us;
    __atomic_store_n(&tsc_us_q24, 0, __ATOMIC_RELAXED);
    shared_skew_ticks = 0;
    pit_fraction = 0;
    start_pit();
    pm_qualified = false;
    bare_serial("Fenix86: host clock rebased to PIT after S3\n");
}

/* The caller holds clock_lock or has yet to release the AP workers. */
static uint64_t switch_to_reference(void)
{
    __atomic_store_n(&tsc_us_q24, 0, __ATOMIC_RELAXED);
    /* The PIT may have wrapped while idle. Start a new measured interval. */
    pit_previous = pit_count();
    pit_fraction = 0;
    if (pm_qualified) {
        pm_previous = pm_count();
        pm_fraction = pm_stalled = 0;
    }
    pit_us = clock_us;
    return pit_us;
}

void bare_timer_before_workers(void)
{
    if (bare_timer_fast()) {
        switch_to_reference();
        bare_serial(pm_qualified ? "Fenix86: host timer uses ACPI PM with AP workers\n" :
                                   "Fenix86: host timer uses PIT with AP workers\n");
    }
}

bool bare_timer_fast(void)
{
    return __atomic_load_n(&tsc_us_q24, __ATOMIC_RELAXED) != 0;
}

uint32_t bare_timer_sync_limit(void)
{
    const uint32_t scale = __atomic_load_n(&tsc_us_q24, __ATOMIC_RELAXED);
    return scale ? ((uint32_t)TSC_MAX_SYNC_SKEW_US << 24) / scale : 0;
}

void bare_timer_enable_shared(uint32_t limit)
{
    shared_skew_ticks = limit;
    bare_serial("Fenix86: guarded TSC shared by AP workers\n");
}

static uint64_t tsc_failure(const char *reason)
{
    startup_tsc_failed = true;
    const uint64_t result = switch_to_reference();
    bare_serial(pm_qualified ? "Fenix86: guarded TSC fell back to ACPI PM\n" :
                               "Fenix86: guarded TSC fell back to PIT\n");
    bare_serial(reason);
    return result;
}

static uint64_t tsc_reference_failure(const char *reason, uint32_t elapsed, uint32_t reference)
{
    const uint64_t result = tsc_failure(reason);
    bare_serial("Fenix86: TSC and ACPI PM measured microseconds (hex) ");
    bare_serial_hex(elapsed);
    bare_serial(" / ");
    bare_serial_hex(reference);
    bare_serial("\n");
    return result;
}

static uint64_t read_fast_clock(void)
{
    uint64_t stamp = read_tsc();
    if (stamp < tsc_previous) {
        if (tsc_previous - stamp > shared_skew_ticks)
            return tsc_failure("Fenix86: TSC moved backwards beyond allowed skew\n");
        stamp = tsc_previous;
    }
    const uint64_t ticks = stamp - tsc_start;
    const bool long_gap = ticks >= tsc_limit;
    /* Bound conversion even after a counter jump. Two seconds is less
     * than half a 24-bit ACPI PM timer period. */
    if (long_gap && ticks >= tsc_limit * 3)
        return tsc_failure("Fenix86: TSC exceeded the maximum recoverable sampling interval\n");
    tsc_previous = stamp;

    const uint32_t elapsed = ((uint64_t)(uint32_t)ticks * tsc_us_q24 >> 24) +
                             (((ticks >> 32) * tsc_us_q24) << 8);
    uint64_t result = tsc_start_us + elapsed;
    /* The call bound still checks the reference when the TSC stalls. */
    if (long_gap || elapsed >= PM_CHECK_US || ++tsc_samples >= PM_CHECK_CALLS) {
        const uint32_t now = pm_count();
        const uint32_t delta = (now - pm_previous) & pm_mask;
        pm_previous = now;
        const uint64_t scaled = delta * UINT64_C(1000000) + pm_fraction;
        const uint32_t reference = scaled / PM_HZ;
        pm_fraction = (uint32_t)(scaled - (uint64_t)reference * PM_HZ);
        const uint32_t tolerance = PM_MAX_SKEW_US + reference / 50;
        int direction = elapsed > reference + tolerance ? 1 :
                        reference > elapsed + tolerance ? -1 : 0;
        const uint32_t max_reference = long_gap ? PM_MAX_RECOVERABLE_US : PM_MAX_SAMPLE_US;
        /* A long interval must be confirmed immediately by the separate
         * timer. Allow brief skew filtering only at the normal cadence. */
        if (reference >= max_reference)
            return tsc_reference_failure("Fenix86: ACPI PM sampling interval out of range\n",
                                         elapsed, reference);
        if (long_gap && direction)
            return tsc_reference_failure("Fenix86: ACPI PM did not confirm a long TSC interval\n",
                                         elapsed, reference);
        if (!direction || pm_bad_direction != direction)
            pm_bad_samples = 0;
        pm_bad_direction = direction;
        if (direction && ++pm_bad_samples >= PM_BAD_SAMPLES)
            return tsc_reference_failure("Fenix86: repeated TSC and ACPI PM disagreement\n",
                                         elapsed, reference);

        pm_us += reference;
        result = pm_us;
        tsc_start_us = pm_us;
        tsc_start = stamp;
        tsc_samples = 0;
        static bool logged_long_gap;
        if (long_gap && !logged_long_gap) {
            logged_long_gap = true;
            bare_serial("Fenix86: guarded TSC recovered a long gap against ACPI PM\n");
        }
    }
    if (result > clock_us)
        clock_us = result;
    return clock_us;
}

/* Keep the validated PM timer as the slow path, including on machines
 * whose worker cores cannot share TSC. Reject a bad PM sample before
 * publishing its time. A stopped clock must never hang a device timeout. */
static void advance_reference(void)
{
    if (!pm_qualified) {
        pit_advance(pit_count());
        return;
    }
    const uint32_t now = pm_count();
    const uint32_t delta = (now - pm_previous) & pm_mask;
    if (delta > 2 * PM_HZ || (!delta && ++pm_stalled >= 4096)) {
        pm_qualified = false;
        pit_previous = pit_count();
        pit_fraction = 0;
        bare_serial("Fenix86: ACPI PM reference lost, using PIT\n");
        return;
    }
    if (!delta) return;
    pm_stalled = 0;
    pm_previous = now;
    const uint64_t scaled = (uint64_t)delta * 1000000 + pm_fraction;
    const uint32_t elapsed = scaled / PM_HZ;
    pm_fraction = (uint32_t)(scaled - (uint64_t)elapsed * PM_HZ);
    pit_us += elapsed;
}

/* Sample PIT at least once per period (54.9 ms) when it is active. */
uint64_t bare_time_us(void)
{
    while (__atomic_test_and_set(&clock_lock, __ATOMIC_ACQUIRE))
        cpu_pause();
    uint64_t result;
    if (tsc_us_q24)
        result = read_fast_clock();
    else {
        advance_reference();
        result = pit_us;
    }
    __atomic_clear(&clock_lock, __ATOMIC_RELEASE);
    return result;
}

static bool requalify_tsc(const BareBoot *boot, uint64_t before)
{
    startup_tsc_failed = false;
    pm_fraction = tsc_samples = pm_bad_samples = 0;
    pm_bad_direction = 0;
    try_tsc(boot);
    return bare_timer_fast() && bare_time_us() >= before && bare_timer_fast();
}

/* Called only by the BSP before host workers enter the runtime. */
void bare_timer_retry_before_workers(const BareBoot *boot)
{
    if (!boot || !(boot->flags & BARE_FAST_HOST_TIMING))
        return;
    const uint64_t before = bare_time_us();
    if (startup_tsc_failed && !bare_timer_fast() && requalify_tsc(boot, before))
        bare_serial("Fenix86: startup TSC requalified before workers\n");
}

/* All AP workers are still unpublished. Audio-capable configurations
 * retain the existing device-driven retry policy. */
bool bare_timer_retry_without_audio_after_s3(const BareBoot *boot)
{
    if (!boot || !(boot->flags & BARE_FAST_HOST_TIMING) ||
        (boot->flags & (BARE_AUDIO_FLAGS | BARE_USB_AUDIO)) || !resume_tsc_candidate)
        return false;
    resume_tsc_candidate = false;
    if (!requalify_tsc(boot, bare_time_us()))
        return false;
    bare_serial("Fenix86: BSP requalified guarded TSC after S3 before publishing workers\n");
    return true;
}

/* The BSP owns the clock. Host playback has restarted and the guest can run.
 * The old TSC epoch was discarded when the machine woke. */
void bare_timer_retry_after_s3(const BareBoot *boot)
{
    if (!boot || !resume_tsc_candidate)
        return;
    resume_tsc_candidate = false;
    if (requalify_tsc(boot, bare_time_us()))
        bare_serial("Fenix86: BSP requalified guarded TSC after S3 audio reselection\n");
}
