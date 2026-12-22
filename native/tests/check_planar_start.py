# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the first planar frame and the integer-run stop conditions."""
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
#include <stdint.h>
#include <assert.h>
#include <stdio.h>
#define FENIX86_BUILD 1
typedef uint8_t u8;
typedef unsigned uword;
typedef struct {unsigned ip,code16,burst,burst_quiet_max; u8 bytes[4];} CPUI386;
static bool wyse_peek(CPUI386 *c,unsigned ip,u8 *v){
    if(ip>=4) return false;
    *v=c->bytes[ip]; return true;
}
''' + extract('pc/i386.c','static bool native_instruction_required(CPUI386 *cpu)\n{',
              'static bool wyse_burst_stop(') + r'''
typedef struct {
    int graphic_mode, vbe, full, clears;
    unsigned sr[5],gr[7],ar_index,vbe_regs[1];
    unsigned palette_gen,cursor_blink_time,planar_start,planar_palette;
    bool planar_pending;
    void *fb_dev;
} VGAState;
typedef void SimpleFBDrawFunc, FBDevice;
#define VGA_SR01_SCREEN_OFF 32
#define VBE_DISPI_INDEX_DPMS 0
#define vbe_enabled(s) ((s)->vbe)
#define simplefb_clear(...) (++s->clears)
#define vga_graphic_refresh(a,b,c,flag) (s->full=(flag)+1)
#define vga_text_refresh(...) ((void)0)
static unsigned tick,g_vga_refresh_us,g_vga_refresh_skips,g_vga_refresh_calls;
#define get_uticks() tick
''' + extract('pc/vga.c','void vga_refresh(VGAState *s,','/* force some bits') + r'''
int main(void){
    CPUI386 c={.burst=1,.burst_quiet_max=12};
    unsigned stops[]={0xe4,0xe6,0xec,0xee,0xfa,0xfb,0xd8,0xf4,0x9d,0xcd,0xcf,0xc3};
    for(unsigned i=0;i<sizeof stops/sizeof *stops;i++){
        c.bytes[0]=stops[i]; assert(native_instruction_required(&c));
    }
    c.bytes[0]=0x88;assert(!native_instruction_required(&c));
    c.bytes[0]=0x0f;c.bytes[1]=0x22;assert(native_instruction_required(&c));
    c.bytes[1]=0xb6;assert(!native_instruction_required(&c));
    for(unsigned k=0;k<6;k++){
        VGAState v={.graphic_mode=1,.ar_index=32,.palette_gen=UINT32_MAX-6};
        tick=UINT32_MAX-50000;
        v.gr[6]=1;
        if(k==2)v.vbe=1;
        if(k==3)v.sr[4]=8;
        if(k==4)v.gr[5]=64;
        vga_refresh(&v,0,0,0);
        if(k>=2 && k<=4){assert(v.full==2);continue;}
        assert(v.clears==1 && !v.full);
        tick+=99999;v.palette_gen+=15;
        vga_refresh(&v,0,0,0);assert(!v.full);
        if(k==0)tick++;
        if(k==1)v.palette_gen++;
        if(k==5)v.vbe=1;
        vga_refresh(&v,0,0,0);assert(v.full==2 && !v.planar_pending);
        vga_refresh(&v,0,0,0);assert(v.full==1 && v.clears==1);
    }
    puts("Planar first frame, timer and palette wrap, mode switches, burst stops PASS");
}
'''
with tempfile.TemporaryDirectory() as test:
    src = Path(test) / 'test.c'
    exe = Path(test) / 'test.exe'
    src.write_text(code)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
