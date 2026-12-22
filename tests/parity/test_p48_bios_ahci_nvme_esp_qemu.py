#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""P48 Real QEMU Integration Tests: BIOS ESP GPUFW Loading from AHCI & NVMe (No Legacy IDE).

Verifies:
  1. BIOS x64 AHCI-only boot with a non-ESP dummy disk on ahci.0 and real ESP disk on ahci.1:
     proves controller init, non-ESP skipping, SHA-256 verification -> "BIOS loaded ... (AHCI)".
  2. BIOS IA-32 AHCI-only boot valid -> "BIOS loaded ... (AHCI)".
  3. BIOS x64 AHCI negative: 1-bit tamper in ESP GPUFW.PAK -> "BIOS rejected corrupt ESP GPUFW".
  4. BIOS x64 NVMe-only boot (SeaBIOS boots from -device nvme, ZERO legacy IDE!) ->
     "BIOS loaded SHA-256 verified GPUFW from ESP (NVMe)".
  5. BIOS x64 NVMe negative: 1-bit tamper in ESP GPUFW.PAK -> "BIOS rejected corrupt ESP GPUFW".
  6. BIOS x64 AHCI RAM-ceiling negative: 28.6 MiB NV_TUR.PAK as GPUFW.PAK on -m 48M QEMU ->
     "BIOS skipped ESP GPUFW (insufficient RAM, CPU fallback)".
