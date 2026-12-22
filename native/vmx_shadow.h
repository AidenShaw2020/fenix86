/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_VMX_SHADOW_H
#define FENIX86_VMX_SHADOW_H
#include <stdint.h>
#include <string.h>
#include <stdbool.h>

/* A short-lived non-PAE user address space. Never copy a guest PTE into
 * the processor tables. Missing A/D bits require an interpreter access.
 * Device apertures, ROM and guest paging structures stay intercepted. */
typedef struct {
    uint8_t *ram;
    uint32_t size, root;
    bool paging;
    const uint8_t *protected_pages;
    uint8_t *chain4;
    uint32_t gdt_base, gdt_limit, ldt_base, ldt_limit;
    bool has_ldt;
    uint32_t lfb_base, lfb_size;
    uint8_t *lfb;
} ClassicMemory;

/* The legacy walker can address only complete pages below 4 GiB.
 * The caller reserves bytes + 4095 bytes, allowing for alignment. */
static inline uintptr_t classic_table_base(uintptr_t raw, size_t bytes)
{
    if (!raw || raw > UINT32_MAX - 4095u || !bytes || (bytes & 4095u) || bytes > UINT32_MAX)
        return 0;
    uintptr_t base = (raw + 4095u) & ~(uintptr_t)4095;
    return base <= UINT32_MAX - (bytes - 1) ? base : 0;
}

/* Save only linear addresses, never guest permissions or host mappings.
 * Reset on CR3 changes. Replay must walk the current tables without
 * speculatively marking guest pages as accessed or dirty. */
enum { CLASSIC_HINT_COUNT = 256 };
typedef struct {
    uint32_t linear[CLASSIC_HINT_COUNT], root;
    unsigned next, used;
} ClassicHints;

static inline void classic_hints_select(ClassicHints *h, const ClassicMemory *m)
{
    if (!m->paging || h->root != m->root) {
        h->next = h->used = 0;
        h->root = m->root;
    }
}

static inline void classic_hint_add(ClassicHints *h, uint32_t address)
{
    h->linear[h->next++ % CLASSIC_HINT_COUNT] = address & ~4095u;
    if (h->used < CLASSIC_HINT_COUNT)
        ++h->used;
}

static inline uint32_t classic_hint_at(const ClassicHints *h, unsigned i)
{
    return h->linear[(h->next - 1 - i) % CLASSIC_HINT_COUNT];
}

/* Include the initial partial page and handle linear address wrap. */
static inline bool classic_table_page(uint32_t linear, uint32_t base, uint32_t limit)
{
    return ((linear | 4095u) - base) <= limit + 4095u;
}

static inline bool classic_descriptor_page(const ClassicMemory *m, uint32_t linear)
{
    return m->paging && (classic_table_page(linear, m->gdt_base, m->gdt_limit) ||
                         (m->has_ldt && classic_table_page(linear, m->ldt_base, m->ldt_limit)));
}

static inline bool classic_ram_page(const ClassicMemory *m, uint32_t page)
{
    return !(page & 4095) && page < 0xe0000000u && (page < 0xa0000 || page >= 0x100000) && page < m->size &&
           m->size - page >= 4096;
}

static inline bool classic_lfb_page(const ClassicMemory *m, uint32_t page)
{
    return m->paging && m->lfb && !(page & 4095u) && page >= m->lfb_base &&
           m->lfb_size >= 4096 && page - m->lfb_base <= m->lfb_size - 4096;
}

static inline uintptr_t classic_host(const ClassicMemory *m, uint32_t page)
{
    if (classic_lfb_page(m, page))
        return (uintptr_t)(m->lfb + (page - m->lfb_base));
    if (m->chain4 && page >= 0xa0000 && page < 0xb0000)
        return (uintptr_t)(m->chain4 + (page - 0xa0000));
    return (uintptr_t)(m->ram + page);
}

/* Set accessed/dirty only on an actual access, never on a speculative
 * neighbouring translation. Page-table writes still require emulation. */
static inline void classic_touch(const ClassicMemory *m, uint32_t linear, bool write)
{
    if (!m->paging || classic_descriptor_page(m, linear) || !classic_ram_page(m, m->root))
        return;
    uint32_t *pde = (uint32_t *)(m->ram + m->root) + (linear >> 22);
    if ((*pde & 0x85) != 5 || !classic_ram_page(m, *pde & ~4095u))
        return;
    uint32_t *pte = (uint32_t *)(m->ram + (*pde & ~4095u)) + ((linear >> 12) & 1023);
    if ((*pte & 5) != 5 || (write && !(*pte & *pde & 2)))
        return;
    uint32_t target = *pte & ~4095u;
    if (!classic_ram_page(m, target) && !classic_lfb_page(m, target) &&
        !(m->chain4 && target >= 0xa0000 && target < 0xb0000))
        return;
    if (write && (target == m->root || !m->protected_pages ||
                  (m->protected_pages[target >> 15] & (1u << ((target >> 12) & 7)))))
        return;
    *pde |= 32;
    *pte |= write ? 96 : 32;
}

static inline bool classic_translate(const ClassicMemory *m, uint32_t linear, uint32_t *offset,
                                     bool *writable)
{
    uint32_t page = linear & ~4095u;
    bool rw = true;
    if (m->paging) {
        if (classic_descriptor_page(m, linear) || !classic_ram_page(m, m->root))
            return false;
        const uint32_t *pd = (const uint32_t *)(m->ram + m->root);
        uint32_t pde = pd[linear >> 22];
        if ((pde & 0xa5) != 0x25 || !classic_ram_page(m, pde & ~4095u))
            return false;
        const uint32_t *pt = (const uint32_t *)(m->ram + (pde & ~4095u));
        uint32_t pte = pt[(linear >> 12) & 1023];
        if ((pte & 0x25) != 0x25)
            return false;
        page = pte & ~4095u;
        rw = (pde & 2) && (pte & 0x42) == 0x42 && page != m->root;
        if (rw && m->protected_pages) {
            rw = !(m->protected_pages[page >> 15] & (1u << ((page >> 12) & 7)));
        } else if (rw) {
            for (unsigned i = 0; i < 1024; i++)
                if ((pd[i] & 0xfffff081u) == (page | 1)) {
                    rw = false;
                    break;
                }
        }
    }
    if (!classic_ram_page(m, page) && !classic_lfb_page(m, page) &&
        !(m->chain4 && page >= 0xa0000 && page < 0xb0000))
        return false;
    *offset = page;
    *writable = rw;
    return true;
}

/* Paged guests discard the table after each slice. Validate a small
 * neighbourhood first and let subsequent faults fill distant entries.
 * Flat guests retain RAM mappings and benefit from the full table. */
static inline void classic_fill_shadow(const ClassicMemory *m, uint32_t *p, unsigned di, unsigned ti)
{
    unsigned first = m->paging ? ti & ~15u : 0;
    unsigned end = m->paging ? first + 16 : 1024;
    if (m->paging)
        memset(p, 0, 1024 * sizeof(*p));
    for (unsigned i = first; i < end; i++) {
        uint32_t off;
        bool writable;
        p[i] = 0;
        if (classic_translate(m, (di << 22) | (i << 12), &off, &writable)) {
            uintptr_t address = classic_host(m, off);
            if (address <= UINT32_MAX && !(address & 4095))
                p[i] = (uint32_t)address | (writable ? 7 : 5);
        }
    }
}
#endif
