# SPDX-License-Identifier: GPL-3.0-or-later
"""Check instruction fetch around the invalid tag and 32-bit address wrap."""
from pathlib import Path
import tempfile, subprocess, os
s=(Path(__file__).resolve().parents[2]/'pc/i386.c').read_text()
a=s.index('#define IFETCH_HIT(address, size)')
code=r'''#include <stdint.h>
#include <stdio.h>
typedef uint32_t uword;
#define likely(x) (x)
''' + s[a:s.index('\n\n',a)] + r'''
int main(void) {
    struct Line { uword prefetch_base; struct {uword laddr;} ifetch; } line, *cpu = &line;
    unsigned bad=0;
    for (unsigned i=0;i<64;i++){
        cpu->prefetch_base=UINT32_MAX;
        bad+=PREFETCH_HIT(i);
        bad+=PREFETCH_HIT(UINT32_MAX-i);
        cpu->prefetch_base=0;
        bad+=PREFETCH_HIT(i)!=(i<32);
        bad+=PREFETCH_HIT(UINT32_MAX-i);
        cpu->prefetch_base=UINT32_MAX-31;
        bad+=PREFETCH_HIT(UINT32_MAX-i)!=(i<32);
        bad+=PREFETCH_HIT(i);
    }
    for(unsigned size=1;size<=4;size*=2){
        for(unsigned i=0;i<4096;i++){
            uword a=UINT32_MAX-i;
            cpu->ifetch.laddr=UINT32_MAX;
            bad+=IFETCH_HIT(a,size);
            cpu->ifetch.laddr=0xfffff000u;
            bad+=IFETCH_HIT(a,size)!=(i+1>=size);
            bad+=IFETCH_HIT(i,size);
            cpu->ifetch.laddr=0;
            bad+=IFETCH_HIT(i,size)!=(4096-i>=size);
        }
    }
    printf("prefetch invalid and wrap edge mismatches: %u\n",bad);
    return bad!=0;
}
'''
with tempfile.TemporaryDirectory() as test:
    src=Path(test)/'test.c'
    exe=Path(test)/'test.exe'
    src.write_text(code)
    subprocess.run([os.environ.get('CC','cc'),'-std=c11','-O2',str(src),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)