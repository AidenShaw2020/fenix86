# SPDX-License-Identifier: GPL-3.0-or-later
"""Hosted tests for BSP VMX park, restore, and cancellation at slice boundaries."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

monitor = (ROOT / 'native/vmx.c').read_text()
transition = monitor[monitor.index('bool bare_vmx_s3_ready('):monitor.index('bool bare_vmx_step(')]
SOURCE = r'''
#include <stddef.h>
#include "vmx_controls.h"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
typedef struct { int unused; } PC;
typedef struct { bool blocked, launched; unsigned marker; } Guest;
static PC pc, other;
static struct { bool active; uint64_t vmcs, cr4, cr0; } session;
static struct { PC *pc; Guest vm; unsigned slice_ticks; bool stopped, parked; } live_vmx;
static unsigned fail, stage;
static bool bare_vmx_host_irq_ready(void) { return fail != 1; }
int vmx_vmclear(uint64_t *address)
{
    CHECK(session.active && address == &session.vmcs && !stage);
    if (fail == 2) return 1;
    stage = 1;
    return 0;
}
static void leave_vmx(void) { CHECK(stage == 1 && !live_vmx.vm.launched); stage++; }
static void write_cr4(uintptr_t value) { CHECK(stage == 2 && value == 4); stage++; }
static void write_cr0(uintptr_t value) { CHECK(stage == 3 && value == 9); stage++; }
static const char *open_session(BareVmxControls *selected, bool restore)
{
    CHECK(stage == 4 && !session.active && !selected && restore);
    if (fail == 3) return "firmware refused";
    session.active = true;
    stage++;
    return 0;
}
static void bare_serial(const char *error) { CHECK(error && fail == 3); }
static unsigned vmx_slice_ticks(void) { CHECK(stage == 5); return fail == 4 ? 0 : 42; }
static bool bare_vmx_rebind_host(Guest *vm)
{
    CHECK(vm == &live_vmx.vm && !vm->launched && stage == 5);
    return fail != 5;
}
static const char *bare_vmx_close(void) { CHECK(session.active); session.active = false; return 0; }
''' + transition + r'''
void start(void)
{
    live_vmx.pc = &pc;
    live_vmx.vm.marker = 123;
    session.cr4 = 4;
    session.cr0 = 9;
    for (fail = 0; fail <= 6; fail++) {
        stage = 0;
        session.active = true;
        live_vmx.vm.launched = true;
        live_vmx.parked = false;
        CHECK(!bare_vmx_s3_park(&other) && !bare_vmx_s3_restore(&pc));
        if (fail == 1 || fail == 2) {
            CHECK(!bare_vmx_s3_park(&pc) && session.active && live_vmx.vm.launched && !stage);
            continue;
        }
        CHECK(bare_vmx_s3_park(&pc) && !session.active && stage == 4);
        CHECK(!bare_vmx_s3_park(&pc) && !bare_vmx_s3_restore(&other));
        bool ok = bare_vmx_s3_restore(&pc);
        CHECK(ok == (fail == 0 || fail == 6));
        CHECK(session.active == ok && live_vmx.parked != ok && live_vmx.vm.marker == 123);
        CHECK(!live_vmx.vm.launched && (!ok || live_vmx.slice_ticks == 42));
    }
    ExitProcess(0);
}
'''

with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 's3.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 's3.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Iefi/src')
        exe = directory / 's3.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: VMX S3 state transitions and failures')
