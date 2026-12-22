/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GPU_MODESET_H
#define FENIX86_GPU_MODESET_H

#include "gpu_arch.h"

typedef enum {
    BARE_CONN_NONE = 0,
    BARE_CONN_VGA,
    BARE_CONN_LVDS,
    BARE_CONN_EDP,
    BARE_CONN_DVI,
    BARE_CONN_HDMI,
    BARE_CONN_DP,
} BareGpuConnectorType;

typedef enum {
    BARE_DISP_ENGINE_NONE = 0,
    BARE_DISP_INTEL_LEGACY,    /* Gen 4.5..7.5: GMCH / Ironlake / CPT / LPT */
    BARE_DISP_INTEL_SKL_ICL,   /* Gen 8..11: BDW / SKL / KBL / ICL Display */
    BARE_DISP_INTEL_XE_LNL,    /* Xe-LP..Xe3: TGL / DG2 / MTL / LNL / PTL Display */
    BARE_DISP_AMD_DCE,         /* TeraScale 1..3, GCN 1..3, Polaris: DCE 3..11.2 */
    BARE_DISP_AMD_DCN,         /* Vega, RDNA 1..4: DCN 1.0..4.01 */
    BARE_DISP_NV_EVO,          /* Tesla..Pascal: NV50/NVD9 EVO Display */
    BARE_DISP_NV_NVDISPLAY,    /* Volta..Blackwell: NVDisplay (C37D..C97D) */
} BareGpuDisplayEngine;

typedef struct {
    uint32_t pixel_clock_khz;
    uint16_t hactive;
    uint16_t hblank;
    uint16_t vactive;
    uint16_t vblank;
    uint16_t hsync_offset;
    uint16_t hsync_width;
    uint16_t vsync_offset;
    uint16_t vsync_width;
    uint8_t  flags;
    bool     valid;
} BareGpuEdidTiming;

typedef struct {
    BareGpuDisplayEngine engine;
    BareGpuConnectorType connector;
    uint32_t             pipe_index;
    uint32_t             crtc_ctrl_reg;
    uint32_t             surf_addr_reg;
    uint32_t             stride_reg;
    uint32_t             pll_ctrl_reg;
    uint32_t             hda_eld_reg;
    uint32_t             width;
    uint32_t             height;
    uint32_t             stride_bytes;
    uint64_t             fb_gpu_addr;
    uint32_t             pixel_clock_khz;
    bool                 audio_capable;
} BareGpuModesetPlan;

typedef struct {
    bool (*write_reg)(void *ctx, uint32_t reg, uint32_t val);
    bool (*read_reg)(void *ctx, uint32_t reg, uint32_t *out_val);
    bool (*train_link)(void *ctx, BareGpuConnectorType conn, uint32_t pixel_clock_khz);
    void (*update_hda_audio)(void *ctx, bool active, uint32_t epoch, uint32_t pipe_index);
    void *ctx;
} BareGpuModesetOps;

typedef struct {
    BareGpuModesetPlan active;
    bool               has_active;
    uint32_t           hda_audio_epoch;
    bool               hda_audio_active;
    uint32_t           commit_count;
    uint32_t           rollback_count;
} BareGpuModesetState;

/* Map any of the 35 GPU architectures to its native display engine family. */
BareGpuDisplayEngine bare_gpu_display_engine(BareGpuArch arch);

/* Validate a 128-byte EDID v1.3/1.4 block and extract its preferred detailed timing. */
bool bare_gpu_parse_edid(const uint8_t edid[128], BareGpuEdidTiming *out);

/* Build a validated native modeset plan for a given GPU architecture, connector, timing, and framebuffer. */
bool bare_gpu_build_modeset_plan(const BareGpuProfile *prof, BareGpuConnectorType conn,
                                 uint32_t pipe_index, const BareGpuEdidTiming *timing,
                                 uint64_t fb_gpu_addr, uint32_t bpp, BareGpuModesetPlan *out);

/* Commit a modeset plan with link-training + register readback verification.
 * Automatically rolls back to previous active plan on failure and updates HDA display-audio epoch. */
bool bare_gpu_modeset_commit(BareGpuModesetState *st, const BareGpuModesetOps *ops,
                             const BareGpuModesetPlan *plan);

/* Quiesce display & HDA audio epoch before S3 suspend, and restore active mode on S3 resume. */
bool bare_gpu_modeset_s3_suspend(BareGpuModesetState *st, const BareGpuModesetOps *ops);
bool bare_gpu_modeset_s3_resume(BareGpuModesetState *st, const BareGpuModesetOps *ops);

#endif
