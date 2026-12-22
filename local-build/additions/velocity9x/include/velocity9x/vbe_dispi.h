#ifndef VELOCITY9X_VBE_DISPI_H
#define VELOCITY9X_VBE_DISPI_H

#include "velocity9x/types.h"

/* Bochs DISPI indices, also used by QEMU std-vga. */
#define V9X_DISPI_INDEX_PORT 0x01ceu
#define V9X_DISPI_DATA_PORT  0x01cfu
#define V9X_DISPI_XRES       1u
#define V9X_DISPI_YRES       2u
#define V9X_DISPI_BPP        3u
#define V9X_DISPI_ENABLE     4u
#define V9X_DISPI_VIRT_WIDTH 6u
#define V9X_DISPI_X_OFFSET   8u
#define V9X_DISPI_Y_OFFSET   9u
#define V9X_DISPI_LFB_ON     0x0041u

/* Row-aligned pages only. QEMU's vbe_fixup_regs converts Y_OFFSET * pitch
 * to a dword address; refuse rounding and any page outside the LFB. */
static v9x_u16 v9x_vbe_dispi_start_line(v9x_u32 width, v9x_u32 height,
    v9x_u32 bpp, v9x_u32 pitch, v9x_u32 bytes, v9x_u32 offset,
    v9x_u16 *line)
{
    v9x_u32 y;

    if (line == 0 || width == 0ul || height == 0ul || pitch == 0ul ||
        (bpp != 8ul && bpp != 16ul && bpp != 32ul) ||
        width > pitch / (bpp / 8ul) || (offset & 3ul) != 0ul ||
        offset % pitch != 0ul || offset > bytes ||
        height > (bytes - offset) / pitch) {
        return V9X_FALSE;
    }
    y = offset / pitch;
    if (y > 0xfffful) {
        return V9X_FALSE;
    }
    *line = (v9x_u16)y;
    return V9X_TRUE;
}

#endif
