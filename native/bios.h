/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_BIOS_H
#define FENIX86_BIOS_H

#define BIOS_MAGIC 0x30423842
#define BIOS_IMAGE 0x200000
/* The identity map switches to device memory at 3 GiB. Keep space
 * for the maximum heap and the page-rounded payload (0x4060018). */
#define BIOS_RUNTIME_MAX (0xc0000000 - BIOS_IMAGE - BIOS_HEAP_MAX - 0x4061000)
#define BIOS_INFO 0x7000
#define BIOS_E820 0x5000
#define BIOS_MAX_E820 96
#define BIOS_PAGE_ROOT 0x20000
#define BIOS_STAGE2_SECTORS 16
#define BIOS_UPDATER_SECTORS 32
#define BIOS_SLOT_MAGIC 0x31533842
#define BIOS_SLOT_OFFSET 0x1a0
#define BIOS_HEAP_MIN 0x2400000
/* 256 MiB guest, 32 MiB overhead, 112 MiB Voodoo2, 128 MiB WGPU and 34 MiB overlay. */
#define BIOS_HEAP_MAX 0x24000000

#define BI_BITS 4
#define BI_IMAGE_SIZE 8
#define BI_ENTRY 12
#define BI_PAYLOAD_SIZE 16
#define BI_PAYLOAD_BASE 20
#define BI_HEAP_BASE 24
#define BI_HEAP_SIZE 28
#define BI_E820_COUNT 32
#define BI_FB_BASE 36
#define BI_FB_SIZE 40
#define BI_FB_WIDTH 44
#define BI_FB_HEIGHT 48
#define BI_FB_STRIDE 52
#define BI_FB_FORMAT 56
/* The on-disk first manifest may point to a second runtime manifest. */
#define BI_ALTERNATE_LBA 60
#define BI_EDID_BYTES 64
#define BI_EDID 68

#ifndef __ASSEMBLER__
#include "boot.h"

typedef struct {
    uint32_t magic, bits, image_size, entry, payload_size, payload_base;
    uint32_t heap_base, heap_size, e820_count;
    uint32_t fb_base, fb_size, fb_width, fb_height, fb_stride, fb_format;
    uint32_t alternate_lba, edid_bytes;
    uint8_t edid[256];
} BiosInfo;

typedef struct {
    uint64_t base, size;
    uint32_t type, attributes;
} E820Range;

_Static_assert(offsetof(BiosInfo, fb_format) == BI_FB_FORMAT, "BIOS handoff layout");
_Static_assert(offsetof(BiosInfo, edid) == BI_EDID, "BIOS EDID layout");
_Static_assert(sizeof(E820Range) == 24, "E820 range layout");
#endif

#endif
