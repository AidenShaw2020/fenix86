#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage and activate a BIOS runtime update on an offline Fenix86 disk image."""

import argparse
import hashlib
import os
from pathlib import Path
import stat
import struct

import runpy

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "efi/build/native-laptop"
BIOS = runpy.run_path(str(Path(__file__).with_name("bios-image.py")))
SECTOR = BIOS["SECTOR"]
MANIFEST = 1 + BIOS["STAGE2_SECTORS"]
SLOT_PARAMS = 0x1a0
POINTER = struct.Struct("<4sIII")
RECORD = struct.Struct("<8sII32s")
MARKER = b"B86SLOT1"
CHUNK = 65536
MAX_SLOT_SECTORS = 2 * (BIOS["BIOS_RUNTIME_MAX"] + 0x4060018) // SECTOR + 32


def read(disk, offset, size):
    disk.seek(offset)
    data = disk.read(size)
    if len(data) != size:
        raise ValueError("short disk read")
    return data


def write(disk, offset, data):
    disk.seek(offset)
    if disk.write(data) != len(data):
        raise OSError("short disk write")


def flush(disk):
    disk.flush()
    os.fsync(disk.fileno())


def lock(disk):
    if os.name == "nt":
        import msvcrt
        msvcrt.locking(disk.fileno(), msvcrt.LK_NBLCK, 1)
    else:
        import fcntl
        fcntl.flock(disk, fcntl.LOCK_EX | fcntl.LOCK_NB)


def inspect_partitions(mbr, sectors):
    if mbr[510:] != b"\x55\xaa":
        raise ValueError("the disk has no valid MBR")
    partitions = []
    for off in range(446, 510, 16):
        kind = mbr[off + 4]
        first, count = struct.unpack_from("<II", mbr, off + 8)
        if not kind and not first and not count:
            continue
        if not kind or kind == 0xee or first <= MANIFEST or not count or first + count > sectors:
            raise ValueError("the MBR contains an unsupported partition")
        partitions.append((first, first + count, kind))
    partitions.sort()
    if not partitions or partitions[0][2] != 0xef or any(
            a[1] > b[0] for a, b in zip(partitions, partitions[1:])):
        raise ValueError("expected the original Fenix86 EFI partition and disjoint MBR partitions")
    return partitions[0][0], partitions[-1][1]


def original_payloads(disk, first_partition):
    def manifest(lba):
        if not MANIFEST <= lba < first_partition:
            raise ValueError("the original BIOS manifest crosses the EFI partition")
        data = read(disk, lba * SECTOR, SECTOR)
        magic, bits, size, entry, length, _, _, heap = struct.unpack_from("<4s7I", data)
        alternate, = struct.unpack_from("<I", data, 60)
        base = BIOS["BIOS_IMAGE"]
        payload_at = (lba + 1) * SECTOR + size
        if (magic != b"B8B0" or bits not in (32, 64) or not 0 < size <= BIOS["BIOS_RUNTIME_MAX"] or size % 4096
                or not base <= entry < base + size or length > 0x4060018
                or not 0x2400000 <= heap <= 0x24000000 or heap % 4096
                or payload_at + length > first_partition * SECTOR):
            raise ValueError("the original BIOS boot layout is invalid")
        payload = read(disk, payload_at, length)
        if length and (length < 24 or payload[:4] != b"B8D3"):
            raise ValueError("the original guest payload is invalid")
        return (bits, heap, payload), alternate, (payload_at + length + SECTOR - 1) // SECTOR

    first, alternate, end = manifest(MANIFEST)
    if not alternate:
        return (first,)
    if first[0] != 32 or alternate != end:
        raise ValueError("the original alternate BIOS manifest is misplaced")
    second, nested, _ = manifest(alternate)
    if second[0] != 64 or nested:
        raise ValueError("the original alternate BIOS manifest is invalid")
    return first, second


def same_bootstrap(mbr, template):
    return mbr[:440] == template[:440]


def slot_mbr(template, previous, start, end):
    return (template[:SLOT_PARAMS] +
            POINTER.pack(b"B8S1", start + 2, start + 2 + BIOS["STAGE2_SECTORS"], end) +
            template[SLOT_PARAMS + POINTER.size:440] + previous[440:])


def pad(data):
    return data + b"\0" * (-len(data) % SECTOR)


