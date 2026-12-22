# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the S5 PCI access policy against simulated registers."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

policy = (ROOT / 'native/laptop/acpi_s5_pci.c').read_text()
policy = policy[policy.index('/* Kabini'):].replace(
    '*(const volatile uint32_t *)(uintptr_t)NB_CONFIG', 'device'
).replace('(volatile uint8_t *)(uintptr_t)NB_CONTROL', '&control')
SOURCE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
typedef bool uacpi_bool;
typedef uint64_t uacpi_phys_addr, uacpi_u64;
typedef size_t uacpi_size;
typedef int uacpi_status;
enum { UACPI_STATUS_OK, UACPI_STATUS_MAPPING_FAILED };
typedef struct { uint32_t address; } BarePci;
static uint32_t device = 0x15351022, missing = UINT32_MAX;
static uint8_t control = 2;
typedef unsigned uacpi_interrupt_state;
static unsigned selector=7, route=5, irq;
static unsigned uacpi_kernel_disable_interrupts(void){ CHECK(!irq); return ++irq; }
static void uacpi_kernel_restore_interrupts(unsigned f){ CHECK(f==irq); irq=0; }
static void bare_pci_write(BarePci p,unsigned off,unsigned val){
    CHECK(irq && p.address==0x80000000u);
    if(off==0xf8) selector=val;
    else {CHECK(!selector && off==0xfc);route=val;}
}
static uint32_t bare_pci_read(BarePci p, unsigned off){
    if(p.address==0x80000000u){
        if(!off) return 0x15361022u;
        CHECK(irq);
        if(off==0xf8) return selector;
        CHECK(!selector && off==0xfc);return route;
    }
    CHECK(!off);
    switch(p.address) {
        case 0x80000800u: return 0x98371002u;
        case 0x8000a000u: return 0x780b1022u;
        case 0x8000c500u: return 0x15351022u;
        case 0x8000a400u: return missing;
    }
    return 0;
}
static struct header { unsigned length; } hdr={60};
static uint32_t mcfg[15]={[11]=0xe0000000,[13]=0xff000000};
typedef struct { struct header *hdr; void *ptr; } uacpi_table;
static int uacpi_table_find_by_signature(const char *sig, uacpi_table *t){
    CHECK(sig[0]=='M'); t->ptr=mcfg; t->hdr=&hdr; return 0;
}
static void uacpi_table_unref(uacpi_table *t){CHECK(t->ptr==mcfg);}
static int compare(const unsigned char *a,const unsigned char *c,size_t n){
    while(n--) if(*a++!=*c++) return 1;
    return 0;
}
#define memcmp(a,c,n) compare((const unsigned char*)(a),(const unsigned char*)(c),n)
''' + policy + r'''
void start(void){
    uint64_t v=0;
    CHECK(!bare_s5_pci_region(ECAM,0x2000000));
    hdr.length=59; bare_s5_pci_begin(); CHECK(!preparing);
    hdr.length=60; mcfg[11]^=1; bare_s5_pci_begin(); CHECK(!preparing);
    mcfg[11]^=1; device=0; bare_s5_pci_begin(); CHECK(!preparing);
    device=0x15351022; bare_s5_pci_begin(); CHECK(preparing);
    CHECK(bare_s5_pci_region(ECAM,0x2000000));
    CHECK(!bare_s5_pci_region(ECAM,0x2000001));
    CHECK(!bare_s5_pci_access(ECAM,ECAM+0xa4004,1,false,&v) && v==255);
    missing=0; CHECK(bare_s5_pci_access(ECAM,ECAM+0xa4004,1,true,&v));
    CHECK(bare_s5_pci_access(NB_CONFIG,NB_CONTROL+1,1,false,&v));
    CHECK(bare_s5_pci_access(NB_CONFIG,NB_CONTROL,2,true,&v));
    CHECK(!bare_s5_pci_access(NB_CONFIG,NB_CONTROL,1,false,&v) && v==2);
    v=0x43; CHECK(bare_s5_pci_access(NB_CONFIG,NB_CONTROL,1,true,&v));
    CHECK(control==2);
    v=0x42; CHECK(!bare_s5_pci_access(NB_CONFIG,NB_CONTROL,1,true,&v));
    CHECK(control==0x42); bare_s5_pci_end();
    CHECK(bare_s5_pci_access(NB_CONFIG,NB_CONTROL,1,false,&v));
    bare_s5_pci_cancel(); CHECK(control==2);
    control=0x42; bare_s5_pci_begin();
    CHECK(!bare_s5_pci_access(NB_CONFIG,NB_CONTROL,1,true,&v));
    bare_s5_pci_end(); bare_s5_pci_cancel(); CHECK(control==0x42);
    v=1; bare_s5_pci_begin();
    CHECK(bare_s5_pci_access(ECAM,ECAM+0xf8,1,true,&v));
    CHECK(bare_s5_pci_access(ECAM,ECAM+0xfc,4,false,&v));
    v=0;
    for(unsigned i=0;i<4;i++) CHECK(!bare_s5_pci_access(ECAM,ECAM+0xf8+i,1,true,&v));
    CHECK(!bare_s5_pci_access(ECAM,ECAM+0xfc,4,false,&v) && v==5);
    v=0x17; CHECK(bare_s5_pci_access(ECAM,ECAM+0xfc,4,true,&v));
    v=0x15; CHECK(!bare_s5_pci_access(ECAM,ECAM+0xfc,4,true,&v));
    CHECK(route==0x15 && selector==7 && !irq);
    bare_s5_pci_end(); bare_s5_pci_cancel();
    CHECK(route==5 && selector==7 && !irq);
    route=0x15; bare_s5_pci_begin(); v=0;
    CHECK(bare_s5_pci_access(ECAM,ECAM+0xfb,1,true,&v));
    for(unsigned i=0;i<4;i++) CHECK(!bare_s5_pci_access(ECAM,ECAM+0xf8+i,1,true,&v));
    v=5; CHECK(!bare_s5_pci_access(ECAM,ECAM+0xfc,4,true,&v));
    CHECK(route==5 && selector==7);
    bare_s5_pci_end(); bare_s5_pci_cancel();
    CHECK(route==0x15 && selector==7 && !irq);
    ExitProcess(0);
}
'''

with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 's5pci.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 's5pci.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Iefi/src')
        exe = directory / 's5pci.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: S5 PCI bounds, hardware guards and cancellation')
