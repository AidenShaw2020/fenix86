/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "hda_display.h"
#include "pci_host.h"
#include "x86.h"

/* DCE10 register indices are dwords, unlike the Intel byte offsets. */
enum {
    MC_FB_LOCATION = 0x809,
    GRPH_ENABLE = 0x00, GRPH_CONTROL = 0x01, GRPH_SWAP = 0x03,
    GRPH_PRIMARY = 0x04, GRPH_PRIMARY_HIGH = 0x07, GRPH_PITCH = 0x06, GRPH_OFFSET_X = 0x09, GRPH_OFFSET_Y = 0x0a,
    GRPH_X_START = 0x0b, GRPH_Y_START = 0x0c, GRPH_X_END = 0x0d, GRPH_Y_END = 0x0e,
    GRPH_UPDATE = 0x11, GRPH_SURFACE_LIVE = 0x13, GRPH_SURFACE_HIGH_LIVE = 0x18,
    VIEWPORT_START = 0x15c, VIEWPORT_SIZE = 0x15d, CRTC_CONTROL = 0x19c,
    CRTC_H_TOTAL = 0x180, CRTC_V_TOTAL = 0x187, CRTC_V_TOTAL_CONTROL = 0x18a,
    CRTC_INTERLACE = 0x19e, CRTC_STATUS = 0x1a3, CRTC_POSITION = 0x1a4,
    CRTC_FRAME_COUNT = 0x1a6, CRTC_COUNT_CONTROL = 0x1a9, CRTC_STEREO_CONTROL = 0x1ae,
    CRTC_VARIABLE_TOTAL = 0x11, CRTC_VBLANK = 1, CRTC_MASTER_ACTIVE = 1u << 16,
    CRTC_STEREO_ENABLE = 1u << 24, DCE_FRAME_MASK = 0xffffff,
    HDMI_SAMPLE_MIN_US = 200000, HDMI_SAMPLE_MAX_US = 1500000, HDMI_DTO_PHASE = 240000,
    HDMI_CONTROL = 0x09, HDMI_AUDIO_PACKET = 0x0b, HDMI_ACR_PACKET = 0x0c,
    HDMI_INFOFRAME = 0x0e, HDMI_INFOFRAME_LINE = 0x0f,
    HDMI_ACR_CTS = 0x32, HDMI_ACR_N = 0x33,
    HDMI_AUDIO_INFO_SEND = 1u << 4, HDMI_AUDIO_INFO_CONT = 1u << 5,
    HDMI_PACKET_GEN = 1u << 4, HDMI_CLOCK_DIVIDE = 1u << 2, HDMI_DEEP_COLOR = 1u << 24,
    HDMI_AUDIO_PER_LINE = 31u << 16, HDMI_AUDIO_DELAY = 3u << 4,
    HDMI_AUDIO_INFO_LINE = 63u << 8,
    HDMI_ACR_SEND = 3, HDMI_ACR_SW_CTS = 1u << 8, HDMI_ACR_AUTO = 1u << 12,
    HDMI_ACR_N_MULTIPLE = 7u << 16, HDMI_ACR_SELECT = 3u << 4,
    HDMI_CTS_SHIFT = 12, HDMI_N_MASK = 0xfffff,
    DTO0_PHASE = 0x16c, DTO0_MODULE = 0x16d, DTO0_PIPE = 7,
    PCM_SETTINGS_MAX = 16,
    AFMT_PACKET = 0x42, AFMT_SOURCE = 0x45, AFMT_SEND = 1, AFMT_TEST = 1u << 12,
    DP_SECONDARY = 0xc3, DP_SECONDARY_AUDIO = 0x11,
    DP_AUDIO_N = 0xc9, DP_TIMESTAMP = 0xcd, DP_AUDIO_N_DEFAULT = 0x8000,
    DTO_SOURCE = 0x16b, DTO1_PHASE = 0x16e, DTO1_MODULE = 0x16f,
    DTO_SELECT = 0x30, DTO_SELECT_DP = 0x10, DTO1_512FBR = 1u << 28, DTO_DP_PHASE = 240000,
    DPREFCLK_CONTROL = 0x118, DPREFCLK_SOURCE = 7, DENTIST_CLOCK = 0x124,
    DENTIST_DP_DONE = 1u << 20, DENTIST_DP_DIV_SHIFT = 24, DP_AUDIO_N_MASK = 0xffffff,
    DP_TIMESTAMP_AUTO = 1,
    AFMT_FORMAT = 0x14, AFMT_CS_LEFT = 0x38, AFMT_CS_RIGHT = 0x39,
    AFMT_CS_UPDATE = 1u << 26, AFMT_INFO_UPDATE = 0x44, AFMT_INFO_LATCH = 0x80,
    DP_AUDIO_PACKETS = (1u << 12) | (1u << 8) | (1u << 4),
    DP_AUDIO_PACKET_MASK = DP_AUDIO_PACKETS | (1u << 16), DP_SECONDARY_MASTER = 1,
    AFMT_FORMAT_MASK = (1u << 28) | (1u << 24) | (0xffffu << 8) | 3,
    AFMT_STEREO = 3u << 8, AFMT_CS_CHANNEL = 15u << 20, AFMT_CS_ACCURACY = 3u << 28,
    AMD_NO_PIN = 0, AMD_INVALID_PIN = 1,
    DIG_FE_CNTL = 0x00, DIG_BE_CNTL = 0x47, DIG_BE_ENABLE = 0x48, DP_STREAM = 0xa4,
    DP_LINK_CONTROL = 0xa0, DP_CONFIG = 0xa3, DP_TRAINED = 1u << 4, DP_PROBE_US = 500000,
    DIG_FE_CLOCK = 1u << 24, DIG_BE_ON = 0x101, DP_STREAM_ON = 0x10001,
    DIG_MODE_DP = 0, DIG_MODE_DVI = 2, DIG_MODE_HDMI = 3, DIG_MODE_DP_MST = 5,
};

static const uint16_t pipes[] = {0x1a00, 0x1c00, 0x1e00, 0x4000, 0x4200, 0x4400};
static const uint16_t dig[] = {0x4a00, 0x4b00, 0x4c00, 0x4d00, 0x4e00, 0x4f00, 0x5400};
typedef struct {
    unsigned pipes, dig, hpd, audio_pins;
    bool dentist_dp_reference;
} DceProfile;

static const DceProfile kabini = {2, 2, 2, 3, false};
static const DceProfile dce10 = {6, 7, 6, 7, true};
static const DceProfile polaris_full = {6, 6, 6, 8, false};
static const DceProfile polaris_small = {5, 5, 5, 6, false};
static const DceProfile *profile;

static volatile uint32_t *registers;
/* Audio settings use DCE10 logical indices. Kabini separates both
 * pipelines and both digital encoders by 0x300 dwords. */
