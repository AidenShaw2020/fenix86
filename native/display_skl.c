/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display.h"
#include "edid.h"
#include "pci_host.h"
#include "mirror.h"
#include "hda_display.h"
#include "display_dp_aux.h"
#include "x86.h"
#include <string.h>

enum {
    TRANS_CONF = 0x70008, TRANS_DDI = 0x60400, TRANS_DDI_EDP = 0x6f400,
    PLANE_CTL = 0x70180, PLANE_STRIDE = 0x70188, PLANE_POS = 0x7018c,
    PLANE_SIZE = 0x70190, PLANE_SURF = 0x7019c, PLANE_OFFSET = 0x701a4,
    PLANE_LIVE = 0x701ac, PIPE_STEP = 0x1000,
    DDI_BUF = 0x64000, DP_TP_CTL = 0x64040, PORT_STEP = 0x100,
    DPLL_CFGCR1_PLL1 = 0x6c040, DPLL_CFGCR_STEP = 8,
    DPLL_CTRL1 = 0x6c058, DPLL_CTRL2 = 0x6c05c, DPLL_STATUS = 0x6c060,
    ACTIVE = 1u << 30, DDI_IDLE = 1u << 7,
    COLOR_MASK = 15u << 24, COLOR_XRGB = 4u << 24, COLOR_RGB_ORDER = 1u << 20,
    UNSUPPORTED_PLANE = (1u << 15) | (7u << 10) | (1u << 8) | (3u << 4) | 3u,
    DDI_HDMI = 0, DDI_DVI = 1, DDI_DP_SST = 2,
    DDI_WIDTH_SHIFT = 1, DDI_WIDTH_MASK = 7u << DDI_WIDTH_SHIFT,
    DP_MST = 1u << 27, DP_TRAIN_MASK = 7u << 8, DP_NORMAL = 3u << 8,
};
#define ENABLE (UINT32_C(1) << 31)
#define SURFACE_MASK UINT32_C(0xfffff000)

static uintptr_t audio_regs;
static bool shared_active;
static unsigned shared_port;
static unsigned shared_ddi(void)
{
    return 0x82030006u | (shared_port << 28);
}
static BareFramebuffer audio_framebuffer;
static unsigned audio_fb_offset;
static bool audio_link_seen;
static uint8_t audio_aux[4];
static uint8_t display_ddc[3];
/* Some Coffee Lake VBTs assign the same DDC pin to DDI D and an internal
 * panel. A single UEFI sink may supply the initial HDMI capability only
 * while its original scanout and PCH port remain connected. */
static uint8_t initial_edid[256];
static bool initial_hdmi, pace_1080;
static bool port_d_live(void);
static uint64_t recovery_poll_at;

typedef struct {
    uint64_t next_probe;
    unsigned misses;
    unsigned lane_faults;
    bool answered;
    bool current_fault, recovery_attempted, recovery_disabled;
} AuxLink;

static AuxLink aux_links[4];

bool bare_display_ddi_id(uint32_t pci_id)
{
    if ((uint16_t)pci_id != 0x8086)
        return false;
    switch (pci_id >> 16) {
    case 0x1902: case 0x1906: case 0x190a: case 0x190b: case 0x190e:
    case 0x1912: case 0x1913: case 0x1916: case 0x1917: case 0x191a:
    case 0x191b: case 0x191d: case 0x191e: case 0x1921: case 0x1923:
    case 0x1926: case 0x1927: case 0x192a: case 0x192b: case 0x192d:
    case 0x1932: case 0x193a: case 0x193b: case 0x193d:
    /* Kaby Lake and Amber Lake. */
    case 0x5902: case 0x5906: case 0x5908: case 0x590a: case 0x590b: case 0x590e:
    case 0x5912: case 0x5913: case 0x5915: case 0x5916: case 0x5917: case 0x591a:
    case 0x591b: case 0x591c: case 0x591d: case 0x591e: case 0x5921: case 0x5923:
    case 0x5926: case 0x5927: case 0x593b: case 0x87c0: case 0x87ca:
    /* Coffee Lake and Whiskey Lake. */
    case 0x3e90: case 0x3e91: case 0x3e92: case 0x3e93: case 0x3e94: case 0x3e96:
    case 0x3e98: case 0x3e99: case 0x3e9a: case 0x3e9b: case 0x3e9c: case 0x3ea0:
    case 0x3ea1: case 0x3ea2: case 0x3ea3: case 0x3ea4: case 0x3ea5: case 0x3ea6:
    case 0x3ea7: case 0x3ea8: case 0x3ea9:
    /* Comet Lake. */
    case 0x9b21: case 0x9b41: case 0x9ba2: case 0x9ba4: case 0x9ba5: case 0x9ba8:
    case 0x9baa: case 0x9bac: case 0x9bc2: case 0x9bc4: case 0x9bc5: case 0x9bc6:
    case 0x9bc8: case 0x9bca: case 0x9bcc: case 0x9be6: case 0x9bf6:
        return true;
    default:
        return false;
    }
}

static uint32_t read32(unsigned reg)
{
    return *(const volatile uint32_t *)(audio_regs + reg);
}

static unsigned dp_source_rate(unsigned port)
{
    const uint32_t routing = read32(DPLL_CTRL2);
    const unsigned offset = port * 3;
    if (!(routing & (1u << offset)) || (routing & (1u << (15 + port))))
        return 0;
    const unsigned pll = (routing >> (offset + 1)) & 3;
    const unsigned clock = (read32(DPLL_CTRL1) >> (pll * 6)) & 63;
    if ((clock & 0x21) != 1 || !(read32(DPLL_STATUS) & (1u << (pll * 8))))
        return 0;
    static const uint8_t rates[] = {0x14, 0x0a, 0x06};
    const unsigned encoding = (clock >> 1) & 7;
    return encoding < sizeof(rates) ? rates[encoding] : 0;
}

typedef enum { AUX_UNCERTAIN, AUX_ABSENT, AUX_PRESENT } AuxResult;

static void write32(unsigned reg, uint32_t value)
{
    *(volatile uint32_t *)(audio_regs + reg) = value;
}

static int aux_transfer(unsigned channel, const uint8_t *request, unsigned bytes, uint8_t response[20])
{
    enum {
        AUX_CTL = 0x64010, AUX_DATA = 4,
        DONE = 1u << 30, TIMEOUT = 1u << 28, RECEIVE_ERROR = 1u << 25,
        MAX_TIMEOUT = 3u << 26, SIZE_SHIFT = 20,
        SYNC_LENGTHS = (17u << 5) | 31u, /* Fast wake 18, normal sync 32. */
        SOFTWARE_TIMEOUT_US = 3000,
    };
    const uint32_t busy = UINT32_C(1) << 31;
    const unsigned reg = AUX_CTL + channel * PORT_STEP;
    if (read32(reg) & busy)
        return AUX_ALREADY_BUSY;
    for (unsigned i = 0; i < bytes;) {
        const unsigned offset = i;
        uint32_t word = 0;
        for (unsigned shift = 32; shift && i < bytes; ++i) {
            shift -= 8;
            word |= (uint32_t)request[i] << shift;
        }
        write32(reg + AUX_DATA + offset, word);
    }
    write32(reg, busy | DONE | TIMEOUT | RECEIVE_ERROR | MAX_TIMEOUT |
                 (bytes << SIZE_SHIFT) | SYNC_LENGTHS);
    const uint64_t until = bare_time_us() + SOFTWARE_TIMEOUT_US;
    for (unsigned poll = 0; poll < 100000; ++poll) {
        const uint32_t status = read32(reg);
        if (!(status & busy)) {
            if (status & TIMEOUT)
                return AUX_HW_TIMEOUT;
            const unsigned length = status >> SIZE_SHIFT & 31;
            if (!(status & DONE) || (status & RECEIVE_ERROR) || !length || length > 20)
                return AUX_UNCERTAIN_XFER;
            for (unsigned i = 0; i < length;) {
                const uint32_t word = read32(reg + AUX_DATA + i);
                for (unsigned shift = 32; shift && i < length; ++i) {
                    shift -= 8;
                    response[i] = (uint8_t)(word >> shift);
                }
            }
            return (int)length;
        }
        if (bare_time_us() >= until)
            break;
        cpu_pause();
    }
    return AUX_UNCERTAIN_XFER;
}

static int aux_native_read(unsigned channel, unsigned address, unsigned bytes, uint8_t response[20])
{
    const uint8_t request[] = {0x90 | (uint8_t)(address >> 16),
                               (uint8_t)(address >> 8), (uint8_t)address, (uint8_t)(bytes - 1)};
    return aux_transfer(channel, request, sizeof(request), response);
}

static AuxResult aux_read_revision(unsigned channel)
{
    uint8_t response[20];
    const int size = aux_native_read(channel, 0, 1, response);
    if (size == AUX_HW_TIMEOUT || (size == 1 && response[0] == 0x10))
        return AUX_ABSENT;
    if (size == 2 && !response[0] && response[1] >= 0x10 && response[1] < 0x30)
        return AUX_PRESENT;
    return AUX_UNCERTAIN;
}

typedef enum { DP_LANES_UNKNOWN, DP_LANES_FAULT, DP_LANES_READY } DpLanes;

static DpLanes dp_check_lanes(unsigned channel, unsigned lanes, unsigned rate, unsigned buffer_lanes)
{
    enum {
        LINK_BW_SET = 0x100,
        LANE_STATUS = 0x202,
    };
    if (lanes != 1 && lanes != 2 && lanes != 4)
        return DP_LANES_UNKNOWN;
    uint8_t response[20];
    if (aux_native_read(channel, LINK_BW_SET, 2, response) != 3 || response[0])
        return DP_LANES_UNKNOWN;
    switch (response[1]) {
    case 0x06: case 0x0a: case 0x14: case 0x1e: /* 8b/10b link rates. */
        break;
    default:
        return DP_LANES_UNKNOWN;
    }
    const unsigned sink_lanes = response[2] & BARE_DP_LANE_COUNT_MASK;
    if (sink_lanes != lanes || (rate && (response[1] != rate || buffer_lanes != lanes)))
        return DP_LANES_FAULT;
    if (aux_native_read(channel, LANE_STATUS, 3, response) != 4 || response[0])
        return DP_LANES_UNKNOWN;
    return bare_dp_lanes_equalized(response + 1, lanes) ? DP_LANES_READY : DP_LANES_FAULT;
}

static bool dp_sink_usable(unsigned port, unsigned lanes, unsigned buffer_lanes, bool require_ready)
{
    const unsigned channel = audio_aux[port - 1];
    if (!channel || channel > 3)
        return true;
    AuxLink *link = &aux_links[port - 1];
    const uint64_t now = bare_time_us();
    if (now >= link->next_probe) {
        link->next_probe = now + 500000;
        link->current_fault = false;
        switch (aux_read_revision(channel)) {
        case AUX_PRESENT:
            link->answered = true;
            link->misses = 0;
            switch (dp_check_lanes(channel, lanes, dp_source_rate(port), buffer_lanes)) {
            case DP_LANES_READY:
                if (link->lane_faults == 2)
                    bare_serial("Fenix86: DisplayPort lanes recovered\n");
                link->lane_faults = 0;
                link->recovery_attempted = false;
                break;
            case DP_LANES_FAULT:
                link->current_fault = true;
                if (link->lane_faults < 2 && ++link->lane_faults == 2)
                    bare_serial("Fenix86: DisplayPort lane status lost\n");
                break;
            case DP_LANES_UNKNOWN:
                break;
            }
            break;
        case AUX_ABSENT:
            if (link->misses < 2)
                ++link->misses;
            if (link->misses == 2) {
                link->lane_faults = 0;
                link->recovery_attempted = false;
            }
            break;
        case AUX_UNCERTAIN:
            break;
        }
    }
    /* A receiver can provide EDID on AUX even while the main link is down. */
    return !link->answered || (link->misses < 2 && (!require_ready || link->lane_faults < 2));
}

