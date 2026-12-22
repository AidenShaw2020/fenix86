/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gpu_modeset.h"

BareGpuDisplayEngine bare_gpu_display_engine(BareGpuArch arch)
{
    switch (arch) {
    case BARE_GPU_INTEL_GEN4_5:
    case BARE_GPU_INTEL_GEN5:
    case BARE_GPU_INTEL_GEN6:
    case BARE_GPU_INTEL_GEN7:
    case BARE_GPU_INTEL_GEN7_5:
        return BARE_DISP_INTEL_LEGACY;
    case BARE_GPU_INTEL_GEN8:
    case BARE_GPU_INTEL_GEN9:
    case BARE_GPU_INTEL_GEN9_5:
    case BARE_GPU_INTEL_GEN11:
        return BARE_DISP_INTEL_SKL_ICL;
    case BARE_GPU_INTEL_XE_LP:
    case BARE_GPU_INTEL_XE_HPG:
    case BARE_GPU_INTEL_XE2:
    case BARE_GPU_INTEL_XE3:
        return BARE_DISP_INTEL_XE_LNL;

    case BARE_GPU_AMD_TERASCALE1:
    case BARE_GPU_AMD_TERASCALE2:
    case BARE_GPU_AMD_TERASCALE3:
    case BARE_GPU_AMD_GCN1:
    case BARE_GPU_AMD_GCN2:
    case BARE_GPU_AMD_GCN3:
    case BARE_GPU_AMD_POLARIS:
        return BARE_DISP_AMD_DCE;
    case BARE_GPU_AMD_VEGA:
    case BARE_GPU_AMD_RDNA1:
    case BARE_GPU_AMD_RDNA2:
    case BARE_GPU_AMD_RDNA3:
    case BARE_GPU_AMD_RDNA4:
        return BARE_DISP_AMD_DCN;

    case BARE_GPU_NV_TESLA:
    case BARE_GPU_NV_FERMI:
    case BARE_GPU_NV_KEPLER:
    case BARE_GPU_NV_MAXWELL:
    case BARE_GPU_NV_PASCAL:
        return BARE_DISP_NV_EVO;
    case BARE_GPU_NV_VOLTA:
    case BARE_GPU_NV_TURING:
    case BARE_GPU_NV_AMPERE:
    case BARE_GPU_NV_ADA:
    case BARE_GPU_NV_BLACKWELL:
        return BARE_DISP_NV_NVDISPLAY;
    default:
        return BARE_DISP_ENGINE_NONE;
    }
}

bool bare_gpu_parse_edid(const uint8_t edid[128], BareGpuEdidTiming *out)
{
    if (!edid || !out) return false;
    out->valid = false;

    static const uint8_t magic[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (unsigned i = 0; i < 8u; ++i) {
        if (edid[i] != magic[i]) return false;
    }
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128u; ++i) sum = (uint8_t)(sum + edid[i]);
    if (sum != 0u) return false;
    if (edid[18] != 1u || (edid[19] != 3u && edid[19] != 4u)) return false;

    /* Preferred Detailed Timing Descriptor at bytes 54..71 */
    const uint8_t *dtd = edid + 54u;
    uint32_t pclk_10khz = (uint32_t)dtd[0] | ((uint32_t)dtd[1] << 8);
    if (pclk_10khz == 0u) return false;

    uint16_t hactive = (uint16_t)(dtd[2] | ((uint16_t)(dtd[4] & 0xF0u) << 4));
    uint16_t hblank  = (uint16_t)(dtd[3] | ((uint16_t)(dtd[4] & 0x0Fu) << 8));
    uint16_t vactive = (uint16_t)(dtd[5] | ((uint16_t)(dtd[7] & 0xF0u) << 4));
    uint16_t vblank  = (uint16_t)(dtd[6] | ((uint16_t)(dtd[7] & 0x0Fu) << 8));
    uint16_t hsync_off = (uint16_t)(dtd[8] | ((uint16_t)(dtd[11] & 0xC0u) << 2));
    uint16_t hsync_w   = (uint16_t)(dtd[9] | ((uint16_t)(dtd[11] & 0x30u) << 4));
    uint16_t vsync_off = (uint16_t)((dtd[10] >> 4) | ((uint16_t)(dtd[11] & 0x0Cu) << 2));
    uint16_t vsync_w   = (uint16_t)((dtd[10] & 0x0Fu) | ((uint16_t)(dtd[11] & 0x03u) << 4));

    if (hactive < 320u || vactive < 200u || hactive > 7680u || vactive > 4320u) return false;
    if (hblank == 0u || vblank == 0u) return false;
    /* VESA E-EDID 1.4: sync pulses must be non-zero and fit completely inside the blanking interval. */
    if (hsync_w == 0u || vsync_w == 0u) return false;
    if ((uint32_t)hsync_off + (uint32_t)hsync_w > (uint32_t)hblank) return false;
    if ((uint32_t)vsync_off + (uint32_t)vsync_w > (uint32_t)vblank) return false;

    out->pixel_clock_khz = pclk_10khz * 10u;
    out->hactive = hactive;
    out->hblank = hblank;
    out->vactive = vactive;
    out->vblank = vblank;
    out->hsync_offset = hsync_off;
    out->hsync_width = hsync_w;
    out->vsync_offset = vsync_off;
    out->vsync_width = vsync_w;
    out->flags = dtd[17];
    out->valid = true;
    return true;
}

