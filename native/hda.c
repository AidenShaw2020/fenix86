/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "laptop/suspend.h"
#include "hda.h"
#include "config_save.h"
#include "display.h"
#include "hda_display.h"
#include "host_audio.h"
#include "pcm_copy.h"
#include "computer_info.h"
#include "edid.h"
#include "payload.h"
#include "pci_host.h"
#include "xhci.h"
#include "x86.h"
#include <stdlib.h>
#include <string.h>

enum {
    HDA_GCAP = 0x00, HDA_GCTL = 0x08, HDA_STATESTS = 0x0e, HDA_INTCTL = 0x20,
    HDA_CORBLBASE = 0x40, HDA_CORBUBASE = 0x44, HDA_CORBWP = 0x48, HDA_CORBRP = 0x4a,
    HDA_CORBCTL = 0x4c, HDA_CORBSTS = 0x4d, HDA_CORBSIZE = 0x4e,
    HDA_RIRBLBASE = 0x50, HDA_RIRBUBASE = 0x54, HDA_RIRBWP = 0x58, HDA_RINTCNT = 0x5a,
    HDA_RIRBCTL = 0x5c, HDA_RIRBSTS = 0x5d, HDA_RIRBSIZE = 0x5e,
    RING_RUN = 1u << 1, RING_RESET = 1u << 15, MAX_RING_ENTRIES = 256,
    RIRB_INTERRUPT = 1, RIRB_OVERRUN = 4, CORB_MEMORY_ERROR = 1,
    HDA_ICOI = 0x60, HDA_ICII = 0x64, HDA_ICIS = 0x68,
    HDA_DPLBASE = 0x70, HDA_DPUBASE = 0x74, HDA_POSITION_ENABLE = 1,
    HDA_MAX_STREAMS = 64, HDA_STREAM_BASE = 0x80, HDA_STREAM_STRIDE = 0x20,
    SD_CTL = 0, SD_STS = 3, SD_LPIB = 4, SD_CBL = 8, SD_LVI = 0xc,
    SD_FIFOS = 0x10, SD_FMT = 0x12, SD_BDL = 0x18,
    HDA_PCM_FORMAT = 0x0011, PERIODS = 4, FRAMES = BARE_AUDIO_FRAMES, PERIOD_BYTES = FRAMES * 4,
    HDA_BSP_POLL_US = 250, HDA_POSITION_CHECK_US = 1000,
    ROUTE_DEPTH = 12, DISPLAY_POLL_US = 250000, DISPLAY_ELD_US = 1000000,
    ANALOG_POLL_US = 250000, MAX_ANALOG_JACKS = 8,
};

typedef struct {
    uint64_t address;
    uint32_t size;
    uint32_t flags;
} Descriptor;

typedef struct {
    uint8_t node;
    uint8_t connection;
    uint32_t caps;
} Widget;

typedef struct {
    Widget path[ROUTE_DEPTH];
    unsigned codec, group, length, pin_caps;
    HdaDisplay link;
    bool amd, headphones, ddi_pcm;
} HdaRoute;

typedef struct HdaController {
    struct HdaController *next;
    volatile uint8_t *mmio;
    uint32_t pci_address, codec_ids[15], subsystem;
    uint16_t jack_primed; /* One bit per codec since the last controller reset. */
    unsigned stream, codec, played, refill_margin, codecs;
    uint64_t next_bsp_poll;
    volatile uint32_t *dma_position;
    unsigned last_dma_position, watched_position, watched_lpib;
    bool use_position_hint, refill_pending;
    unsigned intel_display_codecs, intel_widget_refusals, amd_display_codecs, nv_display_codecs;
    Descriptor *list;
    int16_t (*pcm)[FRAMES * 2];
    unsigned pcm_cache_line;
    HdaRoute route;
    bool capable, command_failed, pcm_failed;

    /* DMA owns the rings until both command engines acknowledge stop. */
    _Alignas(128) volatile uint32_t corb[MAX_RING_ENTRIES];
    _Alignas(128) volatile uint32_t rirb[MAX_RING_ENTRIES][2];
    _Alignas(128) volatile uint32_t position_buffer[HDA_MAX_STREAMS][2];
    unsigned corb_mask, rirb_mask, corb_write, rirb_read;
    bool use_rings;
} HdaController;

/* Only the BSP selects the codec command target. The output lock covers
 * the handoff and the AP's use of the selected PCM ring. */
static bool suspend_audio_prepared;
static HdaController *command, *controllers, *output;
static HdaController *analog_copy;
/* The audio worker observes link progress. Only the BSP updates Settings. */
static bool analog_copy_ready, analog_copy_announced;
static BarePcmCopy analog_fifo;
static int copy_route;
static bool copy_to_analog(int route);
static bool shared_analog, multi_pin_active;
static bool controllers_scanned, output_locked, output_handoff, pcm_handoff_uncertain, display_muted, analog_muted;
typedef struct {
    uint8_t codec, node;
    bool present;
} AnalogJack;
static struct {
    AnalogJack jacks[MAX_ANALOG_JACKS];
    unsigned count;
    bool first_poll;
    uint64_t next_poll;
} analog;
static struct {
    const uint8_t *monitor_id;
    BareDisplayAudioRoute gpu_route;
    const HdaController *intel_display_controller;
    uint64_t next_poll, next_eld;
    unsigned s3_port;
    BareDisplayLink s3_link;
} display;

#define HDA_REG32(controller, offset) (*(volatile uint32_t *)((controller)->mmio + (offset)))
#define REG8(offset) (*(volatile uint8_t *)(command->mmio + (offset)))
#define REG16(offset) (*(volatile uint16_t *)(command->mmio + (offset)))
#define REG32(offset) HDA_REG32(command, offset)

static bool wait_register(unsigned offset, bool word, uint32_t mask, uint32_t expected)
{
    uint64_t until = bare_time_us() + 100000;
    do {
        uint32_t value = word ? REG16(offset) : REG32(offset);
        if ((value & mask) == expected)
            return true;
        cpu_pause();
    } while (bare_time_us() < until);
    return false;
}

static bool immediate_command(uint32_t value, uint32_t *response)
{
    if (!wait_register(HDA_ICIS, true, 1, 0))
        return false;
    REG16(HDA_ICIS) = 2;
    REG32(HDA_ICOI) = value;
    REG16(HDA_ICIS) = 1;
    if (!wait_register(HDA_ICIS, true, 3, 2))
        return false;
    if (response)
        *response = REG32(HDA_ICII);
    REG16(HDA_ICIS) = 2;
    return true;
}

static bool stop_command_dma(void)
{
    REG8(HDA_CORBCTL) = 0;
    REG8(HDA_RIRBCTL) = 0;
    return wait_register(HDA_CORBCTL, true, RING_RUN, 0) &&
           wait_register(HDA_RIRBCTL, true, RING_RUN, 0);
}

static unsigned set_ring_size(unsigned reg)
{
    static const unsigned masks[] = {1, 15, 255};
    const unsigned caps = REG8(reg);
    for (unsigned size = 3; size--;) {
        if (!(caps & (1u << (size + 4))))
            continue;
        REG8(reg) = (uint8_t)size;
        if ((REG8(reg) & 3) == size)
            return masks[size];
    }
    return 0;
}

static bool dma_addressable(uintptr_t start, size_t length, unsigned gcap)
{
    return (gcap & 1) || (uint64_t)start + length - 1 <= UINT32_MAX;
}

static bool start_command_dma(unsigned gcap)
{
    const uint64_t commands = (uintptr_t)command->corb, responses = (uintptr_t)command->rirb;
    if (!dma_addressable(commands, sizeof(command->corb), gcap) || !dma_addressable(responses, sizeof(command->rirb), gcap))
        return false;
    command->corb_mask = set_ring_size(HDA_CORBSIZE);
    command->rirb_mask = set_ring_size(HDA_RIRBSIZE);
    if (!command->corb_mask || !command->rirb_mask)
        return false;

    REG32(HDA_CORBLBASE) = (uint32_t)commands;
    REG32(HDA_CORBUBASE) = (uint32_t)(commands >> 32);
    REG32(HDA_RIRBLBASE) = (uint32_t)responses;
    REG32(HDA_RIRBUBASE) = (uint32_t)(responses >> 32);
    command->corb_write = command->rirb_read = 0;
    REG16(HDA_CORBWP) = 0;
    REG16(HDA_CORBRP) = RING_RESET;
    /* Some controllers clear the reset bit themselves. The pointer must be zero. */
    if (!wait_register(HDA_CORBRP, true, 0xff, 0))
        return false;
    REG16(HDA_CORBRP) = 0;
    REG16(HDA_RIRBWP) = RING_RESET;
    if (!wait_register(HDA_CORBRP, true, RING_RESET | 0xff, 0) ||
        !wait_register(HDA_RIRBWP, true, 0xff, 0))
        return false;
    REG8(HDA_CORBSTS) = CORB_MEMORY_ERROR;
    REG8(HDA_RIRBSTS) = RIRB_INTERRUPT | RIRB_OVERRUN;
    REG16(HDA_RINTCNT) = 1;
    /* Global interrupts remain disabled. RIRB status is polled and acknowledged. */
    REG8(HDA_RIRBCTL) = RING_RUN | RIRB_INTERRUPT | RIRB_OVERRUN;
    REG8(HDA_CORBCTL) = RING_RUN;
    return wait_register(HDA_RIRBCTL, true, RING_RUN, RING_RUN) &&
           wait_register(HDA_CORBCTL, true, RING_RUN, RING_RUN);
}

static bool ring_command(uint32_t value, uint32_t *response)
{
    if (command->command_failed)
        return false;
    const unsigned write = (command->corb_write + 1) & command->corb_mask;
    command->corb[write] = value;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    REG16(HDA_CORBWP) = write;
    command->corb_write = write;

    const uint64_t until = bare_time_us() + 100000;
    do {
        if ((REG8(HDA_CORBSTS) & CORB_MEMORY_ERROR) || (REG8(HDA_RIRBSTS) & RIRB_OVERRUN))
            break;
        const unsigned available = REG16(HDA_RIRBWP) & 0xff;
        if (available > command->rirb_mask)
            break;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        while (command->rirb_read != available) {
            command->rirb_read = (command->rirb_read + 1) & command->rirb_mask;
            const uint32_t extra = command->rirb[command->rirb_read][1];
            if (extra & (1u << 4))
                continue;
            if ((extra & 15) != command->codec)
                goto fail;
            if (response)
                *response = command->rirb[command->rirb_read][0];
            REG8(HDA_RIRBSTS) = RIRB_INTERRUPT;
            return true;
        }
        cpu_pause();
    } while (bare_time_us() < until);
fail:
    return false;
}

static bool verb(unsigned node, unsigned opcode, unsigned payload, uint32_t *response)
{
    const uint32_t value = command->codec << 28 | node << 20 | opcode << 8 | payload;
    if (command->command_failed)
        return false;
    const bool ok = command->use_rings ? ring_command(value, response) : immediate_command(value, response);
    if (!ok)
        command->command_failed = true;
    return ok;
}

static uint32_t parameter(unsigned node, unsigned id)
{
    uint32_t result = 0;
    verb(node, 0xf00, id, &result);
    return result;
}

