#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Validate six firmware media receipts, or refresh them serially with --run."""
import argparse
from collections import Counter
import hashlib
import json
import struct
import subprocess
import sys

from gpufw_media_evidence import BUNDLES, FW, HERE, REL, ROOT, digest, polaris_bundle, snapshot

SUITES = (
    ("test_bios_gpufw_qemu.py", "verified-bios-gpufw-qemu.json"),
    ("test_uefi_and_combined_gpufw_qemu.py", "verified-uefi-combined-gpufw-qemu.json"),
    ("test_p46_all35_media_bios_uefi.py", "verified-p46-all35-media.json"),
    ("test_universal_gpufw_media_qemu.py", "verified-universal-gpufw-media-qemu.json"),
    ("test_p48_bios_ahci_nvme_esp_qemu.py", "verified-p48-bios-ahci-nvme-esp.json"),
    ("test_p49_bios_usb_esp_qemu.py", "verified-p49-bios-usb-esp.json"),
)
WIDTHS = ("ia32", "x64")
BOOTS = ("bios", "uefi")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def expected_cases(n):
    def all_boots(label):
        return [(fw, w, label) for fw in BOOTS for w in WIDTHS]

    def bios(labels):
        return [("bios", "ia32" if name.endswith("_ia32") else "x64", name.removesuffix("_ia32"))
                for name in labels.split()]

    polaris = [(w, case) for w in WIDTHS for case in ("valid", "missing", "corrupt", "oversized", "truncated")]
    return [
        [("bios", *pair) for pair in polaris],
        [("uefi", *pair) for pair in polaris] + [(fw, "x64", "combined_disk_valid") for fw in BOOTS],
        all_boots("default_all35_disk") + bios("bios_ata_esp_valid bios_ata_esp_1bit_tamper"),
        all_boots(f"universal_{n}entry_valid") +
        [(fw, "x64", f"universal_{n}entry_1bit_tamper") for fw in BOOTS] +
        [("uefi", "x64", "uefi_nvidia_turing_28mib_valid")],
        bios("ahci_skip_dummy_and_load_valid ahci_valid_ia32 ahci_1bit_tamper "
             "nvme_valid nvme_1bit_tamper ahci_ram_limit_skip_28mib"),
        bios("usb_xhci_skip_dummy_and_load_valid usb_xhci_valid_ia32 usb_ehci_valid "
             "usb_xhci_1bit_tamper usb_xhci_ram_limit_skip_28mib"),
    ]


def cases_match(rows, expected):
    got = [(x.get("firmware", "bios"), x["arch"], x["case"]) for x in rows]
    require(Counter(got) == Counter(expected), f"unexpected coverage {got}")
    require(all(x["passed"] is True and x["elapsed_s"] > 0 for x in rows), "case did not pass")


def verify(index, receipt, current, expected, n):
    require(receipt.get("inputs_sha256") == current, "stale or absent input fingerprints")
    rows = receipt["qemu" if index == 2 else "cases"]
    cases_match(rows, expected)
    controls = [(BOOTS[index], w, "polaris_wildcard") for w in WIDTHS] if index < 2 else []
    cases_match(receipt.get("controls", []), controls)
    for fw, w in {(fw, w) for fw, w, _ in expected}:
        stem = f"bios_{w}" if fw == "bios" else f"boot{w}"
        binary = REL / (f"bios-{w}.pe" if fw == "bios" else f"boot{w}.efi")
        require(receipt[stem + "_sha256"] == digest(binary), f"stale {binary.name}")
    if index < 2:
        pak = polaris_bundle()
        require(receipt["valid_gpufw_pak_sha256"] == hashlib.sha256(pak).hexdigest(),
                "unexpected Polaris bundle")
    if index == 2:
        for w in WIDTHS:
            log = receipt["hosted_esp"][w]
            devices = [line for line in log if "1-bit tamper rejected" in line]
            require(len(set(devices)) == 18 and len(devices) == 18, f"incomplete ESP devices {w}")
            require(any("PASS ESP negative RAM limits" in line for line in log), f"missing RAM test {w}")
            require(log[-1] == "ALL HOSTED ESP FAT32 PER-DEVICE GPUFW TESTS PASSED!", f"ESP failed {w}")
    if index == 3:
        require(receipt["universal_entry_count"] == n, "stale universal count")
        require(receipt["universal_pak_sha256"] == digest(FW / BUNDLES[0]), "stale universal package")
        require(receipt["turing_pak_sha256"] == digest(FW / "NV_TUR.PAK"), "stale Turing package")
    return len(rows), len(controls)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", action="store_true", help="rebuild all six receipts sequentially")
    args = parser.parse_args()
    with (FW / BUNDLES[0]).open("rb") as f:
        n = struct.unpack("<IIII", f.read(16))[3]
    required = expected_cases(n)
    if args.run:
        for test, _ in SUITES:
            subprocess.run([sys.executable, "-B", HERE / test], cwd=ROOT, check=True)
    total = controls = 0
    for i, (test, name) in enumerate(SUITES):
        receipt = json.loads((HERE / name).read_text(encoding="utf-8"))
        try:
            count, extra = verify(i, receipt, snapshot(HERE / test), required[i], n)
        except (ValueError, KeyError) as e:
            raise SystemExit(f"{name}: {e}. Re-run {test}.") from e
        total += count
        controls += extra
        print(f"PASS {test}: {count} original + {extra} controls")
    require((total, controls) == (46, 4), "incomplete coverage")
    print("PASS 46 original QEMU cases + 4 Polaris controls and hosted ESP on IA-32/x64")


if __name__ == "__main__":
    main()
