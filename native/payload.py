#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the guest payload consumed by the Fenix86 firmware loaders."""

import argparse
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
VOODOO2_FLAG = 4096
VOODOO2_HEAP_MIB = 112
RENDER_RECTANGLE_FLAG = 8388608
EXPERIMENTAL_GEN8_FLAG = 33554432
WGPU_SMP_FLAG = 1 << 28
PCI_GAMES_FLAG = 1 << 29
WGPU_WORKSPACE_SHIFT = 26
WGPU_WORKSPACE_SIZES = (1, 32, 64, 128)
LARGE_DISK_OVERLAY_FLAG = 16777216
DISK_OVERLAY_SIZES = (64, 128)
DISK_OVERLAY_SHIFT = 16
LOCAL_DISK = 1 << 14
SETUP_TEST = 1 << 13
PERSISTENT_DISK = 1 << 15
USB_OPTICAL = 1 << 31
USB_FLOPPY = 1 << 30
FDC_FLOPPY = 1 << 29
FDC_WRITE = 1 << 28
EXTERNAL_DISKS_MASK = 1 | 64 | 128 | 512


def payload_memory(flags, memory, emmc=False):
    guest_mib = memory & (SETUP_TEST - 1)
    overlay_mib = (memory & ~(USB_OPTICAL | USB_FLOPPY | FDC_FLOPPY | FDC_WRITE)) >> DISK_OVERLAY_SHIFT
    if memory & USB_OPTICAL and flags & 2:
        raise ValueError("--usb-cd requires the optical slot")
    if not 4 <= guest_mib <= 256:
        raise ValueError("invalid guest memory size")
    if memory & PERSISTENT_DISK and not emmc and not flags & EXTERNAL_DISKS_MASK:
        raise ValueError("--persistent-disk requires an external companion")
    if overlay_mib and (overlay_mib not in DISK_OVERLAY_SIZES or
                        not flags & LARGE_DISK_OVERLAY_FLAG or (not emmc and not flags & EXTERNAL_DISKS_MASK)):
        raise ValueError("invalid shared disk overlay size")
    if not overlay_mib and flags & LARGE_DISK_OVERLAY_FLAG:
        overlay_mib = 32
    return guest_mib, overlay_mib + overlay_mib // 16