static bool power_d0(unsigned node, bool verify)
{
    if (!verb(node, 0x705, 0, NULL))
        return false;
    if (!verify)
        return true;
    uint64_t deadline = bare_time_us() + 50000;
    do {
        uint32_t state;
        if (!verb(node, 0xf05, 0, &state) || (state & (1u << 8)))
            return false;
        if (!(state & 0xff))
            return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

static unsigned find_converter(unsigned group, unsigned node, Widget path[], unsigned depth, bool digital)
{
    if (!node || node > 127 || depth == ROUTE_DEPTH)
        return 0;
    for (unsigned i = 0; i < depth; ++i) {
        if (path[i].node == node)
            return 0;
    }
    uint32_t caps = parameter(node, 9);
    path[depth] = (Widget){.node = (uint8_t)node, .caps = caps};
    unsigned type = (caps >> 20) & 15;
    if (type == 0) {
        if (!(caps & 1) || ((caps & (1u << 9)) != 0) != digital)
            return 0;
        if (digital) {
            unsigned source = caps & (1u << 4) ? node : group;
            const unsigned required = (1u << 6) | (1u << 17);
            if ((parameter(source, 0x0a) & required) != required ||
                !(parameter(source, 0x0b) & 1))
                return 0;
        }
        return depth + 1;
    }
    if (!(caps & (1u << 8)) || (type != 2 && type != 3 && type != 4))
        return 0;

    unsigned length = parameter(node, 0x0e);
    bool wide = (length & 0x80) != 0;
    length &= 0x7f;
    unsigned packed = 0, previous = 0, index = 0;
    unsigned bits = wide ? 16 : 8;
    unsigned values = 32 / bits;
    unsigned high = 1u << (bits - 1);
    for (unsigned slot = 0; slot < length; ++slot) {
        if (slot % values == 0 && !verb(node, 0xf02, slot, &packed))
            return 0;
        unsigned entry = packed & (high * 2 - 1);
        packed >>= bits;
        unsigned last = entry & (high - 1);
        unsigned first = entry & high ? previous + 1 : last;
        for (unsigned child = first; child <= last && index < 128; ++child, ++index) {
            unsigned end = find_converter(group, child, path, depth + 1, digital);
            if (end) {
                path[depth].connection = (uint8_t)index;
                return end;
            }
        }
        previous = last;
    }
    return 0;
}

static bool setup_route(unsigned group, const Widget path[], unsigned count, unsigned pin_caps,
                        HdaDisplay link, bool amd, bool recovering)
{
    if (!power_d0(group, link != HDA_NO_DISPLAY))
        return false;
    const bool analog_start = !link && !recovering;
    const unsigned pin = path[0].node, converter = path[count - 1].node;
    /* Keep the analog pin disconnected until the DAC has a valid format
     * and stream. Do not disturb live or display converters. */
    if (analog_start && !verb(pin, 0x707, 0, NULL))
        return false;
    for (unsigned i = 0; i < count; ++i) {
        const Widget *w = &path[i];
        if ((w->caps & (1u << 10)) && !power_d0(w->node, link != HDA_NO_DISPLAY))
            return false;
        if (i + 1 < count && ((w->caps >> 20) & 15) != 2 &&
            !verb(w->node, 0x701, w->connection, NULL))
            return false;
        unsigned amp = (w->caps & (1u << 3)) ? w->node : group;
        if ((w->caps & (1u << 2)) &&
            !verb(w->node, 0x300, 0xb000 | (parameter(amp, 0x12) & 127), NULL))
            return false;
        if (w->caps & (1u << 1)) {
            if (w->connection > 15 ||
                !verb(w->node, 0x300, 0x7000 | (unsigned)w->connection << 8 |
                                      (parameter(amp, 0x0d) & 127), NULL))
                return false;
        }
    }
    if (analog_start && (!verb(converter, 0x200, HDA_PCM_FORMAT, NULL) ||
                         !verb(converter, 0x706, 0x10, NULL)))
        return false;
    if (!link && (pin_caps & (1u << 16)) && !verb(pin, 0x70c, 2, NULL))
        return false;
    if (link && !(amd ? bare_hda_amd_display_setup(verb, pin, converter) :
                       bare_hda_display_setup(verb, pin, converter, link)))
        return false;
    unsigned pin_control = 0x40 | ((pin_caps & 8) ? 0x80 : 0);
    if (!verb(pin, 0x707, link ? 0x40 : pin_control, NULL))
        return false;
    if (analog_start)
        return true;
    if (!recovering)
        return verb(converter, 0x200, HDA_PCM_FORMAT, NULL) &&
               verb(converter, 0x706, 0x10, NULL);
    /* Rewriting a live converter can restart its PCM engine. */
    uint32_t format, stream_channel;
    return verb(converter, 0xa00, 0, &format) &&
           verb(converter, 0xf06, 0, &stream_channel) &&
           (format == HDA_PCM_FORMAT || verb(converter, 0x200, HDA_PCM_FORMAT, NULL)) &&
           (stream_channel == 0x10 || verb(converter, 0x706, 0x10, NULL));
}

static bool route_present(const HdaRoute *route, unsigned pin)
{
    if (route->ddi_pcm)
        return bare_display_ddi_pcm_active(pin - 4);
    return route->amd ? bare_hda_amd_display_present(verb, pin) : bare_hda_display_present(verb, pin);
}

static bool route_enabled(const HdaRoute *route, unsigned pin)
{
    return route->amd ? bare_hda_amd_display_enabled(verb, pin) : bare_hda_display_enabled(verb, pin);
}

static void disable_display_route(const HdaRoute *route, unsigned pin)
{
    if (route->amd) {
        bare_display_dce_pcm_stop(command->pci_address, pin);
        verb(pin, 0x707, 0, NULL);
    } else {
        bare_hda_display_disable(verb, pin);
        if (route->ddi_pcm)
            bare_display_ddi_pcm_stop(pin - 4);
    }
}

static bool quiet_display_output(void)
{
    const HdaRoute *route = &command->route;
    command->codec = route->codec;
    return bare_hda_display_quiet(verb, route->path[0].node, route->path[route->length - 1].node);
}

static bool switch_display_route(const HdaRoute *route, bool live)
{
    const HdaRoute *old = &command->route;
    const unsigned converter = route->path[route->length - 1].node;
    if (old->length &&
        (old->codec != route->codec || old->path[old->length - 1].node != converter)) {
        command->codec = old->codec;
        if (!verb(old->path[old->length - 1].node, 0x706, 0, NULL))
            return false;
    }
    command->codec = route->codec;
    const unsigned pin = route->path[0].node;
    if (!setup_route(route->group, route->path, route->length, route->pin_caps, route->link, route->amd, live) ||
        !route_enabled(route, pin) || !route_present(route, pin) ||
        (route->amd && !bare_display_dce_pcm_start(&display.gpu_route, pin))) {
        disable_display_route(route, pin);
        if (!old->length || old->codec != route->codec || old->path[old->length - 1].node != converter)
            verb(converter, 0x706, 0, NULL);
        return false;
    }
    command->route = *route;
    return true;
}

static bool switch_analog_route(const HdaRoute *route)
{
    const HdaRoute old = command->route;
    const bool was_muted = __atomic_load_n(&analog_muted, __ATOMIC_RELAXED);
    const unsigned converter = route->path[route->length - 1].node;
    const bool same_converter = !was_muted && old.length && old.codec == route->codec &&
                                old.path[old.length - 1].node == converter;
    if (!was_muted && old.length) {
        command->codec = old.codec;
        if (!verb(old.path[0].node, 0x707, 0, NULL))
            return false;
        if (!same_converter && !verb(old.path[old.length - 1].node, 0x706, 0, NULL))
            return false;
    }
    command->codec = route->codec;
    if (setup_route(route->group, route->path, route->length, route->pin_caps,
                    HDA_NO_DISPLAY, false, same_converter)) {
        command->route = *route;
        __atomic_store_n(&analog_muted, false, __ATOMIC_RELEASE);
        bare_serial(was_muted ? "Fenix86: HDA analog output resumed\n" :
                                "Fenix86: HDA analog output switched\n");
        return true;
    }
    if (!command->command_failed) {
        verb(route->path[0].node, 0x707, 0, NULL);
        if (!same_converter)
            verb(converter, 0x706, 0, NULL);
        if (!was_muted && old.length && !command->command_failed) {
            command->codec = old.codec;
            setup_route(old.group, old.path, old.length, old.pin_caps,
                        HDA_NO_DISPLAY, false, same_converter);
        }
    }
    command->codec = route->codec;
    return false;
}

static HdaDisplay display_sink(unsigned pin, unsigned capabilities)
{
    const BareDisplayAudioRoute route = display.gpu_route;
    if (route.link == BARE_DISPLAY_LINK_SILENT)
        return HDA_NO_DISPLAY;
    const uint8_t *monitor_id = display.monitor_id;
    if (route.audio_pci) {
        if (command->pci_address != route.audio_pci)
            return HDA_NO_DISPLAY;
    } else if (display.intel_display_controller && route.port >= 1 && route.port <= 3) {
        /* Intel Core DDI B, C and D use digital codec widgets 5, 6 and 7. */
        if (command != display.intel_display_controller ||
            !(command->intel_display_codecs & (1u << command->codec)) || pin != route.port + 4)
            return HDA_NO_DISPLAY;
        monitor_id = NULL; /* The live port survives a change of monitor. */
    }
    const bool amd = command->amd_display_codecs & (1u << command->codec);
    if (route.amd_pin && !amd)
        return HDA_NO_DISPLAY;
    if (amd) {
        if (!route.audio_pci || (route.link != BARE_DISPLAY_LINK_HDMI && route.link != BARE_DISPLAY_LINK_DP) ||
            (route.amd_pin && pin != route.amd_pin))
            return HDA_NO_DISPLAY;
        if (route.amd_pin)
            monitor_id = NULL; /* The active formatter identifies the physical endpoint. */
    }
    const HdaDisplay sink = amd ? bare_hda_amd_display_sink(verb, pin, capabilities, monitor_id) :
                                 bare_hda_display_sink(verb, pin, capabilities, monitor_id);
    if ((route.link == BARE_DISPLAY_LINK_HDMI && sink != HDA_HDMI) ||
        (route.link == BARE_DISPLAY_LINK_DP && sink != HDA_DISPLAYPORT))
        return HDA_NO_DISPLAY;
    return sink;
}

static bool intel_enable_display_widgets(void)
{
    /* Skylake and Kaby Lake can hide the secondary pins and converters
     * from the widget tree until the codec's vendor control enables them. */
    enum { VENDOR_WIDGET = 8, GET_CONTROL = 0xf81, SET_CONTROL = 0x781, ALL_WIDGETS = 1 };
    uint32_t control, checked;
    if (!verb(VENDOR_WIDGET, GET_CONTROL, 0, &control) || control > UINT8_MAX)
        return false;
    if (control & ALL_WIDGETS)
        return true;
    if (!verb(VENDOR_WIDGET, SET_CONTROL, control | ALL_WIDGETS, NULL) ||
        !verb(VENDOR_WIDGET, GET_CONTROL, 0, &checked) || checked != (control | ALL_WIDGETS))
        return false;
    bare_serial("Fenix86: Intel HDA display widgets enabled\n");
    return true;
}

enum {
    ANALOG_SKIP, ANALOG_UNKNOWN, ANALOG_FIXED, ANALOG_CONNECTED,
    PIN_DETECT = 1u << 2, PIN_TRIGGER = 1u << 1, PIN_NO_DETECT = 1u << 8,
    PIN_EXTERNAL = 0, PIN_UNCONNECTED = 1, PIN_FIXED = 2,
};

/* HP EliteBook 840 G3: firmware can describe the side dock line out
 * as disconnected. Match the Conexant codec and board from the Linux
 * HDA CXT_FIXUP_HP_DOCK table. Only change the local output description.
 * Detection and converter checks still apply. Leave input pins alone. */
static bool output_pin_config(unsigned node, uint32_t *config)
{
    if (!verb(node, 0xf1c, 0, config) || *config == UINT32_MAX)
        return false;
    if (node == 0x16 && command->subsystem == 0x8079103cu &&
        command->codec_ids[command->codec] == 0x14f150f4u)
        *config = 0x21011020u;
    return true;
}

/* Only opt in trigger-capable pins with known presence semantics. */
static bool ad1984_headphones(unsigned node)
{
    return node == 0x11 && command->codec_ids[command->codec] == 0x11d41984u;
}

static bool can_sense_analog(unsigned node, unsigned caps)
{
    if (caps == UINT32_MAX || !(caps & PIN_DETECT))
        return false;
    return !(caps & PIN_TRIGGER) || ad1984_headphones(node);
}

static unsigned analog_pin_priority(unsigned node, unsigned pin_caps, BareHdaAnalogPreference preference)
{
    uint32_t config;
    if (pin_caps == UINT32_MAX || !output_pin_config(node, &config))
        return ANALOG_SKIP;
    const unsigned connection = config >> 30, device = (config >> 20) & 15;
    if (connection == PIN_UNCONNECTED || device > 2)
        return ANALOG_SKIP;
    /* The default device field distinguishes line-out, speaker and headphones. */
    if (preference != BARE_HDA_ANALOG_AUTO && (unsigned)preference != device + BARE_HDA_ANALOG_LINE_OUT)
        return ANALOG_SKIP;
    if (connection == PIN_FIXED || connection == 3)
        return ANALOG_FIXED;
    /* A default-config override, unsupported detection, or a codec that
       requires an explicit impedance trigger cannot certify absence here. */
    if (connection == PIN_EXTERNAL && can_sense_analog(node, pin_caps) &&
        !(config & PIN_NO_DETECT)) {
        uint32_t sense;
        if (verb(node, 0xf09, 0, &sense) && sense != UINT32_MAX)
            return sense >> 31 ? ANALOG_CONNECTED : ANALOG_SKIP;
        if (command->command_failed)
            return ANALOG_SKIP;
    }
    return ANALOG_UNKNOWN;
}

static bool codec_output(bool digital, bool live, HdaRoute *amd_candidate,
                         unsigned analog_priority, BareHdaAnalogPreference preference)
{
    if (digital) {
        const unsigned codec = 1u << command->codec;
        if ((command->intel_display_codecs & codec) && !(command->intel_widget_refusals & codec) &&
            !intel_enable_display_widgets())
            command->intel_widget_refusals |= codec;
    }
    uint32_t groups = parameter(0, 4);
    unsigned first_group = (groups >> 16) & 255;
    for (unsigned group = first_group; group < first_group + (groups & 255) && group < 128; ++group) {
        if ((parameter(group, 5) & 255) != 1)
            continue;
        /* A sleeping analog function group can report no plug until
         * after the first route has been enabled. Wake it before ranking
         * outputs, so the first jack scan cannot swallow that transition. */
        if (!digital && !live && analog_priority == ANALOG_CONNECTED) {
            if (!power_d0(group, false))
                continue;
            /* Prime AD1984 jack detection once before playback. Repeating
             * the impedance trigger while playing creates audible ticks.
             * Subsequent polls only read the presence bit. */
            const unsigned bit = 1u << command->codec;
            if (!(command->jack_primed & bit) && ad1984_headphones(0x11)) {
                unsigned caps = parameter(0x11, 0x0c);
                uint32_t cfg;
                if (caps != UINT32_MAX && (caps & (PIN_TRIGGER | PIN_DETECT)) ==
                    (PIN_TRIGGER | PIN_DETECT) && output_pin_config(0x11, &cfg) &&
                    (cfg >> 30) == PIN_EXTERNAL && ((cfg >> 20) & 15) == 2 &&
                    !(cfg & PIN_NO_DETECT)) {
                    if (!verb(0x11, 0x709, 0, NULL))
                        continue;
                    command->jack_primed |= bit;
                }
            }
            const uint64_t settle = bare_time_us() + 30000;
            while (bare_time_us() < settle)
                cpu_pause();
        }
        unsigned nodes = parameter(group, 4);
        unsigned first_node = (nodes >> 16) & 255;
        for (unsigned node = first_node; node < first_node + (nodes & 255) && node < 128; ++node) {
            unsigned caps = parameter(node, 9);
            if (((caps >> 20) & 15) != 4 || ((caps & (1u << 9)) != 0) != digital)
                continue;
            unsigned pin_caps = parameter(node, 0x0c);
            if (!(pin_caps & 16) || (digital && !bare_hda_display_capable(pin_caps)))
                continue;
            if (digital && live && !amd_candidate && command->route.length &&
                command->route.codec == command->codec && command->route.path[0].node == node)
                continue;

            const bool coffee_hdmi = digital && display.gpu_route.link == BARE_DISPLAY_LINK_HDMI &&
                display.gpu_route.port == 3 && command->codec_ids[command->codec] == 0x8086280bu;
            const bool ddi_pin = digital && command == display.intel_display_controller &&
                (display.gpu_route.link == BARE_DISPLAY_LINK_DP || coffee_hdmi) &&
                node == display.gpu_route.port + 4;
            HdaDisplay link = HDA_NO_DISPLAY;
            if (digital) {
                if (!power_d0(group, true) || ((caps & (1u << 10)) && !power_d0(node, true)))
                    continue;
                link = display_sink(node, pin_caps);
                if (!link && command->capable && !ddi_pin)
                    continue;
            } else if (analog_pin_priority(node, pin_caps, preference) != analog_priority) {
                continue;
            }
            HdaRoute route = {.codec = command->codec, .group = group, .pin_caps = pin_caps,
                              .link = link, .amd = amd_candidate != NULL};
            uint32_t pin_config;
            route.headphones = !digital && output_pin_config(node, &pin_config) &&
                               ((pin_config >> 20) & 15) == 2;
            route.length = find_converter(group, node, route.path, 0, digital);
            if (!route.length)
                continue;
            if (!digital) {
                if (live) {
                    const HdaRoute *old = &command->route;
                    if (!__atomic_load_n(&analog_muted, __ATOMIC_RELAXED) && old->length &&
                        old->codec == route.codec && old->path[0].node == route.path[0].node &&
                        old->path[old->length - 1].node == route.path[route.length - 1].node)
                        return true;
                    if (switch_analog_route(&route))
                        return true;
                    if (command->command_failed)
                        return false;
                    continue;
                }
                if (setup_route(group, route.path, route.length, pin_caps, link, false, false)) {
                    command->route = route;
                    return true;
                }
                if (command->command_failed)
                    return false;
                continue;
            }
            command->capable = true;
            if (amd_candidate) {
                if (!link)
                    continue;
                if (amd_candidate->length)
                    return true; /* More than one eligible endpoint. */
                *amd_candidate = route;
                continue;
            }
            /* Some Skylake firmware leaves the DP audio pin disabled. Use
             * the actual sink EDID only on the matching Intel codec/port,
             * and never override a firmware-provided ELD or S3 handoff. */
            if (!link && !display.s3_port && ddi_pin && !display.gpu_route.audio_pci &&
                (coffee_hdmi || command->codec_ids[command->codec] == 0x80862809) &&
                (pin_caps & (1u << (coffee_hdmi ? 7 : 24))) && !bare_hda_display_present(verb, node) &&
                bare_display_ddi_pcm_start(display.gpu_route.port)) {
                route.ddi_pcm = true;
                route.link = link = coffee_hdmi ? HDA_HDMI : HDA_DISPLAYPORT;
            }
            if (link && switch_display_route(&route, live))
                return true;
            if (route.ddi_pcm)
                bare_display_ddi_pcm_stop(node - 4);
            command->codec = route.codec;
        }
    }
    return false;
}

static bool choose_amd_output(HdaRoute *route)
{
    *route = (HdaRoute){0};
    for (unsigned address = 0; address < 15 && !command->command_failed; ++address) {
        if (!(command->amd_display_codecs & (1u << address)))
            continue;
        command->codec = address;
        if (codec_output(true, false, route, ANALOG_SKIP, BARE_HDA_ANALOG_AUTO))
            return false;
    }
    return route->length && !command->command_failed;
}

static bool find_codec_output(unsigned codecs, bool digital, bool live, BareHdaAnalogPreference preference)
{
    if (digital && command->amd_display_codecs && display.gpu_route.audio_pci == command->pci_address) {
        HdaRoute route;
        return choose_amd_output(&route) && switch_display_route(&route, live);
    }
    const unsigned first_priority = digital ? ANALOG_SKIP : ANALOG_CONNECTED;
    /* A preference is satisfied only by a fixed or positively detected pin.
       Automatic fallback retains the existing best-effort unknown tier. */
    const unsigned last_priority = digital ? ANALOG_SKIP :
                                   preference == BARE_HDA_ANALOG_AUTO ? ANALOG_UNKNOWN : ANALOG_FIXED;
    for (unsigned priority = first_priority;; --priority) {
        for (unsigned address = 0; address < 15 && !command->command_failed; ++address) {
            if (!(codecs & (1u << address)) || (digital && (command->amd_display_codecs & (1u << address))))
                continue;
            command->codec = address;
            if (codec_output(digital, live, NULL, priority, preference))
                return true;
        }
        if (priority == last_priority || command->command_failed)
            break;
    }
    return false;
}

uintptr_t bare_hda_base(BarePci device, bool high_mmio)
{
    return bare_pci_mmio(device, 0x10, BARE_HDA_MMIO_BYTES, high_mmio);
}

/* ICH8 may boot with No Snoop enabled. Our PCM periods are write-back
 * memory, so the DMA engine must observe CPU writes before reusing them.
 * Change only Device Control, leaving the adjacent status word untouched. */
static bool hda_coherent_dma(BarePci dev)
{
    enum { DEVICE_CONTROL = 0x78, NO_SNOOP = 1u << 11 };
    uint32_t id = bare_pci_read(dev, 0);
    if (id != 0x284b8086u)
        return id != UINT32_MAX;
    uint16_t control = (uint16_t)bare_pci_read(dev, DEVICE_CONTROL);
    if (control == UINT16_MAX)
        return false;
    if (!(control & NO_SNOOP))
        return true;
    bare_pci_write16(dev, DEVICE_CONTROL, (uint16_t)(control & ~NO_SNOOP));
    return !(bare_pci_read(dev, DEVICE_CONTROL) & NO_SNOOP);
}

static bool prepare_controller(BarePci dev)
{
    /* Firmware may assign a BAR but leave Memory Space disabled.
     * Enable register access only. Bus mastering is requested after
     * controller reset and codec discovery below. */
    const uint32_t pci_command = bare_pci_read(dev, 4);
    if (pci_command == UINT32_MAX) return false;
    if (!(pci_command & 2u)) {
        bare_pci_set_command(dev, (uint16_t)pci_command | 2u);
        const uint32_t checked = bare_pci_read(dev, 4);
        if (checked == UINT32_MAX || !(checked & 2u)) return false;
    }
    REG32(HDA_INTCTL) = 0;
    if (!stop_command_dma())
        return false;
    const unsigned capabilities = REG16(HDA_GCAP);
    const unsigned streams = (capabilities >> 12) + ((capabilities >> 8) & 15) + ((capabilities >> 3) & 31);
    for (unsigned i = 0; i < streams; ++i) {
        const unsigned control = 0x80 + i * 0x20 + SD_CTL;
        REG8(control) &= (uint8_t)~RING_RUN;
        if (!wait_register(control, true, RING_RUN, 0))
            return false;
    }
    command->jack_primed = 0;
    REG32(HDA_GCTL) = 0;
    if (!wait_register(HDA_GCTL, false, 1, 0))
        return false;
    uint64_t until = bare_time_us() + 100;
    while (bare_time_us() < until)
        cpu_pause();
    REG32(HDA_GCTL) = 1;
    if (!wait_register(HDA_GCTL, false, 1, 1))
        return false;
    until = bare_time_us() + 2000;
    while (bare_time_us() < until)
        cpu_pause();

    unsigned gcap = REG16(HDA_GCAP);
    if (!(gcap & 0xf000))
        return false;
    const unsigned index = (gcap >> 8) & 15;
    command->stream = HDA_STREAM_BASE + index * HDA_STREAM_STRIDE;
    command->codecs = REG16(HDA_STATESTS) & 0x7fff;
    if (!command->codecs || !hda_coherent_dma(dev))
        return false;
    /* Enable PCI Bus Mastering only after controller reset and codec discovery succeed. */
    bare_pci_enable_dma(dev);
    const uintptr_t positions = (uintptr_t)command->position_buffer;
    if (dma_addressable(positions, sizeof(command->position_buffer), gcap)) {
        /* Set the base before any controller DMA engine starts. */
        const uint32_t low = (uint32_t)positions | HDA_POSITION_ENABLE;
        const uint32_t high = (uint32_t)((uint64_t)positions >> 32);
        if (gcap & 1)
            REG32(HDA_DPUBASE) = high;
        REG32(HDA_DPLBASE) = low;
        command->dma_position = &command->position_buffer[index][0];
        command->use_position_hint = REG32(HDA_DPLBASE) == low && REG32(HDA_DPUBASE) == high;
    }
    command->use_rings = start_command_dma(gcap);
    if (command->use_rings || stop_command_dma())
        return true;
    bare_pci_set_command(dev, (uint16_t)bare_pci_read(dev, 4) & (uint16_t)~4u);
    return false;
}

static bool analog_detected, digital_detected;

/* Inventory converter paths while the BSP owns the command interface.
 * Do not change routing or start another DMA engine here. */
static void inventory_pins(void)
{
    unsigned groups = parameter(0, 4), first = (groups >> 16) & 255;
    for (unsigned group = first; group < first + (groups & 255) && group < 128; ++group) {
        if ((parameter(group, 5) & 255) != 1) continue;
        unsigned nodes = parameter(group, 4), start = (nodes >> 16) & 255;
        for (unsigned n = start; n < start + (nodes & 255) && n < 128; ++n) {
            unsigned caps = parameter(n, 9);
            if (((caps >> 20) & 15) != 4) continue;
            unsigned pin = parameter(n, 12);
            if (!(pin & 16)) continue;
            if (caps & (1u << 9)) {
                if (bare_hda_display_capable(pin) && bare_hda_display_present(verb, n))
                    digital_detected = true;
            } else if (analog_pin_priority(n, pin, BARE_HDA_ANALOG_AUTO) != ANALOG_SKIP) {
                analog_detected = true;
            }
        }
    }
}

static void read_display_codecs(BarePci device)
{
    command->intel_display_codecs = 0;
    command->intel_widget_refusals = 0;
    command->subsystem = bare_pci_read(device, 0x2c);
    command->amd_display_codecs = 0;
    command->nv_display_codecs = 0;
    const unsigned vendor = (uint16_t)bare_pci_read(device, 0);
    const bool intel = device.address == 0x8000fb00u && vendor == 0x8086u;
    for (unsigned codec = 0; codec < 15; ++codec) {
        if (!(command->codecs & (1u << codec)))
            continue;
        command->codec = codec;
        const uint32_t id = parameter(0, 0);
        if (id && id != UINT32_MAX) {
            command->codec_ids[codec] = id;
            if (bare_settings_machine()) inventory_pins();
        }
        if (intel && ((id & 0xFFFF0000u) == 0x80860000u) &&
            (id & 0xFFFFu) >= 0x2809u && (id & 0xFFFFu) <= 0x281fu)
            command->intel_display_codecs |= 1u << codec;
        if (vendor == 0x1002u && id == 0x1002aa01u && bare_hda_amd_display_codec(id, parameter(0, 2)))
            command->amd_display_codecs |= 1u << codec;
        if (vendor == 0x10deu && (id >> 16) == 0x10deu)
            command->nv_display_codecs |= 1u << codec;
    }
}

static void scan_controllers(bool high_mmio)
{
    if (controllers_scanned)
        return;
    controllers_scanned = true;
    BarePci device;
    unsigned cursor = 0;
    HdaController **tail = &controllers;
    while (bare_pci_next(0x0403, &cursor, &device)) {
        uintptr_t base = bare_hda_base(device, high_mmio);
        if (!base)
            continue;
        command = aligned_alloc(128, sizeof(*command));
        if (!command)
            break;
        memset(command, 0, sizeof(*command));
        command->mmio = (void *)base;
        command->pci_address = device.address;
        if (prepare_controller(device)) {
            read_display_codecs(device);
            *tail = command;
            tail = &command->next;
        } else if (stop_command_dma()) {
            if (command->dma_position)
                REG32(HDA_DPLBASE) = 0;
            if (!command->dma_position || !(REG32(HDA_DPLBASE) & HDA_POSITION_ENABLE))
                free(((void **)command)[-1]);
        }
        /* If stop failed, the hardware may still own the DMA memory. */
    }
    command = NULL;
}

/* Inventory uses the IDs cached at startup. Never send verbs from the UI. */
uint32_t bare_hda_codec_id(BarePci device, unsigned address)
{
    for (const HdaController *c = controllers; c; c = c->next)
        if (c->pci_address == device.address && address < 15)
            return c->codec_ids[address];
    return 0;
}

static void report_transport(void)
{
    bare_serial(command->use_rings ? "Fenix86: HDA codec configured through CORB/RIRB\n" :
                                   "Fenix86: HDA codec configured through immediate commands\n");
}

/* AMD display HDA may fetch individual stale cache lines from the previous
 * lap of the PCM ring. Publish completed samples only after the final gain
 * and mute operations. The analog codec uses a separate DMA buffer. */
static unsigned display_pcm_cache_line(void)
{
    uint32_t cpu[4];
    cpuid(1, 0, cpu);
    const unsigned required = (1u << 19) | (1u << 26); /* CLFLUSH and SSE2 (MFENCE) */
    if ((cpu[3] & required) != required)
        return 0;
    const unsigned line = ((cpu[1] >> 8) & 255u) * 8u;
    return line && line <= 128 && !(line & (line - 1)) ? line : 0;
}

static void publish_pcm(HdaController *c, unsigned period)
{
    const unsigned line = c->pcm_cache_line;
    if (!line) return;
    const uint8_t *base = (const uint8_t *)c->pcm[period];
    for (unsigned offset = 0; offset < PERIOD_BYTES; offset += line)
        __asm__ volatile ("clflush (%0)" :: "r"(base + offset) : "memory");
    __asm__ volatile ("mfence" ::: "memory");
}

static bool configure_pcm(void)
{
    const unsigned stream = command->stream;
    if (!command->list)
        command->list = aligned_alloc(128, PERIODS * sizeof(*command->list));
    if (!command->pcm)
        command->pcm = aligned_alloc(128, PERIODS * sizeof(*command->pcm));
    const unsigned gcap = REG16(HDA_GCAP);
    if (!command->list || !command->pcm ||
        !dma_addressable((uintptr_t)command->list, PERIODS * sizeof(*command->list), gcap) ||
        !dma_addressable((uintptr_t)command->pcm, PERIODS * sizeof(*command->pcm), gcap))
        return false;

    REG8(stream + SD_CTL) = 0;
    if (!wait_register(stream + SD_CTL, true, RING_RUN, 0))
        return false;
    REG8(stream + SD_CTL) = 1;
    if (!wait_register(stream + SD_CTL, true, 1, 1))
        return false;
    REG8(stream + SD_CTL) = 0;
    if (!wait_register(stream + SD_CTL, true, 1, 0))
        return false;

    command->pcm_cache_line = command->route.amd ? display_pcm_cache_line() : 0;
    memset(command->pcm, 0, PERIODS * sizeof(*command->pcm));
    for (unsigned i = 0; i < PERIODS; ++i)
        publish_pcm(command, i);
    for (unsigned i = 0; i < PERIODS; ++i)
        command->list[i] = (Descriptor){(uintptr_t)command->pcm[i], PERIOD_BYTES, 0};
    REG8(stream + SD_CTL + 2) = 0x10;
    REG8(stream + SD_STS) = 0x1c;
    REG32(stream + SD_CBL) = PERIODS * PERIOD_BYTES;
    REG16(stream + SD_LVI) = PERIODS - 1;
    REG16(stream + SD_FMT) = HDA_PCM_FORMAT;
    command->refill_margin = PERIOD_BYTES + REG16(stream + SD_FIFOS) + 1u;
    REG32(stream + SD_BDL) = (uint32_t)(uintptr_t)command->list;
    REG32(stream + SD_BDL + 4) = (uint32_t)((uint64_t)(uintptr_t)command->list >> 32);
    command->played = 0;
    command->next_bsp_poll = 0;
    command->refill_pending = false;
    command->watched_lpib = 0;
    command->last_dma_position = command->dma_position ? *command->dma_position : 0;
    command->watched_position = command->last_dma_position;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return true;
}

static bool output_try_lock(void)
{
    return !__atomic_exchange_n(&output_locked, true, __ATOMIC_ACQUIRE);
}

static void output_unlock(void)
{
    __atomic_store_n(&output_locked, false, __ATOMIC_RELEASE);
}

static bool set_pcm_running(bool run)
{
    const unsigned ctl = command->stream + SD_CTL;
    REG8(ctl) = run ? RING_RUN : 0;
    return wait_register(ctl, true, RING_RUN, run ? RING_RUN : 0);
}

static void scan_analog_jacks(void)
{
    memset(&analog, 0, sizeof(analog));
    analog.first_poll = true;
    if (!command || command->command_failed || command->route.link != HDA_NO_DISPLAY)
        return;
    for (unsigned address = 0; address < 15 && !command->command_failed; ++address) {
        if (!(command->codecs & (1u << address)))
            continue;
        command->codec = address;
        const uint32_t groups = parameter(0, 4);
        const unsigned first_group = (groups >> 16) & 255;
        for (unsigned group = first_group; group < first_group + (groups & 255) && group < 128; ++group) {
            if ((parameter(group, 5) & 255) != 1)
                continue;
            const unsigned nodes = parameter(group, 4);
            const unsigned first_node = (nodes >> 16) & 255;
            for (unsigned node = first_node; node < first_node + (nodes & 255) && node < 128; ++node) {
                const unsigned caps = parameter(node, 9);
                if (((caps >> 20) & 15) != 4 || (caps & (1u << 9)))
                    continue;
                const unsigned pin_caps = parameter(node, 0x0c);
                if (pin_caps == UINT32_MAX || !(pin_caps & 16) ||
                    !can_sense_analog(node, pin_caps))
                    continue;
                uint32_t config = 0;
                if (!output_pin_config(node, &config))
                    continue;
                if ((config >> 30) != PIN_EXTERNAL || ((config >> 20) & 15) > 2 || (config & PIN_NO_DETECT))
                    continue;
                uint32_t sense = 0;
                if (!verb(node, 0xf09, 0, &sense) || sense == UINT32_MAX)
                    continue;
                if (analog.count < MAX_ANALOG_JACKS)
                    analog.jacks[analog.count++] = (AnalogJack){
                        .codec = (uint8_t)address, .node = (uint8_t)node, .present = (sense >> 31) != 0
                    };
            }
        }
    }
    if (analog.count && !command->command_failed)
        analog.next_poll = bare_time_us() + ANALOG_POLL_US;
}

static bool start_pcm(PC *pc, bool digital)
{
    if (!configure_pcm())
        goto fail;
    HdaController *target = command;
    __atomic_store_n(&output_handoff, true, __ATOMIC_RELEASE);
    const uint64_t deadline = bare_time_us() + 100000;
    while (!output_try_lock()) {
        if (bare_time_us() >= deadline) {
            __atomic_store_n(&output_handoff, false, __ATOMIC_RELEASE);
            goto fail;
        }
        cpu_pause();
    }
    HdaController *old = output;
    if (old) {
        command = old;
        if (!set_pcm_running(false)) {
            set_pcm_running(true);
            command = target;
            output_unlock();
            __atomic_store_n(&output_handoff, false, __ATOMIC_RELEASE);
            display.next_poll = bare_time_us() + DISPLAY_ELD_US;
            goto disable_target;
        }
    } else {
        bare_audio_bind(pc);
    }
    command = target;
    if (digital && display.s3_port && !bare_display_ddi_s3_audio_ready(display.s3_port, display.s3_link)) {
        output_unlock();
        __atomic_store_n(&output_handoff, false, __ATOMIC_RELEASE);
        goto disable_target;
    }
    if (!set_pcm_running(true)) {
        /* Confirm the new stream stopped before restoring the old one. */
        const bool stopped = set_pcm_running(false);
        pcm_handoff_uncertain = !stopped;
        if (old && stopped) {
            command = old;
            set_pcm_running(true);
        }
        command = target;
        output_unlock();
        __atomic_store_n(&output_handoff, false, __ATOMIC_RELEASE);
        goto fail;
    }
    output = target;
    __atomic_store_n(&display_muted, false, __ATOMIC_RELEASE);
    output_unlock();
    __atomic_store_n(&output_handoff, false, __ATOMIC_RELEASE);
    report_transport();
    if (digital) {
        const uint64_t now = bare_time_us();
        display.next_poll = now + DISPLAY_POLL_US;
        display.next_eld = now + DISPLAY_ELD_US;
    } else {
        __atomic_store_n(&analog_muted, false, __ATOMIC_RELEASE);
        scan_analog_jacks();
    }
    if (old)
        bare_serial("Fenix86: HDA PCI controller switched\n");
    bare_serial(target->route.link == HDA_HDMI ? "Fenix86: HDA HDMI PCM started\n" :
                target->route.link == HDA_DISPLAYPORT ? "Fenix86: HDA DisplayPort PCM started\n" :
                                                        "Fenix86: HDA analog PCM started\n");
    return true;

fail:
    command->pcm_failed = true;
disable_target:
    if (digital) {
        if (display.s3_port && !pcm_handoff_uncertain) {
            if (!quiet_display_output()) {
                pcm_handoff_uncertain = true;
                bare_serial(display.s3_link == BARE_DISPLAY_LINK_HDMI ?
                            "Fenix86: S3 HDMI HDA mute could not be verified\n" :
                            "Fenix86: S3 DisplayPort HDA mute could not be verified\n");
            }
        } else {
            command->codec = command->route.codec;
            disable_display_route(&command->route, command->route.path[0].node);
        }
    }
    return false;
}

static BareHdaAnalogPreference analog_preference;

static bool select_controller_output(PC *pc, bool digital, bool *capable, BareHdaAnalogPreference preference)
{
    for (command = controllers; command && !pcm_handoff_uncertain; command = command->next) {
        if (command == output || command == analog_copy || command->pcm_failed || command->command_failed ||
            (digital && display.s3_port &&
             (command != display.intel_display_controller || !command->intel_display_codecs)))
            continue;
        if (find_codec_output(command->codecs, digital, false, preference) && start_pcm(pc, digital))
            return true;
        if (capable && command->capable && !command->pcm_failed && !command->command_failed)
            *capable = true;
    }
    return false;
}

static bool select_output(PC *pc, bool digital, bool *capable)
{
    if (!digital && analog_preference != BARE_HDA_ANALOG_AUTO) {
        if (select_controller_output(pc, false, capable, analog_preference)) {
            bare_serial("Fenix86: HDA preferred analog output selected\n");
            return true;
        }
        if (pcm_handoff_uncertain)
            return false;
        bare_serial("Fenix86: HDA preferred analog output unavailable; using automatic selection\n");
    }
    return select_controller_output(pc, digital, capable, BARE_HDA_ANALOG_AUTO);
}

static bool bare_hda_start(PC *pc, bool high_mmio, bool digital, const uint8_t *monitor_id,
                           bool wait_for_display)
{
    memset(&display, 0, sizeof(display));
    memset(&analog, 0, sizeof(analog));
    __atomic_store_n(&analog_muted, false, __ATOMIC_RELEASE);
    display.monitor_id = monitor_id;
    scan_controllers(high_mmio);
    if (digital) {
        display.gpu_route = bare_display_audio_route();
        /* Allow a cold Radeon HDMI clock to qualify before falling back to
         * analog. Never delay other GPUs or poll for a missing connector. */
        if (bare_display_dce_clock_pending()) {
            for (unsigned i = 0; i < 4 && bare_display_dce_clock_pending(); ++i) {
                const uint64_t deadline = bare_time_us() + 210000;
                while (bare_time_us() < deadline)
                    cpu_pause();
                display.gpu_route = bare_display_audio_route();
            }
        }
        for (command = controllers; command; command = command->next)
            if (command->intel_display_codecs) {
                display.intel_display_controller = command;
                break;
            }
    }
    bool capable = false;
    if (select_output(pc, digital, &capable))
        return true;
    if (wait_for_display && capable) {
        display.next_poll = bare_time_us() + DISPLAY_POLL_US;
        bare_serial("Fenix86: HDA waiting for a compatible display sink\n");
    }
    return false;
}

static void mute_display(const HdaRoute *route, unsigned pin)
{
    const bool was_muted = __atomic_load_n(&display_muted, __ATOMIC_RELAXED);
    __atomic_store_n(&display_muted, true, __ATOMIC_RELEASE);
    if (!was_muted) {
        disable_display_route(route, pin);
        bare_serial("Fenix86: HDA display audio muted\n");
    }
}

static void poll_amd_display(const HdaRoute *old, unsigned pin, bool muted, bool changed, uint64_t now)
{
    if (!muted && !changed && now < display.next_eld && route_present(old, pin))
        return;
    display.next_eld = now + DISPLAY_ELD_US;
    HdaRoute next;
    const bool selected = choose_amd_output(&next);
    command->codec = old->codec;
    if (selected && !muted && next.codec == old->codec && next.path[0].node == pin &&
        next.link == old->link && route_enabled(old, pin))
        return;
    mute_display(old, pin);
    if (selected && switch_display_route(&next, true)) {
        __atomic_store_n(&display_muted, false, __ATOMIC_RELEASE);
        bare_serial(next.link == HDA_HDMI ? "Fenix86: HDA HDMI audio resumed\n" :
                                          "Fenix86: HDA DisplayPort audio resumed\n");
    }
}

static void mute_analog(void)
{
    const bool was_muted = __atomic_load_n(&analog_muted, __ATOMIC_RELAXED);
    __atomic_store_n(&analog_muted, true, __ATOMIC_RELEASE);
    if (!was_muted) {
        if (command->route.length && !command->command_failed) {
            command->codec = command->route.codec;
            verb(command->route.path[0].node, 0x707, 0, NULL);
            verb(command->route.path[command->route.length - 1].node, 0x706, 0, NULL);
        }
        bare_serial("Fenix86: HDA analog output muted\n");
    }
}

static void reselect_analog_output(void)
{
    if (analog_preference != BARE_HDA_ANALOG_AUTO &&
        find_codec_output(command->codecs, false, true, analog_preference))
        return;
    if (command->command_failed) {
        analog.next_poll = 0;
        return;
    }
    if (!find_codec_output(command->codecs, false, true, BARE_HDA_ANALOG_AUTO)) {
        if (command->command_failed)
            analog.next_poll = 0;
        else
            mute_analog();
    }
}

static void poll_analog_jacks(void)
{
    command = analog_copy ? analog_copy : output;
    if (!command || command->route.link != HDA_NO_DISPLAY || command->command_failed || !analog.count) {
        analog.next_poll = 0;
        return;
    }
    /* Jack state may already have changed between route selection and
     * scan_analog_jacks(). Reconcile once even without a new edge. */
    bool changed = analog.first_poll;
    analog.first_poll = false;
    for (unsigned i = 0; i < analog.count; ++i) {
        command->codec = analog.jacks[i].codec;
        uint32_t sense = 0;
        if (!verb(analog.jacks[i].node, 0xf09, 0, &sense)) {
            analog.next_poll = 0;
            return;
        }
        if (sense == UINT32_MAX)
            continue;
        const bool present = (sense >> 31) != 0;
        if (present != analog.jacks[i].present) {
            analog.jacks[i].present = present;
            changed = true;
        }
    }
    if (!changed)
        return;
    reselect_analog_output();
}

void bare_audio_set_analog_preference(BareHdaAnalogPreference preference)
{
    analog_preference = preference;
    if (multi_pin_active) return;
    if (pcm_handoff_uncertain)
        return;
    command = analog_copy ? analog_copy : output;
    if (!command || command->route.link != HDA_NO_DISPLAY || command->command_failed) {
        command = NULL;
        return;
    }
    reselect_analog_output();
    command = NULL;
}

/* The BSP owns codec commands even when an AP services the PCM DMA stream. */
#include "hda_outputs.h"

BareAudioPollResult bare_audio_poll(PC *pc, uint64_t now)
{
    if (pcm_handoff_uncertain)
        return BARE_AUDIO_NO_HANDOFF;
    update_outputs(now);
    if (sinks.owner && sinks.owner == output && sinks.display_off)
        return BARE_AUDIO_NO_HANDOFF;
    if (analog.next_poll && now >= analog.next_poll) {
        analog.next_poll = now + ANALOG_POLL_US;
        poll_analog_jacks();
    }
    if (!display.next_poll || now < display.next_poll)
        return BARE_AUDIO_NO_HANDOFF;
    display.next_poll = now + DISPLAY_POLL_US;
    if (display.s3_port && !bare_display_ddi_s3_audio_ready(display.s3_port, display.s3_link))
        return BARE_AUDIO_NO_HANDOFF;
    const BareDisplayAudioRoute gpu_route = bare_display_audio_route();
    if (display.s3_port && (gpu_route.link != display.s3_link || gpu_route.port != display.s3_port))
        return BARE_AUDIO_NO_HANDOFF;
    const bool link_changed = gpu_route.link != display.gpu_route.link ||
                              gpu_route.port != display.gpu_route.port ||
                              gpu_route.audio_pci != display.gpu_route.audio_pci ||
                              gpu_route.amd_pin != display.gpu_route.amd_pin ||
                              gpu_route.connector.object_id != display.gpu_route.connector.object_id;
    display.gpu_route = gpu_route;
    command = output;
    if (!command) {
        const bool resumed = select_output(pc, true, NULL);
        if (resumed && display.s3_port) {
            display.s3_port = 0;
            bare_serial(display.s3_link == BARE_DISPLAY_LINK_HDMI ? "Fenix86: S3 HDMI HDA PCM reselected\n" :
                                                                   "Fenix86: S3 DisplayPort HDA PCM reselected\n");
            return BARE_AUDIO_S3_HANDOFF;
        }
        return resumed ? BARE_AUDIO_HANDOFF : BARE_AUDIO_NO_HANDOFF;
    }

    HdaRoute route = command->route;
    command->codec = route.codec;
    const unsigned pin = route.path[0].node;
    const bool muted = __atomic_load_n(&display_muted, __ATOMIC_RELAXED);
    if (route.amd) {
        poll_amd_display(&route, pin, muted, link_changed, now);
        return BARE_AUDIO_NO_HANDOFF;
    }
    HdaDisplay link = HDA_NO_DISPLAY;
    if (route.ddi_pcm) {
        if (!muted && !link_changed && route_present(&route, pin)) {
            if (now < display.next_eld)
                return BARE_AUDIO_NO_HANDOFF;
            display.next_eld = now + DISPLAY_ELD_US;
            uint8_t edid[256];
            BareDisplayLink source;
            if (bare_display_ddi_edid(edid, &source) == 256 && source == display.gpu_route.link &&
                bare_hda_cta_stereo(edid + 128) && bare_hda_display_enabled(verb, pin))
                return BARE_AUDIO_NO_HANDOFF;
        }
    } else if (bare_hda_display_present(verb, pin)) {
        if (!muted && !link_changed && now < display.next_eld)
            return BARE_AUDIO_NO_HANDOFF;
        display.next_eld = now + DISPLAY_ELD_US;
        link = display_sink(pin, route.pin_caps);
        if (!muted && link && link == route.link && bare_hda_display_enabled(verb, pin))
            return BARE_AUDIO_NO_HANDOFF;
    }
    mute_display(&route, pin);

    route.link = link;
    if ((!link || !switch_display_route(&route, true)) &&
        !find_codec_output(command->codecs, true, true, BARE_HDA_ANALOG_AUTO)) {
        if (select_output(pc, true, NULL))
            bare_serial(output->route.link == HDA_HDMI ? "Fenix86: HDA HDMI audio resumed\n" :
                                                        "Fenix86: HDA DisplayPort audio resumed\n");
        return BARE_AUDIO_NO_HANDOFF;
    }

    display.next_eld = now + DISPLAY_ELD_US;
    __atomic_store_n(&display_muted, false, __ATOMIC_RELEASE);
    bare_serial(command->route.link == HDA_HDMI ? "Fenix86: HDA HDMI audio resumed\n" :
                                                 "Fenix86: HDA DisplayPort audio resumed\n");
    return BARE_AUDIO_NO_HANDOFF;
}

/* The BSP owns the device model and mixer. The AP only copies finished
 * periods into the host DMA buffers. Each index has a single writer. */
enum { STAGED_RING_SIZE = 8, HDA_STAGED_PERIODS = 3, AC97_STAGED_PERIODS = 2 };
static int16_t staged[STAGED_RING_SIZE][FRAMES * 2];
static unsigned staged_read, staged_write;

static bool staged_ready(void)
{
    return __atomic_load_n(&staged_read, __ATOMIC_RELAXED) !=
           __atomic_load_n(&staged_write, __ATOMIC_ACQUIRE);
}

/* The position buffer is only a wake hint. A fresh LPIB read still
 * decides which link periods are safe to refill. */
static bool position_needs_poll(HdaController *controller)
{
    if (!controller->use_position_hint)
        return true;
    const unsigned hint = *controller->dma_position;
    if (hint >= PERIODS * PERIOD_BYTES) {
        controller->use_position_hint = false;
        return true;
    }
    const bool advanced = hint != controller->last_dma_position;
    controller->last_dma_position = hint;
    return advanced || (controller->refill_pending && staged_ready());
}

static void check_position_hint(uint64_t now)
{
    HdaController *controller = output;
    if (!controller || now < controller->next_bsp_poll || !output_try_lock())
        return;
    if (controller->use_position_hint) {
        const unsigned span = PERIODS * PERIOD_BYTES;
        const unsigned hint = *controller->dma_position;
        const unsigned lpib = HDA_REG32(controller, controller->stream + SD_LPIB);
        if (hint != controller->watched_position && hint < span && lpib < span) {
            controller->watched_position = hint;
            controller->watched_lpib = lpib;
        } else if (hint >= span || (lpib < span &&
                   (lpib + span - controller->watched_lpib) % span >= PERIOD_BYTES)) {
            controller->use_position_hint = false;
        } else if (lpib < span && lpib != controller->watched_lpib) {
            /* The link can advance while DMA is still serving its FIFO. */
            controller->last_dma_position = UINT32_MAX;
        }
    }
    controller->next_bsp_poll = now + HDA_POSITION_CHECK_US;
    output_unlock();
}

static void pump_hda(BareAudioFill fill, bool worker)
{
    HdaController *controller = output;
    if (!controller)
        return;
    if (worker && !position_needs_poll(controller))
        return;
    const unsigned lpib = HDA_REG32(controller, controller->stream + SD_LPIB);
    controller->refill_pending = false;
    unsigned current = lpib / PERIOD_BYTES;
    if (current >= PERIODS)
        return;
    while (controller->played != current) {
        if (worker && !staged_ready()) {
            /* Keep the retired period pending while there is time for the
             * BSP to publish samples. Leave a period beyond FIFO prefetch. */
            const unsigned span = PERIODS * PERIOD_BYTES;
            const unsigned until_reuse = (controller->played * PERIOD_BYTES + span - lpib) % span;
            if (until_reuse > controller->refill_margin) {
                controller->refill_pending = true;
                return;
            }
        }
        fill(controller->pcm[controller->played], FRAMES);
        /* Split at DMA consumption, not when rendering ahead. The same
         * CPU owns both ends of this FIFO even with a dedicated worker. */
        if (analog_copy) {
            const int route = __atomic_load_n(&copy_route, __ATOMIC_ACQUIRE);
            int16_t *src = (int16_t *)controller->pcm[controller->played];
            if (copy_to_analog(route))
                pcm_copy_push(&analog_fifo, src, FRAMES);
            if (route == BARE_AUDIO_ANALOG || route == BARE_AUDIO_OFF)
                memset(src, 0, PERIOD_BYTES);
        }
        if (controller->route.headphones) {
            int gain = __atomic_load_n(&g_mix_level[MIX_HEADPHONES], __ATOMIC_RELAXED);
            int16_t *samples = (int16_t *)controller->pcm[controller->played];
            if (gain >= 0 && gain < 16)
                for (unsigned i = 0; i < FRAMES * 2; ++i) samples[i] = (samples[i] * gain) >> 4;
        }
        if ((__atomic_load_n(&display_muted, __ATOMIC_ACQUIRE) &&
             !__atomic_load_n(&shared_analog, __ATOMIC_ACQUIRE)) ||
            (!analog_copy && __atomic_load_n(&analog_muted, __ATOMIC_ACQUIRE)))
            memset(controller->pcm[controller->played], 0, PERIOD_BYTES);
        publish_pcm(controller, controller->played);
        controller->played = (controller->played + 1) % PERIODS;
    }
}

/* Native mixer fan-out. The BSP renders each period once. Display DMA
 * stays the master when both paths run, even when its output is muted. */
static bool use_lpe, use_ssp, copy_usb;
static BarePcmCopy usb_copy;
static int phones_level = -1;
extern bool lpe_init(uint32_t rate);
extern int lpe_pump(BareAudioFill fill);
extern bool analog_init(void);
extern void analog_put(const int16_t *, int);
extern void analog_feed(void);
extern uint32_t analog_level(void);
extern void analog_set_volume(int);

static void read_usb_copy(int16_t *dst, int frames)
{
    pcm_copy_read(&usb_copy, dst, (unsigned)frames);
}

/* Display DMA and the headphone codec run on independent clocks. Keep
 * about three display periods in the SSP queue. Adjust only this copy,
 * with one continuous source phase for both channels across periods. */
typedef struct {
    int16_t prev[2];
    unsigned phase;
    bool started;
} SspClock;

static void put_display_copy(SspClock *clock, const int16_t *src, unsigned frames)
{
    enum { ONE = 32768, TARGET = 3 * FRAMES, LIMIT = ONE / 128 };
    static const int16_t silence[FRAMES * 2];
    static int16_t output[2 * (FRAMES + FRAMES / 64 + 1)];
    if (!frames || frames > FRAMES) return;
    if (!clock->started) {
        for (int i = 0; i < TARGET; i += FRAMES) analog_put(silence, FRAMES);
        clock->started = true;
    }
    int error = (int)analog_level() - TARGET;
    int adjust = error / 4;
    if (adjust > LIMIT) adjust = LIMIT;
    if (adjust < -LIMIT) adjust = -LIMIT;
    unsigned step = ONE + adjust;
    unsigned phase = clock->phase, written = 0;
    for (unsigned i = 0; i < frames; ++i) {
        const int16_t *next = src + 2 * i;
        while (phase < ONE) {
            for (unsigned ch = 0; ch < 2; ++ch) {
                int a = clock->prev[ch], b = next[ch];
                output[written++] = (int16_t)(a + (((b - a) * (int)phase + ONE / 2) >> 15));
            }
            phase += step;
        }
        phase -= ONE;
        clock->prev[0] = next[0];
        clock->prev[1] = next[1];
    }
    clock->phase = phase;
    analog_put(output, (int)(written / 2));
}

static bool analog_dma_advancing(void)
{
    const unsigned span = PERIODS * PERIOD_BYTES;
    const unsigned first = REG32(command->stream + SD_LPIB);
    if (first >= span) return false;
    const uint64_t deadline = bare_time_us() + 20000;
    do {
        unsigned pos = REG32(command->stream + SD_LPIB);
        if (pos >= span || (REG8(command->stream + SD_STS) & 0x18)) return false;
        if ((pos + span - first) % span >= PERIOD_BYTES) return true;
        cpu_pause();
    } while (bare_time_us() < deadline);
    return false;
}

/* A discrete display codec and the motherboard DAC can own different
 * HDA buses. The display is the mixer clock. One consumer services both
 * PCM rings. Codec programming stays on the bootstrap CPU. */
static void start_analog_copy(void)
{
    if (!output || analog_copy || pcm_handoff_uncertain || output->route.link == HDA_NO_DISPLAY)
        return;
    if (!output->route.amd && !(output->nv_display_codecs & (1u << output->route.codec)))
        return;
    HdaController *saved = command;
    for (command = controllers; command; command = command->next) {
        if (command == output || command->command_failed || command->pcm_failed)
            continue;
        /* A motherboard controller can host both a display codec and
         * a separate analog codec. Exclude only the digital addresses. */
        const unsigned candidates = command->codecs & ~(command->amd_display_codecs |
            command->intel_display_codecs | command->nv_display_codecs);
        if (!candidates || !find_codec_output(candidates, false, false, analog_preference) ||
            !configure_pcm())
            continue;
        if (!set_pcm_running(true)) {
            if (!set_pcm_running(false)) {
                pcm_handoff_uncertain = true;
                break;
            }
            continue;
        }
        analog_copy_ready = analog_copy_announced = false;
        analog_copy = command;
        copy_route = bare_settings_audio_get();
        analog_fifo.count = analog_fifo.first = 0;
        scan_analog_jacks();
        break;
    }
    command = saved;
}

static bool copy_to_analog(int route)
{
    return route == BARE_AUDIO_ANALOG || route == BARE_AUDIO_BOTH ||
           (route == BARE_AUDIO_AUTO && __atomic_load_n(&display_muted, __ATOMIC_ACQUIRE));
}

static void pump_analog_copy(uint64_t now)
{
    HdaController *c = analog_copy;
    if (!c || suspend_audio_prepared || now < c->next_bsp_poll)
        return;
    c->next_bsp_poll = now + HDA_POSITION_CHECK_US;
    const unsigned position = HDA_REG32(c, c->stream + SD_LPIB);
    if (position >= PERIODS * PERIOD_BYTES)
        return;
    /* The link may remain at zero during early firmware initialization.
     * configure_pcm resets LPIB to zero. Require a real period transition
     * before advertising the secondary route, without a startup spin. */
    if (!__atomic_load_n(&analog_copy_ready, __ATOMIC_RELAXED) &&
        position / PERIOD_BYTES != c->played &&
        !(*(volatile uint8_t *)(c->mmio + c->stream + SD_STS) & 0x18))
        __atomic_store_n(&analog_copy_ready, true, __ATOMIC_RELEASE);
    const bool audible = copy_to_analog(__atomic_load_n(&copy_route, __ATOMIC_ACQUIRE)) &&
                         !__atomic_load_n(&analog_muted, __ATOMIC_ACQUIRE);
    if (!audible)
        analog_fifo.count = 0;
    while (c->played != position / PERIOD_BYTES) {
        int16_t *samples = (int16_t *)c->pcm[c->played];
        pcm_copy_read(&analog_fifo, samples, FRAMES);
        if (c->route.headphones) {
            const int gain = __atomic_load_n(&g_mix_level[MIX_HEADPHONES], __ATOMIC_RELAXED);
            if (gain >= 0 && gain < 16)
                for (unsigned i = 0; i < FRAMES * 2; ++i)
                    samples[i] = (samples[i] * gain) >> 4;
        }
        c->played = (c->played + 1) % PERIODS;
    }
}

static void render_primary(int16_t *dst, int frames)
{
    bare_audio_render(dst, frames);
    if (!use_ssp && !copy_usb) return;
    const int route = bare_settings_audio_get();
    bool analog_on = route == BARE_AUDIO_ANALOG || route == BARE_AUDIO_BOTH ||
                     (route == BARE_AUDIO_AUTO && use_ssp);
    if (use_ssp) {
        /* HPOVOL is after the branch. Headphone gain never changes HDMI. */
        static const int16_t quiet[FRAMES * 2];
        static SspClock clock;
        const int16_t *samples = analog_on ? dst : quiet;
        if (use_lpe) {
            if (!analog_on) clock.prev[0] = clock.prev[1] = 0;
            put_display_copy(&clock, samples, (unsigned)frames);
        } else analog_put(samples, frames);
    }
    if (copy_usb) {
        if (analog_on) pcm_copy_push(&usb_copy, dst, frames);
        else usb_copy.count = 0;
    }
    if (route == BARE_AUDIO_ANALOG || route == BARE_AUDIO_OFF)
        memset(dst, 0, (size_t)frames * 2 * sizeof(*dst));
}

static void service_secondary(void)
{
    if (analog_copy) {
        if (!analog_copy_announced && __atomic_load_n(&analog_copy_ready, __ATOMIC_ACQUIRE)) {
            bare_audio_capabilities(true, true, true, true);
            analog_copy_announced = true;
        }
        __atomic_store_n(&copy_route, bare_settings_audio_get(), __ATOMIC_RELEASE);
    }
    if (use_ssp) {
        int wanted = __atomic_load_n(&g_mix_level[MIX_HEADPHONES], __ATOMIC_RELAXED);
        if (wanted != phones_level && wanted >= 0 && wanted <= 16) {
            analog_set_volume(wanted ? (16 - wanted) * 2 : -1);
            phones_level = wanted;
        }
    }
    if (copy_usb) {
        if (!bare_xhci_audio_class() || __atomic_load_n(&g_audio_pause, __ATOMIC_ACQUIRE))
            usb_copy.count = 0;
        if (bare_xhci_audio_class()) bare_xhci_audio_pump(read_usb_copy);
    }
}

static void serve_ssp_only(BareAudioFill fill)
{
    static int16_t buf[FRAMES * 2];
    analog_feed();
    if (analog_level() < 2048) fill(buf, FRAMES);
    analog_feed();
}

static bool usb_audio_selected;

bool bare_audio_has_worker(void)
{
    return !usb_audio_selected;
}

bool bare_audio_start(PC *pc, bool high_mmio, uint32_t flags, BareHdaAnalogPreference preference)
{
    analog_preference = preference;
    const bool digital = (flags & BARE_DISPLAY_AUDIO) != 0;
    const bool analog = (flags & BARE_HDA_AUDIO) != 0;
    const uint8_t *monitor_id = digital && guest_edid_available() ? guest_edid_page() + 8 : NULL;
    if (digital && bare_hda_start(pc, high_mmio, true, monitor_id, !analog))
        return true;
    if (digital && !display.next_poll)
        bare_serial("Fenix86: compatible HDMI/DisplayPort audio endpoint unavailable\n");
    if (!analog)
        return false;
    const unsigned usb_class = bare_xhci_audio_class();
    if (usb_class) {
        bare_audio_bind(pc);
        usb_audio_selected = true;
        bare_serial(usb_class == 2 ? "Fenix86: USB Audio Class 2 analog PCM started\n" :
                                    "Fenix86: USB Audio Class 1 analog PCM started\n");
        return true;
    }
    if (bare_hda_start(pc, high_mmio, false, NULL, false) || bare_ac97_start(pc))
        return true;
    bare_serial("Fenix86: supported analog output unavailable\n");
    return digital && bare_hda_start(pc, high_mmio, true, monitor_id, true);
}

/* Entered once on the BSP before the audio/display workers start. */
bool bare_audio_setup(PC *pc, const BareBoot *boot, BareHdaAnalogPreference preference)
{
    uint32_t flags = bare_settings_audio_flags();
    const bool uefi = boot->firmware == BARE_UEFI;
    if (!bare_settings_machine())
        return flags && bare_audio_start(pc, uefi, flags, preference);
    if (!flags) {
        bare_audio_capabilities(false, false, false, false);
        return false;
    }
    const bool digital = (boot->flags & BARE_DISPLAY_AUDIO) != 0;
    const bool analog = (boot->flags & BARE_HDA_AUDIO) != 0;
    const bool usb = analog && bare_xhci_audio_class();
    if (uefi && digital && (bare_pci_read((BarePci){0x80001000u}, 0) & 0xfffcffffu) == 0x22b08086u &&
        boot->rsdp && !bare_acpi_table(boot, "DMAR") && !bare_acpi_table(boot, "IVRS"))
        use_lpe = lpe_init(48000);
    if (analog && uefi && bare_board_ssp_ready() && !usb)
        use_ssp = analog_init();
    if (use_lpe || use_ssp) {
        bare_serial(use_lpe ? "Fenix86: LPE digital PCM started\n" : "Fenix86: no LPE digital PCM\n");
        if (use_ssp) {
            bare_settings_ssp_start();
            bare_serial("Fenix86: RT5672 headphones started\n");
        }
        bare_audio_bind(pc);
        copy_usb = use_lpe && usb;
        bare_audio_capabilities(use_ssp || copy_usb, use_lpe, use_ssp || copy_usb, false);
        service_secondary();
        return true;
    }
    /* USB has a separate interface. Its packets never borrow the HDA
     * stream descriptor, codec route or output lock. */
    if (usb && digital) flags |= BARE_DISPLAY_AUDIO;
    bool started = bare_audio_start(pc, uefi, flags, preference);
    if (!started && flags != (boot->flags & BARE_AUDIO_FLAGS) && !pcm_handoff_uncertain)
        started = bare_audio_start(pc, uefi, boot->flags & BARE_AUDIO_FLAGS, preference);
    bool screen = output && output->route.link != HDA_NO_DISPLAY;
    bool pins = output && !screen;
    copy_usb = screen && usb;
    if (started && output && analog && !usb)
        discover_outputs(screen);
    const bool shared = output && sinks.owner == output;
    if (screen && analog && !shared && !usb)
        start_analog_copy();
    if (!shared) bare_settings_hda_outputs(0x0eu);
    bare_audio_capabilities(usb || (started && !screen) || analog_detected,
                            screen || digital_detected, copy_usb || (shared && screen), pins || shared);
    return started;
}

bool bare_audio_pump(uint64_t now)
{
    if (use_ssp) analog_feed();
    service_secondary();
    if (use_lpe) {
        lpe_pump(render_primary);
        if (use_ssp) analog_feed();
        return true;
    }
    if (use_ssp) {
        serve_ssp_only(render_primary);
        return true;
    }
    if (usb_audio_selected) {
        if (!bare_xhci_audio_class())
            return false;
        bare_xhci_audio_pump(bare_audio_render);
    } else {
        /* A 512-frame period lasts over 10 ms at 48 kHz. A bounded poll
         * interval avoids repeated MMIO reads during every guest CPU step. */
        if (output && now >= output->next_bsp_poll) {
            output->next_bsp_poll = now + HDA_BSP_POLL_US;
            pump_hda(render_primary, false);
        }
        pump_analog_copy(now);
        bare_ac97_pump(bare_audio_render);
    }
    return true;
}

void bare_audio_produce(uint64_t now)
{
    service_secondary();
    if (use_ssp && !use_lpe) {
        if (analog_level() < 2048) {
            static int16_t block[FRAMES * 2];
            render_primary(block, FRAMES);
        }
        return;
    }
    check_position_hint(now);
    unsigned write = __atomic_load_n(&staged_write, __ATOMIC_RELAXED);
    unsigned read = __atomic_load_n(&staged_read, __ATOMIC_ACQUIRE);
    const unsigned capacity = analog_copy ? STAGED_RING_SIZE - 1 :
                              output ? HDA_STAGED_PERIODS : AC97_STAGED_PERIODS;
    if (write - read >= capacity)
        return;
    render_primary(staged[write % STAGED_RING_SIZE], FRAMES);
    __atomic_store_n(&staged_write, write + 1, __ATOMIC_RELEASE);
}

static void copy_period(int16_t *dst, int frames)
{
    unsigned read = __atomic_load_n(&staged_read, __ATOMIC_RELAXED);
    unsigned write = __atomic_load_n(&staged_write, __ATOMIC_ACQUIRE);
    size_t bytes = (size_t)frames * 2 * sizeof(*dst);
    if (read == write || __atomic_load_n(&g_audio_pause, __ATOMIC_ACQUIRE))
        memset(dst, 0, bytes);
    else
        memcpy(dst, staged[read % STAGED_RING_SIZE], bytes);
    if (read != write)
        __atomic_store_n(&staged_read, read + 1, __ATOMIC_RELEASE);
}

void bare_audio_worker(void)
{
    unsigned copy_tick = 0;
    while (!bare_s3_park_requested()) {
        if (use_ssp) analog_feed();
        if (use_lpe) lpe_pump(copy_period);
        if (use_ssp || use_lpe) {
            cpu_pause();
            continue;
        }
        if (!__atomic_load_n(&output_handoff, __ATOMIC_ACQUIRE) && output_try_lock()) {
            pump_hda(copy_period, true);
            if (analog_copy && !(++copy_tick & 511u))
                pump_analog_copy(bare_time_us());
            output_unlock();
        }
        bare_ac97_pump_staged(copy_period, staged_ready);
        cpu_pause();
    }
}

typedef struct {
    HdaController *controller;
    uint32_t identity, bar_low, bar_high;
    uint16_t pci_command;
    bool stopped;
} HdaSuspendState;

static HdaSuspendState suspend_hda_saved[16];
static unsigned suspend_hda_count;

static bool suspend_digital;
static bool stop_hda(unsigned display_port, bool power_off);
static unsigned suspend_display_port;
static BareDisplayLink suspend_display_link;

static bool display_audio_active(void)
{
    return display.next_poll || (output && output->route.link != HDA_NO_DISPLAY);
}

extern bool analog_power_gate(bool enable);
extern bool lpe_power_gate(bool enable);

/* S5 never has to reconstruct the codec after loss of power. The LPE/SSP
 * mixer is mutually exclusive with HDA/AC97. USB is parked separately.
 * All workers stay parked through either shutdown or rollback. */
bool bare_s5_audio_stop(unsigned display_port)
{
    if (!use_lpe && !use_ssp)
        return stop_hda(display_port, true);
    if (pcm_handoff_uncertain) return false;
    if (use_lpe && !lpe_power_gate(false)) return false;
    if (use_ssp && !analog_power_gate(false)) {
        if (use_lpe && !lpe_power_gate(true))
            bare_serial("Fenix86: S5 digital audio rollback failed\n");
        return false;
    }
    return true;
}

bool bare_s5_audio_restart(void)
{
    if (!use_lpe && !use_ssp)
        return bare_s3_audio_resume();
    const bool analog_ok = !use_ssp || analog_power_gate(true);
    const bool digital_ok = !use_lpe || lpe_power_gate(true);
    return analog_ok && digital_ok;
}

bool bare_s3_audio_ready(unsigned display_port)
{
    if (use_lpe || use_ssp || analog_copy) return false;
    if (pcm_handoff_uncertain)
        return false;
    if (!display_audio_active())
        return true;
    const BareDisplayLink link = bare_display_ddi_s3_link(display_port);
    if ((link != BARE_DISPLAY_LINK_HDMI && link != BARE_DISPLAY_LINK_DP) || !display.intel_display_controller ||
        !display.intel_display_controller->intel_display_codecs)
        return false;
    const HdaDisplay expected = link == BARE_DISPLAY_LINK_HDMI ? HDA_HDMI : HDA_DISPLAYPORT;
    return !output || (output == display.intel_display_controller && output->route.length >= 2 &&
                       output->route.link == expected && !output->route.amd &&
                       output->route.path[0].node == display_port + 4);
}

static bool restore_codec_output(void)
{
    if (command->route.link == HDA_NO_DISPLAY && analog_preference != BARE_HDA_ANALOG_AUTO) {
        if (find_codec_output(command->codecs, false, false, analog_preference)) {
            bare_serial("Fenix86: S3 HDA preferred analog output selected\n");
            return true;
        }
        if (command->command_failed)
            return false;
        bare_serial("Fenix86: S3 HDA preferred analog output unavailable; using automatic selection\n");
    }
    return find_codec_output(command->codecs, false, false, BARE_HDA_ANALOG_AUTO);
}

bool bare_s3_audio_resume(void)
{
    if (!suspend_audio_prepared)
        return true;
    bool ok = bare_s3_ac97_resume();
    for (unsigned i = 0; i < suspend_hda_count; ++i) {
        const HdaSuspendState *saved = &suspend_hda_saved[i];
        if (!saved->stopped)
            continue;
        command = saved->controller;
        const BarePci dev = {command->pci_address};
        if (bare_pci_read(dev, 0) != saved->identity) {
            command->command_failed = true;
            command->pcm_failed = true;
            if (command == output)
                output = NULL;
            ok = false;
            continue;
        }
        bare_pci_set_command(dev, 0);
        bare_pci_write(dev, 0x10, saved->bar_low);
        if ((saved->bar_low & 7) == 4)
            bare_pci_write(dev, 0x14, saved->bar_high);
        bare_pci_set_command(dev, saved->pci_command & (uint16_t)~4u);
        if (bare_hda_base(dev, true) != (uintptr_t)command->mmio) {
            command->command_failed = true;
            command->pcm_failed = true;
            if (command == output)
                output = NULL;
            ok = false;
            continue;
        }
        command->command_failed = false;
        command->pcm_failed = false;
        command->dma_position = NULL;
        command->use_position_hint = false;
        if (!prepare_controller(dev)) {
            bare_pci_set_command(dev, (uint16_t)bare_pci_read(dev, 4) & (uint16_t)~4u);
            command->command_failed = true;
            command->pcm_failed = true;
            if (command == output)
                output = NULL;
            ok = false;
            continue;
        }
        if (suspend_digital && command == display.intel_display_controller) {
            command->route = (HdaRoute){0};
            read_display_codecs(dev);
        }
        if (command == analog_copy) {
            analog_fifo.count = analog_fifo.first = 0;
            if (!restore_codec_output() || !configure_pcm() ||
                !set_pcm_running(true) || !analog_dma_advancing()) {
                set_pcm_running(false);
                command->pcm_failed = true;
                analog_copy = NULL;
                ok = false;
            } else {
                scan_analog_jacks();
            }
        } else if (command == output && !suspend_digital) {
            if (restore_codec_output()) {
                if (!(configure_pcm() && set_pcm_running(true))) {
                    ok = false;
                    set_pcm_running(false);
                    command->pcm_failed = true;
                    output = NULL;
                } else {
                    __atomic_store_n(&analog_muted, false, __ATOMIC_RELEASE);
                    scan_analog_jacks();
                    bare_serial("Fenix86: S3 hda dma restored\n");
                }
            } else if (!command->command_failed && command->route.link == HDA_NO_DISPLAY) {
                scan_analog_jacks();
                if (!analog.count || !(configure_pcm() && set_pcm_running(true))) {
                    analog.next_poll = 0;
                    ok = false;
                    set_pcm_running(false);
                    command->pcm_failed = true;
                    output = NULL;
                } else {
                    __atomic_store_n(&analog_muted, true, __ATOMIC_RELEASE);
                    bare_serial("Fenix86: S3 HDA analog output muted\n");
                }
            } else {
                ok = false;
                set_pcm_running(false);
                command->pcm_failed = true;
                output = NULL;
            }
        }
    }
    command = NULL;
    if (suspend_digital) {
        /* Restart from a newly qualified sink after display and HDA restoration. */
        output = NULL;
        display.s3_port = suspend_display_port;
        display.s3_link = suspend_display_link;
        display.next_poll = bare_time_us() + DISPLAY_POLL_US;
        display.next_eld = 0;
        __atomic_store_n(&display_muted, true, __ATOMIC_RELEASE);
        bare_serial(suspend_display_link == BARE_DISPLAY_LINK_HDMI ? "Fenix86: S3 HDMI HDA waiting for qualified sink\n" :
                                                                     "Fenix86: S3 DisplayPort HDA waiting for qualified sink\n");
    }
    suspend_digital = false;
    suspend_display_port = 0;
    const unsigned staged = __atomic_load_n(&staged_write, __ATOMIC_RELAXED);
    __atomic_store_n(&staged_read, staged, __ATOMIC_RELEASE);
    suspend_hda_count = 0;
    suspend_audio_prepared = false;
    __atomic_store_n(&output_handoff, false, __ATOMIC_RELEASE);
    return ok;
}

bool bare_s3_audio_suspend(unsigned display_port)
{
    return stop_hda(display_port, false);
}

static bool stop_hda(unsigned display_port, bool power_off)
{
    /* A dock can drive a live audio pin without a saved S3 display route.
     * S5 needs verified DMA shutdown, not a restorable sleep topology.
     * On rollback, use live sink discovery instead of a stale port number. */
    if ((!power_off && !bare_s3_audio_ready(display_port)) || !output_try_lock())
        return false;
    if (pcm_handoff_uncertain || suspend_audio_prepared || use_lpe || use_ssp ||
        (output && output->route.link != HDA_NO_DISPLAY && output->route.length < 2)) {
        output_unlock();
        return false;
    }
    suspend_hda_count = 0;
    for (command = controllers; command; command = command->next) {
        if (suspend_hda_count == sizeof(suspend_hda_saved) / sizeof(*suspend_hda_saved)) {
            output_unlock();
            return false;
        }
        const BarePci dev = {command->pci_address};
        suspend_hda_saved[suspend_hda_count++] = (HdaSuspendState){
            .controller = command, .identity = bare_pci_read(dev, 0),
            .bar_low = bare_pci_read(dev, 0x10), .bar_high = bare_pci_read(dev, 0x14),
            .pci_command = (uint16_t)bare_pci_read(dev, 4)
        };
    }

    suspend_digital = power_off && output ? output->route.link != HDA_NO_DISPLAY : display_audio_active();
    suspend_display_port = suspend_digital && !power_off ? display_port : 0;
    suspend_display_link = bare_display_ddi_s3_link(suspend_display_port);
    suspend_audio_prepared = true;
    __atomic_store_n(&output_handoff, true, __ATOMIC_RELEASE);
    bool ok = bare_s3_ac97_suspend();
    /* AC97 can refuse before any HDA state has changed. In that case
     * rollback must keep the original live display stream and its owner. */
    if (!ok) suspend_digital = false;
    if (ok && analog_copy) {
        command = analog_copy;
        for (unsigned i = 0; i < suspend_hda_count; ++i)
            if (suspend_hda_saved[i].controller == command)
                suspend_hda_saved[i].stopped = true;
        ok = set_pcm_running(false);
    }
    command = output;
    if (ok && command) {
        for (unsigned i = 0; i < suspend_hda_count; ++i) {
            if (suspend_hda_saved[i].controller == command)
                suspend_hda_saved[i].stopped = true;
        }
        ok = set_pcm_running(false);
        if (ok && suspend_digital)
            ok = quiet_display_output();
    }
    for (unsigned i = 0; i < suspend_hda_count && ok; ++i) {
        command = suspend_hda_saved[i].controller;
        suspend_hda_saved[i].stopped = true;
        ok = stop_command_dma();
        if (ok) {
            REG32(HDA_DPLBASE) = 0;
            ok = !(REG32(HDA_DPLBASE) & HDA_POSITION_ENABLE);
        }
        if (ok) {
            const BarePci dev = {command->pci_address};
            bare_pci_set_command(dev, suspend_hda_saved[i].pci_command & (uint16_t)~4u);
            ok = !(bare_pci_read(dev, 4) & 4);
        }
    }
    command = NULL;
    output_unlock();
    if (ok) {
        if (output)
            bare_serial("Fenix86: S3 hda dma stopped\n");
    } else if (!bare_s3_audio_resume()) {
        bare_serial("Fenix86: S3 audio rollback failed\n");
        bare_halt();
    }
    return ok;
}

