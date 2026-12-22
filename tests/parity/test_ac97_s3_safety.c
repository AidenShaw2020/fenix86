/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Direct hosted behavioral verifier compiled against ACTIVE production native/ac97.c
 * on IA-32 & x64 (-Wall -Wextra -Werror). Verifies P105a:
 *  1. Codec-ready timeout during initialize() clears PCI Bus Mastering (bit 2).
 *  2. PCM_OUT reset timeout during initialize() clears PCI Bus Mastering (bit 2).
 *  3. S3 suspend BME-clear failure rolls back CONTROL=1 and does not set stopped=true.
 *  4. S3 suspend + S3 resume succeeds cleanly and pumps audio descriptors.
 *  5. S3 resume failure (codec timeout or PCI ID mismatch) disables BME and clears
 *     output=0 so bare_ac97_pump() issues ZERO I/O port accesses (fail-closed).
 */
#include "host_audio.h"
#include "laptop/suspend.h"
#include "pci_host.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned int code);
static void fail(unsigned int code) { ExitProcess(code); }

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i)
        p[i] = (uint8_t)c;
    return dst;
}

volatile int g_audio_pause;
void bare_serial(const char *s) { (void)s; }
void bare_audio_bind(PC *pc) { (void)pc; }

/* Synthetic AC'97 PCI + I/O port model */
enum { MIXER_BASE = 0x1000u, DMA_BASE = 0x2000u, PCM_OUT = 0x2010u };

static uint32_t g_pci_id = 0x24158086u;
static uint32_t g_pci_bar0 = MIXER_BASE | 1u;
static uint32_t g_pci_bar1 = DMA_BASE | 1u;
static uint16_t g_pci_cmd;
static bool g_bme_clear_stuck;

static uint32_t g_global_status;
static uint8_t  g_pcm_control;
static uint16_t g_pcm_status;
static uint8_t  g_pcm_civ;
static uint8_t  g_pcm_lvi;
static bool     g_codec_ready_stuck;
static bool     g_reset_stuck;
static unsigned g_io_ops;
static uint64_t g_clock_us;

static void reset_hw(void)
{
    g_pci_id = 0x24158086u;
    g_pci_bar0 = MIXER_BASE | 1u;
    g_pci_bar1 = DMA_BASE | 1u;
    g_pci_cmd = 0;
    g_bme_clear_stuck = false;
    g_global_status = 0x100u; /* primary codec ready */
    g_pcm_control = 0;
    g_pcm_status = 1u; /* DCH halted */
    g_pcm_civ = 0;
    g_pcm_lvi = 0;
    g_codec_ready_stuck = false;
    g_reset_stuck = false;
    g_io_ops = 0;
    g_clock_us = 0;
}

uint64_t bare_time_us(void)
{
    return g_clock_us += 1000u;
}

bool bare_pci_next(uint16_t class_subclass, unsigned *cursor, BarePci *device)
{
    if (class_subclass != 0x0401u || *cursor > 0)
        return false;
    *cursor = 1;
    device->address = 0x001Fu;
    return true;
}

uint32_t bare_pci_read(BarePci dev, unsigned off)
{
    (void)dev;
    if (off == 0u) return g_pci_id;
    if (off == 4u) return g_pci_cmd;
    if (off == 0x10u) return g_pci_bar0;
    if (off == 0x14u) return g_pci_bar1;
    return 0;
}

void bare_pci_write(BarePci dev, unsigned off, uint32_t val)
{
    (void)dev;
    if (off == 0x10u) g_pci_bar0 = val;
    if (off == 0x14u) g_pci_bar1 = val;
}

void bare_pci_set_command(BarePci dev, uint16_t cmd)
{
    (void)dev;
    if (g_bme_clear_stuck && !(cmd & 4u))
        cmd |= 4u; /* simulate hardware refusing BME clear */
    g_pci_cmd = cmd;
}

void bare_pci_enable_io_dma(BarePci dev)
{
    (void)dev;
    g_pci_cmd |= 5u; /* I/O + Bus Master */
}

uint8_t mock_in8(uint16_t port)
{
    g_io_ops++;
    if (port == PCM_OUT + 4u) return g_pcm_civ;
    if (port == PCM_OUT + 5u) return g_pcm_lvi;
    if (port == PCM_OUT + 0x0bu) return g_pcm_control;
    return 0;
}

