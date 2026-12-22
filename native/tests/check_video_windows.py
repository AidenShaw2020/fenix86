# SPDX-License-Identifier: GPL-3.0-or-later
"""Hosted tests for PCI video RAM views and conflicting BARs with simulated EPT."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

wgpu = (ROOT / 'pc/wgpu.c').read_text()
api = wgpu[wgpu.index('bool wgpu_overlaps('):wgpu.index('static void set_bar(')]
SOURCE = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
#define REG_BYTES 4096
#define VOODOO2_BAR_SIZE 0x1000000
#define EPT_R 1
#define EPT_W 2
#define EPT_WB 48
#define EPT_IGNORE_PAT 64
#define EPT_ADDR UINT64_C(0xffffffffff000)
typedef struct {
    uint32_t bar0, bar2;
    struct {
        int write, map_aperture;
        unsigned aperture_size;
        uint8_t *aperture;
        bool private_ram;
        int submit, resident_begin;
        bool isolated_commands;
    } be;
} WgpuState;
typedef struct {
    bool direct_vram;
} VGA;
typedef struct {
    VGA *vga;
    WgpuState *wgpu;
    unsigned *voodoo2;
    unsigned pci_vga_ram_addr, pci_vga_edid_addr, vga_mem_size, vga_mem_capacity;
    uint8_t *vga_mem;
} PC;
typedef struct {
    uint32_t base, size;
    uint8_t *memory;
} GuestVideoWindow;
typedef struct {
    unsigned ram_size;
    GuestVideoWindow video[2];
    bool a20_enabled;
    uint64_t exit_gpa;
} vm_t;

static bool voodoo2_decode(unsigned *v, unsigned a, int n, unsigned *tmp)
{
    (void)n;
    (void)tmp;
    return a - *v < VOODOO2_BAR_SIZE;
}
static unsigned flushes;
static bool ept_flush(void)
{
    flushes++;
    return true;
}
static uint64_t ptes[8192];
static uint64_t *ept_pte(uint64_t a)
{
    if (a < 0xf8000000u || a >= 0xfa000000u)
        return NULL;
    return &ptes[(a - 0xf8000000u) >> 12];
}

''' + api + r'''
#include "video_windows.h"
#include "vmx_shadow.h"

void start(void)
{
    for(unsigned port=0;port<=0xffff;++port) {
        uint64_t q=(uint64_t)port<<16;
        int controller=port==32 || port==33 || port==160 || port==161 || (port>=64 && port<=67);
        CHECK(vmx_video_unchanged_io(q)==controller);
        CHECK(vmx_video_unchanged_io(q|8)==(controller || port==0x3da || port==0x3ba));
        CHECK(!vmx_video_unchanged_io(q|1) && !vmx_video_unchanged_io(q|3|8));
        CHECK(!vmx_video_unchanged_io(q|16) && !vmx_video_unchanged_io(q|32|8));
    }
    WgpuState w = {0xf7000000, 0xf8000000, {0, 0, 0x1000000, (uint8_t *)0x11000000, false, 0, 0, false}};
    CHECK(!wgpu_register_dword(NULL,w.bar0));
    CHECK(wgpu_register_dword(&w,w.bar0) && wgpu_register_dword(&w,w.bar0+4092));
    CHECK(!wgpu_register_dword(&w,w.bar0+1) && !wgpu_register_dword(&w,w.bar0-4));
    CHECK(!wgpu_register_dword(&w,w.bar0+4096) && !wgpu_register_dword(&w,w.bar2));
    w.bar0=0;
    CHECK(!wgpu_register_dword(&w,0));
    w.bar0=0xf7000000;
    VGA v = {0};
    unsigned v2 = 0xf6000000;
    PC p = {&v, &w, &v2, 0xf9000000, 0xf7001000, 0x800000, 0x1000000, (uint8_t *)0x10000000};
    vm_t m = {.ram_size = 0x8000000, .a20_enabled = true, .exit_gpa = 0xf9000000};
    GuestVideoWindow probe;
    /* Classic and EPT must accept exactly the same VGA range. */
    CHECK(guest_video_range(&m,&p,false,&probe));
    static uint32_t guest[3072];
    static uint8_t protected_pages[1<<17];
    ClassicMemory classic = {.ram=(uint8_t*)guest,.size=sizeof(guest),.root=4096,.paging=true,
                             .protected_pages=protected_pages,
                             .lfb=probe.memory,.lfb_base=probe.base,.lfb_size=probe.size};
    uint32_t page; bool writable;
    guest[1025]=0x2027;
    guest[2048]=probe.base+probe.size-4096+7;
    CHECK(!classic_translate(&classic,0x400000,&page,&writable));
    classic_touch(&classic,0x400000,false);
    CHECK(classic_translate(&classic,0x400000,&page,&writable) && !writable);
    CHECK(classic_host(&classic,page)==0x107ff000);
    classic_touch(&classic,0x400000,true);
    CHECK(classic_translate(&classic,0x400000,&page,&writable) && writable);
    guest[2048]+=4096;
    CHECK(!classic_translate(&classic,0x400000,&page,&writable));
    guest[2048]=probe.base+0x63;
    CHECK(!classic_translate(&classic,0x400000,&page,&writable));
    guest[2048]=w.bar0+0x67;
    CHECK(!classic_translate(&classic,0x400000,&page,&writable));
    classic.paging=false;
    CHECK(!classic_translate(&classic,probe.base,&page,&writable));
    CHECK(map_video_fault(&m, &p) == 1 && m.video[0].size == p.vga_mem_size && v.direct_vram);
    CHECK(ptes[4096] == 0x10000033 && ptes[6143] == 0x107ff033 && !ptes[6144] && !ptes[4095]);
    m.exit_gpa = w.bar2;
    CHECK(map_video_fault(&m, &p) == 0 && !m.video[1].size);
    w.be.resident_begin = 1;
    w.be.isolated_commands = true;
    CHECK(!guest_video_range(&m,&p,true,&probe));
    w.be.private_ram = true;
    w.be.isolated_commands = false;
    CHECK(!guest_video_range(&m,&p,true,&probe));
    w.be.isolated_commands = true;
    CHECK(guest_video_range(&m,&p,true,&probe));
    w.be.map_aperture = 1;
    CHECK(!guest_video_range(&m,&p,true,&probe));
    w.be.map_aperture = 0;
    w.be.submit = 1;
    CHECK(!guest_video_range(&m,&p,true,&probe));
    w.be.submit = 0;
    ++w.be.aperture;
    CHECK(!guest_video_range(&m,&p,true,&probe));
    --w.be.aperture;
    w.be.resident_begin = 0;
    w.be.isolated_commands = false;
    CHECK(map_video_fault(&m, &p) == 1 && m.video[1].size == w.be.aperture_size && flushes == 2);
    CHECK(ptes[0] == 0x11000073 && ptes[4095] == 0x11fff073);
    w.bar0 = 0xf9001000;
    CHECK(sync_video_windows(&m, &p) && !m.video[0].size && !ptes[4096] && !ptes[6143]);
    w.bar0 = 0xf8001000;
    CHECK(sync_video_windows(&m, &p) && !m.video[1].size && !ptes[4095]);
    w.bar0 = 0xf7000000;
    v2 = 0xf8000000;
    CHECK(map_video_fault(&m, &p) == 0 && !m.video[1].size);
    v2 = 0xf9000000;
    CHECK(!guest_video_range(&m, &p, false, &probe));
    v2 = 0xf6000000;
    p.pci_vga_edid_addr = 0xf8fff000;
    CHECK(map_video_fault(&m, &p) == 0 && !m.video[1].size);
    p.pci_vga_edid_addr = 0xf97ff000;
    CHECK(!guest_video_range(&m, &p, false, &probe));
    p.pci_vga_edid_addr = 0;
    w.be.write = 1;
    CHECK(map_video_fault(&m, &p) == 0 && !m.video[1].size);
    w.be.write = 0;
    ptes[4095] = 1;
    CHECK(map_video_fault(&m, &p) == 0 && !m.video[1].size && !ptes[0] && ptes[4095] == 1);
    ptes[4095] = 0;
    w.bar2 = 0xf9000000;
    CHECK(!guest_video_range(&m, &p, false, &probe));
    m.exit_gpa = w.bar2;
    CHECK(map_video_fault(&m, &p) == 0 && !m.video[1].size);
    w.bar2 = 0xf8000000;
    p.pci_vga_ram_addr = 0xfff00000;
    CHECK(!guest_video_range(&m, &p, false, &probe));
    p.pci_vga_ram_addr = m.ram_size - 4096;
    CHECK(!guest_video_range(&m, &p, false, &probe));
    p.pci_vga_ram_addr = 0xf9000000;
    p.vga_mem++;
    CHECK(!guest_video_range(&m, &p, false, &probe));
    p.vga_mem--;
    m.a20_enabled = false;
    CHECK(!guest_video_range(&m, &p, false, &probe));
    m.exit_gpa = w.bar2;
    CHECK(map_video_fault(&m, &p) == 0 && !m.video[1].size);
    m.a20_enabled = true;
    w.be.submit = 1;
    CHECK(map_video_fault(&m, &p) == 0);
    w.be.submit = 0;
    w.be.map_aperture = 1;
    CHECK(map_video_fault(&m, &p) == 0);
    w.be.map_aperture = 0;
    w.be.resident_begin = 1;
    CHECK(map_video_fault(&m, &p) == 0);
    w.be.resident_begin = 0;
    CHECK(map_video_fault(&m, &p) == 1);
    CHECK(sync_video_windows(&m, NULL) && !m.video[1].size && !ptes[0]);
    m.exit_gpa = p.pci_vga_ram_addr;
    CHECK(map_video_fault(&m, &p) == 1);
    ptes[4096] = 0x9000033;
    CHECK(!sync_video_windows(&m, NULL) && ptes[4096] == 0x9000033);
    ExitProcess(0);
}
'''

with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'windows.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / f'video-{arch}.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Iefi/src', '-Inative')
        exe = directory / f'video-{arch}.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: guest video windows, conflicts and teardown')
