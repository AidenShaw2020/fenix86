#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Real QEMU production-media verification for multi-arch GPUFW.PAK bundles (P44b).

Tests:
  1. Combined BIOS+UEFI single-disk production image (native/install-image.py --gpu-fw)
     carrying the production GPUFW-bios-universal.pak booted in QEMU
     under ALL 4 modes: UEFI x64, UEFI IA-32, BIOS x64, BIOS IA-32.
  2. Negative 1-bit tamper in the production bundle on a combined disk:
     MUST fail closed with M_CORRUPT + M_READY (NO M_LOADED) on both UEFI x64 & BIOS x64.
  3. Real UEFI x64 boot with 28.6 MiB NVIDIA Turing R570.144 GPUFW.PAK (incl. real
     28.5 MiB ELF64 RISC-V gsp-570.144.bin) -> MUST verify M_LOADED + M_READY.
"""
import hashlib
import struct
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from gpufw_media_evidence import publish, snapshot

ROOT = Path(__file__).resolve().parents[2]
REL = ROOT / "efi/build/native-laptop"
FW_UP = ROOT / "work/wysedos-parity/firmware-upstream"
UNIVERSAL_PAK = FW_UP / "GPUFW-bios-universal.pak"
OUT_JSON = ROOT / "tests/parity/verified-universal-gpufw-media-qemu.json"

M_LOADED = "Fenix86: loaded SHA-256 verified GPUFW.PAK bundle"
M_CORRUPT = "Fenix86: rejected corrupt GPUFW.PAK bundle (CPU fallback)"
M_READY = "Fenix86: runtime ready"


def run_disk_case(firmware: str, arch: str, label: str, disk_img: Path,
                  must_have: list[str], must_not_have: list[str]) -> dict:
    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix=f"univ-fw-{firmware}-{arch}-{label}-", dir=ROOT / "tests/parity") as td:
        work_dir = Path(td) / "work"
        log_path = work_dir / "serial.log"
        cmd = [
            sys.executable, str(ROOT / "native/smoke.py"),
            firmware, arch, str(work_dir),
            "--boot-image", str(disk_img),
            "--seconds", "40",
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
        print(f"PASS {firmware}-{arch}/{label} ({elapsed}s)", flush=True)
        return {
            "firmware": firmware, "arch": arch, "case": label,
            "passed": True, "elapsed_s": elapsed,
            "verified_markers": must_have, "absent_markers": must_not_have,
        }


def run_uefi_pak_case(arch: str, label: str, payload: Path, pak_path: Path,
                      must_have: list[str], must_not_have: list[str]) -> dict:
    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix=f"univ-uefi-{arch}-{label}-", dir=ROOT / "tests/parity") as td:
        work_dir = Path(td) / "work"
        log_path = work_dir / "serial.log"
        cmd = [
            sys.executable, str(ROOT / "native/smoke.py"),
            "uefi", arch, str(work_dir),
            "--payload", str(payload),
            "--build-dir", str(REL),
            "--gpu-fw", str(pak_path),
            "--seconds", "45",
            "--ready-exit",
        ]
        for m in must_have:
            cmd += ["--expect", m]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            slog = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
            raise RuntimeError(
                f"smoke.py failed ({res.returncode}) for uefi-{arch}/{label}:\n"
                f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}\nSERIAL:\n{slog}"
            )
        serial_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else res.stdout
        for m in must_have:
            if m not in serial_text:
                raise AssertionError(f"uefi-{arch}/{label}: missing {m!r}")
        for m in must_not_have:
            if m in serial_text:
                raise AssertionError(f"uefi-{arch}/{label}: unexpected {m!r}")
        elapsed = round(time.monotonic() - t0, 2)
        print(f"PASS uefi-{arch}/{label} ({elapsed}s)", flush=True)
        return {
            "firmware": "uefi", "arch": arch, "case": label,
            "passed": True, "elapsed_s": elapsed,
            "verified_markers": must_have, "absent_markers": must_not_have,
        }


def main() -> int:
    before = snapshot(__file__)
    if not UNIVERSAL_PAK.is_file():
        raise FileNotFoundError(f"Missing {UNIVERSAL_PAK}; run native/gpufw-pack.py --profile bios-universal")

    raw = bytearray(UNIVERSAL_PAK.read_bytes())
    magic, version, size, count = struct.unpack_from("<IIII", raw)
    if (magic, version, size) != (0x46555047, 1, len(raw)) or not 0 < count <= (size - 16) // 48:
        raise ValueError("Invalid production firmware table")
    results = []
    with tempfile.TemporaryDirectory(prefix="univ-media-", dir=ROOT / "tests/parity") as td:
        tdir = Path(td)
        payload = tdir / "payload.bin"
        subprocess.run([sys.executable, str(ROOT / "native/payload.py"), str(payload)], check=True)

        # 1. Production combined BIOS+UEFI disk image with the universal GPUFW.PAK
        combined_img = tdir / "combined-universal-gpufw.img"
        subprocess.run([
            sys.executable, str(ROOT / "native/install-image.py"),
            str(combined_img),
            "--payload", str(payload),
            "--gpu-fw", str(UNIVERSAL_PAK),
            "--build-dir", str(REL),
        ], check=True)
        for fw, arch in [("uefi", "x64"), ("uefi", "ia32"), ("bios", "x64"), ("bios", "ia32")]:
            results.append(run_disk_case(fw, arch, f"universal_{count}entry_valid", combined_img,
                                         [M_LOADED, M_READY], [M_CORRUPT]))

        # 2. Negative: flip 1 bit in the last payload -> fail-closed
        tampered_pak = tdir / "tampered-universal.pak"
        offset, length = struct.unpack_from("<II", raw, 16 + (count - 1) * 48 + 4)
        if length == 0 or offset < 16 + count * 48 or offset + length > size:
            raise ValueError("Invalid last payload bounds")
        raw[offset + length - 1] ^= 0x01
        tampered_pak.write_bytes(bytes(raw))
        tampered_img = tdir / "combined-tampered-gpufw.img"
        subprocess.run([
            sys.executable, str(ROOT / "native/install-image.py"),
            str(tampered_img),
            "--payload", str(payload),
            "--gpu-fw", str(tampered_pak),
            "--build-dir", str(REL),
        ], check=True)
        for fw, arch in [("uefi", "x64"), ("bios", "x64")]:
            results.append(run_disk_case(fw, arch, f"universal_{count}entry_1bit_tamper", tampered_img,
                                         [M_CORRUPT, M_READY], [M_LOADED]))

        # 3. Real 28.6 MiB NVIDIA Turing R570.144 UEFI-only GPUFW.PAK (ELF64 RISC-V gsp-570.144.bin)
        turing_pak = tdir / "turing570-gpufw.pak"
        subprocess.run([
            sys.executable, str(ROOT / "native/gpufw-pack.py"),
            "--profile", "uefi-nvidia-turing",
            "--out", str(turing_pak),
        ], check=True)
        turing_sha = hashlib.sha256(turing_pak.read_bytes()).hexdigest()
        results.append(run_uefi_pak_case("x64", "uefi_nvidia_turing_28mib_valid", payload, turing_pak,
                                         [M_LOADED, M_READY], [M_CORRUPT]))

    receipt = {
        "universal_entry_count": count,
        "turing_pak_sha256": turing_sha,
        "universal_pak_bytes": UNIVERSAL_PAK.stat().st_size,
        "universal_pak_sha256": hashlib.sha256(UNIVERSAL_PAK.read_bytes()).hexdigest(),
        "bootx64_sha256": hashlib.sha256((REL / "bootx64.efi").read_bytes()).hexdigest(),
        "bootia32_sha256": hashlib.sha256((REL / "bootia32.efi").read_bytes()).hexdigest(),
        "bios_x64_sha256": hashlib.sha256((REL / "bios-x64.pe").read_bytes()).hexdigest(),
        "bios_ia32_sha256": hashlib.sha256((REL / "bios-ia32.pe").read_bytes()).hexdigest(),
        "cases": results,
    }
    publish(OUT_JSON, receipt, __file__, before)
    print(f"ALL {len(results)} PRODUCTION UNIVERSAL GPUFW.PAK QEMU MEDIA CASES PASSED: {OUT_JSON}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
