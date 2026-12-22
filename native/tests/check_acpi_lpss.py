# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the actual LPSS namespace-load exception with simulated registers."""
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
typedef uint64_t uacpi_phys_addr;
typedef size_t uacpi_size;
typedef struct { uint64_t base,size; } BareSpan;
typedef struct { unsigned firmware,rsdp,range_count; struct { BareSpan span; } ranges[1]; } BareBoot;
typedef struct { uint32_t length; uint8_t pad[32]; } Header;
static struct { Header h; unsigned char body[128]; } dsdt;
typedef union { Header *hdr; const void *ptr; } uacpi_table;
typedef struct { uint32_t addr; } BarePci;
static uint32_t gpu, pcr_reg, power_reg;
static uint8_t lid_reg;
static uint32_t bare_pci_read(BarePci pci,unsigned off){
    assert(pci.addr==0x80001000u && off==0); return gpu;
}
static bool ready;
static unsigned refs;
static uint32_t regs[64];
enum { BARE_BIOS=0, BARE_UEFI=1, UACPI_STATUS_OK=0 };
#define UACPI_MAP_FAILED NULL
static bool bare_board_ssp_ready(void){return ready;}
static int uacpi_table_find_by_signature(const char *sig,uacpi_table *t){
    assert(!strcmp(sig,"DSDT")); t->hdr=&dsdt.h; refs++; return 0;
}
static void uacpi_table_unref(uacpi_table *t){assert(t->hdr==&dsdt.h); refs--;}
''' + extract('native/laptop/acpi_platform.c', 'static const BareBoot *platform_boot;',
              'bool bare_laptop_acpi_load(').replace(
    '*(const volatile uint32_t *)(uintptr_t)0xfdaf04e0u', 'power_reg+1').replace(
    '*(const volatile uint32_t *)(uintptr_t)0xfdae0508u', 'power_reg').replace(
    '*(const volatile uint8_t *)(uintptr_t)0xfedf100au', 'lid_reg') + extract(
    'native/laptop/acpi_platform.c','void *uacpi_kernel_map(', 'void uacpi_kernel_unmap('
).replace('config = (const volatile uint32_t *)(uintptr_t)address;', 'config = regs;').replace(
    '*(const volatile uint32_t *)(uintptr_t)0xfdef2778u', 'pcr_reg') + r'''
