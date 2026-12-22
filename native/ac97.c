/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "laptop/suspend.h"
#include <string.h>
#include "host_audio.h"
#include "pci_host.h"
#include "x86.h"

enum {
    PCM_OUT = 0x10, BDBAR = 0, CIV = 4, LVI = 5, STATUS = 6, CONTROL = 0x0b,
    GLOBAL_CONTROL = 0x2c, GLOBAL_STATUS = 0x30,
    DESCRIPTORS = 32, PERIODS = 4, FRAMES = BARE_AUDIO_FRAMES,
};

typedef struct {
    uint32_t address;
    uint16_t samples;
    uint16_t flags;
} Ac97Descriptor;

static BarePci suspend_ac97_device;
static uint32_t suspend_ac97_mixer, suspend_ac97_dma;
static uint16_t suspend_ac97_command;
static bool suspend_ac97_stopped;
static _Alignas(8) Ac97Descriptor descriptors[DESCRIPTORS];
static _Alignas(16) int16_t samples[PERIODS][FRAMES * 2];
static uint16_t output;
static unsigned played, last_valid;

static bool ready(uint16_t bus)
{
    uint64_t until = bare_time_us() + 100000;
    do {
        if (in32(bus + GLOBAL_STATUS) & 0x100)
            return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static bool initialize(BarePci device)
{
    if (bare_pci_read(device, 0) != 0x24158086 ||
        (uint64_t)(uintptr_t)samples + sizeof(samples) > UINT64_C(0x100000000) ||
        (uint64_t)(uintptr_t)descriptors + sizeof(descriptors) > UINT64_C(0x100000000))
        return false;
    uint32_t mixer_bar = bare_pci_read(device, 0x10);
    uint32_t dma_bar = bare_pci_read(device, 0x14);
    uint32_t mixer = mixer_bar & ~3u, dma = dma_bar & ~3u;
    if (!(mixer_bar & dma_bar & 1) || !mixer || mixer > 0xff00 || !dma || dma > 0xffc0)
        return false;

    bare_pci_enable_io_dma(device);
    uint16_t bus = (uint16_t)dma;
    out32(bus + GLOBAL_CONTROL, 2); /* Release the AC-link cold reset. */
    if (!ready(bus)) {
        bare_pci_set_command(device, (uint16_t)bare_pci_read(device, 4) & (uint16_t)~4u);
        return false;
    }
    uint16_t port = bus + PCM_OUT;
    out8(port + CONTROL, 0);
    out8(port + CONTROL, 2);
    uint64_t until = bare_time_us() + 10000;
    while (in8(port + CONTROL) & 2) {
        if (bare_time_us() >= until) {
            bare_pci_set_command(device, (uint16_t)bare_pci_read(device, 4) & (uint16_t)~4u);
            return false;
        }
        cpu_pause();
    }

    out16((uint16_t)mixer, 0);      /* Codec reset to 48 kHz. */
    out16((uint16_t)mixer + 2, 0);  /* Stereo master output. */
    out16((uint16_t)mixer + 4, 0);  /* Headphone output where present. */
    out16((uint16_t)mixer + 0x18, 0x0808); /* Unity PCM output. */
    memset(samples, 0, sizeof(samples));
    for (unsigned i = 0; i < DESCRIPTORS; ++i) {
        descriptors[i] = (Ac97Descriptor){
            .address = (uint32_t)(uintptr_t)samples[i % PERIODS],
            .samples = FRAMES * 2,
        };
    }

    played = 0;
    last_valid = PERIODS - 1;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    out32(port + BDBAR, (uint32_t)(uintptr_t)descriptors);
    out16(port + STATUS, 0x1c);
    out8(port + LVI, (uint8_t)last_valid);
    out8(port + CONTROL, 1);
    output = port;
    suspend_ac97_device = device;
    return true;
}

bool bare_ac97_start(PC *pc)
{
    BarePci device;
    unsigned cursor = 0;
    while (bare_pci_next(0x0401, &cursor, &device)) {
        if (initialize(device)) {
            if (pc)
                bare_audio_bind(pc);
            bare_serial("Fenix86: AC97 analog PCM started\n");
            return true;
        }
    }
    return false;
}

static void pump(BareAudioFill fill, bool (*staged_ready)(void))
{
    if (!output || !fill)
        return;
    unsigned current = in8(output + CIV) & (DESCRIPTORS - 1);
    for (unsigned i = 0; played != current && i < PERIODS; ++i) {
        /* CIV still owns its buffer. Defer only while two descriptors follow
         * it through LVI, then fall back to a silent period before starvation. */
        const unsigned queued_after_current = (last_valid - current) & (DESCRIPTORS - 1);
        if (staged_ready && queued_after_current >= 2 && queued_after_current < PERIODS &&
            !__atomic_load_n(&g_audio_pause, __ATOMIC_ACQUIRE) && !staged_ready())
            return;
        fill(samples[played % PERIODS], FRAMES);
        played = (played + 1) % DESCRIPTORS;
        last_valid = (last_valid + 1) % DESCRIPTORS;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        out8(output + LVI, (uint8_t)last_valid);
    }
}

void bare_ac97_pump(BareAudioFill fill)
{
    pump(fill, NULL);
}

void bare_ac97_pump_staged(BareAudioFill fill, bool (*ready)(void))
{
    pump(fill, ready);
}

bool bare_s3_ac97_suspend(void)
{
    if (!output)
        return true;
    const BarePci dev = suspend_ac97_device;
    suspend_ac97_mixer = bare_pci_read(dev, 0x10);
    suspend_ac97_dma = bare_pci_read(dev, 0x14);
    suspend_ac97_command = (uint16_t)bare_pci_read(dev, 4);
    out8(output + CONTROL, 0);
    const uint64_t start = bare_time_us();
    do {
        if ((in16(output + STATUS) & 1) && !(in8(output + CONTROL) & 1)) {
            bare_pci_set_command(dev, suspend_ac97_command & (uint16_t)~4u);
            if (bare_pci_read(dev, 4) & 4) {
                out8(output + CONTROL, 1);
                return false;
            }
            suspend_ac97_stopped = true;
            bare_serial("Fenix86: S3 ac97_DMA_STOPPED\n");
            return true;
        }
        cpu_pause();
    } while (bare_time_us() - start < 100000);
    out8(output + CONTROL, 1);
    return false;
}

bool bare_s3_ac97_resume(void)
{
    if (!suspend_ac97_stopped)
        return true;
    const BarePci dev = suspend_ac97_device;
    if (bare_pci_read(dev, 0) != UINT32_C(0x24158086)) {
        output = 0;
        suspend_ac97_stopped = false;
        return false;
    }
    bare_pci_set_command(dev, 0);
    bare_pci_write(dev, 0x10, suspend_ac97_mixer);
    bare_pci_write(dev, 0x14, suspend_ac97_dma);
    bare_pci_set_command(dev, suspend_ac97_command);
    memset(samples, 0, sizeof(samples));
    if (!initialize(dev)) {
        bare_pci_set_command(dev, (uint16_t)bare_pci_read(dev, 4) & (uint16_t)~4u);
        output = 0;
        suspend_ac97_stopped = false;
        return false;
    }
    suspend_ac97_stopped = false;
    bare_serial("Fenix86: S3 ac97_DMA_RESTORED\n");
    return true;
}

