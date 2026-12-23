"""Compile and execute active native/render_universal.c + native/gpu_universal/*.c on IA-32 & x64."""
from hashlib import sha256
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import time
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = Path(__file__).resolve().parents[2]
# Optional trusted local fixture tree includes executable disassemblers.
# Always compile the sources and tests from the current checkout.
FIXTURES = Path(os.environ.get("FENIX86_GPU_TEST_ROOT") or ROOT).resolve()
BUILDER = ROOT / "tests/parity/host_build.py"


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def main():
    spec = importlib.util.spec_from_file_location("offline_build", BUILDER)
    prior = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(prior)
    if os.environ.get("FENIX86_LLVM_BIN"):
        prior.LLVM = Path(os.environ["FENIX86_LLVM_BIN"]).resolve()

    active_sources = [
        ROOT / "pc/wgpu.c",
        ROOT / "native/render.c",
        ROOT / "native/render_universal.c",
        ROOT / "native/iommu_vtd.c",
        ROOT / "native/iommu_amdvi.c",
        ROOT / "native/gpu_universal/gpu_classify.c",
        ROOT / "native/gpu_universal/gpu_intel_blt.c",
        ROOT / "native/gpu_universal/gpu_amd_pm4.c",
        ROOT / "native/gpu_universal/gpu_nvidia_fifo.c",
        ROOT / "native/gpu_universal/gpu_dispatch.c",
        ROOT / "native/gpu_universal/gpu_3d_pipeline.c",
        ROOT / "native/gpu_universal/gpu_shaders.c",
        ROOT / "native/gpu_universal/gpu_modeset.c",
        ROOT / "native/gpu_universal/gpu_velocity_bridge.c",
        ROOT / "native/gpu_universal/gpu_fw_loader.c",
        ROOT / "native/gpu_universal/gpu_esp_loader.c",
    ]
    includes = [
        "-nostdlibinc", "-I", str(ROOT / "efi/libc/include"),
        "-I", str(ROOT / "pc"), "-I", str(ROOT / "native"),
        "-I", str(ROOT / "native/gpu_universal"),
    ]

    results = {}
    with TemporaryDirectory(prefix="active-gpu-", dir=HERE) as folder:
        temp = Path(folder)
        for width, (machine, *arch) in prior.ARCHES.items():
            objs = []
            for src in active_sources:
                out = temp / f"{width}-{src.stem}.obj"
                prior.compile(src, out, *arch, "-O2", "-ffreestanding",
                              "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
                objs.append(out)
            tobj = temp / f"{width}-test.obj"
            prior.compile(HERE / "test_active_gpu_driver.c", tobj, *arch, "-O2", "-ffreestanding",
                          "-fno-stack-protector", "-mno-stack-arg-probe", *includes)
            exe = temp / f"active-gpu-{width}.exe"
            opts = ("-safeseh:no",) if machine == "x86" else ("-dynamicbase:no", "-base:0x140000000")
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{exe}", *objs, tobj,
                      prior.SDK / machine / "kernel32.lib")
            # The full mock executes all architectures, including bounded device
            # timeout scenarios. This ceiling only covers the host process.
            wall_limit_s = 30
            started = time.monotonic()
            subprocess.run([exe], cwd=temp, check=True, timeout=wall_limit_s)
            elapsed = round(time.monotonic() - started, 3)
            print(f"PASS active-gpu-{width} ({elapsed}s)", flush=True)
            results[width] = {"executed": True, "executable_sha256": digest(exe),
                              "elapsed_s": elapsed, "host_timeout_s": wall_limit_s}

        # Also compile & run independent shader ISA disassembly/execution/mutation suite on x64 & IA-32
        isa_results = {}
        clang = str(prior.LLVM / "clang.exe")
        isa_srcs = [
            str(HERE / "test_shader_isa_verification.c"),
            str(ROOT / "native/gpu_universal/gpu_classify.c"),
            str(ROOT / "native/gpu_universal/gpu_shaders.c"),
            str(ROOT / "native/gpu_universal/gpu_velocity_bridge.c"),
            str(ROOT / "native/gpu_universal/gpu_fw_loader.c"),
            str(ROOT / "native/gpu_universal/gpu_dispatch.c"),
            str(ROOT / "native/gpu_universal/gpu_3d_pipeline.c"),
            str(ROOT / "native/gpu_universal/gpu_modeset.c"),
            str(ROOT / "native/gpu_universal/gpu_intel_blt.c"),
            str(ROOT / "native/gpu_universal/gpu_amd_pm4.c"),
            str(ROOT / "native/gpu_universal/gpu_nvidia_fifo.c"),
            str(ROOT / "tools/tests/gen8_sim.c"),
        ]
        for width, target in (("ia32", "i686-pc-windows-msvc"), ("x64", "x86_64-pc-windows-msvc")):
            isa_exe = temp / f"shader-isa-{width}.exe"
            subprocess.run([
                clang, f"--target={target}", "-O2", "-Wall", "-Wextra", "-Werror",
                "-Wno-missing-field-initializers",
                "-I", str(ROOT / "native"), "-I", str(ROOT / "native/gpu_universal"),
                "-I", str(ROOT / "pc"), *isa_srcs, "-o", str(isa_exe)
            ], check=True, timeout=30)
            out = subprocess.run([isa_exe], cwd=FIXTURES, check=True, capture_output=True, text=True, timeout=10)
            isa_results[width] = {"executed": True, "executable_sha256": digest(isa_exe), "summary": out.stdout.strip().splitlines()}

        # Independently disassemble AMD GCN3/Polaris/Vega/RDNA1-4 (28 shaders) with portable LLVM 23.1.7 llvm-mc.exe
        # (LLVM's AMDGPU disassembler starts at GFX8; GFX6/7 are verified via llvm-mc assembler + wavefront execution)
        llvm_mc = FIXTURES / "work/wysedos-parity/tools/llvm-amdgpu/bin/llvm-mc.exe"
        llvm_disasm_count = 0
        if llvm_mc.exists():
            dump = subprocess.check_output([str(temp / "shader-isa-x64.exe"), "--dump-amd"], text=True, timeout=10)
            for line in dump.strip().splitlines():
                parts = line.split()
                assert parts[0] == "SHADER", line
                mcpu, kind = parts[1], int(parts[2])
                if mcpu in ("gfx600", "gfx700"):
                    continue
                hex_bytes = " ".join(parts[3:]) + "\n"
                p = subprocess.run([str(llvm_mc), "-triple=amdgcn", f"-mcpu={mcpu}", "--disassemble"],
                                   input=hex_bytes, text=True, capture_output=True, timeout=10)
                if p.returncode != 0 or "warning:" in p.stderr.lower() or "error:" in p.stderr.lower():
                    raise RuntimeError(f"llvm-mc disassemble failed on {mcpu} kind={kind}: rc={p.returncode} err={p.stderr}")
                asm = p.stdout
                assert "s_mov_b32 m0, s0" in asm, (mcpu, kind, asm)
                assert ("exp mrt0" in asm or "export mrt0" in asm) and "s_endpgm" in asm, (mcpu, kind, asm)
                if kind == 0:
                    assert ("v_interp_mov_f32" in asm or "v_mov_b32_e32" in asm), (mcpu, kind, asm)
                elif kind == 1:
                    assert ("v_interp_p1" in asm and "v_interp_p2" in asm), (mcpu, kind, asm)
                elif kind >= 2:
                    assert ("image_sample" in asm and "v_mul_f32" in asm and
                            ("s_waitcnt" in asm or "s_wait_samplecnt" in asm)), (mcpu, kind, asm)
                if kind == 3:
                    assert "v_subrev_f32_e32 v11, s4, v5" in asm, (mcpu, kind, asm)
                    assert "v_mul_f32_e64 v11, s5, |v11|" in asm, (mcpu, kind, asm)
                    assert "v_cmpx_le_f32" in asm and "s7, v11" in asm, (mcpu, kind, asm)
                llvm_disasm_count += 1
            assert llvm_disasm_count == 28, llvm_disasm_count

        # Independently disassemble ALL 44 Intel shaders:
        #   - Gen 4.5, Gen 5, Gen 6 (12 shaders): official igt-gpu-tools gen4disasm.exe
        #   - Gen 7.5 .. Xe3 (32 shaders): official Intel iga64.exe 1.1.0-c05ed7b
        iga64 = FIXTURES / "work/wysedos-parity/tools/intel-iga/bin/iga64.exe"
        gen4disasm = FIXTURES / "work/wysedos-parity/tools/igt-gen4/bin/gen4disasm.exe"
        iga_disasm_count = 0
        gen4_disasm_count = 0
        if iga64.exists():
            idump = subprocess.check_output([str(temp / "shader-isa-x64.exe"), "--dump-intel"], text=True, timeout=10)
            for line in idump.strip().splitlines():
                parts = line.split()
                assert parts[0] == "ISHADER", line
                plat, kind = parts[1], int(parts[2])
                raw_bin = bytes.fromhex("".join(parts[3:]))
                bf = temp / f"intel-{plat}-{kind}.bin"
                bf.write_bytes(raw_bin)
                if plat in ("gen4", "gen5", "gen6"):
                    assert gen4disasm.exists(), "gen4disasm.exe missing"
                    p = subprocess.run([str(gen4disasm), plat[3:], str(bf)],
                                       text=True, capture_output=True, timeout=10)
                    if p.returncode != 0 or "unknown" in p.stdout.lower() or "???" in p.stdout:
                        raise RuntimeError(f"gen4disasm failed on {plat} kind={kind}: rc={p.returncode} out={p.stdout}")
                    asm = p.stdout
                    assert "EOT" in asm, (plat, kind, asm)
                    if kind == 0:
                        assert "mov(" in asm, (plat, kind, asm)
                    elif kind == 1:
                        assert "pln(" in asm, (plat, kind, asm)
                    elif kind >= 2:
                        assert ("sampler" in asm and "mul(" in asm), (plat, kind, asm)
                    if kind == 3:
                        assert ("cmp.ge" in asm and "and(" in asm), (plat, kind, asm)
                    gen4_disasm_count += 1
                else:
                    p = subprocess.run([str(iga64), "-p", plat, "-d", str(bf)],
                                       text=True, capture_output=True, timeout=10)
                    if p.returncode != 0 or "error:" in p.stderr.lower():
                        raise RuntimeError(f"iga64 -d failed on {plat} kind={kind}: rc={p.returncode} err={p.stderr}")
                    asm = p.stdout
                    assert "EOT" in asm and ("send.rc" in asm or "hdc.rc" in asm), (plat, kind, asm)
                    if kind == 0:
                        assert "mov" in asm, (plat, kind, asm)
                    elif kind == 1:
                        assert ("pln" in asm or "mad" in asm), (plat, kind, asm)
                    elif kind >= 2:
                        assert (("send.smpl" in asm or "sampler" in asm) and "mul" in asm), (plat, kind, asm)
                    if kind == 3:
                        assert ("cmp" in asm and "and" in asm), (plat, kind, asm)
                    iga_disasm_count += 1
            assert iga_disasm_count == 32 and gen4_disasm_count == 12, (iga_disasm_count, gen4_disasm_count)

        # Independently disassemble ALL 40 NVIDIA Tesla..Blackwell SASS kernels:
        #   - Tesla (g80) & Fermi (gf100): official envytools/envydis.exe (8 kernels)
        #   - Kepler (SM35) .. Blackwell (SM120): official NVIDIA nvdisasm.exe CUDA 11.8 + 12.8 (32 kernels)
        nvdisasm_128 = FIXTURES / "work/wysedos-parity/tools/nvidia-sass/bin/nvdisasm.exe"
        nvdisasm_118 = FIXTURES / "work/wysedos-parity/tools/nvidia-sass-118/bin/nvdisasm.exe"
        envydis_exe  = FIXTURES / "work/wysedos-parity/tools/envytools/bin/envydis.exe"
        nv_disasm_count = 0
        envy_disasm_count = 0
        if nvdisasm_128.exists():
            ndump = subprocess.check_output([str(temp / "shader-isa-x64.exe"), "--dump-nvidia"], text=True, timeout=10)
            for line in ndump.strip().splitlines():
                parts = line.split()
                assert parts[0] == "NSHADER", line
                sm, kind = parts[1], int(parts[2])
                raw_bin = bytes.fromhex("".join(parts[3:]))
                bf = temp / f"nv-{sm}-{kind}.bin"
                bf.write_bytes(raw_bin)
                if sm in ("g80", "gf100"):
                    assert envydis_exe.exists(), "envydis.exe missing"
                    cmd = [str(envydis_exe), sm, str(bf)] + (["fp"] if sm == "g80" else [])
                    p = subprocess.run(cmd, text=True, capture_output=True, timeout=10)
                    if p.returncode != 0 or "unknown" in p.stdout or "???" in p.stdout:
                        raise RuntimeError(f"envydis {sm} failed kind={kind}: rc={p.returncode} out={p.stdout}")
                    asm = p.stdout
                    assert "exit" in asm, (sm, kind, asm)
                    if kind >= 2:
                        assert ("tex" in asm and "mul" in asm), (sm, kind, asm)
                    if kind == 3:
                        assert ("set" in asm and "discard" in asm), (sm, kind, asm)
                    envy_disasm_count += 1
                else:
                    tool = nvdisasm_118 if (sm == "SM35" and nvdisasm_118.exists()) else nvdisasm_128
                    p = subprocess.run([str(tool), "-b", sm, str(bf)],
                                       text=True, capture_output=True, timeout=10)
                    if p.returncode != 0:
                        raise RuntimeError(f"nvdisasm -b {sm} failed kind={kind}: rc={p.returncode} err={p.stderr}")
                    asm = p.stdout
                    assert "STG" not in asm, (sm, kind, asm)
                    assert "EXIT" in asm and "IPA.PASS" in asm, (sm, kind, asm)
                    if kind == 2:
                        assert ("TEX" in asm and "FMUL" in asm), (sm, kind, asm)
                    elif kind == 3:
                        assert ("TEX" in asm and "FMUL" in asm and "FSETP" in asm and ("KIL" in asm or "KILL" in asm)), (sm, kind, asm)
                    nv_disasm_count += 1
            assert nv_disasm_count == 32 and envy_disasm_count == 8, (nv_disasm_count, envy_disasm_count)

        # Independently decode raw emitted 3D command streams & 4 KiB state pages against
        # Mesa gen9/gen125.xml, Linux amdgpu sid.h/gfx_8_0_d.h, and NVIDIA cl9097/clC997 (+ 6 negative corruptions)
        import verify_command_stream_specs as spec_dec
        cmd_spec_results = spec_dec.run_spec_verification(str(temp / "shader-isa-x64.exe"))

        # P227: Independently verify chip-exact firmware selection over real GPUFW-bios-universal.pak,
        # NV_TUR.PAK, and NV_LIB3.PAK against exact upstream linux-firmware bytes (+ fail-closed negatives)!
        fw_probe_src = temp / "p227_fw_select.c"
        fw_probe_src.write_text(r'''
#include "gpu_arch.h"
#include "gpu_fw_loader.h"
#include <stdio.h>
#include <stdlib.h>
static const uint8_t *g_pak;
static bool trace_cb(BareGpuFwKind kind, const uint8_t *p, size_t n) {
    printf(" %u:%llu:%llu", (unsigned)kind, (unsigned long long)(p - g_pak), (unsigned long long)n);
    return true;
}
int main(int argc, char **argv) {
    if (argc < 3) return 1;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)n);
    if (!buf || (long)fread(buf, 1, (size_t)n, f) != n) return 3;
    fclose(f);
    g_pak = buf;
    for (int i = 2; i < argc; ++i) {
        unsigned v = 0, d = 0, arch_only = 0;
        if (sscanf(argv[i], "%x:%x:%u", &v, &d, &arch_only) < 2) return 4;
        printf("%04x:%04x:%u", v, d, arch_only);
        BareGpuProfile p;
        if (bare_gpu_classify((uint16_t)v, (uint16_t)d, &p)) {
            if (arch_only)
                bare_gpu_fw_load_bundle_for_arch(buf, (size_t)n, (uint32_t)p.arch, trace_cb);
            else
                bare_gpu_fw_load_bundle_for_chip(buf, (size_t)n, (uint32_t)p.arch, p.fw_chip, trace_cb);
        }
        puts("");
    }
    free(buf);
    return 0;
}
''', encoding="ascii")
        up_dir = FIXTURES / "work/wysedos-parity/firmware-upstream"
        # Select and cold-boot the same five bundles as the local media build.
        # Legacy fixture trees contain a pre-GR GP107 bundle.
        media = Path(os.environ.get("FENIX86_GPU_MEDIA") or ROOT / "work").resolve()
        gr_inputs = media / "gpu/nvidia"
        p10_dir = FIXTURES / "work/radeon-polaris-sdma-probe/polaris10-firmware"
        tur_dir = FIXTURES / "work/turing-nvidia-copy-probe/firmware-570.144"
        fw_select_cases = [
            # (pak_path, vid:did:arch_only, expected dict kind->file_path)
            (media / "GPUFW-bios-universal.pak", "1002:6798:0", {1: up_dir / "amdgpu/tahiti_pfp.bin", 2: up_dir / "amdgpu/tahiti_me.bin", 3: up_dir / "amdgpu/tahiti_ce.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:6818:0", {1: up_dir / "amdgpu/tahiti_pfp.bin", 2: up_dir / "amdgpu/tahiti_me.bin", 3: up_dir / "amdgpu/tahiti_ce.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:6640:0", {1: up_dir / "amdgpu/bonaire_pfp.bin", 2: up_dir / "amdgpu/bonaire_me.bin", 3: up_dir / "amdgpu/bonaire_ce.bin", 4: up_dir / "amdgpu/bonaire_sdma.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:67b1:0", {1: up_dir / "amdgpu/hawaii_pfp.bin", 2: up_dir / "amdgpu/hawaii_me.bin", 3: up_dir / "amdgpu/hawaii_ce.bin", 4: up_dir / "amdgpu/bonaire_sdma.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:67a0:0", {1: up_dir / "amdgpu/hawaii_pfp.bin", 2: up_dir / "amdgpu/hawaii_me.bin", 3: up_dir / "amdgpu/hawaii_ce.bin", 4: up_dir / "amdgpu/bonaire_sdma.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:67c0:0", {1: p10_dir / "polaris10_pfp.bin", 2: p10_dir / "polaris10_me.bin", 3: p10_dir / "polaris10_ce.bin", 4: p10_dir / "polaris10_sdma.bin"}),
            (media / "AMD_R12.PAK", "1002:7360:0", {1: up_dir / "amdgpu/navi12_pfp.bin", 2: up_dir / "amdgpu/navi12_me.bin", 3: up_dir / "amdgpu/navi12_ce.bin", 4: up_dir / "amdgpu/navi12_sdma.bin"}),
            (media / "AMD_R12.PAK", "1002:163f:0", {1: up_dir / "amdgpu/vangogh_pfp.bin", 2: up_dir / "amdgpu/vangogh_me.bin", 3: up_dir / "amdgpu/vangogh_ce.bin", 4: up_dir / "amdgpu/vangogh_sdma.bin"}),
            (media / "AMD_R12.PAK", "1002:164d:0", {1: up_dir / "amdgpu/yellow_carp_pfp.bin", 2: up_dir / "amdgpu/yellow_carp_me.bin", 3: up_dir / "amdgpu/yellow_carp_ce.bin", 4: up_dir / "amdgpu/yellow_carp_sdma.bin"}),
            (media / "AMD_R12.PAK", "1002:164e:0", {1: up_dir / "amdgpu/gc_10_3_6_pfp.bin", 2: up_dir / "amdgpu/gc_10_3_6_me.bin", 3: up_dir / "amdgpu/gc_10_3_6_ce.bin", 4: up_dir / "amdgpu/sdma_5_2_6.bin"}),
            (media / "AMD_R12.PAK", "1002:1506:0", {1: up_dir / "amdgpu/gc_10_3_7_pfp.bin", 2: up_dir / "amdgpu/gc_10_3_7_me.bin", 3: up_dir / "amdgpu/gc_10_3_7_ce.bin", 4: up_dir / "amdgpu/sdma_5_2_7.bin"}),
            (media / "AMD_R34.PAK", "1002:7448:0", {1: up_dir / "amdgpu/gc_11_0_0_pfp.bin", 2: up_dir / "amdgpu/gc_11_0_0_me.bin", 5: up_dir / "amdgpu/psp_13_0_0_sos.bin", 6: up_dir / "amdgpu/gc_11_0_0_mes_2.bin", 27: up_dir / "amdgpu/gc_11_0_0_rlc.bin", 28: up_dir / "amdgpu/gc_11_0_0_imu.bin"}),
            (media / "AMD_R34.PAK", "1002:15bf:0", {1: up_dir / "amdgpu/gc_11_0_1_pfp.bin", 2: up_dir / "amdgpu/gc_11_0_1_me.bin", 6: up_dir / "amdgpu/gc_11_0_1_mes_2.bin", 27: up_dir / "amdgpu/gc_11_0_1_rlc.bin", 28: up_dir / "amdgpu/gc_11_0_1_imu.bin"}),
            (media / "AMD_R34.PAK", "1002:73f0:0", {1: up_dir / "amdgpu/gc_11_0_2_pfp.bin", 2: up_dir / "amdgpu/gc_11_0_2_me.bin", 5: up_dir / "amdgpu/psp_13_0_7_sos.bin", 6: up_dir / "amdgpu/gc_11_0_2_mes_2.bin", 27: up_dir / "amdgpu/gc_11_0_2_rlc.bin", 28: up_dir / "amdgpu/gc_11_0_2_imu.bin"}),
            (media / "AMD_R34.PAK", "1002:7460:0", {1: up_dir / "amdgpu/gc_11_0_3_pfp.bin", 2: up_dir / "amdgpu/gc_11_0_3_me.bin", 5: up_dir / "amdgpu/psp_13_0_10_sos.bin", 6: up_dir / "amdgpu/gc_11_0_3_mes_2.bin", 27: up_dir / "amdgpu/gc_11_0_3_rlc.bin", 28: up_dir / "amdgpu/gc_11_0_3_imu.bin"}),
            (media / "AMD_R34.PAK", "1002:15c8:0", {1: up_dir / "amdgpu/gc_11_0_4_pfp.bin", 2: up_dir / "amdgpu/gc_11_0_4_me.bin", 6: up_dir / "amdgpu/gc_11_0_4_mes_2.bin", 27: up_dir / "amdgpu/gc_11_0_4_rlc.bin", 28: up_dir / "amdgpu/gc_11_0_4_imu.bin"}),
            (media / "AMD_R34.PAK", "1002:150e:0", {1: up_dir / "amdgpu/gc_11_5_0_pfp.bin", 2: up_dir / "amdgpu/gc_11_5_0_me.bin", 6: up_dir / "amdgpu/gc_11_5_0_mes_2.bin", 27: up_dir / "amdgpu/gc_11_5_0_rlc.bin", 28: up_dir / "amdgpu/gc_11_5_0_imu.bin"}),
            (media / "AMD_R34.PAK", "1002:1586:0", {1: up_dir / "amdgpu/gc_11_5_1_pfp.bin", 2: up_dir / "amdgpu/gc_11_5_1_me.bin", 6: up_dir / "amdgpu/gc_11_5_1_mes_2.bin", 27: up_dir / "amdgpu/gc_11_5_1_rlc.bin", 28: up_dir / "amdgpu/gc_11_5_1_imu.bin"}),
            (media / "AMD_R34.PAK", "1002:1114:0", {1: up_dir / "amdgpu/gc_11_5_2_pfp.bin", 2: up_dir / "amdgpu/gc_11_5_2_me.bin", 6: up_dir / "amdgpu/gc_11_5_2_mes_2.bin", 27: up_dir / "amdgpu/gc_11_5_2_rlc.bin", 28: up_dir / "amdgpu/gc_11_5_2_imu.bin"}),
            (media / "AMD_R34.PAK", "1002:7590:0", {1: up_dir / "amdgpu/gc_12_0_0_pfp.bin", 2: up_dir / "amdgpu/gc_12_0_0_me.bin", 5: up_dir / "amdgpu/psp_14_0_2_sos.bin", 6: up_dir / "amdgpu/gc_12_0_0_mes.bin", 27: up_dir / "amdgpu/gc_12_0_0_rlc.bin", 28: up_dir / "amdgpu/gc_12_0_0_imu.bin"}),
            (media / "AMD_R34.PAK", "1002:7550:0", {1: up_dir / "amdgpu/gc_12_0_1_pfp.bin", 2: up_dir / "amdgpu/gc_12_0_1_me.bin", 5: up_dir / "amdgpu/psp_14_0_3_sos.bin", 6: up_dir / "amdgpu/gc_12_0_1_mes.bin", 27: up_dir / "amdgpu/gc_12_0_1_rlc.bin", 28: up_dir / "amdgpu/gc_12_0_1_imu.bin"}),
            (media / "GPUFW-bios-universal.pak", "8086:6420:0", {10: up_dir / "xe/lnl_guc_70.bin"}),
            (media / "GPUFW-bios-universal.pak", "8086:e202:0", {10: up_dir / "xe/bmg_guc_70.bin"}),
            (media / "GPUFW-bios-universal.pak", "8086:7d40:0", {10: up_dir / "i915/mtl_guc_70.bin"}),
            (media / "GPUFW-bios-universal.pak", "8086:56a0:0", {10: up_dir / "i915/dg2_guc_70.bin"}),
            (media / "GPUFW-bios-universal.pak", "8086:46a0:0", {10: up_dir / "i915/adlp_guc_70.bin"}),
            (media / "GPUFW-bios-universal.pak", "8086:9a49:0", {10: up_dir / "i915/tgl_guc_70.bin"}),
            (media / "GPUFW-bios-universal.pak", "8086:4905:0", {10: up_dir / "i915/dg1_guc_70.bin"}),
            (media / "GPUFW-bios-universal.pak", "8086:b080:0", {10: up_dir / "xe/ptl_guc_70.bin"}),
            (media / "GPUFW-bios-universal.pak", "8086:d740:0", {10: up_dir / "xe/nvl_guc_70.bin"}),
            # P232: NVIDIA Fermi (5 unique CS/FUC sets covering all 9 chips) & AMD TeraScale 1-3 (15 unique ASICs)
            (media / "GPUFW-bios-universal.pak", "10de:06c0:0", {
                12: up_dir / "nvidia/gf100/gr/fecs_inst.bin", 13: up_dir / "nvidia/gf100/gr/fecs_data.bin",
                16: up_dir / "nvidia/gf100/gr/gpccs_inst.bin", 17: up_dir / "nvidia/gf100/gr/gpccs_data.bin",
                19: up_dir / "nvidia/gf100/gr/grctx_csdata.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1200:0", {
                12: up_dir / "nvidia/gf100/gr/fecs_inst.bin", 13: up_dir / "nvidia/gf100/gr/fecs_data.bin",
                16: up_dir / "nvidia/gf100/gr/gpccs_inst.bin", 17: up_dir / "nvidia/gf100/gr/gpccs_data.bin",
                19: up_dir / "nvidia/gf104/gr/grctx_csdata.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:0de0:0", {
                12: up_dir / "nvidia/gf100/gr/fecs_inst.bin", 13: up_dir / "nvidia/gf100/gr/fecs_data.bin",
                16: up_dir / "nvidia/gf100/gr/gpccs_inst.bin", 17: up_dir / "nvidia/gf100/gr/gpccs_data.bin",
                19: up_dir / "nvidia/gf108/gr/grctx_csdata.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1140:0", {
                12: up_dir / "nvidia/gf117/gr/fecs_inst.bin", 13: up_dir / "nvidia/gf117/gr/fecs_data.bin",
                16: up_dir / "nvidia/gf117/gr/gpccs_inst.bin", 17: up_dir / "nvidia/gf117/gr/gpccs_data.bin",
                19: up_dir / "nvidia/gf117/gr/grctx_csdata.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1040:0", {
                12: up_dir / "nvidia/gf100/gr/fecs_inst.bin", 13: up_dir / "nvidia/gf100/gr/fecs_data.bin",
                16: up_dir / "nvidia/gf100/gr/gpccs_inst.bin", 17: up_dir / "nvidia/gf100/gr/gpccs_data.bin",
                19: up_dir / "nvidia/gf119/gr/grctx_csdata.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "1002:9400:0", {1: up_dir / "radeon/R600_pfp.bin", 2: up_dir / "radeon/R600_me.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:9710:0", {1: up_dir / "radeon/RS780_pfp.bin", 2: up_dir / "radeon/RS780_me.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:9440:0", {1: up_dir / "radeon/RV770_pfp.bin", 2: up_dir / "radeon/RV770_me.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:94b3:0", {1: up_dir / "radeon/RV730_pfp.bin", 2: up_dir / "radeon/RV730_me.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:9540:0", {1: up_dir / "radeon/RV710_pfp.bin", 2: up_dir / "radeon/RV710_me.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:6898:0", {1: up_dir / "radeon/CYPRESS_pfp.bin", 2: up_dir / "radeon/CYPRESS_me.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:689c:0", {1: up_dir / "radeon/CYPRESS_pfp.bin", 2: up_dir / "radeon/CYPRESS_me.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:6720:0", {1: up_dir / "radeon/BARTS_pfp.bin", 2: up_dir / "radeon/BARTS_me.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:6718:0", {1: up_dir / "radeon/CAYMAN_pfp.bin", 2: up_dir / "radeon/CAYMAN_me.bin"}),
            (media / "GPUFW-bios-universal.pak", "1002:9900:0", {1: up_dir / "radeon/ARUBA_pfp.bin", 2: up_dir / "radeon/ARUBA_me.bin"}),
            # NVIDIA FECS + GPCCS + GRCTX_CSDATA + ACR + SEC2 RTOS (Kepler..Volta)
            (media / "GPUFW-bios-universal.pak", "10de:1180:0", {
                12: up_dir / "nvidia/gk104/gr/fecs_inst.bin", 13: up_dir / "nvidia/gk104/gr/fecs_data.bin",
                16: up_dir / "nvidia/gk104/gr/gpccs_inst.bin", 17: up_dir / "nvidia/gk104/gr/gpccs_data.bin",
                19: up_dir / "nvidia/gk104/gr/grctx_csdata.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1004:0", {
                12: up_dir / "nvidia/gk110/gr/fecs_inst.bin", 13: up_dir / "nvidia/gk110/gr/fecs_data.bin",
                16: up_dir / "nvidia/gk110/gr/gpccs_inst.bin", 17: up_dir / "nvidia/gk110/gr/gpccs_data.bin",
                19: up_dir / "nvidia/gk110/gr/grctx_csdata.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1287:0", {
                12: up_dir / "nvidia/gk208/gr/fecs_inst.bin", 13: up_dir / "nvidia/gk208/gr/fecs_data.bin",
                16: up_dir / "nvidia/gk208/gr/gpccs_inst.bin", 17: up_dir / "nvidia/gk208/gr/gpccs_data.bin",
                19: up_dir / "nvidia/gk208/gr/grctx_csdata.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1380:0", {
                12: up_dir / "nvidia/gm107/gr/fecs_inst.bin", 13: up_dir / "nvidia/gm107/gr/fecs_data.bin",
                16: up_dir / "nvidia/gm107/gr/gpccs_inst.bin", 17: up_dir / "nvidia/gm107/gr/gpccs_data.bin",
                19: up_dir / "nvidia/gm107/gr/grctx_csdata.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1401:0", {
                11: up_dir / "nvidia/gm200/gr/fecs_bl.bin",   12: up_dir / "nvidia/gm200/gr/fecs_inst.bin",
                13: up_dir / "nvidia/gm206/gr/fecs_data.bin", 14: up_dir / "nvidia/gm206/gr/fecs_sig.bin",
                15: up_dir / "nvidia/gm200/gr/gpccs_bl.bin",  16: up_dir / "nvidia/gm200/gr/gpccs_inst.bin",
                17: up_dir / "nvidia/gm206/gr/gpccs_data.bin",18: up_dir / "nvidia/gm206/gr/gpccs_sig.bin",
                20: up_dir / "nvidia/gm200/acr/bl.bin",       21: up_dir / "nvidia/gm206/acr/ucode_load.bin",
                26: up_dir / "nvidia/gm206/acr/ucode_unload.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1b80:0", {
                11: up_dir / "nvidia/gm200/gr/fecs_bl.bin",   12: up_dir / "nvidia/gp104/gr/fecs_inst.bin",
                13: up_dir / "nvidia/gp104/gr/fecs_data.bin", 14: up_dir / "nvidia/gp104/gr/fecs_sig.bin",
                15: up_dir / "nvidia/gm200/gr/gpccs_bl.bin",  16: up_dir / "nvidia/gp102/gr/gpccs_inst.bin",
                17: up_dir / "nvidia/gp104/gr/gpccs_data.bin",18: up_dir / "nvidia/gp104/gr/gpccs_sig.bin",
                20: up_dir / "nvidia/gp102/acr/bl.bin",       21: up_dir / "nvidia/gp102/acr/ucode_load.bin",
                22: up_dir / "nvidia/gp102/sec2/desc-1.bin",  23: up_dir / "nvidia/gp102/sec2/image-1.bin",
                24: up_dir / "nvidia/gp102/sec2/sig-1.bin",   25: up_dir / "nvidia/gp102/acr/unload_bl.bin",
                26: up_dir / "nvidia/gp102/acr/ucode_unload.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1c03:0", {
                11: up_dir / "nvidia/gm200/gr/fecs_bl.bin",   12: up_dir / "nvidia/gp102/gr/fecs_inst.bin",
                13: up_dir / "nvidia/gp106/gr/fecs_data.bin", 14: up_dir / "nvidia/gp106/gr/fecs_sig.bin",
                15: up_dir / "nvidia/gm200/gr/gpccs_bl.bin",  16: up_dir / "nvidia/gp102/gr/gpccs_inst.bin",
                17: up_dir / "nvidia/gp106/gr/gpccs_data.bin",18: up_dir / "nvidia/gp106/gr/gpccs_sig.bin",
                20: up_dir / "nvidia/gp102/acr/bl.bin",       21: up_dir / "nvidia/gp102/acr/ucode_load.bin",
                22: up_dir / "nvidia/gp102/sec2/desc-1.bin",  23: up_dir / "nvidia/gp102/sec2/image-1.bin",
                24: up_dir / "nvidia/gp102/sec2/sig-1.bin",   25: up_dir / "nvidia/gp102/acr/unload_bl.bin",
                26: up_dir / "nvidia/gp102/acr/ucode_unload.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1c82:0", {
                29: gr_inputs / "gp107/gr/sw_nonctx.bin", 30: gr_inputs / "gp107/gr/sw_ctx.bin",
                31: gr_inputs / "gp102/gr/sw_bundle_init.bin", 32: gr_inputs / "gp102/gr/sw_method_init.bin",
                11: up_dir / "nvidia/gp107/gr/fecs_bl.bin",   12: up_dir / "nvidia/gp107/gr/fecs_inst.bin",
                13: up_dir / "nvidia/gp107/gr/fecs_data.bin", 14: up_dir / "nvidia/gp107/gr/fecs_sig.bin",
                15: up_dir / "nvidia/gp107/gr/gpccs_bl.bin",  16: up_dir / "nvidia/gp107/gr/gpccs_inst.bin",
                17: up_dir / "nvidia/gp107/gr/gpccs_data.bin",18: up_dir / "nvidia/gp107/gr/gpccs_sig.bin",
                20: up_dir / "nvidia/gp102/acr/bl.bin",       21: up_dir / "nvidia/gp102/acr/ucode_load.bin",
                22: up_dir / "nvidia/gp102/sec2/desc-1.bin",  23: up_dir / "nvidia/gp102/sec2/image-1.bin",
                24: up_dir / "nvidia/gp102/sec2/sig-1.bin",   25: up_dir / "nvidia/gp102/acr/unload_bl.bin",
                26: up_dir / "nvidia/gp102/acr/ucode_unload.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1d01:0", {
                11: up_dir / "nvidia/gp108/gr/fecs_bl.bin",   12: up_dir / "nvidia/gp108/gr/fecs_inst.bin",
                13: up_dir / "nvidia/gp108/gr/fecs_data.bin", 14: up_dir / "nvidia/gp108/gr/fecs_sig.bin",
                15: up_dir / "nvidia/gp108/gr/gpccs_bl.bin",  16: up_dir / "nvidia/gp108/gr/gpccs_inst.bin",
                17: up_dir / "nvidia/gp108/gr/gpccs_data.bin",18: up_dir / "nvidia/gp108/gr/gpccs_sig.bin",
                20: up_dir / "nvidia/gp102/acr/bl.bin",       21: up_dir / "nvidia/gp102/acr/ucode_load.bin",
                22: up_dir / "nvidia/gp102/sec2/desc-1.bin",  23: up_dir / "nvidia/gp102/sec2/image-1.bin",
                24: up_dir / "nvidia/gp102/sec2/sig-1.bin",   25: up_dir / "nvidia/gp102/acr/unload_bl.bin",
                26: up_dir / "nvidia/gp102/acr/ucode_unload.bin",
            }),
            (media / "GPUFW-bios-universal.pak", "10de:1d81:0", {
                11: up_dir / "nvidia/gv100/gr/fecs_bl.bin",   12: up_dir / "nvidia/gv100/gr/fecs_inst.bin",
                13: up_dir / "nvidia/gv100/gr/fecs_data.bin", 14: up_dir / "nvidia/gv100/gr/fecs_sig.bin",
                15: up_dir / "nvidia/gv100/gr/gpccs_bl.bin",  16: up_dir / "nvidia/gv100/gr/gpccs_inst.bin",
                17: up_dir / "nvidia/gv100/gr/gpccs_data.bin",18: up_dir / "nvidia/gv100/gr/gpccs_sig.bin",
                20: up_dir / "nvidia/gv100/acr/bl.bin",       21: up_dir / "nvidia/gv100/acr/ucode_load.bin",
                22: up_dir / "nvidia/gv100/sec2/desc.bin",    23: up_dir / "nvidia/gv100/sec2/image.bin",
                24: up_dir / "nvidia/gv100/sec2/sig.bin",     25: up_dir / "nvidia/gv100/acr/unload_bl.bin",
                26: up_dir / "nvidia/gv100/acr/ucode_unload.bin",
            }),
            # Negative fail-closed cases: wrong PAK, holes, and arch-only (chip==0) MUST load 0 entries!
            (media / "GPUFW-bios-universal.pak", "1002:163f:0", {}),
            (media / "GPUFW-bios-universal.pak", "1002:15bf:0", {}),
            (media / "GPUFW-bios-universal.pak", "8086:0777:0", {}),
            (media / "GPUFW-bios-universal.pak", "1002:67b1:1", {}),
            (media / "GPUFW-bios-universal.pak", "8086:6420:1", {}),
            # NVIDIA LibOS2 (NV_TUR.PAK): TU10x, TU11x, GA100
            (media / "NV_TUR.PAK", "10de:1f02:0", {7: tur_dir / "booter_load-570.144.bin", 8: tur_dir / "bootloader-570.144.bin", 9: tur_dir / "gsp-570.144.bin"}),
            (media / "NV_TUR.PAK", "10de:2182:0", {7: up_dir / "nvidia/tu116/gsp/booter_load-570.144.bin", 8: tur_dir / "bootloader-570.144.bin", 9: tur_dir / "gsp-570.144.bin"}),
            (media / "NV_TUR.PAK", "10de:20b0:0", {7: up_dir / "nvidia/ga100/gsp/booter_load-570.144.bin", 8: up_dir / "nvidia/ga100/gsp/bootloader-570.144.bin", 9: tur_dir / "gsp-570.144.bin"}),
            # NVIDIA LibOS3 (NV_LIB3.PAK): GA102+, AD10x, GB10x, GB20x + Hopper rejected!
            (media / "NV_LIB3.PAK", "10de:2204:0", {7: up_dir / "nvidia/ga102/gsp/booter_load-570.144.bin", 8: up_dir / "nvidia/ga102/gsp/bootloader-570.144.bin", 9: up_dir / "nvidia/ga102/gsp/gsp-570.144.bin"}),
            (media / "NV_LIB3.PAK", "10de:2684:0", {7: up_dir / "nvidia/ad102/gsp/booter_load-570.144.bin", 8: up_dir / "nvidia/ad102/gsp/bootloader-570.144.bin", 9: up_dir / "nvidia/ga102/gsp/gsp-570.144.bin"}),
            (media / "NV_LIB3.PAK", "10de:2901:0", {7: up_dir / "nvidia/gb100/gsp/fmc-570.144.bin", 8: up_dir / "nvidia/gb100/gsp/bootloader-570.144.bin", 9: up_dir / "nvidia/ga102/gsp/gsp-570.144.bin"}),
            (media / "NV_LIB3.PAK", "10de:2b85:0", {7: up_dir / "nvidia/gb202/gsp/fmc-570.144.bin", 8: up_dir / "nvidia/gb202/gsp/bootloader-570.144.bin", 9: up_dir / "nvidia/ga102/gsp/gsp-570.144.bin"}),
            (media / "NV_LIB3.PAK", "10de:2302:0", {}),
        ]
        fw_select_verified = 0
        for width, target in (("ia32", "i686-pc-windows-msvc"), ("x64", "x86_64-pc-windows-msvc")):
            fw_exe = temp / f"p227-fw-select-{width}.exe"
            subprocess.run([
                clang, f"--target={target}", "-O2", "-D_CRT_SECURE_NO_WARNINGS", "-Wall", "-Wextra", "-Werror",
                "-I", str(ROOT / "native/gpu_universal"), str(fw_probe_src),
                str(ROOT / "native/gpu_universal/gpu_classify.c"),
                str(ROOT / "native/gpu_universal/gpu_intel_blt.c"),
                str(ROOT / "native/gpu_universal/gpu_amd_pm4.c"),
                str(ROOT / "native/gpu_universal/gpu_nvidia_fifo.c"),
                str(ROOT / "native/gpu_universal/gpu_fw_loader.c"),
                "-o", str(fw_exe),
            ], check=True, timeout=30)
            by_pak: dict[Path, list[tuple[str, dict[int, Path]]]] = {}
            for pak_p, spec_s, exp_map in fw_select_cases:
                by_pak.setdefault(pak_p, []).append((spec_s, exp_map))
            for pak_p, items in by_pak.items():
                pak_bytes = pak_p.read_bytes()
                out_s = subprocess.check_output([str(fw_exe), str(pak_p), *[x[0] for x in items]], text=True, timeout=20)
                lines = out_s.strip().splitlines()
                assert len(lines) == len(items), (pak_p, len(lines), len(items))
                for line, (spec_s, exp_map) in zip(lines, items):
                    toks = line.split()
                    assert toks[0] == spec_s, (toks, spec_s)
                    got_map: dict[int, bytes] = {}
                    for t in toks[1:]:
                        k_s, o_s, n_s = t.split(":")
                        k_i, o_i, n_i = int(k_s), int(o_s), int(n_s)
                        assert k_i not in got_map, f"Duplicate kind {k_i} for {spec_s}"
                        got_map[k_i] = pak_bytes[o_i:o_i + n_i]
                    assert set(got_map.keys()) == set(exp_map.keys()), f"Kind mismatch for {spec_s} in {pak_p.name}: got={sorted(got_map)} want={sorted(exp_map)}"
                    for k_i, ref_p in exp_map.items():
                        assert got_map[k_i] == ref_p.read_bytes(), f"Exact byte mismatch for {spec_s} kind={k_i} vs {ref_p.name}"
                    fw_select_verified += 1
        assert fw_select_verified == len(fw_select_cases) * 2, fw_select_verified

        # P230: Independently compile all 4 Linux v6.14 Nouveau FUC C initializer headers and compare
        # every single byte against nvidia/*/gr/fecs_{inst,data}.bin AND GPUFW-bios-universal.pak!
        fuc_verify_c = temp / "p230_verify_fuc_c.c"
        fuc_src_dir = up_dir / "nvidia/nouveau-fuc-src"
        fuc_verify_c.write_text(r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hubgf100.fuc3.h"
#include "hubgf117.fuc3.h"
#include "hubgk104.fuc3.h"
#include "hubgk110.fuc3.h"
#include "hubgk208.fuc5.h"
#include "hubgm107.fuc5.h"
#include "gpcgf100.fuc3.h"
#include "gpcgf117.fuc3.h"
#include "gpcgk104.fuc3.h"
#include "gpcgk110.fuc3.h"
#include "gpcgk208.fuc5.h"
#include "gpcgm107.fuc5.h"

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int check_one(const char *file_path, const uint8_t *pak, size_t pak_sz,
                     uint32_t want_kind, uint32_t want_target,
                     const uint32_t *arr, size_t arr_bytes) {
    FILE *f = fopen(file_path, "rb");
    if (!f) return 1;
    fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
    if (n != (long)arr_bytes) { fclose(f); return 2; }
    uint8_t *buf = (uint8_t *)malloc(arr_bytes);
    if (!buf || fread(buf, 1, arr_bytes, f) != arr_bytes) { free(buf); fclose(f); return 3; }
    fclose(f);
    for (size_t i = 0; i < arr_bytes / 4u; ++i) {
        if (rd32(buf + i * 4u) != arr[i]) { free(buf); return 4; }
    }
    uint32_t cnt = rd32(pak + 12u);
    int matched = 0;
    for (uint32_t j = 0u; j < cnt; ++j) {
        const uint8_t *e = pak + 16u + (size_t)j * 48u;
        if (rd32(e) != want_kind || rd32(e + 12u) != want_target) continue;
        uint32_t off = rd32(e + 4u), sz = rd32(e + 8u);
        if ((off & 0xFFu) != 0u || sz != arr_bytes || (size_t)off + sz > pak_sz) { free(buf); return 5; }
        if (memcmp(pak + off, buf, arr_bytes) != 0) { free(buf); return 6; }
        matched++;
    }
    free(buf);
    return (matched == 1) ? 0 : 7;
}
int main(int argc, char **argv) {
    if (argc != 3) return 10;
    FILE *pf = fopen(argv[1], "rb");
    if (!pf) return 11;
    fseek(pf, 0, SEEK_END); long psz = ftell(pf); rewind(pf);
    uint8_t *pak = (uint8_t *)malloc((size_t)psz);
    if (!pak || (long)fread(pak, 1, (size_t)psz, pf) != psz) { free(pak); fclose(pf); return 12; }
    fclose(pf);
    if (sizeof(gk104_grhub_code) != 3072u || sizeof(gk104_grhub_data) != 772u ||
        sizeof(gk110_grhub_code) != 3072u || sizeof(gk110_grhub_data) != 772u ||
        sizeof(gk208_grhub_code) != 2560u || sizeof(gk208_grhub_data) != 772u ||
        sizeof(gm107_grhub_code) != 2560u || sizeof(gm107_grhub_data) != 772u) { free(pak); return 13; }
    struct { const char *rel; uint32_t kind, target; const uint32_t *arr; size_t sz; } tab[24] = {
        { "nvidia/gf100/gr/fecs_inst.bin",  12u, (2u | (3u  << 16)), gf100_grhub_code, sizeof(gf100_grhub_code) },
        { "nvidia/gf100/gr/fecs_data.bin",  13u, (2u | (3u  << 16)), gf100_grhub_data, sizeof(gf100_grhub_data) },
        { "nvidia/gf100/gr/gpccs_inst.bin", 16u, (2u | (3u  << 16)), gf100_grgpc_code, sizeof(gf100_grgpc_code) },
        { "nvidia/gf100/gr/gpccs_data.bin", 17u, (2u | (3u  << 16)), gf100_grgpc_data, sizeof(gf100_grgpc_data) },
        { "nvidia/gf117/gr/fecs_inst.bin",  12u, (2u | (83u << 16)), gf117_grhub_code, sizeof(gf117_grhub_code) },
        { "nvidia/gf117/gr/fecs_data.bin",  13u, (2u | (83u << 16)), gf117_grhub_data, sizeof(gf117_grhub_data) },
        { "nvidia/gf117/gr/gpccs_inst.bin", 16u, (2u | (83u << 16)), gf117_grgpc_code, sizeof(gf117_grgpc_code) },
        { "nvidia/gf117/gr/gpccs_data.bin", 17u, (2u | (83u << 16)), gf117_grgpc_data, sizeof(gf117_grgpc_data) },
        { "nvidia/gk104/gr/fecs_inst.bin",  12u, (3u | (4u  << 16)), gk104_grhub_code, sizeof(gk104_grhub_code) },
        { "nvidia/gk104/gr/fecs_data.bin",  13u, (3u | (4u  << 16)), gk104_grhub_data, sizeof(gk104_grhub_data) },
        { "nvidia/gk110/gr/fecs_inst.bin",  12u, (3u | (79u << 16)), gk110_grhub_code, sizeof(gk110_grhub_code) },
        { "nvidia/gk110/gr/fecs_data.bin",  13u, (3u | (79u << 16)), gk110_grhub_data, sizeof(gk110_grhub_data) },
        { "nvidia/gk208/gr/fecs_inst.bin",  12u, (3u | (80u << 16)), gk208_grhub_code, sizeof(gk208_grhub_code) },
        { "nvidia/gk208/gr/fecs_data.bin",  13u, (3u | (80u << 16)), gk208_grhub_data, sizeof(gk208_grhub_data) },
        { "nvidia/gm107/gr/fecs_inst.bin",  12u, (4u | (5u  << 16)), gm107_grhub_code, sizeof(gm107_grhub_code) },
        { "nvidia/gm107/gr/fecs_data.bin",  13u, (4u | (5u  << 16)), gm107_grhub_data, sizeof(gm107_grhub_data) },
        { "nvidia/gk104/gr/gpccs_inst.bin", 16u, (3u | (4u  << 16)), gk104_grgpc_code, sizeof(gk104_grgpc_code) },
        { "nvidia/gk104/gr/gpccs_data.bin", 17u, (3u | (4u  << 16)), gk104_grgpc_data, sizeof(gk104_grgpc_data) },
        { "nvidia/gk110/gr/gpccs_inst.bin", 16u, (3u | (79u << 16)), gk110_grgpc_code, sizeof(gk110_grgpc_code) },
        { "nvidia/gk110/gr/gpccs_data.bin", 17u, (3u | (79u << 16)), gk110_grgpc_data, sizeof(gk110_grgpc_data) },
        { "nvidia/gk208/gr/gpccs_inst.bin", 16u, (3u | (80u << 16)), gk208_grgpc_code, sizeof(gk208_grgpc_code) },
        { "nvidia/gk208/gr/gpccs_data.bin", 17u, (3u | (80u << 16)), gk208_grgpc_data, sizeof(gk208_grgpc_data) },
        { "nvidia/gm107/gr/gpccs_inst.bin", 16u, (4u | (5u  << 16)), gm107_grgpc_code, sizeof(gm107_grgpc_code) },
        { "nvidia/gm107/gr/gpccs_data.bin", 17u, (4u | (5u  << 16)), gm107_grgpc_data, sizeof(gm107_grgpc_data) },
    };
    char pbuf[512];
    for (int i = 0; i < 24; ++i) {
        snprintf(pbuf, sizeof(pbuf), "%s/%s", argv[2], tab[i].rel);
        int rc = check_one(pbuf, pak, (size_t)psz, tab[i].kind, tab[i].target, tab[i].arr, tab[i].sz);
        if (rc != 0) { free(pak); return 20 + i * 10 + rc; }
    }
    free(pak);
    return 0;
}
''', encoding="ascii")
        fuc_exe = temp / "p230-verify-fuc.exe"
        subprocess.run([
            clang, "--target=x86_64-pc-windows-msvc", "-O2", "-D_CRT_SECURE_NO_WARNINGS",
            "-Wall", "-Wextra", "-Werror", "-I", str(fuc_src_dir), str(fuc_verify_c), "-o", str(fuc_exe),
        ], check=True, timeout=30)
        subprocess.run([str(fuc_exe), str(media / "GPUFW-bios-universal.pak"), str(up_dir)], check=True, timeout=15)

        # P227-cold: True cold-boot test (amd_cp_halted=true, nv_fecs_ready=false, intel_guc_ready=false,
        # nv_gsp_ready=false) over REAL production PAK files using active bare_gpu_driver_probe on IA-32 & x64!
        cold_base = (HERE / "test_active_gpu_driver.c").read_text(encoding="utf-8")
        marker = "static int run_all_tests(void) {"
        assert cold_base.count(marker) == 1
        cold_probe_c = temp / "p227_cold_probe.c"
        cold_main = r'''
__declspec(dllimport) void *__stdcall CreateFileA(const char*, unsigned, unsigned, void*, unsigned, unsigned, void*);
__declspec(dllimport) int __stdcall ReadFile(void*, void*, unsigned, unsigned*, void*);
__declspec(dllimport) int __stdcall CloseHandle(void*);
__declspec(dllimport) unsigned __stdcall GetFileSize(void*, unsigned*);
static uint8_t *load_real_pak(const char *path, size_t *out_sz) {
    void *h = CreateFileA(path, 0x80000000u, 1u, NULL, 3u, 0x80u, NULL);
    if (h == (void *)(intptr_t)-1) return NULL;
    unsigned sz = GetFileSize(h, NULL);
    if (sz == 0xFFFFFFFFu || sz == 0u) { CloseHandle(h); return NULL; }
    uint8_t *b = (uint8_t *)malloc(sz);
    if (!b) { CloseHandle(h); return NULL; }
    unsigned got = 0u;
    int ok = ReadFile(h, b, sz, &got, NULL);
    CloseHandle(h);
    if (!ok || got != sz) { free(b); return NULL; }
    *out_sz = sz;
    return b;
}
static int run_cold_p227(void) {
    size_t sz_univ = 0, sz_r12 = 0, sz_r34 = 0, sz_tur = 0, sz_lib3 = 0;
    uint8_t *p_univ = load_real_pak("GPUFW-bios-universal.pak", &sz_univ);
    uint8_t *p_r12  = load_real_pak("AMD_R12.PAK", &sz_r12);
    uint8_t *p_r34  = load_real_pak("AMD_R34.PAK", &sz_r34);
    uint8_t *p_tur  = load_real_pak("NV_TUR.PAK", &sz_tur);
    uint8_t *p_lib3 = load_real_pak("NV_LIB3.PAK", &sz_lib3);
    if (!p_univ || !p_r12 || !p_r34 || !p_tur || !p_lib3) return 10;
    static const struct { uint16_t v, d; uint8_t pak; bool expect_armed; } cases[] = {
        /* 0=univ, 1=r12, 2=r34, 3=tur, 4=lib3 */
        /* P232: NVIDIA Fermi (5 unique CS/FUC sets) & AMD TeraScale 1-3 real-PAK cold boots! */
        {0x10DEu, 0x06C0u, 0u, true},  /* GF100 MIT fuc FECS+GPCCS+csdata */
        {0x10DEu, 0x1200u, 0u, true},  /* GF114 (GF104) MIT fuc FECS+GPCCS+csdata */
        {0x10DEu, 0x0DE0u, 0u, true},  /* GF108 MIT fuc FECS+GPCCS+csdata */
        {0x10DEu, 0x1140u, 0u, true},  /* GF117 MIT fuc FECS+GPCCS+csdata */
        {0x10DEu, 0x1040u, 0u, true},  /* GF119 MIT fuc FECS+GPCCS+csdata */
        {0x1002u, 0x9400u, 0u, true},  /* R600 TeraScale 1 BE32 ME-before-PFP */
        {0x1002u, 0x9710u, 0u, true},  /* RS880 -> RS780 TeraScale 1 BE32 ME-before-PFP */
        {0x1002u, 0x9440u, 0u, true},  /* RV770 TeraScale 1 BE32 PFP+ME */
        {0x1002u, 0x94B3u, 0u, true},  /* RV740 -> RV730 TeraScale 1 BE32 PFP+ME */
        {0x1002u, 0x9540u, 0u, true},  /* RV710 TeraScale 1 BE32 PFP+ME */
        {0x1002u, 0x6898u, 0u, true},  /* Cypress TeraScale 2 BE32 PFP+ME */
        {0x1002u, 0x689Cu, 0u, true},  /* Hemlock -> Cypress TeraScale 2 BE32 PFP+ME */
        {0x1002u, 0x6720u, 0u, true},  /* Barts TeraScale 3 Evergreen-class BE32 PFP+ME */
        {0x1002u, 0x6718u, 0u, true},  /* Cayman TeraScale 3 Cayman-class BE32 PFP+ME */
        {0x1002u, 0x9900u, 0u, true},  /* Aruba TeraScale 3 Cayman-class BE32 PFP+ME */
        /* Previously failing 8/16 cold chips + broad coverage across ALL 5 PAKs! */
        {0x10DEu, 0x1180u, 0u, true},  /* GK104 MIT fuc FECS */
        {0x10DEu, 0x1004u, 0u, true},  /* GK110 MIT fuc FECS */
        {0x10DEu, 0x1287u, 0u, true},  /* GK208 MIT fuc FECS */
        {0x10DEu, 0x1380u, 0u, true},  /* GM107 MIT fuc FECS */
        /* P230c: Signed LS GM200..GV100 cold boot NOW succeeds with genuine HS ACR/LS WPR + SEC2 RTOS + FECS ext! */
        {0x10DEu, 0x13C0u, 0u, true},  /* GM204 (GM200) HS ACR v0 + LS FECS/GPCCS */
        {0x10DEu, 0x1401u, 0u, true},  /* GM206 HS ACR v0 + LS FECS/GPCCS */
        {0x10DEu, 0x15C2u, 0u, true},  /* GP100 HS ACR v0 + LS FECS/GPCCS */
        {0x10DEu, 0x1B00u, 0u, true},  /* GP102 HS ACR v1 + LS SEC2 RTOS + FECS/GPCCS */
        {0x10DEu, 0x1B80u, 0u, true},  /* GP104 HS ACR v1 + LS SEC2 RTOS + FECS/GPCCS */
        {0x10DEu, 0x1C03u, 0u, true},  /* GP106 HS ACR v1 + LS SEC2 RTOS + FECS/GPCCS */
        {0x10DEu, 0x1C82u, 0u, true},  /* GP107 HS ACR v1 + LS SEC2 RTOS + FECS/GPCCS */
        {0x10DEu, 0x1D01u, 0u, true},  /* GP108 HS ACR v1 + LS SEC2 RTOS + FECS/GPCCS */
        {0x10DEu, 0x1D81u, 0u, true},  /* GV100 HS ACR v1 + LS SEC2 RTOS + FECS/GPCCS */
        {0x1002u, 0x6798u, 0u, true},  /* Tahiti GCN1 */
        {0x1002u, 0x6818u, 0u, true},  /* Pitcairn GCN1 */
        {0x1002u, 0x67B1u, 0u, true},  /* Hawaii GCN2 */
        {0x1002u, 0x67C0u, 0u, true},  /* Polaris10 */
        {0x1002u, 0x7300u, 0u, true},  /* Fiji GCN3 */
        {0x8086u, 0x6420u, 0u, true},  /* LNL Xe2 */
        {0x8086u, 0xE202u, 0u, true},  /* BMG Xe2 */
        {0x8086u, 0x7D40u, 0u, true},  /* MTL Xe-HPG */
        {0x8086u, 0x56A0u, 0u, true},  /* DG2 Xe-HPG */
        {0x8086u, 0x46A0u, 0u, true},  /* ADLP Xe-LP */
        {0x8086u, 0x9A49u, 0u, true},  /* TGL Xe-LP */
        {0x8086u, 0xB080u, 0u, true},  /* PTL Xe3 */
        {0x8086u, 0xD740u, 0u, true},  /* NVL Xe3 */
        {0x1002u, 0x7360u, 1u, true},  /* Navi12 RDNA1 */
        {0x1002u, 0x163Fu, 1u, true},  /* VanGogh RDNA2 */
        {0x1002u, 0x164Du, 1u, true},  /* Yellow Carp RDNA2 */
        {0x1002u, 0x164Eu, 1u, true},  /* Raphael GC 10.3.6 */
        {0x1002u, 0x1506u, 1u, true},  /* Mendocino GC 10.3.7 */
        {0x1002u, 0x7448u, 2u, true},  /* Navi31 GC 11.0.0 dGPU */
        {0x1002u, 0x15BFu, 2u, true},  /* Phoenix GC 11.0.1 APU */
        {0x1002u, 0x73F0u, 2u, true},  /* Navi33 GC 11.0.2 dGPU */
        {0x1002u, 0x7460u, 2u, true},  /* Navi32 GC 11.0.3 dGPU */
        {0x1002u, 0x15C8u, 2u, true},  /* Phoenix2 GC 11.0.4 APU */
        {0x1002u, 0x150Eu, 2u, true},  /* Strix GC 11.5.0 APU */
        {0x1002u, 0x1586u, 2u, true},  /* Strix Halo GC 11.5.1 APU */
        {0x1002u, 0x1114u, 2u, true},  /* Krackan GC 11.5.2 APU */
        {0x1002u, 0x7590u, 2u, true},  /* Navi44 GC 12.0.0 dGPU */
        {0x1002u, 0x7550u, 2u, true},  /* Navi48 GC 12.0.1 dGPU */
        {0x10DEu, 0x1F02u, 3u, true},  /* TU106 LibOS2 GSP */
        {0x10DEu, 0x2182u, 3u, true},  /* TU116 LibOS2 GSP */
        {0x10DEu, 0x20B0u, 3u, true},  /* GA100 LibOS2 GSP */
        {0x10DEu, 0x2204u, 4u, true},  /* GA102 LibOS3 GSP */
        {0x10DEu, 0x2684u, 4u, true},  /* AD102 LibOS3 GSP */
        {0x10DEu, 0x2901u, 4u, true},  /* GB100 LibOS3 GSP */
        {0x10DEu, 0x2B85u, 4u, true},  /* GB202 LibOS3 GSP */
        /* Negatives: wrong PAK (Phoenix given GPUFW.PAK, GA102 given NV_TUR.PAK) MUST fail closed! */
        {0x1002u, 0x15BFu, 0u, false},
        {0x10DEu, 0x2204u, 3u, false},
    };
    uint8_t *paks[5] = {p_univ, p_r12, p_r34, p_tur, p_lib3};
    size_t   szs[5]  = {sz_univ, sz_r12, sz_r34, sz_tur, sz_lib3};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const int before_probe = g_live_allocs;
        reset_mock_base(0x0300u, cases[i].v, cases[i].d, false);
        g_mock.amd_cp_halted = true;
        g_mock.nv_fecs_ready = false;
        g_mock.intel_guc_ready = false;
        g_mock.nv_gsp_ready = false;
        bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)paks[cases[i].pak], szs[cases[i].pak]});
        const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (!c || c->hw_ring_armed != cases[i].expect_armed || (cases[i].expect_armed && !c->fw_verified))
            return 100 + (int)i;
        if (cases[i].pak == 2u && cases[i].expect_armed) {
            /* P237c: Verify real 55-entry AMD_R34.PAK cold boot submitted IMU+MES+CP+RLC+AUTOLOAD_RLC,
             * enabled RLC_SRM & owned RPTR/WPTR WB, omitted compute-only MEC, executes 2D fill, & survives S3! */
            const uint64_t rptr_wb = ((uint64_t)g_mock.amd_rb_rptr_addr_hi << 32) | g_mock.amd_rb_rptr_addr_lo;
            if (g_mock.amd_psp_autoload_count != 1u || g_mock.amd_rlc_cntl != 1u || g_mock.amd_rlc_srm_cntl != 3u ||
                g_mock.amd_psp_fw_count < 12u || g_mock.amd_psp_fw_types[0] != 68u || g_mock.amd_psp_fw_types[1] != 69u ||
                g_mock.amd_psp_fw_types[g_mock.amd_psp_fw_count - 1u] != 8u ||
                rptr_wb == 0ull || !hw_mmu_walk(rptr_wb) || (g_mock.amd_rb_doorbell_cntl & 0x40000000u) != 0u)
                return 200 + (int)i;
            for (uint32_t f = 0u; f < g_mock.amd_psp_fw_count; ++f) {
                if (g_mock.amd_psp_fw_types[f] == 89u || (g_mock.amd_psp_fw_types[f] >= 94u && g_mock.amd_psp_fw_types[f] <= 97u))
                    return 250 + (int)i;
            }
            *(uint32_t *)(g_lfb + 0x2000u) = 0x0u;
            if (!bare_gpu_driver_fill(g_lfb + 0x2000u, 64u, 4u, 1u, 4u, 0x13572468u) ||
                *(uint32_t *)(g_lfb + 0x2000u) != 0x13572468u)
                return 280 + (int)i;
            if (!bare_gpu_driver_s3_suspend() || g_mock.amd_rlc_cntl != 0u || g_mock.amd_rb_active != 0u ||
                !bare_gpu_driver_s3_resume() || g_mock.amd_rlc_cntl != 1u || g_mock.amd_psp_autoload_count != 2u)
                return 310 + (int)i;
        }
        const bool gp107 = cases[i].v == 0x10de && cases[i].d == 0x1c82;
        if (gp107 && (!c->can_3d_triangle || !c->can_3d_texture || c->uses_cpu_fallback ||
            g_mock.nv_acr_boot_count != 1 || !g_mock.nv_acr_authenticated ||
            !g_mock.nv_fecs_watchdog_set || g_mock.nv_fecs_method_mask != 7 ||
            (g_mock.nv_sec2_bootstrapped_mask & 12) != 12 || g_mock.gp107_clears != 2 ||
            g_mock.exec_2d_count != 3 || g_mock.spec_rejects || g_mock.mmu_faults)) return 415;
        if (gp107) {
            for (unsigned bpp=2; bpp<=4; bpp+=2) {
                WgpuTriangleCommand cmd = {.width=16, .height=12, .pixel_bytes=bpp,
                    .color_pitch=80, .color_offset=64, .color=bpp==2 ? 0xf800u : 0xff0000u,
                    .vertices={{32,32,0},{160,32,0},{32,160,0}}};
                const unsigned submitted = c->hw_submissions_3d;
                const unsigned completed = c->hw_completions;
                const unsigned draws = g_mock.exec_3d_count;
                for (unsigned j=0; j<1088; ++j) g_lfb[j] = 0x5a;
                if (!bare_gpu_driver_triangle(g_lfb, &cmd, NULL) || !c->hw_ring_armed ||
                    c->hw_submissions_3d != submitted+1 || c->hw_completions != completed+1 ||
                    g_mock.exec_3d_count != draws+1 || g_mock.spec_rejects || g_mock.mmu_faults)
                    return 418;
                for (unsigned j=0; j<1088; ++j) {
                    const unsigned x = ((j-64)%80)/bpp, y = (j-64)/80;
                    const uint32_t red = bpp==2 ? 0xf800u : 0xffff0000u;
                    const uint8_t expected = j>=64 && x>=2 && y>=2 && x+y<11 ?
                        (uint8_t)(red >> (8*(j%bpp))) : 0x5a;
                    if (g_lfb[j] != expected) return 419;
                }
            }
            /* Guest padding, one occluded pixel and input texture stay intact.
             * Final pass loses only the last fence after both private copies. */
            WgpuTriangleCommand zcmd = {.width=16, .height=12, .pixel_bytes=4,
                .color_pitch=80, .color_offset=64, .depth_offset=1088, .depth_pitch=40,
                .vertices={{32,32,0},{160,32,0},{32,160,0}}};
            WgpuTriangleTexture tex = {.width=8, .height=8, .pixel_bytes=4, .pitch=40,
                .offset=1600, .vertices={{0,0,1},{0,0,1},{0,0,1}}};
            uint8_t expected[1920];
            for (unsigned pass=0; pass<3; ++pass) {
                if (pass==2) {
                    /* Preserve the clean shutdown check before injecting failure. */
                    bare_gpu_driver_teardown();
                    if (g_mock.nv_acr_authenticated || g_mock.nv_acr_unload_count != 1 ||
                        g_mock.nv_wpr1_start || !g_mock.nv_sec2_unloaded || g_mock.nv_pccsr_chan0 ||
                        g_mock.gp107_pmc || g_mock.gp107_fifo || g_mock.spec_rejects ||
                        g_mock.mmu_faults || g_live_allocs != before_probe) return 424;
                    reset_mock_base(0x0300u, 0x10deu, 0x1c82u, false);
                    g_mock.nv_fecs_ready = false;
                    bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)p_univ, sz_univ});
                    c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
                    if (!c || !c->hw_ring_armed || !c->can_3d_texture || c->quarantined) return 425;
                }
                zcmd.flags = WGPU_TRIANGLE_DEPTH_TEST | (pass==0 ? WGPU_TRIANGLE_DEPTH_READ_ONLY : 0);
                for (unsigned j=0; j<sizeof(expected); ++j) g_lfb[j] = 0x5a;
                const uint32_t green = 0xff00ff00u;
                memcpy(g_lfb+1600, &green, 4);
                g_lfb[1172] = g_lfb[1173] = 0;
                memcpy(expected, g_lfb, sizeof(expected));
                const unsigned completed = c->hw_completions;
                const unsigned draws = g_mock.exec_3d_count;
                g_mock.gp107_drop_depth_report = pass==2;
                const bool ok = bare_gpu_driver_triangle(g_lfb, &zcmd, &tex);
                if (g_mock.exec_3d_count != draws+1 || g_mock.spec_rejects || g_mock.mmu_faults)
                    return 420;
                if (pass==2) {
                    if (ok || !g_mock.gp107_report_dropped || c->hw_completions != completed ||
                        !c->quarantined || !c->uses_cpu_fallback || c->hw_ring_armed) return 421;
                } else {
                    if (!ok || c->hw_completions != completed+1 || c->quarantined) return 422;
                    for (unsigned y=2; y<=8; ++y)
                        for (unsigned x=2; x+y<11; ++x) {
                            if (x==2 && y==2) continue;
                            memcpy(expected+64+y*80+x*4, &green, 4);
                            unsigned z = 1088+y*40+x*2;
                            if (pass==1) expected[z] = expected[z+1] = 0;
                        }
                }
                for (unsigned j=0; j<sizeof(expected); ++j)
                    if (g_lfb[j] != expected[j]) return 423;
            }
        }
        bare_gpu_driver_teardown();
        if (gp107 && (g_mock.nv_acr_authenticated || g_mock.nv_acr_unload_count != 1 ||
            g_mock.nv_wpr1_start || !g_mock.nv_sec2_unloaded || g_mock.nv_pccsr_chan0 ||
            g_mock.gp107_pmc || g_mock.gp107_fifo || g_mock.spec_rejects ||
            g_mock.mmu_faults || g_live_allocs != before_probe)) return 416;
    }
    /* P237a/c real-PAK negative tests: same-IP chip swaps (PFP/ME/MES/PSP_SOS/RLC/IMU), RAM tamper on S3 resume & detach! */
    uint8_t *mut_r34 = (uint8_t *)malloc(sz_r34);
    if (!mut_r34) return 390;
    const uint32_t n_ent = mock_get32(p_r34 + 12u);
    const uint32_t t_gc1100 = BARE_GPU_FW_TARGET(BARE_GPU_AMD_RDNA3, BARE_GPU_FW_CHIP_AMD_GC_11_0_0);
    const uint32_t t_gc1102 = BARE_GPU_FW_TARGET(BARE_GPU_AMD_RDNA3, BARE_GPU_FW_CHIP_AMD_GC_11_0_2);
    static const uint32_t swap_kinds[6] = {
        BARE_GPU_FW_AMD_PFP, BARE_GPU_FW_AMD_ME, BARE_GPU_FW_AMD_MES,
        BARE_GPU_FW_AMD_PSP_SOS, BARE_GPU_FW_AMD_RLC, BARE_GPU_FW_AMD_IMU
    };
    for (unsigned sk = 0u; sk < 6u; ++sk) {
        memcpy(mut_r34, p_r34, sz_r34);
        int idx_a = -1, idx_b = -1;
        for (uint32_t e = 0u; e < n_ent; ++e) {
            const uint8_t *ep = mut_r34 + 16u + (size_t)e * 48u;
            if (mock_get32(ep) == swap_kinds[sk] && mock_get32(ep + 12u) == t_gc1100) idx_a = (int)e;
            if (mock_get32(ep) == swap_kinds[sk] && mock_get32(ep + 12u) == t_gc1102) idx_b = (int)e;
        }
        if (idx_a < 0 || idx_b < 0) { free(mut_r34); return 391 + (int)sk; }
        uint8_t *ea = mut_r34 + 16u + (size_t)idx_a * 48u;
        uint8_t *eb = mut_r34 + 16u + (size_t)idx_b * 48u;
        /* Swap (offset, size, sha256) between GC11.0.0 and GC11.0.2 while keeping each SHA valid for its own bytes! */
        for (unsigned b = 4u; b < 12u; ++b) { uint8_t t = ea[b]; ea[b] = eb[b]; eb[b] = t; }
        for (unsigned b = 16u; b < 48u; ++b) { uint8_t t = ea[b]; ea[b] = eb[b]; eb[b] = t; }
        reset_mock_base(0x0300u, 0x1002u, 0x7448u, false);
        g_mock.amd_cp_halted = true;
        bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)mut_r34, sz_r34});
        const BareGpuDriverCaps *c = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
        if (c->hw_ring_armed || c->fw_verified || g_mock.amd_psp_ring_created != 0u) { free(mut_r34); return 400 + (int)sk; }
        bare_gpu_driver_teardown();
    }
    /* RAM tamper of RLC/IMU bytes between S3 suspend & resume MUST fail closed! */
    memcpy(mut_r34, p_r34, sz_r34);
    uint32_t rlc_off = 0u;
    for (uint32_t e = 0u; e < n_ent; ++e) {
        const uint8_t *ep = mut_r34 + 16u + (size_t)e * 48u;
        if (mock_get32(ep) == BARE_GPU_FW_AMD_RLC && mock_get32(ep + 12u) == t_gc1100) rlc_off = mock_get32(ep + 4u);
    }
    if (rlc_off == 0u) { free(mut_r34); return 410; }
    reset_mock_base(0x0300u, 0x1002u, 0x7448u, false);
    g_mock.amd_cp_halted = true;
    bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)mut_r34, sz_r34});
    if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed || !bare_gpu_driver_s3_suspend()) { free(mut_r34); return 411; }
    mut_r34[rlc_off + 256u] ^= 0xFFu;
    if (bare_gpu_driver_s3_resume() || bare_gpu_driver_caps()->hw_ring_armed) { free(mut_r34); return 412; }
    bare_gpu_driver_teardown();
    /* Detach bundle after teardown -> re-probe MUST NOT reuse prior registered firmware! */
    reset_mock_base(0x0300u, 0x1002u, 0x7448u, false);
    g_mock.amd_cp_halted = true;
    bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)p_r34, sz_r34});
    if (!bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) { free(mut_r34); return 413; }
    bare_gpu_driver_teardown();
    bare_gpu_driver_set_fw_bundle((BareSpan){0u, 0u});
    if (bare_gpu_driver_probe(g_lfb, sizeof(g_lfb))->hw_ring_armed) { free(mut_r34); return 414; }
    bare_gpu_driver_teardown();
    free(mut_r34);
    /* Last because a failed channel self-test must quarantine its backing pages. */
    reset_mock_base(0x0300u, 0x10deu, 0x1c82u, false);
    g_mock.nv_fecs_ready = false;
    g_mock.gp107_corrupt_clear = true;
    bare_gpu_driver_set_fw_bundle((BareSpan){(uint64_t)(uintptr_t)p_univ, sz_univ});
    const BareGpuDriverCaps *bad = bare_gpu_driver_probe(g_lfb, sizeof(g_lfb));
    if (!bad || bad->hw_ring_armed || !bad->uses_cpu_fallback || !bad->quarantined ||
        g_mock.gp107_clears != 1 || g_mock.spec_rejects || g_mock.mmu_faults) return 417;
    free(p_univ); free(p_r12); free(p_r34); free(p_tur); free(p_lib3);
    return 0;
}
void start(void) { ExitProcess((unsigned)run_cold_p227()); }
'''
        cold_probe_c.write_text(cold_base.split(marker, 1)[0] + cold_main, encoding="utf-8")
        cold_case_count = len(re.findall(r"\{0x[0-9A-Fa-f]+u,\s*0x[0-9A-Fa-f]+u,\s*\d+u,\s*(?:true|false)\}", cold_main))
        assert cold_case_count == 65, cold_case_count
        cold_p227_verified = 0
        for width, (machine, *arch) in prior.ARCHES.items():
            cobj = temp / f"cold-{width}.obj"
            prior.run("clang.exe", *arch, "-O2", "-ffreestanding",
                      "-fno-stack-protector", "-mno-stack-arg-probe", *includes,
                      "-Wall", "-Wextra", "-Werror",
                      "-Wno-unused-function", "-Wno-unused-variable",
                      "-Wno-unused-const-variable", "-Wno-unused-but-set-global",
                      "-c", cold_probe_c, "-o", cobj)
            cexe = temp / f"cold-p227-{width}.exe"
            objs = [temp / f"{width}-{s.stem}.obj" for s in active_sources] + [cobj]
            opts = ("-safeseh:no",) if machine == "x86" else ("-dynamicbase:no", "-base:0x140000000")
            prior.run("lld-link.exe", f"-machine:{machine}", "-entry:start", "-subsystem:console",
                      "-nodefaultlib", *opts, f"-out:{cexe}", *objs,
                      prior.SDK / machine / "kernel32.lib")
            subprocess.run([cexe], cwd=media, check=True, timeout=20)
            cold_p227_verified += cold_case_count
        assert cold_p227_verified == cold_case_count * len(prior.ARCHES), cold_p227_verified

    receipt = HERE / "verified-active-gpu-driver.json"
    receipt.write_text(json.dumps({
        "active_sources_verified": [str(p.relative_to(ROOT)).replace("\\", "/") for p in active_sources],
        "families_tested": {"virgl_0380_0300": 2, "fallback_vga_and_unknown": 4, "physical_35arch": 35},
        "shader_isa_verified_archs": {
            "intel_gen4_5_to_xe3_semantically_executed": 13,
            "amd_terascale1_to_rdna4_semantically_executed": 12,
            "nvidia_tesla_to_blackwell_3d_fragment_semantically_executed": 10,
            "total_semantically_verified_3d_archs": 35,
            "open_3d_fragment_isa_fail_closed_cpu_fallback": 0,
            "simulator_limitation_note": (
                "In-house semantic interpreters verify instruction encoding, register dataflow, and alpha-discard contracts "
                "against vendor specs and official disassemblers (llvm-mc, gen4disasm, iga64, envydis, nvdisasm), "
                "but do NOT constitute independent proof of physical silicon execution (deferred to P13)."
            ),
            "llvm_mc_23_1_7_disassembled_amd_shaders": llvm_disasm_count,
            "intel_gen4disasm_disassembled_gen456_shaders": gen4_disasm_count,
            "intel_iga64_disassembled_intel_shaders": iga_disasm_count,
            "nvidia_envydis_disassembled_tesla_fermi_shaders": envy_disasm_count,
            "nvidia_nvdisasm_disassembled_kepler_to_blackwell_3d_ps": nv_disasm_count,
        },
        "targets": results,
        "independent_command_stream_spec_decoder": cmd_spec_results,
        "p227_chip_exact_firmware_selection_checks": fw_select_verified,
        "p227_real_pak_cold_boot_checks_ia32_x64": cold_p227_verified,
        "shader_isa_execution_and_negative_mutations": isa_results,
    }, indent=2) + "\n", encoding="ascii")
    tot = llvm_disasm_count + gen4_disasm_count + iga_disasm_count + envy_disasm_count + nv_disasm_count
    print(f"PASS ACTIVE UNIFIED GPU DRIVER + 35/35 SEMANTICALLY EXECUTED 3D SHADER ISA + {tot} OFFICIAL DISASSEMBLIES (IA-32 & x64): {receipt}")


if __name__ == "__main__":
    main()
