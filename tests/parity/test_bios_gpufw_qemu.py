"""Real QEMU BIOS boot-media GPUFW.PAK integration test (BIOS x64 & IA-32).

Builds real raw legacy BIOS disk images using native/bios-image.py against the freshly
relinked active PEs (bios-x64.pe & bios-ia32.pe) and boots them in real QEMU TCG covering:
  Extra control per architecture: reject a wildcard target for the same Polaris files.
  1. valid     - real signed AMD polaris10_{pfp,me,ce,sdma}.bin with FIPS 180-4 SHA-256 digests
  2. missing   - no GPUFW.PAK appended
  3. corrupt   - 1-bit flip inside polaris10_pfp.bin payload (SHA-256 mismatch -> fail-closed CPU fallback)
  4. oversized - header declares total_bytes = 20 MiB > BARE_GPU_FW_BIOS_MAX_BYTES (16 MiB)
  5. truncated - header declares total_bytes = 64 KiB with only 4 KiB present before heap_base
"""
import hashlib
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time

from gpufw_media_evidence import polaris_bundle, publish, snapshot

ROOT = Path(__file__).resolve().parents[2]
REL = ROOT / "efi/build/native-laptop"
OUT_JSON = ROOT / "tests/parity/verified-bios-gpufw-qemu.json"

BARE_GPU_FW_BUNDLE_MAGIC = 0x46555047
BARE_GPU_FW_BUNDLE_VERSION = 1

def build_oversized_pak() -> bytes:
    # Header declares 20 MiB (> 16 MiB BARE_GPU_FW_BIOS_MAX_BYTES), actual body is 4 KiB
    hdr = struct.pack("<IIII", BARE_GPU_FW_BUNDLE_MAGIC, BARE_GPU_FW_BUNDLE_VERSION, 20 * 1024 * 1024, 1)
    return hdr + b"\0" * (4096 - len(hdr))


def build_truncated_pak() -> bytes:
    # Header declares 64 KiB (within 16 MiB limit), but only 4 KiB is present on disk before heap_base
    hdr = struct.pack("<IIII", BARE_GPU_FW_BUNDLE_MAGIC, BARE_GPU_FW_BUNDLE_VERSION, 65536, 1)
    ent = struct.pack("<IIII32s", 1, 64, 65472, 0, b"\0" * 32)
    return hdr + ent + b"\0" * (4096 - len(hdr) - len(ent))


def run_qemu_bios_case(arch: str, label: str, payload: Path, gpufw_bytes: bytes | None,
                       must_have: list[str], must_not_have: list[str]) -> dict:
    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix=f"bios-fw-{arch}-{label}-", dir=ROOT / "tests/parity") as td:
        tdir = Path(td)
        boot_img = tdir / "boot.img"
        work_dir = tdir / "work"
        log_path = work_dir / "serial.log"
        build_cmd = [
            sys.executable, str(ROOT / "native/bios-image.py"),
            arch, str(boot_img),
            "--payload", str(payload),
            "--bios-dir", str(REL),
        ]
        if gpufw_bytes is not None:
            pak_path = tdir / "GPUFW.PAK"
            pak_path.write_bytes(gpufw_bytes)
            build_cmd += ["--gpu-fw", str(pak_path)]
        subprocess.run(build_cmd, check=True)

        smoke_cmd = [
            sys.executable, str(ROOT / "native/smoke.py"),
            "bios", arch, str(work_dir),
            "--boot-image", str(boot_img),
            "--seconds", "25",
            "--ready-exit",
        ]
        for m in must_have:
            smoke_cmd += ["--expect", m]
        res = subprocess.run(smoke_cmd, capture_output=True, text=True, check=True)
        serial_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else res.stdout
        for m in must_have:
            if m not in serial_text:
                raise AssertionError(f"{arch}/{label}: missing expected marker {m!r}")
        for m in must_not_have:
            if m in serial_text:
                raise AssertionError(f"{arch}/{label}: unexpected marker {m!r} found in serial log!")
        elapsed = round(time.monotonic() - t0, 2)
        print(f"PASS bios-{arch}/{label} ({elapsed}s)", flush=True)
        return {
            "arch": arch,
            "case": label,
            "passed": True,
            "elapsed_s": elapsed,
            "gpufw_bytes": len(gpufw_bytes) if gpufw_bytes is not None else 0,
            "verified_markers": must_have,
            "absent_markers": must_not_have,
        }


