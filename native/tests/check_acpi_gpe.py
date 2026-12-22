# SPDX-License-Identifier: GPL-3.0-or-later
"""Simulate firmware GPE ownership, including events above 31, without I/O."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
source = (root / 'native/laptop/acpi_ec_namespace.c').read_text()
events = (root / 'native/laptop/events.c').read_text()
guest = (root / 'native/guest.c').read_text()
# Opening or redrawing the OSD must never initiate an AML transaction.
entry = guest.split("case SETTINGS_LAPTOP:", 1)[1].split("bare_serial(", 1)[0]
assert entry.split() == ["menu_power_open", "=", "true;", "menu_power_draw();"]
draw = guest.split("static void menu_power_draw(void)", 1)[1].split("\n}", 1)[0]
assert "bare_laptop_power_read(&power);" in draw
assert "bare_laptop_event(" not in draw and "bare_guest_power_sample(" not in draw
assert "const unsigned events = menu_power_available ? bare_events_take() : 0;" in guest
assert "events || !guest_started ?" in guest
code = r'''
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
enum { ACPI_GPE_BYTES=16, UACPI_STATUS_OK=0, BUTTON=256, EVENT_BUTTON=4 };
typedef uint64_t uacpi_u64;
static unsigned controller_count=4, ec_event[4], ec_nodes[]={0,1,2,3};
static uint64_t ids[]={110,31,32,127};
static int uacpi_eval_integer(unsigned i,const char *s,void *args,uint64_t *v){
    assert(!strcmp(s,"_GPE")); *v=ids[i]; return 0;
}
''' + source[source.index('void bare_laptop_ec_events('):source.index('bool bare_laptop_ec_dispatch(')] + r'''
static unsigned width=16, gpe_port=0x1880, status_port=0x1800, changes;
static uint8_t ports[32],ec_mask[16],edge_mask[16],enabled[16];
static struct {unsigned gpes,last_gpe;} counters;
static unsigned calls;
static uint16_t in16(unsigned p){return 0;}
static void out16(unsigned p,unsigned v){assert(false);}
static uint8_t in8(unsigned p){assert(p>=gpe_port && p<gpe_port+32);return ports[p-gpe_port];}
static void out8(unsigned p,uint8_t v){
    unsigned i=p-gpe_port; assert(i<32);
    if(i<16) ports[i]&=~v; else ports[i]=v;
}
static bool bare_laptop_ec_dispatch(unsigned gpe){
    assert(gpe==110 && ports[29]==0 && !(ports[13]&64));
    return ++calls==1;
}
static void method(char *s,bool edge,unsigned n){assert(false);}
static int uacpi_eval(void *a,char *s,void *b,void *c){assert(false);return 1;}
static void bare_serial(const char *s){}
#define UACPI_ADDRESS_SPACE_SYSTEM_IO 1
struct acpi_fadt {
    unsigned gpe1_blk_len, gpe1_blk, gpe0_blk, gpe0_blk_len;
    struct {uint64_t address; unsigned address_space_id, register_bit_width, register_bit_offset;} x_gpe1_blk;
};
''' + events[events.index('static bool unused_gpe1('):events.index('static bool supported_route(')] + r'''
static void check_empty_bank(void){
    struct acpi_fadt f={.gpe0_blk=0x1028,.gpe0_blk_len=8};
    assert(unused_gpe1(&f));
    f.x_gpe1_blk.address=0x102c;
    f.x_gpe1_blk.address_space_id=1;
    f.x_gpe1_blk.register_bit_width=32;
    assert(unused_gpe1(&f));
    f.x_gpe1_blk.address++; assert(!unused_gpe1(&f)); f.x_gpe1_blk.address--;
    f.x_gpe1_blk.register_bit_width=0; assert(!unused_gpe1(&f)); f.x_gpe1_blk.register_bit_width=32;
    f.x_gpe1_blk.register_bit_offset=1; assert(!unused_gpe1(&f)); f.x_gpe1_blk.register_bit_offset=0;
    f.x_gpe1_blk.address_space_id=0; assert(!unused_gpe1(&f)); f.x_gpe1_blk.address_space_id=1;
    for(unsigned len=1;len<256;len++){
        f.gpe1_blk_len=len;
        assert(!unused_gpe1(&f));
    }
    f.gpe1_blk_len=0;
    f.gpe1_blk=0x102c;
    assert(!unused_gpe1(&f));
    puts("Empty GPE1 descriptor bounds PASS");
}
''' + events[events.index('static bool sci_timer_ready('):events.index('static bool legacy_route(')] + events[events.index('static bool select_ec_source('):events.index('/* PM1 sleep')] + events[
    events.index('static void dispatch('):events.index('unsigned bare_events_take(')] + r'''
static void check_timer(void){
    uint32_t regs[256]={0};
    regs[0x320/4]=0x10040;
    assert(sci_timer_ready(regs,false));
    regs[0x380/4]=UINT32_MAX;
    regs[0x370/4]=0x10000;
    for(unsigned i=0;i<256;i++){
        regs[0x320/4]=0x20000+i;
        if(i!=5)assert(!sci_timer_ready(regs,true));
        assert(regs[0x320/4]==0x20000+i);
    }
    regs[0x320/4]=0x20005;
    assert(!sci_timer_ready(regs,false));
    regs[0x370/4]=0;
    assert(!sci_timer_ready(regs,true));
    regs[0x370/4]=0x10000;
    for(unsigned i=0;i<8;i++){
        regs[0x100/4+i*4]=1;
        assert(!sci_timer_ready(regs,true));
        regs[0x100/4+i*4]=0;
        regs[0x200/4+i*4]=1;
        assert(!sci_timer_ready(regs,true));
        regs[0x200/4+i*4]=0;
    }
    regs[0x380/4]=10;
    assert(!sci_timer_ready(regs,true));
    regs[0x380/4]=UINT32_MAX;
    regs[0x390/4]=678;
    assert(sci_timer_ready(regs,true));
    assert(regs[0x320/4]==0x300fe && regs[0x380/4]==UINT32_MAX && regs[0x390/4]==678);
    puts("APIC timer handoff bounds PASS");
}
int main(void){
    check_timer();
    check_empty_bank();
    bare_laptop_ec_events(ec_mask,16);
    assert(ec_mask[13]==64 && ec_mask[3]==128 && ec_mask[4]==1 && ec_mask[15]==128);
    ids[3]=110; bare_laptop_ec_events(ec_mask,16); assert(!ec_mask[13]);
    ids[3]=128; bare_laptop_ec_events(ec_mask,16); assert(!ec_mask[15]);
    assert(!select_ec_source());
    controller_count=1;
    for(unsigned n=0;n<128;n++){
        ids[0]=n; bare_laptop_ec_events(ec_mask,16);
        assert(select_ec_source());
        for(unsigned j=0;j<16;j++)assert(enabled[j]==(j==n/8 ? (1u<<(n%8)):0));
    }
    ids[0]=20; bare_laptop_ec_events(ec_mask,16);
    assert(select_ec_source() && enabled[2]==16);
    ec_mask[2]|=8; assert(!select_ec_source());
    ids[0]=128; bare_laptop_ec_events(ec_mask,16); assert(!select_ec_source());
    ids[0]=110; bare_laptop_ec_events(ec_mask,16); assert(select_ec_source());
    controller_count=4;
    ports[13]=65;
    dispatch(); assert(calls==1 && ports[13]==1 && ports[29]==64);
    dispatch(); assert(calls==1);
    ports[13]|=64; dispatch(); assert(calls==2 && !ports[29] && !enabled[13]);
    bare_laptop_ec_events(ec_mask,4); assert(ec_mask[3]==128 && ec_event[0]==UINT32_MAX);
    puts("GPE 0..127, duplicate, bounds, edge clear and failure masking PASS");
}
'''
with tempfile.TemporaryDirectory() as test:
    src = Path(test) / 'events.c'
    exe = Path(test) / 'events.exe'
    src.write_text(code)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