static unsigned dce_index(unsigned index)
{
    if (profile != &kabini)
        return index;
    if (index >= 0x1c00 && index < 0x1e00)
        return index + 0x100;
    if (index < 0x4a00 || index >= 0x4c00)
        return index;
    const unsigned base = index < 0x4b00 ? 0x1c00 : 0x1f00;
    switch (index & 255) {
    case DIG_FE_CNTL: return base;
    case DIG_BE_CNTL: return base + 0x50;
    case DIG_BE_ENABLE: return base + 0x51;
    case HDMI_CONTROL: return base + 0x0c;
    case HDMI_AUDIO_PACKET: return base + 0x0e;
    case HDMI_ACR_PACKET: return base + 0x0f;
    case HDMI_INFOFRAME: return base + 0x11;
    case HDMI_INFOFRAME_LINE: return base + 0x12;
    case HDMI_ACR_CTS: return base + 0x3b;
    case HDMI_ACR_N: return base + 0x3c;
    case AFMT_FORMAT: return base + 0x17;
    case AFMT_CS_LEFT: return base + 0x41;
    case AFMT_CS_RIGHT: return base + 0x42;
    case AFMT_PACKET: return base + 0x4b;
    case AFMT_INFO_UPDATE: return base + 0x4d;
    case AFMT_SOURCE: return base + 0x4f;
    case DP_STREAM: return base + 0xc3;
    case DP_SECONDARY: return base + 0xa0;
    default: return UINT32_MAX;
    }
}

static uint32_t dce_read(unsigned index)
{
    index = dce_index(index);
    return index == UINT32_MAX ? UINT32_MAX : registers[index];
}
static void dce_prepare_hdmi(void);
static void release_endpoint(void);
static void dce_audio_write(unsigned index, uint32_t value);
static bool endpoint_unplugged;
static BareFramebuffer screen;
static uint32_t screen_offset, audio_pci, unspread_vco;
static bool route_seen;
static BareDceConnector connectors[BARE_DCE_HPD_COUNT];

typedef struct {
    uint64_t next_probe;
    unsigned port, connector, lanes, faults;
    bool healthy, ready;
} DceDpLink;

static DceDpLink dp_link;

typedef struct {
    unsigned reg;
    uint32_t mask, value;
} DceAudioSetting;

#define STEREO_FORMAT_SETTINGS \
    {AFMT_FORMAT, AFMT_FORMAT_MASK, AFMT_STEREO}, \
    {AFMT_CS_LEFT, AFMT_CS_CHANNEL | AFMT_CS_ACCURACY, 1u << 20}, \
    {AFMT_CS_RIGHT, AFMT_CS_CHANNEL, 2u << 20}, \
    {AFMT_PACKET, AFMT_CS_UPDATE, AFMT_CS_UPDATE}, \
    {AFMT_INFO_UPDATE, AFMT_INFO_LATCH, AFMT_INFO_LATCH}

static const DceAudioSetting dp_settings[] = {
    {AFMT_SOURCE, 7, 0},
    {DTO1_MODULE, UINT32_MAX, 0}, /* Shared registers are used only for cold DTO setup. */
    {DTO1_PHASE, UINT32_MAX, DTO_DP_PHASE},
    {DTO_SOURCE, DTO_SELECT, DTO_SELECT_DP},
    {DP_AUDIO_N, DP_AUDIO_N_MASK, DP_AUDIO_N_DEFAULT},
    {DP_TIMESTAMP, DP_TIMESTAMP_AUTO, DP_TIMESTAMP_AUTO},
    STEREO_FORMAT_SETTINGS,
    {DP_SECONDARY, DP_AUDIO_PACKET_MASK | DP_SECONDARY_MASTER, DP_AUDIO_PACKETS | DP_SECONDARY_MASTER},
    {AFMT_PACKET, AFMT_SEND, AFMT_SEND},
};

static const DceAudioSetting hdmi_settings[] = {
    {AFMT_SOURCE, 7, 0},
    {DTO0_MODULE, UINT32_MAX, 0},
    {DTO0_PHASE, UINT32_MAX, HDMI_DTO_PHASE},
    {DTO_SOURCE, DTO_SELECT | DTO0_PIPE, 0},
    STEREO_FORMAT_SETTINGS,
    {HDMI_AUDIO_PACKET, HDMI_AUDIO_PER_LINE | HDMI_AUDIO_DELAY, (3u << 16) | (1u << 4)},
    {HDMI_ACR_CTS, UINT32_C(0xfffff000), 0},
    {HDMI_ACR_N, HDMI_N_MASK, 0},
    {HDMI_INFOFRAME_LINE, HDMI_AUDIO_INFO_LINE, 2u << 8},
    {HDMI_ACR_PACKET, HDMI_ACR_SEND | HDMI_ACR_SW_CTS | HDMI_ACR_AUTO |
                      HDMI_ACR_N_MULTIPLE | HDMI_ACR_SELECT | (UINT32_C(1) << 31),
                      HDMI_ACR_SW_CTS | HDMI_ACR_AUTO},
    {HDMI_INFOFRAME, HDMI_AUDIO_INFO_SEND | HDMI_AUDIO_INFO_CONT,
                     HDMI_AUDIO_INFO_SEND | HDMI_AUDIO_INFO_CONT},
    {AFMT_PACKET, AFMT_SEND, AFMT_SEND},
};
#undef STEREO_FORMAT_SETTINGS

_Static_assert(sizeof(dp_settings) / sizeof(dp_settings[0]) <= PCM_SETTINGS_MAX, "DP audio settings");
_Static_assert(sizeof(hdmi_settings) / sizeof(hdmi_settings[0]) <= PCM_SETTINGS_MAX, "HDMI audio settings");

static struct {
    unsigned front, pin, port, connector, written, pipe;
    bool stopping, claimed, cold;
    BareDisplayLink link;
    const DceAudioSetting *settings;
    uint32_t module, tmds, cts, n;
    uint32_t saved[PCM_SETTINGS_MAX];
} dce_pcm;

typedef struct {
    uint64_t stamp;
    unsigned frame, pixel;
} DceScanoutSample;

static struct {
    unsigned pipe_offset, htotal, vtotal, port, connector;
    DceScanoutSample previous;
    uint32_t rate;
    bool qualified;
} hdmi_clock;

static bool hdmi_dto_unused(void);
static bool hdmi_standard_mode(unsigned base);
static bool dto_in_use_elsewhere(unsigned front, unsigned port);
static uint32_t measure_hdmi_clock(const BareDisplayAudioRoute *route, unsigned frontend);
static bool stop_dce_pcm(void);
static bool dce_pcm_clock_ready(unsigned base);

static const DceProfile *dce_profile(uint32_t pci_id, uint8_t revision)
{
    if ((uint16_t)pci_id != 0x1002)
        return NULL;
    if (bare_display_kabini(pci_id))
        return &kabini;
    switch (pci_id >> 16) {
    case 0x6920: case 0x6921: case 0x6928: case 0x6929: case 0x692b:
    case 0x692f: case 0x6930: case 0x6938: case 0x6939: case 0x693b:
    case 0x7300: case 0x730f:
        return &dce10;
    case 0x67c0: case 0x67c1: case 0x67c2: case 0x67c4: case 0x67c7:
    case 0x67c8: case 0x67c9: case 0x67ca: case 0x67cc: case 0x67cf:
    case 0x67d0: case 0x67df: case 0x6fdf:
        return &polaris_full;
    case 0x67ff:
        /* PCI ID shared by Polaris 10 and 11. */
        if (revision == 0xe3 || revision == 0xe7 || revision == 0xf3 || revision == 0xf7)
            return &polaris_full;
        return &polaris_small;
    case 0x67e0: case 0x67e1: case 0x67e3: case 0x67e7: case 0x67e8:
    case 0x67e9: case 0x67eb: case 0x67ef:
    case 0x6980: case 0x6981: case 0x6985: case 0x6986: case 0x6987:
    case 0x6995: case 0x6997: case 0x699f:
        return &polaris_small;
    default:
        return NULL;
    }
}

