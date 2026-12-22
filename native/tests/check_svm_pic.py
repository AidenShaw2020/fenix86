# SPDX-License-Identifier: GPL-3.0-or-later
"""Hosted tests for legacy AMD-V PIC setup with mocked I/O and interrupt gates."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

monitor = (ROOT / 'native/svm.c').read_text()
setup = monitor[monitor.index('void bare_svm_prepare_bios_pic('):monitor.index('bool bare_svm_start(')]
route = monitor[monitor.index('static bool svm_native_swint_mode('):monitor.index('static bool svm_inject_live_pic(')]
SOURCE = r'''
#include <stdbool.h>
#include <stdint.h>
enum { VMCB_CR0=0, VMCB_RFLAGS=8, VMCB_INT_STATE=16, VMCB_EVENT_INJ=24,
       SVM_INT_SHADOW=1, SVM_RFLAGS_IF=512 };
#define SVM_EVENT_VALID (1u << 31)
static uint64_t vmcb[4];
typedef struct { bool *pic; } CPU_CB;
static bool i8259_irq_pending(const bool *pic) { return *pic; }
''' + route + r'''
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
enum { LEGACY_PIC_MASTER_MASK=0x21, LEGACY_PIC_SLAVE_MASK=0xa1 };
static unsigned master, slave, gates, writes;
static unsigned in8(unsigned port) {
    CHECK(port==0x21 || port==0xa1);
    return port==0x21 ? master : slave;
}
static void bare_svm_spurious_irq(void) {}
static void bare_set_interrupt_gate(unsigned v, void (*fn)(void)) {
    CHECK(fn==bare_svm_spurious_irq && gates<2);
    CHECK(v==(gates ? 0x5f : 0x57));
    ++gates;
}
static void out8(unsigned port, unsigned value) {
    static const unsigned expected[] = {
        0x2011,0xa011,0x2150,0xa158,0x2104,0xa102,0x2101,0xa101,0x21ff,0xa1ff
    };
    CHECK(gates==2 && writes<10 && (port*256+value)==expected[writes]);
    ++writes;
}
''' + setup + r'''
void start(void) {
    for (unsigned mode=0; mode<16; ++mode) {
        bool pending = mode & 1;
        CPU_CB bus = { &pending };
        vmcb[1] = (mode & 2) ? SVM_RFLAGS_IF : 0;
        vmcb[2] = (mode & 4) ? SVM_INT_SHADOW : 0;
        vmcb[3] = (mode & 8) ? SVM_EVENT_VALID | 8u : 0;
        CHECK(svm_needs_irq_window(&bus) == (mode==1 || mode==5 || mode==7));
    }
    /* DOS/4GW executes INT with PE set and paging still disabled. */
    for (unsigned mode=0; mode<8; ++mode) {
        vmcb[0] = 0x10u | (mode & 1u) | ((mode & 2u) << 30);
        vmcb[1] = 2u | ((mode & 4u) << 15);
        CHECK(svm_native_swint_mode() == ((mode & 5u)==1u));
    }
    master=0xff; slave=0xfd;
    bare_svm_prepare_bios_pic();
    CHECK(!gates && !writes);
    master=0xfb; slave=0xff;
    bare_svm_prepare_bios_pic();
    CHECK(!gates && !writes);
    master=slave=0xff;
    bare_svm_prepare_bios_pic();
    CHECK(gates==2 && writes==10);
    ExitProcess(0);
}
'''

with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'irq.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 'irq.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Iefi/src')
        exe = directory / 'irq.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: SVM BIOS PIC vectors, interrupt masks, IRQ window and INT dispatch')
