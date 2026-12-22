/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_PLANAR_RUN_H
#define FENIX86_PLANAR_RUN_H
/* Fast paths for protected-mode planar VGA transfers. Require normal
 * flat data segments, either no paging or ordinary 4K pages with
 * already established A/D bits.
 * No host aperture is mapped. Only simple write mode zero updates
 * one virtual plane directly. Other writes use the PC device bus. */
typedef struct {
    uint8_t *ram;
    uint64_t ram_size, exit_gpa;
    uint32_t code, limit, rip, rflags;
    struct { uint32_t rax, rbx, rcx, rdx, rsi, rdi, rbp; } regs;
} PlanarState;

typedef struct {
    const PlanarState *vm;
    uint32_t directory, count_page, user;
} PlanarWalk;

static bool planar_page(PlanarWalk *w, uint32_t linear, bool write, uint32_t *phys)
{
    if (w->directory == UINT32_MAX) {
        *phys = linear;
        return true;
    }
    const uint32_t need = 0x21u | w->user | (write ? 2u : 0u);
    const uint8_t *ram = w->vm->ram;
    uint32_t pde, pte;
    memcpy(&pde, ram + w->directory + (linear >> 22) * 4, 4);
    if ((pde & (need | 128u)) != need)
        return false;
    unsigned table = pde & ~4095u;
    if (table == w->count_page || (uint64_t)table + 4096 > w->vm->ram_size ||
        (table >= 0xa0000 && table < 0x100000))
        return false;
    memcpy(&pte, ram + table + ((linear >> 10) & 4092u), 4);
    if ((pte & need) != need || (write && !(pte & 64)))
        return false;
    *phys = (pte & ~4095u) | (linear & 4095u);
    return true;
}

/* Return only consecutive, accessible guest bytes, never a device address. */
static uint8_t *planar_bytes(PlanarWalk *w, uint32_t addr, uint32_t n, bool write)
{
    uint32_t first, last;
    if (!n || n > 4096 || addr > UINT32_MAX - n || !planar_page(w, addr, write, &first) ||
        (uint64_t)first + n > w->vm->ram_size || (first < 0x100000 && first + n > 0xa0000))
        return NULL;
    if ((addr & 4095u) + n > 4096 && (!planar_page(w, addr + n - 1, write, &last) || last != first + n - 1))
        return NULL;
    if ((first & ~4095u) == w->count_page || ((first + n - 1) & ~4095u) == w->count_page)
        return NULL;
    return w->vm->ram + first;
}

static bool planar_video(PlanarWalk *w, uint32_t addr, unsigned n, uint32_t *base)
{
    if (!n || addr > UINT32_MAX - n || !planar_page(w, addr, true, base) || *base < 0xa0000 ||
        *base >= 0xb0000 || n > 0xb0000 - *base || *base != w->vm->exit_gpa)
        return false;
    for (unsigned i = 4096 - (addr & 4095); i < n; i += 4096) {
        uint32_t p;
        if (!planar_page(w, addr + i, true, &p) || p != *base + i)
            return false;
    }
    return true;
}

static uint32_t planar_word(const uint8_t *p)
{
    uint32_t value;
    memcpy(&value, p, 4);
    return value;
}

static uint32_t planar_index(uint32_t x) { return ((x >> 4) & 0xfc0) | (x >> 26); }

/* Common 256-colour planar mode. A write does not consult the VGA
 * read selector. Limit this to the guest VGA when no PCI device can
 * intercept the cycle, and retain regular bus writes in other modes. */
static uint8_t *planar_lane(const PC *pc)
{
    VGAState *v = pc->vga;
    if (pc->wgpu || pc->voodoo2 || pc->pci_vga_ram_addr < 0xb0000 ||
        (pc->pci_vga_edid_addr && pc->pci_vga_edid_addr < 0xb0000) || !v->vga_ram || v->bank_offset ||
        v->vga_ram_size < 0x40000 || v->vga_ram_capacity < 0x40000 || (v->sr[4] & 8) ||
        (v->gr[6] & 15) != 5 || (v->gr[5] & 0x63) != 0x40 || (v->gr[3] & 0x1f) || v->gr[8] != 255)
        return NULL;
    unsigned mask = v->sr[2] & 15;
    if (!mask || (mask & (mask - 1)) || (v->gr[1] & mask))
        return NULL;
    return v->vga_ram + __builtin_ctz(mask);
}

static inline void planar_byte(const CPU_CB *bus, uint8_t *lane, uint32_t dst, uint8_t v)
{
    if (!lane) {
        bus->iomem_write8(bus->iomem, dst, v);
        return;
    }
    lane[4 * (dst - 0xa0000)] = v;
    g_vram_writes++;
}