"""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from gpufw_media_evidence import publish, snapshot

ROOT = Path(__file__).resolve().parents[2]
REL = ROOT / "efi/build/native-laptop"
FW_UP = ROOT / "work/wysedos-parity/firmware-upstream"
LLVM = Path("C:/Program Files/LLVM/bin")
QEMU = Path("C:/Program Files/qemu")
OUT_JSON = ROOT / "tests/parity/verified-p48-bios-ahci-nvme-esp.json"

M_AHCI = "Fenix86: BIOS loaded SHA-256 verified GPUFW from ESP (AHCI)"
M_NVME = "Fenix86: BIOS loaded SHA-256 verified GPUFW from ESP (NVMe)"
M_CORRUPT = "Fenix86: BIOS rejected corrupt ESP GPUFW (CPU fallback)"
M_RAM = "Fenix86: BIOS skipped ESP GPUFW (insufficient RAM, CPU fallback)"
M_READY = "Fenix86: runtime ready"


def build_bios_esp_only_disk(out_img: Path, payload: Path, esp_pak: Path, mkusb: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="p48-esp-", dir=out_img.parent) as td:
        legacy = Path(td) / "bios.img"
        subprocess.run([
            sys.executable, str(ROOT / "native/bios-image.py"),
            "auto", str(legacy), "--payload", str(payload), "--bios-dir", str(REL),
        ], check=True)
        alignment_bytes = 2048 * 512
        first = ((legacy.stat().st_size + alignment_bytes - 1) // alignment_bytes) * 2048
        subprocess.run([
            str(mkusb), str(out_img), "--esp-start", str(first), "--sector-size", "512",
            f"{REL / 'bootx64.efi'}=EFI/BOOT/BOOTX64.EFI",
            f"{REL / 'bootia32.efi'}=EFI/BOOT/BOOTIA32.EFI",
            f"{payload}=FENIX86.PAK",
            f"{esp_pak}=GPUFW.PAK",
        ], check=True)
        with legacy.open("rb") as bios, out_img.open("r+b") as target:
            boot_sec = bios.read(512)
            target.seek(0)
            target.write(boot_sec[:440])
            target.seek(512)
            target.write(bios.read())


def run_qemu_case(arch: str, label: str, extra_args: list[str], mem_mb: int,
                  must_have: list[str], must_not_have: list[str], timeout_s: int = 35) -> dict:
    t0 = time.monotonic()
    exe = QEMU / ("qemu-system-x86_64.exe" if arch == "x64" else "qemu-system-i386.exe")
    cpu = "qemu64" if arch == "x64" else "pentium3"
    with tempfile.TemporaryDirectory(prefix=f"p48-{arch}-{label}-", dir=ROOT / "tests/parity") as td:
        log = Path(td) / "serial.log"
        cmd = [
            str(exe), "-L", str(QEMU / "share"),
            "-machine", "pc,accel=tcg", "-cpu", cpu, "-smp", "1", "-m", f"{mem_mb}M",
            "-no-reboot", "-no-shutdown", "-nic", "none", "-display", "none",
            "-monitor", "none", "-serial", f"file:{log}",
            *extra_args,
        ]
        vm = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        serial_text = ""
        try:
            deadline = time.monotonic() + timeout_s
            while time.monotonic() < deadline:
                if log.is_file():
                    serial_text = log.read_text(encoding="utf-8", errors="replace")
                    if M_READY in serial_text and all(m in serial_text for m in must_have):
                        break
                if vm.poll() is not None:
                    break
                time.sleep(0.05)
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
        if log.is_file():
            serial_text = log.read_text(encoding="utf-8", errors="replace")
        for m in must_have:
            if m not in serial_text:
                raise AssertionError(f"p48-{arch}/{label}: missing {m!r}\nSERIAL:\n{serial_text}")
        for m in must_not_have:
            if m in serial_text:
                raise AssertionError(f"p48-{arch}/{label}: unexpected {m!r}\nSERIAL:\n{serial_text}")
        elapsed = round(time.monotonic() - t0, 2)
        print(f"PASS QEMU BIOS-{arch}/{label} ({elapsed}s)", flush=True)
        return {"arch": arch, "case": label, "mem_mb": mem_mb, "passed": True,
                "elapsed_s": elapsed, "verified_markers": must_have, "absent_markers": must_not_have}


def main() -> int:
    before = snapshot(__file__)
    results = []
    with tempfile.TemporaryDirectory(prefix="p48-media-", dir=ROOT / "tests/parity") as td:
        tdir = Path(td)
        payload = tdir / "payload.bin"
        subprocess.run([sys.executable, str(ROOT / "native/payload.py"), str(payload)], check=True)

        mkusb = tdir / "mkusb.exe"
        subprocess.run([
            str(LLVM / "clang.exe"), "-O2", "-DFF_NO_WINDOWS_H", "-D_CRT_SECURE_NO_WARNINGS",
            "-I", str(ROOT / "efi/fatfs"), "-Wno-everything",
            str(ROOT / "tools/installer/mkusb.c"),
            str(ROOT / "efi/fatfs/ff.c"), str(ROOT / "efi/fatfs/ffunicode.c"),
            "-o", str(mkusb),
        ], check=True)

        # Dummy non-ESP disk (all zeros, 4 MiB) placed on ahci.0 to prove non-ESP skipping!
        dummy_img = tdir / "dummy-non-esp.img"
        dummy_img.write_bytes(b"\0" * (4 * 1024 * 1024))

        valid_img = tdir / "bios-esp-valid.img"
        build_bios_esp_only_disk(valid_img, payload, FW_UP / "GPUFW-bios-universal.pak", mkusb)

        tampered_pak = tdir / "tampered.pak"
        raw = bytearray((FW_UP / "GPUFW-bios-universal.pak").read_bytes())
        raw[-512] ^= 0x01
        tampered_pak.write_bytes(bytes(raw))
        corrupt_img = tdir / "bios-esp-corrupt.img"
        build_bios_esp_only_disk(corrupt_img, payload, tampered_pak, mkusb)

        large_img = tdir / "bios-esp-28mib-turing.img"
        build_bios_esp_only_disk(large_img, payload, FW_UP / "NV_TUR.PAK", mkusb)

        # 1. BIOS x64 AHCI-only (port 0 = dummy non-ESP, port 1 = real ESP boot disk)
        results.append(run_qemu_case("x64", "ahci_skip_dummy_and_load_valid", [
            "-device", "ich9-ahci,id=ahci",
            "-drive", f"if=none,id=d0,format=raw,file={dummy_img}",
            "-device", "ide-hd,drive=d0,bus=ahci.0",
            "-drive", f"if=none,id=d1,format=raw,file={valid_img}",
            "-device", "ide-hd,drive=d1,bus=ahci.1,bootindex=1",
        ], 512, [M_AHCI, M_READY], [M_CORRUPT, M_RAM]))

        # 2. BIOS IA-32 AHCI-only valid
        results.append(run_qemu_case("ia32", "ahci_valid", [
            "-device", "ich9-ahci,id=ahci",
            "-drive", f"if=none,id=d0,format=raw,file={valid_img}",
            "-device", "ide-hd,drive=d0,bus=ahci.0,bootindex=1",
        ], 512, [M_AHCI, M_READY], [M_CORRUPT, M_RAM]))

        # 3. BIOS x64 AHCI negative: 1-bit tamper
        results.append(run_qemu_case("x64", "ahci_1bit_tamper", [
            "-device", "ich9-ahci,id=ahci",
            "-drive", f"if=none,id=d0,format=raw,file={corrupt_img}",
            "-device", "ide-hd,drive=d0,bus=ahci.0,bootindex=1",
        ], 512, [M_CORRUPT, M_READY], [M_AHCI]))

        # 4. BIOS x64 NVMe-only boot (ZERO legacy IDE!)
        results.append(run_qemu_case("x64", "nvme_valid", [
            "-drive", f"if=none,id=nv0,format=raw,file={valid_img}",
            "-device", "nvme,serial=FENIX86NVME01,drive=nv0,bootindex=1",
        ], 512, [M_NVME, M_READY], [M_CORRUPT, M_RAM]))

        # 5. BIOS x64 NVMe negative: 1-bit tamper
        results.append(run_qemu_case("x64", "nvme_1bit_tamper", [
            "-drive", f"if=none,id=nv0,format=raw,file={corrupt_img}",
            "-device", "nvme,serial=FENIX86NVME02,drive=nv0,bootindex=1",
        ], 512, [M_CORRUPT, M_READY], [M_NVME]))

        # 6. BIOS x64 AHCI negative: 28.6 MiB NV_TUR.PAK on -m 104M QEMU (~20 MiB free E820 < 28.6 MiB) -> RAM limit skip!
        results.append(run_qemu_case("x64", "ahci_ram_limit_skip_28mib", [
            "-device", "ich9-ahci,id=ahci",
            "-drive", f"if=none,id=d0,format=raw,file={large_img}",
            "-device", "ide-hd,drive=d0,bus=ahci.0,bootindex=1",
        ], 104, [M_RAM, M_READY], [M_AHCI, M_CORRUPT]))

    receipt = {
        "bios_x64_sha256": hashlib.sha256((REL / "bios-x64.pe").read_bytes()).hexdigest(),
        "bios_ia32_sha256": hashlib.sha256((REL / "bios-ia32.pe").read_bytes()).hexdigest(),
        "cases": results,
    }
    publish(OUT_JSON, receipt, __file__, before)
    print(f"ALL {len(results)} P48 REAL QEMU BIOS AHCI & NVMe ESP CASES PASSED: {OUT_JSON}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
