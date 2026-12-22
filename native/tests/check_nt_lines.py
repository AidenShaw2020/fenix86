# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the actual NT5 line expansion and bounds with a recording triangle sink."""
from pathlib import Path
import tempfile
import subprocess
import os

root = Path(__file__).resolve().parents[2]


def extract(path, begin, end):
    source = (root / path).read_text()
    start = source.index(begin)
    return source[start:source.index(end, start)]


code = r'''
#include <stdbool.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t DWORD;
typedef int32_t LONG;
typedef uint8_t BYTE;
typedef int BOOL, HRESULT, PDEV;
typedef struct { DWORD cull,shade; } WgpuD3dContext;
typedef struct { DWORD width,height; } WgpuNtFill;
typedef struct { BYTE *buffer; DWORD stride,count; } WgpuD3dVertices;
enum { DD_OK=0, DDERR_INVALIDPARAMS=-1, D3DCULL_NONE=1, D3DSHADE_FLAT=1, D3DPT_TRIANGLELIST=4 };
static unsigned calls, fail;
static DWORD packets[2][6][8];
static HRESULT wgpu_d3d_draw_triangles(PDEV *pd,const WgpuD3dContext *c,const WgpuNtFill *t,
    const BYTE *v,DWORD stride,DWORD fvf,DWORD first,DWORD count,DWORD tris,
    const BYTE *idx,DWORD size,int primitive){
    assert(c->cull==1 && !first && !idx && count==6 && tris==2 && primitive==4);
    assert(calls<2);
    for(unsigned i=0;i<6;i++)memcpy(packets[calls][i],v+i*stride,stride);
    return ++calls==fail ? -2:0;
}
''' + extract('drivers/nt/display/d3d_hal.inc','static LONG wgpu_d3d_fixed_coordinate(',
              'static BOOL wgpu_d3d_triangle_culled(') + extract(
    'drivers/nt/display/d3d_hal.inc','static DWORD wgpu_d3d_line_coord(', 'static HRESULT wgpu_d3d_commands('
) + r'''
int main(void){
    WgpuD3dContext c={3,1};
    WgpuNtFill t={640,480};
    DWORD data[4][8]={{0},{0x41200000,0x41200000,0,0,12},{0x41a00000,0x41200000,0,0,34},{0x41a00000,0x41a00000,0,0,56}};
    WgpuD3dVertices v={(BYTE*)data,32,4};
    #define DRAW(n,strip) wgpu_d3d_lines(NULL,&c,&t,&v,0x1c4,1,n,strip)
    assert(DRAW(2,0)==-1 && DRAW(3,1)==-1 && DRAW(~0u,1)==-1 && calls==0);
    assert(DRAW(2,1)==0 && calls==2 && c.cull==3);
    assert(packets[0][0][1]==0x41180000 && packets[0][5][1]==0x41280000);
    assert(packets[1][0][0]==0x419c0000 && packets[1][5][0]==0x41a40000);
    assert(packets[0][5][4]==12 && packets[1][0][4]==34);
    calls=0;fail=1;c.shade=2;
    assert(DRAW(2,1)==-2 && calls==1 && c.cull==3 && packets[0][5][4]==34);
    calls=0;fail=0;data[3][0]=0x7fc00000;
    assert(DRAW(2,1)==-1 && !calls && c.cull==3);
    assert(DRAW(1,0)==0 && calls==1);
    puts("NT5 line strip/list geometry, color, bounds, cull restoration PASS");
}
'''
with tempfile.TemporaryDirectory() as test:
    src = Path(test) / 'test.c'
    exe = Path(test) / 'test.exe'
    src.write_text(code)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
