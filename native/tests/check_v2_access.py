# SPDX-License-Identifier: GPL-3.0-or-later
"Hosted 32-bit and 64-bit tests for the Voodoo2 guest fault decoder."
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/parity'))
import host_build as b

SOURCE = r'''
#include "v2_access.h"
void __stdcall ExitProcess(unsigned);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
#define VALID(name, ...) const uint8_t name[] = {__VA_ARGS__}; \
    for (unsigned j = 0; j < sizeof(name); ++j) CHECK(!v2_decode_access(name, j, &a)); \
    CHECK(v2_decode_access(name, sizeof(name), &a) && a.length == sizeof(name))
#define INVALID(...) { const uint8_t p[] = {__VA_ARGS__}; CHECK(!v2_decode_access(p, sizeof(p), &a)); }
void start(void)
{
    V2Access a;
    VALID(fst, 0xd9,0x52,0x24);
    CHECK(a.kind == V2_FST && a.width == 4);
    VALID(pop, 0x26,0xd9,0x9c,0x88,0xa4,0,0x20,0);
    CHECK(a.kind == V2_FSTP && a.width == 4);
    VALID(imm, 0xc7,0x04,0x25,0,0,0,0xfd,0xee,0x33,0x11,0xfe);
    CHECK(a.kind == V2_IMM && a.width == 4 && a.value == 0xfe1133ee);
    VALID(half, 0x66,0xc7,0x00,0x40,0xff);
    CHECK(a.kind == V2_IMM && a.width == 2 && a.value == 0xff40);
    VALID(moffs, 0x66,0xa1,0,1,2,3);
    CHECK(a.kind == V2_LOAD && !a.reg && a.width == 2);
    VALID(store, 0x89,0x38);
    CHECK(a.kind == V2_STORE && a.reg == 7 && a.width == 4);
    VALID(load, 0x8b,0x25,1,0,0,0);
    CHECK(a.kind == V2_LOAD && a.reg == 4 && a.width == 4);
    INVALID(0x89,0xc0);
    INVALID(0xdd,0x18);
    INVALID(0xd9,0x08);
    INVALID(0xc7,0x08,1,2,3,4);
    INVALID(0xf0,0x89,0x38);
    INVALID(0x67,0x89,0x38);
    INVALID(0xf3,0xa5);
    ExitProcess(0);
}
'''
with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp)
    source = directory / 'v2.c'
    source.write_text(SOURCE)
    for arch, (machine, *flags) in b.ARCHES.items():
        obj = b.compile(source, directory / 'v2.obj', *flags, '-O2', '-ffreestanding',
                        '-nostdlibinc', '-Iefi/libc/include', '-Iefi/src')
        exe = directory / 'v2.exe'
        b.run('lld-link.exe', '-machine:' + machine, '-entry:start', '-nodefaultlib',
              '-subsystem:console', '-opt:ref', '-out:' + str(exe), obj, b.SDK / machine / 'kernel32.lib')
        subprocess.run([exe], check=True, timeout=5)
        print(arch, 'PASS: Voodoo2 MOV, FST, FSTP, unsupported and truncated instructions')
