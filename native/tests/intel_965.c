/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../gpu_universal/intel_965.h"

int main(void)
{
    const uint32_t pci = 0x2a028086u, base = 0x80000001u;
    uint32_t offset = 0;
    for (unsigned n = 0; n < 8; ++n) {
        uint32_t ctl = base | (n << 1);
        uint32_t pages = n < 3 ? 131072u >> n : 0;
        if (i965_gtt_entries(pci, ctl) != pages ||
            i965_gtt_entries(pci, ctl - 1) ||
            i965_gtt_entries(0x2a428086u, ctl))
            return 1;
        if (!pages) continue;
        uint32_t end = 0x80000u + pages * 4;
        if (!i965_gtt_span(pci, ctl, end, pages - 1, 1, &offset) || offset != end - 4)
            return 2;
        if (i965_gtt_span(pci, ctl, end - 1, 0, pages, &offset) ||
            i965_gtt_span(pci, ctl, end, pages, 1, &offset) ||
            i965_gtt_span(pci, ctl, end, 2, UINT32_MAX, &offset) ||
            i965_gtt_span(pci, ctl, end, UINT32_MAX, 2, &offset) ||
            i965_gtt_span(pci, ctl, end, 0, 0, &offset) ||
            i965_gtt_span(pci, ctl, end, 0, 1, 0) || offset != end - 4)
            return 3;
    }
    uint64_t address = 123;
    for (unsigned flags = 0; flags < 4096; ++flags) {
        uint32_t v = 0x89abc000u | flags;
        uint64_t expected = 0x89abc000u | ((uint64_t)((flags >> 4) & 15) << 32);
        unsigned type = flags & 0xf0fu;
        for (unsigned status = 0; status < 2; ++status) {
            address = 123;
            bool valid = status ? type == 0 : (type == 1 || type == 7);
            if (i965_page_address(v, status, &address) != valid ||
                address != (valid ? expected : 123)) return 4;
        }
    }
    static uint32_t mmio[I965_BAR_BYTES / 4];
    I965Snapshot s = {0};
    mmio[0x2020/4] = base;
    mmio[0x2024/4] = 4;
    mmio[0x2030/4] = 16;
    mmio[0x2034/4] = 8;
    mmio[0x2038/4] = 0x1000;
    mmio[0x203c/4] = 1;
    mmio[0x2080/4] = 0x2000;
    if (i965_snapshot(pci, mmio, sizeof(mmio)-1, &s) ||
        i965_snapshot(pci+1, mmio, sizeof(mmio), &s) ||
        i965_snapshot(pci, 0, sizeof(mmio), &s) ||
        i965_snapshot(pci, mmio, sizeof(mmio), 0) || s.control ||
        !i965_snapshot(pci, mmio, sizeof(mmio), &s) ||
        s.control != base || s.errors != 4 || s.tail != 16 || s.head != 8 ||
        s.start != 0x1000 || s.ring != 1 || s.status != 0x2000) return 5;
    mmio[0x2034/4] = UINT32_MAX;
    if (i965_snapshot(pci, mmio, sizeof(mmio), &s) || s.head != 8) return 6;
    I965Display d = {0};
    mmio[0x61100/4] = 0x80000000u;
    mmio[0x61180/4] = 0x40000000u;
    mmio[0x7019c/4] = 0x4000;
    mmio[0x7119c/4] = 0x9000;
    mmio[0x71184/4] = 0x80;
    mmio[0x6101c/4] = 0x3ff02ff;
    if (i965_display_snapshot(pci, mmio, sizeof(mmio)-1, &d) ||
        i965_display_snapshot(pci+1, mmio, sizeof(mmio), &d) || d.vga ||
        !i965_display_snapshot(pci, mmio, sizeof(mmio), &d) ||
        d.vga != 0x80000000u || d.lvds != 0x40000000u ||
        d.pipe[0].surface != 0x4000 || d.pipe[1].surface != 0x9000 ||
        d.pipe[1].offset != 0x80 || d.pipe[1].source != 0x3ff02ff) return 7;
    mmio[0x7119c/4] = UINT32_MAX;
    if (i965_display_snapshot(pci, mmio, sizeof(mmio), &d) ||
        d.pipe[1].surface != 0x9000) return 8;
    I965Display routes = {
        .vga = 0x80000000u, .lvds = 0xc0000300u, .panel = 0x80000000u, .power = 1,
        .pipe = {{0xc0000000u, 0x3ff02ff, 0x98000000u, 4096, 0, 0},
                 {0xc0000000u, 0x3ff02ff, 0x99000000u, 4096, 0, 0}}
    };
    if (!i965_shared_scanout(&routes)) return 9;
    routes.pipe[0].surface = 4096;
    if (i965_shared_scanout(&routes)) return 10;
    routes.vga |= 1u << 30;
    if (!i965_shared_scanout(&routes)) return 11;
    routes.pipe[1].offset = 0xfffffffcu;
    if (i965_shared_scanout(&routes)) return 12;
    routes.pipe[1].offset = 0;
    routes.panel |= 1u << 28;
    if (i965_shared_scanout(&routes)) return 13;
    routes.panel &= ~(1u << 28);
    routes.pipe[1].plane |= 1u << 10;
    if (i965_shared_scanout(&routes)) return 14;
    routes.pipe[1].plane &= ~(1u << 10);
    routes.vga |= 0xc00;
    if (i965_shared_scanout(&routes)) return 15;
    return i965_gtt_entries(pci, 1) || i965_gtt_entries(pci, UINT32_MAX);
}
