# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the WDM material-group policy against a recording descriptor sink."""
import os
from pathlib import Path
import tempfile
import subprocess

root = Path(__file__).resolve().parents[2]
source = (root / "drivers/nt/wgpu_nt.c").read_text()
i = source.index('static NTSTATUS wgpu_coherent_group(')
code = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "wgpu_triangle.h"
#include "wgpu_material.h"
typedef unsigned int ULONG;
typedef unsigned char UCHAR;
typedef int BOOL, NTSTATUS;
#define NT_SUCCESS(a) ((a)>=0)
#define STATUS_INVALID_PARAMETER (-1)
#define STATUS_SUCCESS 0
#define TRUE 1
#define FALSE 0
typedef struct { ULONG stage_features; BOOL grouped_window; } WgpuNtDevice;
static unsigned opens, closes, emitted, validated, pin, reject;
static int wgpu_coherent_submit(WgpuNtDevice *dev,const WgpuColorWindow *w,
    unsigned size,unsigned flags,WgpuNtFillResult *result){
 assert(!dev->grouped_window && validated==3 && !opens && pin && !emitted);
 assert(w->width==640 && w->height==480 && size==sizeof(*w));
 assert(flags==WGPU_FLAG_BEGIN_STABLE_SAMPLERS);
 opens++;
 return 0;
}
static int wgpu_publish_group(WgpuNtDevice *dev,WgpuNtFillResult *result){
 assert(dev->grouped_window && opens && emitted==3);
 dev->grouped_window=0;
 closes++;
 return 0;
}
static int wgpu_coherent_material_draw(WgpuNtDevice *dev,const WgpuNtMaterialDraw *draw,
    WgpuNtFillResult *result){
 if(!result)return ++validated==reject ? -1:0;
 assert(validated==3 && dev->grouped_window==pin && emitted==draw->vertices[0].x);
 emitted++;
 return 0;
}
''' + source[i:source.index('\n#endif', i)] + r'''
int main(void){
 static unsigned buf[65536];
 WgpuNtMaterialGroup *g=(void*)buf;
 unsigned stride=wgpu_nt_material_bytes(3);
 for(unsigned n=1;n<=WGPU_NT_SYNC_RECORDS+1;n++){
    WgpuNtMaterialDraw *p=(void*)((unsigned char*)(g+1)+(n-1)*stride);
    p->size=sizeof(*p);
    p->vertex_count=3;
    g->count=n;g->size=sizeof(*g)+n*stride;
    assert(wgpu_nt_material_group_valid(g,g->size)==(n<=WGPU_NT_MATERIAL_GROUP_MAX));
    assert(wgpu_nt_sync_group_valid(g,g->size)==(n<=WGPU_NT_SYNC_RECORDS));
    assert(!wgpu_nt_sync_group_valid(g,g->size-1));
    p->vertex_count=0;
    assert(!wgpu_nt_sync_group_valid(g,g->size));
    p->vertex_count=3;
 }
 assert(!wgpu_nt_sync_group_valid(NULL,0));
 /* Count alone cannot bound the payload. Cross the byte cap with
    structurally valid maximum-length records. */
 g->count=0;
 g->size=sizeof(*g);
 do {
    assert(g->size+sizeof(WgpuNtMaterialDraw)<=sizeof(buf));
    WgpuNtMaterialDraw *p=(void*)((unsigned char*)g+g->size);
    p->size=sizeof(*p);
    p->vertex_count=WGPU_NT_MATERIAL_MAX_VERTICES;
    g->size+=wgpu_nt_material_bytes(p->vertex_count);
    ++g->count;
    assert(g->count<WGPU_NT_SYNC_RECORDS);
    assert(wgpu_nt_sync_group_valid(g,g->size)==(g->size-sizeof(*g)<=WGPU_NT_SYNC_BYTES));
 } while(g->size-sizeof(*g)<=WGPU_NT_SYNC_BYTES);
 memset(buf,0,sizeof(buf));
 g->size=sizeof(*g)+3*stride;
 g->count=3;
 WgpuNtFillResult result;
 for(unsigned mask=0;mask<8;mask++) for(unsigned mode=0;mode<7;mode++){
    WgpuNtDevice dev={mode==4?0:~0u,0};
    opens=closes=emitted=validated=0;
    reject=mode==5?3:0;
    pin=mode!=4 && mode!=5 && mode!=6;
    unsigned first=0;
    for(unsigned j=0;j<3;j++){
       WgpuNtMaterialDraw *d=(void*)((UCHAR*)(g+1)+stride*j);
       memset(d,0,stride);
       d->size=sizeof(*d);d->vertex_count=3;d->vertices[0].x=j;
       d->target=(WgpuNtFill){.offset=4096,.pitch=1280,.width=640,.height=480,.bpp=16};
       if(mode==6 && j==2)d->target.offset=4194304;
       if(mask&(1u<<j)){
           d->depth_flags=WGPU_NT_DEPTH_TEST;d->depth_offset=1048576;d->depth_pitch=1280;
           if(first && mode==1){d->depth_offset*=2;pin=0;}
           if(first && mode==2){d->depth_pitch+=128;pin=0;}
           first=1;
       }else{
           d->combine=WGPU_NT_TEXTURE_REPLACE;
           d->texture=(WgpuNtFill){.offset=mode==3?1048576:3145728,.pitch=128,.width=64,.height=64,.bpp=16};
           if(mode==3 && mask)pin=0;
       }
    }
    int r=wgpu_coherent_group(&dev,g,g->size,&result);
    assert((r<0)==!!reject && !dev.grouped_window);
    assert(opens==pin && closes==pin && emitted==(reject?0:3));
 }
 puts("56 NT depth combinations, aliases, ordered submission and validation PASS");
}
'''
with tempfile.TemporaryDirectory() as test:
    path = Path(test) / "depth.c"
    exe = path.with_suffix(".exe")
    path.write_text(code)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2",
                    "-I", str(root/"pc"), "-I", str(root/"drivers/nt"),
                    str(path), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
