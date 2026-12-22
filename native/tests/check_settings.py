#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify that the native OSD saves settings and reapplies them on a fresh boot."""
import argparse
import shutil
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

NATIVE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(NATIVE))
from smoke import OUTPUT, Monitor, wait_serial
from check import make_image


def run(*args):
    subprocess.run(args, check=True)


def boot(work, firmware, args, disk, payload, guest=None, restore=False, save=False,
         wgpu_mib=None, audio_route=None, route_keys=()):
    work.mkdir()
    qemu = args.qemu.resolve()
    arch = args.arch
    kind = "x86_64" if arch == "x64" else "i386"
    cpu = "qemu64" if arch == "x64" else "qemu32"
    roms = qemu / "share"
    command = [
        qemu / f"qemu-system-{kind}.exe", "-L", roms, "-machine", "pc,accel=tcg,i8042=off",
        "-cpu", cpu, "-m", "512M", "-nic", "none", "-display", args.display, "-monitor", "none",
        "-qmp", "stdio", "-serial", "file:serial.log", "-no-reboot",
        "-device", "qemu-xhci,id=xhci", "-device", "usb-kbd,bus=xhci.0,port=1",
        "-device", "usb-mouse,bus=xhci.0,port=2",
    ]
    if audio_route is not None:
        command += ["-audiodev", "wav,id=analog,path=audio.wav", "-device", "intel-hda",
                    "-device", "hda-output,audiodev=analog"]
    if args.settings_controller == "ahci":
        command += [
            "-device", "ich9-ahci,id=sata",
            "-drive", f"if=none,id=prefs,format=raw,cache=writethrough,file={disk}",
            "-device", "ide-hd,bus=sata.0,drive=prefs",
        ]
        if guest is not None:
            command += [
                "-drive", f"if=none,id=guestdisk,format=raw,file={guest}",
                "-device", "ide-hd,bus=sata.1,drive=guestdisk",
            ]
    else:
        command += ["-drive",
                    f"if=ide,index={args.settings_index},format=raw,cache=writethrough,file={disk}"]
    if firmware == "bios":
        run(sys.executable, NATIVE / "bios-image.py", arch, work / "boot.img", "--payload", payload,
            "--bios-dir", args.build_dir.resolve())
        command += ["-drive", "if=ide,index=0,format=raw,snapshot=on,file=boot.img"]
    else:
        efi = work / "esp/EFI/BOOT"
        efi.mkdir(parents=True)
        file = f"boot{arch}.efi"
        shutil.copyfile(args.build_dir / file, efi / file.upper())
        shutil.copyfile(payload, work / "esp/FENIX86.PAK")
        shutil.copyfile(roms / "edk2-i386-vars.fd", work / "vars.fd")
        command += [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={roms}/edk2-{kind}-code.fd",
            "-drive", "if=pflash,format=raw,unit=1,file=vars.fd",
            "-drive", "if=ide,index=0,format=vvfat,snapshot=on,file=fat:esp",
        ]
    with (work / "qemu.log").open("w") as errors:
        vm = subprocess.Popen(command, cwd=work, text=True, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=errors)
        try:
            monitor = Monitor(vm)
            serial = work / "serial.log"
            if wgpu_mib is None:
                ready = "guest USB mouse fixture ready"
            elif wgpu_mib == 0:
                ready = "guest F86GCU disabled, 8 MiB VGA OK"
            else:
                ready = "guest F86GCU rectangles and triangles OK"
            wait_serial(vm, serial, ready, 95)
            wait_serial(vm, serial, "Fenix86: settings disk ready", 20)
            if args.settings_controller == "ahci":
                wait_serial(vm, serial, "Fenix86: SATA settings disk selected", 10)
            if guest is not None:
                wait_serial(vm, serial, "Fenix86: AHCI companion attached", 10)
            if restore:
                wait_serial(vm, serial, "Fenix86: saved settings restored", 10)
            if audio_route is not None:
                logs = serial.read_bytes()
                analog = b"Fenix86: HDA analog PCM started" in logs
                display_probe = b"Fenix86: compatible HDMI/DisplayPort audio endpoint unavailable" in logs
                if (analog, display_probe) != audio_route:
                    raise AssertionError(f"unexpected host audio route in {work}")
            if restore and wgpu_mib is None and audio_route is None:
                # The fixture requests (10, 5) in the guest. Send 80% of that.
                monitor.call("human-monitor-command", **{"command-line": "mouse_move 8 -4"})
                wait_serial(vm, serial, "guest USB mouse movement OK", 10)
            if save:
                def key(value):
                    monitor.call("human-monitor-command", **{"command-line": "sendkey " + value})
                    time.sleep(0.3)

                key("meta_l-f11")
                wait_serial(vm, serial, "Fenix86: OSD opened", 15)
                if audio_route is not None:
                    for value in ("up", *route_keys):
                        key(value)
                    monitor.call("screendump", filename="settings-audio-before-save.ppm")
                elif wgpu_mib == 64:
                    # Leaving without saving discards the pending choice.
                    for value in ("pgup", "left", "esc", "meta_l-f11", "left"):
                        key(value)
                    monitor.call("screendump", filename="settings-gpu-before-save.ppm")
                elif wgpu_mib == 32:
                    for value in ("pgup", "left", "left"):
                        key(value)
                else:
                    for value in ("tab", "right"):
                        key(value)
                key("ret")
                wait_serial(vm, serial, "Fenix86: settings saved and verified", 20)
                monitor.call("screendump", filename="settings-saved.ppm")
            monitor.call("quit")
            vm.wait(timeout=10)
        finally:
            if vm.poll() is None:
                vm.terminate()
                vm.wait(timeout=10)


