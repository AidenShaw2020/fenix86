/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_BIOS_SCANOUT_H
#define FENIX86_BIOS_SCANOUT_H

/* The x64 BIOS loader maps 3..4 GiB as uncached 2 MiB identity pages.
 * Split only the pages that contain complete scanout pages. Keep the
 * surrounding aperture, MMIO and firmware mappings unchanged. */
static bool bios_scanout_pages(const BareFramebuffer *fb, uint64_t aperture,
                               uint64_t (*pt)[512], unsigned available,
                               volatile uint64_t *pd)
{
    const uint64_t page = 4096, large = page * 512;
    const uint64_t start = fb->span.base;
    const uint64_t bytes = (uint64_t)fb->stride_bytes * fb->height;
    if (!aperture || aperture > UINT32_MAX || start < aperture || start < 0xc0000000u ||
        (start & (page - 1)) || bytes > fb->span.size || bytes > (256u << 20) ||
        start > aperture + (256u << 20) - bytes || start + bytes > (1ull << 32))
        return false;
    const uint64_t end = (start + bytes) & ~(page - 1);
    const uint64_t first = start & ~(large - 1);
    if (end <= start || end - first > available * large) return false;

    /* Allow only hardware-set accessed/dirty bits to differ. */
    for (uint64_t base = first; base < end; base += large)
        if ((pd[base >> 21] & ~0x60ull) != (base | 0x9bull)) return false;
    for (uint64_t base = first; base < end; base += large, ++pt) {
        for (unsigned j = 0; j < 512; ++j) {
            uint64_t addr = base + j * page;
            (*pt)[j] = addr | 3u | ((addr >= start && addr < end) ? 0x80u : 0x18u);
        }
        pd[base >> 21] = (uintptr_t)*pt | 3u;
    }
    return true;
}
#endif
