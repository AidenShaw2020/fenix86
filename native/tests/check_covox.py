# SPDX-License-Identifier: GPL-3.0-or-later
"""Covox stream detection on isolated printer probes and PCM writes."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

SOURCE = r'''
#include "covox_gate.h"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)

void start(void)
{
    CovoxGate g = {0};
    /* Preserve every sample, even the first one and very slow PCM. */
    CHECK(covox_accept_sample(&g, 0));
    CHECK(covox_accept_sample(&g, 900000));
    for (unsigned i = 0; i < 2048; ++i)
        CHECK(covox_accept_sample(&g, 1000000 + 125 * i));
    /* Repeated LPT2 control strobes extend the guard. */
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t t = 2000000 + i * 1200;
        covox_printer_control(&g, t);
        CHECK(!covox_accept_sample(&g, t));
        CHECK(!covox_accept_sample(&g, t + 1199));
    }
    uint32_t last = 2000000 + 255 * 1200;
    CHECK(!covox_accept_sample(&g, last + 9999));
    CHECK(covox_accept_sample(&g, last + 10000));
    CHECK(!g.probing);
    covox_printer_control(&g, 0xffffff00u);
    CHECK(!covox_accept_sample(&g, 1));
    CHECK(covox_accept_sample(&g, 10000));
    covox_printer_control(&g, 12345);
    g = (CovoxGate){0};
    CHECK(covox_accept_sample(&g, 12346));
    ExitProcess(0);
}
'''
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'covox_test.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / f'covox-{arch}.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Inative', '-Ipc', '-Iefi/platform', '-DFENIX86_BUILD=1', '-ffunction-sections', '-fno-builtin')
        exe = directory / f'covox-{arch}.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: Covox probe suppression, PCM onset, printer control and timer rollover')
