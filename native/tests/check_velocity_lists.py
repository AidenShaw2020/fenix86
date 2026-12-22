# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise Velocity9x affine and perspective list packing against the original per-triangle path."""
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

patch = (ROOT / 'drivers/windows9x/velocity9x/fenix86-f86gcu.patch').read_text()
start = patch.index('+static int v9x_d3d_soft_portable_packet(')
end = patch.index('+/* A Win9x callback', start)
pack = '\n'.join(line[1:] for line in patch[start:end].splitlines())
with zipfile.ZipFile(ROOT / 'drivers/windows9x/velocity9x/velocity9x-wysedos-g5k-src.zip') as archive:
    driver = archive.read('velocity9x/src/display32/d3d/d3d_soft.c').decode('latin1').replace('\r\n', '\n')

def extract(signature):
    pos = driver.index(signature)
    return driver[pos:driver.index('\n}', pos) + 2] + '\n'

SOURCE = r'''
#include <stdint.h>
#include <stddef.h>
#include "wgpu_triangle.h"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
typedef uint32_t DWORD;
typedef int32_t LONG;
int _fltused;
#define V9X_D3D_SOFT_EXPONENT_MASK 0x7f800000ul
#define V9X_D3D_SOFT_MANTISSA_MASK 0x007ffffful
#define v9x_float_to_long(x) ((LONG)(x))
typedef int32_t v9x_s32;
typedef struct { int32_t sx,sy,sz,tu,tv; DWORD color; float rhw; } V9X_R3D_VERTEX;
typedef struct { int32_t x,y,z,u,v,red,green,blue,alpha,q,fog; } V9X_D3D_RASTER_VERTEX;
typedef struct { struct { DWORD width,height; } target; } V9X_R3D_DRAW;
#define V9X_D3D_RASTER_TEXCOORD_ONE 65536
#define V9X_D3D_RASTER_MIXED_BIAS 0x200000
#define V9X_D3D_RASTER_Q_ONE 65536
/* Supply already quantized inputs to both implementations. */
#define v9x_d3d_soft_coordinate(x,w) ((void)(w),(x))
#define v9x_d3d_soft_depth(z) (z)
#define v9x_d3d_soft_texcoord(x,w) ((void)(w),(x))
void *memcpy(void *dst,const void *src,size_t n) {
    for(unsigned i=0;i<n;++i)((unsigned char *)dst)[i]=((const unsigned char *)src)[i];
    return dst;
}
''' + ''.join(extract('static ' + s) for s in (
    'v9x_s32 v9x_d3d_soft_repeat_base(', 'void v9x_d3d_soft_normalise_axis(',
    'void v9x_d3d_soft_normalise(', 'void v9x_d3d_soft_vertex(',
    'int v9x_d3d_soft_is_nan(', 'void v9x_d3d_soft_perspective(')) + pack + r'''
static WgpuTextureTriangleCommand jobs[WGPU_TEXTURE_BATCH_LARGE_MAX],state;
static V9X_R3D_VERTEX input[3 * WGPU_TEXTURE_BATCH_LARGE_MAX];
static V9X_R3D_DRAW draw;
void start(void) {
    draw.target.width=state.triangle.width=640;
    draw.target.height=state.triangle.height=480;
    /* Glide carries normalized reciprocal W. Keep its non-affine values
       in the packet, saturating the 16.16 endpoint to the wire maximum. */
    static V9X_D3D_RASTER_VERTEX xyz[3];
    static WgpuTextureTriangleCommand packet;
    packet.texture.pixel_bytes=2;
    xyz[0].q=1;xyz[1].q=32768;xyz[2].q=65536;
    CHECK(v9x_d3d_soft_portable_packet(&packet,xyz));
    CHECK(packet.texture.vertices[0].q==1 && packet.texture.vertices[1].q==32768 &&
          packet.texture.vertices[2].q==65535);
    xyz[0].q=xyz[1].q=65536;
    CHECK(v9x_d3d_soft_portable_packet(&packet,xyz));
    for(unsigned i=0;i<3;i++) CHECK(packet.texture.vertices[i].q==1);
    for(unsigned mode=0;mode<256;mode++) {
        unsigned wrapping=(mode&3)==3;
        state.texture.pixel_bytes=(mode&1)?2:0;
        state.texture.flags=(mode&4)?WGPU_TEXTURE_BLEND_ALPHA:0;
        state.triangle.flags=WGPU_TRIANGLE_GOURAUD |
            (mode&8?WGPU_TRIANGLE_ALPHA_TEST:0) |
            (mode&16?WGPU_TRIANGLE_BLEND_DIFFUSE_ALPHA:0) |
            (mode&32?WGPU_TRIANGLE_BLEND_ADDITIVE:0);
        for(unsigned n=1;n<=WGPU_TEXTURE_BATCH_LARGE_MAX;n++) {
            for(unsigned k=0;k<n*3;k++) {
                V9X_R3D_VERTEX *p=input+k;
                p->rhw=(k%6<3) ? 1.0f : (k%3==0 ? 0.25f : k%3==1 ? 0.5f : 1.0f);
                p->sx=k*7; p->sy=470-k; p->sz=k*777;
                p->tu=(int)k*12345-534567; p->tv=152345-(int)k*65536/3;
                p->color=0xff000000u|((k*594501u)&0xffffff);
                if((mode&64) && k==3*n-1) p->color^=0x9a000000u;
            }
            int ok=v9x_d3d_soft_pack_list(jobs,&state,input,n,wrapping,mode&128);
            for(unsigned j=0;j<n;j++) {
                V9X_D3D_RASTER_VERTEX tri[3];
                WgpuTextureTriangleCommand ref=state;
                for(unsigned k=0;k<3;k++)v9x_d3d_soft_vertex(input+j*3+k,&draw,wrapping,tri+k);
                if((mode&128) && state.texture.pixel_bytes)
                    v9x_d3d_soft_perspective(input+j*3,tri);
                if(wrapping)v9x_d3d_soft_normalise(tri);
                int accepted=v9x_d3d_soft_portable_packet(&ref,tri);
                if(j+1==n) CHECK(accepted==ok);
                if(!accepted)break;
                for(unsigned i=0;i<sizeof(ref);i++)
                    CHECK(((unsigned char *)&jobs[j])[i]==((unsigned char *)&ref)[i]);
            }
        }
    }
    ExitProcess(0);
}
'''
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'hal_lists.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / f'lists-{arch}.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Ipc', '-fno-builtin')
        exe = directory / f'lists-{arch}.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: 6144 affine and perspective batches, original packet bytes and refusal behavior')
