# SPDX-License-Identifier: GPL-3.0-or-later
"""Check drained Gen8 ring suspend and resume with simulated register acknowledgements."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

code = (ROOT / 'efi/platform/gpu3d.c').read_text()
# Compile the production lock, fence comparison, suspend and resume paths.
code = (code[:code.index('static uint32_t rd(')] + r'''
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
int _fltused;
static unsigned control, head, changes, wake, refuse, writes, rc, ticks, reject;
static uint32_t page[64];
static uint32_t rd(uint32_t address) {
    if (address == 0xa090) return rc;
    if (address == 0xa0b8) return ticks;
    CHECK(ring_lock);
    if (address == RCS + 0x30) return g.ring_tail;
    CHECK(address == RCS + 0x34 || address == RCS + 0x3c);
    return address == RCS + 0x34 ? head : control;
}
static void wr(uint32_t address, uint32_t value) {
    if (address == 0xa090) { if (!reject) rc = value; return; }
    if (address == 0xa0b8) { ticks = value; return; }
    CHECK(ring_lock && address == RCS + 0x3c && wake == 3);
    if (!refuse) control = value;
    ++writes;
}
static bool forcewake(uint32_t reg, bool on) {
    CHECK(ring_lock && (reg == 0x1300b0 || reg == 0x1300b8));
    unsigned mask = reg == 0x1300b0 ? 1 : 2;
    if (!on && refuse == 2 && mask == 2) return false;
    ++changes;
    if (on) wake |= mask;
    else wake &= ~mask;
    return true;
}
void gpu3d_flush_cpu(const void *p, uint32_t bytes) {
    CHECK(p == page + RING_SEQNO && bytes == 4);
}
''' + code[code.index('static bool wake_existing('):code.index('/* "gpu coherent')]
    + code[code.index('static uint32_t ring_done(void)\n{'):code.index('/* A hung batch')]
    + code[code.index('void gpu3d_idle_release(void)'):code.index('/* Caller has paused all render producers.')]
    + r'''
static void resume(void) {
    lock();
    CHECK(wake_existing());
    unlock();
    CHECK(!g.suspended && g.awake && control == 0x7001 && wake == 3);
}
void start(void) {
    gpu3d_idle_release();
    g.open = g.awake = true;
    g.ring_tail = 128;
    control = 0x7001;
    wake = 3;
    g.status = page;
    g.ring_seqno = 0;
    page[RING_SEQNO] = 0xffffffffu;
    head = 128;
    gpu3d_idle_release();
    CHECK(!writes && !changes && !ring_lock);
    page[RING_SEQNO] = 0;
    head = 120;
    gpu3d_idle_release();
    CHECK(!writes && !changes && !ring_lock);
    head = 128;
    g.broken = true;
    gpu3d_idle_release();
    CHECK(!writes && !changes && !ring_lock);
    g.broken = false;
    refuse = 1;
    gpu3d_idle_release();
    CHECK(writes == 1 && !changes && !g.suspended && !ring_lock);
    refuse = 0;
    for (unsigned i=0; i<128; ++i) {
        gpu3d_idle_release();
        CHECK(!g.awake && g.suspended && !wake && !control && !ring_lock);
        gpu3d_idle_release();
        CHECK(writes == 2 + i*2 && changes == 2 + i*4);
        resume();
        CHECK(g.ring_seqno == i && g.ring_tail == 128 && g.status == page);
        page[RING_SEQNO] = ++g.ring_seqno;
    }
    rc = 0x1234;
    ticks = RC_FW_THRESHOLD;
    configure_render_idle();
    CHECK(rc == 0x1234 && ticks == RC_FW_THRESHOLD && !g.idle_configured);
    rc = RC_FW_EI;
    ticks = 1;
    configure_render_idle();
    CHECK(rc == RC_FW_EI && ticks == 1 && !g.idle_configured);
    ticks = RC_FW_THRESHOLD;
    reject = 1;
    configure_render_idle();
    CHECK(rc == RC_FW_EI && ticks == RC_FW_THRESHOLD && !g.idle_configured);
    reject = 0;
    configure_render_idle();
    CHECK(rc == RC_TIMEOUT && ticks == RC_IDLE_TICKS && g.idle_configured);
    lock();
    g.ring_seqno++;
    release_after_tail();
    CHECK(!g.awake && !g.suspended && !wake && control == 0x7001);
    CHECK(!reached(ring_done(), g.ring_seqno));
    page[RING_SEQNO]++;
    CHECK(reached(ring_done(), g.ring_seqno));
    unlock();
    resume();
    restore_render_idle();
    CHECK(rc == RC_FW_EI && ticks == RC_FW_THRESHOLD && !g.idle_configured);
    refuse = 2;
    gpu3d_idle_release();
    CHECK(!ring_lock && !g.suspended && g.awake && control == 0x7001 && wake == 3);
    ExitProcess(0);
}
'''
    + '\n#endif\n')
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'idle.c'
    source.write_text(code)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 'submit.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Inative', '-Ipc', '-Iefi/platform',
                        '-DFENIX86_BUILD=1', '-ffunction-sections', '-fno-builtin')
        exe = directory / 'submit.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: idle ring, delayed head, incomplete fence, wake rollback, timer restore and resume')