bool bare_display_dce_id(uint32_t pci_id)
{
    return dce_profile(pci_id, 0) != NULL;
}

bool bare_display_dce_bind(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    if (!boot->display_mmio || (boot->display_pci & UINT32_C(0xff0007ff)) != UINT32_C(0x80000000) ||
        !bare_framebuffer_valid(framebuffer) || (boot->display_fb_offset & 255) ||
        (framebuffer->format != BARE_PIXELS_BGRX && framebuffer->format != BARE_PIXELS_RGBX) ||
        framebuffer->width > 0x3fff || framebuffer->height > 0x3fff)
        return false;
    const BarePci device = {.address = boot->display_pci};
    const uint32_t id = bare_pci_read(device, 0);
    const uint8_t revision = (id >> 16) == 0x67ff ? (uint8_t)bare_pci_read(device, 8) : 0;
    const DceProfile *selected = dce_profile(id, revision);
    if (!selected || !stop_dce_pcm())
        return false;
    release_endpoint();
    endpoint_unplugged = false;
    profile = selected;
    registers = (volatile uint32_t *)(uintptr_t)boot->display_mmio;
    unspread_vco = boot->dce_unspread_vco_khz;
    screen = *framebuffer;
    screen_offset = boot->display_fb_offset;
    audio_pci = boot->display_pci | 0x100; /* Radeon display function 0, HDA function 1. */
    route_seen = false;
    dp_link = (DceDpLink){0};
    hdmi_clock = (__typeof__(hdmi_clock)){0};
    dce_pcm.claimed = false;
    for (unsigned i = 0; i < profile->hpd; ++i)
        connectors[i] = boot->dce_connectors[i];
    if (profile == &kabini)
        dce_prepare_hdmi();
    return true;
}

static bool dce_pipe_matches(unsigned offset, uint64_t address)
{
    const uint32_t crtc = dce_read(offset + CRTC_CONTROL);
    const uint32_t control = dce_read(offset + GRPH_CONTROL);
    const uint32_t array_mode = (control >> 20) & 15;
    if (!(crtc & 1) || crtc == UINT32_MAX || !(dce_read(offset + GRPH_ENABLE) & 1) ||
        (control & 0x10703) != 2 || array_mode > 1 || (dce_read(offset + GRPH_UPDATE) & 0x10005))
        return false;
    const uint32_t swap = screen.format == BARE_PIXELS_RGBX ? 0x220 : 0;
    const uint64_t surface = ((uint64_t)(dce_read(offset + GRPH_SURFACE_HIGH_LIVE) & 255) << 32) |
                             (dce_read(offset + GRPH_SURFACE_LIVE) & UINT32_C(0xffffff00));
    /* Kabini firmware may leave the in-use address at zero before the
     * first flip. Match the complete programmed address on a stable plane. */
    if (profile == &kabini && !surface && address) {
        const uint64_t primary = ((uint64_t)(dce_read(offset + GRPH_PRIMARY_HIGH) & 255) << 32) |
                                 (dce_read(offset + GRPH_PRIMARY) & UINT32_C(0xffffff00));
        if (primary != address || (dce_read(offset + GRPH_UPDATE) & 0x10005))
            return false;
    } else if (surface != address) {
        return false;
    }
    return dce_read(offset + GRPH_SWAP) == swap &&
           dce_read(offset + GRPH_PITCH) * UINT64_C(4) == screen.stride_bytes &&
           !dce_read(offset + GRPH_OFFSET_X) && !dce_read(offset + GRPH_OFFSET_Y) &&
           !dce_read(offset + GRPH_X_START) && !dce_read(offset + GRPH_Y_START) &&
           dce_read(offset + GRPH_X_END) == screen.width && dce_read(offset + GRPH_Y_END) == screen.height &&
           !dce_read(offset + VIEWPORT_START) &&
           dce_read(offset + VIEWPORT_SIZE) == ((screen.width << 16) | screen.height);
}

static unsigned dce_audio_pin(unsigned front, unsigned mode)
{
    const unsigned offset = dig[front];
    const uint32_t packet = dce_read(offset + AFMT_PACKET);
    const unsigned reg = mode == DIG_MODE_HDMI ? HDMI_INFOFRAME : DP_SECONDARY;
    const unsigned mask = mode == DIG_MODE_HDMI ? HDMI_AUDIO_INFO_SEND : DP_SECONDARY_AUDIO;
    const uint32_t protocol = dce_read(offset + reg);
    if (packet == UINT32_MAX || protocol == UINT32_MAX)
        return AMD_INVALID_PIN;
    if (!(packet & AFMT_SEND) || (protocol & mask) != mask)
        return AMD_NO_PIN;
    const uint32_t source = dce_read(offset + AFMT_SOURCE);
    const unsigned id = source & 7;
    if ((packet & AFMT_TEST) || source == UINT32_MAX || id >= profile->audio_pins)
        return AMD_INVALID_PIN;
    return 3 + id * 2;
}

static bool dce_pin_shared(unsigned front, unsigned backend, unsigned pin)
{
    const unsigned count = profile->dig;
    for (unsigned i = 0; i < count; ++i) {
        if (i == backend || (dce_read(dig[i] + DIG_BE_ENABLE) & DIG_BE_ON) != DIG_BE_ON)
            continue;
        const uint32_t ctl = dce_read(dig[i] + DIG_BE_CNTL);
        const unsigned mode = (ctl >> 16) & 7;
        if (mode != DIG_MODE_HDMI && mode != DIG_MODE_DP && mode != DIG_MODE_DP_MST)
            continue;
        const unsigned inputs = (ctl >> 8) & 127;
        for (unsigned j = 0; j < count; ++j) {
            if (j == front || !(inputs & (1u << j)))
                continue;
            const uint32_t fe = dce_read(dig[j] + DIG_FE_CNTL);
            if (fe != UINT32_MAX && (fe & DIG_FE_CLOCK) && dce_audio_pin(j, mode) == pin)
                return true;
        }
    }
    return false;
}

