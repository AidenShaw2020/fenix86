#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build one Fenix86 disk image for BIOS and for both UEFI architectures."""

import argparse
import os
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "efi" / "build" / "native-laptop"
FATFS = ROOT / "efi" / "fatfs"
SECTOR = 512
ESP_ALIGNMENT = 2048
BIOS_STAGE2_SECTORS = 16
BIOS_INSTALL_HEADER_LBA = 139264
DIAGNOSTIC_STAGE = 65536


def installer_layout(update_bytes, diagnostic_bytes):
    """Keep legacy positions when possible, growing each region independently."""
    def sectors(size):
        return (size + SECTOR - 1) // SECTOR

    # Four VGA planes of 50 sectors and a 32-sector updater precede diagnostics.
    diag = max(DIAGNOSTIC_STAGE, sectors(update_bytes) + 232)
    header = max(BIOS_INSTALL_HEADER_LBA, diag + sectors(diagnostic_bytes))
    if header >= 0xffffffff:
        raise ValueError("installer layout exceeds BIOS sector addressing")
    return header, diag


def vga_splash():
    """Scale the normal 640x424 RGB artwork into the top of four padded VGA planes."""
    colors = (0x0d0908, 0x71402b, 0xf6e5c4, 0xffc079, 0xffffff, 0xffcf64,
              0x281a16, 0x40251a, 0xad3b0d, 0x531504, 0x932102, 0xfff1d2,
              0x2f0e03, 0xc73500, 0xff7800, 0xff6356)
    palette = [c.to_bytes(3, 'big') for c in colors]
    rgb = (ROOT / 'native/assets/fenix86-splash.rgb').read_bytes()
    if len(rgb) != 640 * 424 * 3:
        raise ValueError('unexpected splash dimensions')
    planes = bytearray(4 * 25600)
    cache = {}
    for y in range(320):
        for x in range(640):
            color = 0
            if 112 <= x < 528 and 2 <= y < 208:
                i = ((y - 2) * 424 // 206 * 640 + (x - 112) * 640 // 416) * 3
                key = tuple(v & 0xf8 for v in rgb[i:i+3])
                if key not in cache:
                    cache[key] = min(range(16), key=lambda j: sum(
                        (a - b) ** 2 for a, b in zip(key, palette[j])))
                color = cache[key]
            for p in range(4):
                if color & (1 << p):
                    planes[p * 25600 + y * 80 + x // 8] |= 128 >> (x % 8)
    return b''.join(palette), planes


def merge_bootstrap(image, legacy, first, sector_bytes=SECTOR):
    with legacy.open("rb") as bios, image.open("r+b") as target:
        boot_sector = bios.read(sector_bytes)
        mbr = target.read(sector_bytes)
        start, count = struct.unpack_from("<II", mbr, 454)
        if (len(boot_sector) != sector_bytes or boot_sector[510:512] != b"\x55\xaa"
                or any(boot_sector[440:510]) or legacy.stat().st_size > first * sector_bytes):
            raise ValueError("BIOS bootstrap overlaps the partition table or EFI partition")
        if (mbr[510:512] != b"\x55\xaa" or mbr[450] != 0xEF or start != first or not count
                or (start + count) * sector_bytes != image.stat().st_size):
            raise ValueError("invalid EFI partition layout from mkusb")
        target.seek(0)
        target.write(boot_sector[:440])
        target.seek(sector_bytes)
        shutil.copyfileobj(bios, target)


def installer_bundle(image, bundle, sector_bytes, local=False):
    size = image.stat().st_size
    if size % sector_bytes or not (2 << 20 <= size <= 512 << 20):
        raise ValueError("installed image size is outside the installer limits")
    with image.open("rb") as source, bundle.open("xb") as destination:
        destination.seek(16)
        crc = 0
        while block := source.read(1 << 20):
            crc = zlib.crc32(block, crc)
            destination.write(block)
        sectors = size // sector_bytes
        destination.seek(0)
        magic = (b"BAREINS4" if local else b"BAREINS2") if sector_bytes == 4096 else (
            b"BAREINS3" if local else b"BAREINS1")
        destination.write(struct.pack("<8sII", magic, sectors, crc))


def add_bios_installer(image, bundle, first, mbr_path, stage2_path, header_lba, diag_lba, bundle4k=None):
    mbr = mbr_path.read_bytes()
    stage2 = stage2_path.read_bytes()
    if (len(mbr) != SECTOR or mbr[510:] != b"\x55\xaa" or any(mbr[440:510]) or
            not 0 < len(stage2) <= 32 * SECTOR):
        raise ValueError("invalid BIOS installer bootstrap")
    with image.open("r+b") as disk, bundle.open("rb") as source:
        layout = disk.read(SECTOR)
        if (layout[450] != 0xef or struct.unpack_from("<I", layout, 454)[0] != first):
            raise ValueError("invalid firmware installer partition layout")
        header = source.read(16)
        sectors = struct.unpack_from("<I", header, 8)[0]
        total_lbas = sectors
        header_sector = bytearray(SECTOR)
        header_sector[0:16] = header
        lba4k = header_lba + 1 + sectors
        if bundle4k is not None:
            with bundle4k.open("rb") as src4k:
                header4k = src4k.read(16)
                sectors4k = struct.unpack_from("<I", header4k, 8)[0]
                total_lbas += sectors4k * 8
                header_sector[16:32] = header4k
                struct.pack_into("<Q", header_sector, 32, lba4k)
        if header_lba + 1 + total_lbas > first:
            raise ValueError("BIOS installer bundle overlaps the EFI partition")
        disk.seek(0)
        disk.write(mbr[:440])
        disk.seek(SECTOR)
        if stage2[:6] != b"\xeb\x0cF86L":
            raise ValueError("rebuild bios-install.bin with layout support")
        disk.write(stage2[:6] + struct.pack("<II", header_lba, diag_lba) + stage2[14:])
        update_path = image.with_name("embedded-update.img")
        checks = image.with_name("diag-bios.img")
        update = update_path.read_bytes()
        if len(update) > (diag_lba - 232) * SECTOR:
            raise ValueError("update body overlaps VGA splash")
        # Preserve the standalone updater's original header and payload LBAs.
        disk.seek(33 * SECTOR)
        disk.write(update[33 * SECTOR:])
        palette, planes = vga_splash()
        disk.seek((diag_lba - 232) * SECTOR)
        disk.write(planes)
        loader = update[SECTOR:33 * SECTOR]
        disk.write(loader)
        struct.pack_into("<I48s", header_sector, 40, zlib.crc32(loader), palette)
        if checks.stat().st_size > (header_lba - diag_lba) * SECTOR:
            raise ValueError("diagnostic runtime overlaps installation data")
        with checks.open("rb") as f:
            f.seek(SECTOR)
            struct.pack_into("<I", header_sector, 92, zlib.crc32(f.read(16 * SECTOR)))
            f.seek(0)
            disk.seek(diag_lba * SECTOR)
            shutil.copyfileobj(f, disk)
        disk.seek(header_lba * SECTOR)
        disk.write(header_sector)
        shutil.copyfileobj(source, disk)
        if bundle4k is not None:
            with bundle4k.open("rb") as src4k:
                src4k.seek(16)
                disk.seek(lba4k * SECTOR)
                shutil.copyfileobj(src4k, disk)


def pack_bios_updater(path, build_dir=BUILD, *, standalone=True):
    pack = runpy.run_path(str(ROOT / "native" / "bios-image.py"))
    stage_count = 32
    mbr = (build_dir / "bios-upgrade-mbr.bin").read_bytes()
    updater = (build_dir / "bios-firmware-upgrade.bin").read_bytes()
    legacy = [(build_dir / f"bios-mbr-{kind}.bin").read_bytes() for kind in ("ia32", "x64")]
    slot = (build_dir / "bios-slot-mbr.bin").read_bytes()
    stage2 = (build_dir / "bios-stage2-ia32.bin").read_bytes()
    if (len(mbr) != SECTOR or mbr[510:] != b"\x55\xaa" or not 0 < len(updater) <= stage_count * SECTOR
            or any(len(x) != SECTOR or x[510:] != b"\x55\xaa" for x in (*legacy, slot))
            or not 0 < len(stage2) <= BIOS_STAGE2_SECTORS * SECTOR):
        raise ValueError("invalid BIOS updater boot files")
    runtimes = [pack["flatten"]((build_dir / f"bios-{kind}.pe").read_bytes(), bits)
                for kind, bits in (("ia32", 32), ("x64", 64))]
    body = b"".join([*legacy, slot, stage2.ljust(BIOS_STAGE2_SECTORS * SECTOR, b"\0"),
                     *(runtime for runtime, _ in runtimes)])
    header = struct.pack("<8s6I", b"B86BIOU1", len(body) // SECTOR, zlib.crc32(body),
                         *(len(runtime) for runtime, _ in runtimes), *(entry for _, entry in runtimes))
    with path.open("xb") as file:
        file.write(mbr)
        file.write(updater.ljust(stage_count * SECTOR, b"\0"))
        file.write(header.ljust(SECTOR, b"\0"))
        file.write(body)
        # Only a standalone disk needs CHS cylinder padding. The installer
        # places its splash immediately after the reserved update area.
        if standalone:
            file.write(b"\0" * (-file.tell() % (16 * 63 * SECTOR)))


def pci_index():
    """Pack every pci.ids section into the free space following the boot tracks."""
    import gzip
    import hashlib
    import unicodedata

    blob = (ROOT / "native/setup/pci.ids.gz").read_bytes()
    notice = (ROOT / "LICENSES/pci.ids.txt").read_bytes().replace(b"\r\n", b"\n")
    if b"SHA-256: " + hashlib.sha256(blob).hexdigest().encode() not in notice:
        raise ValueError("Check PCI snapshot provenance and update LICENSES/pci.ids.txt")
    tables = [{} for _ in range(6)]
    prefix = [0, 0, 0]
    classes = False
    for line in gzip.decompress(blob).decode("utf-8").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        if line.startswith("C "):
            classes = True
            line = line[2:]
        depth = len(line) - len(line.lstrip("\t"))
        tokens = 2 if not classes and depth == 2 else 1
        *ids, name = line.split(None, tokens)
        key = prefix[depth - 1] if depth else 0
        for code in ids:
            if len(code) != (2 if classes else 4):
                raise ValueError(line)
            key = (key << (8 if classes else 16)) | int(code, 16)
        prefix[depth] = key
        table = tables[3 * int(classes) + depth]
        if key in table:
            raise ValueError("Duplicate PCI ID " + line)
        table[key] = unicodedata.normalize("NFKD", name).encode("ascii", "ignore").strip()

    widths = (2, 4, 8, 1, 2, 3)
    start = 36 + sum((width + 3) * len(t) for width, t in zip(widths, tables))
    names = bytearray()
    offsets = {}
    records = bytearray()
    for width, table in zip(widths, tables):
        for key, name in sorted(table.items()):
            if name not in offsets:
                offsets[name] = start + len(names)
                names += name + b"\0"
            records += key.to_bytes(width, "big") + offsets[name].to_bytes(3, "little")
    header = struct.pack("<8s7I", b"B86PCI01", start + len(names), *(len(t) for t in tables))
    return header + records + names + notice


def diagnostics(work, llvm, marker=None):
    """Build a RAM-only diagnostic floppy for the same PC emulator as the installed runtime."""
    objects = []
    for src in ("native/setup/start.S", "native/setup/checks.c", "pc/font8x16.c"):
        obj = work / (Path(src).stem + ".o")
        subprocess.run([llvm / ("clang.exe" if os.name=="nt" else "clang"), "--target=i386-unknown-none-elf", "-march=i386",
                        "-Oz", "-ffreestanding", "-fno-builtin", "-fno-pic", "-fno-stack-protector",
                        "-Wall", "-Wextra", "-Werror", "-I", ROOT / "pc", "-c", ROOT / src,
                        "-o", obj], check=True)
        objects.append(obj)
    floppy = work / "checks.img"
    subprocess.run([llvm / ("ld.lld.exe" if os.name=="nt" else "ld.lld"), "-m", "elf_i386", "-T", ROOT / "native/setup/floppy.ld",
                    "--oformat=binary", *objects, "-o", floppy], check=True)
    with floppy.open("r+b") as f:
        index = pci_index()
        if floppy.stat().st_size > 32768 or len(index) > 1440 * 1024 - 32768 - 32:
            raise ValueError("PCI index does not fit diagnostic floppy")
        f.seek(32768)
        f.write(index)
        f.truncate(1440 * 1024)
        if marker is not None:
            f.seek(1440 * 1024 - 32)
            f.write(marker.read_bytes())
    package = work / "diagnostics.pak"
    subprocess.run([sys.executable, ROOT / "native/payload.py", package, "--floppy", floppy,
                    "--audio", "--usb-audio", "--usb-keyboard", "--usb-mouse", "--voodoo2", "--ethernet", "--wgpu-memory-mib", "1", "--setup-test"], check=True)
    return package


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="New raw image file")
    parser.add_argument("--bios-arch", choices=("auto", "ia32", "x64"))
    parser.add_argument("--sector-size", choices=("auto", "512", "4096"), default=None,
                        help="Installed disk logical sector size. Default with --installer is 'auto' (universal 512B + 4Kn).")
    parser.add_argument("--payload", type=Path)
    parser.add_argument("--gpu-fw", type=Path, help="Optional single GPUFW.PAK bundle packaged into BIOS and UEFI ESP")
    parser.add_argument("--gpu-fw-dir", type=Path,
                        help="Directory with GPUFW-bios-universal.pak, NV_TUR.PAK, NV_LIB3.PAK for all-35-arch media")
    parser.add_argument("--no-gpu-fw", action="store_true",
                        help="Omit default all-35-arch GPU firmware bundles from the disk image")
    parser.add_argument("--build-dir", type=Path, default=BUILD, help="Directory with built BIOS/UEFI firmware images")
    parser.add_argument("--installer", action="store_true", help="Package the interactive BIOS and UEFI installers")
    parser.add_argument("--upgrade", action="store_true", help="Package a UEFI runtime update")
    parser.add_argument("--bios-upgrade", action="store_true", help="Package a bootable BIOS runtime updater")
    parser.add_argument("--llvm", type=Path, default=Path("C:/Program Files/LLVM/bin"))
    args = parser.parse_args()
    output = args.output.absolute()
    if output.exists():
        parser.error("output already exists")
    if args.sector_size is None:
        universal = bool(args.installer)
        sector_size = 512
    elif args.sector_size == "auto":
        if not args.installer:
            parser.error("--sector-size auto requires --installer")
        universal = True
        sector_size = 512
    else:
        universal = False
        sector_size = int(args.sector_size)
    uefi_only = (not universal) and (sector_size == 4096)
    if uefi_only and args.bios_arch:
        parser.error("--bios-arch requires a 512-byte target")
    bios_arch = args.bios_arch or "auto"
    if args.bios_upgrade:
        if args.payload or args.upgrade or args.installer or args.bios_arch or uefi_only or universal:
            parser.error("--bios-upgrade packages both BIOS runtimes without a payload")
        with tempfile.TemporaryDirectory(prefix="fenix86-update-", dir=output.parent) as temp:
            image = Path(temp) / "update.img"
            pack_bios_updater(image, args.build_dir.resolve())
            if os.name == "nt":
                image.rename(output)
            else:
                os.link(image, output)
        print(f"Wrote BIOS upgrade media at {output}")
        return
    if args.upgrade and (args.payload or args.installer or args.bios_arch or uefi_only):
        parser.error("--upgrade packages UEFI runtimes without a payload or install options")
    if not args.upgrade and not args.payload:
        parser.error("--payload is required for a boot image or clean installer")
    payload = args.payload.resolve(strict=True) if args.payload else None
    gpu_fw = args.gpu_fw.resolve(strict=True) if args.gpu_fw else None
    extra_esp_fw = []
    if not gpu_fw and not args.no_gpu_fw and not args.upgrade:
        fw_dir = (args.gpu_fw_dir.resolve(strict=True) if args.gpu_fw_dir
                  else ROOT / "work" / "wysedos-parity" / "firmware-upstream")
        univ = fw_dir / "GPUFW-bios-universal.pak"
        if univ.is_file():
            gpu_fw = univ
        for extra_name in ("NV_TUR.PAK", "NV_LIB3.PAK", "AMD_R12.PAK", "AMD_R34.PAK"):
            extra_path = fw_dir / extra_name
            if extra_path.is_file():
                extra_esp_fw.append((extra_path, f"GPUFW/{extra_name}"))
    build_dir = args.build_dir.resolve()
    with tempfile.TemporaryDirectory(prefix="fenix86-image-", dir=output.parent) as temp:
        work = Path(temp)
        legacy = work / "bios.img"
        image = work / "combined.img"
        mkusb = work / "mkusb.exe"
        mkusb4k = work / "mkusb4k.exe"
        fat_options = ["-DFF_MAX_SS=4096"] if uefi_only else []
        subprocess.run([args.llvm / ("clang.exe" if os.name=="nt" else "clang"), "-O2", "-DFF_NO_WINDOWS_H",
                        "-D_CRT_SECURE_NO_WARNINGS", *fat_options, "-I", FATFS, "-Wno-everything",
                        ROOT / "tools" / "installer" / "mkusb.c",
                        FATFS / "ff.c", FATFS / "ffunicode.c", "-o", mkusb], check=True)
        if universal:
            subprocess.run([args.llvm / ("clang.exe" if os.name=="nt" else "clang"), "-O2", "-DFF_NO_WINDOWS_H",
                            "-D_CRT_SECURE_NO_WARNINGS", "-DFF_MAX_SS=4096", "-I", FATFS, "-Wno-everything",
                            ROOT / "tools" / "installer" / "mkusb.c",
                            FATFS / "ff.c", FATFS / "ffunicode.c", "-o", mkusb4k], check=True)
        if args.upgrade:
            marker = work / "upgrade.tag"
            marker.write_bytes(b"B86UPG01")
            subprocess.run([mkusb, image, "--esp-start", str(ESP_ALIGNMENT),
                            f"{build_dir / 'installx64.efi'}=EFI/BOOT/BOOTX64.EFI",
                            f"{build_dir / 'installia32.efi'}=EFI/BOOT/BOOTIA32.EFI",
                            f"{build_dir / 'bootx64.efi'}=UEFI64.EFI",
                            f"{build_dir / 'bootia32.efi'}=UEFI32.EFI",
                            f"{marker}=UPGRADE.TAG"], check=True)
            if os.name == "nt":
                image.rename(output)
            else:
                os.link(image, output)
            print(f"Wrote dual-architecture UEFI upgrade media at {output}")
            return
        if uefi_only:
            first = ESP_ALIGNMENT * SECTOR // sector_size
        else:
            bios_cmd = [sys.executable, ROOT / "native" / "bios-image.py", bios_arch,
                        legacy, "--payload", payload, "--bios-dir", str(build_dir)]
            if gpu_fw:
                bios_cmd += ["--gpu-fw", gpu_fw]
            subprocess.run(bios_cmd, check=True)
            alignment_bytes = ESP_ALIGNMENT * SECTOR
            first = ((legacy.stat().st_size + alignment_bytes - 1) // alignment_bytes) * ESP_ALIGNMENT
        esp_entries = [
            f"{build_dir / 'bootx64.efi'}=EFI/BOOT/BOOTX64.EFI",
            f"{build_dir / 'bootia32.efi'}=EFI/BOOT/BOOTIA32.EFI",
            f"{payload}=FENIX86.PAK",
        ]
        if gpu_fw:
            esp_entries.append(f"{gpu_fw}=GPUFW.PAK")
        for src_fw, dst_fw in extra_esp_fw:
            esp_entries.append(f"{src_fw}={dst_fw}")
        subprocess.run([mkusb, image, "--esp-start", str(first), "--sector-size", str(sector_size),
                        *esp_entries], check=True)
        if not uefi_only:
            merge_bootstrap(image, legacy, first)
        if args.installer:
            bundle = work / "install.pak"
            with Path(payload).open("rb") as f:
                header = f.read(24)
            local = header[:4] == b"B8D3" and bool(struct.unpack_from("<I", header, 20)[0] & (1 << 14))
            installer_bundle(image, bundle, sector_size, local)
            marker = work / "FENIX86.ID"
            marker.write_bytes(b"B86LOG01" + os.urandom(24))
            diag = diagnostics(work, args.llvm, marker)
            inst_entries = [
                f"{diag}=DIAG.PAK",
                f"{marker}=LOGS/FENIX86.ID",
                f"{ROOT / 'LICENSES' / 'pci.ids.txt'}=PCI-IDS.TXT",
                f"{build_dir / 'installx64.efi'}=EFI/BOOT/BOOTX64.EFI",
                f"{build_dir / 'installia32.efi'}=EFI/BOOT/BOOTIA32.EFI",
                f"{build_dir / 'bootx64.efi'}=UEFI64.EFI",
                f"{build_dir / 'bootia32.efi'}=UEFI32.EFI",
                f"{bundle}=INSTALL.PAK",
            ]
            bundle4k = None
            if universal:
                legacy4k = work / "bios4k.img"
                bios4k_cmd = [sys.executable, ROOT / "native" / "bios-image.py", bios_arch,
                              legacy4k, "--sector-size", "4096", "--payload", payload,
                              "--bios-dir", str(build_dir)]
                if gpu_fw:
                    bios4k_cmd += ["--gpu-fw", gpu_fw]
                subprocess.run(bios4k_cmd, check=True)
                alignment_bytes = ESP_ALIGNMENT * SECTOR
                first4k = (((legacy4k.stat().st_size + alignment_bytes - 1) // alignment_bytes) *
                           (alignment_bytes // 4096))
                image4k = work / "combined4k.img"
                subprocess.run([mkusb4k, image4k, "--esp-start", str(first4k), "--sector-size", "4096",
                                *esp_entries], check=True)
                merge_bootstrap(image4k, legacy4k, first4k, 4096)
                bundle4k = work / "inst4k.pak"
                installer_bundle(image4k, bundle4k, 4096, local)
                inst_entries.append(f"{bundle4k}=INST4K.PAK")
            image = work / "installer.img"
            first = ESP_ALIGNMENT
            if not uefi_only:
                update_path = image.with_name("embedded-update.img")
                pack_bios_updater(update_path, build_dir, standalone=False)
                checks = image.with_name("diag-bios.img")
                subprocess.run([sys.executable, ROOT / "native/bios-image.py", "ia32", checks,
                                "--payload", image.with_name("diagnostics.pak"),
                                "--bios-dir", build_dir,
                                *(["--gpu-fw", gpu_fw] if gpu_fw else [])], check=True)
                header_lba, diag_lba = installer_layout(update_path.stat().st_size, checks.stat().st_size)
                payload_lbas = (bundle.stat().st_size - 16) // SECTOR
                if bundle4k is not None:
                    payload_lbas += (bundle4k.stat().st_size - 16) // SECTOR
                first = ((header_lba + 1 + payload_lbas + ESP_ALIGNMENT - 1) //
                         ESP_ALIGNMENT) * ESP_ALIGNMENT
            subprocess.run([mkusb, image, "--esp-start", str(first), *inst_entries], check=True)
            if not uefi_only:
                add_bios_installer(image, bundle, first, build_dir / "bios-upgrade-mbr.bin",
                                   build_dir / "bios-install.bin", header_lba, diag_lba, bundle4k=bundle4k)
        # Publish the finished file without replacing a concurrent output.
        if os.name == "nt":
            image.rename(output)
        else:
            os.link(image, output)
    if universal:
        print(f"Wrote universal BIOS + dual-architecture UEFI (512B + 4Kn) installer {output} with BIOS {bios_arch}")
    elif uefi_only:
        kind = "installer for" if args.installer else "boot image for"
        print(f"Wrote dual-architecture UEFI {kind} a 4096-byte logical-sector disk at {output}")
    elif args.installer:
        print(f"Wrote BIOS and dual-architecture UEFI installer {output} with BIOS {bios_arch} in the installed image")
    else:
        print(f"Wrote boot image {output} for BIOS {bios_arch} and both UEFI runtimes")


if __name__ == "__main__":
    main()
