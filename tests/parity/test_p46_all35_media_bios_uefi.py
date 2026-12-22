#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""P46 End-to-End Verification: Default All-35-Arch BIOS+UEFI Install Media + BIOS ESP Fallback.

Verifies:
  1. Default native/install-image.py (NO --gpu-fw flag!) automatically packages all five bundles:
     GPUFW.PAK, NV_TUR.PAK, NV_LIB3.PAK, AMD_R12.PAK and AMD_R34.PAK.
  2. Hosted IA-32 & x64 native/gpu_universal/gpu_esp_loader.c + gpu_fw_loader.c directly reading
     that REAL production disk image: Turing, Ampere, Ada, Blackwell, Intel Xe3, AMD RDNA 4,
     NVIDIA Volta FECS + 1-bit tamper fail-closed + strict RAM ceiling (0 allocs) + missing file.
  3. Real QEMU boot of that EXACT default production combined disk in all 4 modes:
     UEFI x64, UEFI IA-32, BIOS x64, BIOS IA-32.
  4. Real QEMU BIOS x64 ESP-loader proof: disk with NO BIOS-tail GPUFW.PAK (only FAT32 ESP
     GPUFW.PAK) -> proves BIOS runtime mounts MBR 0xEF FAT32 ESP via ATA in protected/long mode
     and logs "Fenix86: BIOS loaded SHA-256 verified GPUFW from ESP" (plus 1-bit corrupt ESP
     negative test logging "Fenix86: BIOS rejected corrupt ESP GPUFW (CPU fallback)").