bool bare_gpu_build_modeset_plan(const BareGpuProfile *prof, BareGpuConnectorType conn,
                                 uint32_t pipe_index, const BareGpuEdidTiming *timing,
                                 uint64_t fb_gpu_addr, uint32_t bpp, BareGpuModesetPlan *out)
{
    if (!prof || !timing || !timing->valid || !out) return false;
    if (conn == BARE_CONN_NONE || pipe_index >= 4u) return false;
    if (bpp != 2u && bpp != 4u) return false;
    if ((fb_gpu_addr & 0xFFFu) != 0u || (fb_gpu_addr >> 32) != 0ull) return false;

    BareGpuDisplayEngine eng = bare_gpu_display_engine(prof->arch);
    if (eng == BARE_DISP_ENGINE_NONE) return false;

    out->engine = eng;
    out->connector = conn;
    out->pipe_index = pipe_index;
    out->width = timing->hactive;
    out->height = timing->vactive;
    out->stride_bytes = ((uint32_t)timing->hactive * bpp + 63u) & ~63u;
    out->fb_gpu_addr = fb_gpu_addr;
    out->pixel_clock_khz = timing->pixel_clock_khz;
    out->audio_capable = (conn == BARE_CONN_HDMI || conn == BARE_CONN_DP);

    const uint32_t p = pipe_index;
    switch (eng) {
    case BARE_DISP_INTEL_LEGACY:
        out->crtc_ctrl_reg = 0x70008u + p * 0x1000u; /* PIPECONF */
        out->surf_addr_reg = 0x7019Cu + p * 0x1000u; /* DSPSURF */
        out->stride_reg    = 0x70188u + p * 0x1000u; /* DSPSTRIDE */
        out->pll_ctrl_reg  = 0x06014u + p * 0x0004u; /* DPLL */
        out->hda_eld_reg   = 0x65060u + p * 0x0100u; /* AUD_CONFIG */
        break;
    case BARE_DISP_INTEL_SKL_ICL:
    case BARE_DISP_INTEL_XE_LNL:
        out->crtc_ctrl_reg = 0x70008u + p * 0x1000u; /* TRANS_CONF */
        out->surf_addr_reg = 0x7019Cu + p * 0x1000u; /* PLANE_SURF_1 */
        out->stride_reg    = 0x70188u + p * 0x1000u; /* PLANE_STRIDE_1 */
        out->pll_ctrl_reg  = (eng == BARE_DISP_INTEL_XE_LNL) ? (0x46010u + p * 4u) : (0x46000u + p * 4u);
        out->hda_eld_reg   = 0x65000u + p * 0x0100u; /* AUD_PIN_ELD_CP_VLD */
        break;
    case BARE_DISP_AMD_DCE:
        out->crtc_ctrl_reg = 0x06E80u + p * 0x0C00u; /* CRTC_CONTROL */
        out->surf_addr_reg = 0x06810u + p * 0x0C00u; /* GRPH_PRIMARY_SURFACE_ADDRESS */
        out->stride_reg    = 0x06820u + p * 0x0C00u; /* GRPH_PITCH */
        out->pll_ctrl_reg  = 0x00400u + p * 0x0040u; /* PPLL_CNTL */
        out->hda_eld_reg   = 0x05E00u + p * 0x0040u; /* AZALIA_F0_CODEC_ENDPOINT */
        break;
    case BARE_DISP_AMD_DCN:
        out->crtc_ctrl_reg = 0x01B00u + p * 0x0200u; /* OTG_CONTROL */
        out->surf_addr_reg = 0x02000u + p * 0x0400u; /* HUBP_DCSURF_PRIMARY_SURFACE_ADDRESS */
        out->stride_reg    = 0x02010u + p * 0x0400u; /* HUBP_DCSURF_SURFACE_PITCH */
        out->pll_ctrl_reg  = 0x01800u + p * 0x0040u; /* DCN_DCCG_PLL */
        out->hda_eld_reg   = 0x05F00u + p * 0x0040u; /* DCN_AZALIA_ENDPOINT */
        break;
    case BARE_DISP_NV_EVO:
    case BARE_DISP_NV_NVDISPLAY:
        out->crtc_ctrl_reg = 0x610000u + p * 0x0400u; /* HEAD_CTRL */
        out->surf_addr_reg = 0x611000u + p * 0x0400u; /* WIN_SURFACE_LO */
        out->stride_reg    = 0x611008u + p * 0x0400u; /* WIN_STRIDE */
        out->pll_ctrl_reg  = (eng == BARE_DISP_NV_NVDISPLAY) ? (0x614200u + p * 0x40u) : (0x614100u + p * 0x40u);
        out->hda_eld_reg   = 0x616500u + p * 0x0080u; /* SOR_AUDIO_CTRL */
        break;
    default:
        return false;
    }
    return true;
}