static BareDisplayAudioRoute dce_read_route(bool audio, unsigned *frontend)
{
    const uint32_t location = dce_read(MC_FB_LOCATION);
    if (location == UINT32_MAX || (location >> 16) < (uint16_t)location)
        return (BareDisplayAudioRoute){0};
    const uint64_t base = (uint64_t)(uint16_t)location << 24;
    const uint64_t limit = ((uint64_t)(location >> 16) + 1) << 24;
    if (screen_offset >= limit - base || screen.span.size > limit - base - screen_offset)
        return (BareDisplayAudioRoute){0};
    const unsigned pipe_count = profile->pipes;
    unsigned pipe = pipe_count;
    for (unsigned i = 0; i < pipe_count; ++i) {
        if (!dce_pipe_matches(pipes[i], base + screen_offset))
            continue;
        if (pipe != pipe_count)
            return (BareDisplayAudioRoute){0};
        pipe = i;
    }
    if (pipe == pipe_count)
        return (BareDisplayAudioRoute){0};
    unsigned frontends = 0;
    const unsigned dig_count = profile->dig;
    for (unsigned i = 0; i < dig_count; ++i) {
        const uint32_t fe = dce_read(dig[i] + DIG_FE_CNTL);
        if ((fe & DIG_FE_CLOCK) && (fe & 7) == pipe)
            frontends |= 1u << i;
    }
    if (!frontends || (frontends & (frontends - 1)))
        return (BareDisplayAudioRoute){0};
    unsigned backend = dig_count, mode = 0, hpd = 0;
    for (unsigned i = 0; i < dig_count; ++i) {
        const uint32_t ctl = dce_read(dig[i] + DIG_BE_CNTL), enabled = dce_read(dig[i] + DIG_BE_ENABLE);
        const unsigned inputs = (ctl >> 8) & 127;
        if (!(inputs & frontends) || !(enabled & 1))
            continue;
        if (inputs != frontends || backend != dig_count || enabled == UINT32_MAX)
            return (BareDisplayAudioRoute){0};
        backend = i;
        hpd = (ctl >> 28) & 7;
        mode = (enabled & DIG_BE_ON) == DIG_BE_ON ? (ctl >> 16) & 7 : DIG_MODE_DVI;
    }
    if (backend == dig_count)
        return (BareDisplayAudioRoute){0};
    const unsigned fe = (unsigned)__builtin_ctz(frontends);
    if (frontend)
        *frontend = fe;
    BareDisplayLink link = BARE_DISPLAY_LINK_SILENT;
    if (mode == DIG_MODE_HDMI)
        link = BARE_DISPLAY_LINK_HDMI;
    else if (mode == DIG_MODE_DP && profile != &kabini) {
        const uint32_t stream = dce_read(dig[fe] + DP_STREAM);
        if (stream != UINT32_MAX && (stream & DP_STREAM_ON) == DP_STREAM_ON)
            link = BARE_DISPLAY_LINK_DP;
    }
    BareDisplayAudioRoute route = {.link = link, .port = backend + 1, .audio_pci = audio_pci};
    if (hpd < profile->hpd) {
        const unsigned type = connectors[hpd].object_id & 255;
        if ((link == BARE_DISPLAY_LINK_DP && type == 0x13) ||
            (link == BARE_DISPLAY_LINK_HDMI && (type == 0x0c || type == 0x0d || (profile == &kabini && type == 0x13))))
            route.connector = connectors[hpd];
    }
    if (audio && (link == BARE_DISPLAY_LINK_HDMI || link == BARE_DISPLAY_LINK_DP)) {
        const unsigned pin = dce_audio_pin(fe, mode);
        if (pin == AMD_INVALID_PIN || (pin && dce_pin_shared(fe, backend, pin)))
            route.link = BARE_DISPLAY_LINK_SILENT;
        else
            route.amd_pin = pin;
    }
    return route;
}

static bool dce_dp_audio(const BareDisplayAudioRoute *route)
{
    if (route->link != BARE_DISPLAY_LINK_DP || !route->connector.gpio) {
        dp_link = (DceDpLink){0};
        return true;
    }
    const unsigned offset = dig[route->port - 1];
    const unsigned hpd = (dce_read(offset + DIG_BE_CNTL) >> 28) & 7;
    const uint32_t config = dce_read(offset + DP_CONFIG);
    const uint32_t control = dce_read(offset + DP_LINK_CONTROL);
    if (hpd >= profile->hpd || connectors[hpd].object_id != route->connector.object_id ||
        config == UINT32_MAX || control == UINT32_MAX)
        return false;
    const unsigned lanes = (config & 3) + 1;
    if (lanes == 3)
        return false;
    if (dp_link.port != route->port || dp_link.connector != route->connector.object_id || dp_link.lanes != lanes)
        dp_link = (DceDpLink){.port = route->port, .connector = route->connector.object_id, .lanes = lanes};
    if (!(control & DP_TRAINED)) {
        dp_link.next_probe = 0;
        dp_link.faults = 2;
        dp_link.ready = false;
        return false;
    }
    const uint64_t now = bare_time_us();
    if (now >= dp_link.next_probe) {
        dp_link.next_probe = now + DP_PROBE_US;
        const BareDceDpStatus status =
            bare_display_dce_aux_status((uintptr_t)registers, route->connector.gpio, hpd, lanes);
        dp_link.ready = status == BARE_DCE_DP_READY;
        switch (status) {
        case BARE_DCE_DP_READY:
            dp_link.healthy = true;
            dp_link.faults = 0;
            break;
        case BARE_DCE_DP_DOWN:
            if (dp_link.faults < 2)
                dp_link.faults = dp_link.healthy ? dp_link.faults + 1 : 2;
            break;
        case BARE_DCE_DP_UNKNOWN:
            break;
        }
    }
    return dp_link.faults < 2;
}

/* DCE8 routes the HDA pin through an indexed Azalia endpoint. Only own a
 * previously disabled endpoint, and leave the selector as firmware left it. */
enum {
    AZ_INDEX = 0x1780, AZ_STRIDE = 6, AZ_SPEAKERS = 0x25, AZ_PCM = 0x28,
    AZ_SINK = 0x3a, AZ_HOTPLUG = 0x54, AZ_CONFIG = 0x56,
    AZ_ACTIVE = UINT32_C(1) << 31, AZ_HDMI_STEREO = 0x10001,
    AZ_PCM_48K_16 = 0x04010401, HPD_LIVE = 0x12,
};
static const unsigned az_fields[] = {AZ_SINK, AZ_SPEAKERS, AZ_PCM, AZ_HOTPLUG};
static struct {
    unsigned base, hpd, port, written;
    uint32_t saved[4], value[4];
} endpoint;

static uint32_t az_access(unsigned base, unsigned reg, const uint32_t *write)
{
    const uint32_t selector = dce_read(base);
    if (selector == UINT32_MAX)
        return UINT32_MAX;
    dce_audio_write(base, reg);
    if (write)
        dce_audio_write(base + 1, *write);
    const uint32_t result = dce_read(base + 1);
    dce_audio_write(base, selector);
    return result;
}

static void release_endpoint(void)
{
    while (endpoint.written) {
        const unsigned i = --endpoint.written;
        if (az_access(endpoint.base, az_fields[i], NULL) != endpoint.value[i])
            break; /* Firmware or another driver took over. */
        az_access(endpoint.base, az_fields[i], &endpoint.saved[i]);
    }
    endpoint.base = endpoint.written = 0;
}

static bool hpd_live(unsigned hpd)
{
    const uint32_t status = dce_read(0x1807 + 3 * hpd);
    return status != UINT32_MAX && (status & HPD_LIVE) == HPD_LIVE;
}