"""
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

from gpufw_media_evidence import publish, snapshot

ROOT = Path(__file__).resolve().parents[2]
REL = ROOT / "efi/build/native-laptop"
FW_UP = ROOT / "work/wysedos-parity/firmware-upstream"
LLVM = Path("C:/Program Files/LLVM/bin")
OUT_JSON = ROOT / "tests/parity/verified-p46-all35-media.json"

M_LOADED = "Fenix86: loaded SHA-256 verified GPUFW.PAK bundle"
M_BIOS_ESP = "Fenix86: BIOS loaded SHA-256 verified GPUFW from ESP"
M_BIOS_ESP_CORRUPT = "Fenix86: BIOS rejected corrupt ESP GPUFW (CPU fallback)"
M_READY = "Fenix86: runtime ready"


def run_disk_case(firmware: str, arch: str, label: str, disk_img: Path,
                  must_have: list[str], must_not_have: list[str]) -> dict:
    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix=f"p46-{firmware}-{arch}-{label}-", dir=ROOT / "tests/parity") as td:
        work_dir = Path(td) / "work"
        log_path = work_dir / "serial.log"
        cmd = [
            sys.executable, str(ROOT / "native/smoke.py"),
            firmware, arch, str(work_dir),
            "--boot-image", str(disk_img),
            "--seconds", "45",
            "--ready-exit",
        ]
        for m in must_have:
            cmd += ["--expect", m]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            slog = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
            raise RuntimeError(
                f"smoke.py failed ({res.returncode}) for {firmware}-{arch}/{label}:\n"
                f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}\nSERIAL:\n{slog}"
            )
        serial_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else res.stdout
        for m in must_have:
            if m not in serial_text:
                raise AssertionError(f"{firmware}-{arch}/{label}: missing {m!r}")
        for m in must_not_have:
            if m in serial_text:
                raise AssertionError(f"{firmware}-{arch}/{label}: unexpected {m!r}")
        elapsed = round(time.monotonic() - t0, 2)
        print(f"PASS QEMU {firmware}-{arch}/{label} ({elapsed}s)", flush=True)
        return {"firmware": firmware, "arch": arch, "case": label, "passed": True,
                "elapsed_s": elapsed, "verified_markers": must_have, "absent_markers": must_not_have}


def build_bios_esp_only_disk(out_img: Path, payload: Path, esp_pak: Path) -> None:
    """Build a combined BIOS+UEFI disk where BIOS legacy payload has NO GPUFW.PAK tail,
    while the FAT32 ESP has GPUFW.PAK (forces BIOS runtime to read from FAT32 ESP via ATA!)."""
    with tempfile.TemporaryDirectory(prefix="p46-esp-only-", dir=out_img.parent) as td:
        work = Path(td)
        legacy = work / "bios.img"
        mkusb = work / "mkusb.exe"
        subprocess.run([
            sys.executable, str(ROOT / "native/bios-image.py"),
            "auto", str(legacy), "--payload", str(payload), "--bios-dir", str(REL),
        ], check=True)
        alignment_bytes = 2048 * 512
        first = ((legacy.stat().st_size + alignment_bytes - 1) // alignment_bytes) * 2048
        subprocess.run([
            str(LLVM / "clang.exe"), "-O2", "-DFF_NO_WINDOWS_H", "-D_CRT_SECURE_NO_WARNINGS",
            "-I", str(ROOT / "efi/fatfs"), "-Wno-everything",
            str(ROOT / "tools/installer/mkusb.c"),
            str(ROOT / "efi/fatfs/ff.c"), str(ROOT / "efi/fatfs/ffunicode.c"),
            "-o", str(mkusb),
        ], check=True)
        subprocess.run([
            str(mkusb), str(out_img), "--esp-start", str(first), "--sector-size", "512",
            f"{REL / 'bootx64.efi'}=EFI/BOOT/BOOTX64.EFI",
            f"{REL / 'bootia32.efi'}=EFI/BOOT/BOOTIA32.EFI",
            f"{payload}=FENIX86.PAK",
            f"{esp_pak}=GPUFW.PAK",
        ], check=True)
        # Merge BIOS bootstrap into MBR/reserved sectors
        with legacy.open("rb") as bios, out_img.open("r+b") as target:
            boot_sec = bios.read(512)
            target.seek(0)
            target.write(boot_sec[:440])
            target.seek(512)
            target.write(bios.read())


def main() -> int:
    before = snapshot(__file__)
    results = {"hosted_esp": {}, "qemu": []}
    with tempfile.TemporaryDirectory(prefix="p46-all35-", dir=ROOT / "tests/parity") as td:
        tdir = Path(td)
        payload = tdir / "payload.bin"
        subprocess.run([sys.executable, str(ROOT / "native/payload.py"), str(payload)], check=True)

        # 1. Build DEFAULT production combined BIOS+UEFI disk (NO --gpu-fw flag -> auto all-35-arch!)
        default_img = tdir / "default-all35-combined.img"
        r = subprocess.run([
            sys.executable, str(ROOT / "native/install-image.py"),
            str(default_img),
            "--payload", str(payload),
            "--build-dir", str(REL),
        ], capture_output=True, text=True, check=True)
        print(r.stdout, flush=True)
        for must_entry in ("GPUFW.PAK", "GPUFW/NV_TUR.PAK", "GPUFW/NV_LIB3.PAK",
                           "GPUFW/AMD_R12.PAK", "GPUFW/AMD_R34.PAK"):
            if must_entry not in r.stdout:
                raise AssertionError(f"Default install-image.py output missing {must_entry}!")
        results["default_disk_sha256"] = hashlib.sha256(default_img.read_bytes()).hexdigest()
        results["default_disk_bytes"] = default_img.stat().st_size

        # 2. Hosted IA-32 & x64 gpu_esp_loader.c + gpu_fw_loader.c directly on default_img!
        for arch_name, target_flag in [("ia32", "--target=i686-pc-windows-msvc"), ("x64", "--target=x86_64-pc-windows-msvc")]:
            exe = tdir / f"test_esp_{arch_name}.exe"
            subprocess.run([
                str(LLVM / "clang.exe"), target_flag, "-O2", "-D_CRT_SECURE_NO_WARNINGS",
                "-Wall", "-Wextra", "-Werror",
                "-I", str(ROOT / "native/gpu_universal"),
                str(ROOT / "tests/parity/test_esp_loader.c"),
                str(ROOT / "native/gpu_universal/gpu_esp_loader.c"),
                str(ROOT / "native/gpu_universal/gpu_fw_loader.c"),
                "-o", str(exe),
            ], check=True)
            out = subprocess.run([str(exe), str(default_img)], stdout=subprocess.PIPE, text=True, check=True)
            print(f"=== HOSTED {arch_name.upper()} ===\n{out.stdout.strip()}", flush=True)
            results["hosted_esp"][arch_name] = out.stdout.strip().splitlines()

        # 3. Real QEMU boot of the default all-35-arch combined disk in all 4 modes
        for fw, arch in [("uefi", "x64"), ("uefi", "ia32"), ("bios", "x64"), ("bios", "ia32")]:
            results["qemu"].append(run_disk_case(fw, arch, "default_all35_disk", default_img,
                                                 [M_LOADED, M_READY], []))

        # 4. Real QEMU BIOS x64 ESP-loader proof (NO BIOS-tail GPUFW.PAK -> reads from FAT32 ESP via ATA!)
        esp_only_img = tdir / "bios-esp-only-valid.img"
        build_bios_esp_only_disk(esp_only_img, payload, FW_UP / "GPUFW-bios-universal.pak")
        results["qemu"].append(run_disk_case("bios", "x64", "bios_ata_esp_valid", esp_only_img,
                                             [M_BIOS_ESP, M_READY], [M_BIOS_ESP_CORRUPT]))

        # 5. Negative: 1-bit tamper in ESP GPUFW.PAK on BIOS-ESP-only disk -> fail-closed!
        tampered_pak = tdir / "tampered-esp.pak"
        raw = bytearray((FW_UP / "GPUFW-bios-universal.pak").read_bytes())
        raw[-512] ^= 0x01
        tampered_pak.write_bytes(bytes(raw))
        esp_corrupt_img = tdir / "bios-esp-only-corrupt.img"
        build_bios_esp_only_disk(esp_corrupt_img, payload, tampered_pak)
        results["qemu"].append(run_disk_case("bios", "x64", "bios_ata_esp_1bit_tamper", esp_corrupt_img,
                                             [M_BIOS_ESP_CORRUPT, M_READY], [M_BIOS_ESP, M_LOADED]))

    results["bootx64_sha256"] = hashlib.sha256((REL / "bootx64.efi").read_bytes()).hexdigest()
    results["bootia32_sha256"] = hashlib.sha256((REL / "bootia32.efi").read_bytes()).hexdigest()
    results["bios_x64_sha256"] = hashlib.sha256((REL / "bios-x64.pe").read_bytes()).hexdigest()
    results["bios_ia32_sha256"] = hashlib.sha256((REL / "bios-ia32.pe").read_bytes()).hexdigest()
    publish(OUT_JSON, results, __file__, before)
    print(f"ALL P46 END-TO-END BIOS+UEFI ALL-35-ARCH MEDIA TESTS PASSED: {OUT_JSON}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
