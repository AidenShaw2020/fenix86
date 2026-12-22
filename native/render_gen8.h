/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_RENDER_GEN8_H
#define FENIX86_RENDER_GEN8_H

#include <stdbool.h>
#include "wgpu_triangle.h"
#include "wgpu_rect.h"

bool bare_gen8_configure(void);
void bare_gen8_worker(void);
bool bare_gen8_fill(uint8_t *dst, uint32_t pitch, unsigned width, unsigned height,
                    unsigned pixel_bytes, uint32_t color);
bool bare_gen8_triangle(uint8_t *lfb, const WgpuTriangleCommand *command,
                        const WgpuTriangleTexture *texture);

int bare_gen8_texture_prefix(uint8_t *lfb, const WgpuTextureTriangleCommand *commands, unsigned count);

/* WGPU validates the guest bounds and snapshots every submitted packet. */
bool bare_gen8_window_available(void);
bool bare_gen8_window_has_depth(void);
bool bare_gen8_window_begin(void *opaque, const WgpuColorWindow *w);
bool bare_gen8_window_stable(void *opaque, const WgpuColorWindow *w);
void bare_gen8_forget_samplers(void);
bool bare_gen8_window_fill(void *opaque, const WgpuRectCommand *cmd);
bool bare_gen8_window_end(void *opaque);
bool bare_gen8_window_draw(void *opaque, const WgpuTextureTriangleCommand *list, unsigned count);
bool bare_gen8_window_flat(void *opaque, const WgpuTriangleCommand *cmd);

#endif
