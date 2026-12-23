/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX_GP107_VERTEX_H
#define FENIX_GP107_VERTEX_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "wgpu_triangle.h"

bool gp107_vertices(uint32_t *dst, size_t words, const WgpuTriangleCommand *cmd,
                    const WgpuTriangleTexture *tex);
#endif
