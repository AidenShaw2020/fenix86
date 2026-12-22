#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reproducible official linux-firmware GPU blob fetcher and SHA-256 manifest builder.

Downloads ONLY unmodified, officially redistributable signed firmware binaries
directly from https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git
together with their official vendor LICENSE files, and writes MANIFEST.json.
"""

import hashlib
import json
import os
import subprocess
import sys

BASE_URL = "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain"
OUT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../work/wysedos-parity/firmware-upstream")

LICENSES = [
    "LICENSES/LICENSE.i915",
    "LICENSES/LICENSE.xe",
    "LICENSES/LICENSE.amdgpu",
    "LICENSES/LICENCE.nvidia",
]

# (upstream_path, license_file, vendor, archs, kind)
FIRMWARE_LIST = [
    # Intel Xe-LP, Xe-HPG/LPG, Xe2, Xe3 (4 archs)
    ("i915/tgl_guc_70.bin", "LICENSE.i915", "intel", ["Xe-LP"], "intel-guc"),
    ("i915/dg2_guc_70.bin", "LICENSE.i915", "intel", ["Xe-HPG/LPG"], "intel-guc"),
    ("xe/bmg_guc_70.bin",   "LICENSE.xe",   "intel", ["Xe2"], "intel-guc"),
    ("xe/ptl_guc_70.bin",   "LICENSE.xe",   "intel", ["Xe3"], "intel-guc"),

    # AMD GCN 1 (Tahiti)
    ("amdgpu/tahiti_pfp.bin", "LICENSE.amdgpu", "amd", ["GCN 1"], "amd-pfp"),
    ("amdgpu/tahiti_me.bin",  "LICENSE.amdgpu", "amd", ["GCN 1"], "amd-me"),
    ("amdgpu/tahiti_ce.bin",  "LICENSE.amdgpu", "amd", ["GCN 1"], "amd-ce"),

    # AMD GCN 2 (Bonaire)
    ("amdgpu/bonaire_pfp.bin",  "LICENSE.amdgpu", "amd", ["GCN 2"], "amd-pfp"),
    ("amdgpu/bonaire_me.bin",   "LICENSE.amdgpu", "amd", ["GCN 2"], "amd-me"),
    ("amdgpu/bonaire_ce.bin",   "LICENSE.amdgpu", "amd", ["GCN 2"], "amd-ce"),
    ("amdgpu/bonaire_sdma.bin", "LICENSE.amdgpu", "amd", ["GCN 2"], "amd-sdma"),

    # AMD GCN 3 (Tonga)
    ("amdgpu/tonga_pfp.bin",  "LICENSE.amdgpu", "amd", ["GCN 3"], "amd-pfp"),
    ("amdgpu/tonga_me.bin",   "LICENSE.amdgpu", "amd", ["GCN 3"], "amd-me"),
    ("amdgpu/tonga_ce.bin",   "LICENSE.amdgpu", "amd", ["GCN 3"], "amd-ce"),
    ("amdgpu/tonga_sdma.bin", "LICENSE.amdgpu", "amd", ["GCN 3"], "amd-sdma"),

    # AMD Vega (Vega 10)
    ("amdgpu/vega10_pfp.bin",  "LICENSE.amdgpu", "amd", ["Vega"], "amd-pfp"),
    ("amdgpu/vega10_me.bin",   "LICENSE.amdgpu", "amd", ["Vega"], "amd-me"),
    ("amdgpu/vega10_ce.bin",   "LICENSE.amdgpu", "amd", ["Vega"], "amd-ce"),
    ("amdgpu/vega10_sdma.bin", "LICENSE.amdgpu", "amd", ["Vega"], "amd-sdma"),

    # AMD RDNA 1 (Navi 10)
    ("amdgpu/navi10_pfp.bin",  "LICENSE.amdgpu", "amd", ["RDNA 1"], "amd-pfp"),
    ("amdgpu/navi10_me.bin",   "LICENSE.amdgpu", "amd", ["RDNA 1"], "amd-me"),
    ("amdgpu/navi10_ce.bin",   "LICENSE.amdgpu", "amd", ["RDNA 1"], "amd-ce"),
    ("amdgpu/navi10_sdma.bin", "LICENSE.amdgpu", "amd", ["RDNA 1"], "amd-sdma"),

    # AMD RDNA 2 (Sienna Cichlid)
    ("amdgpu/sienna_cichlid_pfp.bin",  "LICENSE.amdgpu", "amd", ["RDNA 2"], "amd-pfp"),
    ("amdgpu/sienna_cichlid_me.bin",   "LICENSE.amdgpu", "amd", ["RDNA 2"], "amd-me"),
    ("amdgpu/sienna_cichlid_ce.bin",   "LICENSE.amdgpu", "amd", ["RDNA 2"], "amd-ce"),
    ("amdgpu/sienna_cichlid_sdma.bin", "LICENSE.amdgpu", "amd", ["RDNA 2"], "amd-sdma"),

    # AMD RDNA 3 (GFX11)
    ("amdgpu/gc_11_0_0_pfp.bin",   "LICENSE.amdgpu", "amd", ["RDNA 3"], "amd-pfp"),
    ("amdgpu/gc_11_0_0_me.bin",    "LICENSE.amdgpu", "amd", ["RDNA 3"], "amd-me"),
    ("amdgpu/gc_11_0_0_mes_2.bin", "LICENSE.amdgpu", "amd", ["RDNA 3"], "amd-mes"),
    ("amdgpu/psp_13_0_0_sos.bin",  "LICENSE.amdgpu", "amd", ["RDNA 3"], "amd-psp-sos"),

    # AMD RDNA 4 (GFX12)
    ("amdgpu/gc_12_0_0_pfp.bin",  "LICENSE.amdgpu", "amd", ["RDNA 4"], "amd-pfp"),
    ("amdgpu/gc_12_0_0_me.bin",   "LICENSE.amdgpu", "amd", ["RDNA 4"], "amd-me"),
    ("amdgpu/gc_12_0_0_mes.bin",  "LICENSE.amdgpu", "amd", ["RDNA 4"], "amd-mes"),
    ("amdgpu/psp_14_0_2_sos.bin", "LICENSE.amdgpu", "amd", ["RDNA 4"], "amd-psp-sos"),

    # NVIDIA Maxwell / Pascal / Volta FECS (3 archs; desktop Kepler uses open/built-in FECS)
    ("nvidia/gm200/gr/fecs_bl.bin",   "LICENCE.nvidia", "nvidia", ["Maxwell", "Pascal"], "nv-fecs-bl"),
    ("nvidia/gm200/gr/fecs_inst.bin", "LICENCE.nvidia", "nvidia", ["Maxwell"], "nv-fecs-inst"),
    ("nvidia/gm200/gr/fecs_data.bin", "LICENCE.nvidia", "nvidia", ["Maxwell"], "nv-fecs-data"),
    ("nvidia/gm200/gr/fecs_sig.bin",  "LICENCE.nvidia", "nvidia", ["Maxwell"], "nv-fecs-sig"),
    ("nvidia/gp100/gr/fecs_inst.bin", "LICENCE.nvidia", "nvidia", ["Pascal"],  "nv-fecs-inst"),
    ("nvidia/gp100/gr/fecs_data.bin", "LICENCE.nvidia", "nvidia", ["Pascal"],  "nv-fecs-data"),
    ("nvidia/gp100/gr/fecs_sig.bin",  "LICENCE.nvidia", "nvidia", ["Pascal"],  "nv-fecs-sig"),
    ("nvidia/gv100/gr/fecs_bl.bin",   "LICENCE.nvidia", "nvidia", ["Volta"],   "nv-fecs-bl"),
    ("nvidia/gv100/gr/fecs_inst.bin", "LICENCE.nvidia", "nvidia", ["Volta"],   "nv-fecs-inst"),
    ("nvidia/gv100/gr/fecs_data.bin", "LICENCE.nvidia", "nvidia", ["Volta"],   "nv-fecs-data"),
    ("nvidia/gv100/gr/fecs_sig.bin",  "LICENCE.nvidia", "nvidia", ["Volta"],   "nv-fecs-sig"),

    # NVIDIA Ampere / Ada / Blackwell GSP-RM R570.144 (3 archs; gsp-570.144.bin is shared by all 3!)
    ("nvidia/ga102/gsp/booter_load-570.144.bin", "LICENCE.nvidia", "nvidia", ["Ampere"], "nv-booter-load"),
    ("nvidia/ga102/gsp/bootloader-570.144.bin",  "LICENCE.nvidia", "nvidia", ["Ampere"], "nv-bootloader"),
    ("nvidia/ad102/gsp/booter_load-570.144.bin", "LICENCE.nvidia", "nvidia", ["Ada"],    "nv-booter-load"),
    ("nvidia/ad102/gsp/bootloader-570.144.bin",  "LICENCE.nvidia", "nvidia", ["Ada"],    "nv-bootloader"),
    ("nvidia/gb202/gsp/fmc-570.144.bin",         "LICENCE.nvidia", "nvidia", ["Blackwell"], "nv-booter-load"),
    ("nvidia/gb202/gsp/bootloader-570.144.bin",  "LICENCE.nvidia", "nvidia", ["Blackwell"], "nv-bootloader"),
    ("nvidia/ga102/gsp/gsp-570.144.bin",         "LICENCE.nvidia", "nvidia", ["Ampere", "Ada", "Blackwell"], "nv-gsp"),
]


def fetch_file(rel_path: str) -> tuple[str, int, str]:
    dst = os.path.join(OUT_DIR, rel_path.replace("/", os.sep))
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    url = f"{BASE_URL}/{rel_path}"
    if not os.path.exists(dst) or os.path.getsize(dst) == 0:
        r = subprocess.run(
            ["curl.exe", "-fsSL", "--retry", "3", "--max-time", "120", url, "-o", dst],
            capture_output=True, text=True,
        )
        if r.returncode != 0:
            raise RuntimeError(f"Failed to download {url}: {r.stderr.strip()}")
    with open(dst, "rb") as f:
        data = f.read()
    # Guard against accidental HTML error pages
    if data[:15].lower().startswith(b"<!doctype html") or data[:6].lower().startswith(b"<html"):
        os.remove(dst)
        raise RuntimeError(f"Downloaded HTML instead of binary for {url}")
    return dst, len(data), hashlib.sha256(data).hexdigest()


def main() -> int:
    os.makedirs(OUT_DIR, exist_ok=True)
    manifest = {
        "upstream_repo": "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git",
        "licenses": {},
        "files": [],
    }
    for lic in LICENSES:
        dst, sz, sha = fetch_file(lic)
        manifest["licenses"][lic] = {"url": f"{BASE_URL}/{lic}", "bytes": sz, "sha256": sha}
        print(f"[LIC] {lic:16s} {sz:8d} B  sha256={sha[:16]}...")

    total_bytes = 0
    for rel, lic, vendor, archs, kind in FIRMWARE_LIST:
        dst, sz, sha = fetch_file(rel)
        total_bytes += sz
        manifest["files"].append({
            "path": rel,
            "url": f"{BASE_URL}/{rel}",
            "license": lic,
            "vendor": vendor,
            "archs": archs,
            "kind": kind,
            "bytes": sz,
            "sha256": sha,
        })
        print(f"[FW ] {rel:42s} {sz:10d} B  sha256={sha[:16]}... ({','.join(archs)})")

    manifest["total_files"] = len(manifest["files"])
    manifest["total_bytes"] = total_bytes
    mpath = os.path.join(OUT_DIR, "MANIFEST.json")
    with open(mpath, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
    print(f"\nDONE: {len(manifest['files'])} official signed blobs fetched ({total_bytes:,} bytes total) -> {mpath}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
