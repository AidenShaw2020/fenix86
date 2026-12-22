# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the DP2 end-of-callback policy with a recording backend."""
from pathlib import Path
import tempfile
import subprocess
import os

root = Path(__file__).resolve().parents[2]
src = (root / "drivers/nt/display/d3d_hal.inc").read_text()
start = src.index("static BOOL wgpu_d3d_hidden_target(")
visible = src[start:src.index("/* DirectDraw calls this", start)]
start = src.index("done:\n#ifdef WGPU_NT_ENABLE_GROUPS", src.index("static DWORD WINAPI wgpu_d3d_draw("))
finish = src[start+6:src.index("    D3D_TRACE(dp2_status", start)]
code = r'''
#include <assert.h>
#include <stdio.h>
#define WGPU_NT_ENABLE_GROUPS
#define WGPU_NT_PIPELINE
#define WGPU_NT_SCENE_PIPELINE
#define WGPU_NT_SCENE_GROUPS
#define WGPU_NT_ADAPTIVE_GROUPS
#define WGPU_NT_OPENGL_ICD
#define WGPU_NT_GDI_PIPELINE
#define WGPU_NT_MATERIAL_GROUP_MAX 32
#define WGPU_NT_SYNC_RECORDS 128
#define D3D_TIMING_COUNT(a)
#define D3D_TIMING_ADD(a,b)
#define DD_OK 0
#define TRUE 1
#define DDSCAPS_VIDEOMEMORY 1
#define DDSCAPS_OFFSCREENPLAIN 2
#define DDSCAPS_BACKBUFFER 4
#define DDSCAPS_PRIMARYSURFACE 8
#define DDSCAPS_FRONTBUFFER 16
#define DDSCAPS_OVERLAY 32
#define DDSCAPS_FLIP 64
typedef int BOOL,HRESULT;
typedef unsigned DWORD,ULONG;
typedef unsigned long long ULONGLONG;
typedef struct {DWORD start,stride,w,h,Bpp,hsurf;} PDEV;
typedef struct {DWORD offset,pitch,width,height;} WgpuNtFill;
typedef struct {struct {DWORD dwCaps;} ddsCaps;} Surface;
typedef struct {Surface *target; BOOL scene_open;} WgpuD3dContext;
static BOOL wgpu_gdi_hook_ready;
static struct {struct {DWORD count;} packet;} d3d_group;
static PDEV *d3d_pipeline_device,*d3d_group_device;
static WgpuD3dContext *d3d_pipeline_context,*d3d_group_context;
static DWORD d3d_group_first,*d3d_group_error_offset;
static unsigned sends,flushes;
static int wgpu_d3d_group_send(PDEV *pd,BOOL q){
    assert(pd && q); sends++; d3d_group.packet.count=0; return 0;
}
static int wgpu_d3d_group_flush(PDEV *pd){
    assert(pd); flushes+=!!d3d_group.packet.count; d3d_group.packet.count=0; return 0;
}
static int wgpu_d3d_pipeline_target_matches(PDEV *pd,WgpuNtFill *t){return 1;}
''' + visible + r'''
static int d3d_portable_groups;
static void end_draw(PDEV *pd,WgpuD3dContext *context,WgpuNtFill target,int result){
    unsigned submit_threshold=16;
    BOOL can_defer=0;
''' + finish + r'''
}
int main(void){
    PDEV pd={0,1280,640,480,2,1};
    Surface s={{DDSCAPS_BACKBUFFER}};
    WgpuD3dContext ctx={&s,1};
    for(d3d_portable_groups=0;d3d_portable_groups<=1;d3d_portable_groups++)
    for(unsigned overlap=0;overlap<=1;overlap++)
    for(unsigned n=1;n<=(d3d_portable_groups?128:32);n++)
    for(unsigned k=0;k<6;k++){
        d3d_pipeline_device=overlap?&pd:NULL;
        d3d_pipeline_context=overlap?&ctx:NULL;
        sends=flushes=0;
        d3d_group.packet.count=n;
        d3d_group_device=NULL;
        d3d_group_context=NULL;
        ctx.scene_open=(k!=1);
        s.ddsCaps.dwCaps=DDSCAPS_BACKBUFFER|(k==2?DDSCAPS_OVERLAY:0);
        WgpuNtFill target={k==3?128:614400,1280,640,480};
        if(k==5)s.ddsCaps.dwCaps=DDSCAPS_OFFSCREENPLAIN|DDSCAPS_VIDEOMEMORY;
        end_draw(&pd,&ctx,target,k==4?-1:0);
        int hidden=k==0||k==5;
        int submit=hidden && n>=(d3d_portable_groups?128:overlap?24:8);
        assert(sends==submit && flushes==!hidden);
        assert((d3d_group_device==&pd)==(hidden&&!submit));
        assert(d3d_group.packet.count==(hidden&&!submit?n:0));
    }
    puts("1920 NT scene cases: hidden groups, adaptive thresholds, overlap, errors and scene end PASS");
}
'''
with tempfile.TemporaryDirectory() as test:
    path = Path(test) / "scene.c"
    exe = path.with_suffix(".exe")
    path.write_text(code)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2",
                    str(path), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
