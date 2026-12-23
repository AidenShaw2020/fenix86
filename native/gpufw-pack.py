#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Pack and verify Fenix86 GPUFW.PAK boot-media firmware bundles (single-GPU & multi-arch).

Matches native/gpu_universal/gpu_fw_loader.h/c (BareGpuFwBundleHeader v1,
BareGpuFwBundleEntry with target_arch + FIPS 180-4 SHA-256 per entry) and pre-validates
vendor container headers:
  - AMD linux-firmware common_firmware_header v1/v2 + IEEE 802.3 CRC32
  - NVIDIA NVFW_BIN_HDR (0x10DE) for booter_load / bootloader
  - NVIDIA ELF64 RISC-V (EM_RISCV 0xF3) container for gsp-*.bin
  - NVIDIA ELF32 LE container for Blackwell gb202/gsp/fmc-*.bin
  - Intel GuC uc_css_header (module_type=6, vendor=0x8086, RSA-2048 0xA1 / RSA-3072 0xE1)

Usage examples:
  # Build universal BIOS+UEFI multi-arch bundle:
  python native/gpufw-pack.py --profile bios-universal --out GPUFW.PAK

  # Build UEFI NVIDIA Ampere/Ada/Blackwell or Turing bundle:
  python native/gpufw-pack.py --profile uefi-nvidia-turing --out GPUFW.PAK
  python native/gpufw-pack.py --profile uefi-nvidia-ampere --out GPUFW.PAK

  # Verify any GPUFW.PAK:
  python native/gpufw-pack.py --verify GPUFW.PAK
