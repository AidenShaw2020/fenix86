# SPDX-License-Identifier: GPL-3.0-or-later
"""Hosted tests for Intel PIC delivery with a simulated VMCS and 8259."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

monitor = (ROOT / 'efi/src/vm.c').read_text()
queue = monitor[monitor.index('enum { VMX_EVENT_VALID'):monitor.index('static bool vmx_queue_gp')]
SOURCE = r'''
#include "vmx_controls.h"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
typedef struct { int pending, acknowledgements; } PIC;
typedef struct { PIC *pic; int (*pic_read_irq)(PIC *); } CPU_CB;
static BareVmxControls native_controls;
static uint32_t fields[0x7000], writes, fail, supported;
static uint64_t capabilities(uint32_t reg)
{
    if (reg == 0x482 || reg == 0x48e) {
        uint64_t result = UINT64_C(0xffffffff00000000);
        if (!supported) return result & ~((uint64_t)PROC_INTR_WINDOW_EXIT << 32);
        return supported == 2 ? result | PROC_INTR_WINDOW_EXIT : result;
    }
    return UINT64_C(0xffffffff00000000);
}
static uint64_t vm_read(uint64_t f) { return fields[f]; }
int vmx_vmwrite(uint64_t f, uint64_t v)
{
    if (fail == f) return 1;
    fields[f] = (uint32_t)v;
    writes++;
    return 0;
}
static bool i8259_irq_pending(PIC *p) { return p->pending; }
static int accept(PIC *p) { p->pending = 0; p->acknowledgements++; return 0x20; }
''' + queue + r'''
void start(void)
{
    PIC pic = { 1, 0 };
    CPU_CB bus = { &pic, accept };
    uint32_t *ctl = &fields[VMCS_PROC_CTLS];
    uint32_t *info = &fields[VMCS_ENTRY_INTR_INFO];
    uint32_t *flags = &fields[VMCS_GUEST_RFLAGS];
    uint32_t *blocked = &fields[VMCS_GUEST_INTERRUPTIBILITY];
    supported = 2;
    CHECK(!bare_vmx_controls(0, capabilities, &native_controls));
    supported = 0;
    CHECK(bare_vmx_controls(0, capabilities, &native_controls));
    CHECK(!native_controls.interrupt_window);
    CHECK(vmx_queue_pic(&bus) == VMX_PIC_IDLE && !writes);
    supported = 1;
    CHECK(bare_vmx_controls(UINT64_C(1)<<55, capabilities, &native_controls));
    const uint32_t base = native_controls.primary;
    *ctl = base;
    CHECK(vmx_queue_pic(&bus) == VMX_PIC_IDLE && writes == 1);
    CHECK(*ctl == (base | PROC_INTR_WINDOW_EXIT) && !pic.acknowledgements);
    *flags = VMX_GUEST_IF;
    for (unsigned i = 1; i < 3; ++i) {
        *blocked = i;
        CHECK(vmx_queue_pic(&bus) == VMX_PIC_IDLE && writes == 1);
    }
    *blocked = 0;
    CHECK(vmx_queue_pic(&bus) == VMX_PIC_WAKE && *ctl == base);
    CHECK(*info == (VMX_EVENT_VALID | 0x20u) && pic.acknowledgements == 1);
    pic.pending = 1;
    CHECK(vmx_queue_pic(&bus) == VMX_PIC_WAKE && pic.acknowledgements == 1);
    *info = *flags = 0;
    CHECK(vmx_queue_pic(&bus) == VMX_PIC_IDLE && *ctl != base);
    pic.pending = 0;
    CHECK(vmx_queue_pic(&bus) == VMX_PIC_IDLE && *ctl == base);
    pic.pending = 1;
    fail = VMCS_PROC_CTLS;
    CHECK(vmx_queue_pic(&bus) == VMX_PIC_FAILED && pic.acknowledgements == 1);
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
        print(arch, 'PASS: VMX interrupt window and PIC acknowledgement')
