# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise AMD-V packet mappings and invalidation without a physical GPU."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

svm = (ROOT / 'native/svm.c').read_text()
SOURCE = r'''
#include <stdbool.h>
#include <stdint.h>
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
enum { PAGE_BYTES=4096, PAGE_PRESENT_WRITE_USER=7, VMCB_TLB=0x5c };
static struct { bool a20; } live_svm;
static uint64_t npt_reset_alias[2][512];
static unsigned flushes, enabled, generation, base, size;
static _Alignas(4096) uint64_t tables[64][512];
static _Alignas(4096) uint8_t bytes[4<<20];
static uint8_t *backing=bytes;
static void *aligned_alloc(unsigned a, unsigned n) {
    CHECK(a==4096 && n==sizeof(tables)); return tables;
}
typedef struct { void *wgpu, *pcibus; unsigned pci_vga_ram_addr, vga_mem_size; } PC;
static void vmcb_write32(unsigned off, unsigned val) {
    CHECK(off==VMCB_TLB && val==1); ++flushes;
}
static bool wgpu_private_bar(void *w, void *b, unsigned *p, unsigned *s, uint8_t **ram) {
    CHECK(w && b); *p=base; *s=size; *ram=backing; return enabled;
}
static unsigned vga_request_base, vga_request_size;
static uint64_t vga_request_generation;
static uint64_t bare_pci_mapping_generation(void *b) { CHECK(b); return generation; }
''' + svm[svm.index('static uint64_t (*packet_tables)'):svm.index('static void svm_update_vga(')] + r'''
static void svm_update_vga(PC *p, unsigned a, unsigned s) { CHECK(p && !a && !s && !packet_count); }
''' + svm[svm.index('static void svm_sync_vga('):svm.index('static void svm_map_live_ram(')] + r'''
void start(void) {
    PC p={bytes,bytes,0,0};
    enabled=1; base=0xc0000000; size=sizeof(bytes);
    svm_sync_vga(&p);
    CHECK(!packet_count);
    live_svm.a20=true; svm_sync_vga(&p);
    CHECK(packet_count==2 && flushes==1);
    CHECK(npt_reset_alias[0][0]==((uintptr_t)tables|7));
    CHECK(tables[1][511]==((uintptr_t)&bytes[sizeof(bytes)-4096]|7));
    svm_sync_vga(&p); CHECK(flushes==1);
    base+=0x400000; ++generation; svm_sync_vga(&p);
    CHECK(!npt_reset_alias[0][0] && !npt_reset_alias[0][1] && packet_first==2 && flushes==3);
    enabled=0; ++generation; svm_sync_vga(&p);
    CHECK(!packet_count && !npt_reset_alias[0][2] && !npt_reset_alias[0][3]);
    enabled=1; npt_reset_alias[0][3]=123; ++generation; svm_sync_vga(&p);
    CHECK(!packet_count && !npt_reset_alias[0][2] && npt_reset_alias[0][3]==123);
    npt_reset_alias[0][3]=0; backing++; ++generation; svm_sync_vga(&p);
    CHECK(!packet_count);
    backing=bytes; base=0xfea00000; ++generation; svm_sync_vga(&p);
    CHECK(!packet_count);
    base=0xe0000000; ++generation; svm_sync_vga(&p); CHECK(packet_count==2);
    live_svm.a20=false; svm_sync_vga(&p); CHECK(!packet_count && !npt_reset_alias[0][256]);
    ExitProcess(0);
}
'''

with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'packets.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 'packets.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Iefi/src')
        exe = directory / 'packets.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: SVM private packet RAM, remapping, collisions and A20')