"""

import argparse
import hashlib
import json
import os
import struct
import sys
import zlib

BUNDLE_MAGIC = 0x46555047  # "GPUF"
BUNDLE_VERSION = 1
BUNDLE_MAX_ENTRIES = 512
BUNDLE_MAX_BYTES = 64 * 1024 * 1024
BIOS_MAX_BYTES = 16 * 1024 * 1024

KIND_MAP = {
    "amd-pfp": 1,
    "amd-me": 2,
    "amd-ce": 3,
    "amd-sdma": 4,
    "amd-psp-sos": 5,
    "amd-mes": 6,
    "nv-booter-load": 7,
    "nv-bootloader": 8,
    "nv-gsp": 9,
    "intel-guc": 10,
    "nv-fecs-bl": 11,
    "nv-fecs-inst": 12,
    "nv-fecs-data": 13,
    "nv-fecs-sig": 14,
    "nv-gpccs-bl": 15,
    "nv-gpccs-inst": 16,
    "nv-gpccs-data": 17,
    "nv-gpccs-sig": 18,
    "nv-grctx-csdata": 19,
    "nv-acr-bl": 20,
    "nv-acr-load": 21,
    "nv-sec2-desc": 22,
    "nv-sec2-image": 23,
    "nv-sec2-sig": 24,
    "nv-acr-unload-bl": 25,
    "nv-acr-unload": 26,
    "amd-rlc": 27,
    "amd-imu": 28,
    "nv-gr-nonctx": 29,
    "nv-gr-ctx": 30,
    "nv-gr-bundle-init": 31,
    "nv-gr-method-init": 32,
}
KIND_NAMES = {v: k for k, v in KIND_MAP.items()}

# Matches BareGpuArch enum in native/gpu_universal/gpu_arch.h
ARCH_MAP = {
    "any": 0,
    "Tesla": 1, "Fermi": 2, "Kepler": 3, "Maxwell": 4, "Pascal": 5,
    "Volta": 6, "Turing": 7, "Ampere": 8, "Ada": 9, "Blackwell": 10,
    "TeraScale 1": 11, "TeraScale 2": 12, "TeraScale 3": 13,
    "GCN 1": 14, "GCN 2": 15, "GCN 3": 16, "Polaris": 17, "Vega": 18,
    "RDNA 1": 19, "RDNA 2": 20, "RDNA 3": 21, "RDNA 4": 22,
    "Gen 4.5": 23, "Gen 5": 24, "Gen 6": 25, "Gen 7": 26, "Gen 7.5": 27,
    "Gen 8": 28, "Gen 9": 29, "Gen 9.5": 30, "Gen 11": 31,
    "Xe-LP": 32, "Xe-HPG/LPG": 33, "Xe2": 34, "Xe3": 35,
}
ARCH_NAMES = {v: k for k, v in ARCH_MAP.items()}

# Matches BareGpuFwChip enum in native/gpu_universal/gpu_arch.h (1:1)
CHIP_MAP = {
    "NONE": 0,
    "NV_G80": 1, "NV_TESLA_OTHER": 2, "NV_FERMI": 3, "NV_KEPLER": 4,
    "NV_GM107": 5, "NV_GM200": 6, "NV_GM206": 7,
    "NV_GP100": 8, "NV_GP102": 9, "NV_GP104": 10, "NV_GP106": 11, "NV_GP107": 12, "NV_GP108": 13,
    "NV_GV100": 14,
    "NV_TU10X": 15, "NV_TU11X": 16,
    "NV_GA100": 17, "NV_GA10X": 18,
    "NV_AD10X": 19,
    "NV_GB10X": 20, "NV_GB20X": 21,
    "AMD_TERASCALE": 22,
    "AMD_TAHITI": 23, "AMD_PITCAIRN": 24, "AMD_VERDE": 25, "AMD_OLAND": 26, "AMD_HAINAN": 27,
    "AMD_BONAIRE": 28, "AMD_HAWAII": 29, "AMD_KABINI": 30, "AMD_KAVERI": 31, "AMD_MULLINS": 32,
    "AMD_TONGA": 33, "AMD_FIJI": 34, "AMD_TOPAZ": 35, "AMD_CARRIZO": 36, "AMD_STONEY": 37,
    "AMD_POLARIS10": 38, "AMD_POLARIS11": 39, "AMD_POLARIS12": 40, "AMD_VEGAM": 41,
    "AMD_VEGA10": 42, "AMD_VEGA12": 43, "AMD_VEGA20": 44, "AMD_RAVEN": 45, "AMD_RENOIR": 46,
    "AMD_NAVI10": 47, "AMD_NAVI12": 48, "AMD_NAVI14": 49,
    "AMD_SIENNA_CICHLID": 50, "AMD_NAVY_FLOUNDER": 51, "AMD_DIMGREY_CAVEFISH": 52,
    "AMD_BEIGE_GOBY": 53, "AMD_VANGOGH": 54, "AMD_YELLOW_CARP": 55, "AMD_CYAN_SKILLFISH": 56,
    "AMD_GC_10_3_6": 57, "AMD_GC_10_3_7": 58,
    "AMD_GC_11_0_0": 59, "AMD_GC_11_0_1": 60, "AMD_GC_11_0_2": 61, "AMD_GC_11_0_3": 62,
    "AMD_GC_11_0_4": 63, "AMD_GC_11_5_0": 64, "AMD_GC_11_5_1": 65, "AMD_GC_11_5_2": 66,
    "AMD_GC_12_0_0": 67, "AMD_GC_12_0_1": 68,
    "INTEL_LEGACY": 69,
    "INTEL_TGL": 70, "INTEL_DG1": 71, "INTEL_ADLP": 72,
    "INTEL_DG2": 73, "INTEL_MTL": 74,
    "INTEL_LNL": 75, "INTEL_BMG": 76,
    "INTEL_PTL": 77, "INTEL_NVL": 78,
    "NV_GK110": 79, "NV_GK208": 80,
    "NV_GF104": 81, "NV_GF108": 82, "NV_GF117": 83, "NV_GF119": 84,
    "AMD_RV770": 85, "AMD_RV730": 86, "AMD_RV710": 87,
    "AMD_CYPRESS": 88, "AMD_JUNIPER": 89, "AMD_REDWOOD": 90, "AMD_CEDAR": 91,
    "AMD_PALM": 92, "AMD_SUMO": 93, "AMD_SUMO2": 94,
    "AMD_BARTS": 95, "AMD_TURKS": 96, "AMD_CAICOS": 97, "AMD_CAYMAN": 98, "AMD_ARUBA": 99,
    "AMD_R600": 100, "AMD_RV610": 101, "AMD_RV620": 102, "AMD_RV630": 103,
    "AMD_RV635": 104, "AMD_RV670": 105, "AMD_RS780": 106,
}
CHIP_NAMES = {v: k for k, v in CHIP_MAP.items()}

# Map chip -> primary BareGpuArch (for multi-chip items in MANIFEST.json)
CHIP_ARCH = {
    "NV_FERMI": "Fermi", "NV_GF104": "Fermi", "NV_GF108": "Fermi", "NV_GF117": "Fermi", "NV_GF119": "Fermi",
    "NV_KEPLER": "Kepler", "NV_GK110": "Kepler", "NV_GK208": "Kepler", "NV_GM107": "Maxwell",
    "AMD_RV770": "TeraScale 1", "AMD_RV730": "TeraScale 1", "AMD_RV710": "TeraScale 1",
    "AMD_R600": "TeraScale 1", "AMD_RV610": "TeraScale 1", "AMD_RV620": "TeraScale 1",
    "AMD_RV630": "TeraScale 1", "AMD_RV635": "TeraScale 1", "AMD_RV670": "TeraScale 1", "AMD_RS780": "TeraScale 1",
    "AMD_CYPRESS": "TeraScale 2", "AMD_JUNIPER": "TeraScale 2", "AMD_REDWOOD": "TeraScale 2",
    "AMD_CEDAR": "TeraScale 2", "AMD_PALM": "TeraScale 2", "AMD_SUMO": "TeraScale 2", "AMD_SUMO2": "TeraScale 2",
    "AMD_BARTS": "TeraScale 3", "AMD_TURKS": "TeraScale 3", "AMD_CAICOS": "TeraScale 3",
    "AMD_CAYMAN": "TeraScale 3", "AMD_ARUBA": "TeraScale 3",
    "NV_GM200": "Maxwell", "NV_GM206": "Maxwell",
    "NV_GP100": "Pascal", "NV_GP102": "Pascal", "NV_GP104": "Pascal",
    "NV_GP106": "Pascal", "NV_GP107": "Pascal", "NV_GP108": "Pascal",
    "NV_GV100": "Volta",
    "NV_TU10X": "Turing", "NV_TU11X": "Turing",
    "NV_GA100": "Ampere", "NV_GA10X": "Ampere",
    "NV_AD10X": "Ada", "NV_GB10X": "Blackwell", "NV_GB20X": "Blackwell",
}


def encode_target(arch_id: int, chip_id: int = 0) -> int:
    return (arch_id & 0xFFFF) | ((chip_id & 0xFFFF) << 16)


def validate_vendor_blob(kind_id: int, data: bytes, label: str) -> None:
    size = len(data)
    if 1 <= kind_id <= 6:  # AMD common_firmware_header v1/v2 or raw BE32 TeraScale 1-3 PFP/ME
        if size < 64:
            raise ValueError(f"{label}: AMD firmware too small ({size} bytes)")
        hdr_total, hdr_size, hdr_ver, ip_ver, uc_ver, uc_bytes, uc_off, exp_crc = (
            struct.unpack_from("<8I", data, 0)
        )
        if hdr_total != size:
            if (kind_id == 1 and size in (2304, 3392, 4480, 8704)) or (kind_id == 2 and size in (5440, 5504, 8704, 21504)):
                return
            raise ValueError(f"{label}: invalid AMD header sizes (hdr_total={hdr_total}, size={size})")
        if hdr_size < 32 or hdr_size > uc_off:
            raise ValueError(f"{label}: invalid AMD header sizes (hdr_total={hdr_total}, size={size})")
        if (hdr_ver & 0xFFFF) not in (1, 2):
            raise ValueError(f"{label}: unsupported AMD header version 0x{hdr_ver:x}")
        if uc_off < 0x100 or (uc_off & 3) or uc_bytes == 0 or (uc_bytes & 3):
            raise ValueError(f"{label}: invalid AMD ucode offset/bytes ({uc_off}/{uc_bytes})")
        if uc_off + uc_bytes != size:
            raise ValueError(f"{label}: AMD ucode bounds mismatch ({uc_off}+{uc_bytes} != {size})")
        actual_crc = zlib.crc32(data[32:]) & 0xFFFFFFFF
        if actual_crc != exp_crc:
            raise ValueError(f"{label}: AMD CRC32 mismatch (actual=0x{actual_crc:08x}, expected=0x{exp_crc:08x})")
    elif kind_id in (7, 8):  # NVIDIA NVFW_BIN_HDR or Blackwell ELF32 FMC
        if kind_id == 7 and size >= 52 and data[:4] == b"\x7fELF":
            ei_class, ei_data = data[4], data[5]
            e_shoff = struct.unpack_from("<I", data, 32)[0]
            e_shentsize, e_shnum = struct.unpack_from("<HH", data, 46)
            if ei_class != 1 or ei_data != 1 or e_shnum == 0 or e_shentsize < 40 or e_shoff + e_shnum * e_shentsize > size:
                raise ValueError(f"{label}: invalid NVIDIA Blackwell ELF32 FMC container")
            return
        if size < 24:
            raise ValueError(f"{label}: NVIDIA NVFW blob too small ({size} bytes)")
        magic, ver, bin_size, hdr_off, data_off, data_size = struct.unpack_from("<6I", data, 0)
        if magic != 0x000010DE or ver != 1:
            raise ValueError(f"{label}: invalid NVIDIA NVFW_BIN_HDR magic=0x{magic:08x} ver={ver}")
        if hdr_off < 24 or hdr_off >= data_off or data_size == 0 or (data_size & 3):
            raise ValueError(f"{label}: invalid NVIDIA NVFW_BIN_HDR offsets")
        if data_off + data_size != size or bin_size < data_size or bin_size > size + 256:
            raise ValueError(f"{label}: NVIDIA NVFW_BIN_HDR bounds mismatch")
    elif kind_id == 9:  # NVIDIA GSP (ELF64 RISC-V or NVFW_BIN_HDR)
        if size >= 64 and data[:4] == b"\x7fELF":
            ei_class, ei_data = data[4], data[5]
            _, e_machine = struct.unpack_from("<HH", data, 16)
            e_shoff = struct.unpack_from("<Q", data, 40)[0]
            e_shentsize, e_shnum = struct.unpack_from("<HH", data, 58)
            if ei_class != 2 or ei_data != 1 or e_machine != 0xF3:
                raise ValueError(
                    f"{label}: NVIDIA GSP ELF must be ELF64 LE EM_RISCV (got class={ei_class} data={ei_data} mach=0x{e_machine:x})"
                )
            if e_shnum == 0 or e_shentsize < 64 or e_shoff + e_shnum * e_shentsize > size:
                raise ValueError(f"{label}: NVIDIA GSP ELF section table out of bounds")
        elif size >= 24 and struct.unpack_from("<I", data, 0)[0] == 0x000010DE:
            validate_vendor_blob(7, data, label)
        else:
            raise ValueError(f"{label}: NVIDIA GSP blob is neither ELF64 RISC-V nor NVFW_BIN_HDR")
    elif kind_id == 10:  # Intel GuC CSS header (intel_uc_fw_abi.h)
        if size < 644:
            raise ValueError(f"{label}: Intel GuC firmware too small ({size} bytes)")
        mod_type, hdr_dw, hdr_ver, mod_id, vendor = struct.unpack_from("<5I", data, 0)
        size_dw, key_dw, mod_dw, exp_dw = struct.unpack_from("<4I", data, 0x18)
        if mod_type != 6 or vendor != 0x8086 or mod_id > 1 or (hdr_ver >> 16) == 0:
            raise ValueError(
                f"{label}: invalid Intel GuC CSS header (type={mod_type} vendor=0x{vendor:x} mid={mod_id})"
            )
        if not ((hdr_dw == 0xA1 and key_dw == 64 and mod_dw == 64) or
                (hdr_dw == 0xE1 and key_dw == 96 and mod_dw == 96)):
            raise ValueError(f"{label}: unsupported Intel GuC RSA header (hdr_dw=0x{hdr_dw:x} key_dw={key_dw})")
        if exp_dw != 1 or (size_dw - key_dw - exp_dw) * 4 != size:
            raise ValueError(f"{label}: Intel GuC CSS size mismatch (size_dw={size_dw} file={size})")
    elif 29 <= kind_id <= 32:
        if size != (2496, 6000, 7680, 12288)[kind_id - 29]:
            raise ValueError(f"{label}: invalid GP107 GR table size {size}")
    elif kind_id in (11, 15):
        if size < 256 or size > 4096 or (size & 3):
            raise ValueError(f"{label}: invalid NVIDIA FECS/GPCCS BL size {size}")
    elif kind_id in (12, 16):
        if size < 1024 or size > 131072:
            raise ValueError(f"{label}: invalid NVIDIA FECS/GPCCS INST size {size}")
    elif kind_id == 13:
        if size < 256 or size > 65536 or (size & 3):
            raise ValueError(f"{label}: invalid NVIDIA FECS DATA size {size}")
    elif kind_id == 17:
        if size < 64 or size > 65536 or (size & 3):
            raise ValueError(f"{label}: invalid NVIDIA GPCCS DATA size {size}")
    elif kind_id in (14, 18, 24):
        if size not in (76, 192):
            raise ValueError(f"{label}: invalid NVIDIA FECS/GPCCS/SEC2 SIG size {size} (expected 76 or 192)")
    elif kind_id == 22:
        if size < 132 or size > 4096 or struct.unpack_from("<I", data, 0)[0] != size:
            raise ValueError(f"{label}: invalid NVIDIA SEC2 LS desc size {size}")
    elif kind_id == 23:
        if size < 1024 or size > 262144 or (size & 3):
            raise ValueError(f"{label}: invalid NVIDIA SEC2 LS image size {size}")
    elif kind_id == 19:
        if size < 28 or size > 65536 or (size & 3):
            raise ValueError(f"{label}: invalid NVIDIA GRCTX CSDATA size {size}")
        magic, ver, c0, c1, c2, c3, c4 = struct.unpack_from("<7I", data, 0)
        if magic != 0x54445343 or ver != 1 or 28 + 4 * (c0 + c1 + c2 + c3 + c4) != size:
            raise ValueError(f"{label}: invalid NVIDIA GRCTX CSDATA header")
    elif kind_id in (20, 21, 25, 26):
        if size < 64:
            raise ValueError(f"{label}: invalid NVIDIA ACR blob size {size}")
        magic, ver, _, hdr_off, data_off, data_sz = struct.unpack_from("<6I", data, 0)
        if magic not in (0x000010DE, 0x3B1D14F0) or ver != 1 or hdr_off < 24 or hdr_off >= data_off or data_off + data_sz != size:
            raise ValueError(f"{label}: invalid NVIDIA ACR header (magic=0x{magic:08x} ver={ver})")
    elif kind_id == 27:  # AMD RLC v2.2/v2.3 (rlc_firmware_header_v2_2 / v2_3)
        if size < 256:
            raise ValueError(f"{label}: AMD RLC firmware too small ({size} bytes)")
        hdr_total, hdr_size, hdr_ver, ip_ver, _, uc_bytes, uc_off, _ = struct.unpack_from("<8I", data, 0)
        maj, mn = hdr_ver & 0xFFFF, hdr_ver >> 16
        min_hsz = 204 if mn >= 3 else 172
        if hdr_total != size or maj != 2 or mn not in (2, 3) or hdr_size < min_hsz or hdr_size > uc_off:
            raise ValueError(f"{label}: invalid AMD RLC v{maj}.{mn} header (total={hdr_total} hsz={hdr_size} uoff={uc_off})")
        if uc_off < 0x100 or (uc_off & 3) or uc_bytes == 0 or (uc_bytes & 3) or uc_off + uc_bytes > size:
            raise ValueError(f"{label}: invalid AMD RLC_G span ({uc_off}+{uc_bytes} > {size})")
        spans = [(uc_off, uc_bytes)]
        offs = [(0x74, 0x78), (0x84, 0x88), (0x94, 0x98), (0x9C, 0xA0), (0xA4, 0xA8)]
        if mn >= 3:
            offs.extend([(0xB4, 0xB8), (0xC4, 0xC8)])
        for sz_o, off_o in offs:
            s_sz, s_off = struct.unpack_from("<2I", data, sz_o)
            if s_sz == 0:
                continue
            if (s_sz & 3) or (s_off & 3) or s_off < uc_off or s_off + s_sz > size:
                raise ValueError(f"{label}: invalid AMD RLC sub-slice at hdr+0x{sz_o:x} ({s_off}+{s_sz} > {size})")
            spans.append((s_off, s_sz))
        spans.sort()
        for a, b in zip(spans, spans[1:]):
            if a[0] + a[1] > b[0]:
                raise ValueError(f"{label}: overlapping AMD RLC sub-slices ({a} vs {b})")
        if spans[-1][0] + spans[-1][1] != size:
            raise ValueError(f"{label}: AMD RLC sub-slices do not match exact size ({spans[-1][0]+spans[-1][1]} != {size})")
    elif kind_id == 28:  # AMD IMU v1.0 (imu_firmware_header_v1_0)
        if size < 256:
            raise ValueError(f"{label}: AMD IMU firmware too small ({size} bytes)")
        hdr_total, hdr_size, hdr_ver, _, _, uc_bytes, uc_off, exp_crc = struct.unpack_from("<8I", data, 0)
        maj, mn = hdr_ver & 0xFFFF, hdr_ver >> 16
        if hdr_total != size or maj != 1 or mn != 0 or hdr_size < 48 or hdr_size > uc_off:
            raise ValueError(f"{label}: invalid AMD IMU header (total={hdr_total} v={maj}.{mn} hsz={hdr_size})")
        if uc_off < 0x100 or (uc_off & 3) or uc_bytes == 0 or (uc_bytes & 3) or uc_off + uc_bytes != size:
            raise ValueError(f"{label}: invalid AMD IMU ucode bounds ({uc_off}+{uc_bytes} != {size})")
        iram_sz, iram_off, dram_sz, dram_off = struct.unpack_from("<4I", data, 32)
        if (iram_sz == 0 or dram_sz == 0 or (iram_sz & 3) or (dram_sz & 3) or
            iram_off != 0 or dram_off != iram_sz or iram_sz + dram_sz != uc_bytes):
            raise ValueError(f"{label}: invalid AMD IMU IRAM/DRAM spans ({iram_sz}@{iram_off}, {dram_sz}@{dram_off})")
        actual_crc = zlib.crc32(data[32:]) & 0xFFFFFFFF
        if actual_crc != exp_crc:
            raise ValueError(f"{label}: AMD IMU CRC32 mismatch (actual=0x{actual_crc:08x}, expected=0x{exp_crc:08x})")
    else:
        raise ValueError(f"{label}: unknown firmware kind {kind_id}")


def pack_bundle(entries: list[tuple[int, int, bytes, str]], out_path: str) -> None:
    if not entries or len(entries) > BUNDLE_MAX_ENTRIES:
        raise ValueError(f"Entry count must be 1..{BUNDLE_MAX_ENTRIES} (got {len(entries)})")

    for kind_id, _, data, label in entries:
        validate_vendor_blob(kind_id, data, label)

    hdr_bytes = 16 + len(entries) * 48
    align = 256
    pad0 = (align - (hdr_bytes % align)) % align
    offset = hdr_bytes + pad0
    entry_records = []
    payload_chunks = [b"\x00" * pad0] if pad0 else []
    # Deduplicate byte-identical upstream payloads (e.g. pitcairn==tahiti, hawaii_sdma==bonaire_sdma)
    # and 256-byte-align every payload start + zero-pad tail for direct Falcon DMA safety!
    dedup_offsets: dict[bytes, int] = {}

    for kind_id, target_arch, data, _ in entries:
        digest = hashlib.sha256(data).digest()
        if digest in dedup_offsets:
            blob_off = dedup_offsets[digest]
        else:
            blob_off = offset
            dedup_offsets[digest] = blob_off
            tail_pad = (align - (len(data) % align)) % align
            payload_chunks.append(data)
            if tail_pad:
                payload_chunks.append(b"\x00" * tail_pad)
            offset += len(data) + tail_pad
        entry_records.append(struct.pack("<IIII32s", kind_id, blob_off, len(data), target_arch, digest))

    total_bytes = offset
    if total_bytes > BUNDLE_MAX_BYTES:
        raise ValueError(f"GPUFW.PAK size {total_bytes} exceeds UEFI limit {BUNDLE_MAX_BYTES}")

    header = struct.pack("<IIII", BUNDLE_MAGIC, BUNDLE_VERSION, total_bytes, len(entries))
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(header)
        for rec in entry_records:
            f.write(rec)
        for chunk in payload_chunks:
            f.write(chunk)

    mode_note = "BIOS+UEFI compatible" if total_bytes <= BIOS_MAX_BYTES else "UEFI-only (>16 MiB BIOS cap)"
    print(f"Wrote {out_path}: {total_bytes} bytes, {len(entries)} entries ({mode_note})")


def verify_bundle(path: str) -> None:
    with open(path, "rb") as f:
        blob = f.read()
    if len(blob) < 16:
        raise ValueError(f"{path}: truncated header ({len(blob)} bytes)")
    magic, ver, total_bytes, count = struct.unpack_from("<IIII", blob, 0)
    if magic != BUNDLE_MAGIC or ver != BUNDLE_VERSION:
        raise ValueError(f"{path}: bad magic/version (0x{magic:08x}/v{ver})")
    if total_bytes != len(blob) or count == 0 or count > BUNDLE_MAX_ENTRIES:
        raise ValueError(f"{path}: bad total_bytes={total_bytes} (file={len(blob)}) or count={count}")
    for i in range(count):
        kind_id, offset, size, target_arch, sha = struct.unpack_from("<IIII32s", blob, 16 + i * 48)
        if offset + size > total_bytes:
            raise ValueError(f"{path}: entry {i} invalid bounds")
        data = blob[offset : offset + size]
        actual_sha = hashlib.sha256(data).digest()
        if actual_sha != sha:
            raise ValueError(f"{path}: entry {i} ({KIND_NAMES.get(kind_id, kind_id)}) SHA-256 mismatch")
        validate_vendor_blob(kind_id, data, f"{path}[{i}:{KIND_NAMES.get(kind_id, kind_id)}]")
        aname = ARCH_NAMES.get(target_arch & 0xFFFF, f"arch#{target_arch & 0xFFFF}")
        cid = (target_arch >> 16) & 0xFFFF
        cname = CHIP_NAMES.get(cid, f"chip#{cid}") if cid else "*"
        print(f"  [{i:3d}] {KIND_NAMES.get(kind_id, kind_id):14s} arch={aname:11s} chip={cname:18s} offset=0x{offset:08x} size={size:10d} sha256={sha.hex()[:16]}... OK")
    mode_note = "BIOS+UEFI compatible" if total_bytes <= BIOS_MAX_BYTES else "UEFI-only (>16 MiB BIOS cap)"
    print(f"VERIFIED {path}: {total_bytes} bytes, {count} entries ({mode_note})")


def build_profile_entries(profile: str, upstream_dir: str) -> list[tuple[int, int, bytes, str]]:
    manifest_path = os.path.join(upstream_dir, "MANIFEST.json")
    with open(manifest_path, "r", encoding="utf-8") as f:
        manifest = json.load(f)

    entries: list[tuple[int, int, bytes, str]] = []
    if profile == "bios-universal":
        # Chip-exact BIOS+UEFI root bundle (<= 16 MiB):
        #   ALL Intel Xe-LP..Xe3 GuC (9/9 chips: TGL/DG1/ADLP/DG2/MTL/LNL/BMG/PTL/NVL)
        #   ALL AMD GCN 1..3, Polaris, Vega (24/24 chips)
        #   ALL NVIDIA Maxwell/Pascal/Volta signed FECS (9/9 chips: GM200/206, GP100/102/104/106/107/108, GV100)
        # (AMD RDNA 1..2 live in GPUFW/AMD_R12.PAK and RDNA 3..4 live in GPUFW/AMD_R34.PAK â€” each <= 16 MiB!)
        polaris_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../work/radeon-polaris-sdma-probe/polaris10-firmware")
        polaris_chips = {
            "polaris10_pfp.bin":  ("amd-pfp",  ["AMD_POLARIS10"]),
            "polaris10_me.bin":   ("amd-me",   ["AMD_POLARIS10"]),
            "polaris10_ce.bin":   ("amd-ce",   ["AMD_POLARIS10", "AMD_POLARIS11"]),
            "polaris10_sdma.bin": ("amd-sdma", ["AMD_POLARIS10", "AMD_POLARIS11", "AMD_POLARIS12"]),
        }
        for fname, (kind_name, clist) in polaris_chips.items():
            p = os.path.join(polaris_dir, fname)
            with open(p, "rb") as f:
                blob = f.read()
            for cname in clist:
                entries.append((KIND_MAP[kind_name], encode_target(ARCH_MAP["Polaris"], CHIP_MAP[cname]), blob, p))
        for item in manifest["files"]:
            if item["kind"] not in KIND_MAP:
                continue
            is_intel = (item["vendor"] == "intel")
            is_amd_gcn_vega = (item["vendor"] == "amd" and set(item["archs"]).issubset({"TeraScale 1", "TeraScale 2", "TeraScale 3", "GCN 1", "GCN 2", "GCN 3", "Polaris", "Vega"}))
            is_nv_fecs = (item["vendor"] == "nvidia" and (
                item["kind"].startswith("nv-fecs-") or
                item["kind"].startswith("nv-gpccs-") or
                item["kind"].startswith("nv-acr-") or
                item["kind"].startswith("nv-sec2-") or
                item["kind"].startswith("nv-gr-") or
                item["kind"] == "nv-grctx-csdata"
            ))
            if not (is_intel or is_amd_gcn_vega or is_nv_fecs):
                continue
            p = os.path.join(upstream_dir, item["path"].replace("/", os.sep))
            with open(p, "rb") as f:
                blob = f.read()
            if hashlib.sha256(blob).hexdigest() != item["sha256"]:
                raise ValueError(f"Manifest SHA-256 mismatch for {p}")
            chips = item.get("chips", [])
            if chips:
                for cname in chips:
                    arch_name = CHIP_ARCH.get(cname, item["archs"][0])
                    entries.append((KIND_MAP[item["kind"]], encode_target(ARCH_MAP[arch_name], CHIP_MAP[cname]), blob, p))
            else:
                for arch_name in item["archs"]:
                    entries.append((KIND_MAP[item["kind"]], encode_target(ARCH_MAP[arch_name], 0), blob, p))
        return entries

    if profile in ("amd-rdna12", "amd-rdna34"):
        want_archs = {"RDNA 1", "RDNA 2"} if profile == "amd-rdna12" else {"RDNA 3", "RDNA 4"}
        for item in manifest["files"]:
            if item["vendor"] == "amd" and item["kind"] in KIND_MAP and (set(item["archs"]) & want_archs):
                p = os.path.join(upstream_dir, item["path"].replace("/", os.sep))
                with open(p, "rb") as f:
                    blob = f.read()
                if hashlib.sha256(blob).hexdigest() != item["sha256"]:
                    raise ValueError(f"Manifest SHA-256 mismatch for {p}")
                for cname in item.get("chips", []):
                    arch_name = CHIP_ARCH.get(cname, item["archs"][0])
                    entries.append((KIND_MAP[item["kind"]], encode_target(ARCH_MAP[arch_name], CHIP_MAP[cname]), blob, p))
        return entries

    if profile == "uefi-nvidia-turing":
        # LibOS2 bundle (TU10x, TU11x, GA100): chip-exact booters + shared gsp-570.144.bin
        tdir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../work/turing-nvidia-copy-probe/firmware-570.144")
        with open(os.path.join(tdir, "booter_load-570.144.bin"), "rb") as f:
            entries.append((KIND_MAP["nv-booter-load"], encode_target(ARCH_MAP["Turing"], CHIP_MAP["NV_TU10X"]), f.read(), "tu102/booter_load"))
        with open(os.path.join(tdir, "bootloader-570.144.bin"), "rb") as f:
            bt_tu = f.read()
            # Proven byte-identical between tu102 and tu116 in linux-firmware
            entries.append((KIND_MAP["nv-bootloader"], encode_target(ARCH_MAP["Turing"], CHIP_MAP["NV_TU10X"]), bt_tu, "tu102/bootloader"))
            entries.append((KIND_MAP["nv-bootloader"], encode_target(ARCH_MAP["Turing"], CHIP_MAP["NV_TU11X"]), bt_tu, "tu116/bootloader"))
        with open(os.path.join(tdir, "gsp-570.144.bin"), "rb") as f:
            gsp_lib2 = f.read()
            entries.append((KIND_MAP["nv-gsp"], encode_target(0, 0), gsp_lib2, "tu102/gsp"))
        # Add chip-exact TU11x & GA100 booters from upstream manifest
        for item in manifest["files"]:
            if item["vendor"] == "nvidia" and set(item.get("chips", [])) & {"NV_TU11X", "NV_GA100"}:
                p = os.path.join(upstream_dir, item["path"].replace("/", os.sep))
                with open(p, "rb") as f:
                    blob = f.read()
                if hashlib.sha256(blob).hexdigest() != item["sha256"]:
                    raise ValueError(f"Manifest SHA-256 mismatch for {p}")
                for cname in item["chips"]:
                    arch_name = CHIP_ARCH[cname]
                    entries.append((KIND_MAP[item["kind"]], encode_target(ARCH_MAP[arch_name], CHIP_MAP[cname]), blob, p))
        return entries

    if profile == "uefi-nvidia-libos3":
        # Shared Ampere (GA102+) + Ada + Blackwell bundle (~61.18 MiB < 64 MiB limit!):
        # chip-exact booters (GA10X, AD10X, GB20X) + ONE shared ga102/gsp-570.144.bin (wildcard=0).
        for item in manifest["files"]:
            if item["vendor"] == "nvidia" and item["kind"] in ("nv-booter-load", "nv-bootloader", "nv-gsp"):
                chips = item.get("chips", [])
                if set(chips) & {"NV_TU11X", "NV_GA100"}:
                    continue
                p = os.path.join(upstream_dir, item["path"].replace("/", os.sep))
                with open(p, "rb") as f:
                    blob = f.read()
                if hashlib.sha256(blob).hexdigest() != item["sha256"]:
                    raise ValueError(f"Manifest SHA-256 mismatch for {p}")
                if item["kind"] == "nv-gsp":
                    entries.append((KIND_MAP[item["kind"]], encode_target(0, 0), blob, p))
                else:
                    for cname in chips:
                        arch_name = CHIP_ARCH[cname]
                        entries.append((KIND_MAP[item["kind"]], encode_target(ARCH_MAP[arch_name], CHIP_MAP[cname]), blob, p))
        return entries

    nv_map = {
        "uefi-nvidia-ampere": ("Ampere", "NV_GA10X"),
        "uefi-nvidia-ada": ("Ada", "NV_AD10X"),
        "uefi-nvidia-blackwell": ("Blackwell", "NV_GB20X"),
    }
    if profile in nv_map:
        target, want_chip = nv_map[profile]
        for item in manifest["files"]:
            if item["vendor"] == "nvidia" and target in item["archs"] and item["kind"] in KIND_MAP:
                chips = item.get("chips", [])
                if chips and want_chip not in chips:
                    continue
                p = os.path.join(upstream_dir, item["path"].replace("/", os.sep))
                with open(p, "rb") as f:
                    blob = f.read()
                if hashlib.sha256(blob).hexdigest() != item["sha256"]:
                    raise ValueError(f"Manifest SHA-256 mismatch for {p}")
                cid = CHIP_MAP[want_chip] if chips else 0
                entries.append((KIND_MAP[item["kind"]], encode_target(ARCH_MAP[target], cid), blob, p))
        return entries

    raise ValueError(f"Unknown profile: {profile}")


def emit_manifest_header(upstream_dir: str, out_path: str) -> None:
    """Emit native/gpu_universal/gpu_fw_manifest_sha256.h binding every packaged
    (kind, arch, chip) across all 5 release bundles to its full 32-byte FIPS 180-4 SHA-256."""
    profiles = (
        "bios-universal",
        "amd-rdna12",
        "amd-rdna34",
        "uefi-nvidia-turing",
        "uefi-nvidia-libos3",
    )
    seen: set[tuple[int, int, int, bytes]] = set()
    rows: list[tuple[int, int, int, bytes, str]] = []
    for prof in profiles:
        for kind_id, target_arch, data, label in build_profile_entries(prof, upstream_dir):
            validate_vendor_blob(kind_id, data, label)
            arch_id = target_arch & 0xFFFF
            chip_id = (target_arch >> 16) & 0xFFFF
            digest = hashlib.sha256(data).digest()
            key = (kind_id, arch_id, chip_id, digest)
            if key in seen:
                continue
            seen.add(key)
            rows.append((kind_id, arch_id, chip_id, digest, os.path.basename(label)))
    rows.sort(key=lambda r: (r[1], r[2], r[0], r[3]))

    lines = [
        "/* SPDX-License-Identifier: GPL-3.0-or-later */",
        "/* Auto-generated by native/gpufw-pack.py --emit-manifest-header.",
        " * Independent full 32-byte FIPS 180-4 SHA-256 manifest binding every supported",
        " * (BareGpuFwKind, BareGpuArch, BareGpuFwChip) tuple across all 5 Fenix86 firmware",
        " * bundles to its exact verified upstream payload. Never derives trust from the",
        " * mutable BareGpuFwBundleEntry table in RAM or on disk. */",
        "#ifndef FENIX86_GPU_FW_MANIFEST_SHA256_H",
        "#define FENIX86_GPU_FW_MANIFEST_SHA256_H",
        "",
        "#include <stdint.h>",
        "",
        "typedef struct {",
        "    uint16_t kind;",
        "    uint16_t arch;",
        "    uint16_t chip;",
        "    uint8_t  sha256[32];",
        "} BareGpuFwPinnedDigest;",
        "",
        f"static const BareGpuFwPinnedDigest PINNED_FW_MANIFEST_SHA256[{len(rows)}] = {{",
    ]
    for kind_id, arch_id, chip_id, digest, bname in rows:
        hex_bytes = ",".join(f"0x{b:02x}u" for b in digest)
        lines.append(f"    {{ {kind_id:2d}u, {arch_id:2d}u, {chip_id:3d}u, {{ {hex_bytes} }} }}, /* {bname} */")
    lines.extend([
        "};",
        "",
        "#endif",
        "",
    ])
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    print(f"Wrote {out_path}: {len(rows)} full 32-byte SHA-256 pinned manifest entries")


def main() -> int:
    ap = argparse.ArgumentParser(description="Pack or verify Fenix86 GPUFW.PAK firmware bundles.")
    ap.add_argument("--out", help="Output GPUFW.PAK path")
    ap.add_argument("--verify", help="Verify an existing GPUFW.PAK file")
    ap.add_argument("--emit-manifest-header", help="Generate full 32-byte SHA-256 C manifest header")
    ap.add_argument("--profile", choices=[
        "bios-universal", "amd-rdna12", "amd-rdna34",
        "uefi-nvidia-turing", "uefi-nvidia-libos3",
        "uefi-nvidia-ampere", "uefi-nvidia-ada", "uefi-nvidia-blackwell"
    ], help="Build a reproducible bundle from verified upstream MANIFEST.json")
    ap.add_argument("--upstream-dir", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "../work/wysedos-parity/firmware-upstream"),
                    help="Directory containing MANIFEST.json and upstream blobs")
    for name in KIND_MAP:
        ap.add_argument(f"--{name}", help=f"Path to signed {name} firmware .bin (wildcard arch=0)")
    args = ap.parse_args()

    if args.emit_manifest_header:
        emit_manifest_header(args.upstream_dir, args.emit_manifest_header)
        return 0

    if args.verify:
        verify_bundle(args.verify)
        return 0

    if not args.out:
        ap.error("Specify --out <GPUFW.PAK> or --verify <GPUFW.PAK>")

    if args.profile:
        entries = build_profile_entries(args.profile, args.upstream_dir)
    else:
        entries = []
        for name, kind_id in KIND_MAP.items():
            path = getattr(args, name.replace("-", "_"))
            if path:
                with open(path, "rb") as f:
                    entries.append((kind_id, 0, f.read(), path))
    pack_bundle(entries, args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
