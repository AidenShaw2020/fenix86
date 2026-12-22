/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GPU_VELOCITY_BRIDGE_H
#define FENIX86_GPU_VELOCITY_BRIDGE_H

#include "gpu_arch.h"
#include "gpu_dispatch.h"
#include "gpu_3d.h"
#include "gpu_shaders.h"
#include "gpu_modeset.h"
#include "wgpu_rect.h"
#include "wgpu_triangle.h"

/* Single universal guest display/3D driver ABI (Velocity9x / UniVBE / WGPU)
 * bridged onto ANY of the 35 host GPU architectures (NVIDIA, AMD, Intel).
 * The guest OS only ever loads ONE driver (Velocity9x / UniVBE / WGPU);
 * Fenix86 translates every guest VBE modeset, 2D blit, and 3D draw to the
 * host GPU's native command stream transparently. */
typedef struct {
    BareGpuProfile       profile;
    BareGpuModesetState  modeset;
    BareGpuShaderProgram shaders[BARE_SHADER_KIND_COUNT];
    uint64_t             fb_gpu_base;
    uint64_t             depth_gpu_base;
    uint64_t             tex_gpu_base;
    uint64_t             fence_gpu_addr;
    uint64_t             state_gpu_addr;
    uint32_t            *state_cpu_ptr;
    uint64_t             shader_gpu_addr;
    uint32_t             next_fence;
    uint32_t             vbe_width;
    uint32_t             vbe_height;
    uint32_t             vbe_bpp;
    uint32_t             rects_translated;
    uint32_t             tris_translated;
    bool                 shaders_ready;
    bool                 ready;
} BareVelocityBridge;

/* Initialize the universal guest->host bridge for any detected PCI (vendor_id, device_id). */
bool bare_velocity_bridge_init(BareVelocityBridge *br, uint16_t pci_vendor, uint16_t pci_device,
                               uint64_t fb_gpu_base, uint64_t depth_gpu_base,
                               uint64_t tex_gpu_base, uint64_t fence_gpu_addr);

/* Update active GPU VA bases for framebuffer, separate depth, and separate texture buffers. */
void bare_velocity_bridge_set_surfaces(BareVelocityBridge *br, uint64_t fb_gpu_base,
                                       uint64_t depth_gpu_base, uint64_t tex_gpu_base);

/* Bind GPU-mapped 4 KiB state/vertex buffer and 4 KiB instruction/shader page for 3D state objects. */
void bare_velocity_bridge_set_state_buffers(BareVelocityBridge *br, uint64_t state_gpu_addr,
                                            uint32_t *state_cpu_ptr, uint64_t shader_gpu_addr);

/* Handle a guest UniVBE / Velocity9x display mode change against the host GPU. */
bool bare_velocity_bridge_set_vbe_mode(BareVelocityBridge *br, const BareGpuModesetOps *ops,
                                       BareGpuConnectorType conn, const uint8_t edid[128],
                                       uint32_t bpp);

/* Translate a guest WGPU/Velocity9x 2D rectangle (fill/copy) into host GPU command dwords. */
size_t bare_velocity_bridge_encode_wgpu_rect(BareVelocityBridge *br, const WgpuRectCommand *cmd,
                                             uint32_t *out_dwords, size_t max_dwords);

/* Translate a guest WGPU/Velocity9x 3D triangle into host GPU command dwords + select shader. */
size_t bare_velocity_bridge_encode_wgpu_tri(BareVelocityBridge *br, const WgpuTriangleCommand *cmd,
                                            bool textured, BareGpuShaderKind *out_shader,
                                            uint32_t *out_dwords, size_t max_dwords);

/* Same as above with explicit hardware-mapped GPU virtual addresses and complete texture descriptor. */
size_t bare_velocity_bridge_encode_wgpu_tri_addrs(BareVelocityBridge *br, const WgpuTriangleCommand *cmd,
                                                  const WgpuTriangleTexture *texture,
                                                  uint64_t color_gpu, uint64_t depth_gpu, uint64_t tex_gpu,
                                                  BareGpuShaderKind *out_shader,
                                                  uint32_t *out_dwords, size_t max_dwords);

unsigned bare_gen9_resident_prefix(const WgpuTextureTriangleCommand *commands, unsigned count,
                                   const WgpuColorWindow *w, uint32_t pitch);

size_t bare_velocity_bridge_encode_wgpu_tri_list(BareVelocityBridge *br,
                                                const WgpuTextureTriangleCommand *list, unsigned count,
                                                uint64_t color_gpu, uint64_t depth_gpu, uint64_t tex_gpu,
                                                BareGpuShaderKind *out_shader, uint32_t *out_dwords, size_t max_dwords);

#endif
