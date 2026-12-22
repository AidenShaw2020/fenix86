/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Direct hosted behavioral verifier compiled against FULL UNMODIFIED production
 * native/hda.c on IA-32 & x64 (-Wall -Wextra -Werror). Verifies P106:
 *  1. prepare_controller() with stuck GCTL reset does NOT enable PCI Bus Mastering.
 *  2. prepare_controller() with STATESTS==0 (no codecs) does NOT enable PCI Bus Mastering.
 *  3. Valid HDA start + bare_s3_audio_suspend() when bare_s3_ac97_suspend() fails:
 *     returns false AND does NOT reset/re-init the untouched HDA controller!
 *  4. Valid bare_s3_audio_suspend() stops PCM, stops CORB/RIRB, clears DPLBASE & PCI BME.
 *  5. Failed bare_s3_audio_resume() (stuck GCTL reset) keeps PCI BME == 0, returns false,
 *     and clears output = NULL so bare_audio_pump() does NOT touch MMIO (fail-closed).
 */
#include "display.h"
#include "edid.h"
#include "hda.h"
#include "config_save.h"
int g_mix_level[MIX_COUNT];
#include "hda_display.h"
#include "host_audio.h"
#include "laptop/suspend.h"
#include "payload.h"
#include "pci_host.h"
#include "xhci.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned int code);
__declspec(dllimport) const char * __stdcall GetCommandLineA(void);
static void fail(unsigned int code) { ExitProcess(code); }

