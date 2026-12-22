# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path
import os,subprocess,tempfile
root=Path(__file__).resolve().parents[2]
src=(root/'pc/i386.c').read_text()
query=src[src.index('#define DRIVER_QUERY()'):src.index('#else',src.index('#define DRIVER_QUERY()'))]
ae=src[src.index('case 0xae: {'):src.index('#endif',src.index('case 0xae: {'))]
code=r'''
#include "wgpu_cpu.h"
#include <assert.h>
typedef unsigned u32;
static unsigned r[4],caps,flushed,translated;
#define REGi(i) r[i]
static unsigned get_caps(void) { return caps; }
#define bare_classic_cache_caps(cpu) get_caps()
#define bare_classic_flush_line(cpu,address) (flushed=(address))
#define TRY(x) do { if(!(x)) return -2; } while(0)
#define fetch8(cpu,out) (*(out)=op,1)
#define modsib(...) 1
#define translate8(cpu,p,flags,s,a) ((p)->addr1=0x203f,translated)
#define default_ud return -1
#define ebreak break
''' + query + r'''
static int ask(void) { DRIVER_QUERY() return 0; return 1; }
static int execute(unsigned op,int rep,int opsz16) {
    unsigned code16=0,modrm;
    struct {unsigned addr1;} meml;
    switch(0xae) {
''' + ae + r'''
    }
    return 0;
}
int main(void) {
    r[0]=WGPU_CPU_QUERY;
    assert(!ask() && execute(0xf0,0,0)==-1);
    caps=WGPU_CPU_FENCE;
    assert(execute(0xf8,0,0)==0 && execute(0x38,0,0)==-1);
    caps=WGPU_CPU_CAPS;
    r[1]=1;assert(!ask());
    r[1]=0;assert(ask() && r[0]==WGPU_CPU_SIGNATURE && r[2]==caps && !r[1] && !r[3]);
    assert(!ask());
    assert(!execute(0xe8,0,0) && !execute(0xf0,0,0) && !execute(0xf8,0,0));
    assert(execute(0x38,0,0)==-2 && !flushed);
    translated=1;
    assert(execute(0x38,1,0)==-1 && execute(0x38,0,1)==-1 && !flushed);
    assert(execute(0x30,0,0)==-1 && execute(0xc0,0,0)==-1);
    assert(!execute(0x38,0,0) && flushed==0x203f);
}
'''
with tempfile.TemporaryDirectory() as d:
    p=Path(d)/'cache.c'
    p.write_text(code)
    exe=p.with_suffix('.exe')
    subprocess.run([os.environ.get('CC','clang'),'-I'+str(root/'pc'),str(p),'-o',str(exe)],check=True)
    subprocess.run([exe],check=True)
    print('Classic driver CPUID, fences, cache operand and fault propagation PASS')