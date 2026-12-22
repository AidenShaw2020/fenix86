# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the actual Velocity9x surface selection function with simulated flips."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

patch = (ROOT / 'drivers/windows9x/velocity9x/fenix86-f86gcu.patch').read_text()
start = patch.index('+static int v9x_present_buffers_overlap(')
end = patch.index('\n int v9x_present_gdi_may_draw(', start)
lines = patch[start:end].rstrip().splitlines()
assert all(line.startswith('+') for line in lines)
functions = '\n'.join(line[1:] for line in lines)
SOURCE = r'''
#include <stdint.h>
#include "wgpu_triangle.h"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
typedef uint32_t DWORD;
typedef int32_t LONG;
enum {
    V9X_FLIP_IDLE=0, V9X_DDSCAPS_BACKBUFFER=1, V9X_DDSCAPS_FLIP=2,
    V9X_DDSCAPS_SYSTEMMEMORY=4, V9X_DDSCAPS_TEXTURE=8, V9X_DDSCAPS_PRIMARYSURFACE=16,
};
typedef struct { DWORD wWidth, wHeight; LONG lPitch; } Global;
typedef struct { Global *lpGbl; DWORD ddsCaps, offset; } V9X_DD_SURFACE_LCL;
static struct Hal {
    struct { DWORD width, height, bits_per_pixel, vram_bytes; } fb;
    struct { struct { LONG lDisplayPitch; } vmiData; } info;
} hal, *v9x_hal=&hal;
static DWORD v9x_present_offset, v9x_present_retiring, v9x_flip_state;
static DWORD v9x_present_cpu_locks, gdi, features;
static DWORD v9x_present_gdi_may_draw(void) { return gdi; }
static DWORD v9x_surface_offset(const V9X_DD_SURFACE_LCL *s) { return s->offset; }
static DWORD v9x_wgpu_portable_features(void) { return features; }
''' + functions + r'''
void start(void) {
    Global global={640,480,1280};
    const DWORD span=1280*480;
    V9X_DD_SURFACE_LCL a={&global,V9X_DDSCAPS_PRIMARYSURFACE|V9X_DDSCAPS_FLIP,0};
    V9X_DD_SURFACE_LCL b={&global,V9X_DDSCAPS_BACKBUFFER|V9X_DDSCAPS_FLIP,span};
    hal.fb.width=640; hal.fb.height=480; hal.fb.bits_per_pixel=16;
    hal.fb.vram_bytes=8*1024*1024;
    hal.info.vmiData.lDisplayPitch=1280;
    features=WGPU_FEATURE_RESIDENT_COLOR|WGPU_FEATURE_RESIDENT_FLAT_BATCH;
    CHECK(!v9x_present_resident_allowed(&a,0));
    CHECK(v9x_present_resident_allowed(&b,span));
    v9x_present_offset=span;
    CHECK(!v9x_present_resident_allowed(&b,span));
    CHECK(!v9x_present_resident_allowed(&a,0));
    features|=WGPU_FEATURE_RESIDENT_FILL|WGPU_FEATURE_RESIDENT_DISJOINT_FILL;
    for (unsigned i=0;i<8;i++) {
        V9X_DD_SURFACE_LCL *back=i%2 ? &b : &a, *front=i%2 ? &a : &b;
        v9x_present_offset=front->offset;
        v9x_present_retiring=back->offset;
        v9x_flip_state=1;
        CHECK(!v9x_present_resident_allowed(back,back->offset));
        v9x_flip_state=V9X_FLIP_IDLE;
        CHECK(v9x_present_resident_allowed(back,back->offset));
        CHECK(!v9x_present_resident_allowed(front,front->offset));
        v9x_present_cpu_locks=1;
        CHECK(!v9x_present_resident_allowed(back,back->offset));
        v9x_present_cpu_locks=0; gdi=1;
        CHECK(!v9x_present_resident_allowed(back,back->offset));
        gdi=0;
    }
    v9x_present_offset=span-2;
    CHECK(!v9x_present_resident_allowed(&a,0));
    v9x_present_offset=span;
    global.lPitch=1344;
    CHECK(!v9x_present_resident_allowed(&a,0));
    global.lPitch=1280;
    a.ddsCaps|=V9X_DDSCAPS_TEXTURE;
    CHECK(!v9x_present_resident_allowed(&a,0));
    ExitProcess(0);
}
'''

with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'hal_flip.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / f'flip-{arch}.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Ipc')
        exe = directory / f'flip-{arch}.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: alternating buffers, front and retiring spans, GDI, lock and format guards')
