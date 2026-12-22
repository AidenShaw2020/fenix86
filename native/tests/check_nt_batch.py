# SPDX-License-Identifier: GPL-3.0-or-later
"""Test WDM submission grouping against a synchronous descriptor sink."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
c=(root/'drivers/nt/wgpu_nt.c').read_text()
fn=c[c.index('static NTSTATUS wgpu_publish_group('):c.index('static NTSTATUS wgpu_coherent_draw(')]
h=r'''#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "wgpu_triangle.h"
typedef unsigned int ULONG;
typedef int BOOL, NTSTATUS;
#define STATUS_SUCCESS 0
#define NT_SUCCESS(v) ((v)>=0)
#define STATUS_NOT_SUPPORTED (-2)
#define FALSE 0
typedef struct { ULONG portable_features, grouped_window; WgpuTextureTriangleCommand packets[WGPU_TEXTURE_BATCH_LARGE_MAX]; } WgpuNtDevice;
typedef struct { unsigned fence; } WgpuNtFillResult;
static unsigned mixed;
static unsigned received, sent, tex, length, fail, expect;
static NTSTATUS wgpu_coherent_submit(WgpuNtDevice *dev, const void *buf, ULONG bytes, ULONG flags, WgpuNtFillResult *result) {
 if(flags==WGPU_FLAG_RESIDENT_END){
  assert(!dev->grouped_window && !bytes && !buf);
  ++sent;
  return fail==3?-1:0;
 }
 if(flags==WGPU_FLAG_RESIDENT_FLAT_BATCH || flags==WGPU_FLAG_RESIDENT_DRAW){
  ++sent;
  if(mixed==6){
   assert(sent==1 && bytes==2*sizeof(WgpuTextureTriangleCommand));
   return STATUS_NOT_SUPPORTED;
  }
  if(mixed){
   const WgpuTextureTriangleCommand *list=buf;
   const unsigned sizes[]={2,1,3,1};
   assert(sent<=4 && flags==WGPU_FLAG_RESIDENT_DRAW && dev->grouped_window);
   assert(bytes==sizes[sent-1]*sizeof(*list));
   if(sent==mixed)return -1;
   for(unsigned i=0;i<sizes[sent-1];i++){
    assert(list[i].triangle.color_offset==received++);
    assert((list[i].texture.vertices[2].q==2)==(sent%2==0));
   }
   return 0;
  }
  assert(dev->grouped_window && bytes==2*sizeof(WgpuTextureTriangleCommand));
  if(fail==1 || fail==3)return STATUS_NOT_SUPPORTED;
  return fail==2?-1:0;
 }
 const WgpuTextureTriangleCommand *list=buf;
 if(mixed==6){
  assert(!dev->grouped_window && sent>=2 && sent<=3);
  assert(flags==WGPU_FLAG_TEXTURE_BATCH);
  assert(bytes==(sent==2?2:5)*sizeof(*list));
  for(unsigned i=0;i<bytes/sizeof(*list);i++){
   assert(list[i].triangle.color_offset==received);
   assert(list[i].texture.vertices[2].q==((received==2 || received==6)?2:0));
   ++received;
  }
  ++sent;
  return 0;
 }
 const unsigned n=(length-received < expect) ? length-received : expect;
 assert(n>0 && n<=24);
 assert(flags==(n>1?(tex?WGPU_FLAG_TEXTURE_BATCH:WGPU_FLAG_FLAT_BATCH):(tex?WGPU_FLAG_TEXTURE_TRIANGLE:WGPU_FLAG_TRIANGLE)));
 assert(bytes==((n==1 && !tex)?sizeof(WgpuTriangleCommand):sizeof(*list)*n));
 for(unsigned i=0;i<n;++i){
  WgpuTextureTriangleCommand ref={0};
  ref.triangle.color_offset=received+i;
  if(tex)ref.texture.offset=~(received+i);
  assert(!memcmp(&ref,list+i,sizeof(ref)));
 }
 sent++;
 if(sent==fail)return -1;
 received+=n;
 result->fence=sent;
 return 0;
}
'''+fn+r'''
int main(void){
 static WgpuNtDevice dev;
 unsigned runs=0;
 for(unsigned f=0;f<8;f++) for(tex=0;tex<2;tex++)
 for(length=1;length<=256;length++) for(fail=0;fail<4;fail++) {
  memset(&dev,0xa5,sizeof(dev));
  dev.grouped_window=0;
  dev.portable_features=(f&1?WGPU_FEATURE_TEXTURE_BATCH:0)|(f&2?WGPU_FEATURE_FLAT_BATCH:0)|(f&4?WGPU_FEATURE_TEXTURE_BATCH_LARGE:0);
  expect=f&(tex?1:2)?(f&4?24:8):1;
  received=sent=0;
  unsigned count=0;
  WgpuNtFillResult r={0};
  int status=0;
  for(unsigned i=0;i<length;i++){
   WgpuTextureTriangleCommand cmd={0};cmd.triangle.color_offset=i;
   if(tex)cmd.texture.offset=~i;
   status=wgpu_coherent_append(&dev,&cmd,tex,&count,i+1==length,&r);
   if(status)break;
  }
  assert(!count);
  unsigned calls=(length+expect-1)/expect;
  if(fail&&fail<=calls){assert(status==-1&&sent==fail&&r.fence==fail-1);}
  else {assert(!status&&received==length&&sent==calls&&r.fence==sent);}
  ++runs;
 }
 for(tex=0;tex<2;tex++) for(fail=0;fail<4;fail++){
  dev.grouped_window=1;
  received=sent=0;
  length=expect=2;
  WgpuNtFillResult r={0};
  unsigned count=0;
  int status=0;
  for(unsigned i=0;i<2;++i){
   WgpuTextureTriangleCommand cmd={0};
   cmd.triangle.color_offset=i;
   if(tex)cmd.texture.offset=~i;
   status=wgpu_coherent_append(&dev,&cmd,tex,&count,i==1,&r);
  }
  assert(!count && (status==0)==(fail<=1));
  assert(sent==(fail==1?3:fail==3?2:1));
  assert(received==(fail==1?2:0));
  assert(dev.grouped_window==(fail==0 || fail==2));
 }
 fail=0;
 for(mixed=1;mixed<=6;mixed++){
  dev.grouped_window=1;
  received=sent=0;
  WgpuNtFillResult r={0};
  unsigned count=0;
  int status=0;
  for(unsigned i=0;i<7 && !status;i++){
   WgpuTextureTriangleCommand cmd={0};
   cmd.triangle.color_offset=i;
   cmd.texture.vertices[2].q=(i==2 || i==6)?2:0;
   status=wgpu_coherent_append(&dev,&cmd,1,&count,i==6,&r);
  }
  assert(!count);
  if(mixed==6){
   assert(!dev.grouped_window && !status && sent==4 && received==7);
   continue;
  }
  assert(dev.grouped_window);
  if(mixed<=4)assert(status==-1 && sent==mixed);
  else assert(!status && sent==4 && received==7);
 }
 puts("Resident interpolation changes, ordering and failures PASS");
 printf("%u descriptor order, bounds, optional features, single tails, failure propagation PASS\n",runs);
}
'''
with tempfile.TemporaryDirectory() as test:
    src = Path(test) / 'test.c'
    exe = Path(test) / 'test.exe'
    src.write_text(h)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2',
                    '-I', str(root / 'pc'), str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