void bare_display_intel_bind(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    if (boot->display_kind != BARE_DISPLAY_INTEL_DDI || !boot->display_mmio ||
        !bare_framebuffer_valid(framebuffer) || (boot->display_fb_offset & ~SURFACE_MASK) ||
        (framebuffer->format != BARE_PIXELS_BGRX && framebuffer->format != BARE_PIXELS_RGBX))
        return;
    audio_regs = boot->display_mmio;
    audio_framebuffer = *framebuffer;
    audio_fb_offset = boot->display_fb_offset;
    for (unsigned i = 0; i < sizeof(audio_aux); ++i)
        audio_aux[i] = boot->display_aux[i];
    for (unsigned i = 0; i < sizeof(display_ddc); ++i)
        display_ddc[i] = boot->display_ddc[i];
    bare_pair_bind(framebuffer);
    pace_1080 = initial_hdmi = false;
    if (boot->firmware == BARE_UEFI && boot->display_pci == 0x80001000u &&
        bare_pci_read((BarePci){boot->display_pci}, 0) == 0x3e928086u &&
        bare_pci_read((BarePci){0x8000f800u}, 0) == 0xa3088086u &&
        boot->edid_bytes == 256 && boot->edid[126] == 1 && (boot->edid[20] & 128) &&
        edid_valid_bytes(boot->edid, 256) == 256 && bare_hda_cta_stereo(boot->edid + 128)) {
        const BareDisplayAudioRoute initial = bare_display_intel_route();
        if (initial.link == BARE_DISPLAY_LINK_HDMI && initial.port == 3 && port_d_live()) {
            memcpy(initial_edid, boot->edid, sizeof(initial_edid));
            pace_1080 = initial_hdmi = true;
        }
    }
}

static bool pipe_uses_framebuffer(unsigned pipe)
{
    const unsigned regs = pipe * PIPE_STEP;
    const unsigned control = read32(PLANE_CTL + regs);
    const unsigned format = COLOR_XRGB |
        (audio_framebuffer.format == BARE_PIXELS_RGBX ? COLOR_RGB_ORDER : 0);
    const unsigned mask = ENABLE | COLOR_MASK | COLOR_RGB_ORDER | UNSUPPORTED_PLANE;
    const unsigned size = read32(PLANE_SIZE + regs);
    return (read32(TRANS_CONF + regs) & (ENABLE | ACTIVE)) == (ENABLE | ACTIVE) &&
           (control & mask) == (ENABLE | format) &&
           (read32(PLANE_STRIDE + regs) & 0xfff) * 64u == audio_framebuffer.stride_bytes &&
           (size & 0xffff) + 1 == audio_framebuffer.width &&
           (size >> 16) + 1 == audio_framebuffer.height &&
           !read32(PLANE_POS + regs) && !read32(PLANE_OFFSET + regs) &&
           (read32(PLANE_SURF + regs) & (SURFACE_MASK | 5u)) == audio_fb_offset &&
           (read32(PLANE_LIVE + regs) & SURFACE_MASK) == audio_fb_offset;
}

/* The firmware plane is single buffered. Begin the top-down copy near
 * the end of active scanout, with a short margin before wraparound.
 * Only the display worker waits. A stuck scanline disables pacing. */
void bare_display_intel_pace(const BareFramebuffer *fb)
{
    static bool timed_out;
    if (timed_out || !audio_regs || !pace_1080 || fb->span.base != audio_framebuffer.span.base ||
        fb->width != 1920 || fb->height != 1080)
        return;
    unsigned pipe = 0;
    while (pipe < 3 && !pipe_uses_framebuffer(pipe))
        ++pipe;
    if (pipe == 3)
        return;
    const unsigned regs = pipe * PIPE_STEP;
    const uint32_t vtotal = read32(0x6000c + regs);
    if ((vtotal & 0x1fff) != 1079 || ((vtotal >> 16) & 0x1fff) != 1124)
        return;
    const uint64_t start = bare_time_us();
    for (;;) {
        const unsigned line = read32(0x70000 + regs) & 0x1fff;
        if (line >= 1125 || (line >= 1030 && line < 1115))
            return;
        if (bare_time_us() - start > 17500) {
            timed_out = true;
            return;
        }
        for (unsigned i = 0; i < 100; ++i)
            __asm__ volatile ("pause");
    }
}

static BareDisplayAudioRoute read_route_pipe(bool require_ready, unsigned *pipe_out)
{
    if (!audio_regs)
        return (BareDisplayAudioRoute){0};

    uint32_t routes[3], selected = 0;
    unsigned selected_pipe = 0;
    for (unsigned pipe = 0; pipe < 3; ++pipe) {
        routes[pipe] = read32(TRANS_DDI + pipe * PIPE_STEP);
        if ((routes[pipe] & ENABLE) && pipe_uses_framebuffer(pipe)) {
            if (selected)
                return (BareDisplayAudioRoute){0};
            selected = routes[pipe];
            selected_pipe = pipe;
        }
    }
    if (!selected)
        return (BareDisplayAudioRoute){0};
    const uint32_t edp = read32(TRANS_DDI_EDP);
    if (edp & ENABLE) {
        /* eDP can run independently. Reject an unknown input or a clone of
         * the framebuffer whose external audio we are about to select. */
        const unsigned input = edp >> 12 & 7;
        if (input && (input < 4 || input > 6))
            return (BareDisplayAudioRoute){0};
        const unsigned pipe = input ? input - 4 : 0;
        const unsigned regs = pipe * PIPE_STEP;
        if (pipe == selected_pipe ||
            (!(shared_active && pipe == 0 && selected_pipe == 1 && selected == shared_ddi()) &&
             (read32(PLANE_CTL + regs) & ENABLE) &&
             (read32(PLANE_LIVE + regs) & SURFACE_MASK) == audio_fb_offset))
            return (BareDisplayAudioRoute){0};
    }
    const unsigned port = selected >> 28 & 7;
    const unsigned mode = selected >> 24 & 7;
    if (!port || port > 4)
        return (BareDisplayAudioRoute){0};
    unsigned users = 0;
    for (unsigned pipe = 0; pipe < 3; ++pipe)
        users += (routes[pipe] & (ENABLE | (7u << 28))) == (ENABLE | (port << 28));
    if (users != 1)
        return (BareDisplayAudioRoute){0};
    if (pipe_out)
        *pipe_out = selected_pipe;
    if (mode == DDI_DVI)
        return (BareDisplayAudioRoute){.link = BARE_DISPLAY_LINK_SILENT, .port = port};
    if (mode != DDI_HDMI && mode != DDI_DP_SST)
        return (BareDisplayAudioRoute){0};
    const uint32_t buffer = read32(DDI_BUF + port * PORT_STEP);
    if ((buffer & (ENABLE | DDI_IDLE)) != ENABLE)
        return (BareDisplayAudioRoute){.link = BARE_DISPLAY_LINK_SILENT, .port = port};
    if (mode == DDI_HDMI)
        return (BareDisplayAudioRoute){.link = BARE_DISPLAY_LINK_HDMI, .port = port};
    const unsigned transport = read32(DP_TP_CTL + port * PORT_STEP);
    const bool trained = (transport & (ENABLE | DP_MST | DP_TRAIN_MASK)) == (ENABLE | DP_NORMAL);
    const unsigned lanes = ((selected & DDI_WIDTH_MASK) >> DDI_WIDTH_SHIFT) + 1;
    const unsigned buffer_lanes = ((buffer & DDI_WIDTH_MASK) >> DDI_WIDTH_SHIFT) + 1;
    return (BareDisplayAudioRoute){
        .link = trained && dp_sink_usable(port, lanes, buffer_lanes, require_ready) ?
            BARE_DISPLAY_LINK_DP : BARE_DISPLAY_LINK_SILENT, .port = port,
    };
}

static BareDisplayAudioRoute read_route(bool require_ready)
{
    return read_route_pipe(require_ready, NULL);
}

static bool port_d_live(void)
{
    const uint32_t status = read32(0xc4000); /* SDEISR, port D hotplug */
    return status != UINT32_MAX && (status & (1u << 23));
}

BareDisplayAudioRoute bare_display_intel_route(void)
{
    BareDisplayAudioRoute route = read_route(true);
    if (initial_hdmi && (route.link != BARE_DISPLAY_LINK_HDMI || route.port != 3 || !port_d_live()))
        initial_hdmi = false;
    if (route.link != BARE_DISPLAY_LINK_UNKNOWN)
        audio_link_seen = true;
    else if (audio_link_seen)
        route.link = BARE_DISPLAY_LINK_SILENT;
    return route;
}



static int ddi_edid_transfer(void *context, const uint8_t *request, unsigned bytes, uint8_t response[20])
{
    const unsigned *channel = context;
    return aux_transfer(*channel, request, bytes, response);
}

static unsigned dp_edid(unsigned port, uint8_t edid[256])
{
    if (!aux_links[port - 1].answered)
        return 0;
    unsigned channel = audio_aux[port - 1];
    const BareAux aux = { .context = &channel, .transfer = ddi_edid_transfer };
    return bare_display_dp_edid(&aux, edid);
}

/* Gen9 DP SST with no firmware ELD. Only claim an idle transcoder on
 * the verified scanout. Leave firmware-owned audio and other pipes alone. */
enum { DDI_AUD_PIN = 0x650c0, DDI_AUD_CFG = 0x65000, DDI_N_MASK = 0x3ff0fff0,
       DDI_N_MODE = 3u << 28, DDI_N_AUTO_DP = 1u << 29 };
static struct {
    unsigned port, pipe;
    uint32_t previous, mask, mode;
    bool hdmi;
} ddi_pcm;
static uint32_t ddi_clock_mux(unsigned port);
static unsigned hdmi_tmds_rate(unsigned port, uint32_t mux, uint32_t dividers[2]);

static bool pcm_route(unsigned port, unsigned pipe)
{
    unsigned current = 3;
    const BareDisplayAudioRoute r = read_route_pipe(true, &current);
    const BareDisplayLink expected = ddi_pcm.hdmi ? BARE_DISPLAY_LINK_HDMI : BARE_DISPLAY_LINK_DP;
    return r.link == expected && r.port == port && current == pipe &&
           (!ddi_pcm.hdmi || (initial_hdmi && port == 3 && port_d_live()));
}

bool bare_display_ddi_pcm_active(unsigned port)
{
    if (!port || ddi_pcm.port != port || !pcm_route(port, ddi_pcm.pipe))
        return false;
    /* The hardware owns the N value in automatic mode. Check only
     * the mode bits, even while the clock generator is settling. */
    return ((read32(DDI_AUD_PIN) >> (4 * ddi_pcm.pipe)) & 7) == 4 &&
           (read32(DDI_AUD_CFG + 0x100 * ddi_pcm.pipe) & (ddi_pcm.hdmi ? ddi_pcm.mask : DDI_N_MODE)) == ddi_pcm.mode;
}