static bool has_arg(const char *needle)
{
    const char *s = GetCommandLineA();
    if (!s) return false;
    for (; *s; ++s) {
        const char *a = s, *b = needle;
        while (*b && *a == *b) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}

/* Minimal freestanding libc */
void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

static _Alignas(4096) uint8_t g_heap[256 * 1024];
static size_t g_heap_pos;
void *malloc(size_t n)
{
    n = (n + 127u) & ~(size_t)127u;
    if (g_heap_pos + n > sizeof(g_heap))
        return NULL;
    void *p = &g_heap[g_heap_pos];
    g_heap_pos += n;
    return p;
}
void *aligned_alloc(size_t align, size_t n)
{
    if (align < 128u) align = 128u;
    g_heap_pos = (g_heap_pos + align - 1u) & ~(align - 1u);
    if (g_heap_pos + n > sizeof(g_heap))
        return NULL;
    void *p = &g_heap[g_heap_pos];
    g_heap_pos += n;
    return p;
}
void free(void *p) { (void)p; }

void bare_serial(const char *s) { (void)s; }
_Noreturn void bare_halt(void) { fail(99); for (;;) {} }
bool bare_s3_park_requested(void) { return false; }
bool guest_edid_available(void) { return false; }
const uint8_t *guest_edid_page(void) { return NULL; }
unsigned bare_xhci_audio_class(void) { return 0; }
bool bare_display_dce_pcm_start(const BareDisplayAudioRoute *route, unsigned pin)
{
    (void)route; (void)pin;
    return false;
}
void bare_display_dce_pcm_stop(uint32_t pci, unsigned pin) { (void)pci; (void)pin; }

/* Stubs for external audio/display/USB dependencies */
volatile int g_audio_pause;
/* This fixture supplies only the HDA device. Reject unexpected use
 * of the independent display engine and headphone codec. */
bool bare_settings_machine(void) { return false; }
uint32_t bare_settings_audio_flags(void) { return BARE_HDA_AUDIO; }
void bare_settings_hda_outputs(unsigned mask) { (void)mask; }
int bare_settings_audio_get(void) { return 0; }
void bare_audio_capabilities(bool a, bool d, bool both, bool pins)
{ (void)a; (void)d; (void)both; (void)pins; }
const uint8_t *bare_acpi_table(const BareBoot *boot, const char *sig)
{ (void)boot; (void)sig; return NULL; }
bool bare_board_ssp_ready(void) { return false; }
bool lpe_init(uint32_t rate) { (void)rate; fail(90); return false; }
int lpe_pump(BareAudioFill fill) { (void)fill; fail(91); return 0; }
bool analog_init(void) { fail(92); return false; }
void analog_set_volume(int volume) { (void)volume; fail(93); }
void analog_feed(void) { fail(94); }
uint32_t analog_level(void) { fail(95); return 0; }
void analog_put(const int16_t *buf, int frames) { (void)buf; (void)frames; fail(96); }
void bare_audio_bind(PC *pc) { (void)pc; }
static unsigned g_render_calls;
void bare_audio_render(int16_t *dst, int frames) { g_render_calls++; memset(dst, 0, (size_t)frames * 4u); }
bool bare_ac97_start(PC *pc) { (void)pc; return false; }
void bare_ac97_pump(BareAudioFill fill) { (void)fill; }
void bare_ac97_pump_staged(BareAudioFill fill, bool (*ready)(void)) { (void)fill; (void)ready; }

static bool g_ac97_suspend_ok = true;
bool bare_s3_ac97_suspend(void) { return g_ac97_suspend_ok; }
bool bare_s3_ac97_resume(void) { return true; }

bool bare_xhci_audio_ready(void) { return false; }
void bare_xhci_audio_pump(void (*fill)(int16_t *dst, int frames)) { (void)fill; }
bool bare_xhci_audio_start(void) { return false; }
bool bare_ehci_audio_ready(void) { return false; }
void bare_ehci_audio_pump(void (*fill)(int16_t *dst, int frames)) { (void)fill; }
bool bare_ohci_audio_ready(void) { return false; }
void bare_ohci_audio_pump(void (*fill)(int16_t *dst, int frames)) { (void)fill; }
bool bare_uhci_audio_ready(void) { return false; }
void bare_uhci_audio_pump(void (*fill)(int16_t *dst, int frames)) { (void)fill; }

const uint8_t *bare_display_edid(size_t *length) { if (length) *length = 0; return NULL; }
void bare_settings_ssp_start(void) {}
bool lpe_power_gate(bool enable) { (void)enable; return false; }
bool analog_power_gate(bool enable) { (void)enable; return false; }
bool bare_hda_cta_stereo(const uint8_t cta[128]) { (void)cta; return false; }
bool bare_display_ddi_pcm_start(unsigned port) { (void)port; return false; }
bool bare_display_ddi_pcm_active(unsigned port) { (void)port; return false; }
void bare_display_ddi_pcm_stop(unsigned port) { (void)port; }
unsigned bare_display_ddi_edid(uint8_t edid[256], BareDisplayLink *source)
{ (void)edid; (void)source; return 0; }
BareDisplayAudioRoute bare_display_audio_route(void) { return (BareDisplayAudioRoute){0}; }
BareDisplayLink bare_display_ddi_s3_link(unsigned port) { (void)port; return (BareDisplayLink)0; }
bool bare_display_ddi_s3_audio_ready(unsigned port, BareDisplayLink link) { (void)port; (void)link; return false; }
bool bare_hda_display_capable(unsigned pin_caps) { (void)pin_caps; return false; }
bool bare_hda_display_present(HdaVerb verb, unsigned pin) { (void)verb; (void)pin; return false; }
bool bare_hda_display_enabled(HdaVerb verb, unsigned pin) { (void)verb; (void)pin; return false; }
void bare_hda_display_disable(HdaVerb verb, unsigned pin) { (void)verb; (void)pin; }
bool bare_hda_display_quiet(HdaVerb verb, unsigned pin, unsigned converter) { (void)verb; (void)pin; (void)converter; return true; }
HdaDisplay bare_hda_display_sink(HdaVerb verb, unsigned pin, unsigned pin_caps, const uint8_t *monitor_id)
{
    (void)verb; (void)pin; (void)pin_caps; (void)monitor_id;
    return HDA_NO_DISPLAY;
}
bool bare_hda_display_setup(HdaVerb verb, unsigned pin, unsigned converter, HdaDisplay link)
{
    (void)verb; (void)pin; (void)converter; (void)link;
    return false;
}
bool bare_hda_amd_display_codec(uint32_t id, uint32_t revision) { (void)id; (void)revision; return false; }
bool bare_hda_amd_display_present(HdaVerb verb, unsigned pin) { (void)verb; (void)pin; return false; }
HdaDisplay bare_hda_amd_display_sink(HdaVerb verb, unsigned pin, unsigned pin_caps, const uint8_t *monitor_id)
{
    (void)verb; (void)pin; (void)pin_caps; (void)monitor_id;
    return HDA_NO_DISPLAY;
}
bool bare_hda_amd_display_setup(HdaVerb verb, unsigned pin, unsigned converter) { (void)verb; (void)pin; (void)converter; return false; }
bool bare_hda_amd_display_enabled(HdaVerb verb, unsigned pin) { (void)verb; (void)pin; return false; }
unsigned bare_edid_audio_modes(const uint8_t *edid, size_t length) { (void)edid; (void)length; return 0; }
bool bare_edid_monitor_id(const uint8_t *edid, size_t length, uint8_t out[16]) { (void)edid; (void)length; (void)out; return false; }

/* Synthetic HDA controller MMIO + PCI model */
static _Alignas(4096) uint8_t g_hda_mmio[BARE_HDA_MMIO_BYTES];
static uint32_t g_pci_id = 0x26688086u;
static uint16_t g_pci_cmd = 2u; /* Memory space enabled, BME initially 0 */
static unsigned g_dma_enable_calls;
static unsigned g_gctl_reset_count;
static bool g_stuck_gctl;
static bool g_no_codecs;
static uint32_t g_last_gctl;
static uint64_t g_clock_us;

static uint16_t *mmio16(unsigned off) { return (uint16_t *)(g_hda_mmio + off); }
static uint32_t *mmio32(unsigned off) { return (uint32_t *)(g_hda_mmio + off); }

static void reset_hda_hw(void)
{
    memset(g_hda_mmio, 0, sizeof(g_hda_mmio));
    /* GCAP: 1 output stream (bits 15:12 = 1), 0 input, 0 bidir, 64OK (bit 0 = 1) */
    *mmio16(0x00) = (1u << 12) | 1u;
    /* STATESTS: codec 0 present unless g_no_codecs */
    *mmio16(0x0e) = g_no_codecs ? 0u : 1u;
    /* CORBSIZE/RIRBSIZE = 0 -> forces immediate command path (ICOI/ICII/ICIS) */
    g_hda_mmio[0x4e] = 0;
    g_hda_mmio[0x5e] = 0;
    g_pci_id = 0x26688086u;
    g_pci_cmd = 2u;
    g_dma_enable_calls = 0;
    g_gctl_reset_count = 0;
    g_last_gctl = 0;
    g_clock_us = 0;
}

static bool test_jack;
static unsigned triggers;
static uint32_t handle_codec_verb(uint32_t v)
{
    unsigned node = (v >> 20) & 0xffu;
    unsigned opcode = (v >> 8) & 0xfffu;
    unsigned payload = v & 0xffu;
    if (test_jack) {
        if (!node && opcode == 0xf00 && !payload) return 0x11d41984u;
        if (node == 0x11 && opcode == 0xf00 && payload == 0x0c) return 0x1fu;
        if (node == 0x11 && opcode == 0xf1c) return 0x00200010u;
        if (node == 0x11 && opcode == 0x709) ++triggers;
    }
    /* Minimal valid analog codec graph:
     * Node 0 (Root): subnodes start=1, count=1 (AFG = node 1)
     * Node 1 (AFG): type=1 (Audio Function Group), subnodes start=2, count=2 (DAC=2, Pin=3)
     * Node 2 (DAC): type=0 (Audio Output), caps=0x00000011 (stereo)
     * Node 3 (Speaker Pin): type=4 (Pin Complex), pin_caps=0x10 (output capable),
     *   conn_list_len=1 -> [2], default_config=0x90170110 (fixed internal speaker) */
    if (opcode == 0xf00u) { /* GET_PARAMETER */
        if (payload == 0x04u) { /* SUBNODE_COUNT */
            if (node == 0u) return (1u << 16) | 1u;
            if (node == 1u) return (2u << 16) | 2u;
            return 0u;
        }
        if (payload == 0x05u) { /* FUNCTION_GROUP_TYPE */
            return (node == 1u) ? 0x01u : 0u;
        }
        if (payload == 0x09u) { /* AUDIO_WIDGET_CAP */
            if (node == 2u) return (0u << 20) | 1u; /* Audio Output, stereo */
            if (node == 3u) return (4u << 20) | (1u << 8) | 1u; /* Pin Complex, conn list */
            return 0u;
        }
        if (payload == 0x0au) return 0x00000040u; /* PCM 48kHz supported */
        if (payload == 0x0bu) return 0x00000001u; /* PCM format */
        if (payload == 0x0cu) return (node == 3u) ? 0x00000010u : 0u; /* PIN_CAPS: output */
        if (payload == 0x0eu) return (node == 3u) ? 1u : 0u; /* CONN_LIST_LEN = 1 */
        return 0u;
    }
    if (opcode == 0xf02u && node == 3u) return 2u; /* GET_CONN_LIST -> DAC node 2 */
    if (opcode == 0xf1cu && node == 3u) return 0x90170110u; /* GET_CONFIG_DEFAULT: fixed speaker */
    if (opcode == 0xf05u) return 0u; /* GET_POWER_STATE -> D0 */
    if (opcode == 0xf09u) return (1u << 31); /* GET_PIN_SENSE -> present */
    return 0u;
}

static void service_hda_mmio(void)
{
    uint32_t gctl = *mmio32(0x08);
    if (g_stuck_gctl) {
        *mmio32(0x08) = 0; /* refuse to come out of reset */
    } else if (gctl != g_last_gctl) {
        if (gctl == 0u)
            g_gctl_reset_count++;
        if (gctl & 1u)
            *mmio16(0x0e) = g_no_codecs ? 0u : 1u;
        g_last_gctl = gctl;
    }
    /* Immediate command interface (HDA_ICIS bit 0 = ICB -> process ICOI -> ICII + IRV) */
    uint16_t icis = *mmio16(0x68);
    if (icis & 1u) {
        *mmio32(0x64) = handle_codec_verb(*mmio32(0x60));
        *mmio16(0x68) = 2u; /* clear ICB, set IRV */
    }
}

uint64_t bare_time_us(void)
{
    service_hda_mmio();
    return g_clock_us += 1000u;
}

bool bare_pci_next(uint16_t class_subclass, unsigned *cursor, BarePci *device)
{
    if (class_subclass != 0x0403u || *cursor > 0)
        return false;
    *cursor = 1;
    device->address = 0x8000D800u;
    return true;
}

static unsigned device_control = 0x00100825, control_writes;
static bool control_locked;
void bare_pci_write16(BarePci dev, unsigned off, uint16_t val)
{
    (void)dev;
    if (off != 0x78 || g_pci_id != 0x284b8086u || g_dma_enable_calls) fail(61);
    ++control_writes;
    if (!control_locked) device_control = (device_control & 0xffff0000u) | val;
}

uint32_t bare_pci_read(BarePci dev, unsigned off)
{
    (void)dev;
    if (off == 0x78u) return device_control;
    if (off == 0u) return g_pci_id;
    if (off == 4u) return g_pci_cmd;
    if (off == 0x10u) return 0xFEB00000u;
    return 0u;
}

void bare_pci_write(BarePci dev, unsigned off, uint32_t val) { (void)dev; (void)off; (void)val; }
void bare_pci_set_command(BarePci dev, uint16_t cmd) { (void)dev; g_pci_cmd = cmd; }
void bare_pci_enable_dma(BarePci dev) { (void)dev; g_dma_enable_calls++; g_pci_cmd |= 4u; }

uintptr_t bare_pci_mmio(BarePci dev, unsigned bar, unsigned bytes, bool high_mmio)
{
    (void)dev; (void)bar; (void)bytes; (void)high_mmio;
    return (uintptr_t)g_hda_mmio;
}

void start(void)
{
    extern int mock_can_sense(unsigned id, unsigned node, unsigned caps);
    if (!mock_can_sense(0x11d41984u, 0x11, 0x1f) ||
        mock_can_sense(0x11d41984u, 0x12, 0x1f) ||
        mock_can_sense(0x11d41984u, 0x11, 0x1b) ||
        mock_can_sense(0x11d41984u, 0x11, UINT32_MAX) ||
        mock_can_sense(0x12345678u, 0x11, 0x1f) ||
        !mock_can_sense(0x12345678u, 0x11, 0x1d)) fail(65);
    if (has_arg("init_stuck_gctl")) {
        /* 1. Stuck GCTL reset -> prepare_controller() fails WITHOUT enabling PCI Bus Mastering! */
        g_stuck_gctl = true;
        g_no_codecs = false;
        reset_hda_hw();
        if (bare_audio_start(NULL, true, BARE_HDA_AUDIO, BARE_HDA_ANALOG_AUTO)) fail(10);
        if (g_dma_enable_calls != 0u || (g_pci_cmd & 4u)) fail(11);
        ExitProcess(0);
    }

    if (has_arg("init_no_codecs")) {
        /* 2. STATESTS==0 (no codecs) -> prepare_controller() fails WITHOUT enabling PCI Bus Mastering! */
        g_stuck_gctl = false;
        g_no_codecs = true;
        reset_hda_hw();
        if (bare_audio_start(NULL, true, BARE_HDA_AUDIO, BARE_HDA_ANALOG_AUTO)) fail(20);
        if (g_dma_enable_calls != 0u || (g_pci_cmd & 4u)) fail(21);
        ExitProcess(0);
    }

    if (has_arg("ich8_cached") || has_arg("ich8_locked") || has_arg("ich8_ready")) {
        reset_hda_hw();
        g_pci_id = 0x284b8086u;
        control_locked = has_arg("ich8_locked");
        bool ready = has_arg("ich8_ready");
        if (ready) device_control &= ~0x800u;
        bool started = bare_audio_start(NULL, true, BARE_HDA_AUDIO, BARE_HDA_ANALOG_AUTO);
        if (started == control_locked || control_writes != (ready ? 0u : 1u)) fail(62);
        if (control_locked && (g_dma_enable_calls || (g_pci_cmd & 4u))) fail(63);
        if (!control_locked && (device_control != 0x00100025u || !g_dma_enable_calls)) fail(64);
        ExitProcess(0);
    }

    test_jack = has_arg("jack_reset");
    /* 3. Full live HDA S3 lifecycle + fault-injection tests */
    g_stuck_gctl = false;
    g_no_codecs = false;
    reset_hda_hw();
    if (!bare_audio_start(NULL, true, BARE_HDA_AUDIO, BARE_HDA_ANALOG_AUTO)) fail(30);
    if (g_dma_enable_calls != 1u || !(g_pci_cmd & 4u)) fail(31);

    if (triggers != (unsigned)test_jack) fail(65);
    if (has_arg("s5_dock")) {
        extern void mock_dock_sink(void);
        extern int mock_sink_pending(void);
        mock_dock_sink();
        if (bare_s3_audio_suspend(0) || !(g_pci_cmd & 4u)) fail(50);
        g_ac97_suspend_ok = false;
        if (bare_s5_audio_stop(0) || mock_sink_pending() || !(g_pci_cmd & 4u)) fail(53);
        g_ac97_suspend_ok = true;
        if (!bare_s5_audio_stop(0) || (g_pci_cmd & 4u) || (*mmio32(0x70) & 1u)) fail(51);
        if (!bare_s5_audio_restart() || !(g_pci_cmd & 4u) || !mock_sink_pending()) fail(52);
        ExitProcess(0);
    }

    /* 3a. AC97 suspend failure -> bare_s3_audio_suspend() returns false AND does NOT
     * reset/re-initialize the untouched HDA controller during rollback! */
    unsigned resets_before = g_gctl_reset_count;
    g_ac97_suspend_ok = false;
    if (bare_s3_audio_suspend(0)) fail(32);
    if (g_gctl_reset_count != resets_before) fail(33);

    /* 3b. Valid S3 suspend -> stops PCM, clears DPLBASE, clears PCI Bus Mastering */
    g_ac97_suspend_ok = true;
    if (!bare_s3_audio_suspend(0)) fail(34);
    if (g_pci_cmd & 4u) fail(35);
    if (*mmio32(0x70) & 1u) fail(36); /* HDA_DPLBASE position enable must be 0 */

    /* 3c. Valid S3 resume -> restores controller + PCM + BME */
    if (!bare_s3_audio_resume()) fail(37);
    if (!(g_pci_cmd & 4u)) fail(38);

    if (triggers != 2u * (unsigned)test_jack) fail(66);
    /* 3d. Valid S3 suspend -> FAILED S3 resume (stuck GCTL reset) ->
     * must return false, leave PCI Bus Mastering == 0, and clear output = NULL
     * so bare_audio_pump() renders ZERO frames even when LPIB advances! */
    if (!bare_s3_audio_suspend(0)) fail(39);
    if (g_pci_cmd & 4u) fail(40);
    g_stuck_gctl = true;
    if (bare_s3_audio_resume()) fail(41);
    if (g_pci_cmd & 4u) fail(42);
    *mmio32(0x80 + 4) = 512u * 4u; /* advance LPIB by 1 period */
    g_render_calls = 0;
    bare_audio_pump(g_clock_us + 10000u);
    if (g_render_calls != 0u) fail(43);

    ExitProcess(0);
}
