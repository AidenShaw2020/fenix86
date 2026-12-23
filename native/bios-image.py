#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build a raw legacy BIOS test disk image from the Fenix86 runtime and an optional payload."""

import argparse
import struct
from pathlib import Path

from payload import (
    VOODOO2_FLAG, VOODOO2_HEAP_MIB, payload_memory, wgpu_workspace_mib,
)

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / "efi/build" / "native-laptop"
SECTOR = 512
STAGE2_SECTORS = 16
BIOS_IMAGE = 0x200000
# Match BIOS_RUNTIME_MAX in bios.h. Actual usable RAM is checked via E820.
BIOS_RUNTIME_MAX = 0xc0000000 - BIOS_IMAGE - 0x24000000 - 0x4061000
IDE_CYLINDER = 16 * 63 * SECTOR


def flatten(runtime, bits):
    pe = struct.unpack_from("<I", runtime, 0x3C)[0]
    if runtime[:2] != b"MZ" or runtime[pe:pe + 4] != b"PE\0\0":
        raise ValueError("expected a PE runtime")
    machine, sections = struct.unpack_from("<HH", runtime, pe + 4)
    if machine != {32: 0x14C, 64: 0x8664}[bits]:
        raise ValueError("runtime architecture disagrees with the selected image")
    optional_size = struct.unpack_from("<H", runtime, pe + 20)[0]
    optional = pe + 24
    entry = struct.unpack_from("<I", runtime, optional + 16)[0]
    image_base = struct.unpack_from("<I" if bits == 32 else "<Q", runtime,
                                    optional + (28 if bits == 32 else 24))[0]
    size, headers = struct.unpack_from("<II", runtime, optional + 56)
    if (image_base != BIOS_IMAGE or not 0 < size <= BIOS_RUNTIME_MAX or size % 4096
            or headers > len(runtime) or headers > size or not headers <= entry < size):
        raise ValueError("runtime was not linked for the legacy BIOS loader")

    flat = bytearray(size)
    flat[:headers] = runtime[:headers]
    for index in range(sections):
        section = optional + optional_size + index * 40
        _, address, count, offset = struct.unpack_from("<IIII", runtime, section + 8)
        if count:
            if offset + count > len(runtime) or address + count > size:
                raise ValueError("invalid PE section")
            flat[address:address + count] = runtime[offset:offset + count]
    return flat, BIOS_IMAGE + entry


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arch", choices=("x64", "ia32", "auto"))
    parser.add_argument("output", type=Path)
    parser.add_argument("--payload", type=Path)
    parser.add_argument("--gpu-fw", type=Path, help="Optional single GPUFW.PAK bundle packaged into BIOS and UEFI ESP")
    parser.add_argument("--bios-dir", type=Path, default=OUTPUT, help="Directory with bios-{mbr,stage2,pe}")
    parser.add_argument("--sector-size", type=int, choices=(512, 4096), default=512,
                        help="Logical sector size of the target BIOS disk (512 or 4096)")
    args = parser.parse_args()
    sector_bytes = args.sector_size
    stage2_sectors = STAGE2_SECTORS if sector_bytes == 512 else (STAGE2_SECTORS // 8)
    first_arch = "ia32" if args.arch == "auto" else args.arch
    bios_dir = args.bios_dir
    mbr = (bios_dir / f"bios-mbr-{first_arch}.bin").read_bytes()
    stage2 = (bios_dir / f"bios-stage2-{first_arch}.bin").read_bytes()
    if len(mbr) != SECTOR or mbr[-2:] != b"\x55\xaa" or len(stage2) > STAGE2_SECTORS * SECTOR:
        parser.error("invalid BIOS loader build")
    bits = 64 if first_arch == "x64" else 32
    try:
        flat, entry = flatten((bios_dir / f"bios-{first_arch}.pe").read_bytes(), bits)
        alternate = flatten((bios_dir / "bios-x64.pe").read_bytes(), 64) if args.arch == "auto" else None
    except (ValueError, struct.error) as err:
        parser.error(str(err))

    payload = args.payload.read_bytes() if args.payload else b""
    gpu_fw = args.gpu_fw.read_bytes() if args.gpu_fw else b""
    if gpu_fw and not payload:
        parser.error("--gpu-fw requires --payload")
    payload_tail = b""
    if gpu_fw:
        pad = (-len(payload)) % 16
        payload_tail = (b"\0" * pad) + gpu_fw
    if len(payload) + len(payload_tail) > (64 << 20) + (384 << 10) + 24:
        parser.error("payload + GPUFW.PAK exceeds BIOS loader capacity")
    guest_mib = 4
    flags = 0
    overlay_mib = 0
    if payload:
        if len(payload) < 24 or payload[:4] != b"B8D3":
            parser.error("invalid guest payload")
        flags, memory = struct.unpack_from("<II", payload, 16)
        try:
            guest_mib, overlay_mib = payload_memory(flags, memory)
        except ValueError as err:
            parser.error(str(err))
    graphics_mib = VOODOO2_HEAP_MIB if flags & VOODOO2_FLAG else 0
    workspace_mib = wgpu_workspace_mib(flags)
    # Match the UEFI host heap allowance for the saved VirGL scanout.
    if workspace_mib:
        workspace_mib += 4
    heap_size = (guest_mib + 32 + graphics_mib + workspace_mib + overlay_mib) << 20
    full_payload = payload + payload_tail
    def write_runtime(image, runtime, start, width, next_lba=0):
        manifest = bytearray(sector_bytes)
        struct.pack_into("<4sIIIIIII", manifest, 0, b"B8B0", width, len(runtime), start,
                         len(full_payload), 0, 0, heap_size)
        struct.pack_into("<I", manifest, 60, next_lba)
        image.write(manifest)
        image.write(runtime)
        image.write(full_payload)
        image.write(b"\0" * (-image.tell() % sector_bytes))

    alternate_lba = (2 + stage2_sectors + (len(flat) + len(full_payload) + sector_bytes - 1) // sector_bytes
                     if alternate else 0)
    with args.output.open("xb") as image:
        image.write(mbr.ljust(sector_bytes, b"\0"))
        image.write(stage2.ljust(stage2_sectors * sector_bytes, b"\0"))
        write_runtime(image, flat, entry, bits, alternate_lba)
        if alternate:
            write_runtime(image, *alternate, 64)
        # Legacy CHS can omit a fractional last cylinder on small raw 512B IDE disks.
        pad_unit = IDE_CYLINDER if sector_bytes == 512 else sector_bytes
        image.write(b"\0" * (-image.tell() % pad_unit))


if __name__ == "__main__":
    main()