int main(void){
    BareBoot boot={0};
    platform_boot=&boot;
    const unsigned char data[]={
        0x5b,0x80,0x4c,0x50,0x53,0x32,0,0x50,0x31,0x31,0x41,0x0b,0,1,
        0x5b,0x81,0x16,0x4c,0x50,0x53,0x32,0x43,0,0x40,8,0x42,0x52,0x30,0x50,
        0x20,0,0x40,0x38,0x50,0x53,0x41,0x54,0x20
    };
    memcpy(dsdt.body,data,sizeof data);
    dsdt.h.length=sizeof(Header)+sizeof data;
    ready=true;
    assert(!known_lps2_layout(&boot));
    ready=false; boot.firmware=BARE_UEFI;
    assert(!known_lps2_layout(&boot));
    ready=true;
    for(unsigned i=0;i<sizeof data;i++){
        dsdt.body[i]^=1; assert(!known_lps2_layout(&boot)); dsdt.body[i]^=1;
    }
    dsdt.h.length--; assert(!known_lps2_layout(&boot)); dsdt.h.length++;
    unsigned base=0x9151a000;
    assert(!uacpi_kernel_map(base,256));
    loading_lps2=known_lps2_layout(&boot);
    assert(loading_lps2 && !refs);
    assert(!uacpi_kernel_map(base,255) && !uacpi_kernel_map(base,257));
    assert(!uacpi_kernel_map(base+1,256) && !uacpi_kernel_map(base-1,256));
    for(unsigned i=0;i<64;i++)regs[i]=i+1;
    uint32_t *p=uacpi_kernel_map(base,256);
    assert(p && p!=regs);
    for(unsigned i=0;i<64;i++)assert(p[i]==((i==4||i==33)?regs[i]:0));
    p[4]=0; assert(regs[4]==5);
    const unsigned char hp[]={
        0x50,0x43,0x52,0x52,0x0a,0x72,0x79,0x68,0x0a,0x10,0x00,0x69,
        0x60,0x72,0x53,0x42,0x52,0x47,0x60,0x60,0x5b,0x80,0x50,0x43,
        0x52,0x30,0x00,0x60,0x0a,0x04,0x5b,0x81,0x0b,0x50,0x43,0x52,
        0x30,0x13,0x44,0x41,0x54,0x30,0x20,0xa4,0x44,0x41,0x54,0x30,
        0x5b,0x81,0x1f,'M','A','I','O',1,0,0x40,5,0,7,'C','L','I','D',1
    };
    memcpy(dsdt.body,hp,sizeof hp);
    dsdt.h.length=sizeof(Header)+sizeof hp;
    memcpy((uint8_t*)&dsdt.h+10,"HPQOEM8079",10);
    assert(!pcr_layout(&boot));
    gpu=0x19168086;
    dsdt.body[0]^=1; assert(!pcr_layout(&boot)); dsdt.body[0]^=1;
    dsdt.h.length--; assert(pcr_layout(&boot) && !hp_lid_layout); dsdt.h.length++;
    loading_pcr=pcr_layout(&boot);
    assert(loading_pcr && hp_lid_layout && !refs);
    pcr_reg=123;
    uint32_t *r=uacpi_kernel_map(0xfdef2778,4);
    assert(r && *r==123); *r=0; assert(pcr_reg==123);
    loading_pcr=false; assert(!uacpi_kernel_map(0xfdef2778,4));
    assert(!uacpi_kernel_map(0xfedf1000,255));
    lid_reg=255; bare_laptop_lid_sample(true);
    assert(!uacpi_kernel_map(0xfedf1000,256));
    uint8_t *m=uacpi_kernel_map(0xfedf1000,255);
    const unsigned clid_bit = (hp[58] << 4) + hp[60];
    assert(clid_bit == 87 && m && m[clid_bit / 8] == (1u << (clid_bit % 8)));
    bare_laptop_lid_sample(false);
    lid_reg=0; assert(m[0x0a]==128);
    bare_laptop_lid_sample(true); assert(!m[0x0a]);
    bare_laptop_lid_sample(false);
    const unsigned char pdw[]={0x5b,0x80,'P','D','W','0',0,0x62,10,4,
                               0x5b,0x81,11,'P','D','W','0',0,'T','E','M','P',32};
    assert(!hp_power_layout);
    memcpy(dsdt.body+sizeof hp,pdw,sizeof pdw);
    dsdt.h.length+=sizeof pdw;
    assert(pcr_layout(&boot) && hp_power_layout);
    assert(bare_laptop_s3_blocked());
    assert(!uacpi_kernel_map(0xfdae0508,4));
    power_reg=0x1234; bare_laptop_power_sample(true);
    uint32_t *snapshot=uacpi_kernel_map(0xfdae0508,4);
    uint32_t *other=uacpi_kernel_map(0xfdaf04e0,4);
    assert(other && other!=snapshot && *other==power_reg+1);
    assert(!uacpi_kernel_map(0xfdaf04e8,4));
    assert(snapshot && *snapshot==power_reg && snapshot!=&power_reg);
    assert(!uacpi_kernel_map(0xfdae0509,4) && !uacpi_kernel_map(0xfdae0508,8));
    *snapshot=0; assert(power_reg==0x1234);
    bare_laptop_power_sample(false);
    assert(!uacpi_kernel_map(0xfdae0508,4));
    power_reg=99; bare_laptop_power_sample(true); assert(*snapshot==99);
    bare_laptop_power_sample(false);
    for(unsigned i=0;i<sizeof pdw;i++){
        dsdt.body[sizeof hp+i]^=1; assert(pcr_layout(&boot) && !hp_power_layout);
        assert(!bare_laptop_s3_blocked());
        dsdt.body[sizeof hp+i]^=1;
    }
    assert(pcr_layout(&boot) && hp_power_layout);
    memcpy((uint8_t*)&dsdt.h+10,"DELL  CBX3   ",14);
    loading_pcr=pcr_layout(&boot);
    assert(loading_pcr && !hp_power_layout && !hp_lid_layout);
    assert(!uacpi_kernel_map(0xfdae05b8,4));
    const unsigned char lid_output[]={
        0x5b,0x80,'P','D','W','0',0,0x0c,0xb8,5,0xae,0xfd,0x0a,4,
        0x5b,0x81,0x0d,'P','D','W','0',0,'T','E','M','P',1,0,0x1f
    };
    memcpy(dsdt.body+48,lid_output,sizeof lid_output);
    dsdt.h.length=sizeof(Header)+48+sizeof lid_output;
    assert(pcr_layout(&boot));
    uint32_t *shadow=uacpi_kernel_map(0xfdae05b8,4);
    assert(shadow==&dell_lid_shadow && !*shadow);
    *shadow=1;
    assert(!uacpi_kernel_map(0xfdae05b8,8) && !uacpi_kernel_map(0xfdae05b9,4));
    for(unsigned i=0;i<sizeof lid_output;i++){
        dsdt.body[48+i]^=1;
        assert(pcr_layout(&boot) && !uacpi_kernel_map(0xfdae05b8,4));
        dsdt.body[48+i]^=1;
    }
    bare_laptop_power_sample(true);
    bare_laptop_lid_sample(true);
    assert(!uacpi_kernel_map(0xfedf1000,255) && !uacpi_kernel_map(0xfdae0508,4));
    assert(!uacpi_kernel_map(0xfdaf04e0,4) && !uacpi_kernel_map(0xfdef2778,8));
    pcr_reg=456; r=uacpi_kernel_map(0xfdef2778,4);
    assert(r && *r==456 && r!=&pcr_reg);
    *r=0; assert(pcr_reg==456);
    loading_pcr=false; assert(!uacpi_kernel_map(0xfdef2778,4));
    for(unsigned i=0;i<48;i++){
        dsdt.body[i]^=1; assert(!pcr_layout(&boot)); dsdt.body[i]^=1;
    }
    ((uint8_t*)&dsdt.h)[19]^=1; assert(!pcr_layout(&boot));
    assert(!refs);
    puts("CBX3 PCR snapshot and isolation PASS");
    puts("Power snapshot scope, retry and isolation PASS");
    puts("PCR and event-driven lid snapshots PASS");
    puts("LPSS layout, board, bounds, snapshot isolation PASS");
}
'''
with tempfile.TemporaryDirectory() as test:
    src = Path(test) / 'test.c'
    exe = Path(test) / 'test.exe'
    src.write_text(code)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