static inline void planar_pair(const CPU_CB *bus, uint8_t *lane, uint32_t dst, uint16_t v)
{
    if (!lane) {
        bus->iomem_write16(bus->iomem, dst, v);
        return;
    }
    lane[4 * (dst - 0xa0000)] = (uint8_t)v;
    lane[4 * (dst - 0xa0000) + 4] = (uint8_t)(v >> 8);
    g_vram_writes += 2;
}

static bool planar_execute(PlanarState *vm, const PC *pc, uint32_t cr0, uint32_t dir,
                           uint32_t cs, uint32_t data)
{
    uint32_t ip = vm->rip, flags = vm->rflags;
    if (!(cr0 & 0x80000000u))
        dir = UINT32_MAX;
    else if ((uint64_t)dir + 4096 > vm->ram_size || (dir >= 0xa0000 && dir < 0x100000))
        return false;
    PlanarWalk walk = {vm, dir, UINT32_MAX, (cs & 0x60) == 0x60 ? 4 : 0};
    uint32_t lin = (uint32_t)vm->code + ip;
    if ((data & 3u) || ip < 22 || lin < 22 || (uint64_t)ip + 64 > vm->limit)
        return false;
    const uint8_t *p = planar_bytes(&walk, lin - 22, 86, false);
    if (!p)
        return false;
    p += 22;
    const CPU_CB *bus = &pc->cpu->cb;
    if (!bus->iomem_write8 || !bus->iomem_write16)
        return false;
    uint8_t *lane = planar_lane(pc);
    unsigned advance = 0, final_flags = 0x44;
    uint32_t ax = vm->regs.rax, bx = vm->regs.rbx, cx = vm->regs.rcx, dx = vm->regs.rdx;
    uint32_t si = vm->regs.rsi, di = vm->regs.rdi, bp = vm->regs.rbp, dst;
    if (p[0] == 0x88 && p[1] == 0x48 && p[2] == 0xb0) {
        /* Strided sprite column. ECX is reloaded from EDX on every trip.
         * The final TEST of zero leaves ZF and PF set, CF and OF clear. */
        static const uint8_t run[] = {0x89, 0xd1, 0x4a, 0x85, 0xc9, 0x74, 0x0b, 0x83, 0xc0,
                                      0x50, 0x8a, 0x0b, 0x43, 0x88, 0x48, 0xb0, 0xeb, 0xee};
        if (memcmp(p - 13, run, sizeof(run)) || !dx || dx > 255 || ax < 80 || ax > UINT32_MAX - dx * 80 ||
            bx > UINT32_MAX - dx || !planar_video(&walk, data + ax - 80, 80 * dx + 1, &dst))
            return false;
        const uint8_t *src = planar_bytes(&walk, data + bx, dx, false);
        if (!src)
            return false;
        planar_byte(bus, lane, dst, (uint8_t)cx);
        for (unsigned i = 0; i < dx; i++)
            planar_byte(bus, lane, dst + (i + 1) * 80, src[i]);
        ax += dx * 80;
        bx += dx;
        dx = UINT32_MAX;
        cx = 0;
        advance = 5;
    } else if (p[0] == 0x66 && p[1] == 0x89 && p[2] == 0x4a) {
        /* Gather two source bytes at stride four, emit one planar word. */
        static const uint8_t pair[] = {0x31, 0xc9, 0x8a, 0x48, 4,    0x66, 0x0f, 0xb6, 0x30,
                                       0xc1, 0xe1, 8,    0x83, 0xc2, 2,    1,    0xf1, 0x83,
                                       0xc0, 8,    0x66, 0x89, 0x4a, 0xfe, 0x4b, 0x75, 0xe5};
        if (memcmp(p - 20, pair, sizeof(pair)) || bx < 2 || bx > 128 || ax > UINT32_MAX - 8 * bx ||
            (dx & 1) || dx < 2 || dx > UINT32_MAX - 2 * bx ||
            !planar_video(&walk, data + dx - 2, 2 * bx, &dst))
            return false;
        const uint8_t *src = planar_bytes(&walk, data + ax, 8 * (bx - 1), false);
        if (!src)
            return false;
        while (true) {
            planar_pair(bus, lane, dst, (uint16_t)cx);
            if (!--bx)
                break;
            si = (si & 0xffff0000u) | src[0];
            cx = si + ((uint32_t)src[4] << 8);
            ax += 8;
            dx += 2;
            dst += 2;
            src += 8;
        }
        advance = 7;
    } else {
        const bool column = p[0] == 0x88 && p[1] == 7;
        unsigned delta1, delta2;
        uint32_t counter;
        if (p[0] == 0x88 && ((column && p[2] == 0x61 && p[3] == 0xc3) ||
                             (p[1] == 0x17 && (p[2] == 0x47 || p[2] == 0x8b || p[2] == 0xeb)))) {
            if (!planar_video(&walk, data + di, 1, &dst))
                return false;
            planar_byte(bus, lane, dst, (uint8_t)(column ? ax : dx));
            vm->rflags = flags & ~(1u << 16);
            vm->rip = ip + 2;
            return true;
        }
        if (column) {
            /* Two successive byte stores, interleaved source and palette lookups. */
            static const uint8_t head[] = {0x8b, 0xcd, 0x81, 0xc5};
            static const uint8_t mid[] = {0x88, 7, 0xc1, 0xe9, 25, 0x8b, 0xd5, 0x81, 0xc5};
            static const uint8_t body[] = {0x88, 0x5f, 80, 0xc1, 0xea, 25,   0x8a, 4,    0x0e, 0x81,
                                           0xc7, 160,  0,  0,    0,    0x8a, 0x1c, 0x16, 0xff, 0x0d};
            static const uint8_t end[] = {0x8a, 0, 0x8a, 0x1b, 0x75, 0xcd};
            if (memcmp(p - 8, head, sizeof(head)) || memcmp(p, mid, sizeof(mid)) ||
                memcmp(p + 13, body, sizeof(body)) || memcmp(p + 37, end, sizeof(end)))
                return false;
            delta1 = planar_word(p - 4);
            delta2 = planar_word(p + 9);
            counter = planar_word(p + 33);
            advance = 43;
        } else {
            /* Two SHLD pairs select the two 6-bit coordinates of a texture. */
            static const uint8_t head[] = {0x0f, 0xa4, 0xe9, 22, 0x8a, 0x33, 0x0f, 0xa4, 0xe9, 6, 0x81, 0xc5};
            static const uint8_t mid[] = {0x81, 0xe1, 0xff, 0x0f, 0, 0,    0x66, 0x89, 0x17, 0x0f, 0xa4,
                                          0xea, 22,   0x83, 0xc7, 2, 0x0f, 0xa4, 0xea, 6,    0x81, 0xc5};
            static const uint8_t body[] = {0x81, 0xe2, 0xff, 0x0f, 0,    0,    0x8a,
                                           4,    0x0e, 0x8a, 0x1c, 0x16, 0xff, 0x0d};
            static const uint8_t end[] = {0x8a, 0x10, 0x75, 0xc0};
            if (cx > 4095 || (di & 1) || memcmp(p - 22, head, sizeof(head)) ||
                memcmp(p - 6, mid, sizeof(mid)) || memcmp(p + 20, body, sizeof(body)) ||
                memcmp(p + 38, end, sizeof(end)))
                return false;
            delta1 = planar_word(p - 10);
            delta2 = planar_word(p + 16);
            counter = planar_word(p + 34);
            advance = 42;
        }
        if (counter > UINT32_MAX - 4 || ((data + counter) & 3))
            return false;
        uint8_t *count_ptr = planar_bytes(&walk, data + counter, 4, true);
        if (!count_ptr)
            return false;
        unsigned count = planar_word(count_ptr);
        unsigned stride = column ? 160u : 2u;
        uint32_t verify;
        walk.count_page = (uint32_t)(count_ptr - vm->ram) & ~4095u;
        if (count < 1 || count > 128 || di > UINT32_MAX - count * stride || walk.count_page == dir ||
            !planar_page(&walk, data + counter, true, &verify) || !planar_bytes(&walk, lin - 22, 86, false) ||
            !planar_video(&walk, data + di, column ? count * stride - 79 : count * stride, &dst))
            return false;
        unsigned length = column ? 128 : 4096;
        if (si > UINT32_MAX - length)
            return false;
        const uint8_t *tex = planar_bytes(&walk, data + si, length, false);
        const uint8_t *a = planar_bytes(&walk, data + (ax & ~255u), 256, false);
        const uint8_t *b = planar_bytes(&walk, data + (bx & ~255u), 256, false);
        if (!a || !b || !tex)
            return false;
        while (true) {
            if (column) {
                planar_byte(bus, lane, dst, (uint8_t)ax);
                planar_byte(bus, lane, dst + 80, (uint8_t)bx);
                cx >>= 25;
                dx = bp >> 25;
                ax = (ax & ~255u) | a[tex[cx]];
                bx = (bx & ~255u) | b[tex[dx]];
            } else {
                planar_pair(bus, lane, dst, (uint16_t)dx);
                dx = planar_index(bp);
                ax = (ax & ~255u) | tex[cx];
                bx = (bx & ~255u) | tex[dx];
                dx = (dx & ~255u) | a[ax & 255];
            }
            bp += delta2;
            di += stride;
            dst += stride;
            if (!--count)
                break;
            if (column)
                cx = bp;
            else {
                cx = planar_index(bp);
                dx = (dx & 255u) | ((uint32_t)b[bx & 255] << 8);
            }
            bp += delta1;
        }
        memcpy(count_ptr, &count, 4);
        /* Some loops end with a conditional final pixel. The counter
         * write precedes this independent read, which may share its page.
         * Restrict folding to flat memory so no page walk can change. */
        const uint8_t *q = p + advance;
        if (dir == UINT32_MAX && q[0] == 0xf7 && q[1] == 5 && planar_word(q + 6) == 1 &&
            q[10] == (column ? 0x74 : 0x75) && q[11] == 6 && planar_word(q + 12) == 0x90909090 &&
            q[16] == 0x88 && q[17] == (column ? 7 : 0x17) && dst < 0xb0000 && data + di == dst &&
            planar_word(q + 2) <= UINT32_MAX - 4 && !(q[2] & 3)) {
            walk.count_page = UINT32_MAX;
            const uint8_t *cond = planar_bytes(&walk, data + planar_word(q + 2), 4, false);
            if (cond) {
                unsigned bit = planar_word(cond) & 1;
                if (bit == (unsigned)column)
                    planar_byte(bus, lane, dst, (uint8_t)(column ? ax : dx));
                advance += 18;
                final_flags = bit ? 0 : 0x44;
            }
        }
    }
    vm->regs.rax = ax;
    vm->regs.rbx = bx;
    vm->regs.rcx = cx;
    vm->regs.rdx = dx;
    vm->regs.rsi = si;
    vm->regs.rdi = di;
    vm->regs.rbp = bp;
    /* DEC 1 -> 0, previous ADD could not overflow, AND clears carry. */
    vm->rflags = (flags & ~0x108d5u) | final_flags;
    vm->rip = ip + advance;
    return true;
}

