/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_DISPLAY_H
#define FENIX86_DISPLAY_H

#include "boot.h"
#include "dp_train.h"

typedef enum { BARE_DISPLAY_UNCHANGED, BARE_DISPLAY_CHANGED, BARE_DISPLAY_LOST } BareDisplayResult;
typedef enum {
    BARE_DISPLAY_NONE, BARE_DISPLAY_BOCHS, BARE_DISPLAY_I945, BARE_DISPLAY_INTEL_DDI, BARE_DISPLAY_AMD_DCE
} BareDisplayKind;
typedef struct {
    uintptr_t registers;
    unsigned bytes;
    BareDisplayKind kind;
    uint32_t pci_id, pci_address, opregion, framebuffer_offset;
    uintptr_t i945_gtt, ddi_ggtt;
} BareDisplayAdapter;
static inline bool bare_display_routes_audio(BareDisplayKind kind)
{
    return kind == BARE_DISPLAY_INTEL_DDI || kind == BARE_DISPLAY_AMD_DCE;
}
enum {
    BARE_I945_GTT_BYTES = 256 * 1024,
    BARE_DDI_APERTURE_BYTES = 128 * 1024 * 1024,
    BARE_DDI_GGTT_BYTES = BARE_DDI_APERTURE_BYTES / 4096 * sizeof(uint64_t)
};
BareDisplayAdapter bare_display_probe(const BareFramebuffer *framebuffer);
/* Capture and compare the firmware scanout mapping on the bootstrap CPU. */
bool bare_display_i945_gtt_capture(const BareBoot *boot, const BareFramebuffer *framebuffer);
bool bare_display_i945_gtt_retained(const BareBoot *boot);
typedef enum {
    BARE_DISPLAY_LINK_UNKNOWN, BARE_DISPLAY_LINK_SILENT, BARE_DISPLAY_LINK_HDMI, BARE_DISPLAY_LINK_DP
} BareDisplayLink;
bool bare_display_ddi_id(uint32_t pci_id);
bool bare_display_ddi_ggtt_capture(const BareBoot *boot, const BareFramebuffer *framebuffer);
bool bare_display_ddi_ggtt_retained(const BareBoot *boot);
bool bare_display_ddi_s3_capture(const BareBoot *boot, const BareFramebuffer *framebuffer);
bool bare_display_ddi_s3_resume(const BareBoot *boot);
void bare_display_ddi_s3_poll(void);
unsigned bare_display_ddi_s3_port(void);
BareDisplayLink bare_display_ddi_s3_link(unsigned port);
bool bare_display_ddi_s3_audio_ready(unsigned port, BareDisplayLink link);
void bare_display_audio_bind(const BareBoot *boot, const BareFramebuffer *framebuffer);
void bare_display_recovery_poll(uint64_t now);
typedef struct {
    BareDisplayLink link;
    unsigned port; /* One-based output index in the family backend. */
    uint32_t audio_pci; /* Explicit discrete GPU audio function, or zero. */
    BareDceConnector connector;
    unsigned amd_pin; /* Exact AMD HDA node when the GPU audio formatter is active. */
} BareDisplayAudioRoute;
BareDisplayAudioRoute bare_display_audio_route(void);
void bare_display_intel_pace(const BareFramebuffer *fb);
void bare_display_intel_bind(const BareBoot *boot, const BareFramebuffer *framebuffer);
BareDisplayAudioRoute bare_display_intel_route(void);
static inline bool bare_display_kabini(uint32_t pci_id)
{
    return pci_id == 0x98371002u;
}
bool bare_display_dce_id(uint32_t pci_id);
bool bare_display_dce_bind(const BareBoot *boot, const BareFramebuffer *framebuffer);
BareDisplayAudioRoute bare_display_dce_route(void);
bool bare_display_dce_clock_pending(void);
bool bare_display_dce_pcm_start(const BareDisplayAudioRoute *route, unsigned pin);
void bare_display_dce_pcm_stop(uint32_t pci, unsigned pin);
unsigned bare_display_dce_edid(uint8_t edid[256], BareDisplayLink *source);
typedef enum { BARE_DCE_DP_UNKNOWN, BARE_DCE_DP_DOWN, BARE_DCE_DP_READY } BareDceDpStatus;
BareDceDpStatus bare_display_dce_aux_status(uintptr_t registers, unsigned gpio, unsigned hpd, unsigned lanes);
unsigned bare_display_dce_aux_edid(uintptr_t registers, unsigned gpio, unsigned hpd, uint8_t edid[256]);
unsigned bare_display_dce8_ddc(uintptr_t registers, unsigned gpio, uint8_t edid[256]);
unsigned bare_display_dce_ddc(uintptr_t registers, unsigned gpio, uint8_t edid[256]);
bool bare_display_ddi_pcm_start(unsigned port);
bool bare_display_ddi_pcm_active(unsigned port);
void bare_display_ddi_pcm_stop(unsigned port);
unsigned bare_display_ddi_edid(uint8_t edid[256], BareDisplayLink *source);
/* The caller owns the route and keeps its pipe and transcoder disabled. */
BareDpRetrain bare_display_dp_retrain_quiesced(unsigned port, unsigned pipe);
unsigned bare_display_intel_ddc(uintptr_t registers, unsigned gpio, uint8_t edid[256]);
void bare_display_firmware_tables(BareBoot *boot, const BareDisplayAdapter *adapter);
bool bare_display_atom_rom(BareBoot *boot, const void *image, size_t bytes,
                           uint32_t pci_id, uint32_t subsystem);
void bare_display_atom_firmware(BareBoot *boot, const BareDisplayAdapter *adapter);
typedef enum { BARE_I945_NO_OUTPUT, BARE_I945_VGA, BARE_I945_LVDS } BareI945Output;
unsigned bare_display_i945_monitor(uintptr_t registers, const BareFramebuffer *framebuffer,
                                   bool read_ddc, uint8_t edid[256], BareI945Output *source,
                                   const uint8_t panel_dtd[BARE_DISPLAY_DTD_BYTES], unsigned panel_ssc_mhz,
                                   bool *native_panel);
unsigned bare_display_i945_edid(uintptr_t registers, BareI945Output output, uint8_t edid[256]);
bool bare_display_i945_lvds_s3_capture(const BareBoot *boot, const BareFramebuffer *framebuffer);
bool bare_display_i945_lvds_s3_resume(const BareBoot *boot);
bool bare_display_i945_vga_s3_capture(const BareBoot *boot, const BareFramebuffer *framebuffer);
bool bare_display_i945_vga_s3_resume(const BareBoot *boot);
BareDisplayResult bare_display_i945_lvds_window(BareFramebuffer *framebuffer, uintptr_t registers,
                                                unsigned offset);
BareDisplayResult bare_display_i945_vga_mode(BareFramebuffer *framebuffer, uintptr_t registers,
                                             unsigned offset, const uint8_t *edid, unsigned edid_bytes);
BareDisplayResult bare_display_mode(BareFramebuffer *framebuffer, uintptr_t registers,
                                    unsigned width, unsigned height);

#endif