def wgpu_workspace_mib(flags):
    index = (flags >> WGPU_WORKSPACE_SHIFT) & 3
    return WGPU_WORKSPACE_SIZES[index] if flags & RENDER_RECTANGLE_FLAG else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--rom", type=Path, default=ROOT / "disks/386/bios.bin")
    parser.add_argument("--video-rom", type=Path, default=ROOT / "disks/386/vgabios.bin")
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--emmc-guest", action="store_true",
                        help="UEFI: boot the wyseDOS eMMC guest partition (writes in RAM by default)")
    source.add_argument("--disk", type=Path, help="Guest floppy or raw hard disk image")
    source.add_argument("--floppy", type=Path, help="Explicit inline guest floppy image")
    source.add_argument("--hdd", type=Path, help="Explicit inline raw hard disk image")
    source.add_argument("--single-disk", action="store_true",
                        help="Use the private guest partition created by the installer")
    parser.add_argument("--setup-test", action="store_true", help=argparse.SUPPRESS)
    source.add_argument("--ide-companions", action="store_true",
                        help="Read guest media from primary slave and secondary master")
    source.add_argument("--ahci-companion", action="store_true", help="Use a SATA disk on a dedicated AHCI controller")
    source.add_argument("--ahci-companions", action="store_true",
                        help="Use two SATA disks for guest and games media on dedicated AHCI")
    source.add_argument("--nvme-companion", action="store_true", help="Use an NVMe namespace as the guest hard disk")
    source.add_argument("--nvme-companions", action="store_true",
                        help="Use up to two NVMe namespaces for guest and games media")
    source.add_argument("--usb-companion", action="store_true", help="Use an xHCI mass storage disk")
    persistent = parser.add_mutually_exclusive_group()
    persistent.add_argument("--persistent-disk", action="store_true",
                            help="Persist writes on a prepared primary SATA, NVMe or USB image")
    persistent.add_argument("--persistent-ide", action="store_true",
                            help="Persist writes on a prepared primary-slave IDE image")
    optical = parser.add_mutually_exclusive_group()
    optical.add_argument("--atapi-cd", action="store_true",
                         help="Read a supported secondary IDE or AHCI optical disc")
    optical.add_argument("--usb-cd", action="store_true",
                         help="Expose a read-only USB Bulk-Only optical drive as guest ATAPI")
    removable = parser.add_mutually_exclusive_group()
    removable.add_argument("--usb-floppy", action="store_true",
                           help="Mount a USB diskette in guest drive A: with RAM writes")
    removable.add_argument("--fdc-floppy", action="store_true",
                           help="Mount the host PC floppy controller's drive 0 as guest A: with RAM writes")
    removable.add_argument("--fdc-floppy-write", action="store_true",
                           help="Mount host FDC drive 0 as guest A: and write to the diskette")
    parser.add_argument("--audio", "--hda-audio", action="store_true",
                        help="Enable native analog output through HDA or AC97")
    parser.add_argument("--usb-audio", action="store_true",
                        help="Prefer native USB Audio Class 1 stereo over xHCI for analog PCM")
    parser.add_argument("--native-display-mode", action="store_true",
                        help="Try native 800x600 or report supported host display routes")
    parser.add_argument("--display-audio", action="store_true",
                        help="Try native stereo PCM on a connected HDMI or DisplayPort audio pin")
    parser.add_argument("--ethernet", action="store_true", help="Bridge the guest NE2000 to a supported PCI adapter")
    overlay = parser.add_mutually_exclusive_group()
    overlay.add_argument("--large-disk-overlay", action="store_true",
                         help="Reserve 32 MiB of shared RAM for writes to external guest disks")
    overlay.add_argument("--disk-overlay-mib", type=int, choices=DISK_OVERLAY_SIZES,
                         help="Reserve a larger shared RAM overlay for writes to external guest disks")
    parser.add_argument("--render-rectangles", action="store_true",
                        help="Expose the portable F86GCU rectangle interface")
    parser.add_argument("--wgpu-memory-mib", type=int, choices=WGPU_WORKSPACE_SIZES,
                        help="Enable portable F86GCU with this separate PCI workspace size")
    parser.add_argument("--wgpu-smp", action="store_true",
                        help="Let an idle physical display core assist portable F86GCU")
    parser.add_argument("--experimental-gen8", action="store_true",
                        help="Try the experimental Intel Cherryview F86GCU renderer")
    parser.add_argument("--voodoo2", action="store_true", help="Add the virtual 12 MiB 3dfx Voodoo2")
    parser.add_argument("--smt-display", action="store_true",
                        help="Allow a display worker on the guest CPU core's SMT sibling")
    parser.add_argument("--usb-keyboard", action="store_true", help="Enable a directly attached USB boot keyboard")
    parser.add_argument("--usb-mouse", action="store_true", help="Enable a directly attached USB boot mouse")
    parser.add_argument("--settings-disk", action="store_true",
                        help="Enable saving OSD settings to a dedicated disk")
    parser.add_argument("--x86-translate", action="store_true",
                        help="Enable all experimental x86 execution paths")
    parser.add_argument("--x86-experiment", action="append", choices=("blocks", "mov", "rmw"),
                        help="Enable a specific x86 execution path for isolated testing")
    parser.add_argument("--x86-translate-profile", action="store_true",
                        help="Log translated instruction counts and sampled interpreter opcodes")
    parser.add_argument("--ram-mib", type=int, default=32, help="Guest RAM in MiB (4â€“256)")
    parser.add_argument("--fast-host-timing", action="store_true",
                        help="Enable guarded TSC timing and paced PS/2 input on the bootstrap CPU")
    parser.add_argument("--guest-hardware", "--guest-svm", action="store_true",
                        help="Legacy compatibility flag. The runtime automatically selects VT-x or AMD-V")
    parser.add_argument("--guest-profile", choices=("default", "nt5"), default="default",
                        help="Select the virtual CPU and clock profile")
    args = parser.parse_args()
    if (args.usb_floppy or args.fdc_floppy or args.fdc_floppy_write) and (args.floppy or args.disk):
        parser.error("The removable floppy uses guest A:. Use --hdd for a separate inline hard disk")
    if not 4 <= args.ram_mib <= 256:
        parser.error("guest RAM must be between 4 and 256 MiB")
    rom = args.rom.read_bytes()
    video_rom = args.video_rom.read_bytes()
    disk_path = args.disk or args.floppy or args.hdd
    disk = disk_path.read_bytes() if disk_path else b""
    if not 16 <= len(rom) <= 256 * 1024 or len(video_rom) > 128 * 1024:
        parser.error("unsupported guest ROM size")
    if (disk_path and not disk) or len(disk) > (64 << 20) or len(disk) % 512:
        parser.error("guest disk must contain whole 512-byte sectors and fit in 64 MiB")
    if args.floppy and not 160 * 1024 <= len(disk) <= 2880 * 1024:
        parser.error("guest floppy must be between 160 KiB and 2.88 MiB")
    if args.hdd and len(disk) < 360 * 1024:
        parser.error("guest hard disk must be at least 360 KiB")
    flags = int(args.ide_companions) | (int(args.atapi_cd) << 1)
    if args.hdd:
        flags |= 4
    if args.floppy:
        flags |= 8
    if args.audio or args.usb_audio:
        flags |= 16
    if args.usb_audio:
        flags |= 1 << 30
    if args.ethernet:
        flags |= 32
    if args.ahci_companion or args.ahci_companions:
        flags |= 64
    if args.nvme_companion or args.nvme_companions:
        flags |= 128
    if args.ahci_companions or args.nvme_companions:
        flags |= PCI_GAMES_FLAG
    if args.usb_keyboard:
        flags |= 256
    if args.usb_companion:
        flags |= 512
    if args.usb_mouse:
        flags |= 1024
    if args.guest_profile == "nt5":
        flags |= 2048
    if args.voodoo2:
        flags |= VOODOO2_FLAG
    if args.native_display_mode:
        flags |= 1 << 31
    if args.display_audio:
        flags |= 8192

    if args.settings_disk:
        flags |= 16384
    if args.smt_display:
        flags |= 32768
    if args.x86_translate:
        flags |= 65536
    for experiment in args.x86_experiment or ():
        flags |= {"blocks": 262144, "mov": 524288, "rmw": 1048576}[experiment]
    if args.fast_host_timing:
        flags |= 4194304
    if args.guest_hardware:
        flags |= 2097152
    if args.large_disk_overlay or args.disk_overlay_mib:
        flags |= LARGE_DISK_OVERLAY_FLAG
    if args.render_rectangles or args.experimental_gen8 or args.wgpu_memory_mib or args.wgpu_smp:
        flags |= RENDER_RECTANGLE_FLAG
    if args.wgpu_memory_mib:
        flags |= WGPU_WORKSPACE_SIZES.index(args.wgpu_memory_mib) << WGPU_WORKSPACE_SHIFT
    if args.wgpu_smp:
        flags |= WGPU_SMP_FLAG
    if args.experimental_gen8:
        flags |= EXPERIMENTAL_GEN8_FLAG
    if args.x86_translate_profile:
        flags |= 131072

    memory = args.ram_mib | ((args.disk_overlay_mib or 0) << DISK_OVERLAY_SHIFT)
    if args.emmc_guest:
        if args.settings_disk or args.persistent_ide or args.setup_test:
            parser.error("incompatible eMMC guest options")
        if args.persistent_disk and (args.large_disk_overlay or args.disk_overlay_mib):
            parser.error("persistent eMMC writes cannot use a RAM overlay")
        if not args.persistent_disk:
            flags |= LARGE_DISK_OVERLAY_FLAG
    if args.single_disk:
        if args.persistent_disk or args.persistent_ide or args.disk_overlay_mib or args.large_disk_overlay:
            parser.error("single-disk storage already persists writes")
        memory |= LOCAL_DISK
    if args.setup_test:
        if not args.floppy or len(disk) != 1440 * 1024 or memory != 32 or (flags & ~RENDER_RECTANGLE_FLAG) != 0x40001538:
            parser.error("invalid setup test profile")
        memory |= SETUP_TEST
    if args.persistent_ide and not args.ide_companions:
        parser.error("--persistent-ide requires --ide-companions")
    if args.persistent_disk and not args.emmc_guest and not flags & (64 | 128 | 512):
        parser.error("--persistent-disk requires a SATA, NVMe, USB or eMMC guest disk")
    if args.persistent_ide or args.persistent_disk:
        memory |= PERSISTENT_DISK
    if args.usb_cd:
        memory |= USB_OPTICAL
    if args.usb_floppy:
        memory |= USB_FLOPPY
    if args.fdc_floppy or args.fdc_floppy_write:
        memory |= FDC_FLOPPY
    if args.fdc_floppy_write:
        memory |= FDC_WRITE
    try:
        payload_memory(flags, memory, args.emmc_guest)
    except ValueError as err:
        parser.error(str(err))

    with args.output.open("xb") as output:
        output.write(struct.pack("<4sIIIII", b"B8EM" if args.emmc_guest else b"B8D3", len(rom), len(video_rom),
                                 len(disk), flags, memory))
        for data in (rom, video_rom, disk):
            output.write(data)


if __name__ == "__main__":
    main()
