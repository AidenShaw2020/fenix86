#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise guest ACPI, storage, removable media, analog PCM, Ethernet and USB."""

import argparse
import array
import hashlib
import json
import subprocess
import sys
import wave
from pathlib import Path

NATIVE = Path(__file__).resolve().parents[1]
FIXTURES = NATIVE / "tests"


def run(*arguments):
    subprocess.run(arguments, check=True)


def make_image(name, work, llvm, qemu, large_disk, mouse_hotplug, both_input, ehci_companion,
               storage_model, silent_sb16=False, wgpu_memory_mib=1, pci_games=False, ethernet_link_cycle=False):
    obj, sector, image = (work / (name + suffix) for suffix in (".obj", ".bin", ".img"))
    definitions = ["-DLARGE_DISK"] if large_disk else []
    if name == "render_rect":
        definitions.append(f"-DWGPU_WORKSPACE_MIB={wgpu_memory_mib}")
    if silent_sb16:
        definitions.append("-DSILENT_SB16")
    cross_ata28 = large_disk and storage_model == "ide"
    if cross_ata28:
        definitions.append("-DATA_CROSS_28")
    if mouse_hotplug:
        definitions.append("-DMOUSE_HOTPLUG")
    if both_input:
        definitions.append("-DBOTH_INPUT")
    if ehci_companion:
        definitions.append("-DEHCI_COMPANION")
    if pci_games:
        definitions.append("-DPCI_GAMES")
    if ethernet_link_cycle:
        definitions.append("-DETHERNET_LINK_CYCLE")
    run(llvm / "clang.exe", "--target=i386-unknown-none-elf", "-c",
        FIXTURES / (name + ".S"), "-o", obj, *definitions)
    run(llvm / "ld.lld.exe", "-m", "elf_i386", "--image-base=0", "-Ttext=0x7c00",
        "--oformat=binary", obj, "-o", sector)
    data = sector.read_bytes()
    expected_size = 15360 if name == "render_rect" else 1536 if name == "ata_dma" else 512
    if len(data) != expected_size or data[510:512] != b"\x55\xaa":
        raise ValueError("fixture did not produce a valid boot sector")
    if large_disk:
        qemu = qemu.resolve()
        marker = work / "marker.bin"
        marker.write_bytes(b"BR86".ljust(512, b"\0"))
        image = image.with_suffix(".qcow2")
        disk_end = 2 << 40
        run(qemu / "qemu-img.exe", "create", "-f", "qcow2", image, str(disk_end))
        writes = ["-c", f"write -s {sector.name} 0 512",
                  "-c", f"write -s {marker.name} {disk_end - 4096} 512"]
        if cross_ata28:
            high = work / "high-marker.bin"
            high.write_bytes(b"HIGH".ljust(512, b"\0"))
            boundary = (1 << 28) * 512
            writes += ["-c", f"write -s {marker.name} {boundary - 512} 512",
                       "-c", f"write -s {high.name} {boundary} 512"]
        subprocess.run([qemu / "qemu-io.exe", "-f", "qcow2", *writes, image.name],
                       cwd=work, check=True)
    elif name == "chs255":
        with image.open("wb") as disk:
            disk.write(data)
            disk.seek(200 * 63 * 512)
            disk.write(b"CS21")
        raw = image
        image = image.with_suffix(".qcow2")
        run(qemu / "qemu-img.exe", "convert", "-f", "raw", "-O", "qcow2", raw, image)
        run(qemu / "qemu-img.exe", "resize", "-f", "qcow2", image, "6G")
    elif name in ("storage", "ata_dma", "overlay_capacity"):
        disk = bytearray((10 if name == "overlay_capacity" else 1) * 1024 * 1024)
        disk[:len(data)] = data
        disk[8 * 512:8 * 512 + 4] = b"BR86"
        if pci_games:
            disk[10 * 512:10 * 512 + 4] = b"B68A"
        if name == "ata_dma":
            disk[8 * 512 + 256:8 * 512 + 260] = b"PLIT"
            disk[9 * 512:9 * 512 + 4] = b"ATA!"
            disk[135 * 512:135 * 512 + 4] = b"EN64"
        if ehci_companion:
            disk[16 * 512:16 * 512 + 4] = b"CN86"
        image.write_bytes(disk)
    else:
        image.write_bytes(data.ljust(1440 * 1024, b"\0"))
    return image