void bare_display_ddi_pcm_stop(unsigned port)
{
    if (!port || ddi_pcm.port != port)
        return;
    const unsigned pipe = ddi_pcm.pipe, shift = 4 * pipe;
    const unsigned reg = DDI_AUD_CFG + 0x100 * pipe;
    ddi_pcm.port = 0;
    const uint32_t pins = read32(DDI_AUD_PIN), cfg = read32(reg);
    if (((pins >> shift) & 7) != 4)
        return;
    write32(DDI_AUD_PIN, pins & ~(4u << shift));
    if ((cfg & (ddi_pcm.hdmi ? ddi_pcm.mask : DDI_N_MODE)) == ddi_pcm.mode)
        write32(reg, (cfg & ~ddi_pcm.mask) | ddi_pcm.previous);
}

bool bare_display_ddi_pcm_start(unsigned port)
{
    if (!port || port > 3 || ddi_pcm.port)
        return false;
    unsigned pipe = 3;
    const BareDisplayAudioRoute r = read_route_pipe(true, &pipe);
    uint8_t edid[256];
    if (r.port != port || pipe >= 3)
        return false;
    ddi_pcm.hdmi = r.link == BARE_DISPLAY_LINK_HDMI;
    ddi_pcm.mode = DDI_N_AUTO_DP;
    ddi_pcm.mask = DDI_N_MASK;
    if (ddi_pcm.hdmi) {
        if (!initial_hdmi || port != 3 || !port_d_live())
            return false;
        uint32_t dividers[2];
        const unsigned rate = hdmi_tmds_rate(port, ddi_clock_mux(port), dividers);
        /* HDMI uses the actual TMDS clock, not the DisplayPort N index.
         * Leave firmware-controlled M/CTS alone. Allow PLL rounding in kHz. */
        if (read32(0x65028 + 0x100 * pipe) & (3u << 20))
            return false;
        if (rate >= 148498 && rate <= 148502)
            ddi_pcm.mode = 9u << 16;
        else if (rate >= 148350 && rate <= 148354)
            ddi_pcm.mode = 8u << 16;
        else
            return false;
        ddi_pcm.mask = DDI_N_MODE | (15u << 16);
    } else if (r.link != BARE_DISPLAY_LINK_DP || dp_edid(port, edid) != 256 ||
               !bare_hda_cta_stereo(edid + 128)) {
        return false;
    }
    if (!pcm_route(port, pipe))
        return false;
    const unsigned reg = DDI_AUD_CFG + 0x100 * pipe, shift = 4 * pipe;
    const uint32_t pins = read32(DDI_AUD_PIN), cfg = read32(reg);
    if (((pins >> shift) & 7) || cfg == UINT32_MAX)
        return false;
    ddi_pcm.port = port;
    ddi_pcm.pipe = pipe;
    ddi_pcm.previous = cfg & ddi_pcm.mask;
    write32(DDI_AUD_PIN, pins | (4u << shift));
    (void)read32(DDI_AUD_PIN);
    /* Let the active transcoder see the enable before selecting automatic
     * Maud/Naud. This delay is only used when starting a new stream. */
    const uint64_t end = bare_time_us() + 40000;
    while (bare_time_us() < end)
        cpu_pause();
    if (pcm_route(port, pipe) && ((read32(DDI_AUD_PIN) >> shift) & 7) == 4) {
        write32(reg, (cfg & ~ddi_pcm.mask) | ddi_pcm.mode);
        if (bare_display_ddi_pcm_active(port))
            return true;
    }
    bare_display_ddi_pcm_stop(port);
    return false;
}

static unsigned ddi_hdmi_edid(unsigned port, uint8_t edid[256])
{
    enum { PCH_DISPLAY_BASE = 0xc0000 };
    if (!port || port > sizeof(display_ddc))
        return 0;
    const unsigned gpio = display_ddc[port - 1];
    return gpio && gpio <= 6 ? bare_display_intel_ddc(audio_regs + PCH_DISPLAY_BASE, gpio - 1, edid) : 0;
}

unsigned bare_display_ddi_edid(uint8_t edid[256], BareDisplayLink *source)
{
    const BareDisplayAudioRoute initial = read_route(false);
    unsigned bytes = 0;
    if (initial.link == BARE_DISPLAY_LINK_DP)
        bytes = dp_edid(initial.port, edid);
    else if (initial.link == BARE_DISPLAY_LINK_HDMI)
        bytes = ddi_hdmi_edid(initial.port, edid);
    if (!bytes && initial_hdmi && ddi_pcm.hdmi && ddi_pcm.port == 3 &&
        initial.link == BARE_DISPLAY_LINK_HDMI && initial.port == 3 && port_d_live()) {
        memcpy(edid, initial_edid, sizeof(initial_edid));
        bytes = sizeof(initial_edid);
    }
    if (!bytes)
        return 0;
    const BareDisplayAudioRoute current = read_route(false);
    if (current.link != initial.link || current.port != initial.port)
        return 0;
    *source = initial.link;
    return bytes;
}

enum {
    DDI_LEVEL_SHIFT = 24, DDI_LEVEL_MASK = 15u << DDI_LEVEL_SHIFT, DDI_LEVELS = 9,
    DDI_HDMI_LEVEL = 9, DDI_HDMI_LEVELS = DDI_HDMI_LEVEL + 1,
    HDMI_UNSUPPORTED = (7u << 20) | (1u << 15) | (1u << 9) |
                       (1u << 7) | (1u << 6) | (1u << 5) | (1u << 4) | 1u,
    DDI_TRANSLATION_A = 0x64e00, DDI_TRANSLATION_STEP = 0x60, DDI_BALANCE_LEG = 0x6c00c,
    TP_IDLE = 2u << 8, TP_IDLE_DONE = 1u << 25, TP_ENHANCED = 1u << 18,
    PIPE_FRAME = 0x70040, CURSOR_CTL = 0x70080, CURSOR_MODE_MASK = 0x27,
    EXTRA_PLANE_STEP = 0x100, PIPE_WAIT_US = 50000,
    FBC_CONTROL = 0x43208, SCALER1_A = 0x68180, SCALER2_A = 0x68280, SCALER_PIPE_STEP = 0x800,
    TRANS_PORT_AND_MODE = (7u << 28) | (7u << 24), TRANS_CLOCK_A = 0x46140,
};

typedef struct {
    unsigned port, pipe, channel, rate, lanes;
    BareDisplayLink link;
    uint32_t buffer, transport;
    bool touched;
    uint32_t pipe_conf, ddi, plane, surface;
    bool suspend_scanout, scanout_touched, reconnect;
    const BareBoot *wake;
} DdiRecovery;

static bool scanout_simple(unsigned offsets);

enum { STREAM_TIMING_WORDS = 7 };
static const unsigned stream_registers[] = {
    0x60000, 0x60004, 0x60008, 0x6000c, 0x60010, 0x60014, 0x6001c,
    0x60030, 0x60034, 0x60040, 0x60044,
};

static struct {
    DdiRecovery route;
    uint8_t dp_receiver[6];
    uint32_t clock_mux, stream[sizeof(stream_registers) / sizeof(*stream_registers)];
    uint32_t translation[2 * DDI_HDMI_LEVELS], hdmi_dividers[2], hdmi_pll_control;
    uint32_t hdmi_boost, hdmi_plane_stride, hdmi_plane_size, hdmi_trans_clock;
    unsigned hdmi_edid_bytes;
    uint8_t hdmi_edid[256];
    uint64_t hdmi_next_probe;
    bool valid, hdmi_pending;
} saved_ddi;

static bool ddi_s3_exclusive(unsigned port, unsigned pipe)
{
    if (read32(TRANS_DDI_EDP) & ENABLE)
        return false;
    for (unsigned i = 0; i < 3; ++i)
        if (i != pipe && ((read32(TRANS_DDI + i * PIPE_STEP) |
                          read32(TRANS_CONF + i * PIPE_STEP)) & ENABLE))
            return false;
    for (unsigned i = 0; i < 5; ++i)
        if (i != port && (read32(DDI_BUF + i * PORT_STEP) & ENABLE))
            return false;
    return true;
}

static uint32_t ddi_clock_gate(unsigned port)
{
    return 1u << (15 + port);
}

static uint32_t ddi_clock_mask(unsigned port)
{
    return (7u << (port * 3)) | ddi_clock_gate(port);
}

static uint32_t ddi_clock_mux(unsigned port)
{
    return read32(DPLL_CTRL2) & ddi_clock_mask(port);
}

static unsigned ddi_clock_source(unsigned port, uint32_t routing)
{
    return (routing >> (port * 3 + 1)) & 3;
}

static unsigned hdmi_pll_control(unsigned pll)
{
    static const unsigned registers[] = {0, 0x46014, 0x46040, 0x46060};
    return registers[pll];
}

enum { HDMI_PLL_MODE = 0x21 };

static unsigned hdmi_pll_config(unsigned pll)
{
    return DPLL_CFGCR1_PLL1 + (pll - 1) * DPLL_CFGCR_STEP;
}

static bool hdmi_pll_config_is_reset(unsigned pll)
{
    const uint32_t mode = (read32(DPLL_CTRL1) >> (pll * 6)) & 63;
    const unsigned config = hdmi_pll_config(pll);
    return !mode && !read32(config) && !read32(config + 4);
}

/* The Skylake HDMI WRPLL uses the 24 MHz non-spread reference. Check
 * the source independently of the gate on its output to this port. */
static unsigned hdmi_tmds_rate(unsigned port, uint32_t mux, uint32_t dividers[2])
{
    const unsigned pll = ddi_clock_source(port, mux);
    if (!(mux & (1u << (port * 3))) || !pll ||
        ((read32(DPLL_CTRL1) >> (pll * 6)) & 63) != HDMI_PLL_MODE)
        return 0;
    const unsigned base = hdmi_pll_config(pll);
    const uint32_t frequency = read32(base), ratio = read32(base + 4);
    if (!(frequency & ENABLE) || frequency == UINT32_MAX || ratio == UINT32_MAX)
        return 0;
    static const uint8_t pdiv[] = {1, 2, 3, 0, 7, 0, 0, 0};
    static const uint8_t kdiv[] = {5, 2, 3, 1};
    const unsigned p = pdiv[(ratio >> 2) & 7], k = kdiv[(ratio >> 5) & 3];
    const unsigned q = (ratio & (1u << 7)) ? (ratio >> 8) & 255 : 1;
    if (!p || !q)
        return 0;
    const unsigned dco = (frequency & 511) * 24000 + ((frequency >> 9) & 32767) * 24000 / 32768;
    const unsigned rate = dco / (p * q * k * 5);
    dividers[0] = frequency;
    dividers[1] = ratio;
    return rate;
}

static bool ddi_s3_hdmi_same_sink(unsigned port)
{
    uint8_t current[256];
    const unsigned bytes = ddi_hdmi_edid(port, current);
    return bytes && bytes == saved_ddi.hdmi_edid_bytes && !memcmp(current, saved_ddi.hdmi_edid, bytes);
}

static unsigned ddi_s3_translation_words(BareDisplayLink link)
{
    return 2 * (link == BARE_DISPLAY_LINK_HDMI ? DDI_HDMI_LEVELS : DDI_LEVELS);
}

