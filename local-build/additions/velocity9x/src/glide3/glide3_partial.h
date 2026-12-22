/* Whole-level subset of grTexDownloadMipMapLevelPartial. The API's base
 * address names the largest mip, even when this call supplies a smaller
 * one. Produce an existing engine download, preserving its flush and page
 * generation invalidation. Other row ranges are explicitly refused. */
#ifndef VELOCITY9X_GLIDE3_PARTIAL_H
#define VELOCITY9X_GLIDE3_PARTIAL_H
#include "glide3_layout.h"
#include "../glide/glide_texmem.h"

static int v9x_glide3_partial_level(v9x_u32 address, v9x_u32 lod_log2,
                                   v9x_u32 large_log2, v9x_u32 aspect_log2,
                                   v9x_u32 format, v9x_u32 even_odd,
                                   v9x_u32 data, v9x_u32 first_row,
                                   v9x_u32 last_row, v9x_u32 *destination,
                                   v9x_u32 *info)
{
    v9x_u32 lod;
    v9x_u32 large;
    v9x_u32 aspect;
    v9x_u32 width;
    v9x_u32 height;
    v9x_u32 offset = 0ul;
    v9x_u32 level;

    if (data == 0ul ||
        !v9x_glide3_lod_to_glide2(lod_log2, &lod) ||
        !v9x_glide3_lod_to_glide2(large_log2, &large) ||
        !v9x_glide3_aspect_to_glide2(aspect_log2, &aspect) || lod < large ||
        !v9x_glide_level_size(lod, aspect, &width, &height) ||
        first_row != 0ul || last_row != height - 1ul ||
        (even_odd & ((lod & 1ul) ? V9X_GLIDE_MIPMAPLEVELMASK_ODD :
                                  V9X_GLIDE_MIPMAPLEVELMASK_EVEN)) == 0ul) {
        return 0;
    }
    for (level = large; level < lod; ++level) {
        if ((even_odd & ((level & 1ul) ? V9X_GLIDE_MIPMAPLEVELMASK_ODD :
                                        V9X_GLIDE_MIPMAPLEVELMASK_EVEN)) != 0ul) {
            v9x_u32 bytes = v9x_glide_level_bytes(level, aspect, format);

            if (bytes == 0ul) {
                return 0;
            }
            offset += bytes;
        }
    }
    level = v9x_glide_level_bytes(lod, aspect, format);
    if (level == 0ul || address >= V9X_GLIDE_TEXMEM_PAGES *
                                      V9X_GLIDE_TEXMEM_PAGE_BYTES ||
        offset > V9X_GLIDE_TEXMEM_PAGES * V9X_GLIDE_TEXMEM_PAGE_BYTES - address ||
        level > V9X_GLIDE_TEXMEM_PAGES * V9X_GLIDE_TEXMEM_PAGE_BYTES -
                    address - offset) {
        return 0;
    }
    *destination = address + offset;
    info[0] = lod;
    info[1] = lod;
    info[2] = aspect;
    info[3] = format;
    info[4] = data;
    return 1;
}
#endif
