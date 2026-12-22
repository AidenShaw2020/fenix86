/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hda_display.h"
#include "settings.h"
#include <stddef.h>

__declspec(dllimport) __declspec(noreturn) void __stdcall ExitProcess(unsigned);

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)c;
    return dst;
}

typedef struct PC PC;
enum {
    ROUTE_DEPTH = 8,
    LINEOUT = 3, JACK = 4, SPEAKER = 5,
    PIN_OUT = 16, PIN_PRESENT = 4,
    ANALOG_POLL_US = 250000, MAX_ANALOG_JACKS = 8,
};
typedef struct { uint8_t node, connection; uint32_t caps; } Widget;
typedef struct {
    Widget path[ROUTE_DEPTH];
    unsigned codec, group, length, pin_caps;
    HdaDisplay link;
    bool amd, headphones, ddi_pcm;
} HdaRoute;

typedef struct HdaController {
    struct HdaController *next;
    unsigned codec, codecs, amd_display_codecs, intel_display_codecs, intel_widget_refusals, pci_address;
    unsigned codec_ids[16], subsystem;
    uint16_t jack_primed;
    HdaRoute route;
    bool capable, command_failed, pcm_failed;
} HdaController;

static HdaController ctrl;
static HdaController *command = &ctrl, *output = &ctrl;
static bool analog_muted;
static bool pcm_handoff_uncertain;
static bool multi_pin_active;
static BareHdaAnalogPreference analog_preference;
enum { BARE_DISPLAY_LINK_DP = 3 };
static struct {
    struct { unsigned audio_pci, port, link; } gpu_route;
    unsigned s3_port;
    HdaController *intel_display_controller;
} display;
bool bare_hda_display_present(HdaVerb v, unsigned pin) { (void)v; (void)pin; return false; }
bool bare_display_ddi_pcm_start(unsigned port) { (void)port; return false; }
void bare_display_ddi_pcm_stop(unsigned port) { (void)port; }

typedef struct {
    uint8_t codec, node;
    bool present;
} AnalogJack;
static struct {
    AnalogJack jacks[MAX_ANALOG_JACKS];
    unsigned count;
    uint64_t next_poll;
    bool first_poll;
} analog;
static void cpu_pause(void) {}

typedef struct {
    uint32_t config, pin_caps, sense;
    unsigned converter_node;
    bool config_read, sense_read, digital;
    uint32_t pin_ctl, conv_stream;
} Pin;
static Pin pins[2][0x17];
static unsigned setup_calls, switches, mutes, resumes, s3_mutes, s3_restored;
static unsigned refuse_setup_pin;
static unsigned fail_verb_count;
static uint64_t now_us = 1000000;
static uint64_t bare_time_us(void) { return now_us; }

static bool str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static void bare_serial(const char *s)
{
    if (str_eq(s, "Fenix86: HDA analog output switched\n")) ++switches;
    else if (str_eq(s, "Fenix86: HDA analog output muted\n")) ++mutes;
    else if (str_eq(s, "Fenix86: HDA analog output resumed\n")) ++resumes;
    else if (str_eq(s, "Fenix86: S3 HDA analog output muted\n")) ++s3_mutes;
    else if (str_eq(s, "Fenix86: S3 hda dma restored\n")) ++s3_restored;
}

static bool verb(unsigned node, unsigned v, unsigned p, uint32_t *out)
{
    (void)p;
    if (fail_verb_count) {
        --fail_verb_count;
        command->command_failed = true;
        return false;
    }
    if (command->codec >= 2)
        return false;
    if (v == 0xf1c && node < 0x17) {
        pins[command->codec][node].config_read = true;
        if (out) *out = pins[command->codec][node].config;
        return true;
    }
    if (v == 0xf09 && node < 0x17) {
        pins[command->codec][node].sense_read = true;
        if (out) *out = pins[command->codec][node].sense;
        return true;
    }
    if (v == 0x707 && node < 10) {
        pins[command->codec][node].pin_ctl = p;
        return true;
    }
    if (v == 0x706) {
        for (unsigned n = 0; n < 10; ++n)
            if (pins[command->codec][n].converter_node == node)
                pins[command->codec][n].conv_stream = p;
        return true;
    }
    if (out) *out = 0;
    return true;
}

static uint32_t parameter(unsigned node, unsigned id)
{
    if (node == 0 && id == 4) return (1u << 16) | 1u;
    if (node == 1 && id == 5) return 1u;
    if (node == 1 && id == 4) return (LINEOUT << 16) | 3u;
    if (command->codec >= 2 || node >= 10) return 0;
    if (id == 9) return (4u << 20) | (pins[command->codec][node].digital ? (1u << 9) : 0u);
    if (id == 0x0c) return pins[command->codec][node].pin_caps;
    return 0;
}