typedef enum {
    DDI_S3_ACTIVE, DDI_S3_HDMI_IDLE, DDI_S3_HDMI_CLOCK_GATED, DDI_S3_HDMI_PLL_OFF,
    DDI_S3_HDMI_PLL_RESET,
} DdiS3State;

enum { HDMI_RESET_TRANSLATION = 1u, HDMI_RESET_BOOST = 2u };

static uint32_t hdmi_boost_disable(unsigned port)
{
    return 1u << (23 + port);
}

static uint32_t hdmi_boost_mask(unsigned port)
{
    return (7u << (8 + 3 * port)) | hdmi_boost_disable(port);
}

static unsigned hdmi_translation(unsigned port)
{
    return DDI_TRANSLATION_A + port * DDI_TRANSLATION_STEP + DDI_HDMI_LEVEL * 8;
}

static unsigned hdmi_reset_fields(unsigned port)
{
    const unsigned reg = hdmi_translation(port);
    const uint32_t boost = read32(DDI_BALANCE_LEG);
    unsigned fields = !read32(reg) && !read32(reg + 4) ? HDMI_RESET_TRANSLATION : 0;
    const unsigned strength = (saved_ddi.hdmi_boost >> (8 + 3 * port)) & 7;
    const bool boost_valid = saved_ddi.hdmi_boost & hdmi_boost_disable(port) ? strength == 0 :
                             strength == 1 || strength == 3 || strength == 7;
    if (boost_valid && boost != UINT32_MAX && !(boost & hdmi_boost_mask(port)))
        fields |= HDMI_RESET_BOOST;
    return fields;
}

enum {
    HDMI_SCANOUT_STOPPED = 1u, HDMI_SCANOUT_RESET_TIMING = 2u,
    HDMI_SCANOUT_RESET_PLANE = 4u, HDMI_SCANOUT_RESET_CLOCK = 8u,
    HDMI_SCANOUT_RESET_DDI_CTL = 16u, HDMI_SCANOUT_RESET_PIPE_CTL = 32u,
    HDMI_SCANOUT_RESET_PLANE_CTL = 64u,
    HDMI_SCANOUT_RESET_CONTROLS = HDMI_SCANOUT_RESET_DDI_CTL | HDMI_SCANOUT_RESET_PIPE_CTL |
                                 HDMI_SCANOUT_RESET_PLANE_CTL,
    HDMI_SCANOUT_RESET_PROGRAMMING = HDMI_SCANOUT_RESET_TIMING | HDMI_SCANOUT_RESET_PLANE |
                                    HDMI_SCANOUT_RESET_CLOCK,
};

static bool hdmi_scanout_controls_off(const DdiRecovery *route, unsigned fields)
{
    const unsigned offsets = route->pipe * PIPE_STEP;
    const uint32_t ddi = fields & HDMI_SCANOUT_RESET_DDI_CTL ? 0 : route->ddi & ~ENABLE;
    const uint32_t pipe = fields & HDMI_SCANOUT_RESET_PIPE_CTL ? 0 : route->pipe_conf & ~(ENABLE | ACTIVE);
    const uint32_t plane = fields & HDMI_SCANOUT_RESET_PLANE_CTL ? 0 : route->plane & ~ENABLE;
    return read32(TRANS_DDI + offsets) == ddi && read32(TRANS_CONF + offsets) == pipe &&
           read32(PLANE_CTL + offsets) == plane;
}

static unsigned hdmi_scanout_reset_fields(const DdiRecovery *route)
{
    const unsigned offsets = route->pipe * PIPE_STEP;
    unsigned fields = HDMI_SCANOUT_STOPPED;
    if (!read32(TRANS_DDI + offsets) && (route->ddi & ~ENABLE))
        fields |= HDMI_SCANOUT_RESET_DDI_CTL;
    if (!read32(TRANS_CONF + offsets) && (route->pipe_conf & ~(ENABLE | ACTIVE)))
        fields |= HDMI_SCANOUT_RESET_PIPE_CTL;
    if (!read32(PLANE_CTL + offsets) && (route->plane & ~ENABLE))
        fields |= HDMI_SCANOUT_RESET_PLANE_CTL;
    if (!hdmi_scanout_controls_off(route, fields))
        return 0;
    uint32_t timing = 0;
    for (unsigned i = 0; i < STREAM_TIMING_WORDS; ++i)
        timing |= read32(stream_registers[i] + offsets);
    if (!timing)
        fields |= HDMI_SCANOUT_RESET_TIMING;
    if (!read32(PLANE_SURF + offsets) && !read32(PLANE_STRIDE + offsets) && !read32(PLANE_SIZE + offsets))
        fields |= HDMI_SCANOUT_RESET_PLANE;
    if (saved_ddi.hdmi_trans_clock == (route->port + 1u) << 29 &&
        !read32(TRANS_CLOCK_A + route->pipe * 4))
        fields |= HDMI_SCANOUT_RESET_CLOCK;
    return fields;
}

static bool hdmi_scanout_stopped(const DdiRecovery *route, unsigned fields)
{
    const unsigned offsets = route->pipe * PIPE_STEP;
    const bool reset_plane = (fields & HDMI_SCANOUT_RESET_PLANE) != 0;
    const uint32_t live = read32(PLANE_LIVE + offsets);
    return hdmi_scanout_controls_off(route, fields) &&
           read32(PLANE_SURF + offsets) == (reset_plane ? 0 : route->surface) &&
           read32(PLANE_STRIDE + offsets) == (reset_plane ? 0 : saved_ddi.hdmi_plane_stride) &&
           read32(PLANE_SIZE + offsets) == (reset_plane ? 0 : saved_ddi.hdmi_plane_size) &&
           !read32(PLANE_POS + offsets) && !read32(PLANE_OFFSET + offsets) &&
           live != UINT32_MAX && (!(live & SURFACE_MASK) ||
                                  (live & SURFACE_MASK) == (route->surface & SURFACE_MASK));
}

static uint32_t ddi_s3_buffer_idle(const DdiRecovery *route)
{
    return (route->buffer & ~ENABLE) | DDI_IDLE;
}

static bool ddi_s3_matches_phy(const DdiRecovery *route, DdiS3State state, unsigned reset_phy,
                               unsigned scanout, uint32_t idle_buffer)
{
    const unsigned offsets = route->pipe * PIPE_STEP, step = route->port * PORT_STEP;
    const bool hdmi = route->link == BARE_DISPLAY_LINK_HDMI;
    const uint32_t buffer_mask = hdmi ? UINT32_MAX : ~DDI_LEVEL_MASK;
    const uint32_t buffer = state == DDI_S3_ACTIVE ? route->buffer : idle_buffer;
    const bool pll_off = state == DDI_S3_HDMI_PLL_OFF || state == DDI_S3_HDMI_PLL_RESET;
    const bool gated = state == DDI_S3_HDMI_CLOCK_GATED || pll_off;
    const uint32_t mux = saved_ddi.clock_mux | (gated ? ddi_clock_gate(route->port) : 0);
    if (!ddi_s3_exclusive(route->port, route->pipe) ||
        ddi_clock_mux(route->port) != mux ||
        (read32(DDI_BUF + step) & buffer_mask) != (buffer & buffer_mask) ||
        read32(DP_TP_CTL + step) != route->transport || !scanout_simple(offsets))
        return false;
    if (scanout) {
        if (!hdmi || state == DDI_S3_ACTIVE || !hdmi_scanout_stopped(route, scanout))
            return false;
    } else if (read32(TRANS_DDI + offsets) != route->ddi ||
               read32(TRANS_CONF + offsets) != route->pipe_conf ||
               read32(PLANE_CTL + offsets) != route->plane || read32(PLANE_SURF + offsets) != route->surface ||
               !pipe_uses_framebuffer(route->pipe)) {
        return false;
    }
    for (unsigned i = 0; i < sizeof(stream_registers) / sizeof(*stream_registers); ++i) {
        const uint32_t expected = (scanout & HDMI_SCANOUT_RESET_TIMING) && i < STREAM_TIMING_WORDS ?
                                  0 : saved_ddi.stream[i];
        if (read32(stream_registers[i] + offsets) != expected)
            return false;
    }
    if (hdmi) {
        const uint32_t clock = scanout & HDMI_SCANOUT_RESET_CLOCK ? 0 : saved_ddi.hdmi_trans_clock;
        if (clock == UINT32_MAX || read32(TRANS_CLOCK_A + route->pipe * 4) != clock)
            return false;
        const unsigned pll = ddi_clock_source(route->port, mux);
        const uint32_t status = read32(DPLL_STATUS);
        if (status == UINT32_MAX || ((status & (1u << (pll * 8))) == 0) != pll_off ||
            (pll_off && (!(saved_ddi.hdmi_pll_control & ENABLE) ||
                         saved_ddi.hdmi_pll_control == UINT32_MAX ||
                         read32(hdmi_pll_control(pll)) != (saved_ddi.hdmi_pll_control & ~ENABLE))))
            return false;
        if (state == DDI_S3_HDMI_PLL_RESET) {
            if (!hdmi_pll_config_is_reset(pll))
                return false;
        } else {
            uint32_t dividers[2];
            if (hdmi_tmds_rate(route->port, mux, dividers) != route->rate ||
                dividers[0] != saved_ddi.hdmi_dividers[0] || dividers[1] != saved_ddi.hdmi_dividers[1])
                return false;
        }
    } else if (dp_source_rate(route->port) != route->rate) {
        return false;
    }
    const unsigned base = DDI_TRANSLATION_A + route->port * DDI_TRANSLATION_STEP;
    for (unsigned i = 0; i < ddi_s3_translation_words(route->link); ++i) {
        const uint32_t expected = (reset_phy & HDMI_RESET_TRANSLATION) && i >= 2 * DDI_HDMI_LEVEL ?
                                  0 : saved_ddi.translation[i];
        if (read32(base + i * 4) != expected)
            return false;
    }
    if (hdmi) {
        const uint32_t boost = read32(DDI_BALANCE_LEG);
        const uint32_t expected = reset_phy & HDMI_RESET_BOOST ? 0 : saved_ddi.hdmi_boost;
        if (boost == UINT32_MAX || (boost & hdmi_boost_mask(route->port)) != expected)
            return false;
    }
    return true;
}

static bool ddi_s3_matches(const DdiRecovery *route, DdiS3State state)
{
    return ddi_s3_matches_phy(route, state, 0, 0, ddi_s3_buffer_idle(route));
}

static bool scanout_latched(unsigned offsets, uint32_t previous)
{
    const uint64_t end = bare_time_us() + PIPE_WAIT_US;
    for (unsigned i = 0; i < 2000000; ++i) {
        const uint32_t frame = read32(PIPE_FRAME + offsets);
        if (frame != previous && frame != UINT32_MAX)
            return true;
        if (bare_time_us() >= end)
            break;
        cpu_pause();
    }
    return false;
}

static bool pipe_wait(unsigned offsets, bool active)
{
    const uint64_t end = bare_time_us() + PIPE_WAIT_US;
    const uint32_t mask = ENABLE | ACTIVE;
    for (unsigned i = 0; i < 2000000; ++i) {
        if ((read32(TRANS_CONF + offsets) & mask) == (active ? mask : 0))
            return true;
        if (bare_time_us() >= end)
            break;
        cpu_pause();
    }
    return false;
}

