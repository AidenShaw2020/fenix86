# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise VBE front-page reuse with deterministic display/guest interleavings."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b


vga = (ROOT / 'pc/vga.c').read_text()
helpers = vga[vga.index('static void vbe_set_page'):vga.index('#endif', vga.index('static void vbe_set_page'))]
src = r'''
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
typedef struct {
    uint32_t vbe_page_seq, vbe_start_addr, vbe_line_offset, vbe_shadow_key[5];
} VGAState;
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
void *memset(void *dst, int value, size_t n)
{
    while (n) ((volatile unsigned char *)dst)[--n] = value;
    return dst;
}
''' + helpers + r'''
static VGAState v;
void start(void)
{
    vbe_set_page(&v, 0, 1280);
    uint32_t seq = v.vbe_page_seq;
    v.vbe_shadow_key[4] = 480;
    vbe_set_page(&v, 0, 1280);
    CHECK(vbe_page_stable(&v, seq) && v.vbe_shadow_key[4] == 480);
    vbe_set_page(&v, 153600, 1280);
    vbe_set_page(&v, 0, 1280);
    CHECK(!vbe_page_stable(&v, seq) && !v.vbe_shadow_key[4]);
    seq = v.vbe_page_seq;
    vbe_set_page(&v, 0, 2048);
    CHECK(!vbe_page_stable(&v, seq));
    v.vbe_page_seq = 0xffffffffu;
    CHECK(!vbe_page_stable(&v, v.vbe_page_seq));
    v.vbe_page_seq = 0xfffffffeu;
    vbe_set_page(&v, 512, 2048);
    CHECK(!vbe_page_stable(&v, 0xfffffffeu));
    CHECK(vbe_page_stable(&v, 0) && v.vbe_start_addr == 512);
    ExitProcess(0);
}
'''
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'vbe_page.c'
    source.write_text(src)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 'vbe_page.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Inative')
        exe = directory / 'vbe_page.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: stable page, flip back, pitch, writer in progress, wrap')