#ifndef FENIX86_PLANAR_CORE_ONLY
static bool planar_run_mode(vm_t *vm, const PC *pc, bool unpaged)
{
    if (vm->exit_gpa < 0xa0000 || vm->exit_gpa >= 0xb0000 || (vm->exit_qual & 3) != 2 || !vm->a20_enabled ||
        vm->chain_window || !pc->vga || vga_vbe_on(pc->vga))
        return false;
    uint32_t cr0 = vm_read(VMCS_GUEST_CR0), flags = vm_read(VMCS_GUEST_RFLAGS);
    if (!(cr0 & 1u) || (vm_read(VMCS_GUEST_CR4) & 0x300030u) || (flags & ((1u << 17) | (1u << 8))) ||
        (vm_read(VMCS_GUEST_DR7) & 255u) || vm_read(VMCS_GUEST_PENDING_DBG) ||
        (vm_read(VMCS_GUEST_INTERRUPTIBILITY) & 3) || (vm_read(VMCS_ENTRY_INTR_INFO) & VMX_EVENT_VALID))
        return false;
    uint32_t cs = vm_read(VMCS_GUEST_CS_AR), ds = vm_read(VMCS_GUEST_DS_AR);
    if (!(cs & (1u << 14)) || (ds & 0x1009eu) != 0x92u || vm_read(VMCS_GUEST_DS_LIMIT) != UINT32_MAX)
        return false;
    uint32_t ip = vm_read(VMCS_GUEST_RIP), data = vm_read(VMCS_GUEST_DS_BASE);
    uint32_t dir = vm_read(VMCS_GUEST_CR3) & ~4095u;
    PlanarState state = {vm->ram, vm->ram_size, vm->exit_gpa,
        vm_read(VMCS_GUEST_CS_BASE), vm_read(VMCS_GUEST_CS_LIMIT), ip, flags,
        {vm->regs.rax, vm->regs.rbx, vm->regs.rcx, vm->regs.rdx,
         vm->regs.rsi, vm->regs.rdi, vm->regs.rbp}};
    if (!planar_execute(&state, pc, unpaged ? 0 : cr0, dir, cs, data))
        return false;
    vm->regs.rax = state.regs.rax;
    vm->regs.rbx = state.regs.rbx;
    vm->regs.rcx = state.regs.rcx;
    vm->regs.rdx = state.regs.rdx;
    vm->regs.rsi = state.regs.rsi;
    vm->regs.rdi = state.regs.rdi;
    vm->regs.rbp = state.regs.rbp;
    vm_write(VMCS_GUEST_RFLAGS, state.rflags);
    vm_write(VMCS_GUEST_RIP, state.rip);
    return true;
}

static bool planar_run(vm_t *vm, const PC *pc)
{
    return planar_run_mode(vm, pc, false);
}
#endif
#endif