static bool scanout_simple(unsigned offsets)
{
    const unsigned pipe = offsets / PIPE_STEP;
    const unsigned scaler = pipe * SCALER_PIPE_STEP;
    /* Reject the topmost universal plane as well as either sprite or the legacy cursor. */
    return !(read32(CURSOR_CTL + offsets) & CURSOR_MODE_MASK) &&
           !((read32(PLANE_CTL + offsets + EXTRA_PLANE_STEP) |
              read32(PLANE_CTL + offsets + 2 * EXTRA_PLANE_STEP) |
              read32(PLANE_CTL + offsets + 3 * EXTRA_PLANE_STEP) |
              read32(FBC_CONTROL) | read32(SCALER1_A + scaler)) & ENABLE) &&
           (pipe == 2 || !(read32(SCALER2_A + scaler) & ENABLE));
}

/* Pipe A drives the internal panel via the dedicated eDP transcoder.
 * Its ordinary TRANS_CONF is intentionally off in this topology. */
static bool pair_panel_active(void)
{
    return shared_active && read32(TRANS_DDI_EDP) == 0x82210002 &&
           (read32(0x7f008) & (ENABLE | ACTIVE)) == (ENABLE | ACTIVE) &&
           read32(PLANE_CTL) == (ENABLE | COLOR_XRGB) && !read32(PLANE_SURF) &&
           !(read32(PLANE_LIVE) & SURFACE_MASK) && read32(PLANE_STRIDE) == 120 &&
           read32(PLANE_SIZE) == 0x437077f && !read32(PLANE_POS) && !read32(PLANE_OFFSET);
}

static bool scanout_suspend(DdiRecovery *state)
{
    const unsigned offsets = state->pipe * PIPE_STEP;
    unsigned pipe = 0;
    if (state->wake) {
        if (!bare_display_ddi_ggtt_retained(state->wake) || !ddi_s3_matches(&saved_ddi.route, DDI_S3_ACTIVE))
            return false;
    } else if (state->reconnect) {
        /* Only the external pipe owned by the shared eDP/DP backend.
         * Do not depend on the audio monitor having observed the unplug. */
        if (!shared_active || state->port != shared_port || state->pipe != 1 ||
            state->ddi != shared_ddi() || !pair_panel_active())
            return false;
    } else {
        const BareDisplayAudioRoute route = read_route_pipe(false, &pipe);
        if (route.link != BARE_DISPLAY_LINK_DP || route.port != state->port || pipe != state->pipe ||
            !aux_links[state->port - 1].current_fault)
            return false;
    }
    if (!scanout_simple(offsets) || !pipe_uses_framebuffer(state->pipe) ||
        read32(TRANS_DDI + offsets) != state->ddi || read32(TRANS_CONF + offsets) != state->pipe_conf ||
        read32(PLANE_CTL + offsets) != state->plane || read32(PLANE_SURF + offsets) != state->surface)
        return false;
    state->scanout_touched = true;
    write32(PLANE_CTL + offsets, state->plane & ~ENABLE);
    write32(PLANE_SURF + offsets, state->surface);
    const uint32_t frame = read32(PIPE_FRAME + offsets);
    if (!scanout_latched(offsets, frame) || (read32(PLANE_CTL + offsets) & ENABLE))
        return false;
    write32(TRANS_CONF + offsets, state->pipe_conf & ~(ENABLE | ACTIVE));
    if (!pipe_wait(offsets, false))
        return false;
    write32(TRANS_DDI + offsets, state->ddi & ~(ENABLE | TRANS_PORT_AND_MODE));
    return !(read32(TRANS_DDI + offsets) & (ENABLE | TRANS_PORT_AND_MODE));
}

static bool scanout_start(const DdiRecovery *state)
{
    const unsigned offsets = state->pipe * PIPE_STEP;
    const uint32_t ddi = read32(TRANS_DDI + offsets);
    if (ddi != state->ddi)
        write32(TRANS_DDI + offsets, state->ddi);
    if (read32(TRANS_DDI + offsets) != state->ddi)
        return false;
    if (!(read32(TRANS_CONF + offsets) & ENABLE))
        write32(TRANS_CONF + offsets, state->pipe_conf & ~ACTIVE);
    if (!pipe_wait(offsets, true))
        return false;
    write32(PLANE_CTL + offsets, state->plane);
    write32(PLANE_SURF + offsets, state->surface);
    const uint32_t frame = read32(PIPE_FRAME + offsets);
    return scanout_latched(offsets, frame) && pipe_uses_framebuffer(state->pipe) &&
           read32(PLANE_CTL + offsets) == state->plane && read32(PLANE_SURF + offsets) == state->surface;
}

static bool scanout_resume(const DdiRecovery *state)
{
    const unsigned step = state->port * PORT_STEP, offsets = state->pipe * PIPE_STEP;
    if ((read32(DDI_BUF + step) & ~DDI_LEVEL_MASK) != (state->buffer & ~DDI_LEVEL_MASK) ||
        read32(DP_TP_CTL + step) != state->transport || dp_source_rate(state->port) != state->rate)
        return false;
    const uint32_t ddi = read32(TRANS_DDI + offsets);
    if (ddi != state->ddi && ddi != (state->ddi & ~(ENABLE | TRANS_PORT_AND_MODE)))
        return false;
    for (unsigned pipe = 0; pipe < 3; ++pipe)
        if (pipe != state->pipe &&
            (read32(TRANS_DDI + pipe * PIPE_STEP) & (ENABLE | (7u << 28))) == (ENABLE | (state->port << 28)))
            return false;
    return scanout_start(state);
}

static void recovery_delay(void *context, unsigned us)
{
    (void)context;
    const uint64_t end = bare_time_us() + us;
    for (unsigned spin = 0; spin < 2000000 && bare_time_us() < end; ++spin)
        cpu_pause();
}

static bool recovery_aux(const DdiRecovery *state, const uint8_t *request, unsigned send,
                         uint8_t response[20], unsigned expected)
{
    for (unsigned attempt = 0; attempt < 7; ++attempt) {
        const int count = aux_transfer(state->channel, request, send, response);
        if (count == (int)expected && !response[0])
            return true;
        if (count != 1 || response[0] != 0x20)
            return false;
        recovery_delay(NULL, 500);
    }
    return false;
}

static bool recovery_read(void *context, unsigned address, uint8_t *bytes, unsigned count)
{
    if (!count || count > 16)
        return false;
    const uint8_t request[] = {0x90 | (uint8_t)(address >> 16),
                               (uint8_t)(address >> 8), (uint8_t)address, (uint8_t)(count - 1)};
    uint8_t response[20];
    if (!recovery_aux(context, request, sizeof(request), response, count + 1))
        return false;
    for (unsigned i = 0; i < count; ++i)
        bytes[i] = response[i + 1];
    return address != 0x100 || count < 2 ||
           ((bytes[1] & 0x80) != 0) == ((((DdiRecovery *)context)->transport & TP_ENHANCED) != 0);
}

static bool recovery_write(void *context, unsigned address, const uint8_t *bytes, unsigned count)
{
    if (!count || count > 16)
        return false;
    uint8_t request[20] = {0x80 | (uint8_t)(address >> 16),
                           (uint8_t)(address >> 8), (uint8_t)address, (uint8_t)(count - 1)};
    for (unsigned i = 0; i < count; ++i)
        request[i + 4] = bytes[i];
    uint8_t response[20];
    return recovery_aux(context, request, count + 4, response, 1);
}

static bool recovery_route_free(const DdiRecovery *state)
{
    if (read32(TRANS_CONF + state->pipe * PIPE_STEP) & (ENABLE | ACTIVE))
        return false;
    for (unsigned pipe = 0; pipe < 3; ++pipe) {
        const uint32_t route = read32(TRANS_DDI + pipe * PIPE_STEP);
        if ((route & ENABLE) && (pipe == state->pipe || ((route >> 28) & 7) == state->port))
            return false;
    }
    const uint32_t panel = read32(TRANS_DDI_EDP);
    return !(panel & ENABLE) || ((panel >> 28) & 7) != state->port;
}

static bool recovery_begin(void *context)
{
    DdiRecovery *state = context;
    const unsigned step = state->port * PORT_STEP;
    if (dp_source_rate(state->port) != state->rate ||
        read32(DDI_BUF + step) != state->buffer || read32(DP_TP_CTL + step) != state->transport)
        return false;
    if (state->suspend_scanout && !scanout_suspend(state))
        return false;
    return recovery_route_free(state);
}

static bool recovery_wait(unsigned reg, uint32_t mask, uint32_t expected)
{
    const uint64_t end = bare_time_us() + 2000;
    for (unsigned i = 0; i < 100000; ++i) {
        if ((read32(reg) & mask) == expected)
            return true;
        if (bare_time_us() >= end)
            break;
        cpu_pause();
    }
    return false;
}

static bool recovery_disable(const DdiRecovery *state)
{
    const unsigned step = state->port * PORT_STEP;
    write32(DDI_BUF + step, read32(DDI_BUF + step) & ~(ENABLE | DDI_IDLE));
    write32(DP_TP_CTL + step, read32(DP_TP_CTL + step) & ~ENABLE);
    return recovery_wait(DDI_BUF + step, ENABLE | DDI_IDLE, DDI_IDLE) &&
           !(read32(DP_TP_CTL + step) & ENABLE);
}

static bool recovery_level(const DdiRecovery *state, unsigned level)
{
    const unsigned base = DDI_TRANSLATION_A + state->port * DDI_TRANSLATION_STEP;
    const unsigned saved = (state->buffer & DDI_LEVEL_MASK) >> DDI_LEVEL_SHIFT;
    if (level >= DDI_LEVELS || saved >= DDI_LEVELS)
        return false;
    const uint32_t low = read32(base + level * 8), high = read32(base + level * 8 + 4);
    const uint32_t saved_low = read32(base + saved * 8), saved_high = read32(base + saved * 8 + 4);
    /* Reuse programmed entries only within the firmware's current boost class. */
    return low && high && saved_low && saved_high &&
           low != UINT32_MAX && high != UINT32_MAX && saved_low != UINT32_MAX && saved_high != UINT32_MAX &&
           !((low ^ saved_low) & ENABLE);
}

static bool recovery_source(void *context, BareDpPattern pattern, unsigned swing, unsigned emphasis)
{
    DdiRecovery *state = context;
    const unsigned step = state->port * PORT_STEP;
    const unsigned tp = DP_TP_CTL + step, buffer = DDI_BUF + step;
    static const uint8_t level_base[] = {0, 4, 7, 9};
    if (swing > 3 || emphasis > 3 - swing || !recovery_route_free(state))
        return false;
    const unsigned level = level_base[swing] + emphasis;
    if (!recovery_level(state, level))
        return false;
    const uint32_t link = state->transport & ~DP_TRAIN_MASK;
    unsigned bits;
    switch (pattern) {
    case BARE_DP_TPS1: bits = 0; break;
    case BARE_DP_TPS2: bits = 1u << 8; break;
    case BARE_DP_TPS3: bits = 4u << 8; break;
    case BARE_DP_NORMAL: bits = DP_NORMAL; break;
    default: return false;
    }
    if (!state->touched) {
        state->touched = true;
        if (!recovery_disable(state))
            return false;
    }
    if (pattern == BARE_DP_NORMAL) {
        write32(tp, link | TP_IDLE);
        if (!recovery_wait(tp + 4, TP_IDLE_DONE, TP_IDLE_DONE))
            return false;
    }
    write32(tp, link | bits);
    const uint32_t new_buffer = (state->buffer & ~DDI_LEVEL_MASK) | (level << DDI_LEVEL_SHIFT);
    write32(buffer, new_buffer);
    return recovery_wait(buffer, ENABLE | DDI_IDLE, ENABLE) &&
           read32(buffer) == new_buffer && read32(tp) == (link | bits);
}

