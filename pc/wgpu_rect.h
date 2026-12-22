/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WGPU_RECT_H
#define WGPU_RECT_H

#include <stdint.h>

/* This feature guarantees that framebuffer writes are visible to the guest
 * CPU at completion, without guest cache maintenance. Aperture commands and
 * the synchronous fence are visible through uncached PCI mappings. */
#define WGPU_FEATURE_RECTANGLE 2u
#define WGPU_FLAG_RECTANGLE 2u
#define WGPU_RECT_FEATURE_REGISTER 0x3cu
/* With WGPU_FEATURE_RECTANGLE, the descriptor points to this fixed-size
 * command instead of an engine batch. Offsets are relative to guest VGA
 * memory, and rows are top-down. Color is RGB565 or XRGB8888. Copy preserves
 * the raw pixels. A completion fence follows a synchronous operation. */
enum { WGPU_RECT_FILL = 1, WGPU_RECT_COPY = 2 };

typedef struct {
    uint32_t offset, pitch, x, y;
} WgpuRectLocation;

typedef struct {
    uint32_t op, pixel_bytes, width, height;
    WgpuRectLocation dst, src;
    uint32_t color, reserved[3];
} WgpuRectCommand;

#endif