def prospective_slot(start, previous, stage2, payloads, runtimes):
    manifest_at = start + 2 + BIOS["STAGE2_SECTORS"]
    body = bytearray(previous + stage2)
    for i, (bits, heap, payload) in enumerate(payloads):
        runtime, entry = runtimes[bits]
        contents = pad(runtime + payload)
        record = bytearray(SECTOR)
        struct.pack_into("<4s7I", record, 0, b"B8B0", bits, len(runtime), entry, len(payload), 0, 0, heap)
        if i + 1 < len(payloads):
            struct.pack_into("<I", record, 60, manifest_at + 1 + len(contents) // SECTOR)
        body += record
        body += contents
    end = start + 1 + len(body) // SECTOR
    return pad(RECORD.pack(MARKER, start, end, hashlib.sha256(body).digest())) + body, end


def check_published_slot(disk, mbr, template, floor, maximum):
    magic, stage, manifest, end = POINTER.unpack_from(mbr, SLOT_PARAMS)
    start = stage - 2
    if (magic != b"B8S1" or not floor <= start < stage < manifest < end <= maximum
            or end - start > MAX_SLOT_SECTORS or mbr != slot_mbr(template, mbr, start, end)):
        raise ValueError("unrecognized BIOS bootstrap")
    meta = read(disk, start * SECTOR, SECTOR)
    tag, expected_start, expected_end, digest = RECORD.unpack_from(meta)
    if (tag, expected_start, expected_end) != (MARKER, start, end) or any(meta[RECORD.size:]):
        raise ValueError("invalid active BIOS slot record")
    body = read(disk, (start + 1) * SECTOR, (end - start - 1) * SECTOR)
    if hashlib.sha256(body).digest() != digest or body[440:SECTOR] != mbr[440:]:
        raise ValueError("the active BIOS slot or partition table has changed")
    return start, end, body[:SECTOR]


def stage_slot(disk, start, capsule):
    offset = start * SECTOR
    marker = read(disk, offset, SECTOR)
    blank = marker == bytes(SECTOR)
    if not blank and marker != capsule[:SECTOR]:
        raise ValueError("staging area belongs to different data or a different update")
    empty = bytes(SECTOR)
    for i in range(SECTOR, len(capsule), CHUNK):
        desired = capsule[i:i + CHUNK]
        existing = read(disk, offset + i, len(desired))
        if blank and existing != bytes(len(existing)):
            raise ValueError("the proposed staging area contains data")
        if not blank and existing != desired:
            for j in range(0, len(desired), SECTOR):
                sector = existing[j:j + SECTOR]
                if sector != empty and sector != desired[j:j + SECTOR]:
                    raise ValueError("the interrupted BIOS slot contains unexpected data")

    if blank:
        write(disk, offset, capsule[:SECTOR])
        flush(disk)
    for i in range(SECTOR, len(capsule), CHUNK):
        desired = capsule[i:i + CHUNK]
        if read(disk, offset + i, len(desired)) != desired:
            write(disk, offset + i, desired)
    flush(disk)
    for i in range(0, len(capsule), CHUNK):
        desired = capsule[i:i + CHUNK]
        if read(disk, offset + i, len(desired)) != desired:
            raise OSError("BIOS slot did not survive write verification")


def publish_mbr(disk, previous, replacement):
    if read(disk, 0, SECTOR) != previous:
        raise ValueError("the MBR changed before activation")
    write(disk, 0, replacement)
    flush(disk)
    if read(disk, 0, SECTOR) != replacement:
        raise OSError("the MBR did not survive write verification")


def update(path, stage_only, rollback):
    template = (BUILD / "bios-slot-mbr.bin").read_bytes()
    legacy = [(BUILD / f"bios-mbr-{width}.bin").read_bytes() for width in ("ia32", "x64")]
    stage2 = (BUILD / "bios-stage2-ia32.bin").read_bytes()
    if (len(template) != SECTOR or POINTER.unpack_from(template, SLOT_PARAMS) != (b"B8S1", 0, 0, 0)
            or not 0 < len(stage2) <= SECTOR * BIOS["STAGE2_SECTORS"]):
        raise ValueError("invalid BIOS slot loader build")
    stage2 = stage2.ljust(SECTOR * BIOS["STAGE2_SECTORS"], b"\0")
    runtimes = {bits: BIOS["flatten"]((BUILD / f"bios-{width}.pe").read_bytes(), bits)
                for bits, width in ((32, "ia32"), (64, "x64"))}

    if not path.is_file():
        raise ValueError("expected a regular offline disk image")
    with path.open("r+b", buffering=0) as disk:
        lock(disk)
        info = os.fstat(disk.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size % SECTOR or not 0 < info.st_size // SECTOR <= 0xffffffff:
            raise ValueError("invalid disk image geometry")
        geometry = info.st_size // SECTOR
        mbr = read(disk, 0, SECTOR)
        first, floor = inspect_partitions(mbr, geometry)
        payloads = original_payloads(disk, first)
        maximum = geometry - 1
        if any(same_bootstrap(mbr, original) for original in legacy):
            if rollback:
                raise ValueError("there is no active BIOS slot to roll back")
            start = floor
        else:
            active, start, backup = check_published_slot(disk, mbr, template, floor, maximum)
            if rollback:
                if not any(same_bootstrap(backup, original) for original in legacy):
                    check_published_slot(disk, backup, template, floor, active)
                publish_mbr(disk, mbr, backup)
                print("Previous BIOS bootstrap restored")
                return
            capsule, end = prospective_slot(active, backup, stage2, payloads, runtimes)
            if start == end and read(disk, active * SECTOR, SECTOR) == capsule[:SECTOR]:
                print("BIOS runtime already active")
                return

        capsule, end = prospective_slot(start, mbr, stage2, payloads, runtimes)
        if end > maximum:
            raise ValueError("the disk needs more unpartitioned space for the staged update")
        stage_slot(disk, start, capsule)
        if stage_only:
            print(f"BIOS update staged at LBA {start}")
            return

        publish_mbr(disk, mbr, slot_mbr(template, mbr, start, end))
        print(f"BIOS update activated at LBA {start}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="Regular disk image, disconnected from any VM")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--stage-only", action="store_true", help="Verify and write the slot without activating it")
    mode.add_argument("--rollback", action="store_true", help="Restore the previous verified bootstrap")
    args = parser.parse_args()
    try:
        update(args.image, args.stage_only, args.rollback)
    except (OSError, ValueError, struct.error) as error:
        parser.exit(1, f"BIOS update stopped. {error}\n")


if __name__ == "__main__":
    main()
