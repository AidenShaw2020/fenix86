#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the interactive installer against disposable QEMU disks."""
import argparse
import hashlib
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from smoke import Monitor, wait_serial

SECTOR = 512
CHUNK = 1024 * 1024


def digest(path, offset=0, remaining=None):
    result = hashlib.sha256()
    with path.open("rb") as source:
        source.seek(offset)
        while remaining is None or remaining:
            block = source.read(CHUNK if remaining is None else min(CHUNK, remaining))
            if not block:
                if remaining is not None:
                    raise EOFError(path)
                break
            result.update(block)
            if remaining is not None:
                remaining -= len(block)
    return result.digest()


class FirstWrites:
    """Find two nonzero body chunks for deterministic fault injection."""

    def __init__(self, sector_size, transfer):
        self.sector_size = sector_size
        self.transfer = transfer
        self.position = 0
        self.offsets = []

    def add(self, data):
        cursor = 0
        while cursor < len(data) and len(self.offsets) < 2:
            position = self.position + cursor
            if position < self.sector_size:
                cursor = min(len(data), self.sector_size - self.position)
                continue
            start = self.sector_size + (position - self.sector_size) // self.transfer * self.transfer
            amount = min(len(data) - cursor, start + self.transfer - position)
            if (not self.offsets or self.offsets[-1] != start) and data[cursor:cursor + amount].rstrip(b"\0"):
                self.offsets.append(start)
            cursor += amount
        self.position += len(data)


def read_efi_bundle(media, writes):
    """Hash INSTALL.PAK from the generated 512-byte installer source ESP."""
    with media.open("rb") as disk:
        def read(lba, size=SECTOR):
            disk.seek(lba * SECTOR)
            data = disk.read(size)
            if len(data) != size:
                raise EOFError(media)
            return data

        mbr = read(0)
        first, count = struct.unpack_from("<II", mbr, 454)
        if mbr[450] != 0xef or mbr[510:] != b"\x55\xaa" or (first + count) * SECTOR != media.stat().st_size:
            raise ValueError("invalid installer ESP")
        boot = read(first)
        reserved = struct.unpack_from("<H", boot, 14)[0]
        fat_sectors = struct.unpack_from("<I", boot, 36)[0]
        root_cluster = struct.unpack_from("<I", boot, 44)[0]
        cluster_sectors = boot[13]
        data_lba = first + reserved + boot[16] * fat_sectors
        if boot[82:90] != b"FAT32   " or not cluster_sectors or data_lba >= first + count:
            raise ValueError("invalid installer FAT32 BPB")
        fat = read(first + reserved, fat_sectors * SECTOR)
        max_cluster = (first + count - data_lba) // cluster_sectors + 1

        def chain(cluster):
            seen = set()
            while 2 <= cluster <= max_cluster and cluster not in seen:
                seen.add(cluster)
                yield read(data_lba + (cluster - 2) * cluster_sectors, cluster_sectors * SECTOR)
                cluster = struct.unpack_from("<I", fat, cluster * 4)[0] & 0x0fffffff
                if cluster >= 0x0ffffff8:
                    return
            raise ValueError("invalid installer FAT32 cluster chain")

        entry = next((block[i:i + 32] for block in chain(root_cluster)
                      for i in range(0, len(block), 32)
                      if block[i:i + 11] == b"INST4K  PAK" and not block[i + 11] & 0x18), None)
        if entry is None:
            entry = next((block[i:i + 32] for block in chain(root_cluster)
                          for i in range(0, len(block), 32)
                          if block[i:i + 11] == b"INSTALL PAK" and not block[i + 11] & 0x18), None)
        if entry is None:
            raise ValueError("installer ESP has no INST4K.PAK or INSTALL.PAK")
        high = struct.unpack_from("<H", entry, 20)[0]
        low, length = struct.unpack_from("<HI", entry, 26)
        blocks = chain(high << 16 | low)
        head = next(blocks)
        magic, sectors, crc = struct.unpack_from("<8sII", head)
        image_bytes = sectors * 4096
        if magic not in (b"BAREINS2", b"BAREINS4") or not (2 << 20 <= image_bytes <= 512 << 20) or image_bytes + 16 != length:
            raise ValueError("invalid 4Kn installer bundle")
        remaining, calculated = image_bytes, 0
        sha = hashlib.sha256()
        body = hashlib.sha256()
        block = head[16:]
        while remaining:
            data = block[:remaining]
            body.update(data[max(0, 4096 - writes.position):])
            remaining -= len(data)
            calculated = zlib.crc32(data, calculated)
            sha.update(data)
            writes.add(data)
            if remaining:
                block = next(blocks)
        if calculated != crc:
            raise ValueError("4Kn installer bundle checksum mismatch")
        return image_bytes, sha.digest(), head[:16], body.digest()


