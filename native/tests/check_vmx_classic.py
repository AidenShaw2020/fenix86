# SPDX-License-Identifier: GPL-3.0-or-later
"""Hosted tests for legacy VMX controls and shadow page permissions."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

SOURCE = r'''
#define FENIX86_CLASSIC_VMX 1
/* Internal linkage lets the compiler omit unused interpreter entry points
 * and their math/runtime dependencies while still type-checking fpu.c. */
#include <stdbool.h>
#include <stdint.h>
struct FPU;
static __attribute__((unused)) struct FPU *fpu_new(void);
static __attribute__((unused)) void fpu_delete(struct FPU *);
static __attribute__((unused)) void fpu_set_native_store(struct FPU *, bool (*)(void *, bool, bool, int, uint32_t));
static __attribute__((unused)) bool fpu_exec1(struct FPU *, void *, int, int, unsigned);
static __attribute__((unused)) bool fpu_exec2(struct FPU *, void *, bool, int, int, int, uint32_t);
#include "fpu.c"
int _fltused;
void *memset(void *dst, int value, size_t count) {
    volatile unsigned char *p=dst;
    while(count--) *p++=(unsigned char)value;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t count) {
    for (size_t i=0; i<count; ++i) ((uint8_t*)dst)[i]=((const uint8_t*)src)[i];
    return dst;
}
static uint8_t bytes[108], fx[512];
static unsigned bound;
static FPU state;
bool cpu_load16(CPUI386 *cpu, int seg, uword addr, u16 *v) {
    (void)cpu; (void)seg;
    if (addr+2>bound) return false;
    memcpy(v,bytes+addr,2); return true;
}
bool cpu_load32(CPUI386 *cpu, int seg, uword addr, u32 *v) {
    (void)cpu; (void)seg;
    if (addr+4>bound) return false;
    memcpy(v,bytes+addr,4); return true;
}

#include "vmx_classic_controls.h"
#include "vmx_shadow.h"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
static _Alignas(4096) uint32_t mem[0x110000/4];
static uint32_t deny=PROC_SECONDARY, mandatory, secondary=PROC2_WBINVD_EXIT;
static uint64_t capabilities(uint32_t reg)
{
    CHECK(reg!=0x48c);
    if (reg==0x48b) {
        CHECK(!(deny&PROC_SECONDARY));
        return (uint64_t)secondary<<32;
    }
    return reg==0x482 ? ((uint64_t)~deny<<32)|mandatory : UINT64_C(0xffffffff00000000);
}
void start(void)
{
    for (unsigned stride=2; stride<=4; stride+=2) {
        bound=7*stride+80;
        bytes[0]=0x7f; bytes[1]=3;
        bytes[stride+1]=6<<3;
        /* ST0=normal in R6, ST1=negative zero in R7, ST2=infinity in R0. */
        bytes[stride*2]=0xfe; bytes[stride*2+1]=0x4f;
        unsigned data=stride*7;
        for(unsigned j=0;j<80;j++) bytes[data+j]=0;
        bytes[data+7]=0x80; bytes[data+8]=0xff; bytes[data+9]=0x3f;
        bytes[data+19]=0x80;
        bytes[data+27]=0x80; bytes[data+28]=0xff; bytes[data+29]=0x7f;
        CHECK(fprestore(&state,0,0,0,stride==2,true));
        CHECK(state.top==6 && fptags(&state)==0x4ffe);
        CHECK(fromf80(fpraw(fpreg(&state,0)))==1.0);
        classic_fpu_export(&state,fx);
        CHECK(fx[4]==0xc1 && fx[39]==0x80 && fx[57]==0x80);
        bytes[stride*2]=bytes[stride*2+1]=255;
        --bound;
        CHECK(!fprestore(&state,0,0,0,stride==2,true) && fptags(&state)==0x4ffe);
        CHECK(fprestore(&state,0,0,0,stride==2,false) && fptags(&state)==0xffff);
        classic_fpu_import(&state,fx);
        CHECK(fptags(&state)==0x4ffe);
    }
    CHECK(classic_clock_exit(0,2,0,0x202));
    CHECK(!classic_clock_exit(4,2,0,0x202));
    CHECK(!classic_clock_exit(0,3,0,0x202));
    CHECK(!classic_clock_exit(0,2,1,0x202));
    CHECK(!classic_clock_exit(0,2,2,0x202));
    CHECK(!classic_clock_exit(0,2,0,0x302));
    CHECK(!classic_clock_exit(0,2,0,0x10202));
    BareVmxControls c;
    CHECK(bare_classic_controls(0,capabilities,&c));
    CHECK(!c.secondary && (c.primary & PROC_UNCOND_IO_EXIT));
    CHECK(!bare_vmx_controls(0,capabilities,&c));
    deny=0;
    CHECK(bare_classic_controls(0,capabilities,&c));
    CHECK(c.secondary==PROC2_WBINVD_EXIT && (c.primary&PROC_SECONDARY));
    secondary=0;
    CHECK(bare_classic_controls(0,capabilities,&c) && !c.secondary && !(c.primary&PROC_SECONDARY));
    secondary|=PROC2_EPT;
    CHECK(!bare_classic_controls(0,capabilities,&c));
    secondary=0;
    deny=PROC_UNCOND_IO_EXIT;
    CHECK(!bare_classic_controls(0,capabilities,&c));
    deny=0;mandatory=PROC_USE_MSR_BITMAPS;
    CHECK(!bare_classic_controls(0,capabilities,&c));
    CHECK(classic_table_base(0x20f0,36*4096)==0x3000);
    CHECK(classic_table_base(0xfffff000u,4096)==0xfffff000u);
    CHECK(!classic_table_base(0xfffff001u,4096));
    CHECK(!classic_table_base(0xfffff000u,8192));
    CHECK(!classic_table_base(0,4096));
    CHECK(!classic_table_base(0x1000,0));
    CHECK(!classic_table_base(0x1000,1));
    ClassicMemory m={(uint8_t*)mem,sizeof(mem),0x1000,false,0,0,0,0,0,0,false,0,0,0};
    uint32_t p;
    bool rw;
    CHECK(classic_translate(&m,0x9ffff,&p,&rw) && rw && p==0x9f000);
    CHECK(!classic_translate(&m,0xa0000,&p,&rw));
    CHECK(!classic_translate(&m,0xf0000,&p,&rw));
    CHECK(!classic_translate(&m,sizeof(mem),&p,&rw));
    CHECK(!classic_translate(&m,0xffffffff,&p,&rw));
    m.paging=true;
    uint32_t *pd=mem+1024,*pt=mem+2048;
    pd[1]=0x2027;pt[7]=0x100067;
    CHECK(classic_translate(&m,0x407123,&p,&rw) && p==0x100000 && rw);
    static _Alignas(4096) uint8_t lfb[8192];
    pt[7]=0xe0001007u;
    CHECK(!classic_translate(&m,0x407123,&p,&rw));
    m.lfb_base=0xe0000000u; m.lfb_size=sizeof(lfb); m.lfb=lfb;
    CHECK(!classic_lfb_page(&m,0xdffff000) && !classic_lfb_page(&m,0xe0002000));
    CHECK(!classic_lfb_page(&m,0xe0000001) && classic_lfb_page(&m,0xe0000000));
    classic_touch(&m,0x407123,false);
    CHECK(classic_translate(&m,0x407123,&p,&rw) && !rw && p==0xe0001000u);
    CHECK(classic_host(&m,p)==(uintptr_t)(lfb+4096));
    /* Without a protection map a write fault must stay intercepted. */
    classic_touch(&m,0x407123,true);
    CHECK(pt[7]==0xe0001027u && classic_translate(&m,0x407123,&p,&rw) && !rw);
    static uint8_t video_guard[1 << 17];
    m.protected_pages=video_guard;
    video_guard[0xe0001000u >> 15]=2;
    classic_touch(&m,0x407123,true);
    CHECK(pt[7]==0xe0001027u && classic_translate(&m,0x407123,&p,&rw) && !rw);
    video_guard[0xe0001000u >> 15]=0;
    classic_touch(&m,0x407123,true);
    CHECK(classic_translate(&m,0x407123,&p,&rw) && rw);
    pt[7]=0xe0001065u;
    CHECK(classic_translate(&m,0x407123,&p,&rw) && !rw);
    pt[7]=0xe0001063u;
    CHECK(!classic_translate(&m,0x407123,&p,&rw));
    m.paging=false;
    CHECK(!classic_translate(&m,0xe0001000,&p,&rw));
    m.protected_pages=0;
    m.paging=true; m.lfb=0; pt[7]=0xe0001067u;
    CHECK(!classic_translate(&m,0x407123,&p,&rw));
    pt[7]=0x100067;
    static uint32_t slot[1024];
    pt[16]=pt[1023]=pt[7];
    memset(slot,0xff,sizeof(slot));
    classic_fill_shadow(&m,slot,1,7);
    CHECK(!slot[16] && !slot[1023] && !slot[0]);
    uintptr_t host_page=classic_host(&m,0x100000);
    uint32_t expect=(host_page<=UINT32_MAX && !(host_page&4095)) ? (uint32_t)host_page|7u : 0;
    CHECK(slot[7]==expect);
    classic_fill_shadow(&m,slot,1,1023);
    CHECK(slot[1023]==expect && !slot[7] && !slot[16]);
    pt[16]=pt[1023]=0;
    CHECK(classic_table_page(0x407000,0x406ff8,8));
    CHECK(!classic_table_page(0x407000,0x406ff8,7));
    CHECK(classic_table_page(0,0xfffffff8u,8));
    CHECK(!classic_table_page(0,0xfffffff8u,7));
    CHECK(!classic_table_page(0x406fff,0x407000,0xffff));
    m.gdt_base=0x407ffa;
    m.gdt_limit=15;
    CHECK(!classic_translate(&m,0x407123,&p,&rw));
    CHECK(classic_descriptor_page(&m,0x408fff));
    CHECK(!classic_descriptor_page(&m,0x409000));
    m.gdt_base=0;
    m.ldt_base=0x407000;
    CHECK(classic_translate(&m,0x407123,&p,&rw));
    m.has_ldt=true;
    CHECK(!classic_translate(&m,0x407123,&p,&rw));
    pt[7]=0x100007;
    classic_touch(&m,0x407000,true);
    CHECK(pt[7]==0x100007);
    m.has_ldt=false;
    pt[7]=0x100027;
    CHECK(classic_translate(&m,0x407000,&p,&rw) && !rw);
    pt[7]=0x100063;
    CHECK(!classic_translate(&m,0x407000,&p,&rw));
    pt[7]=0x2067;
    CHECK(classic_translate(&m,0x407000,&p,&rw) && !rw);
    pt[7]=0x1067;
    CHECK(classic_translate(&m,0x407000,&p,&rw) && !rw);
    pt[7]=0xa0067;
    CHECK(!classic_translate(&m,0x407000,&p,&rw));
    pd[1]=0x20a7;
    CHECK(!classic_translate(&m,0x407000,&p,&rw));
    static uint8_t guard[1<<17], video[65536];
    m.protected_pages=guard;
    pd[1]=0x2007;
    pt[7]=0x100007;
    classic_touch(&m,0x407000,false);
    CHECK(pd[1]==0x2027 && pt[7]==0x100027);
    CHECK(classic_translate(&m,0x407000,&p,&rw) && !rw);
    classic_touch(&m,0x407000,true);
    CHECK(pt[7]==0x100067 && classic_translate(&m,0x407000,&p,&rw) && rw);
    ClassicHints hints={0};
    classic_hints_select(&hints,&m);
    for(unsigned i=0;i<CLASSIC_HINT_COUNT+16;i++) classic_hint_add(&hints,4096*i+7);
    CHECK(hints.used==CLASSIC_HINT_COUNT && classic_hint_at(&hints,CLASSIC_HINT_COUNT-1)==16*4096);
    classic_hint_add(&hints,0x407123);
    CHECK(classic_hint_at(&hints,0)==0x407000);
    pt[7]=0x100027;
    CHECK(classic_translate(&m,classic_hint_at(&hints,0),&p,&rw) && !rw);
    pt[7]=0x100007;
    CHECK(!classic_translate(&m,classic_hint_at(&hints,0),&p,&rw) && pt[7]==0x100007);
    m.root ^= 4096;
    classic_hints_select(&hints,&m);
    CHECK(!hints.used);
    m.root ^= 4096;
    classic_hints_select(&hints,&m);
    classic_hint_add(&hints,0x407000);
    m.paging=false;
    classic_hints_select(&hints,&m);
    CHECK(!hints.used);
    m.paging=true;
    pt[7]=0x2007;
    guard[0]=4;
    classic_touch(&m,0x407000,true);
    CHECK(pt[7]==0x2007);
    pt[7]=0x100005;
    classic_touch(&m,0x407000,true);
    CHECK(pt[7]==0x100005);
    pt[7]=0xaf007;
    classic_touch(&m,0x407000,true);
    CHECK(pt[7]==0xaf007);
    m.chain4=video;
    classic_touch(&m,0x407000,true);
    CHECK(classic_translate(&m,0x407000,&p,&rw) && rw && p==0xaf000);
    CHECK(classic_host(&m,p)==(uintptr_t)(video+61440));
    pt[7]=0xb0067;
    CHECK(!classic_translate(&m,0x407000,&p,&rw));
    ExitProcess(0);
}
'''
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'irq.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / f'classic-{machine}.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Iefi/src', '-Inative', '-Ipc', '-ffunction-sections')
        exe = directory / f'classic-{machine}.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: classic VMX, x87 restore and shadow pages')
