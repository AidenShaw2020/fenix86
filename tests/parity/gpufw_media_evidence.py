# SPDX-License-Identifier: GPL-3.0-or-later
"""Inputs and evidence shared by the GPU firmware boot-media suites."""
import hashlib
import json
from pathlib import Path
import struct
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
REL = ROOT / "efi/build/native-laptop"
FW = ROOT / "work/wysedos-parity/firmware-upstream"
BUNDLES = ("GPUFW-bios-universal.pak", "NV_TUR.PAK", "NV_LIB3.PAK", "AMD_R12.PAK", "AMD_R34.PAK")
POLARIS = ROOT / "work/radeon-polaris-sdma-probe/polaris10-firmware"
POLARIS_FILES = [(k, POLARIS / f"polaris10_{suffix}.bin")
                 for k, suffix in enumerate(("pfp", "me", "ce", "sdma"), 1)]
# gpu_arch.h and BARE_GPU_FW_TARGET from gpu_fw_loader.h.
AMD_POLARIS = 17
AMD_POLARIS10 = 38
POLARIS_TARGET = (AMD_POLARIS10 << 16) | AMD_POLARIS


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def snapshot(script):
    """Fingerprint inputs before booting, again before publishing, and at review."""
    script = Path(script).resolve()
    native = ROOT / "native"
    paths = [script, Path(__file__).resolve(), ROOT / "tools/installer/mkusb.c"]
    paths += [native / n for n in ("payload.py", "install-image.py", "bios-image.py",
                                   "gpufw-pack.py", "smoke.py")]
    paths += [REL / n for n in ("bios-ia32.pe", "bios-x64.pe", "bootia32.efi", "bootx64.efi")]
    paths += sorted(REL.glob("bios-*.bin"))
    paths += [FW / n for n in BUNDLES]
    paths += [p for _, p in POLARIS_FILES]
    paths += [p for p in (ROOT / "efi/fatfs").iterdir() if p.suffix in (".h", ".c")]
    if script.name == "test_p46_all35_media_bios_uefi.py":
        paths.append(HERE / "test_esp_loader.c")
        paths += [native / "gpu_universal" / n for n in (
            "gpu_esp_loader.c", "gpu_esp_loader.h", "gpu_fw_loader.c",
            "gpu_fw_loader.h", "gpu_fw_manifest_sha256.h", "gpu_arch.h")]
    return {p.relative_to(ROOT).as_posix(): digest(p) for p in sorted(paths)}


def publish(path, receipt, script, before):
    if snapshot(script) != before:
        raise RuntimeError("Inputs changed during boot-media tests")
    receipt["inputs_sha256"] = before
    with tempfile.NamedTemporaryFile("w", dir=path.parent, encoding="utf-8", delete=False) as f:
        json.dump(receipt, f, indent=2)
        f.write("\n")
    Path(f.name).replace(path)


def polaris_bundle(corrupt_bit=False, *, wildcard=False):
    """Isolate a target mismatch from a payload checksum failure."""
    raw = (FW / BUNDLES[0]).read_bytes()
    magic, version, total, count = struct.unpack_from("<IIII", raw)
    if (magic, version, total) != (0x46555047, 1, len(raw)):
        raise ValueError("Unexpected universal GPUFW header")
    pins = {}
    for i in range(count):
        kind, offset, size, target, sha = struct.unpack_from("<IIII32s", raw, 16 + 48*i)
        if target == POLARIS_TARGET:
            if kind in pins or hashlib.sha256(raw[offset:offset+size]).digest() != sha:
                raise ValueError("Ambiguous or invalid Polaris entry")
            pins[kind] = sha
    entries, blobs = [], []
    offset = 16 + 48 * len(POLARIS_FILES)
    for kind, path in POLARIS_FILES:
        data = bytearray(path.read_bytes())
        sha = hashlib.sha256(data).digest()
        if sha != pins.get(kind):
            raise ValueError(f"{path.name} differs from the production Polaris target")
        if corrupt_bit and kind == 1:
            data[256] ^= 1
        target = 0 if wildcard else POLARIS_TARGET
        entries.append(struct.pack("<IIII32s", kind, offset, len(data), target, sha))
        blobs.append(data)
        offset += len(data)
    return struct.pack("<IIII", magic, version, offset, len(entries)) + b"".join(entries + blobs)
