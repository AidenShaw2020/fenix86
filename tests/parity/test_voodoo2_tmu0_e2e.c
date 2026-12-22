/* SPDX-License-Identifier: GPL-3.0-or-later */
/* True End-to-End Voodoo2 TMU0 Textured Triangle Verification (P82):
 * Links REAL production pc/voodoo2.c + pc/voodoo2_virgl.c + pc/voodoo/86box/*.c + native/render.c.
 * Drives the Voodoo2 hardware solely through real PCI BAR MMIO writes (voodoo2_write) and reads
 * resulting pixels back through real Voodoo2 LFB MMIO reads (voodoo2_read):
 *   1. Affine RGB565 TMU0 asymmetric 4x4 texture (4 quadrants: RED/GREEN/BLUE/YELLOW) ->
 *      proves voodoo2_try_virgl_triangle() offloads to WGPU backend and lands exact distinct texels!
 *   2. Perspective-corrected (TEXTUREMODE_TPERSP_ST) + ARGB1555 TMU0 texture ->
 *      proves perspective S/W, T/W projection and ARGB1555 format offload + exact RGB565 pixels!
 *   3. Negative fail-closed: unsupported TEX_P8 (paletted) & FOG_ENABLE fall back to 86Box CPU
 *      without incrementing virgl_offloaded! */
#include "voodoo2.h"
#include "voodoo2_virgl.h"
#include "wgpu.h"
#include "render.h"
#include "render_universal.h"
#include "render_gen8.h"
#if defined(_WIN32)
#include <malloc.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Minimal host stubs required by pc/voodoo2.c & native/render.c */
uint64_t time_us_64(void) { static uint64_t t = 1000; t += 10; return t; }
uint64_t bare_time_us(void) { return time_us_64(); }
void bare_serial(const char *s) { (void)s; }
void *voodoo2_platform_alloc_exec(size_t sz) { return calloc(1, sz); }
void voodoo2_platform_free_exec(void *p, size_t sz) { (void)sz; free(p); }
void bare_gpu_driver_sync(const void *m, uint32_t b) { (void)m; (void)b; }
uint32_t bare_gpu_driver_resets(void) { return 0u; }
static BareGpuDriverCaps g_dummy_caps;
const BareGpuDriverCaps *bare_gpu_driver_caps(void) { return &g_dummy_caps; }
const BareGpuDriverCaps *bare_gpu_driver_probe(uint8_t *l, uint32_t s) { (void)l; (void)s; return &g_dummy_caps; }
bool bare_virgl_prepare_direct_scanout(void) { return false; }
bool bare_virgl_resident_present(void *o) { (void)o; return false; }
bool bare_virgl_resident_release(void *o) { (void)o; return false; }
bool bare_gpu_driver_copy(uint8_t *m, const WgpuRectCommand *c) { (void)m; (void)c; return false; }
bool bare_gpu_driver_fill(uint8_t *d, uint32_t p, unsigned w, unsigned h, uint32_t pb, uint32_t c) {
    (void)d; (void)p; (void)w; (void)h; (void)pb; (void)c; return false;
}
bool bare_gpu_driver_triangle(uint8_t *l, const WgpuTriangleCommand *c, const WgpuTriangleTexture *t) {
    (void)l; (void)c; (void)t; return false;
}
bool bare_gpu_driver_direct_triangle(uint8_t *l, const WgpuTriangleCommand *c, const WgpuTriangleTexture *t) {
    (void)l; (void)c; (void)t; return false;
}
int bare_gpu_driver_texture_prefix(uint8_t *l, const WgpuTextureTriangleCommand *c, unsigned n) {
    (void)l; (void)c; (void)n; return 0;
}
bool bare_gpu_driver_resident_begin(void *o, const WgpuColorWindow *w) { (void)o; (void)w; return false; }
bool bare_gpu_driver_resident_switch(void *o, const WgpuColorWindow *w) { (void)o; (void)w; return false; }
bool bare_gpu_driver_resident_draw(void *o, const WgpuTextureTriangleCommand *c, unsigned n) { (void)o; (void)c; (void)n; return false; }
bool bare_gpu_driver_resident_end(void *o) { (void)o; return false; }
bool bare_gpu_driver_resident_flat(void *o, const WgpuTriangleCommand *c) { (void)o; (void)c; return false; }
bool bare_gpu_driver_resident_fill(void *o, const WgpuRectCommand *c) { (void)o; (void)c; return false; }
bool bare_gpu_driver_resident_present(void *o) { (void)o; return false; }
bool bare_gpu_driver_resident_release(void *o) { (void)o; return false; }

/* Minimal PCI bus mock to register Voodoo2 BAR at 0x10000000 */
struct PCIDevice { PCIBarSetFunc *cb; void *opaque; PCIConfigHook *cfg_cb; void *cfg_opaque; uint8_t cfg[256]; };
static struct PCIDevice g_pci_dev;
void *pcmalloc(long size) { return calloc(1, (size_t)size); }
PCIDevice *pci_register_device(PCIBus *b, const char *name, int devfn, uint16_t vid, uint16_t did, uint8_t rev, uint16_t cc) {
    (void)b; (void)name; (void)devfn; (void)vid; (void)did; (void)rev; (void)cc;
    memset(&g_pci_dev, 0, sizeof(g_pci_dev));
    return &g_pci_dev;
}
void pci_device_set_config8(PCIDevice *d, uint8_t addr, uint8_t val) { d->cfg[addr] = val; }
uint8_t pci_device_get_config8(PCIDevice *d, uint8_t addr) { return d->cfg[addr]; }
void pci_device_set_config16(PCIDevice *d, uint8_t addr, uint16_t val) {
    d->cfg[addr] = (uint8_t)val; d->cfg[addr + 1u] = (uint8_t)(val >> 8);
}
void pci_device_set_config_hook(PCIDevice *d, PCIConfigHook *cb, void *opaque) {
    d->cfg_cb = cb; d->cfg_opaque = opaque;
}
void pci_register_bar(PCIDevice *d, unsigned int bar, uint32_t size, int type, void *opaque, PCIBarSetFunc *cb) {
    (void)bar; (void)size; (void)type;
    d->cb = cb; d->opaque = opaque;
}
bool voodoo2_gpu_triangle(struct V2gState *s, void *d, void *p) { (void)s; (void)d; (void)p; return false; }
void voodoo2_gpu_flush(struct V2gState *s) { (void)s; }
void voodoo2_gpu_free(struct V2gState *s) { (void)s; }
void voodoo2_gpu_finish(struct V2gState *s) { (void)s; }
void voodoo2_gpu_cpu_wrote(struct V2gState *s, uint32_t a, uint32_t b) { (void)s; (void)a; (void)b; }
void voodoo2_gpu_texture_decoded(struct V2gState *s, int t, int e) { (void)s; (void)t; (void)e; }
void voodoo2_gpu_mark_cpu_write(struct V2gState *s, uint32_t a, uint32_t b) { (void)s; (void)a; (void)b; }
void voodoo2_gpu_sync_cpu_read(struct V2gState *s, uint32_t a, uint32_t b) { (void)s; (void)a; (void)b; }

/* Real WGPU backend callback: executes through production native/render.c rasterizer! */
static unsigned g_e2e_calls;
static unsigned g_e2e_tex_calls;
static uint32_t g_last_tex_flags;
static uint32_t g_last_tex_w, g_last_tex_h;
/* P211: Fault-injection hooks for permanent mid-draw / partial-write rollback tests */
static unsigned g_inject_fail_at;
static bool g_inject_partial_write;

static bool e2e_wgpu_submit(uint8_t *fb_mem, const WgpuTriangleCommand *cmd, const WgpuTriangleTexture *tex)
{
    g_e2e_calls++;
    if (g_inject_fail_at && g_e2e_calls == g_inject_fail_at) {
        if (g_inject_partial_write && cmd && cmd->color_pitch >= 4u) {
            /* Simulate a backend writing corrupted/partial color & depth pixels inside the triangle before failing! */
            const uint32_t cx = (cmd->vertices[0].x + cmd->vertices[1].x + cmd->vertices[2].x) / (3u * 16u);
            const uint32_t cy = (cmd->vertices[0].y + cmd->vertices[1].y + cmd->vertices[2].y) / (3u * 16u);
            if (cx < cmd->width && cy < cmd->height) {
                uint16_t *col = (uint16_t *)(fb_mem + cmd->color_offset + cy * cmd->color_pitch);
                col[cx] = 0xBEEFu;
                if (cmd->flags & WGPU_TRIANGLE_DEPTH_TEST) {
                    uint16_t *dep = (uint16_t *)(fb_mem + cmd->depth_offset + cy * cmd->depth_pitch);
                    dep[cx] = 0x1111u;
                }
            }
        }
        return false;
    }
    if (tex) {
        g_e2e_tex_calls++;
        g_last_tex_flags = tex->flags;
        g_last_tex_w = tex->width;
        g_last_tex_h = tex->height;
    }
    WgpuBackend be;
    memset(&be, 0, sizeof(be));
    if (!wgpu_platform_backend(1u, fb_mem, VOODOO2_FB_SIZE + 128u * 1024u, &be))
        return false;
    bool ok = false;
    if (tex && be.texture_triangle) {
        WgpuTextureTriangleCommand tcmd;
        memset(&tcmd, 0, sizeof(tcmd));
        tcmd.triangle = *cmd;
        tcmd.texture = *tex;
        int rc = be.texture_triangle(be.opaque, &tcmd);
        if (rc != WGPU_SUBMIT_OK)
            fprintf(stderr, "DIAG texture_triangle rc=%d coff=%u cpitch=%u toff=%u t0=%04x u=(%u,%u,%u) v=(%u,%u,%u)\n",
                    rc, cmd->color_offset, cmd->color_pitch, tex->offset,
                    *(const uint16_t *)(fb_mem + tex->offset),
                    tex->vertices[0].u, tex->vertices[1].u, tex->vertices[2].u,
                    tex->vertices[0].v, tex->vertices[1].v, tex->vertices[2].v);
        ok = (rc == WGPU_SUBMIT_OK);
    } else if (be.triangle) {
        ok = (be.triangle(be.opaque, cmd) == WGPU_SUBMIT_OK);
    }
#if defined(_WIN32)
    _aligned_free(be.aperture);
#else
    free(be.aperture);
#endif
    return ok;
}

static const uint32_t BAR = 0x10000000u;
static void reg_w(Voodoo2State *v, uint32_t reg, uint32_t val) {
    voodoo2_write(v, BAR + reg, 4u, val);
}
static void tmu0_w(Voodoo2State *v, uint32_t reg, uint32_t val) {
    /* Chip mask bits [13:10]: 0x2 = CHIP_TREX0 -> offset 0x000800 */
    voodoo2_write(v, BAR + 0x000800u + reg, 4u, val);
}
static void tmu1_w(Voodoo2State *v, uint32_t reg, uint32_t val) {
    /* Chip mask bits [13:10]: 0x4 = CHIP_TREX1 -> offset 0x001000 */
    voodoo2_write(v, BAR + 0x001000u + reg, 4u, val);
}
static uint16_t lfb_r16(Voodoo2State *v, uint32_t x, uint32_t y) {
    uint32_t val = 0u;
    /* Voodoo2 LFB is at BAR + 0x400000, 1024 pixels (2048 bytes) per stride */
    voodoo2_read(v, BAR + 0x400000u + y * 2048u + x * 2u, 2u, &val);
    return (uint16_t)val;
}
static uint32_t reg_r(Voodoo2State *v, uint32_t reg) {
    uint32_t val = 0u;
    voodoo2_read(v, BAR + reg, 4u, &val);
    return val;
}
static void snap_rect(Voodoo2State *v, uint32_t w, uint32_t h, uint16_t *col_out, uint16_t *dep_out) {
    reg_w(v, 0x114u, 0u);
    for (uint32_t y = 0u; y < h; ++y)
        for (uint32_t x = 0u; x < w; ++x)
            col_out[y * w + x] = lfb_r16(v, x, y);
    if (dep_out) {
        reg_w(v, 0x114u, 15u | (2u << 6));
        for (uint32_t y = 0u; y < h; ++y)
            for (uint32_t x = 0u; x < w; ++x)
                dep_out[y * w + x] = lfb_r16(v, x, y);
        reg_w(v, 0x114u, 0u);
    }
}
static void clear_rect(Voodoo2State *v, uint32_t w, uint32_t h, uint16_t col16, uint16_t dep16) {
    const uint32_t c32 = (uint32_t)col16 | ((uint32_t)col16 << 16);
    const uint32_t d32 = (uint32_t)dep16 | ((uint32_t)dep16 << 16);
    reg_w(v, 0x114u, 0u);
    for (uint32_t y = 0u; y < h; ++y)
        for (uint32_t x = 0u; x < w; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, c32);
    reg_w(v, 0x114u, 15u | (2u << 6));
    for (uint32_t y = 0u; y < h; ++y)
        for (uint32_t x = 0u; x < w; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, d32);
    reg_w(v, 0x114u, 0u);
}

static void clear_rect_y(Voodoo2State *v, uint32_t y0, uint32_t w, uint32_t h, uint16_t col16, uint16_t dep16) {
    const uint32_t c32 = (uint32_t)col16 | ((uint32_t)col16 << 16);
    const uint32_t d32 = (uint32_t)dep16 | ((uint32_t)dep16 << 16);
    reg_w(v, 0x114u, 0u);
    for (uint32_t y = y0; y < y0 + h; ++y)
        for (uint32_t x = 0u; x < w; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, c32);
    reg_w(v, 0x114u, 15u | (2u << 6));
    for (uint32_t y = y0; y < y0 + h; ++y)
        for (uint32_t x = 0u; x < w; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, d32);
    reg_w(v, 0x114u, 0u);
}
static void snap_rect_y(Voodoo2State *v, uint32_t y0, uint32_t w, uint32_t h, uint16_t *col, uint16_t *dep) {
    reg_w(v, 0x114u, 0u);
    for (uint32_t r = 0u; r < h; ++r)
        for (uint32_t x = 0u; x < w; ++x)
            col[r * w + x] = lfb_r16(v, x, y0 + r);
    reg_w(v, 0x114u, 15u | (2u << 6));
    for (uint32_t r = 0u; r < h; ++r)
        for (uint32_t x = 0u; x < w; ++x)
            dep[r * w + x] = lfb_r16(v, x, y0 + r);
    reg_w(v, 0x114u, 0u);
}