def record(buffer, index, generation, speed):
    raw = buffer[index * 512:(index + 1) * 512]
    if (raw[:8] != b"B86CFG01" or struct.unpack_from("<I", raw, 8)[0] != generation or
            struct.unpack_from("<H", raw, 12 + 2 * 14)[0] != speed or
            zlib.crc32(raw[:508]) != struct.unpack_from("<I", raw, 508)[0]):
        raise AssertionError(f"unexpected settings record in sector {index}")


def check_wgpu(work, args, settings, initial):
    alternate = "bios" if args.firmware == "uefi" else "uefi"
    for label, firmware, mib in (("first-save", args.firmware, 64),
                                 ("cross-firmware", alternate, 32),
                                 ("disabled", args.firmware, 0)):
        files = work / f"fixture-{mib}"
        files.mkdir()
        floppy = make_image("render_rect", files, args.llvm.resolve(), args.qemu,
                            False, False, False, False, "ide", wgpu_memory_mib=mib)
        payload = files / "guest.pak"
        run(sys.executable, NATIVE / "payload.py", payload, "--floppy", floppy,
            "--usb-keyboard", "--settings-disk", "--render-rectangles", "--wgpu-memory-mib", "64")
        boot(work / label, firmware, args, settings, payload, restore=(mib != 64),
             save=(mib != 0), wgpu_mib=mib)
    saved = settings.read_bytes()
    record(saved, 1, 1, 100)
    record(saved, 2, 2, 100)
    choice_offset = 12 + 2 * 16
    if (saved[512 + choice_offset] != 32 or saved[1024 + choice_offset] != 255 or
            saved[:512] != initial[:512] or saved[1536:] != initial[1536:]):
        raise AssertionError("unexpected F86GCU setting or unrelated sector change")
    print(f"{args.arch} {args.settings_controller}: verified F86GCU 64 MiB, 32 MiB and off across firmware")


