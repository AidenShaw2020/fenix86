# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the actual S5 network checks for PCI, USB and missing adapters."""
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
enum { PCI_COMMAND_MASTER=4 };
typedef struct { unsigned address; } BarePci;
static struct { bool ops; } resume_nic;
static bool drain, attached, ready;
static unsigned pci[2], calls;
static bool bare_s3_ethernet_suspend(void) { ++calls; return drain; }
static bool bare_s3_ethernet_ready(void) { return ready; }
static bool ne2000_host_attached(void) { return attached; }
static bool bare_pci_next(unsigned type,unsigned *i,BarePci *n) {
    assert(type==0x0200);
    if (*i==2) return false;
    n->address=(*i)++;
    return true;
}
static unsigned bare_pci_read(BarePci n, unsigned reg) {
    assert(reg==4 && n.address<2);
    return pci[n.address];
}
''' + extract('native/ethernet.c', 'bool bare_s5_ethernet_suspend(', 'void bare_s3_ethernet_resume(') + r'''
int main(void) {
    bool usb=true;
    assert(bare_s5_ethernet_suspend(&usb) && !usb);
    pci[1]=PCI_COMMAND_MASTER;
    assert(!bare_s5_ethernet_suspend(&usb) && !usb);
    pci[1]=0;
    attached=true;
    assert(!bare_s5_ethernet_suspend(&usb) && !usb);
    ready=true;
    assert(bare_s5_ethernet_suspend(&usb) && usb && !calls);
    resume_nic.ops=true;
    assert(!bare_s5_ethernet_suspend(&usb) && !usb && calls==1);
    drain=true;
    assert(bare_s5_ethernet_suspend(&usb) && !usb && calls==2);
    puts("S5 PCI drain, USB handoff, missing NIC and bus master guard PASS");
}
'''
with tempfile.TemporaryDirectory() as test:
    src = Path(test) / 'test.c'
    exe = Path(test) / 'test.exe'
    src.write_text(code)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
