# SPDX-License-Identifier: GPL-3.0-or-later
"""Hosted tests for eMMC with simulated SDHCI and GPT."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

SOURCE = r'''
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "emmc.h"
#include "pci_host.h"
#include "payload.h"
#include <string.h>
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
static uint32_t registers[256], words[128], index_word, reads, mode, last_lba;
static uint64_t ticks;
#define EMMC_MOCK
#define REG8(off) (((uint8_t *)registers)[off])
#define REG16(off) (((uint16_t *)registers)[(off)/2])
#define REG32(off) (registers[(off)/4])
static void acknowledge(uint32_t status) { REG32(0x30) &= ~status; }
static uint32_t read_fifo(void) { CHECK(index_word < 128); return words[index_word++]; }
static void start_read(unsigned command);
static void write_fifo(uint32_t value);
static void start_write(void);
static void start_flush(void);
#include "emmc.c"
void *memcpy(void *dst,const void *src,size_t n) {
    for(size_t i=0;i<n;++i)((uint8_t*)dst)[i]=((const uint8_t*)src)[i];
    return dst;
}
void *memset(void *dst,int value,size_t n) {
    for(size_t i=0;i<n;++i)((uint8_t*)dst)[i]=(uint8_t)value;
    return dst;
}
int memcmp(const void *p,const void *q,size_t n) {
    for(size_t i=0;i<n;++i)if(((const uint8_t*)p)[i]!=((const uint8_t*)q)[i])return 1;
    return 0;
}
uint64_t bare_time_us(void) { ticks += 1000; return ticks; }
bool bare_pci_next(uint16_t cls,unsigned *pos,BarePci *dev) {
    CHECK(cls==0x0805);dev->address=0;return (*pos)++ < (mode==10?2u:1u);
}
uint32_t bare_pci_read(BarePci dev,unsigned off) {
    (void)dev;
    return off==4 ? 2 : (mode==9 ? 0x22958086u : 0x22948086u);
}
uintptr_t bare_pci_mmio32(BarePci d,unsigned off,unsigned bytes) {
    (void)d;CHECK(off==0x10 && bytes==4096);return 0x80000000u;
}
static uint32_t entries[128], written[128], writes, flushes;
static void start_write(void)
{
    CHECK(REG16(TRANSFER)==0 && REG16(BLOCK)==512 && !REG32(SIGNAL));
    CHECK(REG32(ARG)==4095);
    index_word=0;
    REG32(STATUS)=19;
    REG32(PRESENT)|=0x400;
    writes++;
}
static void write_fifo(uint32_t value)
{
    CHECK(index_word < 128);
    written[index_word++]=value;
}
static void start_flush(void)
{
    CHECK(REG32(ARG)==0x03200100u && index_word==128);
    REG32(STATUS)=3;
    flushes++;
}
static void start_read(unsigned command)
{
    CHECK(REG16(TRANSFER)==0x10 && REG16(BLOCK)==512 && !REG32(SIGNAL));
    CHECK(command==8 || command==17);
    ++reads;
    index_word=0;
    REG32(STATUS)=mode==7 ? 0x8000 : mode==8 ? 0 : 35;
    REG32(PRESENT)|=READY;
    memset(words,0,sizeof(words));
    uint8_t *p=(uint8_t*)words;
    last_lba=REG32(ARG);
    if(command==8){
        CHECK(!last_lba);
        p[192]=8;p[33]=1;p[179]=mode==5;p[61]=mode==6;
        words[53]=0x1000000;
    } else if(last_lba==1 || last_lba==0xffffff){
        memcpy(p,"EFI PART",8);
        words[3]=92;words[6]=1;words[8]=0xffffff;
        words[10]=34;words[12]=0xffffde;
        words[18]=mode==11?34:2;words[20]=4;words[21]=128;
        if(last_lba==0xffffff){
            words[6]=0xffffff;words[8]=1;words[18]=mode==13 ? 2 : 0xfffffe;
            if(mode==14)words[14]=1;
        }
        words[22]=crc32((const uint8_t*)entries,512) ^ (mode==2);
        words[4]=crc32(p,92) ^ (mode==1 || (mode==15 && last_lba!=1));
    } else if(last_lba==2 || last_lba==0xfffffe) {
        memcpy(words,entries,512);
        if(mode==16 && last_lba!=2)words[8]++;
    }
    else {
        CHECK(last_lba>=2048 && last_lba<=4095);
        if(writes && last_lba==4095 && mode!=12)memcpy(words,written,512);
        else words[0]=last_lba;
    }
}
static uint8_t buf[1024];
static BareBoot boot;
static uint8_t payload[sizeof(BarePayload)+32];
void start(void)
{
    REG32(0x40)=0x10203040;REG16(0xfe)=2;
    REG8(POWER)=1;REG16(CLOCK)=7;REG32(PRESENT)=0x10000;
    entries[0]=0xd05d3040;entries[1]=0x4d98a11c;entries[2]=0x595740b2;entries[3]=0x53444553;
    entries[8]=2048;entries[10]=4095;
    CHECK(bare_emmc_open(bare_emmc_controller(),false)==1048576);
    CHECK(bare_emmc_read(0,2,buf) && get32(buf)==2048 && get32(buf+512)==2049);
    CHECK(bare_emmc_read(2047,1,buf) && get32(buf)==4095);
    CHECK(!bare_emmc_write(0,buf) && !writes);
    unsigned prior=reads;
    CHECK(!bare_emmc_read(2047,2,buf) && !bare_emmc_read(2048,1,buf));
    CHECK(!bare_emmc_read(UINT32_MAX,1,buf) && !bare_emmc_read(1,UINT32_MAX,buf));
    CHECK(!bare_emmc_read(0,0,buf) && !bare_emmc_read(0,1,NULL) && reads==prior);
    for(mode=1;mode<=11;mode++){
        if(mode==3){entries[32]=1;entries[40]=4095;entries[42]=5000;}
        if(mode==4){memcpy(entries+32,entries,128);entries[40]=4096;entries[42]=8191;}
        CHECK(!bare_emmc_open(bare_emmc_controller(),false));
        CHECK(!bare_emmc_read(0,1,buf));
        memset(entries+32,0,128);
    }
    for(mode=13;mode<=16;++mode) {
        CHECK(!bare_emmc_open(bare_emmc_controller(),true));
        CHECK(!bare_emmc_write(2047,buf) && !writes);
    }
    mode=0;
    entries[13]=1u<<28;
    CHECK(!bare_emmc_open(bare_emmc_controller(),true));
    CHECK(bare_emmc_open(bare_emmc_controller(),false)==1048576);
    entries[13]=0;
    CHECK(bare_emmc_controller()==0x80000000u);
    REG32(0x40)^=1;
    CHECK(!bare_emmc_open(0x80000000u,true));
    REG32(0x40)^=1;
    CHECK(bare_emmc_open(bare_emmc_controller(),true)==1048576);
    CHECK(!bare_emmc_write(2048,buf) && !bare_emmc_write(UINT32_MAX,buf) && !writes);
    memset(buf,0x3c,512);
    CHECK(bare_emmc_write(2047,buf) && writes==1 && flushes==1);
    mode=12;
    CHECK(!bare_emmc_write(2047,buf) && writes==2);
    CHECK(!bare_emmc_write(2047,buf) && writes==2);
    BarePayload *p=(void*)payload;
    p->magic=BARE_EMMC_MAGIC;p->rom_size=32;p->memory_mib=128|(64u<<16);
    p->flags=BARE_LARGE_DISK_OVERLAY;
    BareSpan s={(uintptr_t)p,sizeof(payload)};
    boot.firmware=BARE_BIOS;
    CHECK(!bare_payload_bind(&boot,s));
    boot.firmware=BARE_UEFI;
    CHECK(bare_payload_bind(&boot,s)&&boot.emmc_guest&&!boot.persistent_disk&&boot.disk_overlay_mib==64);
    CHECK(!boot.local_disk && !boot.disk.size && bare_default_host_timing(&boot));
    boot.setup_ftp=true;
    CHECK(!bare_default_host_timing(&boot));
    boot.setup_ftp=false;
    p->flags|=BARE_EXTERNAL_USB;
    CHECK(!bare_payload_bytes(p));
    p->flags=BARE_LARGE_DISK_OVERLAY;
    p->memory_mib|=BARE_PAYLOAD_PERSISTENT_DISK;
    CHECK(!bare_payload_bytes(p));
    p->flags=0;p->memory_mib=128|BARE_PAYLOAD_PERSISTENT_DISK;
    CHECK(bare_payload_bind(&boot,s) && boot.emmc_guest && boot.persistent_disk && !boot.disk_overlay_mib);
    CHECK(bare_default_host_timing(&boot));
    boot.emmc_guest=false;
    CHECK(!bare_default_host_timing(&boot));
    boot.local_disk=true;
    CHECK(bare_default_host_timing(&boot));
    ExitProcess(0);
}
'''

with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'emmc_test.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / f'emmc-{arch}.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Inative', '-fno-builtin')
        exe = directory / f'emmc-{arch}.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: eMMC reads, verified writes, partition limits and payload policy')
