/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_FLOPPY_GEOMETRY_H
#define FENIX86_FLOPPY_GEOMETRY_H

#include <stdint.h>

typedef struct {
    uint8_t cylinders, heads, sectors, drive_type;
} FloppyGeometry;

/* Sizes of linear 512-byte-sector images that have a known CHS layout. */
static inline FloppyGeometry floppy_image_geometry(uint64_t bytes)
{
    switch (bytes) {
    case 163840: return (FloppyGeometry){40, 1, 8, 1};
    case 184320: return (FloppyGeometry){40, 1, 9, 1};
    case 327680: return (FloppyGeometry){40, 2, 8, 1};
    case 368640: return (FloppyGeometry){40, 2, 9, 1};
    case 655360: return (FloppyGeometry){80, 2, 8, 3};
    case 737280: return (FloppyGeometry){80, 2, 9, 3};
    case 1228800: return (FloppyGeometry){80, 2, 15, 2};
    case 1474560: return (FloppyGeometry){80, 2, 18, 4};
    case 1556480: return (FloppyGeometry){80, 2, 19, 4};
    case 1638400: return (FloppyGeometry){80, 2, 20, 4};
    case 1720320: return (FloppyGeometry){80, 2, 21, 4};
    case 1763328: return (FloppyGeometry){82, 2, 21, 4};
    case 1802240: return (FloppyGeometry){80, 2, 22, 4};
    case 1884160: return (FloppyGeometry){80, 2, 23, 4};
    case 1966080: return (FloppyGeometry){80, 2, 24, 4};
    case 2048000: return (FloppyGeometry){80, 2, 25, 4};
    case 2129920: return (FloppyGeometry){80, 2, 26, 4};
    case 2211840: return (FloppyGeometry){80, 2, 27, 4};
    case 2293760: return (FloppyGeometry){80, 2, 28, 4};
    case 2375680: return (FloppyGeometry){80, 2, 29, 4};
    case 2457600: return (FloppyGeometry){80, 2, 30, 4};
    case 2949120: return (FloppyGeometry){80, 2, 36, 5};
    default: return (FloppyGeometry){0};
    }
}

#endif