def main():
    before = snapshot(__file__)
    valid_pak = polaris_bundle()
    corrupt_pak = polaris_bundle(corrupt_bit=True)
    wildcard_pak = polaris_bundle(wildcard=True)
    oversized_pak = build_oversized_pak()
    truncated_pak = build_truncated_pak()

    M_LOADED = "Fenix86: loaded SHA-256 verified GPUFW.PAK bundle"
    M_CORRUPT = "Fenix86: rejected corrupt GPUFW.PAK bundle (CPU fallback)"
    M_OVERSIZED = "Fenix86: BIOS rejected oversized GPUFW.PAK (CPU fallback)"
    M_TRUNC = "Fenix86: BIOS rejected truncated/out-of-bounds GPUFW.PAK (CPU fallback)"
    M_READY = "Fenix86: runtime ready"

    results = []
    controls = []
    with tempfile.TemporaryDirectory(prefix="bios-fw-payload-", dir=ROOT / "tests/parity") as pdir:
        payload = Path(pdir) / "payload.bin"
        subprocess.run([sys.executable, str(ROOT / "native/payload.py"), str(payload)], check=True)

        for arch in ("x64", "ia32"):
            controls.append(run_qemu_bios_case(
                arch, "polaris_wildcard", payload, wildcard_pak,
                [M_CORRUPT, M_READY], [M_LOADED, M_OVERSIZED, M_TRUNC],
            ))
            results.append(run_qemu_bios_case(
                arch, "valid", payload, valid_pak,
                must_have=[M_LOADED, M_READY],
                must_not_have=[M_CORRUPT, M_OVERSIZED, M_TRUNC],
            ))
            results.append(run_qemu_bios_case(
                arch, "missing", payload, None,
                must_have=[M_READY],
                must_not_have=[M_LOADED, M_CORRUPT, M_OVERSIZED, M_TRUNC],
            ))
            results.append(run_qemu_bios_case(
                arch, "corrupt", payload, corrupt_pak,
                must_have=[M_CORRUPT, M_READY],
                must_not_have=[M_LOADED, M_OVERSIZED, M_TRUNC],
            ))
            results.append(run_qemu_bios_case(
                arch, "oversized", payload, oversized_pak,
                must_have=[M_OVERSIZED, M_READY],
                must_not_have=[M_LOADED, M_CORRUPT, M_TRUNC],
            ))
            results.append(run_qemu_bios_case(
                arch, "truncated", payload, truncated_pak,
                must_have=[M_TRUNC, M_READY],
                must_not_have=[M_LOADED, M_CORRUPT, M_OVERSIZED],
            ))

    receipt = {
        "bios_x64_sha256": hashlib.sha256((REL / "bios-x64.pe").read_bytes()).hexdigest(),
        "bios_ia32_sha256": hashlib.sha256((REL / "bios-ia32.pe").read_bytes()).hexdigest(),
        "valid_gpufw_pak_bytes": len(valid_pak),
        "valid_gpufw_pak_sha256": hashlib.sha256(valid_pak).hexdigest(),
        "cases": results,
        "controls": controls,
    }
    publish(OUT_JSON, receipt, __file__, before)
    print(f"ALL {len(results)} + {len(controls)} control QEMU BIOS GPUFW.PAK CASES PASSED: {OUT_JSON}")


if __name__ == "__main__":
    main()