def check_installed_boot(command, work, qemu_share, args, sector_size):
    command = command.copy()
    drive = "format=raw,snapshot=on,file=target.img"
    guest_disk = args.ahci_guest_disk.resolve(strict=True) if args.ahci_guest_disk else None
    if args.controller == "nvme":
        command += ["-drive", f"if=none,id=installed,{drive}",
                    "-device", f"nvme,serial=Fenix86-test-1,drive=installed,bootindex=1,"
                               f"logical_block_size={sector_size},physical_block_size={sector_size}"]
        if guest_disk is not None:
            command += ["-device", "ich9-ahci,id=sata",
                        "-drive", f"if=none,id=guestahci,format=raw,snapshot=on,file={guest_disk}",
                        "-device", "ide-hd,bus=sata.0,drive=guestahci,bootindex=9"]
    elif args.controller == "ahci":
        command += ["-device", "ich9-ahci,id=sata", "-drive", f"if=none,id=installed,{drive}",
                    "-device", "ide-hd,bus=sata.0,drive=installed,bootindex=1"]
        if guest_disk is not None:
            command += ["-drive", f"if=none,id=guestahci,format=raw,snapshot=on,file={guest_disk}",
                        "-device", "ide-hd,bus=sata.1,drive=guestahci,bootindex=9"]
    else:
        command += ["-drive", f"if=none,id=installed,{drive}",
                    "-device", "ide-hd,bus=ide.0,unit=0,drive=installed,bootindex=1"]
        if guest_disk is not None:
            command += ["-device", "ich9-ahci,id=sata",
                        "-drive", f"if=none,id=guestahci,format=raw,snapshot=on,file={guest_disk}",
                        "-device", "ide-hd,bus=sata.0,drive=guestahci,bootindex=9"]

    handoff = "after BIOS handoff"
    if args.firmware == "uefi":
        handoff = "after ExitBootServices"
        shutil.copyfile(qemu_share / "edk2-i386-vars.fd", work / "installed-vars.fd")
        vars_arg = "if=pflash,format=raw,unit=1,file=vars.fd"
        command[command.index(vars_arg)] = vars_arg.replace("vars.fd", "installed-vars.fd")
    command[command.index("file:serial.log")] = "file:installed-serial.log"
    serial = work / "installed-serial.log"
    target = work / "target.img"
    before = digest(target)
    with (work / "installed-qemu.log").open("w") as errors:
        vm = subprocess.Popen(command, cwd=work, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=errors, text=True)
        try:
            monitor = Monitor(vm)
            arch = "IA-32" if args.arch == "ia32" else "x86-64"
            wait_serial(vm, serial, f"Fenix86: {handoff} {arch}", 90)
            if getattr(args, "local", False):
                wait_serial(vm, serial, "isolated persistent guest partition ready", 60)
            wait_serial(vm, serial, "Fenix86: software CPU backend", 60)
            if guest_disk is not None:
                wait_serial(vm, serial, "guest disk read and overlay OK", 90)
            monitor.call("quit")
            vm.wait(timeout=10)
        finally:
            if vm.poll() is None:
                vm.terminate()
                vm.wait(timeout=10)
    if digest(target) != before:
        raise AssertionError("installed target changed during boot verification")