static bool recovery_finish(void *context, bool trained)
{
    DdiRecovery *state = context;
    if (!state->touched)
        return !trained;
    if (!recovery_route_free(state))
        return false;
    const unsigned step = state->port * PORT_STEP;
    const unsigned tp = DP_TP_CTL + step, buffer = DDI_BUF + step;
    if (trained)
        return read32(tp) == state->transport &&
               (read32(buffer) & ~DDI_LEVEL_MASK) == (state->buffer & ~DDI_LEVEL_MASK);
    if (!recovery_disable(state))
        return read32(tp) == state->transport && read32(buffer) == state->buffer;
    write32(tp, state->transport);
    write32(buffer, state->buffer);
    return recovery_wait(buffer, ENABLE | DDI_IDLE, ENABLE) &&
           read32(tp) == state->transport && read32(buffer) == state->buffer;
}

static bool recovery_sink_supported(DdiRecovery *state)
{
    uint8_t rev[6], response[20];
    if (!recovery_read(state, 0, rev, sizeof(rev)) || (rev[5] & 1))
        return false;
    if (rev[0] < 0x13)
        return true;
    const int count = aux_native_read(state->channel, 0xf0002, 1, response);
    return (count == 1 && response[0] == 0x10) ||
           (count == 2 && !response[0] && !response[1]);
}

static BareDpRetrain recovery_run(unsigned port, unsigned pipe, bool suspend_scanout,
                                   const BareBoot *wake)
{
    if (!audio_regs || !port || port > 3 || pipe >= 3)
        return BARE_DP_RETRAIN_SKIPPED;
    const unsigned step = port * PORT_STEP, offsets = pipe * PIPE_STEP;
    DdiRecovery state = {
        .port = port, .pipe = pipe, .channel = audio_aux[port - 1],
        .rate = dp_source_rate(port), .buffer = read32(DDI_BUF + step), .transport = read32(DP_TP_CTL + step),
        .suspend_scanout = suspend_scanout, .wake = wake,
    };
    state.lanes = ((state.buffer & DDI_WIDTH_MASK) >> DDI_WIDTH_SHIFT) + 1;
    if (!state.channel || state.channel > 3 || !state.rate ||
        (state.buffer & (ENABLE | DDI_IDLE)) != ENABLE ||
        (state.transport & ~TP_ENHANCED) != (ENABLE | DP_NORMAL) || !recovery_level(&state, 0))
        return BARE_DP_RETRAIN_SKIPPED;
    if (suspend_scanout) {
        state.pipe_conf = read32(TRANS_CONF + offsets);
        state.ddi = read32(TRANS_DDI + offsets);
        state.plane = read32(PLANE_CTL + offsets);
        state.surface = read32(PLANE_SURF + offsets);
        if (((state.ddi & DDI_WIDTH_MASK) >> DDI_WIDTH_SHIFT) + 1 != state.lanes ||
            !scanout_simple(offsets) || !recovery_sink_supported(&state))
            return BARE_DP_RETRAIN_SKIPPED;
    } else if (!recovery_route_free(&state)) {
        return BARE_DP_RETRAIN_SKIPPED;
    }
    const BareDpTraining ops = {
        &state, recovery_read, recovery_write, recovery_delay, recovery_begin, recovery_source, recovery_finish,
    };
    const BareDpRetrain result = bare_dp_retrain(&ops, state.rate, state.lanes, true, false);
    if (state.scanout_touched &&
        ((wake && !bare_display_ddi_ggtt_retained(wake)) || !scanout_resume(&state)))
        return BARE_DP_RETRAIN_RESTORE_FAILED;
    if (suspend_scanout && !state.scanout_touched && result == BARE_DP_RETRAIN_RESTORED)
        return BARE_DP_RETRAIN_SKIPPED;
    return result;
}

BareDpRetrain bare_display_dp_retrain_quiesced(unsigned port, unsigned pipe)
{
    return recovery_run(port, pipe, false, NULL);
}

static DpLanes ddi_s3_lanes(const DdiRecovery *route)
{
    if (aux_read_revision(route->channel) != AUX_PRESENT)
        return DP_LANES_UNKNOWN;
    const unsigned lanes = ((read32(DDI_BUF + route->port * PORT_STEP) & DDI_WIDTH_MASK) >>
                            DDI_WIDTH_SHIFT) + 1;
    return dp_check_lanes(route->channel, route->lanes, route->rate, lanes);
}

/* A dock can advertise downstream ports while forwarding a single
 * firmware-trained stream. Never retrain a branch as a direct sink. */
static bool s3_dp_receiver(DdiRecovery *route, bool capture)
{
    uint8_t caps[6];
    if (!recovery_read(route, 0, caps, sizeof(caps)))
        return false;
    if (caps[5] & 1) {
#if !FENIX86_EXPERIMENTAL_S3
        return false;
#else
        uint8_t mst;
        if (caps[0] != 0x12 || caps[1] < route->rate ||
            (caps[2] & 31) < route->lanes ||
            !recovery_read(route, 0x111, &mst, 1) || (mst & 1))
            return false;
#endif
    } else if (capture && !recovery_sink_supported(route)) {
        return false;
    }
    if (capture)
        memcpy(saved_ddi.dp_receiver, caps, sizeof(caps));
    return !memcmp(saved_ddi.dp_receiver, caps, sizeof(caps));
}

bool bare_display_ddi_s3_capture(const BareBoot *boot, const BareFramebuffer *framebuffer)
{
    if (saved_ddi.hdmi_pending)
        return false;
    saved_ddi.valid = false;
    if (!audio_regs || audio_regs != boot->display_mmio ||
        !bare_display_ddi_ggtt_capture(boot, framebuffer))
        return false;

    unsigned pipe = 0;
    const BareDisplayAudioRoute selected = read_route_pipe(false, &pipe);
    const unsigned port = selected.port, offsets = pipe * PIPE_STEP;
    const bool hdmi = selected.link == BARE_DISPLAY_LINK_HDMI;
    if ((!hdmi && selected.link != BARE_DISPLAY_LINK_DP) || !port || port > 3)
        return false;
    const unsigned step = port * PORT_STEP, channel = audio_aux[port - 1];
    DdiRecovery route = {
        .port = port, .pipe = pipe, .channel = channel, .link = selected.link,
        .buffer = read32(DDI_BUF + step), .transport = read32(DP_TP_CTL + step),
        .pipe_conf = read32(TRANS_CONF + offsets), .ddi = read32(TRANS_DDI + offsets),
        .plane = read32(PLANE_CTL + offsets), .surface = read32(PLANE_SURF + offsets),
    };
    route.lanes = ((route.ddi & DDI_WIDTH_MASK) >> DDI_WIDTH_SHIFT) + 1;
    saved_ddi.clock_mux = ddi_clock_mux(port);
    if (hdmi) {
        if (saved_ddi.clock_mux & ddi_clock_gate(port))
            return false;
        route.rate = hdmi_tmds_rate(port, saved_ddi.clock_mux, saved_ddi.hdmi_dividers);
        if ((route.ddi & HDMI_UNSUPPORTED) || (route.transport & ENABLE) ||
            route.rate < 25000 || route.rate > 340000)
            return false;
        const unsigned pll = ddi_clock_source(port, saved_ddi.clock_mux);
        saved_ddi.hdmi_pll_control = read32(hdmi_pll_control(pll));
        saved_ddi.hdmi_edid_bytes = ddi_hdmi_edid(port, saved_ddi.hdmi_edid);
        if (!saved_ddi.hdmi_edid_bytes)
            return false;
    } else {
        route.rate = dp_source_rate(port);
        if (!channel || channel > 3 || !route.rate || !recovery_level(&route, 0) ||
            (route.transport & ~TP_ENHANCED) != (ENABLE | DP_NORMAL))
            return false;
    }

    for (unsigned i = 0; i < sizeof(stream_registers) / sizeof(*stream_registers); ++i)
        saved_ddi.stream[i] = read32(stream_registers[i] + offsets);
    const unsigned base = DDI_TRANSLATION_A + port * DDI_TRANSLATION_STEP;
    for (unsigned i = 0; i < ddi_s3_translation_words(route.link); ++i)
        saved_ddi.translation[i] = read32(base + i * 4);
    if (hdmi) {
        saved_ddi.hdmi_boost = read32(DDI_BALANCE_LEG) & hdmi_boost_mask(port);
        saved_ddi.hdmi_plane_stride = read32(PLANE_STRIDE + offsets);
        saved_ddi.hdmi_plane_size = read32(PLANE_SIZE + offsets);
        saved_ddi.hdmi_trans_clock = read32(TRANS_CLOCK_A + pipe * 4);
        const uint32_t low = saved_ddi.translation[2 * DDI_HDMI_LEVEL];
        const uint32_t high = saved_ddi.translation[2 * DDI_HDMI_LEVEL + 1];
        if ((!low && !high) || low == UINT32_MAX || high == UINT32_MAX)
            return false;
    }
    if (!ddi_s3_matches(&route, DDI_S3_ACTIVE) ||
        (!hdmi && (!s3_dp_receiver(&route, true) || ddi_s3_lanes(&route) != DP_LANES_READY)) ||
        !scanout_latched(offsets, read32(PIPE_FRAME + offsets)) || !ddi_s3_matches(&route, DDI_S3_ACTIVE) ||
        !bare_display_ddi_ggtt_retained(boot))
        return false;
    route.wake = boot;
    saved_ddi.route = route;
    saved_ddi.valid = true;
    return true;
}

static bool hdmi_s3_enable_buffer(const DdiRecovery *route, const BareBoot *boot,
                                  uint32_t idle_buffer)
{
    enum { CHICKEN_TRANS_A = 0x420c0, TRAINING_OVERRIDE = (1u << 19) | (1u << 18) };
    const unsigned buffer = DDI_BUF + route->port * PORT_STEP;
    const unsigned offsets = route->pipe * PIPE_STEP;
    const unsigned chicken = CHICKEN_TRANS_A + (route->port - 1) * 4;
    const uint32_t saved = read32(chicken);
    if (saved == UINT32_MAX || (saved & TRAINING_OVERRIDE) || read32(buffer) != idle_buffer)
        return false;

    /* Gen9 display workaround 1143. The register follows the physical port. */
    write32(chicken, saved | TRAINING_OVERRIDE);
    const uint32_t override = read32(chicken);
    recovery_delay(NULL, 1);
    write32(chicken, saved);
    if (read32(chicken) != saved || override != (saved | TRAINING_OVERRIDE) ||
        read32(buffer) != idle_buffer)
        return false;
    write32(buffer, route->buffer);
    recovery_delay(NULL, 518);
    if (recovery_wait(buffer, ENABLE | DDI_IDLE, ENABLE) &&
        scanout_latched(offsets, read32(PIPE_FRAME + offsets)) &&
        bare_display_ddi_ggtt_retained(boot) && ddi_s3_matches(route, DDI_S3_ACTIVE) &&
        ddi_s3_hdmi_same_sink(route->port))
        return true;

    if ((read32(buffer) & ~DDI_IDLE) == route->buffer) {
        const uint32_t retained = ddi_s3_buffer_idle(route);
        write32(buffer, retained & ~DDI_IDLE);
        if (recovery_wait(buffer, ENABLE | DDI_IDLE, DDI_IDLE) &&
            idle_buffer != retained && read32(buffer) == retained) {
            /* Change the format only after the transmitter is quiescent. */
            write32(buffer, idle_buffer & ~DDI_IDLE);
            read32(buffer);
        }
    }
    return false;
}

