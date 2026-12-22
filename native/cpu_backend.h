/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_CPU_BACKEND_H
#define FENIX86_CPU_BACKEND_H

#include "x86.h"
#include "svm.h"
#include "vmx_guest.h"

#if UINTPTR_MAX == UINT32_MAX
/* IA-32 starts in a flat, unpaged address space. Use the same physical
 * addresses for the host while VMX is active. PAE also selects the matching
 * three-level NPT format on AMD. Guest addresses use separate nested tables. */
typedef struct {
    uintptr_t cr0, cr3, cr4;
} BareHostMode;

static bool bare_host_pae(BareHostMode *saved, uint32_t features)
{
    static _Alignas(4096) uint64_t root[4];
    static _Alignas(4096) uint64_t pd[4][512];
    const uint32_t required = (1u << 3) | (1u << 5) | (1u << 6) |
                              (1u << 24) | (1u << 26);
    if ((features & required) != required)
        return false;
    __asm__ volatile ("mov %%cr0,%0" : "=r"(saved->cr0));
    saved->cr3 = bare_page_root();
    saved->cr4 = read_cr4();
    if ((saved->cr0 & 0x8000000cu) || !(saved->cr0 & 1) ||
        (saved->cr4 & ((1u << 12) | (1u << 13))) || (rdmsr(0xc0000080) & (1u << 8)))
        return false;
    for (unsigned i = 0; i < 4; ++i) {
        root[i] = (uintptr_t)pd[i] | 1u;
        for (unsigned j = 0; j < 512; ++j)
            pd[i][j] = ((i * 512u + j) << 21) | 0x83u;
    }
    const uintptr_t cr4 = saved->cr4 | (1u << 5) | (1u << 9);
    __asm__ volatile ("mov %0,%%cr4; mov %1,%%cr3; mov %2,%%cr0"
        :: "r"(cr4), "r"((uintptr_t)root), "r"(saved->cr0 | 0x80000000u) : "memory");
    return true;
}

static void bare_host_unpage(const BareHostMode *saved)
{
    __asm__ volatile ("mov %0,%%cr0; mov %1,%%cr4; mov %2,%%cr3"
        :: "r"(saved->cr0), "r"(saved->cr4), "r"(saved->cr3) : "memory");
}
#endif

static bool bare_auto_cpu(PC *pc, bool legacy_bios)
{
    uint32_t leaf[4], ext[4];
    cpuid(1, 0, leaf);
    cpuid(0x80000000u, 0, ext);
    const bool extended = ext[0] >= 0x80000001u;
    if (extended)
        cpuid(0x80000001u, 0, ext);
    const bool svm = extended && (ext[2] & (1u << 2));
    const bool vmx = (leaf[2] & (1u << 5)) != 0;
    if (!vmx && !svm) {
        bare_serial("Fenix86: no host VMX or SVM\n");
        return false;
    }
#if UINTPTR_MAX == UINT32_MAX
    BareHostMode saved;
    if (!extended || !(ext[3] & (1u << 29)) || !bare_host_pae(&saved, leaf[3])) {
        bare_serial("Fenix86: IA-32 host paging prerequisites unavailable\n");
        return false;
    }
#endif
    const bool active = svm ? bare_svm_start(pc) : bare_vmx_start(pc);
#if UINTPTR_MAX == UINT32_MAX
    if (!active)
        bare_host_unpage(&saved);
#endif
    if (active && svm && legacy_bios)
        bare_svm_prepare_bios_pic();
    return active;
}
#endif
