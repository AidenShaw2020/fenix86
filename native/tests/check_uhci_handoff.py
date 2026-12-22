# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the BIOS handoff with simulated UHCI registers."""
import os
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'uhci.c').read_text()
code = r'''
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
enum { CONTROLLERS=1, PCI_IO_BAR=32, CONFIGURED=64, MAX_PACKET=128,
       COMMAND=0, STATUS=2, FRAME_BASE=8, RUN=1, RESET=2, HALTED=32, HOST_ERRORS=24 };
typedef struct { unsigned frame; } Dma;
typedef struct { unsigned device, io; Dma *dma; } Controller;
static Controller controllers[1];
static Dma schedules[1];
static unsigned controller_count=1, id, cmd, status, frame, bar, starts, fail, enabled;
static unsigned bare_pci_read(unsigned d,unsigned r){return r==0?id:r==4?enabled:bar;}
static unsigned in16(unsigned r){return r==0x100?cmd:status;}
static unsigned in32(unsigned r){assert(r==0x108);return frame;}
static unsigned address(unsigned f){return 0x8000;}
static void out16(unsigned r,unsigned v){
    assert(r==0x100);
    cmd=v;
    if(v){assert(v==0xc1); starts++; if(!fail) status=0;}
}
static bool wait_register(Controller *h,unsigned r,unsigned mask,unsigned value){
    return (status & mask)==value;
}
''' + source[source.index('static uint32_t handoff_id'):source.index('static bool hub_status(')] + r'''
int main(void){
    for(unsigned t=0;t<14;t++){
        controllers[0]=(Controller){9,0x100,schedules};
        starts=0; id=42; enabled=5; bar=0x101; frame=0x8f44;
        fail=t==1; cmd=0xc1; status=t==4?HALTED:0;
        bare_uhci_before_acpi();
        cmd=t==5?0xc1:t==6?RESET:0xc0;
        status=t==7?0:t==8?HALTED|HOST_ERRORS:HALTED;
        frame=0x8e08;
        if(t==2) cmd=0;
        if(t==3) enabled=1;
        if(t==9) id++;
        if(t==10) bar+=32;
        if(t==11) enabled=0;
        if(t==12) frame+=4096;
        if(t==13) controllers[0].io=0;
        bare_uhci_after_acpi();
        assert(starts==(t<2));
        if(t<2)assert(cmd==(fail?0:0xc1));
        status=HALTED;cmd=0xc0;
        bare_uhci_after_acpi();
        assert(starts==(t<2));
    }
    puts("UHCI BIOS handoff PASS");
}
'''
with tempfile.TemporaryDirectory() as test:
    src = Path(test) / 'handoff.c'
    exe = Path(test) / 'handoff.exe'
    src.write_text(code)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
