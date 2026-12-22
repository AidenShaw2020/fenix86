# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare planar VGA transfer loops to Unicorn x86 using synthetic guest RAM.

Run with Python, Unicorn and the project's Windows LLVM host tools. Each
case starts on the faulting store and compares the full register set used
by the decoder, flags, next EIP, the counter and all 64 KiB of video RAM.
"""

from pathlib import Path
import tempfile
import sys
import ctypes
import struct
import random
import unicorn as u
from unicorn.x86_const import (
    UC_X86_REG_EAX,
    UC_X86_REG_EBX,
    UC_X86_REG_ECX,
    UC_X86_REG_EDX,
    UC_X86_REG_ESI,
    UC_X86_REG_EDI,
    UC_X86_REG_EBP,
    UC_X86_REG_EFLAGS,
    UC_X86_REG_EIP,
)

root = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / "tests/parity"))
import host_build as b

vm_source = (root / "efi/src/vm.c").read_text()
src = (
    r"""
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
void *memcpy(void *d, const void *s, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        ((volatile uint8_t *)d)[i] = ((const uint8_t *)s)[i];
    return d;
}
int memcmp(const void *d, const void *s, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        if (((const uint8_t *)d)[i] != ((const uint8_t *)s)[i])
            return 1;
    return 0;
}
enum {
    VMCS_GUEST_CR0,
    VMCS_GUEST_RFLAGS,
    VMCS_GUEST_CR4,
    VMCS_GUEST_DR7,
    VMCS_GUEST_PENDING_DBG,
    VMCS_GUEST_INTERRUPTIBILITY,
    VMCS_ENTRY_INTR_INFO,
    VMCS_GUEST_CS_AR,
    VMCS_GUEST_DS_AR,
    VMCS_GUEST_DS_LIMIT,
    VMCS_GUEST_RIP,
    VMCS_GUEST_DS_BASE,
    VMCS_GUEST_CR3,
    VMCS_GUEST_CS_BASE,
    VMCS_GUEST_CS_LIMIT
};
#define VMX_EVENT_VALID 0x80000000u
static uint32_t fields[] = {0x80000001, 0,          0, 0, 0,      0, 0,         0x40fb,
                            0xc0f3,     0xffffffff, 0, 0, 0x1000, 0, 0xffffffff};
static uint32_t vm_read(int i) { return fields[i]; }
static void vm_write(int i, unsigned v) { fields[i] = v; }
typedef struct {
    uint32_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
} Regs;
typedef struct {
    uint8_t *ram;
    unsigned ram_size, exit_gpa, exit_qual, a20_enabled, chain_window;
    Regs regs;
    unsigned exit_reason;
} vm_t;
typedef struct {
    void *iomem;
    void (*iomem_write8)(void *, unsigned, unsigned);
    void (*iomem_write16)(void *, unsigned, unsigned);
} CPU_CB;
typedef struct {
    CPU_CB cb;
} CPU;
uint32_t g_vram_writes;
typedef struct {
    uint8_t *vga_ram;
    int bank_offset, vga_ram_size, vga_ram_capacity;
    uint8_t sr[16], gr[16];
} VGAState;
typedef struct {
    CPU *cpu;
    VGAState *vga;
    unsigned pci_vga_ram_addr, pci_vga_edid_addr, wgpu, voodoo2;
} PC;
static bool vga_vbe_on(VGAState *v) { return !v; }
static void byte(void *p, unsigned a, unsigned x) { ((uint8_t *)p)[a] = x; }
static void word(void *p, unsigned a, unsigned x)
{
    byte(p, a, x);
    byte(p, a + 1, x >> 8);
}
"""
    + (root / "efi/src/planar.h").read_text()
    + r"""
enum { EXIT_EPT_VIOLATION = 48 };
typedef struct {
    uint32_t cr0, eflags, eip, gpr[8];
    struct { uint32_t base, limit, ar; } seg[2];
} WyseCpuState;
"""
    + vm_source[vm_source.index("static unsigned vmx_vga_checksum_steps"):vm_source.index("/* Return to the monitor after one device")]
    + r"""
__declspec(dllexport) unsigned checksum(uint8_t *ram, const unsigned *a)
{
    vm_t vm = {ram, 0x400000, a[0], a[1], a[2], 0, {0}, a[3]};
    WyseCpuState s = {a[4], a[5], a[6], {0, a[7], 0, 0, 0, 0, a[8], 0},
                      {{a[9], a[10], 0}, {a[11], a[12], a[13]}}};
    fields[VMCS_GUEST_INTERRUPTIBILITY] = a[14];
    unsigned n = vmx_vga_checksum_steps(&vm, &s);
    fields[VMCS_GUEST_INTERRUPTIBILITY] = 0;
    return n;
}
"""
    + r"""