static void prepare_endpoint(unsigned port, unsigned hpd, const uint8_t edid[256])
{
    unsigned base = 0;
    for (unsigned i = 0; i < profile->audio_pins; ++i) {
        const unsigned off = AZ_INDEX + AZ_STRIDE * i;
        const uint32_t config = az_access(off, AZ_CONFIG, NULL);
        if (az_access(off, AZ_HOTPLUG, NULL) & AZ_ACTIVE)
            return;
        if (!base && config && config != UINT32_MAX && (config >> 30) != 1)
            base = off;
    }
    if (!base || !hpd_live(hpd))
        return;
    for (unsigned i = 0; i < 4; ++i) {
        endpoint.saved[i] = az_access(base, az_fields[i], NULL);
        if (endpoint.saved[i] == UINT32_MAX)
            return;
    }
    if (endpoint.saved[3] & AZ_ACTIVE)
        return;
    endpoint.base = base;
    endpoint.hpd = hpd;
    endpoint.port = port;
    endpoint.value[0] = edid[8] | (uint32_t)edid[9] << 8 |
                        (uint32_t)edid[10] << 16 | (uint32_t)edid[11] << 24;
    endpoint.value[1] = (endpoint.saved[1] & ~UINT32_C(0x3007f)) | AZ_HDMI_STEREO;
    endpoint.value[2] = AZ_PCM_48K_16;
    endpoint.value[3] = endpoint.saved[3] | AZ_ACTIVE;
    for (unsigned i = 0; i < 4; ++i) {
        if (!hpd_live(hpd) || az_access(base, az_fields[i], NULL) != endpoint.saved[i] ||
            az_access(base, az_fields[i], &endpoint.value[i]) != endpoint.value[i]) {
            release_endpoint();
            return;
        }
        ++endpoint.written;
    }
}

BareDisplayAudioRoute bare_display_dce_route(void)
{
    if (!registers)
        return (BareDisplayAudioRoute){0};
    unsigned frontend = 0;
    BareDisplayAudioRoute route = dce_read_route(true, &frontend);
    if (profile == &kabini && endpoint.base &&
        (route.port != endpoint.port || !hpd_live(endpoint.hpd))) {
        if (stop_dce_pcm()) {
            release_endpoint();
            endpoint_unplugged = true;
        }
        route.link = BARE_DISPLAY_LINK_SILENT;
        return route;
    }
    if (profile == &kabini && endpoint_unplugged) {
        if (route.port && route.connector.gpio) {
            const unsigned hpd = (dce_read(dig[route.port - 1] + DIG_BE_CNTL) >> 28) & 7;
            if (hpd < profile->hpd && hpd_live(hpd)) {
                dce_prepare_hdmi();
                endpoint_unplugged = !endpoint.base;
            }
        }
        if (endpoint_unplugged)
            route.link = BARE_DISPLAY_LINK_SILENT;
    }
    const bool same_pcm = route.port == dce_pcm.port && route.connector.object_id == dce_pcm.connector &&
                          frontend == dce_pcm.front &&
                          (route.link == dce_pcm.link || route.link == BARE_DISPLAY_LINK_SILENT);
    if (!same_pcm)
        dce_pcm.claimed = false;
    if (hdmi_dto_unused() || (same_pcm && dce_pcm.claimed && dce_pcm.cold &&
                              dce_pcm.link == BARE_DISPLAY_LINK_HDMI))
        measure_hdmi_clock(&route, frontend);
    else
        hdmi_clock = (__typeof__(hdmi_clock)){0};
    const bool clock_lost = same_pcm && dce_pcm.claimed && !dce_pcm_clock_ready(dig[frontend]);
    if (dce_pcm.written && (!same_pcm || dce_pcm.stopping || route.amd_pin != dce_pcm.pin || clock_lost)) {
        if (!stop_dce_pcm())
            route.link = BARE_DISPLAY_LINK_SILENT;
        else if (route.link != BARE_DISPLAY_LINK_SILENT)
            route = dce_read_route(true, NULL);
    }
    if (route.link != BARE_DISPLAY_LINK_UNKNOWN)
        route_seen = true;
    else if (route_seen)
        route = (BareDisplayAudioRoute){.link = BARE_DISPLAY_LINK_SILENT, .audio_pci = audio_pci};
    const bool waiting_for_hdmi_clock = route.link == BARE_DISPLAY_LINK_HDMI && route.connector.gpio &&
                                        !route.amd_pin && hdmi_standard_mode(dig[frontend]) &&
                                        hdmi_dto_unused() && (!hdmi_clock.qualified ||
                                        dto_in_use_elsewhere(frontend, route.port));
    if (clock_lost || waiting_for_hdmi_clock || !dce_dp_audio(&route)) {
        stop_dce_pcm();
        route.link = BARE_DISPLAY_LINK_SILENT;
    }
    return route;
}

static void dce_audio_write(unsigned index, uint32_t value)
{
    index = dce_index(index);
    if (index != UINT32_MAX)
        registers[index] = value;
}

static bool shared_setting(unsigned reg)
{
    return reg == DTO_SOURCE || reg == DTO1_PHASE || reg == DTO1_MODULE ||
           reg == DTO0_PHASE || reg == DTO0_MODULE;
}

static uint32_t programmed_value(const DceAudioSetting *setting)
{
    if (setting->reg == AFMT_SOURCE)
        return (dce_pcm.pin - 3) / 2;
    if (setting->reg == DTO1_MODULE || setting->reg == DTO0_MODULE)
        return dce_pcm.module;
    if (setting->reg == DTO_SOURCE && dce_pcm.link == BARE_DISPLAY_LINK_HDMI)
        return dce_pcm.pipe;
    if (setting->reg == HDMI_ACR_CTS)
        return dce_pcm.cts << HDMI_CTS_SHIFT;
    if (setting->reg == HDMI_ACR_N)
        return dce_pcm.n;
    return setting->value;
}

static bool dto_in_use_elsewhere(unsigned front, unsigned port)
{
    const unsigned count = profile->dig;
    for (unsigned i = 0; i < count; ++i) {
        if (i + 1 == port)
            continue;
        const uint32_t enabled = dce_read(dig[i] + DIG_BE_ENABLE);
        if (enabled == UINT32_MAX)
            return true;
        if (!(enabled & 1))
            continue;
        const uint32_t ctl = dce_read(dig[i] + DIG_BE_CNTL);
        if (ctl == UINT32_MAX)
            return true;
        const unsigned mode = ctl >> 16 & 7;
        if (mode != DIG_MODE_HDMI && mode != DIG_MODE_DP && mode != DIG_MODE_DP_MST)
            continue;
        const unsigned inputs = ctl >> 8 & 127;
        for (unsigned j = 0; j < count; ++j) {
            if (!(inputs & (1u << j)))
                continue;
            const unsigned base = dig[j];
            if (j == front || (dce_read(base + AFMT_PACKET) & (AFMT_SEND | AFMT_TEST)) ||
                (mode == DIG_MODE_HDMI ? dce_read(base + HDMI_INFOFRAME) & HDMI_AUDIO_INFO_SEND :
                                         dce_read(base + DP_SECONDARY) & DP_AUDIO_PACKET_MASK))
                return true;
        }
    }
    return false;
}

static bool dp_dto_matches(void)
{
    return dce_read(DTO1_MODULE) == dce_pcm.module && dce_read(DTO1_PHASE) == DTO_DP_PHASE &&
           (dce_read(DTO_SOURCE) & (DTO_SELECT | DTO1_512FBR)) == DTO_SELECT_DP;
}

static bool hdmi_dto_matches(void)
{
    return (dce_read(DTO_SOURCE) & (DTO_SELECT | DTO0_PIPE)) == dce_pcm.pipe &&
           dce_read(DTO0_PHASE) == HDMI_DTO_PHASE && dce_read(DTO0_MODULE) == dce_pcm.module;
}

