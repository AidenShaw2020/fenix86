"""Real QEMU UEFI & Combined BIOS+UEFI boot-media GPUFW.PAK integration test.

Exercises:
  - 2 extra UEFI wildcard rejection controls, one per architecture
  - 5 UEFI x64 cases (valid, missing, corrupt, oversized >64 MiB, truncated) on active bootx64.efi
  - 5 UEFI IA-32 cases (valid, missing, corrupt, oversized >64 MiB, truncated) on active bootia32.efi
  - 2 Combined BIOS+UEFI single-disk cases built by native/install-image.py --gpu-fw booted in
    both UEFI x64 and BIOS x64 from the EXACT same disk image!
"""
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

from gpufw_media_evidence import polaris_bundle, publish, snapshot

ROOT = Path(__file__).resolve().parents[2]
REL = ROOT / "efi/build/native-laptop"
OUT_JSON = ROOT / "tests/parity/verified-uefi-combined-gpufw-qemu.json"

BARE_GPU_FW_BUNDLE_MAGIC = 0x46555047
BARE_GPU_FW_BUNDLE_VERSION = 1

def build_oversized_uefi_pak() -> bytes:
    # Header declares 70 MiB (> 64 MiB BARE_GPU_FW_BUNDLE_MAX_BYTES)
    hdr = struct.pack("<IIII", BARE_GPU_FW_BUNDLE_MAGIC, BARE_GPU_FW_BUNDLE_VERSION, 70 * 1024 * 1024, 1)
    return hdr + b"\0" * (4096 - len(hdr))


def build_truncated_uefi_pak() -> bytes:
    # Header declares 64 KiB (within 64 MiB), actual file is only 4 KiB
    hdr = struct.pack("<IIII", BARE_GPU_FW_BUNDLE_MAGIC, BARE_GPU_FW_BUNDLE_VERSION, 65536, 1)
    ent = struct.pack("<IIII32s", 1, 64, 65472, 0, b"\0" * 32)
    return hdr + ent + b"\0" * (4096 - len(hdr) - len(ent))


def run_uefi_case(arch: str, label: str, payload: Path, gpufw_bytes: bytes | None,
                  must_have: list[str], must_not_have: list[str]) -> dict:
    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix=f"uefi-fw-{arch}-{label}-", dir=ROOT / "tests/parity") as td:
        tdir = Path(td)
        work_dir = tdir / "work"
        log_path = work_dir / "serial.log"
        cmd = [
            sys.executable, str(ROOT / "native/smoke.py"),
            "uefi", arch, str(work_dir),
            "--payload", str(payload),
            "--build-dir", str(REL),
            "--seconds", "25",
            "--ready-exit",
        ]
        if gpufw_bytes is not None:
            pak_path = tdir / "GPUFW.PAK"
            pak_path.write_bytes(gpufw_bytes)
            cmd += ["--gpu-fw", str(pak_path)]
        for m in must_have:
            cmd += ["--expect", m]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            slog = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
            raise RuntimeError(f"smoke.py failed ({res.returncode}) for uefi-{arch}/{label}:\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}\nSERIAL:\n{slog}")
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
            "firmware": "uefi", "arch": arch, "case": label, "passed": True,
            "elapsed_s": elapsed, "gpufw_bytes": len(gpufw_bytes) if gpufw_bytes is not None else 0,
        }


def run_combined_disk_case(firmware: str, arch: str, disk_img: Path, must_have: list[str]) -> dict:
    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix=f"comb-fw-{firmware}-{arch}-", dir=ROOT / "tests/parity") as td:
        work_dir = Path(td) / "work"
        log_path = work_dir / "serial.log"
        cmd = [
            sys.executable, str(ROOT / "native/smoke.py"),
            firmware, arch, str(work_dir),
            "--boot-image", str(disk_img),
            "--seconds", "25",
            "--ready-exit",
        ]
        for m in must_have:
            cmd += ["--expect", m]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            slog = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
            raise RuntimeError(f"smoke.py failed ({res.returncode}) for uefi-{arch}/{label}:\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}\nSERIAL:\n{slog}")
        serial_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else res.stdout
        for m in must_have:
            if m not in serial_text:
                raise AssertionError(f"combined-{firmware}-{arch}: missing {m!r}")
        elapsed = round(time.monotonic() - t0, 2)
        print(f"PASS combined-{firmware}-{arch}/valid ({elapsed}s)", flush=True)
        return {"firmware": firmware, "arch": arch, "case": "combined_disk_valid", "passed": True, "elapsed_s": elapsed}