static bool power_d0(unsigned node, bool required) { (void)node; (void)required; return true; }
static bool intel_enable_display_widgets(void) { return true; }
static unsigned find_converter(unsigned group, unsigned node, Widget path[ROUTE_DEPTH], unsigned depth, bool digital)
{
    (void)group; (void)depth; (void)digital;
    path[0] = (Widget){.node = (uint8_t)node};
    path[1] = (Widget){.node = (uint8_t)pins[command->codec][node].converter_node};
    return 2;
}
static bool setup_route(unsigned group, const Widget *path, unsigned length, unsigned pin_caps,
                        HdaDisplay link, bool live, bool recovering)
{
    (void)group; (void)pin_caps; (void)link; (void)live;
    ++setup_calls;
    if (refuse_setup_pin && path[0].node == refuse_setup_pin)
        return false;
    pins[command->codec][path[0].node].pin_ctl = 0x40;
    if (!recovering) {
        for (unsigned n = 0; n < 10; ++n)
            if (pins[command->codec][n].converter_node == path[length - 1].node)
                pins[command->codec][n].conv_stream = 0x10;
    }
    return true;
}
static bool switch_display_route(const HdaRoute *route, bool live) { (void)route; (void)live; return false; }
static HdaDisplay display_sink(unsigned pin, unsigned capabilities) { (void)pin; (void)capabilities; return HDA_NO_DISPLAY; }

#include "live_slice.h"

static void check(bool ok, unsigned code)
{
    if (!ok) ExitProcess(code);
}

static void reset(void)
{
    memset(&ctrl, 0, sizeof(ctrl));
    memset(&analog, 0, sizeof(analog));
    memset(pins, 0, sizeof(pins));
    ctrl.codecs = 1;
    command = &ctrl;
    output = &ctrl;
    analog_muted = false;
    pcm_handoff_uncertain = false;
    analog_preference = BARE_HDA_ANALOG_AUTO;
    setup_calls = switches = mutes = resumes = s3_mutes = s3_restored = 0;
    refuse_setup_pin = 0;
    fail_verb_count = 0;
    pins[0][JACK] = (Pin){(0u << 30) | (2u << 20), PIN_OUT | PIN_PRESENT, 1u << 31, 2, false, false, false, 0, 0};
    pins[0][SPEAKER] = (Pin){(2u << 30) | (1u << 20), PIN_OUT, 0, 5, false, false, false, 0, 0};
}

static bool simulate_s3_analog_resume(bool pcm_ok)
{
    bool ok = true;
    command = output;
    if (restore_codec_output()) {
        if (!pcm_ok) {
            ok = false;
        } else {
            __atomic_store_n(&analog_muted, false, __ATOMIC_RELEASE);
            scan_analog_jacks();
            bare_serial("Fenix86: S3 hda dma restored\n");
        }
    } else if (!command->command_failed && command->route.link == HDA_NO_DISPLAY) {
        scan_analog_jacks();
        if (!analog.count || !pcm_ok) {
            analog.next_poll = 0;
            ok = false;
        } else {
            __atomic_store_n(&analog_muted, true, __ATOMIC_RELEASE);
            bare_serial("Fenix86: S3 HDA analog output muted\n");
        }
    } else {
        ok = false;
    }
    command = NULL;
    return ok;
}