/* Only touch the captured port's gate. Other ports and the WRPLL are
 * shared hardware whose configuration remains owned by firmware. */
static bool hdmi_s3_gate_clock(unsigned port, bool gate)
{
    const uint32_t bit = ddi_clock_gate(port);
    const uint32_t routing = read32(DPLL_CTRL2);
    if (routing == UINT32_MAX ||
        (routing & ddi_clock_mask(port)) != (saved_ddi.clock_mux | (gate ? 0 : bit)))
        return false;
    write32(DPLL_CTRL2, gate ? routing | bit : routing & ~bit);
    return ddi_clock_mux(port) == (saved_ddi.clock_mux | (gate ? bit : 0));
}

/* A WRPLL can be shared even by ports whose transmitters are idle.
 * Require every connected clock path to have a known different source. */
static bool hdmi_s3_pll_exclusive(unsigned port, unsigned pll)
{
    const uint32_t routing = read32(DPLL_CTRL2);
    if (routing == UINT32_MAX ||
        (routing & ddi_clock_mask(port)) != (saved_ddi.clock_mux | ddi_clock_gate(port)))
        return false;
    for (unsigned i = 0; i < 5; ++i)
        if (i != port && !(routing & ddi_clock_gate(i)) &&
            (!(routing & (1u << (i * 3))) || ddi_clock_source(i, routing) == pll))
            return false;
    return true;
}

static bool hdmi_s3_wait_pll(unsigned pll, bool locked)
{
    const uint64_t end = bare_time_us() + 5000;
    for (unsigned i = 0; i < 250000; ++i) {
        const uint32_t status = read32(DPLL_STATUS);
        if (status != UINT32_MAX && ((status & (1u << (pll * 8))) != 0) == locked)
            return true;
        if (bare_time_us() >= end)
            break;
        cpu_pause();
    }
    return false;
}

/* Change only the selected source's mode field and divider registers. */
static bool hdmi_s3_program_pll(unsigned pll, bool restore)
{
    const unsigned shift = pll * 6, config = hdmi_pll_config(pll);
    const uint32_t control = read32(DPLL_CTRL1);
    const uint32_t mode = (control >> shift) & 63;
    const uint32_t frequency = read32(config), ratio = read32(config + 4);
    if (control == UINT32_MAX || (mode && mode != HDMI_PLL_MODE) ||
        (frequency && frequency != saved_ddi.hdmi_dividers[0]) ||
        (ratio && ratio != saved_ddi.hdmi_dividers[1]))
        return false;
    const uint32_t target = restore ? HDMI_PLL_MODE : 0;
    const uint32_t target_frequency = restore ? saved_ddi.hdmi_dividers[0] : 0;
    const uint32_t target_ratio = restore ? saved_ddi.hdmi_dividers[1] : 0;
    write32(DPLL_CTRL1, (control & ~(63u << shift)) | (target << shift));
    write32(config, target_frequency);
    write32(config + 4, target_ratio);
    return ((read32(DPLL_CTRL1) >> shift) & 63) == target &&
           read32(config) == target_frequency && read32(config + 4) == target_ratio;
}

static void hdmi_s3_stop_pll(unsigned port, unsigned pll, bool reset_config)
{
    const unsigned reg = hdmi_pll_control(pll);
    if (!hdmi_s3_pll_exclusive(port, pll))
        return;
    const uint32_t disabled = saved_ddi.hdmi_pll_control & ~ENABLE;
    if (read32(reg) == saved_ddi.hdmi_pll_control) {
        write32(reg, disabled);
        read32(reg);
    }
    if (reset_config && read32(reg) == disabled && hdmi_s3_wait_pll(pll, false) &&
        hdmi_s3_pll_exclusive(port, pll))
        hdmi_s3_program_pll(pll, false);
}

/* Read back each changed field before enabling the transmitter. During
 * rollback, leave any newly assigned values owned by firmware alone. */
static bool hdmi_s3_program_phy(const DdiRecovery *route, unsigned fields, uint32_t idle_buffer, bool restore)
{
    const unsigned port = route->port, buffer = DDI_BUF + port * PORT_STEP;
    if (read32(buffer) != idle_buffer || !ddi_s3_exclusive(port, route->pipe))
        return false;

    bool ok = true;
    if (fields & HDMI_RESET_TRANSLATION) {
        const unsigned base = hdmi_translation(port);
        for (unsigned i = 0; i < 2; ++i) {
            const unsigned reg = base + i * 4;
            const uint32_t saved = saved_ddi.translation[2 * DDI_HDMI_LEVEL + i];
            const uint32_t current = read32(reg);
            if (current && (restore || current != saved)) {
                ok = false;
                continue;
            }
            const uint32_t target = restore ? saved : 0;
            write32(reg, target);
            ok &= read32(reg) == target;
        }
    }
    if (fields & HDMI_RESET_BOOST) {
        const uint32_t boost = read32(DDI_BALANCE_LEG), mask = hdmi_boost_mask(port);
        const uint32_t current = boost & mask;
        if (boost == UINT32_MAX || (current && (restore || current != saved_ddi.hdmi_boost)))
            return false;
        const uint32_t target = restore ? saved_ddi.hdmi_boost : 0;
        write32(DDI_BALANCE_LEG, (boost & ~mask) | target);
        const uint32_t actual = read32(DDI_BALANCE_LEG);
        ok &= actual != UINT32_MAX && (actual & mask) == target;
    }
    return ok;
}

static bool hdmi_scanout_program_reg(unsigned reg, uint32_t saved, bool restore)
{
    const uint32_t current = read32(reg), target = restore ? saved : 0;
    if (current == target)
        return true;
    if (current != (restore ? 0 : saved) || saved == UINT32_MAX)
        return false;
    write32(reg, target);
    return read32(reg) == target;
}

/* Replay only the groups recognized as reset before attempting recovery. */
static bool hdmi_scanout_program(const DdiRecovery *route, unsigned fields, uint32_t idle_buffer, bool restore)
{
    const unsigned offsets = route->pipe * PIPE_STEP;
    if (!hdmi_scanout_controls_off(route, fields) || !ddi_s3_exclusive(route->port, route->pipe) ||
        read32(DDI_BUF + route->port * PORT_STEP) != idle_buffer)
        return false;

    bool ok = true;
    if (fields & HDMI_SCANOUT_RESET_CLOCK)
        ok &= hdmi_scanout_program_reg(TRANS_CLOCK_A + route->pipe * 4, saved_ddi.hdmi_trans_clock, restore);
    if (fields & HDMI_SCANOUT_RESET_TIMING)
        for (unsigned i = 0; i < STREAM_TIMING_WORDS; ++i)
            ok &= hdmi_scanout_program_reg(stream_registers[i] + offsets, saved_ddi.stream[i], restore);
    if (fields & HDMI_SCANOUT_RESET_PLANE) {
        ok &= hdmi_scanout_program_reg(PLANE_STRIDE + offsets, saved_ddi.hdmi_plane_stride, restore);
        ok &= hdmi_scanout_program_reg(PLANE_SIZE + offsets, saved_ddi.hdmi_plane_size, restore);
        ok &= hdmi_scanout_program_reg(PLANE_SURF + offsets, route->surface, restore);
    }
    return ok;
}

/* Unwind only the scanout this recovery touched, with HDMI already off. */
static void hdmi_s3_stop_scanout(const DdiRecovery *route, unsigned fields)
{
    const unsigned offsets = route->pipe * PIPE_STEP;
    const uint32_t ddi = read32(TRANS_DDI + offsets), pipe = read32(TRANS_CONF + offsets);
    const uint32_t plane = read32(PLANE_CTL + offsets);
    const uint32_t ddi_mode = route->ddi & ~ENABLE, pipe_mode = route->pipe_conf & ~(ENABLE | ACTIVE);
    const uint32_t plane_mode = route->plane & ~ENABLE;
    const uint32_t ddi_off = fields & HDMI_SCANOUT_RESET_DDI_CTL ? 0 : ddi_mode;
    const uint32_t pipe_off = fields & HDMI_SCANOUT_RESET_PIPE_CTL ? 0 : pipe_mode;
    const uint32_t plane_off = fields & HDMI_SCANOUT_RESET_PLANE_CTL ? 0 : plane_mode;
    if (!ddi_s3_exclusive(route->port, route->pipe) ||
        (ddi != ddi_off && (ddi & ~ENABLE) != ddi_mode) ||
        (pipe != pipe_off && (pipe & ~(ACTIVE | ENABLE)) != pipe_mode) ||
        (plane != plane_off && (plane & ~ENABLE) != plane_mode) ||
        read32(PLANE_SURF + offsets) != route->surface)
        return;

    if (plane != plane_off) {
        write32(PLANE_CTL + offsets, plane_off);
        if (plane & ENABLE) {
            write32(PLANE_SURF + offsets, route->surface);
            if (!scanout_latched(offsets, read32(PIPE_FRAME + offsets)))
                return;
        }
        if (read32(PLANE_CTL + offsets) != plane_off)
            return;
    }
    if ((pipe & ~ACTIVE) != pipe_off)
        write32(TRANS_CONF + offsets, pipe_off);
    if (pipe_wait(offsets, false) && ddi != ddi_off) {
        write32(TRANS_DDI + offsets, ddi_off);
        read32(TRANS_DDI + offsets);
    }
}

typedef enum { HDMI_S3_FAILED, HDMI_S3_WAITING_FOR_SINK, HDMI_S3_RESTORED } HdmiS3Result;