int main(void)
{
    Voodoo2State *v = voodoo2_init((PCIBus *)&g_pci_dev, 12u);
    if (!v || !g_pci_dev.cb) { fprintf(stderr, "FAIL: voodoo2_init\n"); return 1; }
    g_pci_dev.cb(g_pci_dev.opaque, 0u, BAR, true);
    /* Enable initEnable (PCI config 0x40 = 1) just like native/tests/voodoo2.S! */
    g_pci_dev.cfg[0x40] = 1u;
    if (g_pci_dev.cfg_cb) g_pci_dev.cfg_cb(g_pci_dev.cfg_opaque, 0x40u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);

    /* Configure 640x480 RGB565 front buffer (exact sequence from native/tests/voodoo2.S) */
    reg_w(v, 0x214u, 10u << 4);                   /* fbiInit1: 640 px/line */
    reg_w(v, 0x218u, 150u << 11);                 /* fbiInit2: 150 4KiB pages/buffer */
    reg_w(v, 0x20Cu, 639u | (480u << 16));        /* videoDimensions: 640x480 */
    reg_w(v, 0x210u, 0x1c12u);                    /* fbiInit0: reset rasterizer */
    reg_w(v, 0x210u, 0x1c11u);                    /* fbiInit0: enable output */
    reg_w(v, 0x118u, 640u);                       /* clipLeftRight: 0..640 */
    reg_w(v, 0x11Cu, 480u);                       /* clipLowYHighY: 0..480 */
    reg_w(v, 0x114u, 0x00000000u);                /* lfbMode: RGB565, write/read buffer 0 */
    reg_w(v, 0x110u, (1u << 9));                  /* fbzMode: RGB_WRITE | DRAW_BUFFER=0 (front) */

    /* TEST 1: Affine RGB565 TMU0 decal triangle covering (0,0)-(64,0)-(0,64)
     * Configure tLOD, texBaseAddr, and textureMode BEFORE uploading 16-bit RGB565 texels (just like Glide!) */
    tmu0_w(v, 0x304u, 0u); /* SST_tLOD: lodmin=0, lodmax=0, aspect=0 (256x256) */
    tmu0_w(v, 0x30Cu, 0u); /* SST_texBaseAddr = 0 */
    /* SST_textureMode: format=0xA (RGB565 << 8) | tc_zero_other (1<<12) | TCLAMPS (1<<6) | TCLAMPT (1<<7) */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    /* SST_fbzColorPath: FBZCP_TEXTURE_ENABLED (1<<27) | CC_REVERSE_BLEND (1<<13) | CC_RGBSELECT=1 (texture decal) */
    reg_w(v, 0x104u, (1u << 27) | 1u);

    /* Upload asymmetric 256x256 RGB565 texture (4 quadrants: RED, GREEN, BLUE, YELLOW) to TMU0 MMIO */
    for (uint32_t ty = 0u; ty < 256u; ++ty) {
        for (uint32_t tx = 0u; tx < 256u; tx += 2u) {
            const uint16_t c = (ty < 128u) ? ((tx < 128u) ? 0xF800u : 0x07E0u)
                                           : ((tx < 128u) ? 0x001Fu : 0xFFE0u);
            const uint32_t packed = (uint32_t)c | ((uint32_t)c << 16);
            voodoo2_write(v, BAR + 0x800000u + (ty << 9) + (tx << 1), 4u, packed);
        }
    }

    /* Clear 64x64 region of LFB to 0x0000 */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);

    reg_w(v, 0x008u, 0u);          reg_w(v, 0x00Cu, 0u);          /* A = (0, 0) */
    reg_w(v, 0x010u, 64u << 4);    reg_w(v, 0x014u, 0u);          /* B = (64, 0) */
    reg_w(v, 0x018u, 0u);          reg_w(v, 0x01Cu, 64u << 4);    /* C = (0, 64) */
    /* startS=0 (0x34), startT=0 (0x38), dSdX=4.0 (0x54), dTdX=0 (0x58), dSdY=0 (0x74), dTdY=4.0 (0x78) */
    tmu0_w(v, 0x034u, 0u);         tmu0_w(v, 0x038u, 0u);
    tmu0_w(v, 0x054u, 4u << 18);   tmu0_w(v, 0x058u, 0u);
    tmu0_w(v, 0x074u, 0u);         tmu0_w(v, 0x078u, 4u << 18);
    reg_w(v, 0x080u, 0u); /* SST_triangleCMD! */

    const uint16_t px_tl = lfb_r16(v, 4u, 4u);
    const uint16_t px_tr = lfb_r16(v, 48u, 4u);
    const uint16_t px_bl = lfb_r16(v, 4u, 48u);
    if (g_e2e_calls != 1u || g_e2e_tex_calls != 1u || g_last_tex_w != 256u || g_last_tex_h != 256u ||
        px_tl != 0xF800u || px_tr != 0x07E0u || px_bl != 0x001Fu) {
        fprintf(stderr, "FAIL Test1: calls=%u tex_calls=%u wh=%ux%u tl=%04x tr=%04x bl=%04x\n",
                g_e2e_calls, g_e2e_tex_calls, g_last_tex_w, g_last_tex_h, px_tl, px_tr, px_bl);
        return 2;
    }

    /* Same textured draw on both routes. Compare always, W-buffer on. */
    {
        const unsigned saved_calls = g_e2e_calls, saved_tex = g_e2e_tex_calls;
        reg_w(v, 0x110u, (1u << 9) | (1u << 3) | (1u << 4) | (7u << 5));
        reg_w(v, 0x03Cu, 1u << 29);
        reg_w(v, 0x05Cu, 0);
        reg_w(v, 0x07Cu, 0);
        reg_w(v, 0x080u, 0);
        if (g_e2e_calls != saved_calls + 1u) { fprintf(stderr, "constant W baseline failed\n"); return 101; }
        voodoo2_set_textured_w_workaround(v, true);
        voodoo2_write(v, BAR + 0x400000u + 4u * 2048u + 8u, 4u, 0);
        reg_w(v, 0x080u, 0);
        if (g_e2e_calls != saved_calls + 1u || lfb_r16(v, 4u, 4u) != px_tl) {
            fprintf(stderr, "constant W fallback failed\n"); return 102;
        }
        reg_w(v, 0x05Cu, 1u << 18);
        reg_w(v, 0x080u, 0);
        if (g_e2e_calls != saved_calls + 2u) { fprintf(stderr, "varying W lost acceleration\n"); return 103; }
        reg_w(v, 0x05Cu, 0);
        reg_w(v, 0x03Cu, 0);
        reg_w(v, 0x110u, 1u << 9);
        voodoo2_set_textured_w_workaround(v, false);
        g_e2e_calls = saved_calls;
        g_e2e_tex_calls = saved_tex;
    }

    /* TEST 2: Perspective-corrected (TEXTUREMODE_TPERSP_ST) + TEX_ARGB1555 (0x0B)
     * Upload ARGB1555: (0,0)=0xFC00 (A=1,R=31->0xF800), (1,0)=0x83E0 (A=1,G=31->0x07E0), (0,1)=0x801F (B=31->0x001F) */
    for (uint32_t ty = 0u; ty < 256u; ++ty) {
        for (uint32_t tx = 0u; tx < 256u; tx += 2u) {
            const uint16_t c = (ty < 128u) ? ((tx < 128u) ? 0xFC00u : 0x83E0u)
                                           : ((tx < 128u) ? 0x801Fu : 0xFFE0u);
            voodoo2_write(v, BAR + 0x800000u + (ty << 9) + (tx << 1), 4u, (uint32_t)c | ((uint32_t)c << 16));
        }
    }
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);

    tmu0_w(v, 0x300u, (0x0Bu << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7) | 1u); /* ARGB1555 + TPERSP_ST */
    tmu0_w(v, 0x03Cu, 1u << 30); /* SST_startW = 1.0 (in 2.30 fixed point, shifted << 2 = 2^32!) */
    tmu0_w(v, 0x05Cu, 0u);       /* SST_dWdX = 0 */
    tmu0_w(v, 0x07Cu, 0u);       /* SST_dWdY = 0 */
    reg_w(v, 0x080u, 0u);

    const uint16_t p2_tl = lfb_r16(v, 4u, 4u);
    const uint16_t p2_tr = lfb_r16(v, 48u, 4u);
    const uint16_t p2_bl = lfb_r16(v, 4u, 48u);
    if (g_e2e_calls != 2u || g_e2e_tex_calls != 2u || (g_last_tex_flags & WGPU_TEXTURE_ARGB1555) == 0u ||
        p2_tl != 0xF800u || p2_tr != 0x07E0u || p2_bl != 0x001Fu) {
        fprintf(stderr, "FAIL Test2: calls=%u flags=%x tl=%04x tr=%04x bl=%04x\n",
                g_e2e_calls, g_last_tex_flags, p2_tl, p2_tr, p2_bl);
        return 3;
    }

    /* TEST 3 (NEGATIVE FAIL-CLOSED): Reserved format=7, Y-origin flip (1<<17), LOD_SPLIT, and missing CC_REVERSE_BLEND MUST NOT offload! */
    tmu0_w(v, 0x300u, (0x07u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* reserved format 7 */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 2u) { fprintf(stderr, "FAIL Test3a: reserved format 7 was offloaded!\n"); return 4; }

    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    reg_w(v, 0x104u, (1u << 27) | (1u << 16) | 1u); /* fbzColorPath: CC_INVERT (unsupported -> fail-closed!) */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 2u) { fprintf(stderr, "FAIL Test3b: CC_INVERT was offloaded!\n"); return 5; }
    reg_w(v, 0x104u, (1u << 27) | 1u); /* restore fbzColorPath */

    /* TEST 3c (NEGATIVE FAIL-CLOSED): fbzColorPath without CC_REVERSE_BLEND (mselect=0 -> black) MUST NOT offload! */
    reg_w(v, 0x108u, 0u); /* fog off */
    reg_w(v, 0x104u, (1u << 27) | (1u << 13) | 1u); /* cc_mselect=0 + CC_REVERSE_BLEND -> tex*0 = BLACK */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 2u) { fprintf(stderr, "FAIL Test3c: missing CC_REVERSE_BLEND was offloaded!\n"); return 6; }

    /* TEST 3d (NEGATIVE FAIL-CLOSED): Unsupported tLOD bit 23 MUST NOT offload! */
    reg_w(v, 0x104u, (1u << 27) | 1u);
    tmu0_w(v, 0x304u, (1u << 23)); /* SST_tLOD: unsupported bit 23 */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 2u) { fprintf(stderr, "FAIL Test3d: unsupported tLOD bit 23 was offloaded!\n"); return 7; }

    /* TEST 4 (P86): Paletted 8-bit TEX_PAL8 (0x05) at single-LOD 64x64 (tLOD lodmin=2, lodmax=2)!
     * Program real Voodoo2 TMU0 palette via SST_nccTable0_I0 (0x334 even) & SST_nccTable0_I1 (0x338 odd):
     *   idx 1 = RED (0xFF0000), idx 2 = GREEN (0x00FF00), idx 3 = BLUE (0x0000FF) */
    tmu0_w(v, 0x338u, (1u << 31) | (0u << 24) | 0xFF0000u); /* idx 1: RED */
    tmu0_w(v, 0x334u, (1u << 31) | (1u << 24) | 0x00FF00u); /* idx 2: GREEN */
    tmu0_w(v, 0x338u, (1u << 31) | (1u << 24) | 0x0000FFu); /* idx 3: BLUE */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); /* SST_tLOD: lodmin=2, lodmax=2 -> 64x64 */
    tmu0_w(v, 0x30Cu, 0u); /* SST_texBaseAddr = 0 */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_PAL8 */
    /* Upload 64x64 8-bit palette indices to LOD2 (BAR + 0x800000 + (2 << 17) + (ty << 9) + tx) */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 4u) {
            const uint8_t idx = (ty < 32u) ? ((tx < 32u) ? 1u : 2u) : 3u;
            const uint32_t packed = (uint32_t)idx | ((uint32_t)idx << 8) | ((uint32_t)idx << 16) | ((uint32_t)idx << 24);
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, packed);
        }
    }
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p4_tl = lfb_r16(v, 4u, 4u);
    const uint16_t p4_tr = lfb_r16(v, 48u, 4u);
    const uint16_t p4_bl = lfb_r16(v, 4u, 48u);
    if (g_e2e_calls != 3u || g_last_tex_w != 64u || g_last_tex_h != 64u ||
        p4_tl != 0xF800u || p4_tr != 0x07E0u || p4_bl != 0x001Fu) {
        fprintf(stderr, "FAIL Test4 (TEX_PAL8 64x64): calls=%u wh=%ux%u tl=%04x tr=%04x bl=%04x\n",
                g_e2e_calls, g_last_tex_w, g_last_tex_h, p4_tl, p4_tr, p4_bl);
        return 8;
    }

    /* TEST 5 (P86): Multi-LOD mipmap selection (tLOD lodmin=0, lodmax=2) with distinct LOD0 (BLUE) vs LOD2 (RED/GREEN/BLUE)!
     * With dSdX=4.0, dTdY=4.0 (4 texels/px -> log2(4)=2), driver MUST select LOD2 (64x64), NOT LOD0 (256x256)! */
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8)); /* SST_tLOD: lodmin=0, lodmax=2 */
    /* Fill LOD0 (256x256) with index 3 (BLUE) so selecting LOD0 would fail tl/tr checks! */
    for (uint32_t ty = 0u; ty < 256u; ++ty)
        for (uint32_t tx = 0u; tx < 256u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (ty << 9) + (tx << 1), 4u, 0x03030303u);
    /* Fill LOD2 (64x64) with RED/GREEN/BLUE quadrants */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 4u) {
            const uint8_t idx = (ty < 32u) ? ((tx < 32u) ? 1u : 2u) : 3u;
            const uint32_t packed = (uint32_t)idx | ((uint32_t)idx << 8) | ((uint32_t)idx << 16) | ((uint32_t)idx << 24);
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, packed);
        }
    }
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p5_tl = lfb_r16(v, 4u, 4u);
    const uint16_t p5_tr = lfb_r16(v, 48u, 4u);
    const uint16_t p5_bl = lfb_r16(v, 4u, 48u);
    if (g_e2e_calls != 4u || g_last_tex_w != 64u || g_last_tex_h != 64u ||
        p5_tl != 0xF800u || p5_tr != 0x07E0u || p5_bl != 0x001Fu) {
        fprintf(stderr, "FAIL Test5 (mipmap LOD0..2 -> LOD2): calls=%u wh=%ux%u tl=%04x tr=%04x bl=%04x\n",
                g_e2e_calls, g_last_tex_w, g_last_tex_h, p5_tl, p5_tr, p5_bl);
        return 9;
    }

    /* TEST 6a (P87): Alpha-test cutout with TEX_ARGB1555 (A=1 RED left, A=0 transparent GREEN right) over BLUE LFB! */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); /* 64x64 LOD2 */
    tmu0_w(v, 0x30Cu, 0u);
    tmu0_w(v, 0x300u, (0x0Bu << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_ARGB1555 */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            const uint16_t c = (tx < 32u) ? 0xFC00u : 0x03E0u; /* A=1 RED vs A=0 transparent GREEN */
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, (uint32_t)c | ((uint32_t)c << 16));
        }
    }
    /* Pre-fill LFB with BLUE (0x001F) */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    /* fbzColorPath: texture enabled | CC_REVERSE_BLEND | CC_RGBSELECT=1 | CC_ASELECT=1 (1<<2) */
    reg_w(v, 0x104u, (1u << 27) | (1u << 2) | 1u);
    /* alphaMode: ALPHA_TEST (1) | GREATERTHAN (4<<1) | ref=128 (128<<24) */
    reg_w(v, 0x10Cu, 1u | (4u << 1) | (128u << 24));
    reg_w(v, 0x080u, 0u);
    const uint16_t p6a_opaque = lfb_r16(v, 4u, 4u);
    const uint16_t p6a_cutout = lfb_r16(v, 48u, 4u);
    if (g_e2e_calls != 5u || (g_last_tex_flags & WGPU_TEXTURE_SAMPLE_ALPHA) == 0u ||
        p6a_opaque != 0xF800u || p6a_cutout != 0x001Fu) {
        fprintf(stderr, "FAIL Test6a (ARGB1555 alpha-test): calls=%u flags=%x opq=%04x cut=%04x\n",
                g_e2e_calls, g_last_tex_flags, p6a_opaque, p6a_cutout);
        return 10;
    }

    /* TEST 6b (P87): Texture alpha-blend with TEX_APAL88 (0x0E, A=0x80 + palette idx 1 RED) over BLUE (0x001F)! */
    tmu0_w(v, 0x300u, (0x0Eu << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_APAL88 */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            const uint16_t c = (0x80u << 8) | 1u; /* A=0x80 (~50%), palette idx 1 (RED) */
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, (uint32_t)c | ((uint32_t)c << 16));
        }
    }
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    /* alphaMode: ALPHA_BLEND (1<<4) | SRC_ALPHA (1<<8) | OMSRC_ALPHA (5<<12) */
    reg_w(v, 0x10Cu, (1u << 4) | (1u << 8) | (5u << 12));
    reg_w(v, 0x080u, 0u);
    const uint16_t p6b = lfb_r16(v, 4u, 4u);
    const uint32_t p6b_r = (p6b >> 11) & 0x1Fu;
    const uint32_t p6b_b = p6b & 0x1Fu;
    if (g_e2e_calls != 6u || (g_last_tex_flags & (WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_BLEND_ALPHA)) != (WGPU_TEXTURE_ARGB4444 | WGPU_TEXTURE_BLEND_ALPHA) ||
        p6b_r < 8u || p6b_r > 24u || p6b_b < 8u || p6b_b > 24u) {
        fprintf(stderr, "FAIL Test6b (TEX_APAL88 alpha-blend): calls=%u flags=%x px=%04x r=%u b=%u\n",
                g_e2e_calls, g_last_tex_flags, p6b, p6b_r, p6b_b);
        return 11;
    }

    /* TEST 6c (NEGATIVE FAIL-CLOSED): Unsupported blend factor (SRC=DST_ALPHA=3, DST=OMDST_ALPHA=7) MUST NOT offload! */
    reg_w(v, 0x10Cu, (1u << 4) | (3u << 8) | (7u << 12));
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 6u) { fprintf(stderr, "FAIL Test6c: unsupported blend factor was offloaded!\n"); return 12; }

    /* TEST 7 (P88): Chromakey (FBZ_CHROMAKEY + SST_chromaKey=0x00FF00) on TEX_PAL8 64x64 over BLUE LFB!
     * Left half (idx 1 = RED) MUST draw 0xF800; right half (idx 2 = GREEN == chromaKey) MUST preserve BLUE 0x001F! */
    reg_w(v, 0x10Cu, 0u); /* alphaMode off */
    reg_w(v, 0x134u, 0x00FF00u); /* SST_chromaKey = GREEN */
    reg_w(v, 0x110u, (1u << 9) | (1u << 1)); /* fbzMode: RGB_WRITE | FBZ_CHROMAKEY */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); /* 64x64 LOD2 */
    tmu0_w(v, 0x30Cu, 0u);
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_PAL8 point-sampled */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 4u) {
            const uint8_t idx = (tx < 32u) ? 1u : 2u; /* RED left, GREEN (chromakey) right */
            const uint32_t packed = (uint32_t)idx | ((uint32_t)idx << 8) | ((uint32_t)idx << 16) | ((uint32_t)idx << 24);
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, packed);
        }
    }
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    reg_w(v, 0x080u, 0u);
    const uint16_t p7_keep = lfb_r16(v, 4u, 4u);
    const uint16_t p7_keyed = lfb_r16(v, 48u, 4u);
    if (g_e2e_calls != 7u || p7_keep != 0xF800u || p7_keyed != 0x001Fu) {
        fprintf(stderr, "FAIL Test7a (TEX_PAL8 chromakey): calls=%u keep=%04x keyed=%04x\n",
                g_e2e_calls, p7_keep, p7_keyed);
        return 13;
    }

    /* TEST 7b (NEGATIVE FAIL-CLOSED): Bilinear chromakey with key strictly inside S_nonkey bbox
     * (mid-grey 0x808080 between BLACK=0x000000 and WHITE=0xFFFFFF) MUST fail closed to 86Box CPU! */
    reg_w(v, 0x134u, 0x00808080u);
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7) | 0x06u); /* RGB565 bilinear */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, (tx < 32u) ? 0x00000000u : 0xFFFFFFFFu);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 7u) { fprintf(stderr, "FAIL Test7b: interior chromakey+bilinear was offloaded!\n"); return 14; }
    /* Repeat an interior key, then rewrite the same texture to remove
     * the key from its colour range. The very next draw must offload. */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 7u) return 141;
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0xf800f800u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 8u || lfb_r16(v, 4u, 4u) != 0xf800u) return 142;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 9u || lfb_r16(v, 4u, 4u) != 0xf800u) return 143;
    g_e2e_calls -= 2u; /* retain existing call numbering below */
    /* Restore TEX_PAL8 texture for Test 8a */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 4u) {
            const uint8_t idx = (tx < 32u) ? 1u : 2u;
            const uint32_t packed = (uint32_t)idx | ((uint32_t)idx << 8) | ((uint32_t)idx << 16) | ((uint32_t)idx << 24);
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, packed);
        }
    }

    /* TEST 8a (P90): Zero-fog FOG_ALPHA (startA=0, fogColor=WHITE) on textured TEX_PAL8 -> bit-exact offload! */
    reg_w(v, 0x110u, (1u << 9)); /* chromakey off */
    reg_w(v, 0x104u, (1u << 27) | 1u); /* decal */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_PAL8 point */
    reg_w(v, 0x12Cu, 0x00FFFFFFu); /* SST_fogColor = WHITE */
    reg_w(v, 0x030u, 0u);          /* SST_startA = 0 (zero fog) */
    reg_w(v, 0x108u, 0x01u | 0x08u); /* SST_fogMode: FOG_ENABLE | FOG_ALPHA */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 8u || lfb_r16(v, 4u, 4u) != 0xF800u) {
        fprintf(stderr, "FAIL Test8a (zero-fog): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 15;
    }

    /* TEST 8b (P90): 50% black fog (fogColor=0x000000, startA=128<<12) on textured RED -> darkened RED offload! */
    reg_w(v, 0x12Cu, 0x00000000u); /* SST_fogColor = BLACK */
    reg_w(v, 0x030u, 128u << 12);  /* SST_startA = 128 (50% fog) */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p8b = lfb_r16(v, 4u, 4u);
    const uint32_t p8b_r = (p8b >> 11) & 0x1Fu;
    if (g_e2e_calls != 9u || p8b_r < 12u || p8b_r > 19u || (p8b & 0x07FFu) != 0u) {
        fprintf(stderr, "FAIL Test8b (50%% black fog): calls=%u px=%04x r=%u\n", g_e2e_calls, p8b, p8b_r);
        return 16;
    }

    /* TEST 8c (NEGATIVE FAIL-CLOSED): FOG_CONSTANT + textured ALPHA_TEST conflict MUST fail closed! */
    reg_w(v, 0x12Cu, 0x0000FF00u);
    reg_w(v, 0x108u, 0x01u | 0x20u); /* FOG_ENABLE | FOG_CONSTANT */
    reg_w(v, 0x10Cu, 1u | (4u << 1) | (128u << 24)); /* ALPHA_TEST */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 9u) { fprintf(stderr, "FAIL Test8c: FOG_CONSTANT+ALPHA_TEST was offloaded!\n"); return 17; }
    reg_w(v, 0x10Cu, 0u);

    /* TEST 9a (P91): Lightmap multiply blend (SRC=DST_COLOR=2, DST=ZERO=0) over WHITE (0xFFFF) LFB!
     * Blending 50% gray TEX_I8 (0x80) with multiply over WHITE must yield ~50% gray! */
    reg_w(v, 0x108u, 0u); /* fog off */
    reg_w(v, 0x10Cu, (1u << 4) | (2u << 8) | (0u << 12)); /* BLEND | SRC=DST_COLOR | DST=ZERO */
    tmu0_w(v, 0x300u, (0x03u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_I8 */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x80808080u);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0xFFFFFFFFu);
    reg_w(v, 0x080u, 0u);
    const uint16_t p9a = lfb_r16(v, 4u, 4u);
    const uint32_t p9a_r = (p9a >> 11) & 0x1Fu;
    if (g_e2e_calls != 10u || p9a_r < 12u || p9a_r > 19u) {
        fprintf(stderr, "FAIL Test9a (multiply blend): calls=%u px=%04x r=%u\n", g_e2e_calls, p9a, p9a_r);
        return 18;
    }

    /* TEST 9b (P91): 2-pass TMU0 * TMU1 dual-texturing (Quake II / Half-Life lightmap)!
     * TMU0 = bright RED (TEX_PAL8 idx 1), TMU1 (CHIP_TREX1 = 0x1000) = 50% gray TEX_I8 (0x80).
     * Result must be ~50% RED via 2 GPU submits (calls 10 -> 12)! */
    reg_w(v, 0x10Cu, 0u); /* alphaMode off */
    /* TMU0: TEX_PAL8, tc_zero_other=0, tc_mselect=1 (1<<14 -> TMU1 * TMU0) */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 14) | (1u << 17) | (1u << 6) | (1u << 7));
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x01010101u);
    /* TMU1 registers at BAR + 0x1000 (CHIP_TREX1 = 0x4 << 10) and TMU1 tex_mem at BAR + 0xA00000 */
    voodoo2_write(v, BAR + 0x1000u + 0x304u, 4u, (2u << 2) | (2u << 8)); /* LOD2 64x64 */
    voodoo2_write(v, BAR + 0x1000u + 0x30Cu, 4u, 0u);
    voodoo2_write(v, BAR + 0x1000u + 0x300u, 4u, (0x03u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_I8 */
    voodoo2_write(v, BAR + 0x1000u + 0x034u, 4u, 0u);
    voodoo2_write(v, BAR + 0x1000u + 0x038u, 4u, 0u);
    voodoo2_write(v, BAR + 0x1000u + 0x054u, 4u, 4u << 18);
    voodoo2_write(v, BAR + 0x1000u + 0x058u, 4u, 0u);
    voodoo2_write(v, BAR + 0x1000u + 0x074u, 4u, 0u);
    voodoo2_write(v, BAR + 0x1000u + 0x078u, 4u, 4u << 18);
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x80808080u);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p9b = lfb_r16(v, 4u, 4u);
    const uint32_t p9b_r = (p9b >> 11) & 0x1Fu;
    if (g_e2e_calls != 12u || p9b_r < 12u || p9b_r > 19u || (p9b & 0x07FFu) != 0u) {
        fprintf(stderr, "FAIL Test9b (TMU0*TMU1 dual-texture): calls=%u px=%04x r=%u\n", g_e2e_calls, p9b, p9b_r);
        return 19;
    }

    /* TEST 9c (NEGATIVE FAIL-CLOSED): Unsupported TMU1 combiner (tc_add_clocal=1<<18) MUST NOT offload! */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 14) | (1u << 18) | (1u << 6) | (1u << 7));
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 12u) { fprintf(stderr, "FAIL Test9c: unsupported TMU1 combiner was offloaded!\n"); return 20; }

    /* TEST 10a (P98a): Hardware clip rectangle (FBZ_CLIPPING=1, clip [16..48, 16..48]) NOW offloads via exact
     * 2D Sutherland-Hodgman polygon clipping! Preserves outside (4,4)==0 and draws inside (20,20)==0xF800 on GPU! */
    reg_w(v, 0x104u, 0x4100u); /* untextured interpolated RGB (same as native/tests/voodoo2.S) */
    reg_w(v, 0x020u, 255u << 12); reg_w(v, 0x024u, 0u); reg_w(v, 0x028u, 0u); /* RED */
    reg_w(v, 0x118u, (16u << 16) | 48u); /* clipLeftRight: 16..48 */
    reg_w(v, 0x11Cu, (16u << 16) | 48u); /* clipLowYHighY: 16..48 */
    reg_w(v, 0x110u, (1u << 9) | 1u);    /* fbzMode: RGB_WRITE | FBZ_CLIPPING */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 13u || lfb_r16(v, 4u, 4u) != 0u || lfb_r16(v, 20u, 20u) != 0xF800u) {
        fprintf(stderr, "FAIL Test10a (2D clipped offload): calls=%u out=%04x in=%04x\n",
                g_e2e_calls, lfb_r16(v, 4u, 4u), lfb_r16(v, 20u, 20u));
        return 21;
    }
    /* Red untextured C_OTHER cannot match green, but must still be
     * rejected for red. Keep the existing clipping window. */
    unsigned before_key = g_e2e_calls;
    reg_w(v, 0x110u, (1u << 9) | 3u);
    reg_w(v, 0x134u, 0x00ff00u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls == before_key || lfb_r16(v, 20u, 20u) != 0xf800u) return 144;
    before_key = g_e2e_calls;
    reg_w(v, 0x134u, 0xff0000u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != before_key) return 145;
    reg_w(v, 0x110u, (1u << 9) | 1u);
    g_e2e_calls = 12u; /* keep downstream call-count checkpoints aligned */
    reg_w(v, 0x118u, 640u); reg_w(v, 0x11Cu, 480u); /* restore full clip */
    reg_w(v, 0x104u, (1u << 27) | 1u); /* restore texture decal */

    /* TEST 10b (P92): TMU0 * TMU1 with read-only depth (DEPTH_EN=1, DEPTH_WR=0, LESS)!
     * Clear Z16 to 0x8000 via fastfillCMD (0x124), then stamp nearer Z=0x1000 at (8,4) with BLUE color! */
    reg_w(v, 0x148u, 0x0000FFu); /* SST_color1 = BLUE (0x001F) */
    reg_w(v, 0x130u, 0x8000u);   /* SST_zaColor = 0x8000 */
    reg_w(v, 0x110u, (1u << 9) | (1u << 10)); /* front buffer, RGB_WRITE | DEPTH_WRITE */
    reg_w(v, 0x124u, 0u);        /* SST_fastfillCMD: fill full screen BLUE + Z=0x8000 */
    reg_w(v, 0x118u, (8u << 16) | 9u); reg_w(v, 0x11Cu, (4u << 16) | 5u); /* clip to (8,4) */
    reg_w(v, 0x130u, 0x1000u);   /* nearer Z=0x1000 at (8,4) */
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | 1u); /* RGB_WRITE | DEPTH_WRITE | FBZ_CLIPPING */
    reg_w(v, 0x124u, 0u);        /* fastfill (8,4) with Z=0x1000 */
    reg_w(v, 0x118u, 640u); reg_w(v, 0x11Cu, 480u); /* restore full clip */
    reg_w(v, 0x02Cu, 0x4000u << 12); /* SST_startZ = 0x4000 */
    /* fbzMode: RGB_WRITE(1<<9) | DEPTH_EN(1<<4) | LESS(1<<5), DEPTH_WR=0! */
    reg_w(v, 0x110u, (1u << 9) | (1u << 4) | (1u << 5));
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 14) | (1u << 17) | (1u << 6) | (1u << 7)); /* TMU0 * TMU1 */
    reg_w(v, 0x080u, 0u);
    const uint16_t p10_vis = lfb_r16(v, 4u, 4u);
    const uint16_t p10_occ = lfb_r16(v, 8u, 4u);
    const uint32_t p10_r = (p10_vis >> 11) & 0x1Fu;
    if (g_e2e_calls != 14u || p10_r < 12u || p10_r > 19u || (p10_vis & 0x07FFu) != 0u || p10_occ != 0x001Fu) {
        fprintf(stderr, "FAIL Test10b (TMU0*TMU1 RO-depth): calls=%u vis=%04x occ=%04x\n",
                g_e2e_calls, p10_vis, p10_occ);
        return 22;
    }

    /* TEST 11a (P93): 2-pass TMU0 + TMU1 additive detail/glow combiner (tc_add_clocal=1, tc_rev=1, tc_mselect=0)!
     * TMU0 = 50% RED (idx 4 = 0x800000), TMU1 = 50% BLUE (TEX_PAL8 idx 3 = 0x000080) -> R & B both ~50%! */
    reg_w(v, 0x110u, (1u << 9)); /* depth off */
    tmu0_w(v, 0x334u, (1u << 31) | (2u << 24) | 0x800000u); /* TMU0 idx 4 = 50% RED */
    voodoo2_write(v, BAR + 0x1000u + 0x338u, 4u, (1u << 31) | (1u << 24) | 0x000080u); /* TMU1 idx 3 = 50% BLUE */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0 + TMU1 add */
    voodoo2_write(v, BAR + 0x1000u + 0x300u, 4u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 TEX_PAL8 */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u) {
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x04040404u);
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x03030303u);
        }
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p11a = lfb_r16(v, 4u, 4u);
    const uint32_t p11a_r = (p11a >> 11) & 0x1Fu, p11a_b = p11a & 0x1Fu;
    if (g_e2e_calls != 16u || p11a_r < 12u || p11a_r > 19u || p11a_b < 12u || p11a_b > 19u) {
        fprintf(stderr, "FAIL Test11a (TMU0+TMU1 add): calls=%u px=%04x r=%u b=%u\n",
                g_e2e_calls, p11a, p11a_r, p11a_b);
        return 23;
    }

    /* TEST 11b (P93): FOG_CONSTANT (0x20) on untextured RED triangle + GREEN fogColor -> YELLOW (0xFFE0)! */
    reg_w(v, 0x104u, (1u << 14)); /* untextured, CC_ADD_CLOCAL (iterated RGB) */
    reg_w(v, 0x020u, 255u << 12); reg_w(v, 0x024u, 0u); reg_w(v, 0x028u, 0u); /* startR=255, G=0, B=0 */
    reg_w(v, 0x12Cu, 0x0000FF00u); /* SST_fogColor = GREEN */
    reg_w(v, 0x108u, 0x01u | 0x20u); /* FOG_ENABLE | FOG_CONSTANT */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 17u || lfb_r16(v, 4u, 4u) != 0xFFE0u) {
        fprintf(stderr, "FAIL Test11b (FOG_CONSTANT): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 24;
    }

    /* TEST 12a (P94): Full FOG_W table fog (50% WHITE fog over textured RED) via 2-pass tex*(1-f) + fogColor*f!
     * Program fogTable[0..63] = 128 (dfog=0, fog=128) via SST_fogTable00 (0x160..0x1DC), fogColor = WHITE! */
    for (uint32_t fi = 0u; fi < 32u; ++fi)
        reg_w(v, 0x160u + fi * 4u, (128u << 8) | (128u << 24));
    reg_w(v, 0x104u, (1u << 27) | 1u); /* texture decal */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_PAL8 (idx 1 = RED) */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x01010101u);
    reg_w(v, 0x03Cu, 0x00100000u); /* SST_startW (FBI) */
    reg_w(v, 0x05Cu, 0u); reg_w(v, 0x07Cu, 0u); /* dWdX=0, dWdY=0 */
    reg_w(v, 0x12Cu, 0x00FFFFFFu); /* SST_fogColor = WHITE */
    reg_w(v, 0x108u, 0x01u);       /* SST_fogMode: FOG_ENABLE | FOG_W (table fog!) */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p12a = lfb_r16(v, 4u, 4u);
    const uint32_t p12a_r = (p12a >> 11) & 0x1Fu, p12a_g = (p12a >> 5) & 0x3Fu, p12a_b = p12a & 0x1Fu;
    /* RED*(0.5) + WHITE*(0.5) -> R~31, G~32, B~16 (fails if Pass 2 additive fog missing -> G==0, B==0!) */
    if (g_e2e_calls != 19u || p12a_r < 27u || p12a_g < 24u || p12a_g > 40u || p12a_b < 12u || p12a_b > 20u) {
        fprintf(stderr, "FAIL Test12a (FOG_W 50%% WHITE): calls=%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, p12a, p12a_r, p12a_g, p12a_b);
        return 25;
    }

    /* TEST 12b (P94/P201 NEGATIVE): Pathological oscillating step-function fogTable spanning many segments
     * (unsplitable even at depth 2) MUST fail closed to 86Box CPU! */
    for (uint32_t fi = 0u; fi < 32u; ++fi)
        reg_w(v, 0x160u + fi * 4u, 0xFF000000u); /* alternating 0x00 and 0xFF every single bucket! */
    reg_w(v, 0x03Cu, 0x40000000u); /* startW large -> low w_depth idx */
    reg_w(v, 0x05Cu, (uint32_t)-0x00F00000); /* steep dWdX -> spans many fogTable segments */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 19u) { fprintf(stderr, "FAIL Test12b: pathological oscillating FOG_W was offloaded!\n"); return 26; }
    for (uint32_t fi = 0u; fi < 32u; ++fi)
        reg_w(v, 0x160u + fi * 4u, 0x80008000u); /* restore 50% constant fogTable for subsequent tests */
    reg_w(v, 0x05Cu, 0u); reg_w(v, 0x108u, 0u); /* fog off */

    /* TEST 13a (P95): TMU1 alpha-blend overlay lerp(TMU0=RED, TMU1=50% BLUE TEX_APAL88, a_TMU1)!
     * tc_zero_other=0, tc_sub=1 (1<<13), tc_mselect=5 (5<<14), tc_add_clocal=1 (1<<18) -> R~16, B~16! */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 13) | (2u << 14) | (1u << 17) | (1u << 18) | (1u << 6) | (1u << 7));
    voodoo2_write(v, BAR + 0x1000u + 0x338u, 4u, (1u << 31) | (1u << 24) | 0x0000FFu); /* TMU1 idx 3 = full BLUE */
    voodoo2_write(v, BAR + 0x1000u + 0x300u, 4u, (0x0Eu << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 TEX_APAL88 */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            const uint16_t c = (0x80u << 8) | 3u; /* A=0x80 (50%), idx 3 = BLUE */
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, (uint32_t)c | ((uint32_t)c << 16));
        }
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p13a = lfb_r16(v, 4u, 4u);
    const uint32_t p13a_r = (p13a >> 11) & 0x1Fu, p13a_b = p13a & 0x1Fu;
    if (g_e2e_calls != 21u || p13a_r < 12u || p13a_r > 19u || p13a_b < 12u || p13a_b > 19u) {
        fprintf(stderr, "FAIL Test13a (TMU1 alpha-blend): calls=%u px=%04x r=%u b=%u\n",
                g_e2e_calls, p13a, p13a_r, p13a_b);
        return 27;
    }

    /* TEST 13b (P95 NEGATIVE): TMU1 alpha-blend with opaque TEX_PAL8 on TMU1 (no alpha channel) MUST fail closed! */
    voodoo2_write(v, BAR + 0x1000u + 0x300u, 4u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* opaque PAL8 */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 21u) { fprintf(stderr, "FAIL Test13b: opaque TMU1 alpha-blend was offloaded!\n"); return 28; }

    /* TEST 14a (P96): TEX_A8I8 (0x0D) alpha-blended (A=0x80, I=0xFF) over BLUE (0x001F) -> R~16, G~32, B~31! */
    reg_w(v, 0x104u, (1u << 27) | (1u << 2) | 1u); /* decal + CC_ASELECT=1 (texture alpha) */
    reg_w(v, 0x10Cu, (1u << 4) | (1u << 8) | (5u << 12)); /* ALPHA_BLEND: SRC_ALPHA / 1-SRC_ALPHA */
    tmu0_w(v, 0x300u, (0x0Du << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_A8I8 (0x0D) */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x80FF80FFu);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu); /* BLUE bg */
    reg_w(v, 0x080u, 0u);
    const uint16_t p14a = lfb_r16(v, 4u, 4u);
    const uint32_t p14a_r = (p14a >> 11) & 0x1Fu, p14a_g = (p14a >> 5) & 0x3Fu, p14a_b = p14a & 0x1Fu;
    if (g_e2e_calls != 22u || p14a_r < 12u || p14a_r > 19u || p14a_g < 24u || p14a_g > 40u || p14a_b < 28u) {
        fprintf(stderr, "FAIL Test14a (TEX_A8I8 blend): calls=%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, p14a, p14a_r, p14a_g, p14a_b);
        return 29;
    }

    /* TEST 14b (P96): TEX_AI8 (0x04) alpha-test cutout (left 0xFF opaque white, right 0x0F transparent) over BLUE! */
    reg_w(v, 0x10Cu, 1u | (4u << 1) | (128u << 24)); /* ALPHA_TEST GREATER 128 */
    tmu0_w(v, 0x300u, (0x04u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_AI8 (0x04) */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u,
                          (tx < 32u) ? 0xFFFFFFFFu : 0x0F0F0F0Fu);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 23u || lfb_r16(v, 4u, 4u) != 0xFFFFu || lfb_r16(v, 48u, 4u) != 0x001Fu) {
        fprintf(stderr, "FAIL Test14b (TEX_AI8 alpha-test): calls=%u l=%04x r=%04x\n",
                g_e2e_calls, lfb_r16(v, 4u, 4u), lfb_r16(v, 48u, 4u));
        return 30;
    }

    /* TEST 14c (P96): FOG_ADD (0x02) black-attenuation with WHITE fogColor over RED texture -> 50% RED (1 pass)! */
    reg_w(v, 0x10Cu, 0u);
    reg_w(v, 0x104u, (1u << 27) | 1u);
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_PAL8 (idx 1 = RED) */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x01010101u);
    reg_w(v, 0x12Cu, 0x00FFFFFFu); /* WHITE fogColor ignored by FOG_ADD! */
    reg_w(v, 0x02Cu, 0u); reg_w(v, 0x030u, 128u << 12); /* startA = 128 */
    reg_w(v, 0x108u, 0x01u | 0x02u | 0x08u); /* FOG_ENABLE | FOG_ADD | FOG_ALPHA */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p14c = lfb_r16(v, 4u, 4u);
    const uint32_t p14c_r = (p14c >> 11) & 0x1Fu;
    if (g_e2e_calls != 24u || p14c_r < 12u || p14c_r > 19u || (p14c & 0x07FFu) != 0u) {
        fprintf(stderr, "FAIL Test14c (FOG_ADD): calls=%u px=%04x r=%u\n", g_e2e_calls, p14c, p14c_r);
        return 31;
    }

    /* TEST 14d (P96): FOG_CONSTANT (0x20) 2-pass on textured RED + GREEN fogColor -> YELLOW (0xFFE0)! */
    reg_w(v, 0x12Cu, 0x0000FF00u); /* GREEN */
    reg_w(v, 0x108u, 0x01u | 0x20u); /* FOG_ENABLE | FOG_CONSTANT */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 26u || lfb_r16(v, 4u, 4u) != 0xFFE0u) {
        fprintf(stderr, "FAIL Test14d (FOG_CONSTANT textured 2-pass): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 32;
    }

    /* TEST 14e (P96): FOG_MULT (0x04) fog-only (50% WHITE over RED texture -> 50% GRAY, 1 untextured pass)! */
    reg_w(v, 0x12Cu, 0x00FFFFFFu); /* WHITE */
    reg_w(v, 0x108u, 0x01u | 0x04u | 0x08u); /* FOG_ENABLE | FOG_MULT | FOG_ALPHA */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p14e = lfb_r16(v, 4u, 4u);
    const uint32_t p14e_r = (p14e >> 11) & 0x1Fu, p14e_g = (p14e >> 5) & 0x3Fu, p14e_b = p14e & 0x1Fu;
    if (g_e2e_calls != 27u || p14e_r < 12u || p14e_r > 19u || p14e_g < 24u || p14e_g > 40u || p14e_b < 12u || p14e_b > 19u) {
        fprintf(stderr, "FAIL Test14e (FOG_MULT): calls=%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, p14e, p14e_r, p14e_g, p14e_b);
        return 33;
    }

    /* TEST 15a (P97): Trilinear mipmap filtering (TEXTUREMODE_TRILINEAR = 1<<30) at dSdX=3.0 (LOD 1.5)!
     * Upload LOD1 (128x128) = RED (idx 1) and LOD2 (64x64) = BLUE (idx 3) in TEX_PAL8, lodmin=1, lodmax=2.
     * 50/50 trilinear blend of LOD1 (RED) and LOD2 (BLUE) MUST yield R~16, G==0, B~16 via 2 passes! */
    reg_w(v, 0x108u, 0u); /* fog off */
    tmu0_w(v, 0x304u, (1u << 2) | (2u << 8)); /* lodmin=1, lodmax=2 */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30)); /* TEX_PAL8 | TRILINEAR */
    for (uint32_t ty = 0u; ty < 128u; ++ty)
        for (uint32_t tx = 0u; tx < 128u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (1u << 17) + (ty << 9) + (tx << 1), 4u, 0x01010101u); /* LOD1 = RED */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x03030303u); /* LOD2 = BLUE */
    reg_w(v, 0x054u, 3u << 18); /* dSdX = 3.0 -> LOD 1.5! */
    reg_w(v, 0x078u, 3u << 18); /* dTdY = 3.0 */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p15a = lfb_r16(v, 4u, 4u);
    const uint32_t p15a_r = (p15a >> 11) & 0x1Fu, p15a_b = p15a & 0x1Fu;
    if (g_e2e_calls != 29u || p15a_r < 12u || p15a_r > 19u || (p15a & 0x07E0u) != 0u || p15a_b < 12u || p15a_b > 19u) {
        fprintf(stderr, "FAIL Test15a (trilinear LOD 1.5): calls=%u px=%04x r=%u b=%u\n",
                g_e2e_calls, p15a, p15a_r, p15a_b);
        return 34;
    }

    /* TEST 15b (P97 NEGATIVE): Trilinear + simultaneous ALPHA_BLEND conflict MUST fail closed to 86Box CPU! */
    reg_w(v, 0x10Cu, (1u << 4) | (4u << 8) | (4u << 12)); /* additive blend */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 29u) { fprintf(stderr, "FAIL Test15b: trilinear+blend was offloaded!\n"); return 35; }

    /* TEST 16a (P98a): Completely outside clip rect [100..120, 100..120] -> 0 GPU submits, 0 pixels drawn! */
    reg_w(v, 0x10Cu, 0u);
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_PAL8 non-trilinear */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); /* LOD2 64x64 */
    reg_w(v, 0x118u, (100u << 16) | 120u);
    reg_w(v, 0x11Cu, (100u << 16) | 120u);
    reg_w(v, 0x110u, (1u << 9) | 1u); /* RGB_WRITE | FBZ_CLIPPING */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 29u || lfb_r16(v, 4u, 4u) != 0u) {
        fprintf(stderr, "FAIL Test16a (off-clip cull): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 36;
    }
    reg_w(v, 0x118u, 640u); reg_w(v, 0x11Cu, 480u);
    reg_w(v, 0x110u, (1u << 9));

    /* TEST 16b (P98b): LOD_TMULTIBASEADDR (1<<24) with separate SST_texBaseAddr2 (0x314) = 0x40000 >> 3!
     * Upload GREEN (idx 2) at tex_mem + 0x40000, while LOD2 at base 0 has BLUE (idx 3) -> MUST sample GREEN! */
    tmu0_w(v, 0x314u, 0x40000u >> 3); /* SST_texBaseAddr2 = 0x40000 */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8) | (1u << 24)); /* lodmin=2, lodmax=2, LOD_TMULTIBASEADDR */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x02020202u); /* write via LOD2 */
    /* Wait: 86Box tex_mem write offset uses texBaseAddr2 for LOD2 when LOD_TMULTIBASEADDR is set! */
    reg_w(v, 0x054u, 4u << 18); reg_w(v, 0x078u, 4u << 18);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 30u || lfb_r16(v, 4u, 4u) != 0x07E0u) {
        fprintf(stderr, "FAIL Test16b (LOD_TMULTIBASEADDR): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 37;
    }

    /* TEST 16c (P98b): LOD_SPLIT | LOD_ODD (non-trilinear) offloads cleanly! */
    tmu0_w(v, 0x30Cu, 0u); tmu0_w(v, 0x310u, 0u); tmu0_w(v, 0x314u, 0u);
    tmu0_w(v, 0x304u, (1u << 2) | (1u << 8) | (1u << 19) | (1u << 18)); /* LOD1, LOD_SPLIT | LOD_ODD */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 31u) { fprintf(stderr, "FAIL Test16c (LOD_SPLIT|LOD_ODD): calls=%u\n", g_e2e_calls); return 38; }

    /* TEST 16d (P98b/P208 NEGATIVE): Unsupported tLOD bit 23 MUST fail closed to 86Box CPU! */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30)); /* TRILINEAR */
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 23)); /* unsupported tLOD bit 23 */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 31u) { fprintf(stderr, "FAIL Test16d: unsupported tLOD bit 23 was offloaded!\n"); return 39; }

    /* TEST 17a (P99a): 3-Pass TMU0*TMU1 + 50% GREEN FOG_W!
     * TMU0 = RED (1.0,0,0), TMU1 = 50% gray TEX_I8 -> (0.5,0,0), then 50% GREEN fog -> (0.25, 0.5, 0)! */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); /* LOD2 64x64 */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 14) | (1u << 17) | (1u << 6) | (1u << 7)); /* TMU0 * TMU1 */
    voodoo2_write(v, BAR + 0x1000u + 0x300u, 4u, (0x03u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 TEX_I8 */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u) {
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x01010101u); /* RED */
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x80808080u); /* 50% gray */
        }
    reg_w(v, 0x03Cu, 0x00100000u); reg_w(v, 0x05Cu, 0u); reg_w(v, 0x07Cu, 0u);
    reg_w(v, 0x12Cu, 0x0000FF00u); /* GREEN fogColor */
    reg_w(v, 0x108u, 0x01u);       /* FOG_ENABLE | FOG_W (table already 128 = 50%) */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p17a = lfb_r16(v, 4u, 4u);
    const uint32_t p17a_r = (p17a >> 11) & 0x1Fu, p17a_g = (p17a >> 5) & 0x3Fu, p17a_b = p17a & 0x1Fu;
    if (g_e2e_calls != 34u || p17a_r < 5u || p17a_r > 11u || p17a_g < 24u || p17a_g > 40u || p17a_b != 0u) {
        fprintf(stderr, "FAIL Test17a (3-pass TMU0*TMU1+FOG_W): calls=%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, p17a, p17a_r, p17a_g, p17a_b);
        return 40;
    }

    /* TEST 17b (P201 NEGATIVE): (TMU0+TMU1) modulated by varying vertex color AND varying FOG_ALPHA
     * (would require 2 independent multiply passes) MUST fail closed to 86Box CPU! */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0 + TMU1 */
    reg_w(v, 0x104u, (1u << 27) | 1u | (1u << 10) | (1u << 13)); /* modulated by iterated RGB */
    reg_w(v, 0x020u, 0u); reg_w(v, 0x040u, 4u << 12); /* startR=0, varying dRdX */
    reg_w(v, 0x030u, 0u); reg_w(v, 0x050u, 4u << 12); /* startA=0, varying dAdX */
    reg_w(v, 0x108u, 0x09u); /* FOG_ENABLE | FOG_ALPHA */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 34u) { fprintf(stderr, "FAIL Test17b: (TMU0+TMU1)*varying_C*varying_fog was offloaded!\n"); return 41; }
    reg_w(v, 0x040u, 0u); reg_w(v, 0x050u, 0u);
    reg_w(v, 0x104u, (1u << 27) | 1u); /* restore decal */
    reg_w(v, 0x108u, 0x01u); /* restore FOG_ENABLE | FOG_W */

    /* TEST 17c (P99b): 3-Pass TRILINEAR LOD 1.5 (LOD1=RED, LOD2=BLUE) + 50% GREEN FOG_W -> (0.25, 0.5, 0.25)! */
    tmu0_w(v, 0x304u, (1u << 2) | (2u << 8)); /* lodmin=1, lodmax=2 */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30)); /* TRILINEAR */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x03030303u); /* LOD2 = BLUE */
    reg_w(v, 0x054u, 3u << 18); reg_w(v, 0x078u, 3u << 18); /* dSdX=3.0 -> LOD 1.5 */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t p17c = lfb_r16(v, 4u, 4u);
    const uint32_t p17c_r = (p17c >> 11) & 0x1Fu, p17c_g = (p17c >> 5) & 0x3Fu, p17c_b = p17c & 0x1Fu;
    if (g_e2e_calls != 37u || p17c_r < 5u || p17c_r > 11u || p17c_g < 24u || p17c_g > 40u || p17c_b < 5u || p17c_b > 11u) {
        fprintf(stderr, "FAIL Test17c (3-pass TRILINEAR+FOG_W): calls=%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, p17c, p17c_r, p17c_g, p17c_b);
        return 42;
    }

    /* TEST 17d (P99c): Y-Origin Flip (fbzMode bit 17) draws RED at bottom (4, 475) and leaves top (4, 4) == 0! */
    reg_w(v, 0x108u, 0u); /* fog off */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8));
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TEX_PAL8 LOD2 = BLUE (0x001F) */
    reg_w(v, 0x110u, (1u << 9) | (1u << 17)); /* RGB_WRITE | FBZ_Y_ORIGIN */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u) {
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
            voodoo2_write(v, BAR + 0x400000u + (479u - y) * 2048u + x * 2u, 4u, 0u);
        }
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 38u || lfb_r16(v, 4u, 4u) != 0u || lfb_r16(v, 4u, 475u) != 0x001Fu) {
        fprintf(stderr, "FAIL Test17d (Y-origin flip): calls=%u top=%04x bot=%04x\n",
                g_e2e_calls, lfb_r16(v, 4u, 4u), lfb_r16(v, 4u, 475u));
        return 43;
    }

    /* TEST 18a (P100a): TMU0 * color0 tinted texture (cc_localselect = 1<<4)!
     * TMU0 = WHITE (idx 2 = 0xFFFFFF), startR=255 (RED), color0 = GREEN (0xFF00FF00) -> MUST draw GREEN (0x07E0)! */
    reg_w(v, 0x110u, (1u << 9)); /* normal Y */
    tmu0_w(v, 0x334u, (1u << 31) | (1u << 24) | 0xFFFFFFu); /* idx 2 = WHITE */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x02020202u); /* WHITE */
    reg_w(v, 0x020u, 255u << 12); reg_w(v, 0x024u, 0u); reg_w(v, 0x028u, 0u); /* iterated = RED */
    reg_w(v, 0x144u, 0xFF00FF00u); /* SST_color0 = GREEN */
    reg_w(v, 0x104u, (1u << 27) | (1u << 13) | (1u << 10) | (1u << 4) | 1u); /* TEXTURE | cc_mselect=1 | cc_localselect=color0 | rgb_sel=1 */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 39u || lfb_r16(v, 4u, 4u) != 0x07E0u) {
        fprintf(stderr, "FAIL Test18a (TMU0*color0): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 44;
    }

    /* TEST 18b (P100b/P127): Translucent opaque TEX_PAL8 (RED) with color1.a = 0x80 (A_SEL_COLOR1) over BLUE -> R~16, B~16! */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x01010101u); /* RED */
    reg_w(v, 0x144u, 0x00000000u); /* SST_color0.a = 0 (proves color1.a is used, NOT color0.a!) */
    reg_w(v, 0x148u, 0x80000000u); /* SST_color1.a = 0x80 (50%, A_SEL_COLOR1) */
    reg_w(v, 0x104u, (1u << 27) | (2u << 2) | 1u); /* decal + a_sel=2 (A_SEL_COLOR1) */
    reg_w(v, 0x10Cu, (1u << 4) | (1u << 8) | (5u << 12)); /* ALPHA_BLEND: SRC_ALPHA / 1-SRC_ALPHA */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu); /* BLUE bg */
    reg_w(v, 0x080u, 0u);
    const uint16_t p18b = lfb_r16(v, 4u, 4u);
    const uint32_t p18b_r = (p18b >> 11) & 0x1Fu, p18b_b = p18b & 0x1Fu;
    if (g_e2e_calls != 40u || p18b_r < 12u || p18b_r > 19u || (p18b & 0x07E0u) != 0u || p18b_b < 12u || p18b_b > 19u) {
        fprintf(stderr, "FAIL Test18b (translucent PAL8 color0.a): calls=%u px=%04x r=%u b=%u\n",
                g_e2e_calls, p18b, p18b_r, p18b_b);
        return 45;
    }

    /* TEST 18c (P100b): Flat untextured translucent RED (startA=128, dAdX=0) over BLUE -> R~16, B~16! */
    reg_w(v, 0x104u, 0x4100u); /* untextured flat iterated RGB+A */
    reg_w(v, 0x030u, 128u << 12); /* startA = 128 */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu); /* BLUE bg */
    reg_w(v, 0x080u, 0u);
    const uint16_t p18c = lfb_r16(v, 4u, 4u);
    const uint32_t p18c_r = (p18c >> 11) & 0x1Fu, p18c_b = p18c & 0x1Fu;
    if (g_e2e_calls != 41u || p18c_r < 12u || p18c_r > 19u || (p18c & 0x07E0u) != 0u || p18c_b < 12u || p18c_b > 19u) {
        fprintf(stderr, "FAIL Test18c (flat untextured alpha blend): calls=%u px=%04x r=%u b=%u\n",
                g_e2e_calls, p18c, p18c_r, p18c_b);
        return 46;
    }

    /* TEST 18d (P100a NEGATIVE): cc_localselect_override (1<<7) MUST fail closed to 86Box CPU! */
    reg_w(v, 0x10Cu, 0u);
    reg_w(v, 0x104u, (1u << 27) | (1u << 7) | 1u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 41u) { fprintf(stderr, "FAIL Test18d: cc_localselect_override was offloaded!\n"); return 47; }

    /* TEST 19a (P123): Lightmapped TMU0 (WHITE) * TMU1 (YELLOW 0xFFE0) * color0 (CYAN 0xFF00FFFF) -> GREEN (0x07E0)! */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 4u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x02020202u); /* TMU0 LOD2 = WHITE */
    tmu1_w(v, 0x304u, (2u << 2) | (2u << 8)); /* TMU1 LOD2 */
    tmu1_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 RGB565 */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0xFFE0FFE0u); /* TMU1 = YELLOW */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 14) | (1u << 17) | (1u << 6) | (1u << 7)); /* TMU0 * TMU1 multiply (tmu1_mode == 1) */
    reg_w(v, 0x144u, 0xFF00FFFFu); /* SST_color0 = CYAN */
    reg_w(v, 0x104u, (1u << 27) | (1u << 13) | (1u << 10) | (1u << 4) | 1u); /* TEXTURE | cc_mselect=1 | color0 | rgb_sel=1 */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 43u || lfb_r16(v, 4u, 4u) != 0x07E0u) {
        fprintf(stderr, "FAIL Test19a (TMU0*TMU1*color0): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 48;
    }

    /* TEST 19b (P123): TMU1-alpha lerp(TMU0=WHITE, TMU1=BLUE @ 50% alpha) * color0 (MAGENTA 0xFFFF00FF) -> R~16, G=0, B>=28! */
    tmu1_w(v, 0x300u, (0x0Cu << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 ARGB4444 */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x800F800Fu); /* A=8 (~50%), B=15 */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 13) | (2u << 14) | (1u << 17) | (1u << 18) | (1u << 6) | (1u << 7)); /* lerp(TMU0,TMU1,a1) */
    reg_w(v, 0x144u, 0xFFFF00FFu); /* SST_color0 = MAGENTA */
    reg_w(v, 0x080u, 0u);
    const uint16_t p19b = lfb_r16(v, 4u, 4u);
    const uint32_t p19b_r = (p19b >> 11) & 0x1Fu, p19b_g = (p19b >> 5) & 0x3Fu, p19b_b = p19b & 0x1Fu;
    if (g_e2e_calls != 45u || p19b_r < 12u || p19b_r > 19u || p19b_g != 0u || p19b_b < 28u) {
        fprintf(stderr, "FAIL Test19b (lerp(TMU0,TMU1,a1)*color0): calls=%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, p19b, p19b_r, p19b_g, p19b_b);
        return 49;
    }

    /* TEST 19c (P201 NEGATIVE): Exotic TMU1 detail-factor combiner (TC_MSELECT_DETAIL=4) MUST fail closed to 86Box CPU! */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 13) | (4u << 14) | (1u << 17) | (1u << 18) | (1u << 6) | (1u << 7)); /* TC_MSELECT_DETAIL */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 45u) { fprintf(stderr, "FAIL Test19c: exotic TC_MSELECT_DETAIL combiner was offloaded!\n"); return 50; }

    /* TEST 20a (P124): Modulated TMU0 (WHITE) * color0 (RED) + FOG_CONSTANT (BLUE 0xFF) -> 2 passes, MAGENTA (0xF81F)! */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0 only (WHITE) */
    reg_w(v, 0x144u, 0xFFFF0000u); /* SST_color0 = RED */
    reg_w(v, 0x104u, (1u << 27) | (1u << 13) | (1u << 10) | (1u << 4) | 1u); /* TEXTURE | modulate | color0 */
    reg_w(v, 0x12Cu, 0x000000FFu); /* SST_fogColor = BLUE */
    reg_w(v, 0x108u, 0x00000021u); /* FOG_ENABLE | FOG_CONSTANT */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 47u || lfb_r16(v, 4u, 4u) != 0xF81Fu) {
        fprintf(stderr, "FAIL Test20a (TMU0*color0+FOG_CONSTANT): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 51;
    }

    /* TEST 20b (P124): 3-Pass Lightmapped TMU0 (WHITE) * TMU1 (YELLOW) * color0 (CYAN) + 50% RED FOG_ALPHA -> (0.5, 0.5, 0)! */
    tmu1_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 RGB565 */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0xFFE0FFE0u); /* TMU1 = YELLOW */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 14) | (1u << 17) | (1u << 6) | (1u << 7)); /* TMU0 * TMU1 */
    reg_w(v, 0x144u, 0xFF00FFFFu); /* SST_color0 = CYAN */
    reg_w(v, 0x030u, 128u << 12);  /* startA = 128 (50% fog) */
    reg_w(v, 0x12Cu, 0x00FF0000u); /* SST_fogColor = RED */
    reg_w(v, 0x108u, 0x09u); /* FOG_ENABLE | FOG_ALPHA */
    reg_w(v, 0x080u, 0u);
    const uint16_t p20b = lfb_r16(v, 4u, 4u);
    const uint32_t p20b_r = (p20b >> 11) & 0x1Fu, p20b_g = (p20b >> 5) & 0x3Fu, p20b_b = p20b & 0x1Fu;
    if (g_e2e_calls != 50u || p20b_r < 12u || p20b_r > 19u || p20b_g < 24u || p20b_g > 40u || p20b_b != 0u) {
        fprintf(stderr, "FAIL Test20b (3-pass TMU0*TMU1*color0+FOG_ALPHA): calls=%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, p20b, p20b_r, p20b_g, p20b_b);
        return 52;
    }

    /* TEST 20c (P124): Modulated TRILINEAR LOD 1.5 (LOD1=RED, LOD2=WHITE) * color0 (CYAN) -> (0, 0.5, 0.5)! */
    reg_w(v, 0x108u, 0u); /* fog off */
    tmu0_w(v, 0x304u, (1u << 2) | (2u << 8)); /* lodmin=1, lodmax=2 */
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30)); /* TRILINEAR */
    reg_w(v, 0x054u, 3u << 18); reg_w(v, 0x078u, 3u << 18); /* dSdX=3.0 -> LOD 1.5 */
    reg_w(v, 0x080u, 0u);
    const uint16_t p20c = lfb_r16(v, 4u, 4u);
    const uint32_t p20c_r = (p20c >> 11) & 0x1Fu, p20c_g = (p20c >> 5) & 0x3Fu, p20c_b = p20c & 0x1Fu;
    if (g_e2e_calls != 52u || p20c_r != 0u || p20c_g < 24u || p20c_g > 40u || p20c_b < 12u || p20c_b > 19u) {
        fprintf(stderr, "FAIL Test20c (TRILINEAR*color0): calls=%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, p20c, p20c_r, p20c_g, p20c_b);
        return 53;
    }

    /* TEST 20d (P125): Textured varying Gouraud RGB + varying FOG_ALPHA + BLUE fog -> exact 3-pass quadratic offload!
     * R(x)=4*x (0..255), f(x)=4*x (0..255), fogColor=BLUE: at x=32, exact R=128*(1-0.5)=64 (r5~8), B=128 (b5~16).
     * A buggy vertex pre-bake would yield R(0)=0, R(64)=0 -> r5=0 at x=32! Also verified vs 86Box CPU reference. */
    reg_w(v, 0x008u, 0u << 4);  reg_w(v, 0x00Cu, 0u << 4);  /* A = (0, 0) */
    reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 0u << 4);  /* B = (64, 0) */
    reg_w(v, 0x018u, 0u << 4);  reg_w(v, 0x01Cu, 64u << 4); /* C = (0, 64) */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8));
    tmu0_w(v, 0x300u, (0x05u << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    reg_w(v, 0x104u, (1u << 27) | (1u << 13) | (1u << 10) | 1u); /* TEXTURE | modulate | iterated RGB */
    reg_w(v, 0x020u, 0u); reg_w(v, 0x024u, 0u); reg_w(v, 0x028u, 0u); /* startR/G/B = 0 */
    reg_w(v, 0x030u, 0u); /* startA = 0 */
    reg_w(v, 0x040u, 4u << 12); reg_w(v, 0x044u, 0u); reg_w(v, 0x048u, 0u); /* dRdX = 4.0 */
    reg_w(v, 0x054u, 0u); reg_w(v, 0x078u, 0u); /* reset dSdX/dTdY from Test 20c */
    reg_w(v, 0x060u, 0u); reg_w(v, 0x064u, 0u); reg_w(v, 0x068u, 0u); /* dRdY/G/B = 0 */
    reg_w(v, 0x050u, 4u << 12); reg_w(v, 0x070u, 0u); /* dAdX = 4.0, dAdY = 0 */
    reg_w(v, 0x12Cu, 0x000000FFu); /* SST_fogColor = BLUE */
    reg_w(v, 0x108u, 0x09u); /* FOG_ENABLE | FOG_ALPHA */
    reg_w(v, 0x080u, 0u);
    const uint16_t p20d_gpu = lfb_r16(v, 32u, 4u);
    const uint32_t p20d_r = (p20d_gpu >> 11) & 0x1Fu, p20d_g = (p20d_gpu >> 5) & 0x3Fu, p20d_b = p20d_gpu & 0x1Fu;
    /* Compare against independent 86Box CPU reference rasterizer */
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    const uint16_t p20d_cpu = lfb_r16(v, 32u, 4u);
    const uint32_t p20d_cr = (p20d_cpu >> 11) & 0x1Fu, p20d_cb = p20d_cpu & 0x1Fu;
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    if (g_e2e_calls != 55u || p20d_r < 6u || p20d_r > 10u || p20d_g != 0u || p20d_b < 14u || p20d_b > 18u ||
        (p20d_r > p20d_cr ? p20d_r - p20d_cr : p20d_cr - p20d_r) > 1u ||
        (p20d_b > p20d_cb ? p20d_b - p20d_cb : p20d_cb - p20d_b) > 1u) {
        fprintf(stderr, "FAIL Test20d (3-pass varying RGB + varying FOG_ALPHA): calls=%u gpu=%04x(r=%u g=%u b=%u) cpu=%04x(r=%u b=%u)\n",
                g_e2e_calls, p20d_gpu, p20d_r, p20d_g, p20d_b, p20d_cpu, p20d_cr, p20d_cb);
        return 54;
    }

    /* TEST 21a (P125): Untextured Gouraud varying RGB + varying FOG_ALPHA (black fog -> exact 2-pass, no add pass)! */
    reg_w(v, 0x104u, 0u); /* untextured Gouraud RGB */
    reg_w(v, 0x12Cu, 0x00000000u); /* SST_fogColor = BLACK */
    reg_w(v, 0x080u, 0u);
    const uint16_t p21a_gpu = lfb_r16(v, 32u, 4u);
    const uint32_t p21a_r = (p21a_gpu >> 11) & 0x1Fu, p21a_g = (p21a_gpu >> 5) & 0x3Fu, p21a_b = p21a_gpu & 0x1Fu;
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    const uint16_t p21a_cpu = lfb_r16(v, 32u, 4u);
    const uint32_t p21a_cr = (p21a_cpu >> 11) & 0x1Fu;
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    if (g_e2e_calls != 57u || p21a_r < 6u || p21a_r > 10u || p21a_g != 0u || p21a_b != 0u ||
        (p21a_r > p21a_cr ? p21a_r - p21a_cr : p21a_cr - p21a_r) > 1u) {
        fprintf(stderr, "FAIL Test21a (untextured 2-pass varying RGB + varying fog): calls=%u gpu=%04x(r=%u) cpu=%04x(r=%u)\n",
                g_e2e_calls, p21a_gpu, p21a_r, p21a_cpu, p21a_cr);
        return 55;
    }

    /* TEST 21b (P125 NEGATIVE): Textured varying RGB + varying FOG_ALPHA WITH alpha_blend MUST fail closed to CPU! */
    reg_w(v, 0x104u, (1u << 27) | (1u << 13) | (1u << 10) | 1u);
    reg_w(v, 0x10Cu, (1u << 4) | (1u << 8) | (5u << 12)); /* alphaMode: ALPHABLEND (SRC_ALPHA, 1-SRC_ALPHA) */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 57u) {
        fprintf(stderr, "FAIL Test21b: varying RGB + varying fog + alpha_blend was offloaded! calls=%u\n", g_e2e_calls);
        return 56;
    }

    /* TEST 21c (P125 NEGATIVE): Untextured varying RGB + varying FOG_ALPHA WITH alpha_test MUST fail closed to CPU! */
    reg_w(v, 0x104u, 0u);
    reg_w(v, 0x10Cu, (1u << 0) | (4u << 1) | (64u << 24)); /* alphaMode: ALPHATEST > 64 */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 57u) {
        fprintf(stderr, "FAIL Test21c: untextured varying RGB + varying fog + alpha_test was offloaded! calls=%u\n", g_e2e_calls);
        return 57;
    }

    /* TEST 22a (P127): Textured A_SEL_COLOR1 (color1.a=0x80, color0.a=0x00) vs 86Box CPU reference! */
    reg_w(v, 0x108u, 0u); /* fog off */
    reg_w(v, 0x144u, 0x00000000u); /* color0.a = 0 */
    reg_w(v, 0x148u, 0x80000000u); /* color1.a = 0x80 */
    reg_w(v, 0x104u, (1u << 27) | (2u << 2) | 1u); /* decal + a_sel=2 (A_SEL_COLOR1) */
    reg_w(v, 0x10Cu, (1u << 4) | (1u << 8) | (5u << 12)); /* ALPHA_BLEND: SRC_ALPHA / 1-SRC_ALPHA */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu); /* BLUE bg */
    reg_w(v, 0x080u, 0u);
    const uint16_t p22a_gpu = lfb_r16(v, 4u, 4u);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    const uint16_t p22a_cpu = lfb_r16(v, 4u, 4u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    const uint32_t p22a_r = (p22a_gpu >> 11) & 0x1Fu, p22a_cr = (p22a_cpu >> 11) & 0x1Fu;
    if (g_e2e_calls != 58u || p22a_r < 12u || p22a_r > 19u ||
        (p22a_r > p22a_cr ? p22a_r - p22a_cr : p22a_cr - p22a_r) > 2u) {
        fprintf(stderr, "FAIL Test22a (A_SEL_COLOR1 vs CPU): calls=%u gpu=%04x(r=%u) cpu=%04x(r=%u)\n",
                g_e2e_calls, p22a_gpu, p22a_r, p22a_cpu, p22a_cr);
        return 58;
    }

    /* TEST 22b (P127): Textured CCA_LOCALSELECT_COLOR0 (cca_zero_other|cca_add|cca_local=1, color0.a=0x80, color1.a=0x00) vs 86Box CPU! */
    reg_w(v, 0x144u, 0x80000000u); /* color0.a = 0x80 */
    reg_w(v, 0x148u, 0x00000000u); /* color1.a = 0 */
    reg_w(v, 0x104u, (1u << 27) | (1u << 23) | (1u << 17) | (1u << 5) | 1u); /* decal + cca_local_only(color0.a) */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    reg_w(v, 0x080u, 0u);
    const uint16_t p22b_gpu = lfb_r16(v, 4u, 4u);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    const uint16_t p22b_cpu = lfb_r16(v, 4u, 4u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    const uint32_t p22b_r = (p22b_gpu >> 11) & 0x1Fu, p22b_cr = (p22b_cpu >> 11) & 0x1Fu;
    if (g_e2e_calls != 59u || p22b_r < 12u || p22b_r > 19u ||
        (p22b_r > p22b_cr ? p22b_r - p22b_cr : p22b_cr - p22b_r) > 2u) {
        fprintf(stderr, "FAIL Test22b (CCA_LOCALSELECT_COLOR0 vs CPU): calls=%u gpu=%04x(r=%u) cpu=%04x(r=%u)\n",
                g_e2e_calls, p22b_gpu, p22b_r, p22b_cpu, p22b_cr);
        return 59;
    }

    /* TEST 22c (P127 NEGATIVE): cca_reverse_blend=1 with cca_mselect=0 (aother*0 = 0) MUST fail closed to CPU! */
    reg_w(v, 0x104u, (1u << 27) | (1u << 22) | (2u << 2) | 1u); /* cca_reverse_blend=1 -> unsupported */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 59u) {
        fprintf(stderr, "FAIL Test22c: cca_reverse_blend=1 was offloaded! calls=%u\n", g_e2e_calls);
        return 60;
    }

    /* TEST 23a (P195): FBZ_STIPPLE | FBZ_STIPPLE_PATT (8x4 screen-space stipple 0xAA55AA55) bit-exact vs 86Box CPU! */
    reg_w(v, 0x108u, 0u); /* fog off */
    reg_w(v, 0x10Cu, 0u); /* alpha off */
    reg_w(v, 0x104u, 0u); /* untextured iterated RGB */
    reg_w(v, 0x020u, 255u << 12); reg_w(v, 0x024u, 0u); reg_w(v, 0x028u, 0u); /* startR=255, G=0, B=0 */
    reg_w(v, 0x040u, 0u); reg_w(v, 0x044u, 0u); reg_w(v, 0x048u, 0u); /* dRdX=0 */
    reg_w(v, 0x110u, (1u << 9) | (1u << 2) | (1u << 12)); /* fbzMode: RGB_WR | FBZ_STIPPLE(2) | FBZ_STIPPLE_PATT(12) */
    reg_w(v, 0x140u, 0xAA55AA55u); /* SST_stipple: alternating checkerboard 8x4 */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu); /* BLUE bg */
    reg_w(v, 0x080u, 0u);
    uint16_t stip_gpu[16 * 16];
    for (uint32_t y = 0u; y < 16u; ++y)
        for (uint32_t x = 0u; x < 16u; ++x)
            stip_gpu[y * 16u + x] = lfb_r16(v, 2u + x, 2u + y);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    if (g_e2e_calls != 60u) {
        fprintf(stderr, "FAIL Test23a (stipple pattern offload): calls=%u\n", g_e2e_calls);
        return 61;
    }
    uint32_t stip_drawn = 0u, stip_skipped = 0u;
    for (uint32_t y = 0u; y < 16u; ++y) {
        for (uint32_t x = 0u; x < 16u; ++x) {
            const uint16_t cpu_px = lfb_r16(v, 2u + x, 2u + y);
            if (stip_gpu[y * 16u + x] != cpu_px) {
                fprintf(stderr, "FAIL Test23a pixel (%u,%u): gpu=%04x cpu=%04x\n",
                        2u + x, 2u + y, stip_gpu[y * 16u + x], cpu_px);
                return 62;
            }
            if (cpu_px == 0xF800u) stip_drawn++;
            else if (cpu_px == 0x001Fu) stip_skipped++;
        }
    }
    if (stip_drawn == 0u || stip_skipped == 0u) {
        fprintf(stderr, "FAIL Test23a trivial stipple: drawn=%u skipped=%u\n", stip_drawn, stip_skipped);
        return 63;
    }

    /* TEST 23b (P195): Stipple 0x00000000 draws 0 pixels; 0xFFFFFFFF offloads even textured! */
    reg_w(v, 0x140u, 0x00000000u);
    for (uint32_t y = 0u; y < 16u; ++y)
        for (uint32_t x = 0u; x < 16u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 60u || lfb_r16(v, 4u, 4u) != 0x001Fu) {
        fprintf(stderr, "FAIL Test23b (stipple 0): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 64;
    }
    reg_w(v, 0x140u, 0xFFFFFFFFu);
    reg_w(v, 0x104u, (1u << 27) | 1u); /* textured decal */
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 61u || lfb_r16(v, 4u, 4u) != 0xFFFFu) {
        fprintf(stderr, "FAIL Test23b (stipple 0xFFFFFFFF textured): calls=%u px=%04x\n", g_e2e_calls, lfb_r16(v, 4u, 4u));
        return 65;
    }

    /* TEST 23c (P195 NEGATIVE): Rotating stipple (FBZ_STIPPLE without FBZ_STIPPLE_PATT) MUST fail closed to CPU! */
    reg_w(v, 0x104u, (1u << 4)); /* untextured */
    reg_w(v, 0x110u, (1u << 9) | (1u << 2)); /* FBZ_STIPPLE(2) without FBZ_STIPPLE_PATT(12) */
    reg_w(v, 0x140u, 0xAA55AA55u);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 61u) {
        fprintf(stderr, "FAIL Test23c: rotating stipple was offloaded! calls=%u\n", g_e2e_calls);
        return 66;
    }

    /* TEST 24a (P195): Textured triangle + varying iterA alpha_blend (exact 8-bit WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA)! */
    reg_w(v, 0x110u, (1u << 9)); /* RGB_WR only */
    reg_w(v, 0x104u, (1u << 27) | 1u); /* textured decal + a_sel=0 (iterA) */
    reg_w(v, 0x030u, 0u); /* startA = 0 */
    reg_w(v, 0x050u, 4u << 12); reg_w(v, 0x070u, 0u); /* dAdX = 4.0 -> A(8)=32, A(48)=192 */
    reg_w(v, 0x10Cu, (1u << 4) | (1u << 8) | (5u << 12)); /* ALPHA_BLEND: SRC_ALPHA / 1-SRC_ALPHA */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu); /* BLUE bg */
    reg_w(v, 0x080u, 0u);
    const uint16_t p24a_lo = lfb_r16(v, 8u, 4u), p24a_hi = lfb_r16(v, 48u, 4u);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    const uint16_t p24a_clo = lfb_r16(v, 8u, 4u), p24a_chi = lfb_r16(v, 48u, 4u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    const uint32_t r24_lo = (p24a_lo >> 11) & 0x1Fu, r24_hi = (p24a_hi >> 11) & 0x1Fu;
    const uint32_t rc24_lo = (p24a_clo >> 11) & 0x1Fu, rc24_hi = (p24a_chi >> 11) & 0x1Fu;
    if (g_e2e_calls != 62u || r24_hi <= r24_lo + 12u ||
        (r24_lo > rc24_lo ? r24_lo - rc24_lo : rc24_lo - r24_lo) > 1u ||
        (r24_hi > rc24_hi ? r24_hi - rc24_hi : rc24_hi - r24_hi) > 1u) {
        fprintf(stderr, "FAIL Test24a (textured varying iterA blend): calls=%u gpu=(%u,%u) cpu=(%u,%u)\n",
                g_e2e_calls, r24_lo, r24_hi, rc24_lo, rc24_hi);
        return 67;
    }

    /* TEST 24b (P195): Textured triangle + non-texture iterA alpha_test (A > 128)! */
    reg_w(v, 0x10Cu, (1u << 0) | (4u << 1) | (128u << 24)); /* ALPHA_TEST > 128 */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != 63u || lfb_r16(v, 8u, 4u) != 0x001Fu || lfb_r16(v, 48u, 4u) != 0xFFFFu) {
        fprintf(stderr, "FAIL Test24b (textured iterA alpha_test): calls=%u lo=%04x hi=%04x\n",
                g_e2e_calls, lfb_r16(v, 8u, 4u), lfb_r16(v, 48u, 4u));
        return 68;
    }

    /* TEST 25a (P195): Chromakey + FOG_CONSTANT (RED fog): keyed-out texels MUST stay BLUE bg, visible texels become WHITE+RED! */
    /* Build TMU0 LOD2 RGB565 texture: left half (tx<32) = MAGENTA 0xF81F (chromakey), right half (tx>=32) = GREEN 0x07E0 */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* RGB565, point-sampled */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            const uint32_t pair = (tx < 32u) ? 0xF81FF81Fu : 0x07E007E0u;
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, pair);
        }
    }
    tmu0_w(v, 0x034u, 0u);         tmu0_w(v, 0x038u, 0u);
    tmu0_w(v, 0x054u, 4u << 18);   tmu0_w(v, 0x058u, 0u);
    tmu0_w(v, 0x074u, 0u);         tmu0_w(v, 0x078u, 4u << 18);
    reg_w(v, 0x134u, 0x00FF00FFu); /* SST_chromaKey = MAGENTA */
    reg_w(v, 0x110u, (1u << 9) | (1u << 1)); /* RGB_WR | FBZ_CHROMAKEY */
    reg_w(v, 0x104u, (1u << 27) | 1u); /* textured decal */
    reg_w(v, 0x10Cu, 0u); /* alpha off */
    reg_w(v, 0x12Cu, 0x00FF0000u); /* SST_fogColor = RED */
    reg_w(v, 0x108u, 0x00000021u); /* FOG_ENABLE | FOG_CONSTANT */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu); /* BLUE bg */
    reg_w(v, 0x080u, 0u);
    const uint16_t p25a_key = lfb_r16(v, 8u, 4u), p25a_vis = lfb_r16(v, 48u, 4u);
    if (g_e2e_calls != 65u || p25a_key != 0x001Fu || p25a_vis != 0xFFE0u) {
        fprintf(stderr, "FAIL Test25a (chromakey + FOG_CONSTANT): calls=%u key=%04x(exp 001f) vis=%04x(exp ffe0)\n",
                g_e2e_calls, p25a_key, p25a_vis);
        return 69;
    }

    /* TEST 25b (P195): Chromakey + additive_blend: keyed-out stays BLUE bg, visible GREEN + BLUE bg = CYAN (0x07FF)! */
    reg_w(v, 0x108u, 0u); /* fog off */
    reg_w(v, 0x10Cu, (1u << 4) | (4u << 8) | (4u << 12)); /* ALPHA_BLEND: ONE + ONE (additive) */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu);
    reg_w(v, 0x080u, 0u);
    const uint16_t p25b_key = lfb_r16(v, 8u, 4u), p25b_vis = lfb_r16(v, 48u, 4u);
    if (g_e2e_calls != 66u || p25b_key != 0x001Fu || p25b_vis != 0x07FFu) {
        fprintf(stderr, "FAIL Test25b (chromakey + additive): calls=%u key=%04x(exp 001f) vis=%04x(exp 07ff)\n",
                g_e2e_calls, p25b_key, p25b_vis);
        return 70;
    }

    /* TEST 26a (P201): TMU0 + TMU1 additive + non-constant colored FOG_W (with overflow clamp RED+RED=RED, then 50% GREEN fog)! */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); /* LOD2 */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0 + TMU1 additive, RGB565 */
    voodoo2_write(v, BAR + 0x1000u + 0x304u, 4u, (2u << 2) | (2u << 8));
    voodoo2_write(v, BAR + 0x1000u + 0x300u, 4u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 local RGB565 */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0xF800F800u); /* TMU0 = RED */
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0xF800F800u); /* TMU1 = RED (RED+RED clamps to RED!) */
        }
    voodoo2_write(v, BAR + 0x1000u + 0x034u, 4u, 0u); voodoo2_write(v, BAR + 0x1000u + 0x038u, 4u, 0u);
    voodoo2_write(v, BAR + 0x1000u + 0x054u, 4u, 4u << 18); voodoo2_write(v, BAR + 0x1000u + 0x058u, 4u, 0u);
    voodoo2_write(v, BAR + 0x1000u + 0x074u, 4u, 0u); voodoo2_write(v, BAR + 0x1000u + 0x078u, 4u, 4u << 18);
    reg_w(v, 0x110u, (1u << 9)); /* RGB_WR only */
    reg_w(v, 0x104u, (1u << 27) | 1u); /* textured decal */
    reg_w(v, 0x10Cu, 0u); /* alpha off */
    reg_w(v, 0x12Cu, 0x0000FF00u); /* fogColor = GREEN */
    reg_w(v, 0x108u, 0x01u); /* FOG_ENABLE | FOG_W (50% table) */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    const uint32_t c26_before = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p26a = lfb_r16(v, 16u, 8u);
    const uint32_t r26a = (p26a >> 11) & 0x1Fu, g26a = (p26a >> 5) & 0x3Fu, b26a = p26a & 0x1Fu;
    /* clamp(RED+RED)*0.5 + GREEN*0.5 -> R~15, G~32, B==0 (if un-clamped before fog, R would be 31!) */
    if (g_e2e_calls != c26_before + 4u || r26a < 13u || r26a > 17u || g26a < 28u || g26a > 36u || b26a != 0u) {
        fprintf(stderr, "FAIL Test26a (TMU0+TMU1+FOG_W clamp): calls=%u(+%u) px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, g_e2e_calls - c26_before, p26a, r26a, g26a, b26a);
        return 71;
    }

    /* TEST 26b (P201): (TMU0 + TMU1) * color0 modulation (exact post-clamp multiply via Pass 3)! */
    reg_w(v, 0x108u, 0u); /* fog off */
    reg_w(v, 0x144u, 0xFF8080FFu); /* color0 = 50% R, 50% G, 100% B */
    reg_w(v, 0x104u, (1u << 27) | 1u | (1u << 4) | (1u << 10) | (1u << 13)); /* modulate by color0 */
    const uint32_t c26b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p26b = lfb_r16(v, 16u, 8u);
    const uint32_t r26b = (p26b >> 11) & 0x1Fu, g26b = (p26b >> 5) & 0x3Fu, b26b = p26b & 0x1Fu;
    if (g_e2e_calls != c26b + 3u || r26b < 13u || r26b > 17u || g26b != 0u || b26b != 0u) {
        fprintf(stderr, "FAIL Test26b ((TMU0+TMU1)*color0): calls=%u(+%u) px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls, g_e2e_calls - c26b, p26b, r26b, g26b, b26b);
        return 72;
    }

    /* TEST 27 (P201): Steep nonlinear FOG_W spanning >2 fogTable buckets via adaptive midpoint subdivision! */
    for (uint32_t fi = 0u; fi < 32u; ++fi) {
        const uint32_t f0 = (fi * 2u) * 4u;
        const uint32_t f1 = (fi * 2u + 1u) * 4u;
        const uint32_t df = 16u; /* smooth ramp across all 64 buckets */
        reg_w(v, 0x160u + fi * 4u, (f0 << 8) | df | (f1 << 24) | (df << 16));
    }
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0 local RGB565 RED */
    reg_w(v, 0x104u, (1u << 27) | 1u); /* decal */
    reg_w(v, 0x12Cu, 0x000000FFu); /* BLUE fog */
    reg_w(v, 0x108u, 0x01u); /* FOG_ENABLE | FOG_W */
    reg_w(v, 0x03Cu, 0x40000000u); /* startW large -> near */
    reg_w(v, 0x05Cu, (uint32_t)-0x00A00000); /* steep dWdX spanning >6 fogTable buckets */
    const uint32_t c27 = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p27_a = lfb_r16(v, 8u, 4u), p27_m = lfb_r16(v, 32u, 4u), p27_b = lfb_r16(v, 52u, 4u);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    const uint16_t c27_a = lfb_r16(v, 8u, 4u), c27_m = lfb_r16(v, 32u, 4u), c27_b = lfb_r16(v, 52u, 4u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    const uint32_t b27_m = p27_m & 0x1Fu, bc27_m = c27_m & 0x1Fu;
    const uint32_t b27_b = p27_b & 0x1Fu, bc27_b = c27_b & 0x1Fu;
    if (g_e2e_calls <= c27 || b27_b <= (p27_a & 0x1Fu) ||
        (b27_m > bc27_m ? b27_m - bc27_m : bc27_m - b27_m) > 2u ||
        (b27_b > bc27_b ? b27_b - bc27_b : bc27_b - b27_b) > 2u) {
        fprintf(stderr, "FAIL Test27 (steep FOG_W subdivision): calls=%u(+%u) gpu=(%04x,%04x,%04x) cpu=(%04x,%04x,%04x)\n",
                g_e2e_calls, g_e2e_calls - c27, p27_a, p27_m, p27_b, c27_a, c27_m, c27_b);
        return 73;
    }
    reg_w(v, 0x05Cu, 0u); reg_w(v, 0x108u, 0u); /* fog off */

    /* TEST 28 (P201): Additional TMU1 combiners: PASSTHROUGH (mode 4), lerp(1-a1) (mode 5),
     * lerp(a0) (mode 6), lerp(1-a0) (mode 7) Ă˘â‚¬â€ť ALL verified vs 86Box CPU! */
    /* 28a: TEXTUREMODE_PASSTHROUGH (TMU0=RED ignored, TMU1=BLUE passed through in 1 pass!) */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x4F004F00u); /* TMU0 ARGB4444: A=4 (25%), RED */
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x400F400Fu); /* TMU1 ARGB4444: A=4 (25%), BLUE */
        }
    voodoo2_write(v, BAR + 0x1000u + 0x300u, 4u, (0x0Cu << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 ARGB4444 local */
    tmu0_w(v, 0x300u, (0x0Cu << 8) | (1u << 6) | (1u << 7)); /* TEXTUREMODE_PASSTHROUGH (bits [29:12] == 0!) */
    const uint32_t c28a = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c28a + 1u || lfb_r16(v, 16u, 8u) != 0x001Fu) {
        fprintf(stderr, "FAIL Test28a (TMU0 PASSTHROUGH): calls=+%u px=%04x(exp 001f)\n", g_e2e_calls - c28a, lfb_r16(v, 16u, 8u));
        return 74;
    }
    /* 28b: lerp(TMU0=RED, TMU1=BLUE, 1 - a_TMU1=0.75) -> R~8, B~23! */
    tmu0_w(v, 0x300u, (0x0Cu << 8) | (1u << 13) | (2u << 14) | (1u << 18) | (1u << 6) | (1u << 7)); /* rev=0 -> 1-a1 */
    const uint32_t c28b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p28b = lfb_r16(v, 16u, 8u);
    const uint32_t r28b = (p28b >> 11) & 0x1Fu, b28b = p28b & 0x1Fu;
    if (g_e2e_calls != c28b + 2u || r28b < 6u || r28b > 10u || b28b < 21u || b28b > 25u) {
        fprintf(stderr, "FAIL Test28b (lerp 1-a1): calls=+%u px=%04x r=%u b=%u\n", g_e2e_calls - c28b, p28b, r28b, b28b);
        return 75;
    }
    /* 28c: lerp(TMU0=RED, TMU1=BLUE, a_TMU0=0.25) -> R~23, B~8! */
    tmu0_w(v, 0x300u, (0x0Cu << 8) | (1u << 13) | (3u << 14) | (1u << 17) | (1u << 18) | (1u << 6) | (1u << 7)); /* mselect=ALOCAL, rev=1 */
    const uint32_t c28c = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p28c = lfb_r16(v, 16u, 8u);
    const uint32_t r28c = (p28c >> 11) & 0x1Fu, b28c = p28c & 0x1Fu;
    if (g_e2e_calls != c28c + 2u || r28c < 21u || r28c > 25u || b28c < 6u || b28c > 10u) {
        fprintf(stderr, "FAIL Test28c (lerp a0): calls=+%u px=%04x r=%u b=%u\n", g_e2e_calls - c28c, p28c, r28c, b28c);
        return 76;
    }
    /* 28d: lerp(TMU0=RED, TMU1=BLUE, 1 - a_TMU0=0.75) -> R~8, B~23! */
    tmu0_w(v, 0x300u, (0x0Cu << 8) | (1u << 13) | (3u << 14) | (1u << 18) | (1u << 6) | (1u << 7)); /* mselect=ALOCAL, rev=0 */
    const uint32_t c28d = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p28d = lfb_r16(v, 16u, 8u);
    const uint32_t r28d = (p28d >> 11) & 0x1Fu, b28d = p28d & 0x1Fu;
    if (g_e2e_calls != c28d + 2u || r28d < 6u || r28d > 10u || b28d < 21u || b28d > 25u) {
        fprintf(stderr, "FAIL Test28d (lerp 1-a0): calls=+%u px=%04x r=%u b=%u\n", g_e2e_calls - c28d, p28d, r28d, b28d);
        return 77;
    }

    /* TEST 29 (P201): True 2-TMU Hardware Trilinear with LOD_SPLIT (TMU0 even: LOD0=RED, LOD2=GREEN)
     * + LOD_SPLIT|LOD_ODD (TMU1 odd: LOD1=BLUE) + TC_MSELECT_LOD_FRAC! */
    tmu0_w(v, 0x30Cu, 0u); /* TMU0 base 0 */
    voodoo2_write(v, BAR + 0x1000u + 0x30Cu, 4u, 0u); /* TMU1 base 0 */
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19)); /* TMU0: lod 0..2, LOD_SPLIT (even) */
    voodoo2_write(v, BAR + 0x1000u + 0x304u, 4u, (0u << 2) | (2u << 8) | (1u << 19) | (1u << 18)); /* TMU1: LOD_SPLIT|LOD_ODD */
    voodoo2_write(v, BAR + 0x1000u + 0x300u, 4u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 local RGB565 */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 13) | (5u << 14) | (1u << 17) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30)); /* 2-TMU TRILINEAR */
    /* Fill TMU0 LOD0 (256x256) = RED, LOD2 (64x64) = GREEN; TMU1 LOD1 (128x128) = BLUE */
    for (uint32_t ty = 0u; ty < 256u; ++ty)
        for (uint32_t tx = 0u; tx < 256u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (ty << 9) + (tx << 1), 4u, 0xF800F800u); /* LOD0 = RED */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x07E007E0u); /* LOD2 = GREEN */
    for (uint32_t ty = 0u; ty < 128u; ++ty)
        for (uint32_t tx = 0u; tx < 128u; tx += 2u)
            voodoo2_write(v, BAR + 0xA00000u + (1u << 17) + (ty << 9) + (tx << 1), 4u, 0x001F001Fu); /* LOD1 = BLUE */
    /* 29a: dSdX=1.5 -> log2(1.5)=0.585 (EVEN lod0=0): ~41% RED (LOD0) + ~59% BLUE (LOD1) -> R~12..14, B~17..19! */
    tmu0_w(v, 0x054u, 3u << 17); tmu0_w(v, 0x078u, 3u << 17);
    voodoo2_write(v, BAR + 0x1000u + 0x054u, 4u, 3u << 17); voodoo2_write(v, BAR + 0x1000u + 0x078u, 4u, 3u << 17);
    const uint32_t c29a = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p29a = lfb_r16(v, 16u, 8u);
    const uint32_t r29a = (p29a >> 11) & 0x1Fu, g29a = (p29a >> 5) & 0x3Fu, b29a = p29a & 0x1Fu;
    if (g_e2e_calls != c29a + 2u || r29a < 11u || r29a > 15u || g29a != 0u || b29a < 16u || b29a > 20u) {
        fprintf(stderr, "FAIL Test29a (2-TMU split trilinear LOD 0.585): calls=+%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls - c29a, p29a, r29a, g29a, b29a);
        return 78;
    }
    /* 29b: dSdX=3.0 -> log2(3.0)=1.585 (ODD lod0=1): ~41% BLUE (LOD1) + ~59% GREEN (LOD2) -> G~35..41, B~11..15! */
    tmu0_w(v, 0x054u, 3u << 18); tmu0_w(v, 0x078u, 3u << 18);
    voodoo2_write(v, BAR + 0x1000u + 0x054u, 4u, 3u << 18); voodoo2_write(v, BAR + 0x1000u + 0x078u, 4u, 3u << 18);
    const uint32_t c29b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p29b = lfb_r16(v, 16u, 8u);
    const uint32_t r29b = (p29b >> 11) & 0x1Fu, g29b = (p29b >> 5) & 0x3Fu, b29b = p29b & 0x1Fu;
    if (g_e2e_calls != c29b + 2u || r29b != 0u || g29b < 34u || g29b > 42u || b29b < 11u || b29b > 15u) {
        fprintf(stderr, "FAIL Test29b (2-TMU split trilinear LOD 1.585): calls=+%u px=%04x r=%u g=%u b=%u\n",
                g_e2e_calls - c29b, p29b, r29b, g29b, b29b);
        return 79;
    }

    /* TEST 30 (P201): Chromakey + Bilinear (bbox positive + negative) & LOD_TMIRROR_S! */
    /* 30a: Bilinear + chromakey=MAGENTA (255,0,255) on pure GREEN (0,255,0) texture -> outside bbox -> OFFLOADS! */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); /* LOD2 non-split */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7) | 0x06u); /* bilinear */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x07E007E0u); /* GREEN */
    reg_w(v, 0x134u, 0x00FF00FFu); /* MAGENTA outside GREEN bbox */
    reg_w(v, 0x110u, (1u << 9) | (1u << 1)); /* RGB_WR | FBZ_CHROMAKEY */
    const uint32_t c30a = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c30a + 1u || lfb_r16(v, 16u, 8u) != 0x07E0u) {
        fprintf(stderr, "FAIL Test30a (bilinear chromakey outside bbox): calls=+%u px=%04x\n",
                g_e2e_calls - c30a, lfb_r16(v, 16u, 8u));
        return 80;
    }
    /* 30b (NEGATIVE): Bilinear + chromakey=GREEN (0,255,0) inside GREEN texture bbox -> MUST fail closed to 86Box CPU! */
    reg_w(v, 0x134u, 0x0000FF00u);
    const uint32_t c30b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c30b) {
        fprintf(stderr, "FAIL Test30b: bilinear chromakey inside bbox was offloaded!\n");
        return 81;
    }
    /* 30c: LOD_TMIRROR_S (bit 28) on unclamped S repeating texture [0..2]: left half RED, right half BLUE ->
     * u in [0..1] is RED..BLUE, u in [1..2] mirrors back BLUE..RED (matches 86Box CPU)! */
    reg_w(v, 0x110u, (1u << 9)); /* chromakey off */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            const uint32_t pair = (tx < 32u) ? 0xF800F800u : 0x001F001Fu; /* tx<32 RED, tx>=32 BLUE */
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, pair);
        }
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8) | (1u << 28)); /* LOD2 | LOD_TMIRROR_S */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18)); /* point-sampled, unclamped S & T */
    tmu0_w(v, 0x034u, 0u); tmu0_w(v, 0x054u, 8u << 18); /* S spans 0..512 (2 repeats over x=0..64) */
    const uint32_t c30c = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    /* x=4 -> u~0.125 (RED), x=24 -> u~0.75 (BLUE), x=40 -> u~1.25 mirrored->0.75 (BLUE!), x=56 -> u~1.75 mirrored->0.25 (RED!) */
    const uint16_t p30c_1 = lfb_r16(v, 4u, 4u), p30c_2 = lfb_r16(v, 24u, 4u);
    const uint16_t p30c_3 = lfb_r16(v, 40u, 4u), p30c_4 = lfb_r16(v, 56u, 4u);
    if (g_e2e_calls != c30c + 1u || p30c_1 != 0xF800u || p30c_2 != 0x001Fu || p30c_3 != 0x001Fu || p30c_4 != 0xF800u) {
        fprintf(stderr, "FAIL Test30c (LOD_TMIRROR_S): calls=+%u px=(%04x,%04x,%04x,%04x)\n",
                g_e2e_calls - c30c, p30c_1, p30c_2, p30c_3, p30c_4);
        return 82;
    }

    /* TEST 31 (P208): Single-TMU Trilinear with LOD_SPLIT / LOD_ODD + Z16 Depth vs 86Box CPU!
     * 31a: True Glide 1-TMU 2-pass trilinear (Pass 1 even LOD0=RED with Z_LESS+Z_WR, Pass 2 odd LOD1=BLUE
     *      with ADDITIVE+Z_EQUAL, both using TC_MSELECT_LOD_FRAC | TEXTUREMODE_TRILINEAR | LOD_SPLIT)! */
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (1u << 5)); /* RGB_WR | DEPTH_WR | DEPTH_EN | LESS */
    reg_w(v, 0x104u, (1u << 27) | 1u); /* decal */
    reg_w(v, 0x108u, 0u); /* fog off */
    reg_w(v, 0x10Cu, 0u); /* alpha off */
    /* Clear color to 0 and aux Z16 buffer (buffer 2) to 0xFFFF via LFB */
    reg_w(v, 0x114u, 0u); /* LFB RGB565 */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x114u, 15u | (2u << 6)); /* LFB write/read buffer = 2 (aux Z16) */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0xFFFFFFFFu);
    reg_w(v, 0x114u, 0u);
    /* Reset triangle vertices (0,0)-(64,0)-(0,64) and Z=0x4000 */
    reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 0u);
    reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 0u);
    reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 64u << 4);
    reg_w(v, 0x02Cu, 0x4000u << 12); reg_w(v, 0x04Cu, 0u); reg_w(v, 0x06Cu, 0u); /* startZ = 0x4000 */
    tmu0_w(v, 0x034u, 0u); tmu0_w(v, 0x038u, 0u);
    tmu0_w(v, 0x054u, 3u << 17); tmu0_w(v, 0x058u, 0u); /* dSdX = 1.5 -> LOD 0.5 (frac=128) */
    tmu0_w(v, 0x074u, 0u);       tmu0_w(v, 0x078u, 3u << 17);
    /* Upload even LOD0=RED at base 0x00000, odd LOD1=BLUE at base 0x40000 (texBaseAddr = 0x40000 >> 3 = 0x8000) */
    tmu0_w(v, 0x30Cu, 0u);
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19)); /* LOD 0..2, LOD_SPLIT (even) */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 13) | (5u << 14) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30)); /* 1-TMU TRILINEAR rev=0 -> scale*(255-frac) */
    for (uint32_t ty = 0u; ty < 256u; ++ty)
        for (uint32_t tx = 0u; tx < 256u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (ty << 9) + (tx << 1), 4u, 0xF800F800u); /* LOD0 = RED */
    tmu0_w(v, 0x30Cu, 0x8000u);
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19) | (1u << 18)); /* LOD 0..2, LOD_SPLIT|LOD_ODD */
    for (uint32_t ty = 0u; ty < 128u; ++ty)
        for (uint32_t tx = 0u; tx < 128u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (1u << 17) + (ty << 9) + (tx << 1), 4u, 0x001F001Fu); /* LOD1 = BLUE */
    /* Draw GPU 2-pass trilinear */
    const uint32_t c31a = g_e2e_calls;
    tmu0_w(v, 0x30Cu, 0u);
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19)); /* Pass 1: even LOD0 (RED * 0.5) */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 13) | (5u << 14) | (1u << 17) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30)); /* tc_rev=1 -> even lod0 uses !tc_rev=0 -> (255-frac) */
    reg_w(v, 0x080u, 0u);
    tmu0_w(v, 0x30Cu, 0x8000u);
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19) | (1u << 18)); /* Pass 2: odd LOD1 (BLUE * 0.5) */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 13) | (5u << 14) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30)); /* tc_rev=0 -> even lod0 uses !tc_rev=1 -> frac */
    reg_w(v, 0x110u, (1u << 9) | (1u << 4) | (2u << 5)); /* RGB_WR | DEPTH_EN | EQUAL (no Z write) */
    reg_w(v, 0x10Cu, (1u << 4) | (4u << 8) | (4u << 12)); /* additive blend (ONE, ONE) */
    reg_w(v, 0x080u, 0u);
    const uint16_t p31a_gpu = lfb_r16(v, 16u, 8u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    const uint16_t z31a_gpu = lfb_r16(v, 16u, 8u);
    /* Compare directly against 86Box CPU reference! */
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x114u, 0u);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0xFFFFFFFFu);
    reg_w(v, 0x114u, 0u);
    reg_w(v, 0x10Cu, 0u);
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (1u << 5));
    tmu0_w(v, 0x30Cu, 0u);
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19));
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 13) | (5u << 14) | (1u << 17) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30));
    reg_w(v, 0x080u, 0u);
    tmu0_w(v, 0x30Cu, 0x8000u);
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19) | (1u << 18));
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 13) | (5u << 14) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30));
    reg_w(v, 0x110u, (1u << 9) | (1u << 4) | (2u << 5));
    reg_w(v, 0x10Cu, (1u << 4) | (4u << 8) | (4u << 12));
    reg_w(v, 0x080u, 0u);
    const uint16_t p31a_cpu = lfb_r16(v, 16u, 8u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    const uint16_t z31a_cpu = lfb_r16(v, 16u, 8u);
    reg_w(v, 0x114u, 0u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    if (g_e2e_calls != c31a + 2u || p31a_gpu != p31a_cpu || z31a_gpu != z31a_cpu || z31a_gpu != 0x4000u) {
        fprintf(stderr, "FAIL Test31a (1-TMU 2-pass split trilinear+Z): calls=+%u gpu=%04x cpu=%04x z=%04x/%04x\n",
                g_e2e_calls - c31a, p31a_gpu, p31a_cpu, z31a_gpu, z31a_cpu);
        return 83;
    }
    /* 31b: Single-TMU TEXTUREMODE_LOCAL | TRILINEAR | LOD_SPLIT|LOD_ODD -> single parity mip fetch! */
    reg_w(v, 0x10Cu, 0u);
    reg_w(v, 0x110u, (1u << 9));
    tmu0_w(v, 0x30Cu, 0x8000u);
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19) | (1u << 18));
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30));
    const uint32_t c31b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p31b_gpu = lfb_r16(v, 16u, 8u);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    const uint16_t p31b_cpu = lfb_r16(v, 16u, 8u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    if (g_e2e_calls != c31b + 1u || p31b_gpu != p31b_cpu || p31b_gpu != 0x001Fu) {
        fprintf(stderr, "FAIL Test31b (1-TMU LOCAL|TRILINEAR|LOD_SPLIT): calls=+%u gpu=%04x cpu=%04x\n",
                g_e2e_calls - c31b, p31b_gpu, p31b_cpu);
        return 84;
    }

    /* TEST 32 (P208): Complex Oscillating Multi-Segment FOG_W via Adaptive Edge Bisection!
     * 32a: Oscillating fogTable with alternating peaks/valleys across 16 W-table segments -> offloads! */
    reg_w(v, 0x110u, (1u << 9));
    reg_w(v, 0x104u, 0u); /* untextured flat RED */
    reg_w(v, 0x020u, 255u << 12); reg_w(v, 0x024u, 0u); reg_w(v, 0x028u, 0u); /* startR=255 */
    reg_w(v, 0x040u, 0u); reg_w(v, 0x044u, 0u); reg_w(v, 0x048u, 0u);
    reg_w(v, 0x060u, 0u); reg_w(v, 0x064u, 0u); reg_w(v, 0x068u, 0u);
    reg_w(v, 0x12Cu, 0x000000FFu); /* fogColor = BLUE */
    reg_w(v, 0x108u, 0x01u); /* FOG_ENABLE (FOG_W table) */
    /* Build smooth 64-entry multi-segment S-curve + trough + second peak (NO wrap cliff across idx 4..20!) */
    uint8_t ft32[65];
    for (uint32_t i = 0u; i <= 64u; ++i) {
        if (i < 10u)      ft32[i] = (uint8_t)(16u + i * 20u);           /* 16..196 rising */
        else if (i < 16u) ft32[i] = (uint8_t)(196u - (i - 10u) * 4u);   /* 196..176 gentle trough */
        else if (i < 22u) ft32[i] = (uint8_t)(176u + (i - 16u) * 12u);  /* 176..236 second rise */
        else              ft32[i] = 248u;
    }
    for (uint32_t k = 0u; k < 32u; ++k) {
        const uint32_t f0 = ft32[k * 2u], f1 = ft32[k * 2u + 1u], f2 = ft32[k * 2u + 2u];
        const uint32_t d0 = (f1 > f0) ? (((f1 - f0) * 4u > 255u) ? 255u : ((f1 - f0) * 4u)) : 0u;
        const uint32_t d1 = (f2 > f1) ? (((f2 - f1) * 4u > 255u) ? 255u : ((f2 - f1) * 4u)) : 0u;
        reg_w(v, 0x160u + k * 4u, (d0 | (f0 << 8)) | ((d1 | (f1 << 8)) << 16));
    }
    /* W ramps across X from 0x10000000 down to 0x00800000 (spanning ~16 fogTable segments!) */
    reg_w(v, 0x008u, 0u);        reg_w(v, 0x00Cu, 0u);
    reg_w(v, 0x010u, 128u << 4); reg_w(v, 0x014u, 0u);
    reg_w(v, 0x018u, 0u);        reg_w(v, 0x01Cu, 32u << 4);
    reg_w(v, 0x03Cu, 0x10000000u); /* startW (2.30 -> <<2 = 0x40000000) */
    reg_w(v, 0x05Cu, (uint32_t)(-(int32_t)0x001E0000)); /* dWdX across 128 px */
    reg_w(v, 0x07Cu, 0u);
    const uint32_t c32a = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    uint16_t gpu32a[8];
    for (uint32_t k = 0u; k < 8u; ++k) gpu32a[k] = lfb_r16(v, 4u + k * 14u, 4u);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    uint16_t cpu32a[8];
    for (uint32_t k = 0u; k < 8u; ++k) cpu32a[k] = lfb_r16(v, 4u + k * 14u, 4u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    if (g_e2e_calls <= c32a + 4u) {
        fprintf(stderr, "FAIL Test32a (oscillating FOG_W adaptive bisection): not subdivided, calls=+%u\n", g_e2e_calls - c32a);
        return 85;
    }
    for (uint32_t k = 0u; k < 8u; ++k) {
        const int dr = (int)((gpu32a[k] >> 11) & 31u) - (int)((cpu32a[k] >> 11) & 31u);
        const int db = (int)(gpu32a[k] & 31u) - (int)(cpu32a[k] & 31u);
        if (dr < -2 || dr > 2 || db < -2 || db > 2) {
            fprintf(stderr, "FAIL Test32a pixel[%u]: gpu=%04x cpu=%04x dr=%d db=%d\n", k, gpu32a[k], cpu32a[k], dr, db);
            return 86;
        }
    }
    /* 32b (NEGATIVE): Pathological 64-segment square-wave FOG_W across 2D X+Y (>128 sub-tris needed) -> fails closed! */
    for (uint32_t k = 0u; k < 32u; ++k) {
        reg_w(v, 0x160u + k * 4u, (0u << 8) | (255u << 24)); /* every adjacent entry flips 0 <-> 255! */
    }
    reg_w(v, 0x010u, 256u << 4); reg_w(v, 0x01Cu, 256u << 4);
    reg_w(v, 0x03Cu, 0x3FFFFFFFu);
    reg_w(v, 0x05Cu, (uint32_t)(-(int32_t)0x00180000));
    reg_w(v, 0x07Cu, (uint32_t)(-(int32_t)0x00180000));
    const uint32_t c32b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c32b) {
        fprintf(stderr, "FAIL Test32b: pathological >128-sub-tri FOG_W was offloaded (+%u)!\n", g_e2e_calls - c32b);
        return 87;
    }

    /* TEST 33 (P208): Bilinear Chromakey Inside Full RGB888 Bbox (Separable Half-Space vs True Interior)!
     * 33a: Magenta (255,0,255) key + RED (255,0,0) & BLUE (0,0,255) non-key texels:
     *      ck lies INSIDE full bbox AND inside S_nonkey per-channel bbox, yet R+B <= 255 < 510 ->
     *      V2_CK_SEPARABLE offloads with Z16 depth test + black fog and matches 86Box CPU! */
    reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 0u);
    reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 0u);
    reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 64u << 4);
    reg_w(v, 0x02Cu, 0x3000u << 12); reg_w(v, 0x04Cu, 0u); reg_w(v, 0x06Cu, 0u);
    tmu0_w(v, 0x034u, 0u); tmu0_w(v, 0x038u, 0u);
    tmu0_w(v, 0x054u, 4u << 18); tmu0_w(v, 0x058u, 0u);
    tmu0_w(v, 0x074u, 0u);       tmu0_w(v, 0x078u, 4u << 18);
    tmu0_w(v, 0x30Cu, 0u);
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); /* LOD2 64x64 */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7) | 0x06u); /* RGB565 bilinear */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            const uint32_t pair = (tx < 20u) ? 0xF800F800u : (tx < 40u) ? 0x001F001Fu : 0xF81FF81Fu; /* RED | BLUE | MAGENTA */
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, pair);
        }
    }
    reg_w(v, 0x104u, (1u << 27) | 1u); /* decal */
    reg_w(v, 0x108u, 0x01u | 0x08u);   /* FOG_ENABLE | FOG_ALPHA */
    reg_w(v, 0x12Cu, 0x00000000u);     /* black fog */
    reg_w(v, 0x030u, 64u << 12);       /* 25% black fog */
    reg_w(v, 0x050u, 0u); reg_w(v, 0x070u, 0u); /* constant fog alpha */
    reg_w(v, 0x10Cu, 0u);
    reg_w(v, 0x134u, 0x00FF00FFu);     /* MAGENTA chromaKey */
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (1u << 5) | (1u << 1)); /* RGB_WR | Z_WR | Z_EN | LESS | CHROMA */
    /* Clear color to GREEN (0x07E0) and Z16 to 0x8000 */
    reg_w(v, 0x114u, 0u);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x07E007E0u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x80008000u);
    reg_w(v, 0x114u, 0u);
    const uint32_t c33a = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p33_red = lfb_r16(v, 8u, 4u), p33_blu = lfb_r16(v, 28u, 4u), p33_key = lfb_r16(v, 52u, 4u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    const uint16_t z33_red = lfb_r16(v, 8u, 4u), z33_key = lfb_r16(v, 52u, 4u);
    reg_w(v, 0x114u, 0u);
    /* Compare against 86Box CPU reference */
    voodoo2_set_virgl_submit(v, NULL);
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x07E007E0u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x80008000u);
    reg_w(v, 0x114u, 0u);
    reg_w(v, 0x080u, 0u);
    const uint16_t c33_red = lfb_r16(v, 8u, 4u), c33_blu = lfb_r16(v, 28u, 4u), c33_key = lfb_r16(v, 52u, 4u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    const uint16_t cz33_red = lfb_r16(v, 8u, 4u), cz33_key = lfb_r16(v, 52u, 4u);
    reg_w(v, 0x114u, 0u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    if (g_e2e_calls != c33a + 1u || p33_red != c33_red || p33_blu != c33_blu ||
        p33_key != 0x07E0u || p33_key != c33_key ||
        z33_red != 0x3000u || z33_red != cz33_red || z33_key != 0x8000u || z33_key != cz33_key) {
        fprintf(stderr, "FAIL Test33a (separable bilinear chromakey+Z+fog): calls=+%u px=(%04x/%04x,%04x/%04x,%04x/%04x) z=(%04x/%04x,%04x/%04x)\n",
                g_e2e_calls - c33a, p33_red, c33_red, p33_blu, c33_blu, p33_key, c33_key, z33_red, cz33_red, z33_key, cz33_key);
        return 88;
    }
    /* 33b (NEGATIVE): Black (0,0,0) chromakey with dark red (16,0,0) texels -> >>8 truncation case MUST fail closed! */
    reg_w(v, 0x108u, 0u);
    reg_w(v, 0x134u, 0x00000000u);
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, (tx < 32u) ? 0x10001000u : 0x00000000u);
    const uint32_t c33b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c33b) {
        fprintf(stderr, "FAIL Test33b: black bilinear chromakey (>>8 truncation) was offloaded!\n");
        return 89;
    }

    /* TEST 34 (P208): TC_MSELECT_DETAIL Detail Texturing + (ONE,ZERO) / (ZERO,ONE) Blend Factors!
     * 34a: TMU0=RED, TMU1=BLUE, detail_max=192, detail_bias=4, detail_scale=5, lod0=2 -> df=64 (25% detail)! */
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (1u << 5));
    reg_w(v, 0x104u, (1u << 27) | 1u);
    reg_w(v, 0x108u, 0u);
    reg_w(v, 0x10Cu, 0u);
    tmu0_w(v, 0x30Cu, 0u);
    tmu1_w(v, 0x30Cu, 0x10000u); /* fresh TMU1 base 0x80000 (avoids 86Box cache collision with Test17a 8-bit base 0) */
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); /* LOD2 64x64 */
    tmu1_w(v, 0x304u, (2u << 2) | (2u << 8));
    tmu0_w(v, 0x308u, 192u | (4u << 8) | (5u << 14)); /* SST_tDetail: max=192, bias=4, scale=5 -> (4-2)<<5 = 64 */
    tmu1_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU1 local RGB565 */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 13) | (4u << 14) | (1u << 17) | (1u << 18) | (1u << 6) | (1u << 7)); /* TC_MSELECT_DETAIL, tc_rev=1 */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0xF800F800u); /* TMU0 = RED */
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x001F001Fu); /* TMU1 = BLUE */
        }
    }
    tmu1_w(v, 0x034u, 0u); tmu1_w(v, 0x038u, 0u);
    tmu1_w(v, 0x054u, 4u << 18); tmu1_w(v, 0x058u, 0u);
    tmu1_w(v, 0x074u, 0u);       tmu1_w(v, 0x078u, 4u << 18);
    reg_w(v, 0x114u, 15u | (2u << 6));
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0xFFFF0000u | 0xFFFFu);
    reg_w(v, 0x114u, 0u);
    const uint32_t c34a = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p34a_gpu = lfb_r16(v, 16u, 8u);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x110u, (1u << 9));
    reg_w(v, 0x080u, 0u);
    const uint16_t p34a_cpu = lfb_r16(v, 16u, 8u);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    const int dr34 = (int)((p34a_gpu >> 11) & 31u) - (int)((p34a_cpu >> 11) & 31u);
    const int db34 = (int)(p34a_gpu & 31u) - (int)(p34a_cpu & 31u);
    if (g_e2e_calls != c34a + 2u || dr34 < -1 || dr34 > 1 || db34 < -1 || db34 > 1) {
        fprintf(stderr, "FAIL Test34a (TC_MSELECT_DETAIL): calls=+%u gpu=%04x cpu=%04x\n",
                g_e2e_calls - c34a, p34a_gpu, p34a_cpu);
        return 90;
    }
    /* 34b (NEGATIVE): TC_MSELECT_DETAIL with detail_bias < lod0 (bias=1 < lod0=2) -> MUST fail closed! */
    tmu0_w(v, 0x308u, 192u | (1u << 8) | (5u << 14));
    const uint32_t c34b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c34b) {
        fprintf(stderr, "FAIL Test34b: detail_bias < lod0 was offloaded!\n");
        return 91;
    }
    /* 34c: Trivial blend factors (ONE, ZERO) -> opaque overwrite; (ZERO, ONE) w/o DEPTH_WR -> 0-draw no-op;
     *      (ZERO, ONE) WITH DEPTH_WR -> fails closed to 86Box CPU! */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0 local RED */
    reg_w(v, 0x110u, (1u << 9));
    reg_w(v, 0x10Cu, (1u << 4) | (4u << 8) | (0u << 12)); /* BLEND | SRC=ONE | DST=ZERO */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x07E007E0u); /* GREEN bg */
    const uint32_t c34c1 = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c34c1 + 1u || lfb_r16(v, 16u, 8u) != 0xF800u) {
        fprintf(stderr, "FAIL Test34c1 ((ONE,ZERO) blend): calls=+%u px=%04x\n", g_e2e_calls - c34c1, lfb_r16(v, 16u, 8u));
        return 92;
    }
    reg_w(v, 0x10Cu, (1u << 4) | (0u << 8) | (4u << 12)); /* BLEND | SRC=ZERO | DST=ONE (no-op) */
    const uint32_t c34c2 = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c34c2 || lfb_r16(v, 16u, 8u) != 0xF800u) {
        fprintf(stderr, "FAIL Test34c2 ((ZERO,ONE) no-op): calls=+%u px=%04x\n", g_e2e_calls - c34c2, lfb_r16(v, 16u, 8u));
        return 93;
    }
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (7u << 5)); /* WITH DEPTH_WR (ALWAYS) -> MUST fail closed! */
    reg_w(v, 0x02Cu, 0x1234u << 12);
    const uint32_t c34c3 = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    const uint16_t z34c3 = lfb_r16(v, 16u, 8u);
    reg_w(v, 0x114u, 0u);
    if (g_e2e_calls != c34c3 || z34c3 != 0x1234u) {
        fprintf(stderr, "FAIL Test34c3 ((ZERO,ONE)+DEPTH_WR): calls=+%u z=%04x\n", g_e2e_calls - c34c3, z34c3);
        return 94;
    }

    /* TEST 35 (P208): Rotating Stipple (FBZ_STIPPLE without FBZ_STIPPLE_PATT):
     * 35a: Trivial 0xFFFFFFFF & 0x00000000 masks offload cleanly;
     * 35b (NEGATIVE): Non-trivial rotating mask 0xAAAAAAAA fails closed to 86Box CPU and draws exact alternating pixels! */
    reg_w(v, 0x10Cu, 0u);
    reg_w(v, 0x104u, 0u); /* untextured flat RED */
    reg_w(v, 0x110u, (1u << 9) | (1u << 2)); /* RGB_WR | FBZ_STIPPLE(2) (rotating: NO FBZ_STIPPLE_PATT) */
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu); /* BLUE bg */
    reg_w(v, 0x140u, 0x00000000u); /* SST_stipple = 0 -> 0 px drawn */
    const uint32_t c35a0 = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c35a0 || lfb_r16(v, 8u, 8u) != 0x001Fu) {
        fprintf(stderr, "FAIL Test35a0 (rotating stipple 0): calls=+%u px=%04x\n", g_e2e_calls - c35a0, lfb_r16(v, 8u, 8u));
        return 95;
    }
    reg_w(v, 0x140u, 0xFFFFFFFFu); /* SST_stipple = all-ones -> draws all pixels via GPU! */
    const uint32_t c35a1 = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c35a1 + 1u || lfb_r16(v, 8u, 8u) != 0xF800u) {
        fprintf(stderr, "FAIL Test35a1 (rotating stipple 0xFFFFFFFF): calls=+%u px=%04x\n", g_e2e_calls - c35a1, lfb_r16(v, 8u, 8u));
        return 96;
    }
    for (uint32_t y = 0u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 64u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x001F001Fu); /* reset BLUE bg */
    reg_w(v, 0x140u, 0xAAAAAAAAu); /* Non-trivial rotating stipple -> MUST fail closed to 86Box CPU! */
    const uint32_t c35b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint16_t p35_0 = lfb_r16(v, 8u, 8u), p35_1 = lfb_r16(v, 9u, 8u);
    if (g_e2e_calls != c35b || !((p35_0 == 0xF800u && p35_1 == 0x001Fu) || (p35_0 == 0x001Fu && p35_1 == 0xF800u))) {
        fprintf(stderr, "FAIL Test35b (non-trivial rotating stipple): calls=+%u px=(%04x,%04x)\n",
                g_e2e_calls - c35b, p35_0, p35_1);
        return 97;
    }

    /* TEST 36 (P211): Atomic Rollback on Mid-Draw Failure (1st, middle, last submit & partial-write)!
     * Compare entire 72x72 color + Z16 region (affected triangle + untouched surroundings) + MMIO counters +
     * SST_stipple against pure 86Box CPU across:
     *   36a: 2-pass TMU0+TMU1 with BLUE bg, Z=0x8000, startZ=0x4000<<12, LESS|DEPTH_WR (exact P211 repro!):
     *        success (2 submits), fail@1st (clean), fail@1st (partial write!), fail@2nd (clean), fail@2nd (partial write!).
     *   36b: 3-pass TMU0+TMU1 + colored FOG_ALPHA (25% GREEN) + LESS|DEPTH_WR:
     *        success (3 submits), fail@1st, fail@2nd (middle!), fail@3rd (last!).
     *   36c: Clipped multi-sub-triangle (n_sub >= 3) + diffuse alpha blend:
     *        success, fail@middle sub-tri (no double-blending!). */
    static uint16_t ref_col[72 * 72], ref_dep[72 * 72], got_col[72 * 72], got_dep[72 * 72];
    reg_w(v, 0x118u, 640u); reg_w(v, 0x11Cu, 480u); /* full clip */
    reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 0u);
    reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 0u);
    reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 64u << 4);
    reg_w(v, 0x02Cu, 0x4000u << 12); reg_w(v, 0x04Cu, 0u); reg_w(v, 0x06Cu, 0u);
    reg_w(v, 0x104u, (1u << 27) | 1u); /* texture decal */
    reg_w(v, 0x108u, 0u); /* fog off */
    reg_w(v, 0x10Cu, 0u); /* alpha off */
    tmu0_w(v, 0x30Cu, 0u); tmu1_w(v, 0x30Cu, 0x10000u);
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8)); tmu1_w(v, 0x304u, (2u << 2) | (2u << 8));
    tmu0_w(v, 0x034u, 0u); tmu0_w(v, 0x038u, 0u); tmu0_w(v, 0x054u, 4u << 18); tmu0_w(v, 0x058u, 0u); tmu0_w(v, 0x074u, 0u); tmu0_w(v, 0x078u, 4u << 18);
    tmu1_w(v, 0x034u, 0u); tmu1_w(v, 0x038u, 0u); tmu1_w(v, 0x054u, 4u << 18); tmu1_w(v, 0x058u, 0u); tmu1_w(v, 0x074u, 0u); tmu1_w(v, 0x078u, 4u << 18);
    /* TMU0 = dark RED (0x8000), TMU1 = dark BLUE (0x0010), TMU0+TMU1 additive combiner -> 0x8010! */
    tmu1_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0 + TMU1 */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x80008000u);
            voodoo2_write(v, BAR + 0xA00000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x00100010u);
        }
    }
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (1u << 5)); /* RGB_WR | Z_WR | DEPTH_EN | LESS */
    /* Reference 86Box CPU for 36a */
    clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
    reg_w(v, 0x140u, 0x12345678u);
    reg_w(v, 0x120u, 1u); /* SST_nopCMD reset counters */
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    const uint32_t ref36a_in = reg_r(v, 0x14Cu), ref36a_out = reg_r(v, 0x15Cu), ref36a_st = reg_r(v, 0x140u);
    snap_rect(v, 72u, 72u, ref_col, ref_dep);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    if (ref_col[4u * 72u + 4u] != 0x8010u || ref_dep[4u * 72u + 4u] != 0x4000u) {
        fprintf(stderr, "FAIL Test36a ref setup: px=%04x dep=%04x\n", ref_col[4u * 72u + 4u], ref_dep[4u * 72u + 4u]);
        return 98;
    }
    for (unsigned subcase = 0u; subcase < 5u; ++subcase) {
        /* 0: normal 2-pass success; 1: reject@1 clean; 2: reject@1 partial-write; 3: reject@2 clean; 4: reject@2 partial-write */
        clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
        reg_w(v, 0x140u, 0x12345678u);
        reg_w(v, 0x120u, 1u);
        const uint32_t c0 = g_e2e_calls;
        g_inject_fail_at = (subcase == 0u) ? 0u : (subcase <= 2u ? c0 + 1u : c0 + 2u);
        g_inject_partial_write = (subcase == 2u || subcase == 4u);
        reg_w(v, 0x080u, 0u);
        g_inject_fail_at = 0u;
        g_inject_partial_write = false;
        const uint32_t got_in = reg_r(v, 0x14Cu), got_out = reg_r(v, 0x15Cu), got_st = reg_r(v, 0x140u);
        snap_rect(v, 72u, 72u, got_col, got_dep);
        const uint32_t want_calls = (subcase == 1u || subcase == 2u) ? 1u : 2u;
        if (g_e2e_calls != c0 + want_calls || got_in != ref36a_in || got_out != ref36a_out || got_st != ref36a_st ||
            memcmp(got_col, ref_col, sizeof(ref_col)) != 0 || memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
            fprintf(stderr, "FAIL Test36a[%u]: calls=+%u(want %u) in=%u/%u out=%u/%u st=%08x/%08x px44=%04x/%04x dep44=%04x/%04x\n",
                    subcase, g_e2e_calls - c0, want_calls, got_in, ref36a_in, got_out, ref36a_out,
                    got_st, ref36a_st, got_col[4u * 72u + 4u], ref_col[4u * 72u + 4u],
                    got_dep[4u * 72u + 4u], ref_dep[4u * 72u + 4u]);
            return 99;
        }
    }
    /* 36b: 3-pass (TMU0+TMU1 + colored FOG_ALPHA) -> reject@1st, @2nd(middle), @3rd(last), plus success(4 submits: P1,P2,fmul,fadd)! */
    reg_w(v, 0x108u, 0x01u | 0x08u); /* FOG_ENABLE | FOG_ALPHA */
    reg_w(v, 0x12Cu, 0x0000FF00u);   /* GREEN fog */
    reg_w(v, 0x030u, 64u << 12);     /* 25% fog */
    reg_w(v, 0x050u, 0u); reg_w(v, 0x070u, 0u);
    clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
    reg_w(v, 0x120u, 1u);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    const uint32_t ref36b_in = reg_r(v, 0x14Cu), ref36b_out = reg_r(v, 0x15Cu);
    snap_rect(v, 72u, 72u, ref_col, ref_dep);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    for (unsigned fail_pass = 0u; fail_pass <= 4u; ++fail_pass) {
        clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
        reg_w(v, 0x120u, 1u);
        const uint32_t c0 = g_e2e_calls;
        g_inject_fail_at = fail_pass ? (c0 + fail_pass) : 0u;
        g_inject_partial_write = (fail_pass == 2u || fail_pass == 4u);
        reg_w(v, 0x080u, 0u);
        g_inject_fail_at = 0u; g_inject_partial_write = false;
        const uint32_t got_in = reg_r(v, 0x14Cu), got_out = reg_r(v, 0x15Cu);
        snap_rect(v, 72u, 72u, got_col, got_dep);
        if (got_in != ref36b_in || got_out != ref36b_out || memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
            fprintf(stderr, "FAIL Test36b[fail=%u]: in=%u/%u out=%u/%u dep mismatch\n", fail_pass, got_in, ref36b_in, got_out, ref36b_out);
            return 100;
        }
        if (fail_pass != 0u && memcmp(got_col, ref_col, sizeof(ref_col)) != 0) {
            fprintf(stderr, "FAIL Test36b[fail=%u]: rollback color mismatch px44=%04x/%04x\n",
                    fail_pass, got_col[4u * 72u + 4u], ref_col[4u * 72u + 4u]);
            return 101;
        }
        if (fail_pass == 0u && g_e2e_calls != c0 + 4u) {
            fprintf(stderr, "FAIL Test36b[ok]: expected 4-pass offload, got +%u\n", g_e2e_calls - c0);
            return 102;
        }
    }
    /* 36c: Clipped multi-sub-tri (n_sub=3) + diffuse alpha blend -> reject@2nd sub-tri must NOT double-blend! */
    reg_w(v, 0x108u, 0u);
    reg_w(v, 0x104u, 0u); /* untextured flat RED */
    reg_w(v, 0x020u, 255u << 12); reg_w(v, 0x024u, 0u); reg_w(v, 0x028u, 0u); reg_w(v, 0x030u, 128u << 12);
    reg_w(v, 0x040u, 0u); reg_w(v, 0x044u, 0u); reg_w(v, 0x048u, 0u); reg_w(v, 0x050u, 0u);
    reg_w(v, 0x060u, 0u); reg_w(v, 0x064u, 0u); reg_w(v, 0x068u, 0u); reg_w(v, 0x070u, 0u);
    reg_w(v, 0x118u, (8u << 16) | 48u); reg_w(v, 0x11Cu, (8u << 16) | 48u); /* clips 3 corners -> pentagon (3 sub-tris!) */
    reg_w(v, 0x110u, (1u << 9) | 1u); /* RGB_WR | FBZ_CLIPPING */
    reg_w(v, 0x10Cu, (1u << 4) | (1u << 8) | (5u << 12)); /* SRC_ALPHA, OM_SRC_ALPHA */
    clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x080u, 0u);
    snap_rect(v, 72u, 72u, ref_col, NULL);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
    const uint32_t c36c = g_e2e_calls;
    g_inject_fail_at = c36c + 2u; /* fail on 2nd of 3 sub-triangles! */
    g_inject_partial_write = true;
    reg_w(v, 0x080u, 0u);
    g_inject_fail_at = 0u; g_inject_partial_write = false;
    snap_rect(v, 72u, 72u, got_col, NULL);
    if (g_e2e_calls != c36c + 2u || memcmp(got_col, ref_col, sizeof(ref_col)) != 0) {
        fprintf(stderr, "FAIL Test36c (clipped blend mid-subtri rollback): calls=+%u px16=%04x/%04x\n",
                g_e2e_calls - c36c, got_col[16u * 72u + 16u], ref_col[16u * 72u + 16u]);
        return 103;
    }

    /* TEST 37 (P212): Exact MMIO Counters (fbiPixelsIn/Out/Chroma/ZFunc/AFunc) & SST_stipple Phase!
     * 37a: Non-32-divisible triangle (15x15 -> 120 px, 120%32=24) followed immediately by active rotating
     *      stipple draw (FBZ_STIPPLE without FBZ_STIPPLE_PATT) -> phase & rendered pixels match 86Box CPU!
     * 37b: Depth rejection (partial Z barrier) + Chroma rejection + Alpha-test rejection -> all 5 counters match!
     * 37c: Completely clipped triangle + stipple==0 -> exact pixels_in/out & stipple phase match! */
    reg_w(v, 0x118u, 640u); reg_w(v, 0x11Cu, 480u);
    reg_w(v, 0x10Cu, 0u); reg_w(v, 0x108u, 0u); reg_w(v, 0x104u, 0u);
    reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 0u);
    reg_w(v, 0x010u, 15u << 4); reg_w(v, 0x014u, 0u);
    reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 15u << 4);
    reg_w(v, 0x020u, 255u << 12); reg_w(v, 0x024u, 0u); reg_w(v, 0x028u, 0u);
    /* CPU reference for 37a: draw1 (RGB_WR only, stipple=0x12345678), then draw2 (RGB_WR | FBZ_STIPPLE rotating!) */
    clear_rect(v, 32u, 32u, 0x001Fu, 0x8000u);
    reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
    voodoo2_set_virgl_submit(v, NULL);
    reg_w(v, 0x110u, (1u << 9)); reg_w(v, 0x080u, 0u);
    const uint32_t r37a_in1 = reg_r(v, 0x14Cu), r37a_out1 = reg_r(v, 0x15Cu), r37a_st1 = reg_r(v, 0x140u);
    clear_rect(v, 32u, 32u, 0x001Fu, 0x8000u);
    reg_w(v, 0x110u, (1u << 9) | (1u << 2)); /* active rotating stipple inheriting phase from draw1! */
    reg_w(v, 0x080u, 0u);
    const uint32_t r37a_in2 = reg_r(v, 0x14Cu), r37a_out2 = reg_r(v, 0x15Cu), r37a_st2 = reg_r(v, 0x140u);
    snap_rect(v, 32u, 32u, ref_col, NULL);
    /* Now GPU offload for draw1 followed by rotating stipple draw2! */
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    clear_rect(v, 32u, 32u, 0x001Fu, 0x8000u);
    reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
    const uint32_t c37a = g_e2e_calls;
    reg_w(v, 0x110u, (1u << 9)); reg_w(v, 0x080u, 0u);
    const uint32_t g37a_in1 = reg_r(v, 0x14Cu), g37a_out1 = reg_r(v, 0x15Cu), g37a_st1 = reg_r(v, 0x140u);
    clear_rect(v, 32u, 32u, 0x001Fu, 0x8000u);
    reg_w(v, 0x110u, (1u << 9) | (1u << 2)); reg_w(v, 0x080u, 0u);
    const uint32_t g37a_in2 = reg_r(v, 0x14Cu), g37a_out2 = reg_r(v, 0x15Cu), g37a_st2 = reg_r(v, 0x140u);
    snap_rect(v, 32u, 32u, got_col, NULL);
    if (g_e2e_calls != c37a + 1u || g37a_in1 != r37a_in1 || g37a_out1 != r37a_out1 || g37a_st1 != r37a_st1 ||
        g37a_in2 != r37a_in2 || g37a_out2 != r37a_out2 || g37a_st2 != r37a_st2 ||
        memcmp(got_col, ref_col, 32u * 32u * sizeof(uint16_t)) != 0) {
        fprintf(stderr, "FAIL Test37a (non-32 stipple phase): calls=+%u in1=%u/%u st1=%08x/%08x in2=%u/%u out2=%u/%u st2=%08x/%08x\n",
                g_e2e_calls - c37a, g37a_in1, r37a_in1, g37a_st1, r37a_st1, g37a_in2, r37a_in2, g37a_out2, r37a_out2, g37a_st2, r37a_st2);
        return 104;
    }
    /* 37b: Partial depth fail + chromakey fail + alpha-test fail counters vs 86Box CPU! */
    reg_w(v, 0x010u, 32u << 4); reg_w(v, 0x01Cu, 32u << 4);
    tmu0_w(v, 0x30Cu, 0u); tmu0_w(v, 0x304u, (2u << 2) | (2u << 8));
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* RGB565 point */
    tmu0_w(v, 0x054u, 8u << 18); tmu0_w(v, 0x078u, 8u << 18); /* 32 px covers 64 texels */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, (tx < 32u) ? 0xF800F800u : 0x07E007E0u); /* RED left, GREEN right */
    reg_w(v, 0x104u, (1u << 27) | 1u);
    reg_w(v, 0x134u, 0x0000FF00u); /* GREEN chromakey */
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (1u << 5) | (1u << 1)); /* RGB_WR | Z_WR | DEPTH_EN | LESS | CHROMA */
    reg_w(v, 0x02Cu, 0x5000u << 12);
    /* Half depth barrier (y<8 -> Z=0x2000 fails LESS, y>=8 -> Z=0x8000 passes LESS) */
    clear_rect(v, 40u, 40u, 0x001Fu, 0x8000u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    for (uint32_t y = 0u; y < 8u; ++y)
        for (uint32_t x = 0u; x < 40u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x20002000u);
    reg_w(v, 0x114u, 0u);
    reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x0F0F0F0Fu);
    voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
    const uint32_t r37b[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    clear_rect(v, 40u, 40u, 0x001Fu, 0x8000u);
    reg_w(v, 0x114u, 15u | (2u << 6));
    for (uint32_t y = 0u; y < 8u; ++y)
        for (uint32_t x = 0u; x < 40u; x += 2u)
            voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, 0x20002000u);
    reg_w(v, 0x114u, 0u);
    reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x0F0F0F0Fu);
    const uint32_t c37b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    const uint32_t g37b[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
    if (g_e2e_calls != c37b + 1u || r37b[1] == 0u || r37b[2] == 0u || r37b[4] == 0u ||
        memcmp(g37b, r37b, sizeof(r37b)) != 0) {
        fprintf(stderr, "FAIL Test37b (depth+chroma counters): calls=+%u gpu=(%u,%u,%u,%u,%u,%08x) cpu=(%u,%u,%u,%u,%u,%08x)\n",
                g_e2e_calls - c37b, g37b[0], g37b[1], g37b[2], g37b[3], g37b[4], g37b[5],
                r37b[0], r37b[1], r37b[2], r37b[3], r37b[4], r37b[5]);
        return 105;
    }
    /* 37c: Alpha-test fail counter (varying iterA across triangle) vs 86Box CPU! */
    reg_w(v, 0x110u, (1u << 9)); /* chromakey & depth off */
    reg_w(v, 0x104u, (1u << 27) | 1u); /* a_sel=0 (iterA), tex decal */
    reg_w(v, 0x030u, 0u); reg_w(v, 0x050u, 16u << 12); reg_w(v, 0x070u, 0u); /* iterA 0..255 across x */
    reg_w(v, 0x10Cu, 1u | (4u << 1) | (128u << 24)); /* ALPHA_TEST GREATER 128 */
    reg_w(v, 0x120u, 1u); voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
    const uint32_t r37c_in = reg_r(v, 0x14Cu), r37c_af = reg_r(v, 0x158u), r37c_out = reg_r(v, 0x15Cu);
    reg_w(v, 0x120u, 1u); voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    const uint32_t c37c = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c37c + 1u || r37c_af == 0u || r37c_out == 0u ||
        reg_r(v, 0x14Cu) != r37c_in || reg_r(v, 0x158u) != r37c_af || reg_r(v, 0x15Cu) != r37c_out) {
        fprintf(stderr, "FAIL Test37c (alpha-test counters): calls=+%u in=%u/%u af=%u/%u out=%u/%u\n",
                g_e2e_calls - c37c, reg_r(v, 0x14Cu), r37c_in, reg_r(v, 0x158u), r37c_af, reg_r(v, 0x15Cu), r37c_out);
        return 106;
    }

    /* TEST 38 (P213): Textured Triangle + Non-Trivial Fixed 8x4 Stipple (FBZ_STIPPLE | FBZ_STIPPLE_PATT)!
     * 38a: Textured RGB565 (no depth) + 0xAA55AA55 -> GPU offload, exact RGB565, aux Z16 untouched, exact counters!
     * 38b: Textured RGB565 + LESS|DEPTH_WR + 0xAA55AA55 -> GPU offload, exact RGB565 + Z16 updated ONLY on passing stipple pixels!
     * 38c: 2-pass TMU0+TMU1 + LESS|DEPTH_WR + 0xAA55AA55 -> GPU offload (+2 submits), exact RGB565 + Z16 + no double counting!
     * 38d (NEGATIVE): Textured + ALWAYS|DEPTH_WR + 0xAA55AA55 -> safe fail-closed to 86Box CPU! */
    reg_w(v, 0x10Cu, 0u); reg_w(v, 0x050u, 0u); reg_w(v, 0x070u, 0u);
    reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x01Cu, 64u << 4);
    tmu0_w(v, 0x054u, 4u << 18); tmu0_w(v, 0x078u, 4u << 18);
    /* 4-quadrant textured RGB565 with odd 6-bit green (0x07A0, 0xF820) to prove ZERO 5-bit green loss! */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            const uint16_t c = (ty < 32u) ? ((tx < 32u) ? 0xF820u : 0x07A0u) : 0x005Fu;
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, (uint32_t)c | ((uint32_t)c << 16));
        }
    }
    reg_w(v, 0x140u, 0xAA55AA55u);
    /* 38a: No depth test */
    reg_w(v, 0x110u, (1u << 9) | (1u << 2) | (1u << 12)); /* RGB_WR | FBZ_STIPPLE | FBZ_STIPPLE_PATT */
    clear_rect(v, 72u, 72u, 0x001Fu, 0x7777u);
    reg_w(v, 0x120u, 1u); voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
    const uint32_t r38a_in = reg_r(v, 0x14Cu), r38a_out = reg_r(v, 0x15Cu);
    snap_rect(v, 72u, 72u, ref_col, ref_dep);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    clear_rect(v, 72u, 72u, 0x001Fu, 0x7777u);
    reg_w(v, 0x120u, 1u);
    const uint32_t c38a = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    snap_rect(v, 72u, 72u, got_col, got_dep);
    if (g_e2e_calls != c38a + 1u || reg_r(v, 0x14Cu) != r38a_in || reg_r(v, 0x15Cu) != r38a_out ||
        reg_r(v, 0x140u) != 0xAA55AA55u ||
        memcmp(got_col, ref_col, sizeof(ref_col)) != 0 || memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
        fprintf(stderr, "FAIL Test38a (textured 8x4 stipple): calls=+%u in=%u/%u out=%u/%u\n",
                g_e2e_calls - c38a, reg_r(v, 0x14Cu), r38a_in, reg_r(v, 0x15Cu), r38a_out);
        return 107;
    }
    /* 38b: Textured + LESS|DEPTH_WR + 8x4 stipple */
    reg_w(v, 0x02Cu, 0x3333u << 12);
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (1u << 5) | (1u << 2) | (1u << 12));
    clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
    reg_w(v, 0x120u, 1u); voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
    const uint32_t r38b_in = reg_r(v, 0x14Cu), r38b_out = reg_r(v, 0x15Cu);
    snap_rect(v, 72u, 72u, ref_col, ref_dep);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
    reg_w(v, 0x120u, 1u);
    const uint32_t c38b = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    snap_rect(v, 72u, 72u, got_col, got_dep);
    if (g_e2e_calls != c38b + 1u || reg_r(v, 0x14Cu) != r38b_in || reg_r(v, 0x15Cu) != r38b_out ||
        memcmp(got_col, ref_col, sizeof(ref_col)) != 0 || memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
        fprintf(stderr, "FAIL Test38b (textured 8x4 stipple+Z): calls=+%u in=%u/%u out=%u/%u\n",
                g_e2e_calls - c38b, reg_r(v, 0x14Cu), r38b_in, reg_r(v, 0x15Cu), r38b_out);
        return 108;
    }
    /* 38c: 2-pass TMU0+TMU1 + LESS|DEPTH_WR + 8x4 stipple */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0 + TMU1 */
    clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
    reg_w(v, 0x120u, 1u); voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
    const uint32_t r38c_in = reg_r(v, 0x14Cu), r38c_out = reg_r(v, 0x15Cu);
    snap_rect(v, 72u, 72u, ref_col, ref_dep);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    clear_rect(v, 72u, 72u, 0x001Fu, 0x8000u);
    reg_w(v, 0x120u, 1u);
    const uint32_t c38c = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    snap_rect(v, 72u, 72u, got_col, got_dep);
    if (g_e2e_calls != c38c + 2u || reg_r(v, 0x14Cu) != r38c_in || reg_r(v, 0x15Cu) != r38c_out ||
        memcmp(got_col, ref_col, sizeof(ref_col)) != 0 || memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
        fprintf(stderr, "FAIL Test38c (TMU0+TMU1 8x4 stipple+Z): calls=+%u in=%u/%u out=%u/%u\n",
                g_e2e_calls - c38c, reg_r(v, 0x14Cu), r38c_in, reg_r(v, 0x15Cu), r38c_out);
        return 109;
    }
    /* 38d (NEGATIVE): Textured + ALWAYS|DEPTH_WR + 8x4 stipple -> fails closed safely to 86Box CPU! */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (7u << 5) | (1u << 2) | (1u << 12));
    const uint32_t c38d = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    if (g_e2e_calls != c38d) {
        fprintf(stderr, "FAIL Test38d: textured ALWAYS|DEPTH_WR 8x4 stipple was offloaded!\n");
        return 110;
    }

    /* TEST 39 (P215): Standalone Equal-Depth Multi-Pass Regression (no external script dependency)!
     * TMU0 + TMU1 additive (0x8000 + 0x0010 = 0x8010), green background 0x07E0, startZ = 0x4000<<12,
     * RGB_WRITE | DEPTH_EN | DEPTH_WR, LESS & GREATER across initial Z16 = 0x3FFF, 0x4000, 0x4001.
     * On equal Z (0x4000), BOTH LESS and GREATER must reject the fragment (pixel stays 0x07E0, Z=0x4000)
     * while still completing via 2 GPU submits! */
    reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 0u);
    reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 0u);
    reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 64u << 4);
    reg_w(v, 0x02Cu, 0x4000u << 12); reg_w(v, 0x04Cu, 0u); reg_w(v, 0x06Cu, 0u);
    reg_w(v, 0x104u, (1u << 27) | 1u);
    reg_w(v, 0x108u, 0u); reg_w(v, 0x10Cu, 0u);
    tmu0_w(v, 0x034u, 0u); tmu0_w(v, 0x038u, 0u);
    tmu0_w(v, 0x054u, 4u << 18); tmu0_w(v, 0x058u, 0u);
    tmu0_w(v, 0x074u, 0u);       tmu0_w(v, 0x078u, 4u << 18);
    tmu1_w(v, 0x034u, 0u); tmu1_w(v, 0x038u, 0u);
    tmu1_w(v, 0x054u, 4u << 18); tmu1_w(v, 0x058u, 0u);
    tmu1_w(v, 0x074u, 0u);       tmu1_w(v, 0x078u, 4u << 18);
    tmu0_w(v, 0x30Cu, 0u); tmu0_w(v, 0x304u, (2u << 2) | (2u << 8));
    tmu1_w(v, 0x30Cu, 0x10000u); tmu1_w(v, 0x304u, (2u << 2) | (2u << 8));
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 18) | (1u << 6) | (1u << 7)); /* RGB565 TMU0 + TMU1 additive */
    tmu1_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7)); /* RGB565 local */
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x80008000u); /* dark red 0x8000 */
            voodoo2_write(v, BAR + 0xA00000u + 0x80000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x00100010u); /* dark blue 0x0010 */
        }
    }
    const uint32_t p39_cmps[2] = { 1u, 4u }; /* LESS, GREATER */
    const uint16_t p39_zs[3] = { 0x3FFFu, 0x4000u, 0x4001u };
    for (unsigned ci = 0u; ci < 2u; ++ci) {
        for (unsigned zi = 0u; zi < 3u; ++zi) {
            const uint32_t cmp = p39_cmps[ci];
            const uint16_t init_z = p39_zs[zi];
            reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (cmp << 5));
            clear_rect(v, 72u, 72u, 0x07E0u, init_z);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
            voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
            const uint32_t r39_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect(v, 72u, 72u, ref_col, ref_dep);
            voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            clear_rect(v, 72u, 72u, 0x07E0u, init_z);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
            const uint32_t c39 = g_e2e_calls;
            reg_w(v, 0x080u, 0u);
            const uint32_t g39_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect(v, 72u, 72u, got_col, got_dep);
            const uint16_t expect_px = ((cmp == 1u && init_z > 0x4000u) || (cmp == 4u && init_z < 0x4000u)) ? 0x8010u : 0x07E0u;
            if (g_e2e_calls != c39 + 2u || got_col[4u * 72u + 4u] != expect_px ||
                memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
                memcmp(g39_mm, r39_mm, sizeof(r39_mm)) != 0) {
                fprintf(stderr, "FAIL Test39 (P215 cmp=%u init_z=%04x): calls=+%u px=%04x/%04x z=%04x/%04x\n",
                        cmp, init_z, g_e2e_calls - c39, got_col[4u * 72u + 4u], ref_col[4u * 72u + 4u],
                        got_dep[4u * 72u + 4u], ref_dep[4u * 72u + 4u]);
                return 111;
            }
        }
    }

    /* TEST 40 (P216): Mixed </==/> Z16 in ONE Triangle + All 8 Comparators (DEPTH_WR On/Off)
     * + Stipple/Chromakey Pass-1 Rejections + Trilinear & Fog Multi-Pass + Rollback/Partial-Write! */
    /* 40a: All 8 depth comparators x DEPTH_WR={0,1} over mixed Z16 bands (x<16: 0x3FFF, x<32: 0x4000, x>=32: 0x4001) */
    for (uint32_t dwr = 0u; dwr < 2u; ++dwr) {
        for (uint32_t cmp = 0u; cmp < 8u; ++cmp) {
            reg_w(v, 0x110u, (1u << 9) | (dwr ? (1u << 10) : 0u) | (1u << 4) | (cmp << 5));
            for (unsigned pass = 0u; pass < 2u; ++pass) {
                clear_rect(v, 72u, 72u, 0x07E0u, 0x4001u);
                reg_w(v, 0x114u, 15u | (2u << 6));
                for (uint32_t y = 0u; y < 72u; ++y) {
                    for (uint32_t x = 0u; x < 32u; x += 2u) {
                        const uint32_t zv = (x < 16u) ? 0x3FFF3FFFu : 0x40004000u;
                        voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, zv);
                    }
                }
                reg_w(v, 0x114u, 0u);
                reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0xA5A5A5A5u);
                if (pass == 0u) {
                    voodoo2_set_virgl_submit(v, NULL);
                    reg_w(v, 0x080u, 0u);
                    snap_rect(v, 72u, 72u, ref_col, ref_dep);
                    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
                } else {
                    const uint32_t c40a = g_e2e_calls;
                    reg_w(v, 0x080u, 0u);
                    snap_rect(v, 72u, 72u, got_col, got_dep);
                    if (g_e2e_calls != c40a + 2u ||
                        memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                        memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
                        fprintf(stderr, "FAIL Test40a (mixed Z cmp=%u dwr=%u): calls=+%u\n", cmp, dwr, g_e2e_calls - c40a);
                        return 112;
                    }
                }
            }
            /* Re-check exact MMIO counters & stipple phase for this (cmp, dwr) */
            const uint32_t g40_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            clear_rect(v, 72u, 72u, 0x07E0u, 0x4001u);
            reg_w(v, 0x114u, 15u | (2u << 6));
            for (uint32_t y = 0u; y < 72u; ++y)
                for (uint32_t x = 0u; x < 32u; x += 2u)
                    voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, (x < 16u) ? 0x3FFF3FFFu : 0x40004000u);
            reg_w(v, 0x114u, 0u);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0xA5A5A5A5u);
            voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
            const uint32_t r40_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            if (memcmp(g40_mm, r40_mm, sizeof(r40_mm)) != 0) {
                fprintf(stderr, "FAIL Test40a MMIO (cmp=%u dwr=%u): gpu=(%u,%u,%u,%u,%u,%08x) cpu=(%u,%u,%u,%u,%u,%08x)\n",
                        cmp, dwr, g40_mm[0], g40_mm[1], g40_mm[2], g40_mm[3], g40_mm[4], g40_mm[5],
                        r40_mm[0], r40_mm[1], r40_mm[2], r40_mm[3], r40_mm[4], r40_mm[5]);
                return 113;
            }
        }
    }

    /* 40b: Pass-1 rejection by fixed 8x4 stipple + TMU0+TMU1 AND chromakey + FOG_CONSTANT over mixed Z! */
    for (unsigned ci = 0u; ci < 2u; ++ci) {
        const uint32_t cmp = p39_cmps[ci];
        reg_w(v, 0x140u, 0xAA55AA55u);
        reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (cmp << 5) | (1u << 2) | (1u << 12));
        for (unsigned pass = 0u; pass < 2u; ++pass) {
            clear_rect(v, 72u, 72u, 0x07E0u, 0x4001u);
            reg_w(v, 0x114u, 15u | (2u << 6));
            for (uint32_t y = 0u; y < 72u; ++y)
                for (uint32_t x = 0u; x < 32u; x += 2u)
                    voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, (x < 16u) ? 0x3FFF3FFFu : 0x40004000u);
            reg_w(v, 0x114u, 0u);
            reg_w(v, 0x120u, 1u);
            if (pass == 0u) {
                voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
                snap_rect(v, 72u, 72u, ref_col, ref_dep);
                voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            } else {
                const uint32_t c40b = g_e2e_calls;
                reg_w(v, 0x080u, 0u);
                snap_rect(v, 72u, 72u, got_col, got_dep);
                if (g_e2e_calls != c40b + 2u ||
                    memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                    memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
                    fprintf(stderr, "FAIL Test40b1 (mixed Z + stipple + TMU0+TMU1 cmp=%u): calls=+%u\n", cmp, g_e2e_calls - c40b);
                    return 114;
                }
            }
        }
    }
    /* 40b2: Point chromakey + FOG_CONSTANT (2-pass) over mixed Z with LESS & LEQUAL */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, (ty < 32u) ? 0x80008000u : 0xF81FF81Fu); /* RED top, MAGENTA key bottom */
    reg_w(v, 0x134u, 0x00FF00FFu); /* MAGENTA chromakey */
    reg_w(v, 0x108u, 0x01u | 0x20u); /* FOG_ENABLE | FOG_CONSTANT (bit 5) */
    reg_w(v, 0x12Cu, 0x00000040u); /* blue fog constant */
    const uint32_t ck_cmps[2] = { 1u, 3u }; /* LESS, LEQUAL */
    for (unsigned ci = 0u; ci < 2u; ++ci) {
        const uint32_t cmp = ck_cmps[ci];
        reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (cmp << 5) | (1u << 1)); /* CHROMA */
        for (unsigned pass = 0u; pass < 2u; ++pass) {
            clear_rect(v, 72u, 72u, 0x07E0u, 0x4001u);
            reg_w(v, 0x114u, 15u | (2u << 6));
            for (uint32_t y = 0u; y < 72u; ++y)
                for (uint32_t x = 0u; x < 32u; x += 2u)
                    voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, (x < 16u) ? 0x3FFF3FFFu : 0x40004000u);
            reg_w(v, 0x114u, 0u);
            reg_w(v, 0x120u, 1u);
            if (pass == 0u) {
                voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
                snap_rect(v, 72u, 72u, ref_col, ref_dep);
                voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            } else {
                const uint32_t c40b2 = g_e2e_calls;
                reg_w(v, 0x080u, 0u);
                snap_rect(v, 72u, 72u, got_col, got_dep);
                if (g_e2e_calls != c40b2 + 2u ||
                    memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                    memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
                    fprintf(stderr, "FAIL Test40b2 (mixed Z + chromakey + FOG_CONSTANT cmp=%u): calls=+%u\n", cmp, g_e2e_calls - c40b2);
                    return 115;
                }
            }
        }
    }

    /* 40c: 2-pass Trilinear mipmap AND 4-pass TMU0+TMU1+colored fog over mixed Z (LESS & GREATER)! */
    /* 40c1: 4-pass TMU0+TMU1 additive + colored fog (FOG_ALPHA) over mixed Z */
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x80008000u);
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0 + TMU1 additive */
    reg_w(v, 0x108u, 0x01u | 0x08u); /* FOG_ENABLE | FOG_ALPHA */
    reg_w(v, 0x12Cu, 0x004080C0u);   /* non-zero colored fog */
    reg_w(v, 0x030u, 128u << 12); reg_w(v, 0x050u, 0u); reg_w(v, 0x070u, 0u);
    for (unsigned ci = 0u; ci < 2u; ++ci) {
        const uint32_t cmp = p39_cmps[ci];
        reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (cmp << 5));
        for (unsigned pass = 0u; pass < 2u; ++pass) {
            clear_rect(v, 72u, 72u, 0x07E0u, 0x4001u);
            reg_w(v, 0x114u, 15u | (2u << 6));
            for (uint32_t y = 0u; y < 72u; ++y)
                for (uint32_t x = 0u; x < 32u; x += 2u)
                    voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, (x < 16u) ? 0x3FFF3FFFu : 0x40004000u);
            reg_w(v, 0x114u, 0u);
            reg_w(v, 0x120u, 1u);
            if (pass == 0u) {
                voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
                snap_rect(v, 72u, 72u, ref_col, ref_dep);
                voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            } else {
                const uint32_t c40c1 = g_e2e_calls;
                reg_w(v, 0x080u, 0u);
                snap_rect(v, 72u, 72u, got_col, got_dep);
                if (g_e2e_calls != c40c1 + 4u ||
                    memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                    memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
                    fprintf(stderr, "FAIL Test40c1 (mixed Z 4-pass TMU0+TMU1+fog cmp=%u): calls=+%u\n", cmp, g_e2e_calls - c40c1);
                    return 116;
                }
            }
        }
    }
    /* 40c2: 2-pass Trilinear mipmap (true 2-TMU split hardware trilinear: TMU0 even LOD0=RED + TMU1 odd LOD1=BLUE) over mixed Z! */
    reg_w(v, 0x108u, 0u);
    tmu0_w(v, 0x30Cu, 0u);
    tmu1_w(v, 0x30Cu, 0u);
    tmu0_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19)); /* TMU0: lod 0..2, LOD_SPLIT */
    tmu1_w(v, 0x304u, (0u << 2) | (2u << 8) | (1u << 19) | (1u << 18)); /* TMU1: LOD_SPLIT | LOD_ODD */
    tmu1_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 13) | (5u << 14) | (1u << 17) | (1u << 18) | (1u << 6) | (1u << 7) | (1u << 30));
    tmu0_w(v, 0x054u, 3u << 17); tmu0_w(v, 0x078u, 3u << 17);
    tmu1_w(v, 0x054u, 3u << 17); tmu1_w(v, 0x078u, 3u << 17);
    for (uint32_t ty = 0u; ty < 256u; ++ty)
        for (uint32_t tx = 0u; tx < 256u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (ty << 9) + (tx << 1), 4u, 0xF800F800u); /* TMU0 LOD0 RED */
    for (uint32_t ty = 0u; ty < 128u; ++ty)
        for (uint32_t tx = 0u; tx < 128u; tx += 2u)
            voodoo2_write(v, BAR + 0xA00000u + (1u << 17) + (ty << 9) + (tx << 1), 4u, 0x001F001Fu); /* TMU1 LOD1 BLUE */
    for (unsigned ci = 0u; ci < 2u; ++ci) {
        const uint32_t cmp = p39_cmps[ci];
        reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (cmp << 5));
        for (unsigned pass = 0u; pass < 2u; ++pass) {
            clear_rect(v, 72u, 72u, 0x07E0u, 0x4001u);
            reg_w(v, 0x114u, 15u | (2u << 6));
            for (uint32_t y = 0u; y < 72u; ++y)
                for (uint32_t x = 0u; x < 32u; x += 2u)
                    voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, (x < 16u) ? 0x3FFF3FFFu : 0x40004000u);
            reg_w(v, 0x114u, 0u);
            reg_w(v, 0x120u, 1u);
            if (pass == 0u) {
                voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
                snap_rect(v, 72u, 72u, ref_col, ref_dep);
                voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            } else {
                const uint32_t c40c2 = g_e2e_calls;
                reg_w(v, 0x080u, 0u);
                snap_rect(v, 72u, 72u, got_col, got_dep);
                if (g_e2e_calls != c40c2 + 2u || memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0) {
                    fprintf(stderr, "FAIL Test40c2 (mixed Z trilinear cmp=%u): calls=+%u\n", cmp, g_e2e_calls - c40c2);
                    return 117;
                }
                /* Verify equal-Z band (x=20,y=4) untouched (0x07E0), wrong-side band untouched, accepted band blended! */
                for (uint32_t y = 0u; y < 72u; ++y) {
                    for (uint32_t x = 0u; x < 72u; ++x) {
                        const uint16_t gc = got_col[y * 72u + x], rc = ref_col[y * 72u + x];
                        if (rc == 0x07E0u) {
                            if (gc != 0x07E0u) {
                                fprintf(stderr, "FAIL Test40c2 rejected pixel (%u,%u) mutated: got=%04x exp=07e0 (cmp=%u)\n", x, y, gc, cmp);
                                return 118;
                            }
                        } else {
                            const int dr = (int)((gc >> 11) & 31u) - (int)((rc >> 11) & 31u);
                            const int db = (int)(gc & 31u) - (int)(rc & 31u);
                            if (dr < -2 || dr > 2 || db < -2 || db > 2) {
                                fprintf(stderr, "FAIL Test40c2 accepted pixel (%u,%u): got=%04x ref=%04x\n", x, y, gc, rc);
                                return 119;
                            }
                        }
                    }
                }
            }
        }
    }

    /* 40d: 2nd-call rejection AND partial-write failure rollback over mixed </==/> Z16! */
    tmu0_w(v, 0x30Cu, 0u); tmu1_w(v, 0x30Cu, 0x10000u);
    tmu0_w(v, 0x304u, (2u << 2) | (2u << 8));
    tmu1_w(v, 0x304u, (2u << 2) | (2u << 8));
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 18) | (1u << 6) | (1u << 7));
    tmu1_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    tmu0_w(v, 0x054u, 4u << 18); tmu0_w(v, 0x078u, 4u << 18);
    tmu1_w(v, 0x054u, 4u << 18); tmu1_w(v, 0x078u, 4u << 18);
    for (uint32_t ty = 0u; ty < 64u; ++ty)
        for (uint32_t tx = 0u; tx < 64u; tx += 2u)
            voodoo2_write(v, BAR + 0x800000u + (2u << 17) + (ty << 9) + (tx << 1), 4u, 0x80008000u);
    for (unsigned ci = 0u; ci < 2u; ++ci) {
        const uint32_t cmp = p39_cmps[ci];
        reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (cmp << 5));
        clear_rect(v, 72u, 72u, 0x07E0u, 0x4001u);
        reg_w(v, 0x114u, 15u | (2u << 6));
        for (uint32_t y = 0u; y < 72u; ++y)
            for (uint32_t x = 0u; x < 32u; x += 2u)
                voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, (x < 16u) ? 0x3FFF3FFFu : 0x40004000u);
        reg_w(v, 0x114u, 0u);
        reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
        voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
        const uint32_t r40d_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
        snap_rect(v, 72u, 72u, ref_col, ref_dep);
        voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
        for (unsigned partial = 0u; partial < 2u; ++partial) {
            clear_rect(v, 72u, 72u, 0x07E0u, 0x4001u);
            reg_w(v, 0x114u, 15u | (2u << 6));
            for (uint32_t y = 0u; y < 72u; ++y)
                for (uint32_t x = 0u; x < 32u; x += 2u)
                    voodoo2_write(v, BAR + 0x400000u + y * 2048u + x * 2u, 4u, (x < 16u) ? 0x3FFF3FFFu : 0x40004000u);
            reg_w(v, 0x114u, 0u);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
            g_inject_fail_at = g_e2e_calls + 2u;
            g_inject_partial_write = (partial != 0u);
            reg_w(v, 0x080u, 0u);
            g_inject_fail_at = 0u;
            g_inject_partial_write = false;
            const uint32_t g40d_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect(v, 72u, 72u, got_col, got_dep);
            if (memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
                memcmp(g40d_mm, r40d_mm, sizeof(r40d_mm)) != 0) {
                fprintf(stderr, "FAIL Test40d (mixed Z rollback cmp=%u partial=%u)\n", cmp, partial);
                return 120;
            }
        }
    }

    /* TEST 41 (P218): Standalone Z-Gradient Multi-Pass Regression (no external script dependency)!
     * TMU0+TMU1 additive, (0,0)-(64,0)-(0,64), green 0x07E0, startZ=0x4000<<12, dZdX=2<<12, dZdY=0,
     * RGB_WRITE|DEPTH_EN|DEPTH_WR, initial Z16 = 0x4007, 0x4008, 0x4009 for LESS & GREATER.
     * At (4,4), incoming Z is 0x4008 (NOT 0x4009!); full 72x72 color, Z16, MMIO & submits==2 vs CPU! */
    reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 0u);
    reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 0u);
    reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 64u << 4);
    reg_w(v, 0x02Cu, 0x4000u << 12);
    reg_w(v, 0x04Cu, 2u << 12);
    reg_w(v, 0x06Cu, 0u);
    reg_w(v, 0x104u, (1u << 27) | 1u);
    reg_w(v, 0x108u, 0u); reg_w(v, 0x10Cu, 0u);
    const uint16_t p41_zs[3] = { 0x4007u, 0x4008u, 0x4009u };
    for (unsigned ci = 0u; ci < 2u; ++ci) {
        const uint32_t cmp = p39_cmps[ci];
        reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (cmp << 5));
        for (unsigned zi = 0u; zi < 3u; ++zi) {
            const uint16_t init_z = p41_zs[zi];
            clear_rect(v, 72u, 72u, 0x07E0u, init_z);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
            voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
            const uint32_t r41_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect(v, 72u, 72u, ref_col, ref_dep);
            voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            clear_rect(v, 72u, 72u, 0x07E0u, init_z);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
            const uint32_t c41 = g_e2e_calls;
            reg_w(v, 0x080u, 0u);
            const uint32_t g41_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect(v, 72u, 72u, got_col, got_dep);
            const bool acc = (cmp == 1u) ? (init_z > 0x4008u) : (init_z < 0x4008u);
            const uint16_t exp_c = acc ? 0x8010u : 0x07E0u;
            const uint16_t exp_z = acc ? 0x4008u : init_z;
            if (g_e2e_calls != c41 + 2u || got_col[4u * 72u + 4u] != exp_c || got_dep[4u * 72u + 4u] != exp_z ||
                memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
                memcmp(g41_mm, r41_mm, sizeof(r41_mm)) != 0) {
                fprintf(stderr, "FAIL Test41 (P218 cmp=%u init_z=%04x): calls=+%u px=%04x/%04x z=%04x/%04x\n",
                        cmp, init_z, g_e2e_calls - c41, got_col[4u * 72u + 4u], ref_col[4u * 72u + 4u],
                        got_dep[4u * 72u + 4u], ref_dep[4u * 72u + 4u]);
                return 121;
            }
        }
    }

    /* TEST 42 (P219): Positive, Negative, Odd, Fractional X/Y, Combined-Axis, Constant, PARAM_ADJUST,
     * Clamped-Vertex, DEPTH_WR=0/1, All 8 Comparators, Clipping & Rollback Z-Gradient Matrix! */
    static const struct {
        const char *name;
        uint32_t start_z;
        int32_t dzdx;
        int32_t dzdy;
        uint16_t init_z;
        bool param_adjust;
    } p42_grads[] = {
        { "const_ctrl",       0x4000u << 12,            0,             0, 0x4000u, false },
        { "pos_even_x",       0x4000u << 12,     2 << 12,             0, 0x4020u, false },
        { "pos_odd_x",        0x4000u << 12,     1 << 12,             0, 0x4010u, false },
        { "neg_even_x",       0x4080u << 12,   -(2 << 12),            0, 0x4060u, false },
        { "neg_odd_x",        0x4080u << 12,   -(1 << 12),            0, 0x4070u, false },
        { "pos_even_y",       0x4000u << 12,            0,      2 << 12, 0x4020u, false },
        { "neg_odd_y",        0x4080u << 12,            0,    -(1 << 12), 0x4070u, false },
        { "frac_pos_x",  (0x4000u << 12)+0xC00u,  0x0800,             0, 0x4008u, false },
        { "frac_neg_x",  (0x4020u << 12)+0x400u, -0x0800,             0, 0x4018u, false },
        { "frac_third_xy",(0x4000u << 12)+0x555u, 0x0555,       -0x0333, 0x4002u, false },
        { "comb_int_xy",      0x4040u << 12,     2 << 12,     -(2 << 12), 0x4040u, false },
        { "comb_frac_xy", (0x4040u << 12)+0x900u, 0x0900,       -0x0700, 0x4040u, false },
        { "param_adj_xy",     0x4040u << 12,     2 << 12,     -(1 << 12), 0x4044u, true  },
        { "vtx_clamp_lo",               0u,      2 << 12,             0, 0x0010u, false },
    };
    for (unsigned gi = 0u; gi < (unsigned)(sizeof(p42_grads) / sizeof(p42_grads[0])); ++gi) {
        reg_w(v, 0x02Cu, p42_grads[gi].start_z);
        reg_w(v, 0x04Cu, (uint32_t)p42_grads[gi].dzdx);
        reg_w(v, 0x06Cu, (uint32_t)p42_grads[gi].dzdy);
        reg_w(v, 0x104u, (1u << 27) | 1u | (p42_grads[gi].param_adjust ? (1u << 26) : 0u));
        for (uint32_t dwr = 0u; dwr < 2u; ++dwr) {
            for (unsigned ci = 0u; ci < 2u; ++ci) {
                const uint32_t cmp = p39_cmps[ci]; /* LESS, GREATER */
                reg_w(v, 0x110u, (1u << 9) | (dwr ? (1u << 10) : 0u) | (1u << 4) | (cmp << 5));
                clear_rect(v, 72u, 72u, 0x07E0u, p42_grads[gi].init_z);
                reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0xA5A5A5A5u);
                voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
                const uint32_t r42_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
                snap_rect(v, 72u, 72u, ref_col, ref_dep);
                voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
                clear_rect(v, 72u, 72u, 0x07E0u, p42_grads[gi].init_z);
                reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0xA5A5A5A5u);
                const uint32_t c42 = g_e2e_calls;
                reg_w(v, 0x080u, 0u);
                const uint32_t g42_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
                snap_rect(v, 72u, 72u, got_col, got_dep);
                if (g_e2e_calls != c42 + 2u ||
                    memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                    memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
                    memcmp(g42_mm, r42_mm, sizeof(r42_mm)) != 0) {
                    fprintf(stderr, "FAIL Test42a (%s cmp=%u dwr=%u): calls=+%u\n",
                            p42_grads[gi].name, cmp, dwr, g_e2e_calls - c42);
                    return 122;
                }
            }
        }
    }
    /* 42b: All 8 comparators x DEPTH_WR={0,1} + FBZ_CLIPPING [8..52]x[6..50] on fractional combined-axis Z! */
    reg_w(v, 0x104u, (1u << 27) | 1u);
    reg_w(v, 0x02Cu, (0x4040u << 12) + 0x900u);
    reg_w(v, 0x04Cu, 0x0900u);
    reg_w(v, 0x06Cu, (uint32_t)(-(int32_t)0x0700));
    reg_w(v, 0x118u, (8u << 16) | 52u);
    reg_w(v, 0x11Cu, (6u << 16) | 50u);
    for (uint32_t dwr = 0u; dwr < 2u; ++dwr) {
        for (uint32_t cmp = 0u; cmp < 8u; ++cmp) {
            reg_w(v, 0x110u, 1u | (1u << 9) | (dwr ? (1u << 10) : 0u) | (1u << 4) | (cmp << 5));
            clear_rect(v, 72u, 72u, 0x07E0u, 0x4040u);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x336699CCu);
            voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
            const uint32_t r42b_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect(v, 72u, 72u, ref_col, ref_dep);
            voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            clear_rect(v, 72u, 72u, 0x07E0u, 0x4040u);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x336699CCu);
            const uint32_t c42b = g_e2e_calls;
            reg_w(v, 0x080u, 0u);
            const uint32_t g42b_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect(v, 72u, 72u, got_col, got_dep);
            if (g_e2e_calls <= c42b ||
                memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
                memcmp(g42b_mm, r42b_mm, sizeof(r42b_mm)) != 0) {
                fprintf(stderr, "FAIL Test42b (clipped frac Z cmp=%u dwr=%u): calls=+%u\n", cmp, dwr, g_e2e_calls - c42b);
                return 123;
            }
        }
    }
    /* 42c: Mid-draw failure rollback (reject 2nd submit + partial write) on BOTH exact-int and fractional Z gradients! */
    reg_w(v, 0x118u, 640u); reg_w(v, 0x11Cu, 480u);
    for (unsigned mode = 0u; mode < 2u; ++mode) {
        reg_w(v, 0x02Cu, mode ? ((0x4040u << 12) + 0x900u) : (0x4000u << 12));
        reg_w(v, 0x04Cu, mode ? 0x0900u : (2u << 12));
        reg_w(v, 0x06Cu, mode ? (uint32_t)(-(int32_t)0x0700) : 0u);
        const uint16_t init_z = mode ? 0x4040u : 0x4008u;
        reg_w(v, 0x110u, (1u << 9) | (1u << 10) | (1u << 4) | (4u << 5)); /* GREATER|DEPTH_WR */
        clear_rect(v, 72u, 72u, 0x07E0u, init_z);
        reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
        voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
        const uint32_t r42c_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
        snap_rect(v, 72u, 72u, ref_col, ref_dep);
        voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
        for (unsigned partial = 0u; partial < 2u; ++partial) {
            clear_rect(v, 72u, 72u, 0x07E0u, init_z);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
            g_inject_fail_at = g_e2e_calls + 2u;
            g_inject_partial_write = (partial != 0u);
            reg_w(v, 0x080u, 0u);
            g_inject_fail_at = 0u;
            g_inject_partial_write = false;
            const uint32_t g42c_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect(v, 72u, 72u, got_col, got_dep);
            if (memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
                memcmp(g42c_mm, r42c_mm, sizeof(r42c_mm)) != 0) {
                fprintf(stderr, "FAIL Test42c (Z-gradient rollback mode=%u partial=%u)\n", mode, partial);
                return 124;
            }
        }
    }

    /* TEST 43 (P221): Standalone permanent FBZ_Y_ORIGIN (1<<17) boundary + dZdY={0,1,2}<<12 regression
     * (no external script dependency; covers full 72x72 color/Z16/MMIO + covered rows + (0,479) == 8010/4000). */
    reg_w(v, 0x104u, (1u << 27) | 1u);
    reg_w(v, 0x10Cu, 0u); reg_w(v, 0x108u, 0u);
    reg_w(v, 0x118u, 640u); reg_w(v, 0x11Cu, 480u);
    reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 0u);
    reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 0u);
    reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 64u << 4);
    tmu0_w(v, 0x034u, 0u); tmu0_w(v, 0x038u, 0u); tmu0_w(v, 0x054u, 4u << 18); tmu0_w(v, 0x058u, 0u); tmu0_w(v, 0x074u, 0u); tmu0_w(v, 0x078u, 4u << 18);
    tmu1_w(v, 0x034u, 0u); tmu1_w(v, 0x038u, 0u); tmu1_w(v, 0x054u, 4u << 18); tmu1_w(v, 0x058u, 0u); tmu1_w(v, 0x074u, 0u); tmu1_w(v, 0x078u, 4u << 18);
    for (uint32_t flip = 0u; flip < 2u; ++flip) {
        const uint32_t y0_win = flip ? 408u : 0u;
        for (uint32_t dy = 0u; dy < 3u; ++dy) {
            reg_w(v, 0x02Cu, 0x4000u << 12);
            reg_w(v, 0x04Cu, 0u);
            reg_w(v, 0x06Cu, dy << 12);
            reg_w(v, 0x110u, (flip << 17) | (1u << 9) | (1u << 10) | (1u << 4) | (4u << 5));
            clear_rect_y(v, y0_win, 72u, 72u, 0x07E0u, 0x3FFFu);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
            voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
            const uint32_t r43_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect_y(v, y0_win, 72u, 72u, ref_col, ref_dep);

            voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            clear_rect_y(v, y0_win, 72u, 72u, 0x07E0u, 0x3FFFu);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
            const uint32_t c43 = g_e2e_calls;
            reg_w(v, 0x080u, 0u);
            const uint32_t g43_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect_y(v, y0_win, 72u, 72u, got_col, got_dep);

            const uint32_t bot_r = flip ? 71u : 0u; /* row 479 when flip=1, row 0 when flip=0 */
            const uint32_t out_r = flip ? 7u : 64u; /* row 415 when flip=1, row 64 when flip=0 */
            if (g_e2e_calls != c43 + 2u || r43_mm[0] != 2016u || r43_mm[4] != 2016u ||
                got_col[bot_r * 72u + 0u] != 0x8010u || got_dep[bot_r * 72u + 0u] != 0x4000u ||
                got_col[out_r * 72u + 0u] != 0x07E0u || got_dep[out_r * 72u + 0u] != 0x3FFFu ||
                memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
                memcmp(g43_mm, r43_mm, sizeof(r43_mm)) != 0) {
                fprintf(stderr, "FAIL Test43 (P221 flip=%u dZdY=%u): calls=+%u bot=%04x/%04x out=%04x/%04x\n",
                        flip, dy, g_e2e_calls - c43,
                        got_col[bot_r * 72u], got_dep[bot_r * 72u],
                        got_col[out_r * 72u], got_dep[out_r * 72u]);
                return 125;
            }
        }
    }

    /* TEST 44 (P222): Exhaustive FBZ_Y_ORIGIN verification across shared edges, boundary H, subpixel
     * vertices, clipping, non-uniform texture, 8x4 stipple (untextured & textured), pos/neg X/Y
     * gradients, partial writes, and mid-draw failure rollback vs 86Box CPU. */
    /* 44a1: Shared diagonal edge of two triangles (0,0)-(64,0)-(0,64) & (64,0)-(64,64)-(0,64)
     * with additive/diffuse-alpha blend (zero cracks & zero double-blends over [0..63]x[416..479]). */
    reg_w(v, 0x104u, 0u); /* flat/Gouraud RGB */
    reg_w(v, 0x020u, 200u << 12); reg_w(v, 0x024u, 80u << 12); reg_w(v, 0x028u, 40u << 12); reg_w(v, 0x030u, 128u << 12);
    reg_w(v, 0x040u, 0u); reg_w(v, 0x044u, 0u); reg_w(v, 0x048u, 0u); reg_w(v, 0x050u, 0u);
    reg_w(v, 0x060u, 0u); reg_w(v, 0x064u, 0u); reg_w(v, 0x068u, 0u); reg_w(v, 0x070u, 0u);
    reg_w(v, 0x10Cu, (1u << 4) | (1u << 8) | (5u << 12)); /* alpha blend SRC_ALPHA, INV_SRC_ALPHA */
    reg_w(v, 0x110u, (1u << 17) | (1u << 9));
    for (unsigned pass = 0u; pass < 2u; ++pass) {
        clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, 0x3FFFu);
        reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x55AA33CCu);
        voodoo2_set_virgl_submit(v, pass ? e2e_wgpu_submit : NULL);
        const uint32_t c_s = g_e2e_calls;
        reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 0u);
        reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 0u);
        reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 64u << 4);
        reg_w(v, 0x080u, 0u);
        reg_w(v, 0x008u, 64u << 4); reg_w(v, 0x00Cu, 0u);
        reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 64u << 4);
        reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 64u << 4);
        reg_w(v, 0x080u, 0u);
        if (pass == 0u) {
            snap_rect_y(v, 408u, 72u, 72u, ref_col, ref_dep);
        } else {
            snap_rect_y(v, 408u, 72u, 72u, got_col, got_dep);
            if (g_e2e_calls != c_s + 2u ||
                memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                reg_r(v, 0x14Cu) != 4096u || reg_r(v, 0x15Cu) != 4096u) {
                fprintf(stderr, "FAIL Test44a1 (shared diag edge Y-flip): calls=+%u in=%u out=%u\n",
                        g_e2e_calls - c_s, reg_r(v, 0x14Cu), reg_r(v, 0x15Cu));
                return 126;
            }
            /* Verify exact covered rows [416..479] -> r in [8..71], surround r in [0..7] untouched! */
            for (uint32_t r = 0u; r < 72u; ++r) {
                for (uint32_t x = 0u; x < 72u; ++x) {
                    const bool inside = (r >= 8u && x < 64u);
                    if ((got_col[r * 72u + x] != 0x07E0u) != inside) {
                        fprintf(stderr, "FAIL Test44a1 coverage at (%u,%u)\n", x, 408u + r);
                        return 126;
                    }
                }
            }
        }
    }
    /* 44a2: Shared horizontal integer edge y=32 + boundary vertex y=480<<4 (maps to screen row 0)! */
    reg_w(v, 0x10Cu, 0u);
    for (unsigned pass = 0u; pass < 2u; ++pass) {
        clear_rect_y(v, 0u, 72u, 72u, 0x07E0u, 0x3FFFu);
        reg_w(v, 0x120u, 1u);
        voodoo2_set_virgl_submit(v, pass ? e2e_wgpu_submit : NULL);
        const uint32_t c_b = g_e2e_calls;
        /* Unflipped y in [416..480] -> screen rows [0..63] (vertex y == H<<4 == 480<<4 MUST be GPU-accelerated!) */
        reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 416u << 4);
        reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 416u << 4);
        reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 448u << 4);
        reg_w(v, 0x080u, 0u);
        reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 448u << 4);
        reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 448u << 4);
        reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 480u << 4);
        reg_w(v, 0x080u, 0u);
        if (pass == 0u) {
            snap_rect_y(v, 0u, 72u, 72u, ref_col, ref_dep);
        } else {
            snap_rect_y(v, 0u, 72u, 72u, got_col, got_dep);
            if (g_e2e_calls != c_b + 2u ||
                got_col[0u] == 0x07E0u || got_col[64u * 72u] != 0x07E0u ||
                memcmp(got_col, ref_col, sizeof(ref_col)) != 0) {
                fprintf(stderr, "FAIL Test44a2 (boundary H<<4 & shared horiz edge): calls=+%u px0=%04x\n",
                        g_e2e_calls - c_b, got_col[0u]);
                return 127;
            }
        }
    }
    /* 44b: Subpixel vertices under FBZ_Y_ORIGIN=1 (accelerated .25/.75/non-horiz .5 + fail-closed exact .5 horiz edge) */
    const struct { int32_t ax, ay, bx, by, cx, cy; bool expect_gpu; const char *tag; } p44_sub[] = {
        { (0<<4)+4,  (0<<4)+4,  (64<<4)+4, (0<<4)+4,  (0<<4)+4,  (64<<4)+4, true,  "qtr-0.25" },
        { (0<<4)+12, (0<<4)+12, (64<<4)+12,(0<<4)+12, (0<<4)+12, (64<<4)+12,true,  "qtr-0.75" },
        { (32<<4),   (0<<4)+8,  (64<<4),   (32<<4)+8, (0<<4),    (64<<4)+8, true,  "all-0.5-diag" },
        { (0<<4)+8,  (0<<4)+8,  (64<<4)+8, (0<<4)+8,  (0<<4)+8,  (64<<4)+8, false, "horiz-0.5-guard" },
    };
    for (unsigned si = 0u; si < 4u; ++si) {
        reg_w(v, 0x008u, (uint32_t)p44_sub[si].ax); reg_w(v, 0x00Cu, (uint32_t)p44_sub[si].ay);
        reg_w(v, 0x010u, (uint32_t)p44_sub[si].bx); reg_w(v, 0x014u, (uint32_t)p44_sub[si].by);
        reg_w(v, 0x018u, (uint32_t)p44_sub[si].cx); reg_w(v, 0x01Cu, (uint32_t)p44_sub[si].cy);
        reg_w(v, 0x110u, (1u << 17) | (1u << 9));
        clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, 0x3FFFu);
        reg_w(v, 0x120u, 1u);
        voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
        const uint32_t rs_in = reg_r(v, 0x14Cu), rs_out = reg_r(v, 0x15Cu);
        snap_rect_y(v, 408u, 72u, 72u, ref_col, ref_dep);
        voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
        clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, 0x3FFFu);
        reg_w(v, 0x120u, 1u);
        const uint32_t cs = g_e2e_calls;
        reg_w(v, 0x080u, 0u);
        snap_rect_y(v, 408u, 72u, 72u, got_col, got_dep);
        const bool used_gpu = (g_e2e_calls > cs);
        if (used_gpu != p44_sub[si].expect_gpu ||
            reg_r(v, 0x14Cu) != rs_in || reg_r(v, 0x15Cu) != rs_out ||
            memcmp(got_col, ref_col, sizeof(ref_col)) != 0) {
            fprintf(stderr, "FAIL Test44b (%s): used_gpu=%u expect=%u in=%u/%u\n",
                    p44_sub[si].tag, used_gpu, p44_sub[si].expect_gpu, reg_r(v, 0x14Cu), rs_in);
            return 128;
        }
    }
    /* 44c: FBZ_CLIPPING [8..52]x[6..50] under FBZ_Y_ORIGIN=1 (exact screen rows 430..473) */
    reg_w(v, 0x008u, 0u);       reg_w(v, 0x00Cu, 0u);
    reg_w(v, 0x010u, 64u << 4); reg_w(v, 0x014u, 0u);
    reg_w(v, 0x018u, 0u);       reg_w(v, 0x01Cu, 64u << 4);
    reg_w(v, 0x118u, (8u << 16) | 52u);
    reg_w(v, 0x11Cu, (6u << 16) | 50u);
    reg_w(v, 0x110u, (1u << 17) | 1u | (1u << 9));
    clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, 0x3FFFu);
    reg_w(v, 0x120u, 1u);
    voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
    const uint32_t rc_in = reg_r(v, 0x14Cu), rc_out = reg_r(v, 0x15Cu);
    snap_rect_y(v, 408u, 72u, 72u, ref_col, ref_dep);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, 0x3FFFu);
    reg_w(v, 0x120u, 1u);
    const uint32_t c44c = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    snap_rect_y(v, 408u, 72u, 72u, got_col, got_dep);
    if (g_e2e_calls <= c44c || reg_r(v, 0x14Cu) != rc_in || reg_r(v, 0x15Cu) != rc_out ||
        got_col[(474u - 408u) * 72u + 8u] != 0x07E0u || got_col[(473u - 408u) * 72u + 8u] == 0x07E0u ||
        got_col[(429u - 408u) * 72u + 8u] != 0x07E0u || got_col[(430u - 408u) * 72u + 8u] == 0x07E0u ||
        memcmp(got_col, ref_col, sizeof(ref_col)) != 0) {
        fprintf(stderr, "FAIL Test44c (FBZ_CLIPPING + FBZ_Y_ORIGIN): calls=+%u\n", g_e2e_calls - c44c);
        return 129;
    }
    reg_w(v, 0x118u, 640u); reg_w(v, 0x11Cu, 480u);
    /* 44d: Non-uniform 64x64 unique-per-(tx,ty) RGB565 texture under FBZ_Y_ORIGIN=1 (zero 1-row texel shift!) */
    tmu0_w(v, 0x304u, 0x00000208u); /* LOD2 64x64 */
    tmu0_w(v, 0x30Cu, 0x1000u);     /* dedicated texBaseAddr=32768 so 86Box texture_cache is fresh */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            const uint16_t c0 = (uint16_t)(((tx >> 1) << 11) | (ty << 5) | (((tx ^ ty) >> 1) & 0x1Fu));
            const uint16_t c1 = (uint16_t)((((tx + 1u) >> 1) << 11) | (ty << 5) | ((((tx + 1u) ^ ty) >> 1) & 0x1Fu));
            voodoo2_write(v, BAR + 0x840000u + (ty << 9) + (tx << 1), 4u, (uint32_t)c0 | ((uint32_t)c1 << 16));
        }
    }
    reg_w(v, 0x104u, (1u << 27) | 1u);
    reg_w(v, 0x110u, (1u << 17) | (1u << 9));
    clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, 0x3FFFu);
    reg_w(v, 0x120u, 1u);
    voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
    snap_rect_y(v, 408u, 72u, 72u, ref_col, ref_dep);
    voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
    clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, 0x3FFFu);
    reg_w(v, 0x120u, 1u);
    const uint32_t c44d = g_e2e_calls;
    reg_w(v, 0x080u, 0u);
    snap_rect_y(v, 408u, 72u, 72u, got_col, got_dep);
    if (g_e2e_calls != c44d + 1u || memcmp(got_col, ref_col, sizeof(ref_col)) != 0) {
        fprintf(stderr, "FAIL Test44d (non-uniform texture + FBZ_Y_ORIGIN): calls=+%u\n", g_e2e_calls - c44d);
        return 130;
    }
    /* 44e: Fixed 8x4 FBZ_STIPPLE|FBZ_STIPPLE_PATT under FBZ_Y_ORIGIN=1 (both untextured & textured!) */
    for (unsigned textured = 0u; textured < 2u; ++textured) {
        reg_w(v, 0x104u, textured ? ((1u << 27) | 1u) : 0u);
        reg_w(v, 0x02Cu, 0x4000u << 12); reg_w(v, 0x04Cu, 0u); reg_w(v, 0x06Cu, 0u);
        reg_w(v, 0x110u, (1u << 17) | (1u << 9) | (1u << 10) | (1u << 4) | (4u << 5) | (1u << 11) | (1u << 12));
        clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, 0x3FFFu);
        reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0xA5C35A3Cu);
        voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
        const uint32_t r44e_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
        snap_rect_y(v, 408u, 72u, 72u, ref_col, ref_dep);
        voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
        clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, 0x3FFFu);
        reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0xA5C35A3Cu);
        const uint32_t c44e = g_e2e_calls;
        reg_w(v, 0x080u, 0u);
        const uint32_t g44e_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
        snap_rect_y(v, 408u, 72u, 72u, got_col, got_dep);
        if (g_e2e_calls <= c44e ||
            memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
            memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
            memcmp(g44e_mm, r44e_mm, sizeof(r44e_mm)) != 0) {
            fprintf(stderr, "FAIL Test44e (8x4 stipple + FBZ_Y_ORIGIN tex=%u): calls=+%u\n", textured, g_e2e_calls - c44e);
            return 131;
        }
    }
    /* 44f & 44g: Pos/neg integer & fractional X/Y gradients + mid-draw partial-write rollback under FBZ_Y_ORIGIN=1 */
    tmu0_w(v, 0x300u, (0x0Au << 8) | (1u << 18) | (1u << 6) | (1u << 7)); /* TMU0+TMU1 additive */
    tmu0_w(v, 0x304u, 0x00000208u); tmu0_w(v, 0x30Cu, 0x2000u); /* fresh texBaseAddr=65536 */
    tmu1_w(v, 0x300u, (0x0Au << 8) | (1u << 12) | (1u << 18) | (1u << 6) | (1u << 7));
    tmu1_w(v, 0x304u, 0x00000208u); tmu1_w(v, 0x30Cu, 0x2000u);
    for (uint32_t ty = 0u; ty < 64u; ++ty) {
        for (uint32_t tx = 0u; tx < 64u; tx += 2u) {
            voodoo2_write(v, BAR + 0x840000u + (ty << 9) + (tx << 1), 4u, 0x80008000u);
            voodoo2_write(v, BAR + 0xA40000u + (ty << 9) + (tx << 1), 4u, 0x00100010u);
        }
    }
    reg_w(v, 0x104u, (1u << 27) | 1u);
    const struct { int32_t sz, dzx, dzy; uint16_t init_z; const char *name; } p44_g[] = {
        { (int32_t)(0x4080u << 12), +(2 << 12), -(2 << 12), 0x4080u, "int+2-2" },
        { (int32_t)(0x4080u << 12), -(1 << 12), +(1 << 12), 0x4080u, "odd-1+1" },
        { (int32_t)((0x4080u << 12) + 0x0A00u), +0x0800, -0x0C00, 0x4080u, "frac+0.5-0.75" },
        { (int32_t)((0x4080u << 12) + 0x0400u), -0x0400, +0x0800, 0x4080u, "frac-0.25+0.5" },
    };
    for (unsigned gi = 0u; gi < 4u; ++gi) {
        reg_w(v, 0x02Cu, (uint32_t)p44_g[gi].sz);
        reg_w(v, 0x04Cu, (uint32_t)p44_g[gi].dzx);
        reg_w(v, 0x06Cu, (uint32_t)p44_g[gi].dzy);
        for (uint32_t ci = 0u; ci < 2u; ++ci) {
            const uint32_t cmp = ci ? 4u : 1u; /* LESS / GREATER */
            for (uint32_t dwr = 0u; dwr < 2u; ++dwr) {
                reg_w(v, 0x110u, (1u << 17) | (1u << 9) | (dwr ? (1u << 10) : 0u) | (1u << 4) | (cmp << 5));
                clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, p44_g[gi].init_z);
                reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
                voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
                const uint32_t r44f_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
                snap_rect_y(v, 408u, 72u, 72u, ref_col, ref_dep);
                voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
                clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, p44_g[gi].init_z);
                reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
                const uint32_t c44f = g_e2e_calls;
                reg_w(v, 0x080u, 0u);
                const uint32_t g44f_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
                snap_rect_y(v, 408u, 72u, 72u, got_col, got_dep);
                if (g_e2e_calls != c44f + 2u ||
                    memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                    memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
                    memcmp(g44f_mm, r44f_mm, sizeof(r44f_mm)) != 0) {
                    fprintf(stderr, "FAIL Test44f (%s cmp=%u dwr=%u): calls=+%u\n", p44_g[gi].name, cmp, dwr, g_e2e_calls - c44f);
                    return 132;
                }
            }
        }
        /* 44g: Rollback (2nd submit rejected with & without partial write) for exact-int (gi=0) and fractional (gi=2) */
        if (gi == 0u || gi == 2u) {
            reg_w(v, 0x110u, (1u << 17) | (1u << 9) | (1u << 10) | (1u << 4) | (4u << 5));
            clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, p44_g[gi].init_z);
            reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
            voodoo2_set_virgl_submit(v, NULL); reg_w(v, 0x080u, 0u);
            const uint32_t r44g_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
            snap_rect_y(v, 408u, 72u, 72u, ref_col, ref_dep);
            voodoo2_set_virgl_submit(v, e2e_wgpu_submit);
            for (unsigned partial = 0u; partial < 2u; ++partial) {
                clear_rect_y(v, 408u, 72u, 72u, 0x07E0u, p44_g[gi].init_z);
                reg_w(v, 0x120u, 1u); reg_w(v, 0x140u, 0x12345678u);
                g_inject_fail_at = g_e2e_calls + 2u;
                g_inject_partial_write = (partial != 0u);
                reg_w(v, 0x080u, 0u);
                g_inject_fail_at = 0u;
                g_inject_partial_write = false;
                const uint32_t g44g_mm[6] = { reg_r(v, 0x14Cu), reg_r(v, 0x150u), reg_r(v, 0x154u), reg_r(v, 0x158u), reg_r(v, 0x15Cu), reg_r(v, 0x140u) };
                snap_rect_y(v, 408u, 72u, 72u, got_col, got_dep);
                if (memcmp(got_col, ref_col, sizeof(ref_col)) != 0 ||
                    memcmp(got_dep, ref_dep, sizeof(ref_dep)) != 0 ||
                    memcmp(g44g_mm, r44g_mm, sizeof(r44g_mm)) != 0) {
                    fprintf(stderr, "FAIL Test44g (Y-flip rollback %s partial=%u)\n", p44_g[gi].name, partial);
                    return 133;
                }
            }
        }
    }

    voodoo2_free(v);
    printf("PASS VOODOO2 TMU0+TMU1 E2E (44 suites: 14/14 tex + 100%% fog + adaptive 128-sub-tri oscillating FOG_W + untextured & textured 8x4 stipple + textured varying iterA + chromakey+fog/blend/separable-bilinear + 9 TMU1 combiners incl. TC_MSELECT_DETAIL + 1-TMU & 2-TMU split trilinear + LOD_TMIRROR + trivial blends + P211 atomic mid-draw/partial-write rollback + P212 exact MMIO counters & stipple phase + P215/P216 mixed </==/> equal-depth + P218/P219 exact integer/odd/fractional/combined-axis/clipped Z gradients & rollback + P221/P222 FBZ_Y_ORIGIN boundary/H-edge/shared-edges/subpixel/clip/non-uniform-tex/stipple/pos-neg-grad/rollback + negative fail-closed)\n");
    return 0;
}

/* The host suite calls the software rasterizer. Device-only window
 * callbacks reference no host GPU and must stay unavailable here. */
#if defined(_WIN32)
void *aligned_alloc(size_t alignment, size_t size) { return _aligned_malloc(size, alignment); }
#endif
bool bare_gen8_window_available(void) { return false; }
bool bare_gen8_window_has_depth(void) { return false; }
bool bare_gen8_window_begin(void *opaque, const WgpuColorWindow *w) { return false; }
bool bare_gen8_window_stable(void *opaque, const WgpuColorWindow *w) { return false; }
void bare_gen8_forget_samplers(void) { }
bool bare_gen8_window_fill(void *opaque, const WgpuRectCommand *cmd) { return false; }
bool bare_gen8_window_end(void *opaque) { return false; }
bool bare_gen8_window_draw(void *opaque, const WgpuTextureTriangleCommand *list, unsigned count) { return false; }
bool bare_gen8_window_flat(void *opaque, const WgpuTriangleCommand *cmd) { return false; }