def check_pcm(path):
    with wave.open(str(path), "rb") as wav:
        rate = wav.getframerate()
        if wav.getnchannels() != 2 or wav.getsampwidth() != 2 or wav.getnframes() < rate:
            raise AssertionError("expected at least one second of stereo PCM")
        wav.setpos(wav.getnframes() - rate)
        data = array.array("h", wav.readframes(rate))
    if sys.byteorder == "big":
        data.byteswap()
    left = data[::2]
    crossings = sum(a < 0 <= b for a, b in zip(left, left[1:]))
    print(f"{path}: {crossings} rising zero crossings per second")
    if not 950 <= crossings <= 1050 or max(map(abs, left)) < 1000:
        raise AssertionError("the recorded PC speaker tone did not reach the output")


def check_voodoo_scanout(path):
    magic, w, h, depth, pixels = path.read_bytes().split(maxsplit=4)
    width, height = int(w), int(h)
    if magic != b"P6" or depth != b"255" or len(pixels) != width * height * 3:
        raise AssertionError("invalid Voodoo2 framebuffer capture")
    x = (min(width, 1024) - 640) // 2
    y = (min(height, 768) - 480) // 2
    for dx, dy, channel in ((16, 16, 1), (60, 60, 0)):
        index = ((y + dy) * width + x + dx) * 3
        sample = pixels[index:index + 3]
        if sample[channel] < 225 or any(value > 16 for i, value in enumerate(sample) if i != channel):
            raise AssertionError(f"unexpected Voodoo2 scanout at {dx},{dy}: {list(sample)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture",
                        choices=("acpi", "acpi_events", "acpi_s5", "apm_off", "legacy_off", "acpi_timer", "rtc", "fpu_rounding", "fpu_i64", "nt5_cpu", "ata_dma", "chs255", "optical", "speaker", "sb16", "ethernet", "storage", "overlay_capacity", "vbe", "edid",
                                 "usb_keyboard", "usb_mouse", "ps2_wheel", "usb_hotplug", "voodoo2", "render_rect", "x86_translate", "x86_byte", "x86_ram_mov", "x86_ram_rmw", "x86_strings", "x86_native", "x86_segments"))
    parser.add_argument("firmware", choices=("bios", "uefi"))
    parser.add_argument("arch", choices=("ia32", "x64"))
    parser.add_argument("work", type=Path)
    parser.add_argument("--build-dir", type=Path, help="Directory containing the firmware under test")
    parser.add_argument("--llvm", type=Path, default=Path("C:/Program Files/LLVM/bin"))
    parser.add_argument("--qemu", type=Path, default=Path("C:/Program Files/qemu"))
    parser.add_argument("--host-s3", action="store_true", help="Suspend the QEMU host between guest SCI events")
    parser.add_argument("--seconds", type=float, help="QEMU test deadline or recording duration")
    parser.add_argument("--svm-test", action="store_true")
    parser.add_argument("--cpu")
    parser.add_argument("--no-edid", action="store_true")
    parser.add_argument("--wgpu-memory-mib", type=int, choices=(1, 32, 64, 128),
                        help="Exercise the specified PCI workspace with render_rect")
    parser.add_argument("--wgpu-smp", action="store_true", help="Allow a physical display core to assist render_rect")
    parser.add_argument("--experimental-gen8", action="store_true", help="Check CPU fallback on a QEMU system without Cherryview")
    parser.add_argument("--smp")
    parser.add_argument("--x86-translate", action="store_true", help="Enable native execution paths for an x86 CPU fixture")
    parser.add_argument("--smt-display", action="store_true", help="Allow Voodoo2 scanout on an SMT sibling")
    graphics = parser.add_mutually_exclusive_group()
    graphics.add_argument("--virgl", action="store_true", help="Require a VirGL draw in render_rect")
    graphics.add_argument("--virgl-vga", action="store_true", help="Require a VirGL draw and visible VGA in render_rect")
    parser.add_argument("--expect", action="append", default=[])
    parser.add_argument("--nic-model", choices=("e1000", "e1000-82544gc", "e1000-82545em", "e1000e", "igb", "rtl8139", "pcnet", "i82557b", "i82559er", "i82562", "i82801"), default="e1000")
    parser.add_argument("--ethernet-link-cycle", action="store_true", help="Test transmit status after disconnect and reconnect")
    parser.add_argument("--audio-model", choices=("hda", "ac97", "usb", "none"), default="hda",
                        help="Use none to test SB16 DMA without host PCM output")
    parser.add_argument("--storage-model", choices=("ide", "ahci", "nvme", "usb"), default="ahci")
    parser.add_argument("--usb-nonzero-lun", action="store_true", help="Put the USB storage fixture on LUN 1")
    parser.add_argument("--expanded-overlay", action="store_true", help="Test the 32 MiB RAM overlay")
    parser.add_argument("--block-size", "--nvme-block-size", type=int, choices=(512, 4096), default=512)
    parser.add_argument("--ohci", action="store_true", help="Use the PCI OHCI controller for USB input or storage")
    parser.add_argument("--mixed-usb-input", choices=("xhci-keyboard", "uhci-keyboard"),
                        help="Use xHCI for one input device and UHCI for the other")
    parser.add_argument("--uhci-split", action="store_true",
                        help="Put keyboard and mouse on separate UHCI controllers")
    parser.add_argument("--uhci-model", choices=("piix3-usb-uhci", "piix4-usb-uhci"))
    parser.add_argument("--ohci-hubs", type=int, choices=range(1, 6), default=0)
    parser.add_argument("--uhci-hubs", type=int, choices=range(1, 6), default=0,
                        help="Connect UHCI storage through this many USB hubs")
    parser.add_argument("--uhci-input-hubs", type=int, choices=range(1, 6), default=0,
                        help="Connect UHCI input and any USB boot disk through shared hubs")
    parser.add_argument("--xhci-hubs", type=int, choices=range(1, 6), default=0,
                        help="Connect xHCI test devices through this many USB hubs")
    parser.add_argument("--xhci-model", choices=("qemu-xhci", "nec-usb-xhci"), default="qemu-xhci")
    parser.add_argument("--ehci-companion", action="store_true",
                        help="Test a keyboard on an EHCI port routed to its UHCI companion")
    parser.add_argument("--ehci-model", choices=("usb-ehci", "ich9-usb-ehci1"))
    parser.add_argument("--mouse-hotplug", action="store_true", help="Hotplug the mouse on an empty xHCI port")
    parser.add_argument("--xhci-mouse-first", action="store_true")
    parser.add_argument("--usb-wheel", "--xhci-wheel", action="store_true",
                        help="Run the PS/2 wheel fixture through the selected USB controller")
    parser.add_argument("--usb-keyboard-with-storage", action="store_true")
    parser.add_argument("--large-disk", action="store_true", help="Exercise the end of a sparse 2 TiB disk")
    parser.add_argument("--pci-games", "--ahci-games", action="store_true",
                        help="Expose and exercise a second AHCI disk or NVMe namespace")
    parser.add_argument("--games-block-size", type=int, choices=(512, 4096))
    args = parser.parse_args()
    if (args.virgl or args.virgl_vga) and args.fixture != "render_rect":
        parser.error("--virgl and --virgl-vga require render_rect")
    if args.ethernet_link_cycle and args.fixture != "ethernet":
        parser.error("--ethernet-link-cycle requires the ethernet fixture")
    if args.pci_games and (args.fixture != "storage" or args.storage_model not in ("ahci", "nvme") or args.large_disk):
        parser.error("--pci-games requires the small AHCI or NVMe storage fixture")
    if args.games_block_size and (not args.pci_games or args.storage_model != "nvme"):
        parser.error("--games-block-size requires the two-namespace NVMe fixture")
    if (args.wgpu_memory_mib or args.wgpu_smp) and args.fixture != "render_rect":
        parser.error("--wgpu-memory-mib and --wgpu-smp require render_rect")
    if args.usb_wheel and args.fixture != "ps2_wheel":
        parser.error("--usb-wheel requires the ps2_wheel fixture")
    silent_sb16 = args.audio_model == "none"
    if silent_sb16 and args.fixture != "sb16":
        parser.error("--audio-model none requires the sb16 fixture")
    if args.x86_translate and args.fixture not in ("x86_translate", "x86_byte", "x86_ram_mov", "x86_ram_rmw"):
        parser.error("--x86-translate requires an x86 translation fixture")
    if args.smt_display and args.fixture != "voodoo2" and not args.wgpu_smp:
        parser.error("--smt-display requires the Voodoo2 fixture or --wgpu-smp")
    if args.expanded_overlay and args.fixture != "overlay_capacity":
        parser.error("--expanded-overlay requires the overlay_capacity fixture")
    if args.large_disk and args.fixture != "storage":
        parser.error("--large-disk requires the storage fixture")
    if args.no_edid and args.fixture != "edid":
        parser.error("--no-edid requires the EDID fixture")
    if args.ehci_model and (args.fixture not in ("storage", "ata_dma") or args.storage_model != "usb"):
        parser.error("--ehci-model requires the USB disk fixture")
    if args.usb_nonzero_lun and (args.fixture != "storage" or args.storage_model != "usb"):
        parser.error("--usb-nonzero-lun requires the USB storage fixture")
    if args.usb_keyboard_with_storage and (args.fixture != "storage" or args.storage_model != "usb"):
        parser.error("--usb-keyboard-with-storage requires the USB disk fixture")
    if args.ehci_companion and (args.fixture != "storage" or args.storage_model != "usb" or
                                args.ehci_model != "ich9-usb-ehci1" or args.large_disk):
        parser.error("--ehci-companion needs the ICH9 USB storage fixture with a small disk")
    hub_audio = args.fixture in ("speaker", "sb16") and args.audio_model == "usb"
    hub_storage = args.fixture == "storage" and args.storage_model == "usb"
    hub_input = args.fixture in ("usb_keyboard", "usb_mouse", "usb_hotplug")
    if args.xhci_hubs and (args.ohci or args.uhci_model or args.mixed_usb_input or args.ehci_model or
                           not (hub_audio or hub_storage or hub_input)):
        parser.error("--xhci-hubs needs an xHCI input, USB disk or USB audio fixture")
    if args.seconds is None:
        args.seconds = 90 if args.ehci_model else 22

    if args.mouse_hotplug and args.fixture != "usb_mouse":
        parser.error("--mouse-hotplug requires the usb_mouse fixture")

    uhci_storage = args.uhci_model and args.storage_model == "usb" and args.fixture in ("storage", "ata_dma")
    if args.uhci_hubs and not uhci_storage:
        parser.error("--uhci-hubs requires UHCI storage")
    if args.uhci_input_hubs and (not args.uhci_model or args.uhci_hubs or args.uhci_split or
                                  args.mixed_usb_input or not (hub_input or args.usb_wheel or
                                  (uhci_storage and args.usb_keyboard_with_storage))):
        parser.error("--uhci-input-hubs requires a UHCI input fixture or shared UHCI disk and keyboard")
    if args.uhci_model and args.fixture not in ("usb_keyboard", "usb_mouse", "usb_hotplug") and not (args.usb_wheel or uhci_storage):
        parser.error("--uhci-model requires a USB input fixture")
    if args.uhci_split and (args.fixture != "usb_mouse" or not args.uhci_model or args.mouse_hotplug):
        parser.error("--uhci-split requires the static usb_mouse fixture and --uhci-model")
    if args.mixed_usb_input and (args.fixture != "usb_mouse" or args.mouse_hotplug or args.uhci_split):
        parser.error("--mixed-usb-input requires the static usb_mouse fixture")
    ohci_storage = args.ohci and args.storage_model == "usb" and args.fixture in ("storage", "ata_dma")
    if args.ohci_hubs and not ohci_storage:
        parser.error("--ohci-hubs requires OHCI storage")
    if args.ohci and ((args.fixture not in ("usb_mouse", "usb_keyboard", "usb_hotplug") and not args.usb_wheel
                       and not ohci_storage) or args.uhci_model or args.mixed_usb_input or args.ehci_model):
        parser.error("--ohci requires a dedicated USB input or storage fixture")
    both_input = args.uhci_split or bool(args.mixed_usb_input) or (
        args.ohci and args.fixture == "usb_mouse" and not args.mouse_hotplug
    )
    if args.host_s3 and args.fixture != "acpi_events":
        parser.error("--host-s3 requires acpi_events")
    args.work.mkdir(parents=True, exist_ok=False)
    image = make_image(args.fixture, args.work, args.llvm, args.qemu, args.large_disk,
                       args.mouse_hotplug, both_input, args.ehci_companion, args.storage_model,
                       silent_sb16, args.wgpu_memory_mib or 1, pci_games=args.pci_games,
                       ethernet_link_cycle=args.ethernet_link_cycle)
    games_image = None
    if args.pci_games:
        games_image = args.work / "games.img"
        games_data = bytearray(1024 * 1024)
        games_data[8 * 512:8 * 512 + 4] = b"GAME"
        games_data[10 * 512:10 * 512 + 4] = b"B68B"
        games_image.write_bytes(games_data)
        original_games = hashlib.sha256(games_data).digest()
    payload = args.work / "test.pak"
    vm = args.work / "vm"
    options = {
        "optical": "--atapi-cd", "speaker": "--audio", "sb16": "--audio", "ethernet": "--ethernet",
        "usb_keyboard": "--usb-keyboard", "usb_mouse": "--usb-mouse", "usb_hotplug": "--usb-keyboard",
        "voodoo2": "--voodoo2", "render_rect": "--render-rectangles",
    }
    python = sys.executable
    if args.host_s3:
        run(python, NATIVE / "payload.py", payload, "--hdd", image)
    elif args.fixture == "chs255":
        original = hashlib.sha256(image.read_bytes()).digest()
        run(python, NATIVE / "payload.py", payload, "--ide-companions")
    elif args.fixture == "overlay_capacity":
        original = hashlib.sha256(image.read_bytes()).digest()
        mode = ("--large-disk-overlay",) if args.expanded_overlay else ()
        run(python, NATIVE / "payload.py", payload, "--ide-companions", *mode)
    elif args.fixture == "storage":
        original = hashlib.sha256(image.read_bytes()).digest()
        keyboard = ["--usb-keyboard"] if args.usb_keyboard_with_storage or args.ehci_companion else []
        source = "--ide-companions" if args.storage_model == "ide" else f"--{args.storage_model}-companion"
        if args.pci_games:
            source = f"--{args.storage_model}-companions"
        run(python, NATIVE / "payload.py", payload, source, *keyboard)
    elif args.fixture == "ata_dma":
        original = hashlib.sha256(image.read_bytes()).digest()
        source = "--ide-companions" if args.storage_model == "ide" else f"--{args.storage_model}-companion"
        run(python, NATIVE / "payload.py", payload, source, "--guest-profile", "nt5")
    elif args.fixture == "nt5_cpu":
        run(python, NATIVE / "payload.py", payload, "--floppy", image, "--guest-profile", "nt5")
    else:
        option = [options[args.fixture]] if args.fixture in options and not silent_sb16 else []
        if args.fixture in ("speaker", "sb16") and args.audio_model == "usb":
            option = ["--usb-audio"]
        if both_input:
            option.append("--usb-keyboard")
        if args.x86_translate:
            option.append("--x86-translate")
        if args.usb_wheel:
            option.append("--usb-mouse")
        if args.smt_display:
            option.append("--smt-display")
        if args.experimental_gen8:
            option.append("--experimental-gen8")
        if args.wgpu_memory_mib:
            option += ["--wgpu-memory-mib", str(args.wgpu_memory_mib)]
        if args.wgpu_smp:
            option.append("--wgpu-smp")
        run(python, NATIVE / "payload.py", payload, "--floppy", image, *option)

    extra = []
    if args.fixture == "acpi":
        extra = ["--expect", "guest ACPI tables and PM I/O OK"]
    elif args.fixture == "acpi_timer":
        extra = ["--wait-for", "guest PM timer wake OK", "--expect", "guest PM timer wake OK"]
    elif args.fixture == "acpi_s5":
        extra = ["--guest-s5-test", "--expect", "Fenix86: guest S5 requested host shutdown"]
    elif args.fixture == "apm_off":
        extra = ["--guest-s5-test", "--expect", "Fenix86: guest APM requested host shutdown"]
    elif args.fixture == "legacy_off":
        extra = ["--legacy-off-test", "--expect", "Fenix86: host power cancelled"]
    elif args.fixture == "acpi_events":
        extra = ["--acpi-button-test", "--expect", "Fenix86: ACPI SCI events armed",
                 "--expect", "guest host SCI delivery OK"]
        if args.host_s3:
            extra.append("--host-s3")
    elif args.fixture == "fpu_rounding":
        extra = ["--wait-for", "guest x87 integral rounding ", "--expect", "guest x87 integral rounding OK"]
    elif args.fixture == "fpu_i64":
        extra = ["--wait-for", "guest x87 signed integer transfers ",
                 "--expect", "guest x87 signed integer transfers OK"]
    elif args.fixture in ("x86_translate", "x86_byte"):
        expected = ("guest x86 register blocks and self-modification" if args.fixture == "x86_translate"
                    else "guest x86 byte registers and flags")
        extra = ["--wait-for", "guest x86 register blocks" if args.fixture == "x86_translate"
                 else expected, "--expect", expected + " OK"]
        if args.x86_translate:
            extra += ["--expect", "Fenix86: translated 16-bit guest x86 block executed",
                      "--expect", "Fenix86: translated 32-bit guest x86 block executed"]
    elif args.fixture == "x86_native":
        extra = ["--wait-for", "guest native ALU ", "--expect", "guest native ALU OK",
                 "--expect", "Fenix86: translated 32-bit guest x86 block executed"]
    elif args.fixture == "x86_strings":
        extra = ["--wait-for", "REP strings ", "--expect", "REP strings OK"]
    elif args.fixture == "x86_segments":
        extra = ["--wait-for", "Segment test ", "--expect", "Segment test OK"]
    elif args.fixture == "x86_ram_mov":
        extra = ["--wait-for", "MOV test ", "--expect", "MOV test OK"]
        if args.x86_translate:
            extra += ["--expect", "Fenix86: fast guest RAM MOV executed"]
    elif args.fixture == "x86_ram_rmw":
        extra = ["--wait-for", "RMW test ", "--expect", "RMW test OK"]
        if args.x86_translate:
            extra += ["--expect", "Fenix86: fast guest RAM INC/DEC executed"]
    elif args.fixture == "rtc":
        extra = ["--wait-for", "guest RTC ", "--expect", "guest RTC periodic IRQ OK"]
    elif args.fixture == "ata_dma":
        extra = ["--companion", image.resolve(), "--storage", args.storage_model,
                 "--block-size", str(args.block_size),
                 "--wait-for", "guest IDE DMA read, write, errors and reset OK",
                 "--expect", "guest IDE DMA read, write, errors and reset OK",
                 "--expect", "Fenix86: guest IDE DMA transfer completed"]
        if args.storage_model == "ahci":
            extra += ["--expect", "Fenix86: AHCI batched read completed"]
        elif args.storage_model == "ide":
            extra += ["--expect", "Fenix86: PATA multi-sector read completed"]
        elif args.block_size == 512:
            transport = "NVMe" if args.storage_model == "nvme" else "USB mass storage"
            extra += ["--expect", f"Fenix86: {transport} multi-block read completed"]
        if args.ehci_model:
            extra += ["--ehci-model", args.ehci_model, "--expect", "Fenix86: EHCI USB boot storage ready"]
    elif args.fixture == "chs255":
        extra = ["--companion", image.resolve(), "--storage", "ide", "--companion-format", "qcow2",
                 "--wait-for", "translated CHS 255 read ", "--expect", "translated CHS 255 read OK"]
    elif args.fixture == "nt5_cpu":
        extra = ["--expect", "guest NT5 CPU firmware queries OK"]
    elif args.fixture == "vbe":
        complete = "guest VBE 1024x768 RGB565 linear framebuffer OK"
        extra = ["--wait-for", complete, "--expect", complete]
    elif args.fixture == "edid":
        expected = "guest EDID unavailable" if args.no_edid else "guest EDID checksum OK"
        extra = ["--wait-for", "guest EDID ", "--expect", expected]
        if args.no_edid:
            extra.append("--no-edid")
        else:
            extra += ["--expect", "Fenix86: guest monitor EDID available"]
    elif args.fixture == "render_rect":
        extra = ["--wait-for", "guest F86GCU rectangles and triangles ",
                 "--expect", "guest F86GCU rectangles and triangles OK",
                 "--expect", "Fenix86: F86GCU rectangle backend uses native CPU"]
        if args.experimental_gen8 and not (args.virgl or args.virgl_vga):
            extra += ["--expect", "guest synchronous F86GCU completion OK",
                      "--expect", "guest F86GCU untextured batch OK"]
        if args.virgl_vga:
            extra += ["--expect", "Fenix86: framebuffer written"]
        if args.virgl or args.virgl_vga:
            profile = "--virgl-vga" if args.virgl_vga else "--virgl"
            extra += [profile, "--expect", "Fenix86: VirGL completed F86GCU color fill",
                      "--expect", "Fenix86: VirGL completed F86GCU flat triangle",
                      "--expect", "Fenix86: VirGL completed F86GCU textured triangle",
                      "--expect", "Fenix86: VirGL completed F86GCU perspective texture",
                      "--expect", "Fenix86: VirGL sampled F86GCU texture alpha",
                      "--expect", "Fenix86: VirGL filtered F86GCU texture bilinearly",
                      "--expect", "Fenix86: VirGL completed F86GCU texture batch",
                      "--expect", "Fenix86: VirGL completed F86GCU large texture batch",
                      "--expect", "Fenix86: VirGL composited F86GCU batch color on GPU",
                      "--expect", "Fenix86: VirGL alpha-tested F86GCU shared color on GPU",
                      "--expect", "Fenix86: VirGL blended F86GCU batch RGB565 on GPU",
                      "--expect", "Fenix86: VirGL synchronized F86GCU resident color window",
                      "--expect", "guest mixed fallback batch matches ordered singles",
                      "--expect", "guest resident queue flush matches ordered texture changes",
                      "--expect", "Fenix86: VirGL resident texture cache hit",
                      "--expect", "Fenix86: VirGL reused a resident texture slot",
                      "--expect", "guest ordered resident texture cache matches CPU",
                      "--expect", "guest wide resident point and bilinear exact",
                      "--expect", "Fenix86: VirGL kept a scaled affine texture resident",
                      "--expect", "guest full-size scaled affine textures match CPU",
                      "--expect", "Fenix86: VirGL completed F86GCU wide synchronous triangle",
                      "--expect", "guest wide synchronous point bilinear and flat match CPU",
                      "--expect", "guest resident flat and textured draws preserve order and completion",
                      "--expect", "guest resident zero-area descriptors preserve pixels and completion",
                      "--expect", "Fenix86: VirGL shading completed with F86GCU depth composition"]
    elif args.fixture == "voodoo2":
        extra = ["--wait-for", "Voodoo2 draw", "--expect", "Voodoo2 draw OK",
                 "--inject", "shift:1.5"]
    elif args.fixture == "usb_keyboard":
        extra = ["--xhci-keyboard", "--xhci-model", args.xhci_model,
                 "--wait-for", "guest USB keyboard fixture ready",
                 "--expect", "guest USB keyboard keys OK"]
        if args.xhci_mouse_first:
            extra += ["--xhci-mouse-first"]
        extra += ["--inject", "b:0.2"] * 20
        extra += ["--inject", "shift-b:0.25", "--inject", "c 1400:1.6"]
    elif args.fixture == "ps2_wheel":
        extra = ["--ps2-wheel", "--wait-for", "guest legacy PS/2 mouse ready",
                 "--expect", "guest PS/2 wheel OK"]
        if args.usb_wheel:
            controller = "OHCI" if args.ohci else "UHCI" if args.uhci_model else "xHCI"
            extra += ["--xhci-mouse", "--xhci-model", args.xhci_model,
                      "--expect", f"Fenix86: {controller} relative mouse wheel enabled"]
        else:
            extra += ["--expect", "Fenix86: PS/2 mouse wheel enabled"]
    elif args.fixture == "usb_mouse":
        extra = ["--xhci-model", args.xhci_model, "--wait-for", "guest USB mouse fixture ready"]
        if args.mouse_hotplug:
            extra += ["--xhci-mouse-hotplug", "--expect", "guest USB mouse hotplug OK"]
        else:
            extra += ["--xhci-mouse", "--mouse-move", "10", "-5", "--expect", "guest USB mouse movement OK"]
            if both_input:
                extra += ["--xhci-keyboard", "--inject", "b:1.0",
                          "--expect", "guest USB mouse and keyboard OK"]
                if args.uhci_split:
                    extra.append("--uhci-split")
                elif args.mixed_usb_input:
                    extra += ["--mixed-usb-input", args.mixed_usb_input]
    elif args.fixture == "usb_hotplug":
        extra = ["--xhci-keyboard-hotplug", "--xhci-model", args.xhci_model,
                 "--wait-for", "guest USB hotplug fixture ready",
                 "--expect", "guest USB hotplug cycle OK"]
    elif args.fixture == "optical":
        iso = args.work / "test.iso"
        blocks = bytearray(24 * 2048)
        blocks[16 * 2048:16 * 2048 + 7] = b"\x01CD001\x01"
        iso.write_bytes(blocks)
        extra = ["--cd", iso, "--expect", "guest CD read OK"]
    elif silent_sb16:
        complete = "guest SB16 silent DMA completed three blocks"
        extra = ["--wait-for", complete, "--expect", complete]
    elif args.fixture in ("speaker", "sb16"):
        backend = "USB Audio Class 1" if args.audio_model == "usb" else args.audio_model.upper()
        extra = [f"--{args.audio_model}-wav", "--expect", f"Fenix86: {backend} analog PCM started"]
        if args.audio_model == "usb":
            extra += ["--expect", "Fenix86: xHCI USB audio packet delivered"]
        if args.fixture == "sb16":
            extra += ["--expect", "guest SB16 DMA IRQ OK"]
    elif args.fixture == "ethernet":
        drivers = {"e1000": "Intel 82540EM", "e1000-82544gc": "Intel 82544GC",
                   "e1000-82545em": "Intel 82545EM", "e1000e": "Intel 82574L",
                   "igb": "Intel 82576", "rtl8139": "Realtek RTL8139", "pcnet": "AMD PCnet",
                   "i82557b": "Intel PRO/100", "i82559er": "Intel PRO/100",
                   "i82562": "Intel PRO/100", "i82801": "Intel PRO/100"}
        extra = ["--ethernet", "--nic-model", args.nic_model,
                 "--expect", f"Fenix86: {drivers[args.nic_model]} Ethernet attached"]
        if args.ethernet_link_cycle:
            extra += ["--ethernet-link-cycle"]
        else:
            extra += ["--wait-for", "guest ARP reply ", "--expect", "guest ARP reply OK"]
    elif args.fixture == "overlay_capacity":
        outcome = "expanded OK" if args.expanded_overlay else "default limit OK"
        extra = ["--companion", image.resolve(), "--storage", "ide",
                 "--wait-for", "guest disk overlay capacity ",
                 "--expect", "guest disk overlay capacity " + outcome]
    elif args.fixture == "storage":
        extra = ["--companion", image.resolve(), "--storage", args.storage_model,
                 "--companion-format", "qcow2" if args.large_disk else "raw",
                 "--block-size", str(args.block_size), "--xhci-model", args.xhci_model,
                 "--wait-for", "guest disk read and overlay OK",
                 "--expect", "guest disk read and overlay OK"]
        if games_image:
            transport = "AHCI" if args.storage_model == "ahci" else "NVMe"
            extra += ["--games", games_image.resolve(),
                      "--expect", f"Fenix86: {transport} games companion attached"]
            if args.games_block_size:
                extra += ["--games-block-size", str(args.games_block_size)]
        if args.usb_nonzero_lun:
            extra += ["--usb-nonzero-lun", "--expect", "Fenix86: USB mass storage selected a nonzero LUN"]
        if args.ehci_companion:
            extra += ["--ehci-companion", "--expect", "guest companion keyboard reconnected and disk read OK"]
        elif args.usb_keyboard_with_storage:
            extra += ["--xhci-keyboard", "--inject", "b:1",
                      "--expect", "guest USB keyboard and disk OK"]
        if args.ehci_model:
            extra += ["--ehci-model", args.ehci_model, "--expect", "Fenix86: EHCI USB boot storage ready"]

    if args.xhci_hubs:
        extra += ["--xhci-hubs", str(args.xhci_hubs), "--expect", "Fenix86: xHCI USB 2 hub ready"]
    if args.ohci:
        extra += ["--ohci", "--expect", "Fenix86: OHCI schedule ready"]
    if args.ohci_hubs:
        extra += ["--ohci-hubs", str(args.ohci_hubs), "--expect", "Fenix86: OHCI USB disk behind hub ready"]
    elif ohci_storage:
        extra += ["--expect", "Fenix86: OHCI USB disk ready"]
    if args.uhci_hubs:
        extra += ["--uhci-hubs", str(args.uhci_hubs)]
    if args.uhci_input_hubs:
        extra += ["--uhci-input-hubs", str(args.uhci_input_hubs)]
    if uhci_storage:
        disk_path = " behind hub" if args.uhci_hubs or args.uhci_input_hubs else ""
        extra += ["--expect", f"Fenix86: UHCI USB disk{disk_path} ready"]
    if args.uhci_model:
        extra += ["--uhci-model", args.uhci_model, "--expect", "Fenix86: UHCI frame schedule ready"]
    if args.svm_test:
        extra.append("--svm-test")
    if args.cpu:
        extra += ["--cpu", args.cpu]
    if args.smp:
        extra += ["--smp", args.smp]
    for marker in args.expect:
        extra += ["--expect", marker]
    if args.build_dir:
        extra += ["--build-dir", str(args.build_dir.resolve())]
    run(python, NATIVE / "smoke.py", args.firmware, args.arch, vm,
        "--qemu", args.qemu, "--payload", payload, "--seconds", str(args.seconds), *extra)
    if args.fixture in ("speaker", "sb16") and not silent_sb16:
        check_pcm(vm / "audio.wav")
    if args.fixture == "voodoo2":
        check_voodoo_scanout(vm / "screen.ppm")
    if args.fixture in ("storage", "ata_dma", "chs255", "overlay_capacity"):
        if hashlib.sha256(image.read_bytes()).digest() != original:
            raise AssertionError("the backing image changed")
        if games_image and hashlib.sha256(games_image.read_bytes()).digest() != original_games:
            raise AssertionError("the second backing image changed")
        overlays = list(vm.glob("*.qcow2"))
        if len(overlays) != (2 if games_image else 1):
            raise AssertionError("unexpected QEMU storage overlay count")
        for overlay in overlays:
            mapping = subprocess.check_output(
                [args.qemu / "qemu-img.exe", "map", "--output=json", overlay]
            )
            if any(region["depth"] == 0 and region["present"] for region in json.loads(mapping)):
                raise AssertionError("guest writes escaped the Fenix86 RAM overlay")


if __name__ == "__main__":
    main()