def main():
    before = snapshot(__file__)
    valid_pak = polaris_bundle()
    corrupt_pak = polaris_bundle(corrupt_bit=True)
    wildcard_pak = polaris_bundle(wildcard=True)
    oversized_pak = build_oversized_uefi_pak()
    truncated_pak = build_truncated_uefi_pak()

    M_LOADED = "Fenix86: loaded SHA-256 verified GPUFW.PAK bundle"
    M_CORRUPT = "Fenix86: rejected corrupt GPUFW.PAK bundle (CPU fallback)"
    M_OVERSIZED = "Fenix86: UEFI rejected invalid/oversized GPUFW.PAK (CPU fallback)"
    M_TRUNC = "Fenix86: UEFI rejected truncated GPUFW.PAK (CPU fallback)"
    M_READY = "Fenix86: runtime ready"

    results = []
    controls = []
    with tempfile.TemporaryDirectory(prefix="uefi-fw-payload-", dir=ROOT / "tests/parity") as pdir:
        p = Path(pdir)
        payload = p / "payload.bin"
        subprocess.run([sys.executable, str(ROOT / "native/payload.py"), str(payload)], check=True)

        for arch in ("x64", "ia32"):
            controls.append(run_uefi_case(
                arch, "polaris_wildcard", payload, wildcard_pak,
                [M_CORRUPT, M_READY], [M_LOADED, M_OVERSIZED, M_TRUNC],
            ))
            results.append(run_uefi_case(arch, "valid", payload, valid_pak,
                                         [M_LOADED, M_READY], [M_CORRUPT, M_OVERSIZED, M_TRUNC]))
            results.append(run_uefi_case(arch, "missing", payload, None,
                                         [M_READY], [M_LOADED, M_CORRUPT, M_OVERSIZED, M_TRUNC]))
            results.append(run_uefi_case(arch, "corrupt", payload, corrupt_pak,
                                         [M_CORRUPT, M_READY], [M_LOADED, M_OVERSIZED, M_TRUNC]))
            results.append(run_uefi_case(arch, "oversized", payload, oversized_pak,
                                         [M_OVERSIZED, M_READY], [M_LOADED, M_CORRUPT, M_TRUNC]))
            results.append(run_uefi_case(arch, "truncated", payload, truncated_pak,
                                         [M_TRUNC, M_READY], [M_LOADED, M_CORRUPT, M_OVERSIZED]))

        # Combined BIOS+UEFI single disk image via native/install-image.py --gpu-fw
        pak_file = p / "GPUFW.PAK"
        pak_file.write_bytes(valid_pak)
        combined_img = p / "combined-gpufw.img"
        subprocess.run([
            sys.executable, str(ROOT / "native/install-image.py"),
            str(combined_img),
            "--payload", str(payload),
            "--gpu-fw", str(pak_file),
            "--build-dir", str(REL),
        ], check=True)
        results.append(run_combined_disk_case("uefi", "x64", combined_img, [M_LOADED, M_READY]))
        results.append(run_combined_disk_case("bios", "x64", combined_img, [M_LOADED, M_READY]))

    receipt = {
        "bootx64_sha256": hashlib.sha256((REL / "bootx64.efi").read_bytes()).hexdigest(),
        "bootia32_sha256": hashlib.sha256((REL / "bootia32.efi").read_bytes()).hexdigest(),
        "bios_x64_sha256": hashlib.sha256((REL / "bios-x64.pe").read_bytes()).hexdigest(),
        "valid_gpufw_pak_bytes": len(valid_pak),
        "valid_gpufw_pak_sha256": hashlib.sha256(valid_pak).hexdigest(),
        "cases": results,
        "controls": controls,
    }
    publish(OUT_JSON, receipt, __file__, before)
    print(f"ALL {len(results)} + {len(controls)} control QEMU UEFI & COMBINED GPUFW.PAK CASES PASSED: {OUT_JSON}")


if __name__ == "__main__":
    main()