static bool stop_dce_pcm(void)
{
    if (!dce_pcm.written)
        return true;
    dce_pcm.stopping = true;
    const unsigned base = dig[dce_pcm.front];
    const uint32_t source = dce_read(base + AFMT_SOURCE);
    if (source == UINT32_MAX)
        return false;
    if ((source & 7) != (dce_pcm.pin - 3) / 2 && dce_pcm.written > 1) {
        dce_pcm.written = 0; /* Another owner took over the formatter. */
        return true;
    }
    const bool dto_matches = dce_pcm.link == BARE_DISPLAY_LINK_HDMI ? hdmi_dto_matches() : dp_dto_matches();
    const bool restore_dto = dce_pcm.cold && !dto_in_use_elsewhere(dce_pcm.front, dce_pcm.port) &&
                             (dce_pcm.written <= 4 || dto_matches);
    while (dce_pcm.written) {
        const unsigned i = dce_pcm.written - 1;
        const DceAudioSetting *setting = &dce_pcm.settings[i];
        const bool shared = shared_setting(setting->reg);
        if (shared && !restore_dto) {
            --dce_pcm.written;
            continue;
        }
        const unsigned index = shared ? setting->reg : base + setting->reg;
        const uint32_t live = dce_read(index);
        uint32_t saved = dce_pcm.saved[i] & setting->mask;
        if (live == UINT32_MAX)
            return false;
        const uint32_t outside = live & ~setting->mask;
        if (setting->reg == DP_SECONDARY && outside && outside != (dce_pcm.saved[i] & ~setting->mask))
            saved |= DP_SECONDARY_MASTER; /* Another packet user now needs the master enable. */
        if ((live & setting->mask) == programmed_value(setting) &&
            (live & setting->mask) != saved) {
            dce_audio_write(index, (live & ~setting->mask) | saved);
            const uint32_t observed = dce_read(index);
            if (observed == UINT32_MAX || (observed & setting->mask) != saved)
                return false;
        }
        --dce_pcm.written;
    }
    return true;
}

void bare_display_dce_pcm_stop(uint32_t pci, unsigned pin)
{
    if (pci == audio_pci && pin == dce_pcm.pin)
        stop_dce_pcm();
}

static bool dp_dto_prepared(void)
{
    const uint32_t phase = dce_read(DTO1_PHASE), module = dce_read(DTO1_MODULE);
    return (dce_read(DTO_SOURCE) & DTO_SELECT) == DTO_SELECT_DP &&
           phase && phase != UINT32_MAX && module && module != UINT32_MAX;
}

static uint32_t dp_reference_khz(void)
{
    if (!profile->dentist_dp_reference || !unspread_vco || (dce_read(DPREFCLK_CONTROL) & DPREFCLK_SOURCE))
        return 0;
    const uint32_t clock = dce_read(DENTIST_CLOCK);
    if (clock == UINT32_MAX || !(clock & DENTIST_DP_DONE) || ((clock >> 21 ^ clock >> 22) & 1))
        return 0;
    const unsigned did = clock >> DENTIST_DP_DIV_SHIFT & 127;
    if (did < 8)
        return 0;
    unsigned divider;
    if (did < 0x40)
        divider = did;
    else if (did < 0x60)
        divider = 64 + 2 * (did - 0x40);
    else if (did < 0x7e)
        divider = 128 + 4 * (did - 0x60);
    else
        divider = 248 + 264 * (did - 0x7e);
    return unspread_vco * 4 / divider; /* Divider is expressed in quarters. */
}

static bool dto_can_start_cold(void)
{
    const uint32_t source = dce_read(DTO_SOURCE);
    return (source & DTO_SELECT) <= DTO_SELECT_DP && !(source & DTO1_512FBR) &&
           !dce_read(DTO1_PHASE) && !dce_read(DTO1_MODULE);
}

static bool hdmi_standard_mode(unsigned base)
{
    const uint32_t control = dce_read(base + HDMI_CONTROL);
    if (profile == &kabini)
        return control != UINT32_MAX && !(control & HDMI_DEEP_COLOR) && (control & 1);
    return (control & (HDMI_PACKET_GEN | HDMI_DEEP_COLOR | HDMI_CLOCK_DIVIDE)) == HDMI_PACKET_GEN;
}

static bool hdmi_dto_unused(void)
{
    const uint32_t select = dce_read(DTO_SOURCE) & DTO_SELECT;
    if (profile == &kabini && (select == 0 || select == DTO_SELECT_DP))
        return !dce_read(DTO0_PHASE) && dce_read(DTO0_MODULE) <= 1 &&
               !dce_read(DTO1_PHASE) && dce_read(DTO1_MODULE) <= 1;
    return !select && !dce_read(DTO0_MODULE) && !dce_read(DTO0_PHASE);
}

static bool scanout_sample(unsigned offset, unsigned htotal, unsigned vtotal, DceScanoutSample *sample)
{
    const uint32_t frame = dce_read(offset + CRTC_FRAME_COUNT);
    const uint32_t before = dce_read(offset + CRTC_STATUS);
    const uint64_t start = bare_time_us();
    const uint32_t position = dce_read(offset + CRTC_POSITION);
    const uint64_t end = bare_time_us();
    const uint32_t after = dce_read(offset + CRTC_STATUS);
    const unsigned h = position >> 16 & 0x3fff, v = position & 0x3fff;
    if (frame == UINT32_MAX || frame != dce_read(offset + CRTC_FRAME_COUNT) ||
        ((before | after) & CRTC_VBLANK) || position == UINT32_MAX || h >= htotal || v >= vtotal ||
        end - start > 20)
        return false;
    /* The counter advances at vsync. Keep samples in active scanout to
     * avoid straddling a blanking boundary or using an interlaced field. */
    *sample = (DceScanoutSample){start + (end - start) / 2, frame & DCE_FRAME_MASK, v * htotal + h};
    return true;
}

static bool close_pixel_rates(uint32_t expected, uint32_t rate)
{
    const uint32_t diff = rate > expected ? rate - expected : expected - rate;
    return (uint64_t)diff * 2500 <= expected; /* 400 ppm. */
}

static uint32_t scanout_rate(DceScanoutSample sample, DceScanoutSample previous, unsigned frame_pixels)
{
    const uint64_t elapsed = sample.stamp - previous.stamp;
    const unsigned frames = (sample.frame - previous.frame) & DCE_FRAME_MASK;
    if (!frames || frames > 512 || elapsed < HDMI_SAMPLE_MIN_US || elapsed > HDMI_SAMPLE_MAX_US)
        return 0;
    const uint64_t pixels = (uint64_t)frames * frame_pixels + sample.pixel - previous.pixel;
    const uint64_t rate = (pixels * 10000 + elapsed / 2) / elapsed;
    return rate >= 250000 && rate <= 3400000 ? (uint32_t)rate : 0;
}

