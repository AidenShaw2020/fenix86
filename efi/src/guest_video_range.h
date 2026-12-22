/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_GUEST_VIDEO_RANGE_H
#define FENIX86_GUEST_VIDEO_RANGE_H

/* The two guest PCI RAM windows have independent lifetimes. Resolve
 * conflicts before mapping even one page. All register accesses, DMA
 * backends and incompatible mappings stay on the normal PC bus. */
static bool guest_video_range(const vm_t *vm, const PC *pc, bool aperture, GuestVideoWindow *view)
{
    if (!pc || !vm->a20_enabled)
        return false;
    if (aperture) {
        if (!wgpu_ram_window(pc->wgpu, &view->base, &view->size, &view->memory) ||
            view->size > 128u * 1024 * 1024)
            return false;
    } else {
        /* Like iomem_write32, PCI video memory remains addressable
         * when the guest is displaying a legacy mode. */
        if (!pc->vga || !pc->vga_mem || pc->vga_mem_size <= 0 ||
            pc->vga_mem_size > pc->vga_mem_capacity || pc->vga_mem_size > 16 * 1024 * 1024)
            return false;
        view->base = pc->pci_vga_ram_addr;
        view->size = (uint32_t)pc->vga_mem_size;
        view->memory = (uint8_t *)pc->vga_mem;
    }
    const uint32_t base = view->base;
    const uint64_t end = (uint64_t)base + view->size;
    if (!view->size || !view->memory || ((base | view->size | (uintptr_t)view->memory) & 4095) ||
        base < vm->ram_size || end > UINT64_C(0xfec00000))
        return false;
    if (pc->pci_vga_edid_addr && end > pc->pci_vga_edid_addr &&
        base < (uint64_t)pc->pci_vga_edid_addr + 4096)
        return false;
    if (aperture) {
        if (pc->pci_vga_ram_addr && end > pc->pci_vga_ram_addr &&
            base < (uint64_t)pc->pci_vga_ram_addr + pc->vga_mem_capacity)
            return false;
    } else if (wgpu_overlaps(pc->wgpu, base, end))
        return false;
    if (pc->voodoo2) {
        uint32_t offset;
        /* The Voodoo BAR is aligned to its own power-of-two size. */
        for (uint64_t addr = base; addr < end; addr = (addr | (VOODOO2_BAR_SIZE - 1u)) + 1)
            if (voodoo2_decode(pc->voodoo2, (uint32_t)addr, 1, &offset))
                return false;
    }
    return true;
}

#endif