static bool program_plan_hw(const BareGpuModesetOps *ops, const BareGpuModesetPlan *plan)
{
    uint32_t rb = 0;
    const uint32_t fb_lo = (uint32_t)(plan->fb_gpu_addr & 0xFFFFFFFFu);
    const uint32_t crtc_val = 0x80000001u | (plan->pipe_index << 8);
    const uint32_t pll_val  = 0x80000000u | (plan->pixel_clock_khz & 0x00FFFFFFu);

    if (!ops->write_reg(ops->ctx, plan->pll_ctrl_reg, pll_val)) return false;
    if (!ops->write_reg(ops->ctx, plan->stride_reg, plan->stride_bytes)) return false;
    if (!ops->write_reg(ops->ctx, plan->surf_addr_reg, fb_lo)) return false;
    if (!ops->write_reg(ops->ctx, plan->crtc_ctrl_reg, crtc_val)) return false;

    /* Mandatory readback verification: fail-closed if hardware did not latch scanout or CRTC. */
    if (!ops->read_reg(ops->ctx, plan->surf_addr_reg, &rb) || rb != fb_lo) return false;
    if (!ops->read_reg(ops->ctx, plan->crtc_ctrl_reg, &rb) || rb != crtc_val) return false;

    if (ops->train_link) {
        if (!ops->train_link(ops->ctx, plan->connector, plan->pixel_clock_khz)) return false;
    }
    return true;
}

bool bare_gpu_modeset_commit(BareGpuModesetState *st, const BareGpuModesetOps *ops,
                             const BareGpuModesetPlan *plan)
{
    if (!st || !ops || !ops->write_reg || !ops->read_reg || !plan) return false;
    if (plan->engine == BARE_DISP_ENGINE_NONE || plan->width == 0u || plan->height == 0u) return false;

    /* Quiesce display audio during mode transition */
    if (st->hda_audio_active && ops->update_hda_audio) {
        st->hda_audio_active = false;
        st->hda_audio_epoch++;
        ops->update_hda_audio(ops->ctx, false, st->hda_audio_epoch, st->active.pipe_index);
    }

    if (!program_plan_hw(ops, plan)) {
        st->rollback_count++;
        if (st->has_active) {
            if (program_plan_hw(ops, &st->active)) {
                if (st->active.audio_capable && ops->update_hda_audio) {
                    st->hda_audio_epoch++;
                    st->hda_audio_active = true;
                    ops->update_hda_audio(ops->ctx, true, st->hda_audio_epoch, st->active.pipe_index);
                }
            } else {
                /* Fail-closed: rollback failed, hardware scanout is no longer known-good. */
                st->has_active = false;
                st->hda_audio_active = false;
            }
        }
        return false;
    }

    st->active = *plan;
    st->has_active = true;
    st->commit_count++;

    if (plan->audio_capable) {
        (void)ops->write_reg(ops->ctx, plan->hda_eld_reg, 0x80000001u | (plan->pipe_index << 4));
        st->hda_audio_epoch++;
        st->hda_audio_active = true;
        if (ops->update_hda_audio) {
            ops->update_hda_audio(ops->ctx, true, st->hda_audio_epoch, plan->pipe_index);
        }
    } else {
        st->hda_audio_active = false;
    }
    return true;
}

bool bare_gpu_modeset_s3_suspend(BareGpuModesetState *st, const BareGpuModesetOps *ops)
{
    if (!st || !ops || !ops->write_reg) return false;
    if (!st->has_active) return true;
    if (st->hda_audio_active) {
        st->hda_audio_active = false;
        st->hda_audio_epoch++;
        (void)ops->write_reg(ops->ctx, st->active.hda_eld_reg, 0u);
        if (ops->update_hda_audio) {
            ops->update_hda_audio(ops->ctx, false, st->hda_audio_epoch, st->active.pipe_index);
        }
    }
    return ops->write_reg(ops->ctx, st->active.crtc_ctrl_reg, 0u);
}

bool bare_gpu_modeset_s3_resume(BareGpuModesetState *st, const BareGpuModesetOps *ops)
{
    if (!st || !ops) return false;
    if (!st->has_active) return true;
    BareGpuModesetPlan saved = st->active;
    return bare_gpu_modeset_commit(st, ops, &saved);
}
