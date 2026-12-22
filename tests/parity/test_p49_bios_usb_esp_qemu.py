#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""P49 Real QEMU Integration Tests: Pure BIOS USB Mass Storage ESP GPUFW Loading.

Verifies (with ZERO legacy IDE, ZERO AHCI, ZERO NVMe disks attached):
  1. BIOS x64 xHCI USB-stick boot with a non-ESP dummy USB stick + real ESP USB stick:
     proves non-ESP skipping, SHA-256 verification -> "BIOS loaded ... (USB)".
  2. BIOS IA-32 xHCI USB-stick boot valid -> "BIOS loaded ... (USB)".
  3. BIOS x64 EHCI (usb-ehci) USB-stick boot valid -> "BIOS loaded ... (USB)".
  4. BIOS x64 xHCI negative: 1-bit tamper in ESP GPUFW.PAK -> "BIOS rejected corrupt ESP GPUFW".
  5. BIOS x64 xHCI negative: RAM limit (-m 104M with 28.6 MiB NV_TUR.PAK) ->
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
OUT_JSON = ROOT / "tests/parity/verified-p49-bios-usb-esp.json"

M_USB = "Fenix86: BIOS loaded SHA-256 verified GPUFW from ESP (USB)"
M_CORRUPT = "Fenix86: BIOS rejected corrupt ESP GPUFW (CPU fallback)"
M_RAM = "Fenix86: BIOS skipped ESP GPUFW (insufficient RAM, CPU fallback)"
M_READY = "Fenix86: runtime ready"


def build_bios_esp_only_disk(out_img: Path, payload: Path, esp_pak: Path, mkusb: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="p49-esp-", dir=out_img.parent) as td:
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
                  must_have: list[str], must_not_have: list[str], timeout_s: int = 45) -> dict:
    t0 = time.monotonic()
    exe = QEMU / ("qemu-system-x86_64.exe" if arch == "x64" else "qemu-system-i386.exe")
    cpu = "qemu64" if arch == "x64" else "pentium3"
    with tempfile.TemporaryDirectory(prefix=f"p49-{arch}-{label}-", dir=ROOT / "tests/parity") as td:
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
                raise AssertionError(f"p49-{arch}/{label}: missing {m!r}\nSERIAL:\n{serial_text}")
        for m in must_not_have:
            if m in serial_text:
                raise AssertionError(f"p49-{arch}/{label}: unexpected {m!r}\nSERIAL:\n{serial_text}")
        elapsed = round(time.monotonic() - t0, 2)
        print(f"PASS QEMU BIOS-{arch}/{label} ({elapsed}s)", flush=True)
        return {"arch": arch, "case": label, "mem_mb": mem_mb, "passed": True,
                "elapsed_s": elapsed, "verified_markers": must_have, "absent_markers": must_not_have}


def main() -> int:
    before = snapshot(__file__)
    results = []
    with tempfile.TemporaryDirectory(prefix="p49-media-", dir=ROOT / "tests/parity") as td:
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

        dummy_img = tdir / "dummy-non-esp-usb.img"
        dummy_img.write_bytes(b"\0" * (4 * 1024 * 1024))

        valid_img = tdir / "bios-usb-esp-valid.img"
        build_bios_esp_only_disk(valid_img, payload, FW_UP / "GPUFW-bios-universal.pak", mkusb)

        tampered_pak = tdir / "tampered.pak"
        raw = bytearray((FW_UP / "GPUFW-bios-universal.pak").read_bytes())
        raw[-512] ^= 0x01
        tampered_pak.write_bytes(bytes(raw))
        corrupt_img = tdir / "bios-usb-esp-corrupt.img"
        build_bios_esp_only_disk(corrupt_img, payload, tampered_pak, mkusb)

        large_img = tdir / "bios-usb-esp-28mib.img"
        build_bios_esp_only_disk(large_img, payload, FW_UP / "NV_TUR.PAK", mkusb)

        # 1. BIOS x64 xHCI USB-stick boot (dummy non-ESP stick on EHCI + real ESP boot stick on xHCI)
        results.append(run_qemu_case("x64", "usb_xhci_skip_dummy_and_load_valid", [
            "-device", "qemu-xhci,id=xhci",
            "-drive", f"if=none,id=u0,format=raw,file={valid_img}",
            "-device", "usb-storage,bus=xhci.0,drive=u0,bootindex=1",
            "-device", "usb-ehci,id=ehci",
            "-drive", f"if=none,id=u1,format=raw,file={dummy_img}",
            "-device", "usb-storage,bus=ehci.0,drive=u1",
        ], 512, [M_USB, M_READY], [M_CORRUPT, M_RAM]))

        # 2. BIOS IA-32 xHCI USB-stick boot valid
        results.append(run_qemu_case("ia32", "usb_xhci_valid", [
            "-device", "qemu-xhci,id=xhci",
            "-drive", f"if=none,id=u0,format=raw,file={valid_img}",
            "-device", "usb-storage,bus=xhci.0,drive=u0,bootindex=1",
        ], 512, [M_USB, M_READY], [M_CORRUPT, M_RAM]))

        # 3. BIOS x64 EHCI (usb-ehci) USB-stick boot valid
        results.append(run_qemu_case("x64", "usb_ehci_valid", [
            "-device", "usb-ehci,id=ehci",
            "-drive", f"if=none,id=u0,format=raw,file={valid_img}",
            "-device", "usb-storage,bus=ehci.0,drive=u0,bootindex=1",
        ], 512, [M_USB, M_READY], [M_CORRUPT, M_RAM]))

        # 4. BIOS x64 xHCI negative: 1-bit tamper in ESP GPUFW.PAK
        results.append(run_qemu_case("x64", "usb_xhci_1bit_tamper", [
            "-device", "qemu-xhci,id=xhci",
            "-drive", f"if=none,id=u0,format=raw,file={corrupt_img}",
            "-device", "usb-storage,bus=xhci.0,drive=u0,bootindex=1",
        ], 512, [M_CORRUPT, M_READY], [M_USB]))

        # 5. BIOS x64 xHCI negative: RAM limit (-m 104M with 28.6 MiB NV_TUR.PAK)
        results.append(run_qemu_case("x64", "usb_xhci_ram_limit_skip_28mib", [
            "-device", "qemu-xhci,id=xhci",
            "-drive", f"if=none,id=u0,format=raw,file={large_img}",
            "-device", "usb-storage,bus=xhci.0,drive=u0,bootindex=1",
        ], 104, [M_RAM, M_READY], [M_USB, M_CORRUPT]))

    receipt = {
        "bios_x64_sha256": hashlib.sha256((REL / "bios-x64.pe").read_bytes()).hexdigest(),
        "bios_ia32_sha256": hashlib.sha256((REL / "bios-ia32.pe").read_bytes()).hexdigest(),
        "cases": results,
    }
    publish(OUT_JSON, receipt, __file__, before)
    print(f"ALL {len(results)} P49 REAL QEMU BIOS USB MASS STORAGE ESP CASES PASSED: {OUT_JSON}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