static uint32_t measure_hdmi_clock(const BareDisplayAudioRoute *route, unsigned frontend)
{
    if (route->link != BARE_DISPLAY_LINK_HDMI || !route->connector.gpio ||
        !hdmi_standard_mode(dig[frontend]))
        goto reset;
    const unsigned pipe = dce_read(dig[frontend] + DIG_FE_CNTL) & 7;
    if (pipe >= profile->pipes)
        goto reset;
    const unsigned offset = pipes[pipe];
    const uint32_t h = dce_read(offset + CRTC_H_TOTAL), v = dce_read(offset + CRTC_V_TOTAL);
    if (((h | v) & ~UINT32_C(0x3fff)) || h < screen.width || v < screen.height ||
        !(dce_read(offset + CRTC_CONTROL) & CRTC_MASTER_ACTIVE) ||
        (dce_read(offset + CRTC_V_TOTAL_CONTROL) & CRTC_VARIABLE_TOTAL) ||
        (dce_read(offset + CRTC_INTERLACE) & 1) ||
        (dce_read(offset + CRTC_COUNT_CONTROL) & 31) ||
        (dce_read(offset + CRTC_STEREO_CONTROL) & CRTC_STEREO_ENABLE))
        goto reset;
    const unsigned htotal = h + 1, vtotal = v + 1;
    if (hdmi_clock.pipe_offset != offset || hdmi_clock.htotal != htotal ||
        hdmi_clock.vtotal != vtotal || hdmi_clock.port != route->port ||
        hdmi_clock.connector != route->connector.object_id) {
        hdmi_clock = (__typeof__(hdmi_clock)){
            .pipe_offset = offset, .htotal = htotal, .vtotal = vtotal,
            .port = route->port, .connector = route->connector.object_id,
        };
    }
    const uint64_t now = bare_time_us();
    if (hdmi_clock.previous.stamp && now - hdmi_clock.previous.stamp < HDMI_SAMPLE_MIN_US)
        return hdmi_clock.qualified ? hdmi_clock.rate : 0;
    DceScanoutSample sample;
    if (!scanout_sample(offset, htotal, vtotal, &sample)) {
        if (now - hdmi_clock.previous.stamp > HDMI_SAMPLE_MAX_US)
            goto reset;
        return hdmi_clock.qualified ? hdmi_clock.rate : 0;
    }
    if (hdmi_clock.previous.stamp) {
        const uint32_t rate = scanout_rate(sample, hdmi_clock.previous, htotal * vtotal);
        if (!rate || !close_pixel_rates(hdmi_clock.rate, rate)) {
            hdmi_clock.rate = rate;
            hdmi_clock.qualified = false;
        } else {
            hdmi_clock.qualified = true;
        }
    }
    hdmi_clock.previous = sample;
    return hdmi_clock.qualified ? hdmi_clock.rate : 0;
reset:
    hdmi_clock = (__typeof__(hdmi_clock)){0};
    return 0;
}

static uint32_t hdmi_tmds_100hz(unsigned base)
{
    const uint32_t dto = dce_read(DTO_SOURCE);
    const unsigned pipe = dce_read(base + DIG_FE_CNTL) & 7;
    const uint32_t phase = dce_read(DTO0_PHASE), module = dce_read(DTO0_MODULE);
    if (!hdmi_standard_mode(base) ||
        (dto & (DTO_SELECT | DTO0_PIPE)) != pipe ||
        (phase != 24000 && phase != 240000) || !module || module == UINT32_MAX ||
        module > 3400000)
        return 0;
    const uint32_t rate = phase == 24000 ? module * 10 : module;
    return rate >= 250000 && rate <= 3400000 ? rate : 0;
}

static void hdmi_acr_48khz(uint32_t tmds, uint32_t *n, uint32_t *cts)
{
    /* tmds is in 100 Hz. An exact CTS is possible when tmds*N divides 61440. */
    unsigned divisor = 61440, remainder = tmds % divisor;
    while (remainder) {
        const unsigned next = divisor % remainder;
        divisor = remainder;
        remainder = next;
    }
    const unsigned step = 61440 / divisor;
    unsigned exact_n = ((6144 + step / 2) / step) * step;
    if (exact_n < 4096)
        exact_n = ((4096 + step - 1) / step) * step;
    const uint64_t exact_cts = (uint64_t)tmds * exact_n / 61440;
    if (exact_n >= 4096 && exact_n <= 20480 && exact_cts <= HDMI_N_MASK) {
        *n = exact_n;
        *cts = (uint32_t)exact_cts;
    } else {
        *n = 6144;
        *cts = (tmds + 5) / 10;
    }
}

static bool dce_pcm_clock_ready(unsigned base)
{
    if (dce_pcm.link == BARE_DISPLAY_LINK_HDMI) {
        const uint32_t rate = hdmi_tmds_100hz(base);
        if (!dce_pcm.written)
            return rate || (hdmi_dto_unused() && hdmi_clock.qualified);
        return rate == dce_pcm.tmds &&
               (!dce_pcm.cold || (hdmi_dto_matches() && hdmi_clock.qualified &&
                                  close_pixel_rates(rate, hdmi_clock.rate) &&
                                  !dto_in_use_elsewhere(dce_pcm.front, dce_pcm.port)));
    }
    if (dce_pcm.cold && (dp_reference_khz() * 10 != dce_pcm.module ||
                        dto_in_use_elsewhere(dce_pcm.front, dce_pcm.port)))
        return false;
    if (dce_pcm.written)
        return (dce_pcm.cold ? dp_dto_matches() : dp_dto_prepared()) &&
               (dce_read(base + DP_AUDIO_N) & DP_AUDIO_N_MASK) == DP_AUDIO_N_DEFAULT &&
               dce_read(base + DP_TIMESTAMP) != UINT32_MAX &&
               (dce_read(base + DP_TIMESTAMP) & DP_TIMESTAMP_AUTO);
    if (!dce_pcm.cold)
        return dp_dto_prepared();
    return dto_can_start_cold() || dp_dto_matches();
}

