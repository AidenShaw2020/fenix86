# SPDX-License-Identifier: GPL-3.0-or-later
"""Hosted checks for native display and audio output selection."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b


def section(path, start, end):
    source = (ROOT / 'native' / path).read_text(encoding='utf-8')
    i = source.index(start)
    return source[i:source.index(end, i)]


src = r'''
#include "mirror.h"
#include "pcm_copy.h"
#include "payload.h"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
static const BareFramebuffer *menu_framebuffer;
static int clears;
static bool available, plugged, reject_link;
static int routed, samples;
static bool link_connected(void) { ++samples; return plugged; }
static bool link_route(int m) {
    if (reject_link && m != OUTPUT_PRIMARY) return false;
    routed = m;
    return true;
}
bool bare_framebuffer_valid(const BareFramebuffer *fb) { return fb && fb->span.base && fb->width; }
bool chv_mirror_enable(void) { return available; }
void chv_mirror_disable(void) {}
static void clear_framebuffer(const BareFramebuffer *fb) {
    CHECK(fb && fb->span.base); ++clears;
}
static bool restored_valid, dirty;
static int phones_level;
static struct { unsigned ui_version, headphones; } restored;
static bool config_has_changes(void) { return dirty; }
static void config_clear_changes(void) { dirty = false; }
static void config_set_mix_headphones(int n) { phones_level = n; dirty = true; }
static bool pins_available, live_audio;
typedef struct { unsigned node, connection; } TestWidget;
#include <string.h>
typedef struct { unsigned codec,length,group,pin_caps; bool headphones; TestWidget path[4]; } HdaRoute;
typedef struct { unsigned codecs,codec; bool command_failed; uint32_t codec_ids[16]; HdaRoute route; } HdaController;
static HdaController fake, *output, *command;
static bool multi_pin_active, shared_analog, display_muted;
static struct { unsigned next_poll; } analog;
static unsigned analog_preference, attached, enabled, published, reject_pin;
static unsigned display_stream;
static bool analog_only;
static int requested;
enum { ANALOG_CONNECTED=3, ANALOG_FIXED=2, PIN_EXTERNAL=0, PIN_UNCONNECTED=1,
       PIN_DETECT=4, PIN_TRIGGER=2, PIN_NO_DETECT=256, HDA_NO_DISPLAY=0, ANALOG_POLL_US=100 };
static unsigned parameter(unsigned p,unsigned id) {
    if (id==4) return p ? (1u<<16)|3 : (1u<<16)|1;
    if (id==5) return 1;
    if (id==9) return 4u<<20;
    return 16|PIN_DETECT;
}
static bool power_d0(unsigned p,bool live){return p==1 && !live;}
static bool output_pin_config(unsigned p,uint32_t *cfg) {
    if (analog_only && p==1) return false;
    *cfg=((p-1)<<20) | (p==2 ? 2u<<30 : 0);
    return true;
}
static unsigned find_converter(unsigned g,unsigned p,TestWidget *path,int n,bool digital) {
    CHECK(g==1 && !n && !digital);
    path[0].node=p;path[1].node=9;return 2;
}
static unsigned analog_pin_priority(unsigned p,unsigned caps,unsigned i) {
    CHECK(p==i && (caps & PIN_DETECT));
    return p==2 ? ANALOG_FIXED : (attached & (1u<<p)) ? ANALOG_CONNECTED : 0;
}
static bool setup_route(unsigned g,const TestWidget *path,unsigned n,unsigned pin,int link,bool x,bool y) {
    CHECK(g==1 && n==2 && (pin & 16) && !link && !x && !y);
    if (reject_pin==path[0].node) return false;
    enabled |= 1u<<path[0].node;return true;
}
static bool verb(unsigned p,unsigned id,unsigned val,uint32_t *r) {
    if (id==0xf06) *r=16;
    else if (id==0xf07) *r=(enabled & (1u<<p)) ? 64 : 0;
    else if (id==0x707) enabled &= ~(1u<<p);
    else if (id==0x706) display_stream=val;
    else return false;
    return true;
}
static int mock_host(void){ return requested; }
static void mock_mask(unsigned m){published=m;}
static uint64_t mock_clock(void){return 0;}
#define bare_settings_audio_get mock_host
#define bare_settings_hda_outputs mock_mask
#define bare_time_us mock_clock
''' + section('hda.c', 'static bool ad1984_headphones(', 'static unsigned analog_pin_priority(') + r'''
#include "hda_outputs.h"
#undef bare_time_us
#undef bare_settings_hda_outputs
#undef bare_settings_audio_get
static void check_pins(void) {
    unsigned speaker = 1u << BARE_HDA_ANALOG_SPEAKER;
    unsigned phones = 1u << BARE_HDA_ANALOG_HEADPHONES;
    unsigned dock = 1u << BARE_HDA_ANALOG_LINE_OUT;
    unsigned all = speaker | phones | dock;
    CHECK(pick_outputs(all, BARE_HDA_ANALOG_AUTO) == phones);
    CHECK(pick_outputs(speaker | dock, BARE_HDA_ANALOG_AUTO) == dock);
    CHECK(pick_outputs(speaker, BARE_HDA_ANALOG_AUTO) == speaker);
    CHECK(pick_outputs(all, BARE_HDA_ANALOG_SPEAKER) == speaker);
    CHECK(pick_outputs(all, BARE_HDA_ANALOG_LINE_OUT) == dock);
    CHECK(pick_outputs(all, BARE_HDA_ANALOG_BOTH) == (speaker | phones));
    CHECK(pick_outputs(speaker, BARE_HDA_ANALOG_BOTH) == speaker);
    CHECK(pick_outputs(0, BARE_HDA_ANALOG_HEADPHONES) == 0);
    HdaRoute a = {.length=3,.path={{1,0},{3,0},{4,0}}};
    HdaRoute b = {.length=3,.path={{2,0},{3,0},{4,0}}};
    CHECK(compatible_paths(&a,&b));
    b.path[1].connection = 1;
    CHECK(!compatible_paths(&a,&b));
    CHECK(!compatible_paths(&a,&a));
    b.codec = 1;
    CHECK(compatible_paths(&a,&b));
    fake.codecs=1; fake.codec=2; fake.route.codec=2; fake.route.length=1;
    output=&fake; enabled=speaker; attached=dock; display_stream=16;
    requested=BARE_AUDIO_BOTH;
    discover_outputs(true);
    CHECK(multi_pin_active && published==30 && enabled==dock && shared_analog);
    attached=phones; update_outputs(100);
    CHECK(enabled==phones && command==NULL && fake.codec==2);
    requested=BARE_AUDIO_ANALOG; update_outputs(101);
    CHECK(enabled==phones && !display_stream);
    requested=BARE_AUDIO_DIGITAL; update_outputs(102);
    CHECK(!enabled && !shared_analog && display_stream==16);
    requested=BARE_AUDIO_BOTH; update_outputs(103);
    CHECK(enabled==phones && display_stream==16);
    attached=0; update_outputs(250);
    CHECK(enabled==speaker);
    attached=phones; reject_pin=3; update_outputs(400);
    CHECK(enabled==speaker && sinks.enabled==speaker);
    reject_pin=0; analog_preference=BARE_HDA_ANALOG_BOTH;
    update_outputs(401);
    CHECK(enabled==(speaker|phones));
    requested=BARE_AUDIO_OFF; update_outputs(402);
    CHECK(!enabled && !display_stream);
    requested=BARE_AUDIO_AUTO; analog_preference=0;
    /* Analog-only notebook: built-in speaker and a sensed jack. */
    analog_only=true;
    discover_outputs(false);
    CHECK(enabled==phones && !sinks.screen);
    CHECK(published==(speaker|phones|(1u<<BARE_HDA_ANALOG_BOTH)));
    analog_preference=BARE_HDA_ANALOG_SPEAKER; update_outputs(1);
    CHECK(enabled==speaker);
    analog_preference=BARE_HDA_ANALOG_HEADPHONES; update_outputs(2);
    CHECK(enabled==phones);
    analog_preference=BARE_HDA_ANALOG_BOTH; update_outputs(3);
    CHECK(enabled==(speaker|phones));
    analog_preference=BARE_HDA_ANALOG_AUTO; update_outputs(4);
    CHECK(enabled==phones);
    attached=0; update_outputs(150);
    CHECK(enabled==speaker);
}
static unsigned audio_allowed = BARE_AUDIO_FLAGS;
static int audio_pending, audio_saved, audio_count, audio_options[5];
bool bare_settings_machine(void) { return true; }
void *memset(void *d, int c, size_t n) {
    volatile unsigned char *p=d;
    while(n--) *p++=c;
    return d;
}
#include "framebuffer.h"
enum { SURFACE_WIDTH=1024, SURFACE_HEIGHT=768, PICTURE_4_3=0 };
typedef struct {
    int graphic_mode, last_draw_w, last_draw_h, last_draw_x, last_draw_y;
} VGAState;
static int surface_width = SURFACE_WIDTH, surface_height = SURFACE_HEIGHT;
static int g_picture, testing_pc;
static uint32_t surface[SURFACE_WIDTH*SURFACE_HEIGHT], image[2048*1080];
''' + section('guest.c','/* A BSP copy avoids','static void present_one(') + r'''
static void test_scale(unsigned w, unsigned h, unsigned sw, unsigned sh, unsigned mode)
{
    const unsigned stride=w+8, sx=(surface_width-sw)/2, sy=(surface_height-sh)/2;
    const unsigned dw=!mode && w*3>h*4 ? h*4/3 : w;
    const unsigned dh=!mode && w*3<h*4 ? w*3/4 : h;
    const unsigned ox=(w-dw)/2, oy=(h-dh)/2;
    BareFramebuffer fb={0};
    fb.width=w; fb.height=h; fb.format=BARE_PIXELS_BGRX;
    fb.span.base=(uintptr_t)image; fb.stride_bytes=stride*4;
    CHECK(stride*h<=sizeof(image)/sizeof(*image));
    g_picture=mode;
    voodoo_w=sw; voodoo_h=sh;
    cached_w=0;
    for (unsigned j=0;j<SURFACE_WIDTH*SURFACE_HEIGHT;j++) surface[j]=j+1;
    for (unsigned j=0;j<stride*h;j++) image[j]=0x12345678;
    present_scaled(&fb,surface,0,0,surface_width,surface_height);
    for (unsigned pass=0;pass<2;pass++) {
        if (pass) {
            for (unsigned j=0;j<SURFACE_WIDTH*SURFACE_HEIGHT;j++) surface[j]=0;
            present_scaled(&fb,surface,sx+3,sy+7,53,41);
        }
        for (unsigned y=0;y<h;y++) for (unsigned x=0;x<stride;x++) {
            unsigned expected=0x12345678;
            if (x-ox<dw && y-oy<dh) {
                unsigned i=(x-ox)*sw/dw, j=(y-oy)*sh/dh;
                expected=(sy+j)*surface_width+sx+i+1;
                if (pass && i-3<53 && j-7<41) expected=0;
            }
            CHECK(image[y*stride+x]==expected);
        }
    }
}
static bool boot_server;
static uint32_t *menu_surface;
enum { PICTURE_SHARP_2X = 77 };
''' + section('guest.c','static void present_one(', 'static unsigned vga_snapshot_dirty') + section('uefi_mirror.h','static unsigned panel_of_pair(', '/* Two independent') + section('guest.c','static BareFramebuffer other_output','static void present(void *opaque') + section(
    'settings.c', 'void bare_settings_ssp_start(', 'const int *bare_settings_hda_analog_options(') + r'''


typedef struct { uint32_t size; const uint8_t *bytes; } EdidProtocol;
int memcmp(const void *p, const void *q, size_t n) {
    const unsigned char *a=p, *b=q;
    for (size_t i=0; i<n; ++i) if (a[i]!=b[i]) return a[i]-b[i];
    return 0;
}
''' + section('uefi_mirror.h', 'static bool valid_sink(', 'static EFI_GRAPHICS_OUTPUT_PROTOCOL') + section(
    'uefi_mirror.h', 'static bool edid_has_1080p60(', '/* The Cherryview firmware') + r'''
static void checksum(uint8_t *p) {
    p[127] = 0;
    for (int i=0; i<127; ++i) p[127] -= p[i];
}
static void check_sink(void) {
    static uint8_t bytes[256] = {0, 255, 255, 255, 255, 255, 255, 0};
    EdidProtocol sink = {127, bytes};
    CHECK(!valid_sink(&sink));
    bytes[126] = 1;
    checksum(bytes);
    sink.size = 128;
    CHECK(valid_sink(&sink) && !edid_has_1080p60(&sink));
    CHECK(!panel_prefers_1080(&sink));
    bytes[54]=1; bytes[56]=128; bytes[58]=0x70; bytes[59]=56; bytes[61]=0x40;
    checksum(bytes);
    CHECK(panel_prefers_1080(&sink) && !edid_has_1080p60(&sink));
    bytes[71]=128; checksum(bytes);
    CHECK(!panel_prefers_1080(&sink));
    bytes[71]=0; checksum(bytes);
    ++bytes[8];
    CHECK(!valid_sink(&sink));
    --bytes[8];
    uint8_t *cta = bytes + 128;
    cta[0] = 2; cta[2] = 6; cta[4] = 0x41; cta[5] = 0x90;
    checksum(cta);
    CHECK(!edid_has_1080p60(&sink));
    sink.size = 256;
    CHECK(edid_has_1080p60(&sink));
    ++cta[127];
    CHECK(!edid_has_1080p60(&sink));
    cta[4] = 0x42;
    checksum(cta);
    CHECK(!edid_has_1080p60(&sink));
    bytes[38] = 0xd1; bytes[39] = 0xc0;
    checksum(bytes);
    CHECK(valid_sink(&sink) && edid_has_1080p60(&sink));
}
enum { FRAMES = 512 };
static bool use_ssp, copy_usb, use_lpe, simulating;
static int level, max_push;
static unsigned analog_level(void) { return simulating ? level : 3 * FRAMES; }
static void clock_sink(const int16_t *samples, int frames) {
    CHECK(frames >= 0 && frames <= 518);
    if (frames > max_push) max_push = frames;
    for (int j = 0; j < frames; j++) {
        int l = samples[2*j], r = samples[2*j+1];
        CHECK(l+r >= -1 && l+r <= 1);
    }
    level += frames;
    CHECK(level < 4096);
}

static BarePcmCopy usb_copy;
static unsigned mix_calls;
static int16_t digital[FRAMES * 2], phones[FRAMES * 2];
static void bare_audio_render(int16_t *dst, int frames) {
    ++mix_calls;
    for (int i = 0; i < frames * 2; ++i) dst[i] = (int16_t)(i - 490);
}
static void analog_put(const int16_t *src, int frames) {
    if (simulating) { clock_sink(src, frames); return; }
    CHECK(frames <= FRAMES);
    for (int i = 0; i < frames * 2; ++i) phones[i] = src[i];
}
''' + section('hda.c', 'static void read_usb_copy(', 'static bool analog_dma_advancing(') + section('hda.c', 'static void render_primary(', 'static void service_secondary(') + r'''
static void check_audio_pair(bool board) {
    use_ssp = board;
    copy_usb = !board;
    const int routes[] = {BARE_AUDIO_BOTH, BARE_AUDIO_DIGITAL, BARE_AUDIO_ANALOG,
                          BARE_AUDIO_OFF, BARE_AUDIO_AUTO};
    for (unsigned j = 0; j < sizeof(routes) / sizeof(*routes); ++j) {
        bare_settings_audio_set(routes[j]);
        const unsigned before = mix_calls;
        render_primary(digital, FRAMES);
        CHECK(mix_calls == before + 1);
        if (!board) {
            read_usb_copy(phones, 48);
            read_usb_copy(phones + 96, FRAMES - 48);
        }
        const bool analog = j == 0 || j == 2 || (j == 4 && board);
        const bool screen = j == 0 || j == 1 || j == 4;
        for (int i = 0; i < FRAMES * 2; ++i) {
            /* The clocked path carries the previous stereo sample across
             * periods. Returning from mute must start with silence. */
            int expected = use_lpe ? (i < 2 ? 0 : i - 492) : i - 490;
            CHECK(phones[i] == (analog ? expected : 0));
            CHECK(digital[i] == (screen ? i - 490 : 0));
        }
    }
}
#if UINTPTR_MAX > UINT32_MAX
#include "pci_host.h"
static unsigned graphics_id = 0x22b08086u, gpu_command = 2, gpu_prefetch = 8;
uint32_t bare_pci_read(BarePci dev, unsigned offset) {
    (void)dev;
    return !offset ? graphics_id : offset == 4 ? gpu_command : gpu_prefetch;
}
uintptr_t bare_pci_mmio32(BarePci dev, unsigned offset, unsigned size) {
    (void)dev; (void)offset; (void)size;
    return 0xc0000000;
}
static void cpuid(unsigned leaf, unsigned sub, uint32_t cpu[4]) {
    (void)leaf; (void)sub; cpu[3] = 1u << 16;
}
uintptr_t bare_scanout_root;
''' + section('display_skl.c', 'bool bare_display_ddi_id(', 'static uint32_t read32(') + section('uefi.c', '#define PAGE_SIZE', 'static const EFI_GUID loaded_image_guid') + section(
    'uefi.c', 'static BareBoot boot;', 'static _Alignas(16) uint8_t stack') + section(
    'uefi.c', 'static uint64_t *child_table(', '#else') + r'''
typedef void *EFI_HANDLE;
typedef unsigned EFI_STATUS;
#define EFI_ERROR(s) ((s)!=0)
#define ByProtocol 2
static int pci_io_guid;
typedef struct {
    unsigned (*LocateHandleBuffer)(int,int*,void*,size_t*,EFI_HANDLE**);
    unsigned (*HandleProtocol)(EFI_HANDLE,int*,void**);
    void (*FreePool)(void*);
} EFI_BOOT_SERVICES;
#define memcpy __builtin_memcpy
''' + section('uefi.c', 'typedef struct EfiPciIo {','static void capture_atom_rom(') + r'''
#undef memcpy
static EfiPciIo cards[2];
static EFI_HANDLE handles[2] = {cards, cards+1};
static uint8_t ranges[2][48];
static unsigned frees;
static unsigned locate_cards(int type,int *guid,void *ctx,size_t *n,EFI_HANDLE **out) {
    CHECK(type==ByProtocol && guid==&pci_io_guid && !ctx); *n=2; *out=handles; return 0;
}
static unsigned card_protocol(EFI_HANDLE h,int *guid,void **out) { CHECK(guid==&pci_io_guid); *out=h; return 0; }
static void release_card(void *p) { CHECK(p); ++frees; }
static unsigned card_location(EfiPciIo *io,size_t *seg,size_t *bus,size_t *slot,size_t *fn) {
    *seg=*fn=0; *bus=io==cards+1; *slot=*bus?0:2; return 0;
}
static unsigned card_bar(EfiPciIo *io,uint8_t index,uint64_t *attrs,void **out) {
    CHECK(!attrs);
    if (index!=1) return 1;
    *out=ranges[io-cards]; return 0;
}
static void check_owner(void) {
    EFI_BOOT_SERVICES services={locate_cards,card_protocol,release_card};
    gpu_prefetch=0x03000000;
    boot.framebuffer.span=(BareSpan){0xc0100000,0x100000};
    for (unsigned i=0;i<2;++i) {
        cards[i].location=card_location;
        cards[i].get_bar=card_bar;
        ranges[i][0]=0x8a; ranges[i][1]=43;
        ranges[i][17]=i?0xc0:0xd0;
        ranges[i][40]=0x20;
    }
    CHECK(gop_owner(&services)==0x80010000 && frees==3);
    ranges[0][17]=0xc0;
    CHECK(!gop_owner(&services));
    ranges[1][30]=1;
    CHECK(gop_owner(&services)==0x80001000);
    ranges[0][40]=0x1f;
    CHECK(!gop_owner(&services));
    ranges[0][40]=0x20;
    ranges[0][3]=1;
    CHECK(!gop_owner(&services));
    gpu_prefetch=8;
}
#include "bios_scanout.h"
static void check_bios_scanout(void) {
    static uint64_t pd[2048];
    static _Alignas(4096) uint64_t pt[2][512];
    const uint64_t base = 0xc0000000;
    BareFramebuffer fb = {{base + 4096, 2 * LARGE_PAGE}, 1920, 512, 7680, BARE_PIXELS_BGRX};
    pd[1536] = base | 0xfb;
    pd[1537] = (base + LARGE_PAGE) | 0x83;
    CHECK(!bios_scanout_pages(&fb, base, pt, 2, pd));
    CHECK(pd[1536] == (base | 0xfb) && !pt[0][1]);
    pd[1537] |= 0x18;
    CHECK(!bios_scanout_pages(&fb, base, pt, 1, pd));
    CHECK(!bios_scanout_pages(&fb, base + LARGE_PAGE, pt, 2, pd));
    CHECK(!bios_scanout_pages(&fb, 0, pt, 2, pd));
    fb.span.base++;
    CHECK(!bios_scanout_pages(&fb, base, pt, 2, pd));
    fb.span.base--;
    CHECK(bios_scanout_pages(&fb, base, pt, 2, pd));
    CHECK(pd[1536] == ((uintptr_t)pt[0] | 3) && pd[1537] == ((uintptr_t)pt[1] | 3));
    CHECK(pt[0][0] == (base | 0x1b) && pt[0][1] == (base + 4096 + 0x83));
    CHECK(pt[1][448] == (base + 960 * 4096 + 0x83));
    CHECK(pt[1][449] == (base + 961 * 4096 + 0x1b));
}
static void check_scanout(void) {
    check_owner();
    check_bios_scanout();
    const uint64_t base = 0xc0000000;
    boot.framebuffer = (BareFramebuffer){{base + 4096, 2 * LARGE_PAGE}, 1920, 512, 7680, BARE_PIXELS_BGRX};
    CHECK(map_span(boot.framebuffer.span, CACHE_DISABLE));
    uint64_t *pd = child_table(child_table(tables[0], 0), 3);
    const uint64_t large = base | LARGE_FLAGS | CACHE_DISABLE;
    graphics_id = 0xffffffff;
    prepare_scanout_cache(0x80001000u);
    CHECK(!bare_scanout_root && pd[0] == large);
    graphics_id = 0x19168086u;
    gpu_command = 0;
    prepare_scanout_cache(0x80001000u);
    CHECK(!bare_scanout_root && pd[0] == large);
    gpu_command = 2;
    gpu_prefetch = 0;
    prepare_scanout_cache(0x80001000u);
    CHECK(!bare_scanout_root && pd[0] == large);
    gpu_prefetch = 8;
    boot.framebuffer.span.base += 128u << 20;
    prepare_scanout_cache(0x80001000u);
    CHECK(!bare_scanout_root && pd[0] == large);
    boot.framebuffer.span.base -= 128u << 20;
    pd[1] &= ~CACHE_DISABLE;
    prepare_scanout_cache(0x80001000u);
    CHECK(!bare_scanout_root && pd[0] == large);
    pd[1] |= CACHE_DISABLE;
    boot.framebuffer.height = 511;
    prepare_scanout_cache(0x80001000u);
    CHECK(bare_scanout_root == (uintptr_t)tables[0]);
    const uint64_t end = base + PAGE_SIZE + 511u * 7680u;
    for (unsigned i = 0; i < 1024; ++i) {
        uint64_t a = base + i * PAGE_SIZE;
        uint64_t *pt = child_table(pd, i / 512);
        CHECK(pt[i % 512] == (a | TABLE_FLAGS | ((i && a + PAGE_SIZE <= end) ? 128u : CACHE_DISABLE)));
    }
    CHECK(pd[2] == large + 2 * LARGE_PAGE);
    static _Alignas(4096) uint64_t mirror[512];
    CHECK(finalize_page_root(NULL) == (uintptr_t)tables[0]);
    /* Preserve addresses above 4 GiB, empty slots, and permission bits. */
    tables[0][511] = UINT64_C(0x8000000141cc5003);
    CHECK(finalize_page_root(mirror) == (uintptr_t)mirror);
    CHECK(bare_scanout_root == (uintptr_t)mirror);
    for (unsigned i=0; i<512; ++i) CHECK(mirror[i] == tables[0][i]);
    bare_scanout_root = 0;
    CHECK(finalize_page_root(mirror) == (uintptr_t)mirror && !bare_scanout_root);
    /* Restore uncached large leaves and repeat on the original platform. */
    pd[0] = large;
    pd[1] = large + LARGE_PAGE;
    graphics_id = 0x22b08086u;
    prepare_scanout_cache(0x80001000u);
    CHECK(bare_scanout_root == (uintptr_t)tables[0]);
}
#endif
static void check_clocks(void) {
    static int16_t pcm[2 * FRAMES];
    for (unsigned i = 0; i < FRAMES; ++i) {
        pcm[2*i] = i & 1 ? 32767 : -32767;
        pcm[2*i+1] = -pcm[2*i];
    }
    for (int drift = -3; drift <= 3; drift++) {
        SspClock clock = {0};
        level = max_push = 0;
        put_display_copy(&clock, pcm, FRAMES+1);
        CHECK(!level && !clock.started);
        for (int period = 0; period < 3200; period++) {
            put_display_copy(&clock, pcm, FRAMES);
            level -= FRAMES + drift;
            CHECK(level > 512 && level < 2560);
            if (!drift) CHECK(level == 1536 && clock.phase == 0);
        }
        CHECK(drift <= 0 || max_push > FRAMES);
        CHECK(drift >= 0 || level > 1536);
    }
}
static BarePcmCopy q;
static int16_t input[2 * (COPY_FRAMES + 3)], out[2 * COPY_FRAMES];
static bool skl_wake, active_mmio, suspended;
static struct { unsigned pci_device, profile, hw_submissions_3d; bool hw_ring_armed, quarantined; } active_caps;
static bool skl_console(const unsigned *profile) { return *profile == 9; }
static unsigned request, caps, writes;
static unsigned mmio_r32(unsigned off) {
    CHECK(off == 0xa008 || off == 0x145998);
    return off == 0xa008 ? request : caps;
}
static void mmio_w32(unsigned off, unsigned val) {
    CHECK(off == 0xa008);
    request = val;
    ++writes;
}
''' + section('render_universal.c', '/* Skylake GT2 mobile.', 'static void skl_put_wake') + r'''
static void check_load(void) {
    active_caps.pci_device = 0x1916;
    active_caps.profile = 9;
    active_caps.hw_ring_armed = active_mmio = skl_wake = true;
    caps = 0x60614;
    request = (6u << 23) | 0x80;
    bare_gpu_driver_load_tick(200000);
    active_caps.hw_submissions_3d += 600;
    bare_gpu_driver_load_tick(400000);
    CHECK(writes == 1 && request == ((60u << 23) | 0x80));
    bare_gpu_driver_load_tick(600000);
    CHECK(writes == 1);
    bare_gpu_driver_load_tick(1000000);
    CHECK(writes == 2 && request == ((6u << 23) | 0x80));
    caps = 0xffffffff;
    active_caps.hw_submissions_3d += 600;
    bare_gpu_driver_load_tick(1200000);
    CHECK(writes == 2);
    caps = 0x60614;
    active_caps.hw_submissions_3d += 600;
    bare_gpu_driver_load_tick(1400000);
    CHECK(writes == 3);
    request = 18u << 23;
    bare_gpu_driver_load_tick(2100000);
    CHECK(writes == 3 && request == (18u << 23));
}

enum { PLANE_CTL=0x70180, PLANE_SURF=0x7019c, PIPE_FRAME=0x70040, PIPE_STEP=0x1000,
       TRANS_DDI_EDP=0x6f400, COLOR_XRGB=4u<<24, DP_LANES_READY=2 };
#define ENABLE 0x80000000u
static uint32_t regs[0xc7208/4];
enum { PLANE_STRIDE=0x70188, PLANE_SIZE=0x70190, TRANS_CONF=0x70008,
       TRANS_DDI=0x60400, DPLL_CTRL1=0x6c058, DPLL_CTRL2=0x6c05c };
#define ACTIVE 0x40000000u
''' + section('display_skl.c','static unsigned shared_port;', 'static BareFramebuffer audio_framebuffer;') + section('display_skl_pair.h', 'static uintptr_t trained_base;', 'static bool pair_begin(') + r'''
static void check_capture(void) {
    (void)pair_receiver;
    uintptr_t base=(uintptr_t)regs;
    CHECK(!bare_pair_candidate(base,false));
    regs[0xc4000/4]=1u<<21;
    regs[0x7027c/4]=0x1bd0000;
    regs[0x7127c/4]=0x37b01be;
    regs[PLANE_CTL/4]=0x84000000;
    regs[PLANE_STRIDE/4]=120;
    regs[PLANE_SIZE/4]=0x437077f;
    regs[TRANS_DDI_EDP/4]=0x82210002;
    CHECK(bare_pair_candidate(base,false) && !bare_pair_candidate(base,true));
    regs[0x7127c/4]--;
    CHECK(!bare_pair_candidate(base,false));
    regs[0x7127c/4]++;
    regs[TRANS_DDI_EDP/4]&=~ENABLE;
    regs[TRANS_DDI/4]=0x92030006;
    regs[0x64100/4]=0x80000006;
    regs[0x64140/4]=0x80040300;
    regs[DPLL_CTRL1/4]=0x443;
    regs[DPLL_CTRL2/4]=0xa28019;
    regs[0x46140/4]=0x40000000;
    regs[0x6001c/4]=0x77f0437;
    regs[0x60000/4]=0x897077f;
    regs[0x6000c/4]=0x4640437;
    CHECK(!bare_pair_capture(base));
    regs[0x60410/4]=0x21;
    CHECK(bare_pair_capture(base) && trained_msa==0x21);
    regs[DPLL_CTRL2/4]=0xa08019;
    CHECK(bare_pair_capture(base));
    regs[DPLL_CTRL2/4]=0xa18019;
    CHECK(!bare_pair_capture(base));
    regs[DPLL_CTRL2/4]=0xa08009;
    CHECK(!bare_pair_capture(base));
    regs[DPLL_CTRL2/4]=0xa08019;
    CHECK(bare_pair_capture(base) && shared_port==1);
    CHECK(trained_timing[0]==0x897077f && trained_timing[3]==0x4640437);
    bare_pair_panel_ready(base);
    CHECK(!panel_ready);
    regs[TRANS_DDI/4]&=~ENABLE;
    regs[TRANS_DDI_EDP/4]|=ENABLE;
    bare_pair_panel_ready(base);
    CHECK(panel_ready);
    regs[TRANS_DDI_EDP/4]&=~ENABLE;
    regs[TRANS_DDI/4]=0xa2030006;
    regs[0x64200/4]=0x80000006;
    regs[0x64240/4]=0x80040300;
    regs[DPLL_CTRL1/4]=0x45;
    regs[DPLL_CTRL2/4]=0xa080c3;
    regs[0x46140/4]=0x60000000;
    CHECK(!bare_pair_capture(base) && !panel_ready);
    regs[0xc4000/4]=1u<<22;
    CHECK(bare_pair_capture(base) && shared_port==2 && shared_ddi()==0xa2030006);
    regs[DPLL_CTRL1/4]=0x1045;
    CHECK(bare_pair_capture(base));
    regs[DPLL_CTRL1/4]=0x3045;
    CHECK(!bare_pair_capture(base));
    regs[DPLL_CTRL1/4]=0x45;
    regs[DPLL_CTRL2/4]^=0x80;
    CHECK(!bare_pair_capture(base) && !trained_base);
    shared_port=1;
}
static uintptr_t audio_regs;
typedef struct { bool answered; unsigned misses, lane_faults; } AuxLink;
static AuxLink aux_links[2];
static bool link_good, frame_good, can_reconnect, shared_active;
#define SURFACE_MASK 0xfffff000u
enum { PLANE_LIVE=0x701ac, PLANE_POS=0x7018c, PLANE_OFFSET=0x701a4 };
static bool pair_reconnect(void) {return can_reconnect;}
static uint32_t read32(unsigned off) { CHECK(off < sizeof(regs)); return regs[off/4]; }
static void write32(unsigned off,uint32_t value) {
    CHECK(off==0xc7204 || off==PLANE_CTL || off==PLANE_CTL+PIPE_STEP || off==PLANE_SURF || off==PLANE_SURF+PIPE_STEP);
    regs[off/4]=value;
}
static bool scanout_latched(unsigned off, uint32_t old) {
    CHECK(off==PIPE_STEP && !old); return frame_good;
}
static unsigned dp_check_lanes(unsigned channel,unsigned lanes,unsigned rate,unsigned width) {
    CHECK(channel==shared_port && lanes==4 && rate==20 && width==4); return link_good?DP_LANES_READY:0;
}
''' + section('display_skl.c','static bool pair_panel_active(', 'static bool scanout_suspend(') + section('display_skl_pair.h', 'static bool pair_present(', 'void bare_pair_bind(') + r'''
static bool pace_1080;
static unsigned pace_time, pace_pipe;
static BareFramebuffer audio_framebuffer;
static bool pipe_uses_framebuffer(unsigned pipe) { return pipe == pace_pipe; }
uint64_t bare_time_us(void) { pace_time += 1000; return pace_time; }
''' + section('display_skl.c','void bare_display_intel_pace(', 'static BareDisplayAudioRoute read_route_pipe(bool require_ready, unsigned *pipe_out)\n{') + r'''
static void check_pacing(void) {
    audio_regs=(uintptr_t)regs;
    audio_framebuffer=(BareFramebuffer){{0xc0000000, 1920*1080*4},1920,1080,7680,BARE_PIXELS_BGRX};
    BareFramebuffer fb=audio_framebuffer;
    pace_pipe=1;
    const unsigned v=(0x6000c+PIPE_STEP)/4, d=(0x70000+PIPE_STEP)/4;
    regs[v]=1079u | (1124u << 16);
    regs[d]=1030;
    bare_display_intel_pace(&fb);
    CHECK(!pace_time);
    pace_1080=true;
    fb.span.base+=4096;
    bare_display_intel_pace(&fb);
    CHECK(!pace_time);
    fb=audio_framebuffer;
    regs[v]++;
    bare_display_intel_pace(&fb);
    CHECK(!pace_time);
    regs[v]--;
    bare_display_intel_pace(&fb);
    CHECK(pace_time==1000);
    regs[d]=512;
    bare_display_intel_pace(&fb);
    CHECK(pace_time==20000);
    bare_display_intel_pace(&fb);
    CHECK(pace_time==20000);
    regs[v]=regs[d]=0;
}
static void check_planes(void) {
    audio_regs=(uintptr_t)regs;
    regs[TRANS_DDI_EDP/4]=0x82210002;
    regs[0x61400/4]=0x92030006;
    regs[0xc4000/4]=1u<<21;
    regs[PLANE_CTL/4]=regs[(PLANE_CTL+PIPE_STEP)/4]=ENABLE|COLOR_XRGB;
    shared_active=true;
    regs[TRANS_CONF/4]=0;
    regs[0x7f008/4]=ENABLE|ACTIVE;
    CHECK(pair_panel_active());
    regs[0x7f008/4]=0;
    regs[TRANS_CONF/4]=ENABLE|ACTIVE;
    CHECK(!pair_panel_active());
    regs[0x7f008/4]=ENABLE|ACTIVE;
    regs[PLANE_LIVE/4]=4096;
    CHECK(!pair_panel_active());
    regs[PLANE_LIVE/4]=0;
    CHECK(pair_route(OUTPUT_PRIMARY));
    CHECK(!(read32(PLANE_CTL+PIPE_STEP)&ENABLE));
    CHECK(!pair_route(OUTPUT_SECONDARY) && (read32(PLANE_CTL)&ENABLE));
    frame_good=true;
    CHECK(!pair_route(OUTPUT_SECONDARY) && (read32(PLANE_CTL)&ENABLE));
    regs[0xc7204/4]=7;
    link_good=true;
    CHECK(pair_route(OUTPUT_SECONDARY) && !(read32(PLANE_CTL)&ENABLE));
    CHECK(read32(0xc7204)==3);
    CHECK(read32(PLANE_CTL+PIPE_STEP)&ENABLE);
    aux_links[0]=(AuxLink){true,2,0};
    CHECK(!pair_present());
    aux_links[0]=(AuxLink){true,0,0};
    regs[0xc4000/4]=0;
    CHECK(!pair_present() && pair_route(OUTPUT_PRIMARY) && (read32(PLANE_CTL)&ENABLE));
    CHECK(read32(0xc7204)==7);
    regs[0xc4000/4]=0xffffffffu;
    CHECK(!pair_present());
    regs[0xc4000/4]=1u<<21;
    link_good=false; can_reconnect=true;
    CHECK(pair_route(OUTPUT_MIRROR) && (read32(PLANE_CTL+PIPE_STEP)&ENABLE));
    shared_port=2;
    regs[0x61400/4]=0xa2030006;
    CHECK(!pair_present());
    regs[0xc4000/4]=1u<<22;
    link_good=true;
    CHECK(pair_present() && pair_route(OUTPUT_SECONDARY) && !(read32(PLANE_CTL)&ENABLE));
    CHECK(pair_route(OUTPUT_MIRROR) && (read32(PLANE_CTL)&ENABLE));
    aux_links[1]=(AuxLink){true,2,0};
    CHECK(!pair_present());
    aux_links[1]=(AuxLink){0};
    regs[(PLANE_SURF+PIPE_STEP)/4]=4096;
    CHECK(!pair_route(OUTPUT_SECONDARY) && (read32(PLANE_CTL)&ENABLE));
}
typedef struct { unsigned rate, lanes; } DdiRecovery;
static struct { uint8_t dp_receiver[6]; } saved_ddi;
static uint8_t caps_mock[6] = {0x12, 20, 0x84, 0, 0, 1};
static bool mst_mock, aux_failed, direct_ok;
static bool recovery_read(DdiRecovery *route, unsigned reg, uint8_t *data, unsigned n)
{
    CHECK(route && ((reg == 0 && n == 6) || (reg == 0x111 && n == 1)));
    if (aux_failed) return false;
    if (reg) *data = mst_mock;
    else for (unsigned i = 0; i < n; ++i) data[i] = caps_mock[i];
    return true;
}
static bool recovery_sink_supported(DdiRecovery *route) {return route && direct_ok;}
#define FENIX86_EXPERIMENTAL_S3 1
#define memcpy(a,b,n) __builtin_memcpy(a,b,n)
''' + section('display_skl.c','static bool s3_dp_receiver(', 'bool bare_display_ddi_s3_capture(') + r'''
#undef memcpy
static void test_sleep_receiver(void)
{
    DdiRecovery route = {20, 4};
    CHECK(s3_dp_receiver(&route,true) && s3_dp_receiver(&route,false));
    mst_mock = true;
    CHECK(!s3_dp_receiver(&route,false) && !s3_dp_receiver(&route,true));
    mst_mock = false;
    caps_mock[3]++;
    CHECK(!s3_dp_receiver(&route,false));
    caps_mock[3]--;
    aux_failed = true;
    CHECK(!s3_dp_receiver(&route,true) && !s3_dp_receiver(&route,false));
    aux_failed = false;
    caps_mock[2] = 2;
    CHECK(!s3_dp_receiver(&route,true));
    caps_mock[5] = 0;
    CHECK(!s3_dp_receiver(&route,true));
    direct_ok = true;
    CHECK(s3_dp_receiver(&route,true));
}
void start(void) {
    command = &fake;
    CHECK(!can_sense_analog(0x11, PIN_TRIGGER | PIN_DETECT));
    fake.codec_ids[0] = 0x11d41984u;
    CHECK(can_sense_analog(0x11, PIN_TRIGGER | PIN_DETECT));
    CHECK(!can_sense_analog(0x12, PIN_TRIGGER | PIN_DETECT));
    CHECK(!can_sense_analog(0x11, UINT32_MAX));
    fake.codec_ids[0] = 0;
    command = NULL;
    test_sleep_receiver();
    check_capture();
    check_planes();
    check_pacing();
    check_load();
    test_scale(1280,720,640,480,0);
    test_scale(1280,720,640,480,1);
    test_scale(1024,600,320,200,0);
    test_scale(800,600,1024,768,0);
    test_scale(1366,768,641,481,0);
    test_scale(1024,768,640,400,1);
    cached_w=0;
    phones_level = 16;
    bare_settings_ssp_start();
    CHECK(phones_level == 12 && !dirty);
    restored_valid = true;
    restored.ui_version = 1;
    for (unsigned i = 0; i <= 16; ++i) {
        phones_level = restored.headphones = i;
        bare_settings_ssp_start();
        CHECK(phones_level == (int)i && !dirty);
    }
    restored.headphones = 255;
    dirty = true;
    bare_settings_ssp_start();
    CHECK(phones_level == 12 && dirty);
    simulating = true;
    check_clocks();
    simulating = false;
    check_sink();
#if UINTPTR_MAX > UINT32_MAX
    check_scanout();
#endif
    BareFramebuffer fb = {{0x100000, 32}, 4, 2, 16, BARE_PIXELS_BGRX};
    BareFramebuffer second = fb;
    menu_framebuffer = &fb;
    CHECK(!bare_mirror_available());
    second.span.base += 8;
    bare_mirror_register(&fb,&second,false);
    CHECK(!bare_mirror_available());
    second.span.base += 128;
    second.width = 3;
    bare_mirror_register(&fb,&second,false);
    CHECK(!bare_mirror_available());
    bare_mirror_register(&fb,NULL,true);
    bare_mirror_set(1);
    CHECK(bare_mirror_failed() && !bare_mirror_get());
    available = true;
    bare_mirror_set(1);
    CHECK(bare_mirror_get() && !bare_mirror_failed() && !bare_mirror_target(&fb));
    int modes;
    bare_output_options(&modes);
    CHECK(modes == 2);
    CHECK(!memcmp(bare_output_label(OUTPUT_SECONDARY),"unavailable",12));
    bare_mirror_set(OUTPUT_SECONDARY);
    CHECK(bare_mirror_get() == OUTPUT_MIRROR);
    bare_mirror_set(0);
    second.width = fb.width;
    bare_mirror_register(&fb,&second,false);
    bare_mirror_set(1);
    CHECK(bare_mirror_target(&fb) && !bare_mirror_target(&second) && clears == 1);
    bare_mirror_set(0);
    CHECK(!bare_mirror_target(&fb) && clears == 2 && !cached_w);
    CHECK(bare_output_options(&modes)[2] == OUTPUT_SECONDARY && modes == 3);
    CHECK(!panel_of_pair(4,4) && !panel_of_pair(4,0) && !panel_of_pair(3,1));
    CHECK(!memcmp(bare_output_label(OUTPUT_PRIMARY),"primary only",13));
    bare_mirror_panel(panel_of_pair(4,3));
    CHECK(!memcmp(bare_output_label(OUTPUT_PRIMARY),"LCD only",9));
    CHECK(!memcmp(bare_output_label(OUTPUT_SECONDARY),"external only",14));
    CHECK(output_lid(true) && output_target(&fb) == &other_output);
    CHECK(!output_lid(true) && !bare_mirror_target(&fb));
    bare_mirror_set(OUTPUT_MIRROR);
    CHECK(active_output() == OUTPUT_SECONDARY && bare_mirror_get() == OUTPUT_MIRROR);
    CHECK(output_lid(false) && bare_mirror_target(&fb) && output_target(&fb) == &fb);
    bare_mirror_panel(panel_of_pair(1,4));
    CHECK(!memcmp(bare_output_label(OUTPUT_SECONDARY),"LCD only",9));
    CHECK(!memcmp(bare_output_label(OUTPUT_PRIMARY),"external only",14));
    bare_mirror_set(OUTPUT_SECONDARY);
    CHECK(!bare_mirror_target(&fb) && output_target(&fb) == &other_output);
    CHECK(output_lid(true) && output_target(&fb) == &fb);
    CHECK(output_lid(false) && output_target(&fb) == &other_output);
    bare_mirror_set(-1); bare_mirror_set(3);
    CHECK(bare_mirror_get() == OUTPUT_SECONDARY);
    bare_mirror_set(OUTPUT_PRIMARY);
    CHECK(output_target(&fb) == &fb);
    plugged = true;
    bare_mirror_shared(&fb,link_route,link_connected);
    CHECK(bare_mirror_get() == OUTPUT_MIRROR && !bare_mirror_target(&fb));
    bare_mirror_set(OUTPUT_SECONDARY);
    CHECK(routed == OUTPUT_SECONDARY && output_target(&fb) == &fb);
    output_link_tick(10);
    int reads = samples;
    plugged = false;
    output_link_tick(110);
    CHECK(samples == reads);
    output_link_tick(200010);
    CHECK(routed == OUTPUT_PRIMARY && bare_mirror_live() == OUTPUT_PRIMARY);
    CHECK(bare_mirror_get() == OUTPUT_SECONDARY);
    CHECK(!output_lid(true) && active_output() == OUTPUT_PRIMARY);
    plugged = true;
    output_link_tick(400010);
    CHECK(routed == OUTPUT_SECONDARY);
    bare_mirror_set(OUTPUT_MIRROR);
    CHECK(output_lid(false) && routed == OUTPUT_MIRROR);
    reject_link = true;
    bare_mirror_set(OUTPUT_SECONDARY);
    CHECK(bare_mirror_failed() && routed == OUTPUT_PRIMARY);
    reject_link = false;
    output_link_tick(7000000);
    CHECK(routed == OUTPUT_PRIMARY);
    bare_mirror_set(OUTPUT_SECONDARY);
    CHECK(routed == OUTPUT_SECONDARY);
    static uint32_t a[8], b[10];
    fb.span.base=(uintptr_t)a;
    second.span.base=(uintptr_t)b; second.span.size=sizeof(b);
    second.stride_bytes=20; second.format=BARE_PIXELS_RGBX;
    bare_mirror_register(&fb,&second,false);
    g_picture=PICTURE_SHARP_2X;
    surface[0]=0x123456; surface[surface_width+3]=0x102030;
    b[4]=b[9]=0xdeadbeef;
    bare_mirror_set(OUTPUT_SECONDARY);
    present_surface(&fb,surface,0,0,4,2);
    CHECK(!a[0] && !a[7] && b[0]==0x563412 && b[8]==0x302010);
    CHECK(b[4]==0xdeadbeef && b[9]==0xdeadbeef);
    bare_mirror_set(OUTPUT_MIRROR);
    present_surface(&fb,surface,0,0,4,2);
    CHECK(a[0]==0x123456 && a[7]==0x102030 && b[8]==0x302010);
    bare_mirror_set(OUTPUT_PRIMARY);
    surface[0]=0x334455;
    present_surface(&fb,surface,0,0,1,1);
    CHECK(a[0]==0x334455 && b[0]==0x563412);
    bare_audio_capabilities(true,true,false,true);
    CHECK(!live_audio && audio_count == 4 && pins_available);
    bare_settings_audio_set(BARE_AUDIO_BOTH);
    CHECK(bare_settings_audio_get() == BARE_AUDIO_AUTO);
    bare_audio_capabilities(true,true,true,false);
    check_audio_pair(true);
    /* LPE + RT5672 has no HDA speaker selector. */
    use_lpe = true;
    CHECK(!pins_available && live_audio && audio_count==5);
    check_audio_pair(true);
    use_lpe = false;
    check_audio_pair(false);
    bare_settings_audio_set(BARE_AUDIO_BOTH);
    CHECK(live_audio && audio_count == 5 && audio_pending == BARE_AUDIO_BOTH);
    CHECK(bare_settings_audio_flags() == BARE_AUDIO_FLAGS);
    bare_audio_capabilities(false,true,true,false);
    CHECK(!live_audio && audio_saved == BARE_AUDIO_AUTO && audio_pending == BARE_AUDIO_AUTO && audio_count == 3);
    check_pins();
    audio_allowed = BARE_HDA_AUDIO;
    bare_audio_capabilities(true,true,true,true);
    CHECK(!live_audio && audio_count == 3 && audio_options[1] == BARE_AUDIO_ANALOG);
    for (unsigned i=0;i<2*(COPY_FRAMES+3);i++) input[i]=(int16_t)(i+1);
    pcm_copy_push(&q,input,COPY_FRAMES+3);
    pcm_copy_read(&q,out,47);
    CHECK(out[0] == 7 && out[93] == 100);
    pcm_copy_read(&q,out,COPY_FRAMES);
    CHECK(out[0] == 101 && out[2*(COPY_FRAMES-47)-1] == 2*(COPY_FRAMES+3));
    CHECK(!out[2*(COPY_FRAMES-47)] && !q.count);
    ExitProcess(0);
}
'''
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'outputs.c'
    source.write_text(src)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 'outputs.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Inative')
        exe = directory / 'outputs.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS:', 'UEFI and BIOS x64 scanout cache,' if arch == 'x64' else '', 'scaled rows, clipping, pitch, EDID, output availability, mirror failure, independent framebuffer, audio routing, SSP clock drift, PCM FIFO')