def run_installer(command, work, name, outcome, resume=False, cancel=False, formatting=False,
                  copy_timeout=480):
    prefix = "" if name == "initial" else f"{name}-"
    serial = work / f"{prefix}serial.log"
    command = [f"file:{serial.name}" if part == "file:serial.log" else part for part in command]
    with (work / f"{prefix}qemu.log").open("w") as errors:
        vm = subprocess.Popen(command, cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=errors, text=True)
        try:
            monitor = Monitor(vm)
            if outcome in ("source validation failed", "no eligible target"):
                wait_serial(vm, serial, "Fenix86 installer: " + outcome, 240)
            else:
                wait_serial(vm, serial, "Fenix86 installer: main menu", 240)
                monitor.call("human-monitor-command", **{"command-line": "sendkey ret"})
                wait_serial(vm, serial, "Fenix86 installer: select target", 30)
                if resume:
                    wait_serial(vm, serial, "Fenix86 installer: resumable target", 10)
                time.sleep(.25)
                monitor.call("human-monitor-command", **{"command-line": "sendkey ret"})
                if formatting or outcome == "format option":
                    wait_serial(vm, serial, "Fenix86 installer: format option", 30)
                wait_serial(vm, serial, "Fenix86 installer: confirm target", 30)
                if outcome != "format option":
                    if not cancel:
                        time.sleep(.25)
                        monitor.call("human-monitor-command", **{"command-line": "sendkey right"})
                    time.sleep(.25)
                    monitor.call("human-monitor-command", **{"command-line": "sendkey ret"})
                wait_serial(vm, serial, "Fenix86 installer: " + outcome, copy_timeout)
            if outcome == "target installed and verified":
                time.sleep(.4)
                monitor.call("human-monitor-command", **{"command-line": "sendkey ret"})
            else:
                monitor.call("quit")
            if vm.wait(timeout=10) != 0:
                raise RuntimeError(f"QEMU failed in {name}")
        finally:
            if vm.poll() is None:
                vm.terminate()
                vm.wait(timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", choices=("bios", "uefi"))
    parser.add_argument("arch", choices=("ia32", "x64"))
    parser.add_argument("media", type=Path, help="A BIOS/UEFI installer image")
    parser.add_argument("work", type=Path, help="New directory for disposable disks")
    parser.add_argument("--controller", choices=("ide", "ahci", "nvme"), default="ide")
    parser.add_argument("--sector-size", type=int, choices=(512, 4096), default=512)
    parser.add_argument("--case", choices=("install", "cancel", "format", "format-cancel", "occupied", "bad-source", "write-error", "wrong-geometry",
                                 "resume", "resume-foreign", "resume-mismatch", "resume-publish"),
                        default="install")
    parser.add_argument("--different-media", type=Path, help="Different valid installer for resume-mismatch")
    parser.add_argument("--ahci-guest-disk", type=Path, help="Simulated AHCI companion guest disk for target-only boot verification")
    parser.add_argument("--usb-source", choices=("ehci", "xhci"), help="Boot installer as USB storage with IDE targets")
    parser.add_argument("--qemu", type=Path, default=Path("C:/Program Files/qemu"))
    parser.add_argument("--copy-timeout", type=int, default=480,
                        help="Seconds to wait for the copy and readback of a large image (default 480)")
    args = parser.parse_args()
    if args.copy_timeout <= 0:
        parser.error("--copy-timeout must be positive")
    if args.usb_source and args.controller != "ide":
        parser.error("--usb-source requires IDE targets")
    if args.case == "bad-source" and args.firmware != "bios":
        parser.error("bad-source modifies the BIOS copy of the install bundle")
    if args.sector_size == 4096 and (args.controller != "nvme" or args.case == "bad-source"):
        parser.error("4Kn test in QEMU requires NVMe (QEMU ide-hd enforces 512B logical sectors)")
    if args.case == "wrong-geometry" and args.sector_size != 4096:
        parser.error("wrong-geometry expects 4Kn media with an incompatible 512-byte target")
    device_sector = 512 if args.case == "wrong-geometry" else args.sector_size
    media = args.media.resolve(strict=True)
    if not media.is_file():
        parser.error("media must be a regular image file")
    if (args.case == "resume-mismatch") != bool(args.different_media):
        parser.error("--different-media is required only for resume-mismatch")
    writes = FirstWrites(args.sector_size, 16 * 1024 if args.firmware == "bios" else 64 * 1024)
    if args.sector_size == 4096:
        image_bytes, image_hash, header, body_hash = read_efi_bundle(media, writes)
    else:
        with media.open("rb") as source:
            source.seek(SECTOR)
            stage = source.read(14)
            HEADER = (struct.unpack_from("<I", stage, 6)[0] if stage[2:6] == b"F86L" else 139264) * SECTOR
            IMAGE = HEADER + SECTOR
            source.seek(HEADER)
            header = source.read(16)
            magic, sectors, _ = struct.unpack("<8sII", header)
            if magic not in (b"BAREINS1", b"BAREINS3") or sectors < 4096 or IMAGE + sectors * SECTOR > media.stat().st_size:
                parser.error("expected a packaged BIOS and UEFI installer")
        image_bytes = sectors * SECTOR
        image_hash = digest(media, IMAGE, image_bytes)
        body_hash = digest(media, IMAGE + device_sector, image_bytes - device_sector) if args.case == "resume-publish" or magic == b"BAREINS3" else None
        with media.open("rb") as source:
            source.seek(IMAGE)
            remaining = image_bytes
            while remaining and len(writes.offsets) < 2:
                data = source.read(min(remaining, CHUNK))
                if not data:
                    raise EOFError(media)
                writes.add(data)
                remaining -= len(data)
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    source_hash = digest(media)
    boot_media = media
    if args.case == "bad-source":
        boot_media = work / "corrupt.img"
        shutil.copyfile(media, boot_media)
        with boot_media.open("r+b") as file:
            offset = IMAGE + 80 * SECTOR
            file.seek(offset)
            previous = file.read(1)
            file.seek(offset)
            file.write(bytes([previous[0] ^ 0x80]))
    local = header[:8] in (b"BAREINS3", b"BAREINS4")
    if local and args.ahci_guest_disk:
        parser.error("single disk test expects no companion")
    target = work / "target.img"
    other = work / "occupied.img"
    for path in (target, other):
        with path.open("xb") as disk:
            disk.truncate(image_bytes + (224 if local else 8) * CHUNK)
            if path == other:
                disk.write(b"Keep the occupied disk unchanged")
            elif args.case.startswith("format"):
                mbr = bytearray(device_sector)
                mbr[446], mbr[450] = 128, 12
                struct.pack_into("<II", mbr, 454, 2048, 4096)
                mbr[510:512] = b"\x55\xaa"
                disk.write(mbr)
                disk.seek(2048 * device_sector)
                disk.write(b"FAT32 test volume")
                disk.seek(16 * CHUNK)
                disk.write(b"Remove stale bytes in a zero chunk")
                disk.seek(-device_sector, 2)
                disk.write(b"EFI PART")
            elif args.case == "occupied":
                # On 4Kn, put data beyond the first 512 bytes of a block.
                offset = 32 * SECTOR + (3072 if device_sector == 4096 else 0)
                disk.seek(offset)
                disk.write(b"Keep data behind blank boot metadata")
    resume = args.case.startswith("resume")
    interrupted = resume or args.case == "write-error"
    if interrupted and len(writes.offsets) != 2:
        parser.error("this bundle needs two nonzero body chunks for fault injection")
    if resume:
        with target.open("r+b") as disk:
            disk.seek(image_bytes + (4 if local else 1) * CHUNK)
            disk.write(b"Preserve data beyond the installation region")
    suffix = digest(target, image_bytes)
    target_hash, other_hash = digest(target), digest(other)
    qemu = args.qemu.resolve()
    firmware = qemu / "share"
    kind = "x86_64" if args.arch == "x64" else "i386"
    cpu = "qemu64" if args.arch == "x64" else ("pentium" if args.firmware == "bios" else "qemu32")
    command = [
        qemu / f"qemu-system-{kind}.exe", "-L", firmware, "-machine", "pc,accel=tcg",
        "-cpu", cpu, "-m", "512M", "-nic", "none", "-display", "none", "-monitor", "none",
        "-qmp", "stdio", "-serial", "file:serial.log", "-boot", "order=c", "-no-reboot",
    ]
    if args.firmware == "uefi":
        shutil.copyfile(firmware / "edk2-i386-vars.fd", work / "vars.fd")
        command += [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={firmware}/edk2-{kind}-code.fd",
            "-drive", "if=pflash,format=raw,unit=1,file=vars.fd",
        ]
    boot_command = command.copy()
    target_path = "target.img"
    if interrupted:
        if args.case == "resume-publish":
            fault = ('[set-state]\nevent = "write_aio"\nstate = "1"\nnew_state = "2"\n'
                     '[inject-error]\nevent = "write_aio"\nstate = "2"\nerrno = "5"\nsector = "0"\n')
        else:
            fault = f'[inject-error]\nevent = "write_aio"\nerrno = "5"\nsector = "{writes.offsets[1] // SECTOR}"\n'
        (work / "fault.conf").write_text(fault, encoding="ascii")
        target_path = "blkdebug:fault.conf:target.img"
    # Avoid a host filesystem sync per 512-byte IDE operation for full-disk
    # format. QEMU exits cleanly before hashing. Keep fault injection synchronous.
    cache = "writeback" if args.case in ("format", "bad-source") else "directsync"
    drives = (f"snapshot=on,format=raw,file={boot_media}",
              f"format=raw,cache={cache},werror=report,file={target_path}",
              "format=raw,cache=directsync,file=occupied.img")
    if args.controller == "ahci":
        command += ["-device", "ich9-ahci,id=sata"]
        for index, drive in enumerate(drives):
            command += ["-drive", f"if=none,id=disk{index},{drive}",
                        "-device", f"ide-hd,bus=sata.{index},drive=disk{index}"]
    elif args.controller == "nvme":
        command += ["-drive", f"if=ide,index=0,{drives[0]}"]
        for index, drive in enumerate(drives[1:], start=1):
            command += ["-drive", f"if=none,id=disk{index},{drive}",
                        "-device", f"nvme,serial=Fenix86-test-{index},drive=disk{index},"
                                   f"logical_block_size={device_sector},physical_block_size={device_sector}"]
    else:
        if args.usb_source:
            model = "qemu-xhci" if args.usb_source == "xhci" else "usb-ehci"
            command += ["-drive", f"if=none,id=stick,{drives[0]}", "-device", f"{model},id=usb",
                        "-device", "usb-storage,bus=usb.0,drive=stick,bootindex=1"]
            drives = drives[1:]
        for index, drive in enumerate(drives):
            command += ["-drive", f"if=ide,index={index},{drive}"]
    outcome = {"format": "target installed and verified", "format-cancel": "canceled",
               "install": "target installed and verified", "cancel": "canceled",
               "occupied": "installation failed", "write-error": "installation failed",
               "wrong-geometry": "no eligible target", "bad-source": "installation failed"}.get(
                   args.case, "installation failed")
    run_installer(command, work, "initial", outcome, cancel=args.case.endswith("cancel"),
                  formatting=args.case.startswith("format"), copy_timeout=args.copy_timeout)
    if interrupted:
        with target.open("rb") as disk:
            marker = disk.read(device_sector)
            disk.seek(writes.offsets[0])
            first_chunk = disk.read(writes.transfer)
        expected = b"BAREWRK1" + header + struct.pack("<Q", target.stat().st_size // device_sector - 1)
        if marker != expected.ljust(device_sector, b"\0") or not first_chunk.rstrip(b"\0"):
            raise AssertionError("fault did not leave an unbootable marker and partial body")
        if digest(target, image_bytes) != suffix:
            raise AssertionError("the interrupted write touched data past the image")
    if args.case == "resume-publish" and digest(target, device_sector, image_bytes - device_sector) != body_hash:
        raise AssertionError("publication fault occurred before the body was complete")
    if resume:
        # Keep a write error over a previously committed chunk on the retry.
        # Success therefore proves the installer skips that completed extent.
        start_sector = writes.offsets[0] // SECTOR
        (work / "retry-fault.conf").write_text(
            f'[inject-error]\nevent = "write_aio"\nerrno = "5"\nsector = "{start_sector}"\n',
            encoding="ascii")
        retry = [part.replace("blkdebug:fault.conf:target.img", "blkdebug:retry-fault.conf:target.img")
                 if isinstance(part, str) else part for part in command]
        different = args.different_media.resolve(strict=True) if args.different_media else None
        if different:
            different_hash = digest(different)
            assert different_hash != source_hash and different.is_file()
            retry = [part.replace(str(boot_media), str(different)) if isinstance(part, str) else part
                     for part in retry]
        if args.case == "resume-foreign":
            with target.open("r+b") as disk:
                disk.seek(writes.offsets[0])
                value = disk.read(1)
                disk.seek(writes.offsets[0])
                disk.write(bytes([value[0] ^ 0x80]))
        before_retry = digest(target)
        retry_outcome = {"resume": "target installed and verified", "resume-publish": "target installed and verified",
                         "resume-foreign": "installation failed",
                         "resume-mismatch": "format option"}[args.case]
        run_installer(retry, work, "retry", retry_outcome, resume=args.case != "resume-mismatch",
                      copy_timeout=args.copy_timeout)
        if args.case in ("resume-foreign", "resume-mismatch") and digest(target) != before_retry:
            raise AssertionError("invalid resumed target was modified")
        if different and digest(different) != different_hash:
            raise AssertionError("the alternate source changed")
    if digest(media) != source_hash or digest(other) != other_hash:
        raise AssertionError("the source or occupied disk changed")
    if args.case in ("install", "format", "resume", "resume-publish"):
        if local:
            if digest(target, device_sector, image_bytes-device_sector) != body_hash:
                raise AssertionError("incorrect installed body")
            with target.open("rb") as f:
                mbr = f.read(device_sector)
                start, count = struct.unpack_from("<II", mbr, 470)
                disk_id = struct.unpack_from("<I", mbr, 440)[0]
                last = target.stat().st_size // device_sector - 1
                assert disk_id and mbr[466] == 0xda and start * device_sector == image_bytes
                assert (last-start-count) * device_sector == 128 * CHUNK
                f.seek(image_bytes)
                fields = struct.unpack("<8I", f.read(32))
                assert fields[:-1] == (0x56363842, 1, disk_id, device_sector, start, count, last)
                check = 0xffffffff
                for field in fields:
                    check ^= field
                assert not check and not any(f.read(2*CHUNK - 32))
                f.seek((start+count)*device_sector - CHUNK)
                assert not any(f.read(CHUNK))
        elif digest(target, 0, image_bytes) != image_hash:
            raise AssertionError("the installed prefix differs from the packaged image")
        if args.case == "format":
            with target.open("rb") as f:
                f.seek(-device_sector, 2)
                if any(f.read(device_sector)):
                    raise AssertionError("stale backup header after format")
        elif not local and digest(target, image_bytes) != suffix:
            raise AssertionError("data beyond the installed prefix changed")
        args.local = local
        check_installed_boot(boot_command, work, firmware, args, device_sector)
    elif args.case == "bad-source":
        # No up-front scan. Corrupt data must never result in a bootable MBR.
        with target.open("rb") as f:
            if f.read(8) != b"BAREWRK1" or digest(target, image_bytes) != suffix:
                raise AssertionError("corrupt source did not leave an isolated unbootable target")
    elif not interrupted and digest(target) != target_hash:
        raise AssertionError("the rejected or canceled target changed")
    print(f"{args.firmware} {args.arch} installer: {args.case} verified")


if __name__ == "__main__":
    main()