bool bare_display_dce_pcm_start(const BareDisplayAudioRoute *expected, unsigned pin)
{
    const bool hdmi = expected->link == BARE_DISPLAY_LINK_HDMI;
    if (!registers || !expected->audio_pci || expected->audio_pci != audio_pci ||
        (!hdmi && expected->link != BARE_DISPLAY_LINK_DP) || !expected->connector.gpio)
        return true;
    unsigned front;
    const BareDisplayAudioRoute route = dce_read_route(true, &front);
    if (route.link != expected->link || route.port != expected->port ||
        route.connector.object_id != expected->connector.object_id || (!hdmi && !dce_dp_audio(&route)))
        return false;
    if (dce_pcm.written && dce_pcm.stopping)
        return false;
    if (route.amd_pin)
        return route.amd_pin == pin;
    const unsigned base = dig[front];
    uint32_t tmds = hdmi ? hdmi_tmds_100hz(base) : 0;
    const bool cold_hdmi = hdmi && !tmds && hdmi_standard_mode(base) && hdmi_dto_unused();
    const bool cold_dp = !hdmi && !dp_dto_prepared();
    const bool cold = cold_hdmi || cold_dp;
    const uint32_t reference = cold_dp && dto_can_start_cold() ? dp_reference_khz() : 0;
    if (cold_hdmi) {
        tmds = measure_hdmi_clock(&route, front);
        if (!tmds)
            return false;
    }
    if ((cold_dp && !reference) || (hdmi && !tmds))
        return true;
    if (cold && dto_in_use_elsewhere(front, route.port))
        return false;
    if ((!hdmi && !dp_link.ready) || dce_pcm.written || pin < 3 || !(pin & 1) ||
        (pin - 3) / 2 >= profile->audio_pins ||
        dce_pin_shared(front, route.port - 1, pin))
        return false;

    const uint32_t packet = dce_read(base + AFMT_PACKET);
    if (packet == UINT32_MAX || (packet & (AFMT_SEND | AFMT_TEST)))
        return false;
    if (hdmi) {
        if ((dce_read(base + HDMI_INFOFRAME) & (HDMI_AUDIO_INFO_SEND | HDMI_AUDIO_INFO_CONT)) ||
            (dce_read(base + HDMI_ACR_PACKET) & (HDMI_ACR_SEND | HDMI_ACR_AUTO)))
            return false;
    } else if (dce_read(base + DP_SECONDARY) & DP_AUDIO_PACKET_MASK) {
        return false;
    }

    const DceAudioSetting *settings = hdmi ? hdmi_settings : dp_settings;
    const unsigned count = hdmi ? sizeof(hdmi_settings) / sizeof(hdmi_settings[0]) :
                                  sizeof(dp_settings) / sizeof(dp_settings[0]);
    for (unsigned i = 0; i < count; ++i) {
        const unsigned reg = settings[i].reg;
        const bool shared = shared_setting(reg);
        if (shared && !cold)
            continue;
        const uint32_t value = dce_read(shared ? reg : base + reg);
        if (value == UINT32_MAX)
            return false;
        dce_pcm.saved[i] = value;
    }
    dce_pcm.stopping = false;
    dce_pcm.cold = cold;
    dce_pcm.module = cold_hdmi ? tmds : reference * 10;
    dce_pcm.pipe = dce_read(base + DIG_FE_CNTL) & 7;
    dce_pcm.link = route.link;
    dce_pcm.settings = settings;
    dce_pcm.tmds = tmds;
    if (hdmi)
        hdmi_acr_48khz(tmds, &dce_pcm.n, &dce_pcm.cts);
    dce_pcm.front = front;
    dce_pcm.pin = pin;
    dce_pcm.port = route.port;
    dce_pcm.connector = route.connector.object_id;
    for (unsigned i = 0; i < count; ++i) {
        const DceAudioSetting *setting = &settings[i];
        const bool shared = shared_setting(setting->reg);
        if (shared && !cold)
            continue;
        const unsigned index = shared ? setting->reg : base + setting->reg;
        const uint32_t value = programmed_value(setting);
        const uint32_t live = dce_read(index);
        if (live == UINT32_MAX || (live & setting->mask) != (dce_pcm.saved[i] & setting->mask)) {
            stop_dce_pcm();
            return false;
        }
        dce_pcm.written = i + 1;
        if ((live & setting->mask) != value)
            dce_audio_write(index, (live & ~setting->mask) | value);
        const uint32_t observed = dce_read(index);
        /* Update requests may clear after hardware consumes them. */
        const bool update = setting->mask == AFMT_CS_UPDATE || setting->reg == AFMT_INFO_UPDATE;
        if (observed == UINT32_MAX || ((observed & setting->mask) != value && !update)) {
            stop_dce_pcm();
            return false;
        }
    }
    if (!dce_pcm_clock_ready(base)) {
        stop_dce_pcm();
        return false;
    }
    dce_pcm.claimed = true;
    return true;
}

unsigned bare_display_dce_edid(uint8_t edid[256], BareDisplayLink *source)
{
    if (!registers)
        return 0;
    const BareDisplayAudioRoute initial = dce_read_route(false, NULL);
    if (!initial.connector.gpio)
        return 0;
    unsigned bytes = 0;
    if (initial.link == BARE_DISPLAY_LINK_HDMI) {
        bytes = profile == &kabini ? bare_display_dce8_ddc((uintptr_t)registers, initial.connector.gpio, edid) :
                                     bare_display_dce_ddc((uintptr_t)registers, initial.connector.gpio, edid);
    } else if (initial.link == BARE_DISPLAY_LINK_DP) {
        const unsigned hpd = (dce_read(dig[initial.port - 1] + DIG_BE_CNTL) >> 28) & 7;
        if (hpd < profile->hpd && connectors[hpd].object_id == initial.connector.object_id)
            bytes = bare_display_dce_aux_edid((uintptr_t)registers, initial.connector.gpio, hpd, edid);
    }
    if (!bytes)
        return 0;
    const BareDisplayAudioRoute current = dce_read_route(false, NULL);
    if (current.link != initial.link || current.port != initial.port ||
        current.connector.object_id != initial.connector.object_id)
        return 0;
    *source = initial.link;
    return bytes;
}

/* A BIOS may leave a passive DP++ adapter in single-link DVI mode.
 * Only select HDMI with a live receiver, HDMI VSDB and explicit LPCM. */
static bool hdmi_receiver(const uint8_t cta[128])
{
    if (!bare_hda_cta_stereo(cta))
        return false;
    for (unsigned i = 4; i < cta[2];) {
        const unsigned tag = cta[i++], len = tag & 31;
        if (len > cta[2] - i)
            return false;
        if ((tag >> 5) == 3 && len >= 5 && cta[i] == 3 && cta[i + 1] == 12 && !cta[i + 2])
            return true;
        i += len;
    }
    return false;
}

static void dce_prepare_hdmi(void)
{
    unsigned front = 0;
    const BareDisplayAudioRoute route = dce_read_route(false, &front);
    if (!route.port || endpoint.base)
        return;
    const unsigned be = dig[route.port - 1], fe = dig[front];
    const uint32_t ctl = dce_read(be + DIG_BE_CNTL);
    const unsigned hpd = (ctl >> 28) & 7;
    const unsigned protocol = (ctl >> 16) & 7;
    if (hpd >= profile->hpd || (protocol != DIG_MODE_DVI && protocol != DIG_MODE_HDMI) ||
        dce_read(be + DIG_BE_ENABLE) != DIG_BE_ON || (dce_read(fe + DP_STREAM) & DP_STREAM_ON) ||
        (dce_read(fe + AFMT_PACKET) & AFMT_SEND))
        return;
    for (unsigned i = 0; i < profile->dig; ++i)
        if (i + 1 != route.port && (dce_read(dig[i] + DIG_BE_ENABLE) & 1))
            return;
    const unsigned sense = 0x1807 + 3 * hpd;
    const unsigned type = connectors[hpd].object_id & 255;
    const uint32_t status = dce_read(sense);
    if ((type != 0x13 && type != 0x0c) || status == UINT32_MAX || (status & 0x12) != 0x12)
        return;
    uint8_t edid[256];
    if (bare_display_dce8_ddc((uintptr_t)registers, connectors[hpd].gpio, edid) != 256 ||
        !hdmi_receiver(edid + 128) || status != dce_read(sense) || ctl != dce_read(be + DIG_BE_CNTL))
        return;
    const uint32_t hdmi = dce_read(fe + HDMI_CONTROL);
    if (hdmi == UINT32_MAX || (hdmi & (HDMI_DEEP_COLOR | 0x100)))
        return;
    const uint32_t mode = (ctl & ~UINT32_C(0x70000)) | (DIG_MODE_HDMI << 16);
    dce_audio_write(fe + HDMI_CONTROL, hdmi | 1);
    dce_audio_write(be + DIG_BE_CNTL, mode);
    if (dce_read(be + DIG_BE_CNTL) == mode && hdmi_standard_mode(fe) && dce_read(sense) == status)
        prepare_endpoint(route.port, hpd, edid);
    if (!endpoint.base) {
        dce_audio_write(be + DIG_BE_CNTL, ctl);
        dce_audio_write(fe + HDMI_CONTROL, hdmi);
    }
}

bool bare_display_dce_clock_pending(void)
{
    return profile == &kabini && endpoint.base && !hdmi_clock.qualified &&
           hdmi_dto_unused() && hpd_live(endpoint.hpd);
}