__declspec(dllexport) unsigned run(uint8_t *ram, unsigned *r, unsigned dst)
{
    fields[VMCS_GUEST_CR0] = r[9];
    CPU cpu = {{ram, byte, word}};
    VGAState v = {ram + 0x100000,
                  0,
                  262144,
                  262144,
                  {0, 0, (uint8_t)(1U << (r[10] & 3))},
                  {0, 0, 0, 0, 0, 0x40, 5, 0, 255}};
    PC pc = {&cpu, &v, 0xe0000000, 0, r[10] >= 4, 0};
    vm_t vm = {ram, 0x400000, dst, 0x182, 1, 0, {0}, 0};
    memcpy(&vm.regs, r, sizeof(Regs));
    fields[VMCS_GUEST_RIP] = r[8];
    fields[VMCS_GUEST_RFLAGS] = r[7];
    if (!planar_run(&vm, &pc))
        return 0;
    memcpy(r, &vm.regs, sizeof(Regs));
    r[7] = fields[VMCS_GUEST_RFLAGS];
    r[8] = fields[VMCS_GUEST_RIP];
    return 1;
}
"""
)
regs = [
    UC_X86_REG_EAX,
    UC_X86_REG_EBX,
    UC_X86_REG_ECX,
    UC_X86_REG_EDX,
    UC_X86_REG_ESI,
    UC_X86_REG_EDI,
    UC_X86_REG_EBP,
    UC_X86_REG_EFLAGS,
    UC_X86_REG_EIP,
]
loops = [
    (
        "8bcd81c5785634128807c1e9198bd581c578563412885f50c1ea198a040e81c7a00000008a1c16ff0db85700008a008a1b75cd",
        8,
        41,
    ),
    (
        "0fa4e9168a330fa4e90681c57856341281e1ff0f00006689170fa4ea1683c7020fa4ea0681c57856341281e2ff0f00008a040e8a1c16ff0db85700008a1075c0",
        22,
        56,
    ),
    ("31c98a4804660fb630c1e10883c20201f183c00866894afe4b75e5", 20, None),
    ("89d14a85c9740b83c0508a0b438848b0ebee", 13, None),
    ("880761c3", 0, None),
    ("881747", 0, None),
    ("88178b", 0, None),
    ("8817eb", 0, None),
]
rng = random.Random(137)
U = ctypes.c_uint32
CPU = u.Uc(u.UC_ARCH_X86, u.UC_MODE_32)
CPU.mem_map(0, 0x400000)
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    p = tmp / "c.c"
    p.write_text(src)
    obj = b.compile(
        p,
        tmp / "c.obj",
        *b.ARCHES["x64"][1:],
        "-O2",
        "-ffreestanding",
        "-nostdlibinc",
        "-I" + str(root / "efi/libc/include"),
    )
    dll = tmp / "c.dll"
    b.run(
        "lld-link.exe",
        "-machine:x64",
        "-noentry",
        "-dll",
        "-nodefaultlib",
        "-out:" + str(dll),
        obj,
    )
    lib = ctypes.CDLL(str(dll))
    try:
        run = lib.run
        run.argtypes = [ctypes.c_void_p, ctypes.POINTER(U), U]
        run.restype = U
        buf = bytearray(0x400000)
        ptr = (ctypes.c_uint8 * len(buf)).from_buffer(buf)

        checksum = lib.checksum
        checksum.argtypes = [ctypes.c_void_p, ctypes.POINTER(U)]
        checksum.restype = U
        args = [0xA0000, 1, 1, 48, 0, 2, 0, 256, 0, 0xA0000, 65535, 0x4000, 65535, 0, 0]
        code = bytes.fromhex("26 ac 03 d8 49 75 f9")
        buf[0x4000:0x4007] = code

        def steps(*changes):
            a = args.copy()
            for index, value in changes:
                a[index] = value
            return checksum(ptr, (U * len(a))(*a))

        assert steps() == 256 and steps((7, 37)) == 148
        assert steps((0, 0xAFFC0), (8, 0xFFC0)) == 256
        assert not steps((0, 0xAFFC1), (8, 0xFFC1))
        for i, bad in enumerate([0xA0001, 2, 0, 30, 1, 0x400, 65535, 1, 1, 0, 62, 0xA0000, 5, 0x4000, 1]):
            assert not steps((i, bad)), i
        for i in range(len(code)):
            buf[0x4000 + i] ^= 1
            assert not steps(), i
            buf[0x4000 + i] ^= 1
        for dest in range(8):
            buf[0x4003] = 0xC0 + (dest << 3)
            assert steps() == (0 if dest in (1, 6) else 256)
        print("VGA checksum chunk bounds and fallback PASS")

        def set32(addr, x):
            struct.pack_into("<I", buf, addr, x)

        set32(0x1000, 0x2027)
        for i in range(1024):
            set32(0x2000 + i * 4, i * 4096 + 0x67)
        for j, (s, skip, imm) in enumerate(loops):
            for rep in range(480):
                code = bytearray.fromhex(s)
                if imm and rep >= 240 and rep % 3:
                    code += bytes.fromhex(
                        "f7050420010001000000"
                        + ("7406909090908807" if j == 0 else "7506909090908817")
                    )
                    set32(0x12004, rep % 2)
                if imm:
                    struct.pack_into("<I", code, imm, 0x12000)
                    for k in [4, 17] if j == 0 else [12, 38]:
                        struct.pack_into("<I", code, k, rng.getrandbits(32))
                base = 0x10100
                dst = 0xA0000 + 2 * rng.randrange(0x4000)
                count = rng.randrange(1 if j < 2 else 2, 129)
                buf[base : base + 256] = bytes(256)
                buf[base : base + len(code)] = code
                set32(0x12000, count)
                buf[0x1F000:0x24000] = rng.randbytes(0x5000)
                buf[0xA0000:0xB0000] = bytes(65536)
                r = (U * 11)(
                    0x22000 + rng.randrange(256),
                    0x22600 + rng.randrange(256),
                    rng.getrandbits(32),
                    rng.getrandbits(32),
                    0x1F000 + rng.randrange(4096),
                    dst,
                    rng.getrandbits(32),
                    0x246,
                    base + skip,
                    0x80000001 if rep < 240 else 1,
                    rep % 8,
                )
                buf[0x100000:0x140000] = bytes(262144)
                if j == 1:
                    r[2] &= 4095
                if j == 2:
                    r[0], r[1], r[3] = 0x20147, count, dst + 2
                if j == 3:
                    r[0], r[1], r[3] = dst + 80, 0x22000, rng.randrange(1, 256)
                if rep == 0:
                    baseline = bytes(buf)
                    trials = [
                        (dst + 1, 0x3500, 0),
                        (dst, 0x1000, 0),
                        (dst, 0x1000, 0x2087),
                        (dst, 0x1000, 0x2023),
                        (dst, 0x2000 + 4 * (dst // 4096), (dst & ~4095) | 0x27),
                        (dst, 0x2000 + 4 * (dst // 4096), (dst & ~4095) | 0x65),
                        (dst, 0x2000 + 4 * (dst // 4096), 0x90067),
                        (dst, 0x2040, 0x1000067),
                        (dst, 0x2000 + 4 * (0x22000 // 4096), 0xFF000067)
                        if j != 2
                        else (dst, 0x2080, 0xFF000067),
                    ]
                    if j >= 4:
                        trials.pop()
                    if imm:
                        trials.extend(
                            [
                                (dst, 0x12000, 129),
                                (dst, 0x12000, 0),
                                (dst, 0x2048, 0x12027),
                                (dst, 0x2048, 0x12065),
                            ]
                        )
                    for dest, off, value in trials:
                        set32(off, value)
                        prev = bytes(buf)
                        before = list(r)
                        assert not run(ptr, r, dest), (j, off, value)
                        assert prev == buf and before == list(r)
                        buf[:] = baseline
                    for i in range(2 if j >= 4 else len(code)):
                        if imm and (
                            i in range(imm, imm + 4)
                            or any(
                                t <= i < t + 4 for t in ([4, 17] if j == 0 else [12, 38])
                            )
                        ):
                            continue
                        buf[base + i] ^= 1
                        assert not run(ptr, r, dst), (j, i)
                        buf[base + i] ^= 1
                        assert buf == baseline
                    print("loop", j, "PASS: bad page and opcode rejection")
                for reg, x in zip(regs, r):
                    CPU.reg_write(reg, x)
                for addr, size in ((0x10000, 0x3000), (0x1F000, 0x5000), (0xA0000, 65536)):
                    CPU.mem_write(addr, bytes(buf[addr : addr + size]))
                CPU.ctl_remove_cache(base, base + 256)
                CPU.emu_start(base + skip, base + len(code), count=1 if j >= 4 else 4000)
                expect = [CPU.reg_read(k) for k in regs]
                assert run(ptr, r, dst), (j, rep)
                assert list(r)[:9] == expect, (
                    j,
                    rep,
                    list(map(hex, r)),
                    list(map(hex, expect)),
                )
                if rep % 8 < 4:
                    assert not any(buf[0xA0000:0xB0000])
                    buf[0xA0000:0xB0000] = buf[0x100000 + rep % 4 : 0x140000 : 4]
                    for k in range(4):
                        if k != rep % 4:
                            assert not any(buf[0x100000 + k : 0x140000 : 4])
                for a, n in ((0x12000, 4), (0xA0000, 65536)):
                    assert buf[a : a + n] == CPU.mem_read(a, n), (j, rep, hex(a))
            print("loop", j, "PASS: 480 differential x86 cases")
    finally:
        import _ctypes
        _ctypes.FreeLibrary(lib._handle)