void mock_out8(uint16_t port, uint8_t val)
{
    g_io_ops++;
    if (port == PCM_OUT + 5u) {
        g_pcm_lvi = val;
    } else if (port == PCM_OUT + 0x0bu) {
        if ((val & 2u) && !g_reset_stuck)
            val &= (uint8_t)~2u; /* self-clearing RR bit */
        g_pcm_control = val;
        if (val & 1u)
            g_pcm_status &= (uint16_t)~1u; /* running */
        else
            g_pcm_status |= 1u; /* halted */
    }
}

uint16_t mock_in16(uint16_t port)
{
    g_io_ops++;
    if (port == PCM_OUT + 6u) return g_pcm_status;
    return 0;
}

void mock_out16(uint16_t port, uint16_t val)
{
    g_io_ops++;
    (void)port; (void)val;
}

uint32_t mock_in32(uint16_t port)
{
    g_io_ops++;
    if (port == DMA_BASE + 0x30u)
        return g_codec_ready_stuck ? 0u : g_global_status;
    return 0;
}

void mock_out32(uint16_t port, uint32_t val)
{
    g_io_ops++;
    (void)port; (void)val;
}

static unsigned g_fill_calls;
static void dummy_fill(int16_t *pcm, int frames)
{
    g_fill_calls++;
    memset(pcm, 0, (size_t)frames * 4u);
}

void start(void)
{
    /* 1. Codec-ready timeout on init -> fails AND clears PCI Bus Mastering (bit 2) */
    reset_hw();
    g_codec_ready_stuck = true;
    if (bare_ac97_start(NULL)) fail(10);
    if (g_pci_cmd & 4u) fail(11);

    /* 2. PCM_OUT reset timeout on init -> fails AND clears PCI Bus Mastering (bit 2) */
    reset_hw();
    g_reset_stuck = true;
    if (bare_ac97_start(NULL)) fail(20);
    if (g_pci_cmd & 4u) fail(21);

    /* 3. Valid start + S3 suspend BME-clear failure rolls back CONTROL=1 & stopped=false */
    reset_hw();
    if (!bare_ac97_start(NULL)) fail(30);
    if (!(g_pci_cmd & 4u) || !(g_pcm_control & 1u)) fail(31);
    g_bme_clear_stuck = true;
    if (bare_s3_ac97_suspend()) fail(32);
    if (!(g_pcm_control & 1u)) fail(33); /* DMA must be restarted on failed suspend */
    /* Subsequent resume must be a no-op (not re-init) because suspend_ac97_stopped == false */
    unsigned ops_before = g_io_ops;
    if (!bare_s3_ac97_resume()) fail(34);
    if (g_io_ops != ops_before) fail(35);

    /* 4. Valid S3 suspend + valid S3 resume + audio pump */
    g_bme_clear_stuck = false;
    if (!bare_s3_ac97_suspend()) fail(40);
    if ((g_pci_cmd & 4u) || (g_pcm_control & 1u)) fail(41);
    if (!bare_s3_ac97_resume()) fail(42);
    if (!(g_pci_cmd & 4u) || !(g_pcm_control & 1u)) fail(43);
    g_pcm_civ = 1;
    g_fill_calls = 0;
    bare_ac97_pump(dummy_fill);
    if (g_fill_calls != 1u) fail(44);

    /* 5. Valid S3 suspend + FAILED S3 resume (codec ready timeout) ->
     * must return false, clear PCI BME (bit 2), and clear output=0 so
     * subsequent bare_ac97_pump() issues ZERO I/O port accesses! */
    if (!bare_s3_ac97_suspend()) fail(50);
    g_codec_ready_stuck = true;
    if (bare_s3_ac97_resume()) fail(51);
    if (g_pci_cmd & 4u) fail(52);
    ops_before = g_io_ops;
    g_pcm_civ = 2;
    g_fill_calls = 0;
    bare_ac97_pump(dummy_fill);
    if (g_io_ops != ops_before || g_fill_calls != 0u) fail(53);

    /* 6. Re-start cleanly, suspend, then fail S3 resume on PCI ID mismatch ->
     * must also fail closed with zero I/O ops on subsequent pump! */
    reset_hw();
    if (!bare_ac97_start(NULL)) fail(60);
    if (!bare_s3_ac97_suspend()) fail(61);
    g_pci_id = 0xFFFFFFFFu;
    if (bare_s3_ac97_resume()) fail(62);
    ops_before = g_io_ops;
    g_pcm_civ = 1;
    bare_ac97_pump(dummy_fill);
    if (g_io_ops != ops_before) fail(63);

    ExitProcess(0);
}