void start(void)
{
    /* 1. Startup with plugged headphones: scan_analog_jacks caches JACK (1 jack), arms poll. */
    reset();
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO) && ctrl.route.path[0].node == JACK, 1);
    scan_analog_jacks();
    check(analog.count == 1 && analog.jacks[0].node == JACK && analog.jacks[0].present && analog.next_poll == now_us + ANALOG_POLL_US, 2);

    /* 2. Stable poll does nothing. */
    unsigned s0 = setup_calls;
    poll_analog_jacks();
    check(setup_calls == s0 && switches == 0 && ctrl.route.path[0].node == JACK, 3);

    /* 3. Live unplug of headphones -> switches to SPEAKER. */
    pins[0][JACK].sense = 0;
    poll_analog_jacks();
    check(switches == 1 && !analog_muted && ctrl.route.path[0].node == SPEAKER &&
          pins[0][JACK].pin_ctl == 0 && pins[0][JACK].conv_stream == 0 &&
          pins[0][SPEAKER].pin_ctl == 0x40 && pins[0][SPEAKER].conv_stream == 0x10, 4);

    /* 4. Live replug of headphones -> switches back to JACK. */
    pins[0][JACK].sense = 1u << 31;
    poll_analog_jacks();
    check(switches == 2 && !analog_muted && ctrl.route.path[0].node == JACK &&
          pins[0][SPEAKER].pin_ctl == 0 && pins[0][SPEAKER].conv_stream == 0 &&
          pins[0][JACK].pin_ctl == 0x40 && pins[0][JACK].conv_stream == 0x10, 5);

    /* 5. Preference SPEAKER ignores live jack unplug/replug. */
    reset();
    analog_preference = BARE_HDA_ANALOG_SPEAKER;
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_SPEAKER) && ctrl.route.path[0].node == SPEAKER, 6);
    scan_analog_jacks();
    s0 = setup_calls;
    pins[0][JACK].sense = 0;
    poll_analog_jacks();
    pins[0][JACK].sense = 1u << 31;
    poll_analog_jacks();
    check(setup_calls == s0 && switches == 0 && ctrl.route.path[0].node == SPEAKER &&
          pins[0][SPEAKER].pin_ctl == 0x40 && pins[0][SPEAKER].conv_stream == 0x10, 7);

    /* 6. Preference HEADPHONES: starts unplugged (auto fallback to SPEAKER), live plug switches to JACK. */
    reset();
    pins[0][JACK].sense = 0;
    analog_preference = BARE_HDA_ANALOG_HEADPHONES;
    check(!find_codec_output(1, false, false, BARE_HDA_ANALOG_HEADPHONES), 8);
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO) && ctrl.route.path[0].node == SPEAKER, 9);
    scan_analog_jacks();
    pins[0][JACK].sense = 1u << 31;
    poll_analog_jacks();
    check(switches == 1 && ctrl.route.path[0].node == JACK && pins[0][JACK].conv_stream == 0x10, 10);
    pins[0][JACK].sense = 0;
    poll_analog_jacks();
    check(switches == 2 && ctrl.route.path[0].node == SPEAKER && pins[0][SPEAKER].conv_stream == 0x10, 11);

    /* 7. Shared converter between JACK and SPEAKER keeps DAC bound. */
    reset();
    pins[0][SPEAKER].converter_node = 2;
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO) && ctrl.route.path[0].node == JACK, 12);
    scan_analog_jacks();
    pins[0][JACK].sense = 0;
    poll_analog_jacks();
    check(switches == 1 && ctrl.route.path[0].node == SPEAKER &&
          pins[0][JACK].pin_ctl == 0 && pins[0][SPEAKER].pin_ctl == 0x40 &&
          pins[0][JACK].conv_stream == 0x10, 13);

    /* 8. Headphone-only codec: unplug mutes cleanly, replug resumes cleanly. */
    reset();
    pins[0][SPEAKER].pin_caps = 0;
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO) && ctrl.route.path[0].node == JACK, 14);
    scan_analog_jacks();
    pins[0][JACK].sense = 0;
    poll_analog_jacks();
    check(mutes == 1 && analog_muted && pins[0][JACK].pin_ctl == 0 && pins[0][JACK].conv_stream == 0, 15);
    pins[0][JACK].sense = 1u << 31;
    poll_analog_jacks();
    check(resumes == 1 && !analog_muted && ctrl.route.path[0].node == JACK &&
          pins[0][JACK].pin_ctl == 0x40 && pins[0][JACK].conv_stream == 0x10, 16);

    /* 9. Setup failure on newly plugged jack rolls back and keeps SPEAKER playing. */
    reset();
    pins[0][JACK].sense = 0;
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO) && ctrl.route.path[0].node == SPEAKER, 17);
    scan_analog_jacks();
    refuse_setup_pin = JACK;
    pins[0][JACK].sense = 1u << 31;
    poll_analog_jacks();
    check(switches == 0 && !analog_muted && ctrl.route.path[0].node == SPEAKER &&
          pins[0][SPEAKER].pin_ctl == 0x40 && pins[0][SPEAKER].conv_stream == 0x10 &&
          pins[0][JACK].pin_ctl == 0 && pins[0][JACK].conv_stream == 0, 18);

    /* 10. Single stock line-out without PIN_DETECT disables jack polling. */
    reset();
    pins[0][JACK].pin_caps = 0;
    pins[0][SPEAKER].pin_caps = 0;
    pins[0][LINEOUT] = (Pin){0u << 20, PIN_OUT, 0, 2, true, true, false, 0, 0};
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO) && ctrl.route.path[0].node == LINEOUT, 19);
    scan_analog_jacks();
    check(analog.count == 0 && analog.next_poll == 0, 20);

    /* 11. Command failure during jack poll stops analog polling cleanly. */
    reset();
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO), 21);
    scan_analog_jacks();
    fail_verb_count = 1;
    poll_analog_jacks();
    check(ctrl.command_failed && analog.next_poll == 0 && switches == 0 && mutes == 0, 22);

    /* 12. Live OSD bare_audio_set_analog_preference(): auto (JACK) -> SPEAKER -> AUTO (JACK) immediately! */
    reset();
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO) && ctrl.route.path[0].node == JACK, 23);
    scan_analog_jacks();
    bare_audio_set_analog_preference(BARE_HDA_ANALOG_SPEAKER);
    check(switches == 1 && !analog_muted && ctrl.route.path[0].node == SPEAKER &&
          pins[0][JACK].pin_ctl == 0 && pins[0][JACK].conv_stream == 0 &&
          pins[0][SPEAKER].pin_ctl == 0x40 && pins[0][SPEAKER].conv_stream == 0x10, 24);
    bare_audio_set_analog_preference(BARE_HDA_ANALOG_AUTO);
    check(switches == 2 && !analog_muted && ctrl.route.path[0].node == JACK &&
          pins[0][SPEAKER].pin_ctl == 0 && pins[0][SPEAKER].conv_stream == 0 &&
          pins[0][JACK].pin_ctl == 0x40 && pins[0][JACK].conv_stream == 0x10, 25);

    /* 13. Live OSD preference to unavailable LINE_OUT falls back to automatic without dropping JACK. */
    s0 = setup_calls;
    bare_audio_set_analog_preference(BARE_HDA_ANALOG_LINE_OUT);
    check(setup_calls == s0 && switches == 2 && !analog_muted && ctrl.route.path[0].node == JACK &&
          pins[0][JACK].pin_ctl == 0x40 && pins[0][JACK].conv_stream == 0x10, 26);

    /* 14. Headphone-only S3 while muted: wakes muted with poll armed, then post-S3 replug resumes! */
    reset();
    pins[0][SPEAKER].pin_caps = 0;
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO) && ctrl.route.path[0].node == JACK, 27);
    scan_analog_jacks();
    pins[0][JACK].sense = 0;
    poll_analog_jacks();
    check(mutes == 1 && analog_muted, 28);
    /* S3 resume while JACK is still unplugged. */
    check(simulate_s3_analog_resume(true), 29);
    check(s3_mutes == 1 && analog_muted && analog.count == 1 && !analog.jacks[0].present &&
          analog.next_poll == now_us + ANALOG_POLL_US, 30);
    /* Post-S3 live replug resumes JACK. */
    pins[0][JACK].sense = 1u << 31;
    poll_analog_jacks();
    check(resumes == 1 && !analog_muted && ctrl.route.path[0].node == JACK &&
          pins[0][JACK].pin_ctl == 0x40 && pins[0][JACK].conv_stream == 0x10, 31);

    /* 15. Broken codec on S3 resume (no jacks at all) still fails closed. */
    reset();
    pins[0][SPEAKER].pin_caps = 0;
    check(find_codec_output(1, false, false, BARE_HDA_ANALOG_AUTO), 32);
    pins[0][JACK].pin_caps = 0; /* Codec vanishes on wake. */
    check(!simulate_s3_analog_resume(true) && s3_mutes == 0 && analog.next_poll == 0, 33);

    /* A board-specific dock line out must not override any other machine. */
    reset();
    const unsigned dock = 0x16;
    pins[0][dock].config = 0x40f001f0;
    pins[0][dock].sense = 1u << 31;
    const unsigned caps = PIN_OUT | PIN_PRESENT;
    ctrl.codec_ids[0] = 0x14f150f4;
    check(analog_pin_priority(dock, caps, BARE_HDA_ANALOG_AUTO) == ANALOG_SKIP, 34);
    ctrl.subsystem = 0x8079103c;
    check(analog_pin_priority(dock, caps, BARE_HDA_ANALOG_AUTO) == ANALOG_CONNECTED, 35);
    pins[0][dock].sense = 0;
    check(analog_pin_priority(dock, caps, BARE_HDA_ANALOG_AUTO) == ANALOG_SKIP, 36);
    pins[0][dock].sense = 1u << 31;
    ctrl.codec_ids[0] = 0x14f150f3;
    check(analog_pin_priority(dock, caps, BARE_HDA_ANALOG_AUTO) == ANALOG_SKIP, 37);
    ExitProcess(0);
}
