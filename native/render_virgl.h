/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_RENDER_VIRGL_H
#define FENIX86_RENDER_VIRGL_H
#include "boot.h"
#include "wgpu_triangle.h"
#include "wgpu_rect.h"
#include <stdbool.h>
#include <stdint.h>

void bare_virgl_prepare_uefi(bool (*map_mmio)(BareSpan));
void bare_virgl_configure(bool headless);
bool bare_virgl_s3_ready(void);
bool bare_virgl_s3_suspend(void);
bool bare_virgl_s3_resume(bool primary_vga);
void bare_virgl_poll_front(uint64_t now);
void bare_virgl_set_scanout_size(unsigned width, unsigned height);
bool bare_virgl_prepare_osd(unsigned width, unsigned height);
bool bare_virgl_present_osd(const uint32_t *source, unsigned width, unsigned height);
void bare_virgl_restore_scanout(void);
bool bare_virgl_legacy_requested(void);
bool bare_virgl_present_legacy(const uint32_t *source, unsigned width, unsigned height);
bool bare_virgl_resident_fill(void *opaque, const WgpuRectCommand *cmd);
bool bare_virgl_resident_switch(void *opaque, const WgpuColorWindow *window);
bool bare_virgl_prepare_direct_scanout(void);
bool bare_virgl_resident_present(void *opaque);
bool bare_virgl_resident_release(void *opaque);
bool bare_virgl_fill(uint8_t *dst, uint32_t pitch, unsigned width, unsigned height, uint32_t color);
bool bare_virgl_triangle(uint8_t *lfb, const WgpuTriangleCommand *cmd,
                         const WgpuTriangleTexture *texture);
/* Positive: completed by VirGL. Negative: leading draws for direct composition.
 * Zero: use the per-triangle fallback. */
int bare_virgl_texture_prefix(uint8_t *lfb, const WgpuTextureTriangleCommand *commands,
                                  unsigned count);
bool bare_virgl_resident_begin(void *opaque, const WgpuColorWindow *window);
bool bare_virgl_resident_draw(void *opaque, const WgpuTextureTriangleCommand *commands, unsigned count);
bool bare_virgl_resident_end(void *opaque);
bool bare_virgl_resident_flat(void *opaque, const WgpuTriangleCommand *cmd);
#endif