static HdmiS3Result hdmi_s3_rearm(const DdiRecovery *route, const BareBoot *boot)
{
    const unsigned port = route->port;
    const uint32_t mux = ddi_clock_mux(port);
    const bool gated = (mux & ddi_clock_gate(port)) != 0;
    const unsigned pll = ddi_clock_source(port, saved_ddi.clock_mux);
    const bool relock = gated && !(read32(DPLL_STATUS) & (1u << (pll * 8)));
    const bool reset_config = relock && hdmi_pll_config_is_reset(pll);
    const DdiS3State idle = reset_config ? DDI_S3_HDMI_PLL_RESET :
                           relock ? DDI_S3_HDMI_PLL_OFF :
                           gated ? DDI_S3_HDMI_CLOCK_GATED : DDI_S3_HDMI_IDLE;
    const unsigned buffer = DDI_BUF + port * PORT_STEP;
    const uint32_t retained_buffer = ddi_s3_buffer_idle(route);
    const uint32_t idle_buffer = read32(buffer);
    /* Accept loss of the port-width and signal-selection fields only.
     * The idle bit must be set and the port wiring bits must still match. */
    if (idle_buffer != retained_buffer && idle_buffer != (retained_buffer & ~(DDI_WIDTH_MASK | DDI_LEVEL_MASK)))
        return HDMI_S3_FAILED;

    const unsigned reset_phy = hdmi_reset_fields(port);
    const unsigned scanout = hdmi_scanout_reset_fields(route);
    if (!bare_display_ddi_ggtt_retained(boot) || !ddi_s3_matches_phy(route, idle, reset_phy, scanout, idle_buffer))
        return HDMI_S3_FAILED;
    const bool same_sink = ddi_s3_hdmi_same_sink(port);
    if (!bare_display_ddi_ggtt_retained(boot) || !ddi_s3_matches_phy(route, idle, reset_phy, scanout, idle_buffer) ||
        (relock && !hdmi_s3_pll_exclusive(port, pll)))
        return HDMI_S3_FAILED;
    if (!same_sink)
        return HDMI_S3_WAITING_FOR_SINK;

    if (relock) {
        if (reset_config && (!hdmi_s3_program_pll(pll, true) ||
                             !ddi_s3_matches_phy(route, DDI_S3_HDMI_PLL_OFF, reset_phy, scanout, idle_buffer))) {
            hdmi_s3_stop_pll(port, pll, true);
            return HDMI_S3_FAILED;
        }
        const unsigned reg = hdmi_pll_control(pll);
        write32(reg, saved_ddi.hdmi_pll_control);
        if (read32(reg) != saved_ddi.hdmi_pll_control || !hdmi_s3_wait_pll(pll, true) ||
            !ddi_s3_matches_phy(route, DDI_S3_HDMI_CLOCK_GATED, reset_phy, scanout, idle_buffer)) {
            hdmi_s3_stop_pll(port, pll, reset_config);
            return HDMI_S3_FAILED;
        }
    }
    if (gated && !hdmi_s3_gate_clock(port, false)) {
        if (relock)
            hdmi_s3_stop_pll(port, pll, reset_config);
        return HDMI_S3_FAILED;
    }
    const bool can_restore_phy = ddi_s3_matches_phy(route, DDI_S3_HDMI_IDLE, reset_phy, scanout, idle_buffer);
    const bool phy_ready = can_restore_phy && (!reset_phy || hdmi_s3_program_phy(route, reset_phy, idle_buffer, true));
    const bool restore_scanout = phy_ready && scanout;
    const unsigned scanout_controls = scanout & (HDMI_SCANOUT_STOPPED | HDMI_SCANOUT_RESET_CONTROLS);
    const bool scanout_prepared = !restore_scanout ||
        (ddi_s3_matches_phy(route, DDI_S3_HDMI_IDLE, 0, scanout, idle_buffer) &&
         (!(scanout & HDMI_SCANOUT_RESET_PROGRAMMING) || hdmi_scanout_program(route, scanout, idle_buffer, true)) &&
         ddi_s3_matches_phy(route, DDI_S3_HDMI_IDLE, 0, scanout_controls, idle_buffer));
    if (phy_ready && scanout_prepared && (!restore_scanout || scanout_start(route)) &&
        ddi_s3_matches_phy(route, DDI_S3_HDMI_IDLE, 0, 0, idle_buffer) &&
        hdmi_s3_enable_buffer(route, boot, idle_buffer)) {
        if (idle_buffer != retained_buffer)
            bare_serial("Fenix86: S3 Skylake HDMI buffer configuration restored\n");
        if (restore_scanout && (scanout & HDMI_SCANOUT_RESET_PROGRAMMING))
            bare_serial("Fenix86: S3 Skylake HDMI scanout programming restored\n");
        if (restore_scanout && (scanout & HDMI_SCANOUT_RESET_CONTROLS))
            bare_serial("Fenix86: S3 Skylake HDMI scanout controls restored\n");
        if (restore_scanout)
            bare_serial("Fenix86: S3 Skylake HDMI scanout restarted\n");
        if (reset_phy)
            bare_serial("Fenix86: S3 Skylake HDMI signal settings restored\n");
        if (reset_config)
            bare_serial("Fenix86: S3 Skylake HDMI WRPLL programming restored\n");
        if (relock)
            bare_serial("Fenix86: S3 Skylake HDMI WRPLL relocked\n");
        if (gated)
            bare_serial("Fenix86: S3 Skylake HDMI port clock ungated\n");
        return HDMI_S3_RESTORED;
    }

    if (restore_scanout && read32(buffer) == idle_buffer) {
        if (scanout_prepared)
            hdmi_s3_stop_scanout(route, scanout_controls);
        if (scanout & HDMI_SCANOUT_RESET_PROGRAMMING)
            hdmi_scanout_program(route, scanout, idle_buffer, false);
    }
    if (scanout && !hdmi_scanout_stopped(route, scanout))
        return HDMI_S3_FAILED;
    if (can_restore_phy && reset_phy)
        hdmi_s3_program_phy(route, reset_phy, idle_buffer, false);
    if (gated && read32(buffer) == idle_buffer &&
        hdmi_s3_gate_clock(port, true) && relock)
        hdmi_s3_stop_pll(port, pll, reset_config);
    return HDMI_S3_FAILED;
}

void bare_display_ddi_s3_poll(void)
{
    if (!saved_ddi.hdmi_pending)
        return;
    const uint64_t now = bare_time_us();
    if (now < saved_ddi.hdmi_next_probe)
        return;
    saved_ddi.hdmi_next_probe = now + 500000;
    const DdiRecovery *route = &saved_ddi.route;
    const HdmiS3Result status = hdmi_s3_rearm(route, route->wake);
    if (status == HDMI_S3_WAITING_FOR_SINK)
        return;
    saved_ddi.hdmi_pending = false;
    if (status == HDMI_S3_RESTORED)
        bare_serial("Fenix86: S3 Skylake HDMI transmitter rearmed after monitor return\n");
    else {
        saved_ddi.route.wake = NULL;
        bare_serial("Fenix86: S3 Skylake HDMI recovery stopped after display state changed\n");
    }
}

bool bare_display_ddi_s3_resume(const BareBoot *boot)
{
    if (!saved_ddi.valid)
        return false;
    saved_ddi.valid = false;
    const DdiRecovery *route = &saved_ddi.route;
    if (!bare_display_ddi_ggtt_retained(boot)) {
        bare_serial("Fenix86: S3 Skylake framebuffer mapping unavailable\n");
        return false;
    }
    if (!ddi_s3_matches(route, DDI_S3_ACTIVE)) {
        if (route->link == BARE_DISPLAY_LINK_HDMI) {
            switch (hdmi_s3_rearm(route, boot)) {
            case HDMI_S3_RESTORED:
                bare_serial("Fenix86: S3 Skylake HDMI transmitter rearmed\n");
                return true;
            case HDMI_S3_WAITING_FOR_SINK:
                saved_ddi.hdmi_pending = true;
                saved_ddi.hdmi_next_probe = bare_time_us() + 500000;
                bare_serial("Fenix86: S3 Skylake HDMI waiting for original monitor\n");
                return true;
            case HDMI_S3_FAILED:
                break;
            }
        }
        bare_serial("Fenix86: S3 Skylake scanout state changed\n");
        return false;
    }
    const unsigned offsets = route->pipe * PIPE_STEP;
    if (route->link == BARE_DISPLAY_LINK_HDMI) {
        if (!scanout_latched(offsets, read32(PIPE_FRAME + offsets)) ||
            !bare_display_ddi_ggtt_retained(boot) || !ddi_s3_matches(route, DDI_S3_ACTIVE))
            return false;
        bare_serial(ddi_s3_hdmi_same_sink(route->port) ? "Fenix86: S3 Skylake HDMI retained\n" :
                   "Fenix86: S3 Skylake HDMI scanout retained, monitor unverified\n");
        return true;
    }
    DdiRecovery receiver = *route;
    if (!s3_dp_receiver(&receiver, false))
        return false;
    const DpLanes lanes = ddi_s3_lanes(route);
    if (lanes == DP_LANES_UNKNOWN)
        return false;
    if (lanes == DP_LANES_FAULT &&
        ((saved_ddi.dp_receiver[5] & 1) ||
         recovery_run(route->port, route->pipe, true, boot) != BARE_DP_RETRAIN_COMPLETE)) {
        bare_serial("Fenix86: S3 Skylake DisplayPort retraining unverified\n");
        return false;
    }
    if (!bare_display_ddi_ggtt_retained(boot) || !ddi_s3_matches(route, DDI_S3_ACTIVE) ||
        !scanout_latched(offsets, read32(PIPE_FRAME + offsets)) ||
        ddi_s3_lanes(route) != DP_LANES_READY)
        return false;

    aux_links[route->port - 1] = (AuxLink){.answered = true};
    recovery_poll_at = 0;
    bare_serial(lanes == DP_LANES_FAULT ? "Fenix86: S3 Skylake DisplayPort retrained\n" :
                                        "Fenix86: S3 Skylake DisplayPort retained\n");
    return true;
}

unsigned bare_display_ddi_s3_port(void)
{
    return saved_ddi.valid ? saved_ddi.route.port : 0;
}

BareDisplayLink bare_display_ddi_s3_link(unsigned port)
{
    return port && port == bare_display_ddi_s3_port() ? saved_ddi.route.link : BARE_DISPLAY_LINK_UNKNOWN;
}

bool bare_display_ddi_s3_audio_ready(unsigned port, BareDisplayLink link)
{
    enum { AUD_PIN_ELD_CP_VLD = 0x650c0, AUDIO_ELD_VALID = 1u, AUDIO_OUTPUT_ENABLE = 4u };
    const DdiRecovery *route = &saved_ddi.route;
    if (saved_ddi.hdmi_pending || !port || port != route->port || link != route->link || !route->wake ||
        !bare_display_ddi_ggtt_retained(route->wake) || !ddi_s3_matches(route, DDI_S3_ACTIVE))
        return false;
    /* Firmware owns the audio power well and the per-transcoder ELD buffer. */
    const uint32_t mask = (AUDIO_OUTPUT_ENABLE | AUDIO_ELD_VALID) << (route->pipe * 4);
    const uint32_t audio = read32(AUD_PIN_ELD_CP_VLD);
    if (audio == UINT32_MAX || (audio & mask) != mask)
        return false;
    return link == BARE_DISPLAY_LINK_HDMI ? ddi_s3_hdmi_same_sink(port) : ddi_s3_lanes(route) == DP_LANES_READY;
}

void bare_display_recovery_poll(uint64_t now)
{
    if (!audio_regs || now < recovery_poll_at)
        return;
    recovery_poll_at = now + 500000;
    unsigned pipe = 0;
    const BareDisplayAudioRoute route = read_route_pipe(false, &pipe);
    if (route.link != BARE_DISPLAY_LINK_DP || route.port > 3)
        return;
    AuxLink *link = &aux_links[route.port - 1];
    if (!link->current_fault || link->lane_faults < 2 || link->misses ||
        link->recovery_attempted || link->recovery_disabled)
        return;
    link->recovery_attempted = true;
    switch (recovery_run(route.port, pipe, true, NULL)) {
    case BARE_DP_RETRAIN_COMPLETE:
        bare_serial("Fenix86: DisplayPort retrained and scanout resumed\n");
        link->next_probe = 0; /* Confirm stable status before HDA unmutes. */
        break;
    case BARE_DP_RETRAIN_RESTORED:
        bare_serial("Fenix86: DisplayPort retraining failed, scanout restored\n");
        break;
    case BARE_DP_RETRAIN_RESTORE_FAILED:
        bare_serial("Fenix86: DisplayPort recovery could not verify restoration\n");
        link->recovery_disabled = true;
        break;
    case BARE_DP_RETRAIN_SKIPPED:
        break;
    }
}

#include "display_skl_pair.h"