def check_audio(work, args, settings, initial):
    fixture = work / "fixture"
    fixture.mkdir()
    floppy = make_image("usb_mouse", fixture, args.llvm.resolve(), args.qemu,
                        False, False, False, False, "ide")
    payload = work / "audio.pak"
    run(sys.executable, NATIVE / "payload.py", payload, "--floppy", floppy,
        "--usb-keyboard", "--usb-mouse", "--settings-disk", "--audio", "--display-audio")
    alternate = "bios" if args.firmware == "uefi" else "uefi"
    choices = (("automatic", args.firmware, (True, True), ("right",)),
               ("analog", alternate, (True, False), ("left", "left")),
               ("off", args.firmware, (False, False), ("left",)),
               ("hdmi", alternate, (False, True), ()))
    for label, firmware, route, keys in choices:
        boot(work / label, firmware, args, settings, payload, restore=label != "automatic",
             save=bool(keys), audio_route=route, route_keys=keys)
    saved = settings.read_bytes()
    record(saved, 1, 3, 100)
    record(saved, 2, 2, 100)
    route_offset = 12 + 2 * 16 + 1
    if (saved[512 + route_offset] != 2 or saved[1024 + route_offset] != 3 or
            saved[:512] != initial[:512] or saved[1536:] != initial[1536:]):
        raise AssertionError("unexpected audio route or unrelated sector change")
    print(f"{args.arch} {args.settings_controller}: verified automatic, analog, off and HDMI-only routing")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", choices=("bios", "uefi"), help="Firmware used for the first save")
    parser.add_argument("arch", choices=("ia32", "x64"))
    parser.add_argument("work", type=Path)
    parser.add_argument("--settings-index", choices=(2, 3), default=3, type=int)
    parser.add_argument("--settings-controller", choices=("ide", "ahci"), default="ide")
    parser.add_argument("--with-ahci-guest", action="store_true")
    parser.add_argument("--wgpu", action="store_true",
                        help="Save the F86GCU workspace and check the guest's PCI aperture on reboot")
    parser.add_argument("--audio-output", action="store_true", help="Verify saved host audio routing")
    parser.add_argument("--display", default="none", help="QEMU display backend")
    parser.add_argument("--build-dir", type=Path, default=OUTPUT, help="Directory containing the firmware under test")
    parser.add_argument("--qemu", type=Path, default=Path("C:/Program Files/qemu"))
    parser.add_argument("--llvm", type=Path, default=Path("C:/Program Files/LLVM/bin"))
    args = parser.parse_args()
    if args.with_ahci_guest and args.settings_controller != "ahci":
        parser.error("--with-ahci-guest requires --settings-controller ahci")
    if (args.wgpu or args.audio_output) and args.with_ahci_guest:
        parser.error("the F86GCU and audio fixtures boot from floppy")
    if args.wgpu and args.audio_output:
        parser.error("choose either --wgpu or --audio-output")
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    settings = work / "settings.img"
    run(sys.executable, NATIVE / "settings-image.py", settings)
    initial = settings.read_bytes()
    if args.wgpu:
        check_wgpu(work, args, settings, initial)
        return
    if args.audio_output:
        check_audio(work, args, settings, initial)
        return
    obj, binfile, floppy = (work / name for name in ("fixture.obj", "fixture.bin", "floppy.img"))
    llvm = args.llvm.resolve()
    run(llvm / "clang.exe", "--target=i386-unknown-none-elf", "-c", NATIVE / "tests/usb_mouse.S", "-o", obj)
    run(llvm / "ld.lld.exe", "-m", "elf_i386", "--image-base=0", "-Ttext=0x7c00",
        "--oformat=binary", obj, "-o", binfile)
    guest = None
    if args.with_ahci_guest:
        guest = work / "guest.img"
        guest_data = binfile.read_bytes().ljust(4 * 1024 * 1024, b"\0")
        guest.write_bytes(guest_data)
        medium = ["--ahci-companion"]
    else:
        floppy.write_bytes(binfile.read_bytes().ljust(1440 * 1024, b"\0"))
        medium = ["--floppy", floppy]
    payload = work / "guest.pak"
    run(sys.executable, NATIVE / "payload.py", payload, *medium,
        "--usb-keyboard", "--usb-mouse", "--settings-disk")

    alternate = "bios" if args.firmware == "uefi" else "uefi"
    boot(work / "first-save", args.firmware, args, settings, payload, guest, save=True)
    first = settings.read_bytes()
    record(first, 1, 1, 125)
    boot(work / "cross-firmware", alternate, args, settings, payload, guest, restore=True, save=True)
    second = settings.read_bytes()
    record(second, 1, 1, 125)
    record(second, 2, 2, 150)
    if second[:512] != initial[:512] or second[1536:] != initial[1536:]:
        raise AssertionError("the settings save changed an unrelated sector")
    with settings.open("r+b") as disk:
        disk.seek(2 * 512 + 508)
        disk.write(bytes([second[2 * 512 + 508] ^ 0x80]))
    boot(work / "older-record-recovery", args.firmware, args, settings, payload, guest, restore=True)
    if guest is not None and guest.read_bytes() != guest_data:
        raise AssertionError("the settings save changed the guest SATA disk")
    print(f"{args.arch} {args.settings_controller}: settings save, cross-firmware restore "
          "and corrupt-record recovery verified")


if __name__ == "__main__":
    main()
