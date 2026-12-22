#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run Fenix86 in QEMU TCG using a disposable boot image and optional image overlays."""

import argparse
import atexit
import os
import json
import queue
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / "efi/build/native-laptop"
MARKERS = [b"Fenix86: host time advanced", b"Fenix86: runtime ready"]


def test_lid_ssdt():
    """A synthetic ACPI lid (PNP0C0D) with a constant open state."""
    import struct

    # Device (BTLD) { Name (_HID, "PNP0C0D") Method (_LID) { Return (One) } }
    hid = b"\x08_HID\x0dPNP0C0D\0"
    lid = b"\x14\x08_LID\x00\xa4\x01"
    device = b"BTLD" + hid + lid
    aml = b"\x5b\x82" + bytes([len(device) + 1]) + device
    header = struct.pack("<4sIBB6s8sI4sI", b"SSDT", 36 + len(aml), 2, 0,
                         b"FENX86", b"SCI_TEST", 1, b"BARE", 1)
    table = bytearray(header + aml)
    table[9] = (-sum(table)) & 255
    return table


class Monitor:
    def __init__(self, vm):
        self.vm = vm
        self.replies = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()
        if "QMP" not in self.replies.get(timeout=10):
            raise RuntimeError("missing QMP greeting")
        self.call("qmp_capabilities")

    def _read(self):
        for line in self.vm.stdout:
            self.replies.put(json.loads(line))
        self.replies.put({"eof": True})

    def call(self, operation, **arguments):
        print(json.dumps({"execute": operation, "arguments": arguments}),
              file=self.vm.stdin, flush=True)
        while True:
            reply = self.replies.get(timeout=10)
            if "return" in reply:
                return reply["return"]
            if "error" in reply or "eof" in reply:
                raise RuntimeError(reply)


def exercise_host_sleep(vm, monitor, log, timeout):
    def keys(*names):
        for name in names:
            monitor.call("human-monitor-command", **{"command-line": f"sendkey {name} 80"})
            time.sleep(.35)

    wait_serial(vm, log, "Fenix86: host S3 available", timeout)
    keys("meta_l-f11")
    wait_serial(vm, log, "Fenix86: OSD opened", timeout)
    keys("tab", "tab", "tab", "tab", "up", "up", "ret")
    wait_serial(vm, log, "Fenix86: power OSD opened", timeout)
    keys("ret")
    wait_serial(vm, log, "Fenix86: entering host S3", timeout)
    deadline = time.monotonic() + timeout
    while monitor.call("query-status")["status"] != "suspended":
        if time.monotonic() >= deadline:
            raise TimeoutError("QEMU failed to suspend")
        time.sleep(.05)
    monitor.call("system_wakeup")
    wait_serial(vm, log, "Fenix86: resumed from host S3", timeout)
    wait_serial(vm, log, "Fenix86: PS/2 reinitialized after S3", timeout)
    keys("esc", "esc")
    wait_serial(vm, log, "Fenix86: OSD closed", timeout)
    if log.read_bytes().count(b"guest waiting for host SCI") != 1:
        raise AssertionError("guest restarted during host S3")


def regular_file(parser, path):
    path = path.resolve(strict=True)
    if not path.is_file():
        parser.error(f"expected a regular image file: {path}")
    return path


def wait_serial(vm, path, marker, timeout, count=1, poll_interval=0.02):
    deadline = time.monotonic() + timeout
    needle = marker.encode()
    while vm.poll() is None and time.monotonic() < deadline:
        if path.exists() and path.read_bytes().count(needle) >= count:
            return
        time.sleep(poll_interval)
    exit_code = vm.poll()
    if exit_code is not None:
        raise RuntimeError(f"QEMU exited with 0x{exit_code & 0xffffffff:08x} before {marker!r}; serial log: {path}")
    raise RuntimeError(f"Timed out waiting for {marker!r} in {path}")


def wait_required_serial(vm, path, required, timeout):
    deadline = time.monotonic() + timeout
    pending = required
    while vm.poll() is None and time.monotonic() < deadline:
        serial = path.read_bytes() if path.exists() else b""
        pending = [marker for marker in pending if marker not in serial]
        if not pending:
            return
        time.sleep(0.02)
    raise RuntimeError(f"QEMU did not reach required serial markers {pending!r}: {path}")


def keyboard_hotplug(vm, monitor, log, bus, controller, port):
    for attempt in range(1, 11):
        name = f"hot-keyboard-{attempt}"
        monitor.call("device_add", driver="usb-kbd", id=name, bus=bus, port=port)
        wait_serial(vm, log, f"Fenix86: {controller} boot keyboard ready", 12, attempt)
        key = {"type": "qcode", "data": "b"}
        monitor.call("input-send-event", events=[{"type": "key", "data": {"down": True, "key": key}}])
        wait_serial(vm, log, "guest USB hotplug key OK", 12, attempt)
        monitor.call("input-send-event", events=[{"type": "key", "data": {"down": False, "key": key}}])
        if attempt == 10:
            break
        key = {"type": "qcode", "data": "shift"}
        monitor.call("input-send-event", events=[{"type": "key", "data": {"down": True, "key": key}}])
        wait_serial(vm, log, "guest USB hotplug shift held", 12, attempt)
        monitor.call("device_del", id=name)
        wait_serial(vm, log, "guest USB hotplug shift released", 12, attempt)
    wait_serial(vm, log, "guest USB hotplug cycle OK", 12)


def mouse_hotplug(vm, monitor, log, bus, controller, port):
    for attempt in range(1, 3):
        name = f"hot-mouse-{attempt}"
        monitor.call("device_add", driver="usb-mouse", id=name, bus=bus, port=port)
        wait_serial(vm, log, f"Fenix86: {controller} boot mouse ready", 12, attempt)
        if attempt == 1:
            monitor.call("human-monitor-command", **{"command-line": "mouse_move 10 -5"})
            wait_serial(vm, log, "guest USB mouse movement OK", 12)
        left_down = {"type": "btn", "data": {"down": True, "button": "left"}}
        monitor.call("input-send-event", events=[left_down])
        wait_serial(vm, log, "guest USB mouse button held", 12, attempt)
        monitor.call("device_del", id=name)
        wait_serial(vm, log, "guest USB mouse button released", 12, attempt)
    wait_serial(vm, log, "guest USB mouse hotplug OK", 12)


def ps2_wheel(vm, monitor, log):
    def click(button):
        monitor.call("input-send-event", events=[
            {"type": "btn", "data": {"button": button, "down": pressed}}
            for pressed in (True, False)
        ])

    # This movement must be the first legacy packet, even after a wheel click.
    click("wheel-up")
    monitor.call("human-monitor-command", **{"command-line": "mouse_move 10 -5"})
    wait_serial(vm, log, "guest PS/2 wheel ready", 10)
    click("wheel-up")
    wait_serial(vm, log, "guest PS/2 wheel up OK", 10)
    click("wheel-down")
    wait_serial(vm, log, "guest PS/2 wheel OK", 10)


def companion_keyboard(vm, monitor, log):
    def key_event(name, down):
        key = {"type": "qcode", "data": name}
        monitor.call("input-send-event", events=[{"type": "key", "data": {"down": down, "key": key}}])

    wait_serial(vm, log, "Fenix86: EHCI port handed to USB companion", 12)
    wait_serial(vm, log, "Fenix86: UHCI boot keyboard ready", 12)
    key_event("b", True)
    wait_serial(vm, log, "guest USB keyboard and disk OK", 12)
    key_event("b", False)
    key_event("shift", True)
    wait_serial(vm, log, "guest companion Shift held", 12)
    monitor.call("device_del", id="companion-keyboard")
    wait_serial(vm, log, "guest companion Shift released", 12)
    monitor.call("device_add", driver="usb-kbd", id="companion-keyboard-new", bus="ehci.0", port="2", usb_version=1)
    wait_serial(vm, log, "Fenix86: EHCI port handed to USB companion", 12, 2)
    wait_serial(vm, log, "Fenix86: UHCI boot keyboard ready", 12, 2)
    key_event("b", True)
    wait_serial(vm, log, "guest companion keyboard reconnected and disk read OK", 12)
    key_event("b", False)


def wait_host_s5(vm, monitor, log, seconds):
    wait_serial(vm, log, "Fenix86: entering host S5", seconds)
    deadline = time.monotonic() + seconds
    while monitor.call("query-status")["status"] != "shutdown":
        if time.monotonic() >= deadline:
            raise AssertionError("confirmed host S5 did not power off QEMU")
        time.sleep(.1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", choices=("uefi", "bios"))
    parser.add_argument("arch", choices=("ia32", "x64"))
    parser.add_argument("work", type=Path, help="New directory for VM images and captures")
    parser.add_argument("--payload", type=Path)
    parser.add_argument("--boot-image", type=Path, help="Use a copy of a prebuilt Fenix86 image")
    parser.add_argument("--companion", type=Path, help="Primary guest disk image")
    parser.add_argument("--gpu-fw", type=Path, help="Optional GPUFW.PAK bundle for UEFI ESP or BIOS boot image")
    parser.add_argument("--build-dir", type=Path, help="Override directory containing built firmware PEs")
    parser.add_argument("--companion-format", choices=("raw", "qcow2"), default="raw")
    parser.add_argument("--games", type=Path, help="Secondary master raw guest image")
    parser.add_argument("--storage", choices=("ide", "ahci", "nvme", "usb"), default="ide",
                        help="Host controller for the companion image")
    parser.add_argument("--block-size", "--nvme-block-size", type=int, choices=(512, 4096), default=512)
    parser.add_argument("--games-block-size", type=int, choices=(512, 4096),
                        help="Override the logical block size of the second NVMe namespace")
    parser.add_argument("--usb-nonzero-lun", action="store_true", help="Use an empty USB BOT LUN 0 before the disk")
    parser.add_argument("--cd", type=Path, help="Read-only ISO on the secondary slave")
    parser.add_argument("--hda-wav", action="store_true",
                        help="Attach an HDA analog codec and capture its PCM as audio.wav")
    parser.add_argument("--ac97-wav", action="store_true", help="Capture AC97 output as audio.wav")
    parser.add_argument("--usb-wav", action="store_true", help="Capture a native xHCI USB Audio Class 1 device")
    parser.add_argument("--ethernet", action="store_true",
                        help="Attach a NIC on QEMU's isolated user network")
    parser.add_argument("--ethernet-link-cycle", action="store_true", help="Drive the guest Ethernet link-cycle fixture")
    parser.add_argument("--nic-model", choices=("e1000", "e1000-82544gc", "e1000-82545em", "e1000e", "igb", "rtl8139", "pcnet", "i82557b", "i82559er", "i82562", "i82801"), default="e1000")
    parser.add_argument("--xhci-keyboard", action="store_true", help="Attach a virtual USB keyboard to xHCI")
    parser.add_argument("--xhci-keyboard-hotplug", action="store_true", help="Run the guest keyboard hotplug fixture")
    parser.add_argument("--xhci-mouse-hotplug", action="store_true", help="Run the guest mouse hotplug fixture")
    parser.add_argument("--ps2-wheel", action="store_true", help="Exercise the native PS/2 wheel")
    parser.add_argument("--xhci-mouse", action="store_true", help="Attach a virtual USB mouse to xHCI")
    parser.add_argument("--ohci", action="store_true", help="Attach USB input or storage to a PCI OHCI controller")
    parser.add_argument("--mixed-usb-input", choices=("xhci-keyboard", "uhci-keyboard"),
                        help="Use xHCI for one input device and UHCI for the other")
    parser.add_argument("--uhci-split", action="store_true",
                        help="Put keyboard and mouse on separate UHCI controllers")
    parser.add_argument("--uhci-model", choices=("piix3-usb-uhci", "piix4-usb-uhci"),
                        help="Attach USB input or storage to this UHCI controller")
    parser.add_argument("--ohci-hubs", type=int, choices=range(1, 6), default=0)
    parser.add_argument("--uhci-hubs", type=int, choices=range(1, 6), default=0,
                        help="Connect UHCI storage through this many USB hubs")
    parser.add_argument("--uhci-input-hubs", type=int, choices=range(1, 6), default=0,
                        help="Connect UHCI input and any USB boot disk through shared hubs")
    parser.add_argument("--xhci-hubs", type=int, choices=range(1, 6), default=0,
                        help="Connect xHCI test devices through this many USB hubs")
    parser.add_argument("--xhci-model", choices=("qemu-xhci", "nec-usb-xhci"), default="qemu-xhci")
    parser.add_argument("--ehci-companion", action="store_true",
                        help="Test EHCI port routing to the chipset's UHCI companion")
    parser.add_argument("--ehci-model", choices=("usb-ehci", "ich9-usb-ehci1"),
                        help="Attach the USB disk to an EHCI controller")
    parser.add_argument("--xhci-mouse-first", action="store_true", help="Place a mouse before the USB keyboard")
    parser.add_argument("--cpu")
    parser.add_argument("--no-edid", action="store_true", help="Disable monitor EDID on the virtual VGA")
    parser.add_argument("--smp", default="1")
    parser.add_argument("--seconds", type=float, default=12)
    parser.add_argument("--ready-exit", action="store_true",
                        help="Finish once required serial markers arrive, using --seconds as the timeout. "
                             "Retain captures and discard generated media unless FENIX86_KEEP_TEST_IMAGES=1.")
    parser.add_argument("--capture-splash", action="store_true",
                        help="Capture the boot logo before the guest owns the display")
    parser.add_argument("--inject", action="append", default=[],
                        help="After boot, send key[:wait-seconds]. Repeatable.")
    parser.add_argument("--wait-for", help="Wait for this serial marker before injecting keys")
    parser.add_argument("--mouse-move", nargs=2, type=int, metavar=("DX", "DY"))
    graphics = parser.add_mutually_exclusive_group()
    graphics.add_argument("--virgl", action="store_true", help="Use QEMU SDL/OpenGL with a secondary VirtIO GPU")
    graphics.add_argument("--virgl-vga", action="store_true", help="Use QEMU SDL/OpenGL with a visible VirtIO VGA")
    parser.add_argument("--svm-test", action="store_true", help="Require actual nested AMD-V entry in QEMU TCG")
    parser.add_argument("--legacy-off-test", action="store_true", help="Check legacy shutdown isolation and OSD power confirmation")
    parser.add_argument("--guest-s5-test", action="store_true", help="Verify guest PM1 S5 powers off the host VM")
    parser.add_argument("--host-s3", action="store_true", help="Exercise host S3 in the ACPI button test")
    parser.add_argument("--acpi-button-test", action="store_true", help="Exercise host SCI and guest PM1 via QMP")
    parser.add_argument("--expect", action="append", default=[],
                        help="Additional required serial text. Repeatable.")
    parser.add_argument("--trace", action="append", default=[],
                        help="QEMU -trace option(s) logged to qemu.log. Repeatable.")
    parser.add_argument("--qemu", type=Path, default=Path("C:/Program Files/qemu"))
    args = parser.parse_args()
    if args.ethernet_link_cycle and (not args.ethernet or args.wait_for):
        parser.error("--ethernet-link-cycle requires --ethernet and provides its own guest markers")
    if args.boot_image and args.payload:
        parser.error("--boot-image already contains the payload")
    if args.games and not args.companion:
        parser.error("--games requires --companion")
    if args.storage != "ide" and not args.companion:
        parser.error("AHCI, NVMe and USB require a companion image")
    if args.games and args.storage not in ("ide", "ahci", "nvme"):
        parser.error("a second companion image requires IDE, AHCI or NVMe")
    if args.games_block_size and (args.storage != "nvme" or not args.games):
        parser.error("--games-block-size requires a second NVMe companion image")
    if args.companion and not (args.payload or args.boot_image):
        parser.error("pass a payload with the matching companion controller enabled")
    if args.cd and not (args.payload or args.boot_image):
        parser.error("pass a payload built with --atapi-cd")
    if sum((args.hda_wav, args.ac97_wav, args.usb_wav)) > 1:
        parser.error("choose one WAV capture device")
    if args.xhci_mouse_first and not args.xhci_keyboard:
        parser.error("--xhci-mouse-first requires --xhci-keyboard")
    hotplug = args.xhci_keyboard_hotplug or args.xhci_mouse_hotplug
    if hotplug and (args.xhci_keyboard or args.xhci_mouse or args.storage == "usb" or
                    not args.wait_for or not args.payload or
                    (args.xhci_keyboard_hotplug and args.xhci_mouse_hotplug)):
        parser.error("one hotplug fixture needs its own USB controller")
    if args.xhci_hubs and (args.ohci or args.uhci_model or args.mixed_usb_input or args.ehci_model or
                           not (args.xhci_keyboard or args.xhci_mouse or hotplug or
                                args.storage == "usb" or args.usb_wav)):
        parser.error("--xhci-hubs requires xHCI input, storage or audio")
    if args.ohci_hubs and not (args.ohci and args.storage == "usb"):
        parser.error("--ohci-hubs requires OHCI storage")
    if args.ohci and (args.uhci_model or args.mixed_usb_input or args.ehci_companion or
                      args.ehci_model or not (args.storage == "usb" or args.xhci_keyboard or args.xhci_mouse or hotplug)):
        parser.error("--ohci requires USB input or storage on a dedicated controller")
    if args.mixed_usb_input and (not (args.xhci_keyboard and args.xhci_mouse) or args.uhci_split or
                                 args.xhci_mouse_first or hotplug or args.storage == "usb"):
        parser.error("--mixed-usb-input requires standalone USB keyboard and mouse fixtures")
    if args.uhci_split and not (args.uhci_model and args.xhci_keyboard and args.xhci_mouse):
        parser.error("--uhci-split requires a UHCI model, keyboard and mouse")
    if args.ehci_companion and (args.ehci_model != "ich9-usb-ehci1" or args.xhci_keyboard or
                                args.xhci_mouse or hotplug or not args.wait_for):
        parser.error("--ehci-companion requires dedicated ICH9 EHCI storage")
    if args.usb_nonzero_lun and (args.storage != "usb" or not args.companion):
        parser.error("--usb-nonzero-lun requires a USB companion image")
    if args.uhci_hubs and (not args.uhci_model or args.storage != "usb" or args.ehci_model):
        parser.error("--uhci-hubs requires UHCI storage")
    if args.uhci_input_hubs and (not args.uhci_model or args.uhci_hubs or args.uhci_split or
                                  args.mixed_usb_input or args.ehci_model or
                                  not (args.xhci_keyboard or args.xhci_mouse or hotplug)):
        parser.error("--uhci-input-hubs requires UHCI input on one shared hub route")
    if args.uhci_model and args.ehci_model and args.storage == "usb":
        parser.error("select either EHCI or UHCI storage")
    if args.ehci_model and args.storage != "usb":
        parser.error("--ehci-model requires --storage usb")

    qemu = args.qemu.resolve()
    img = qemu / "qemu-img.exe"
    firmware = qemu / "share"
    temp = args.work.resolve()
    temp.mkdir(parents=True, exist_ok=False)
    payload = regular_file(parser, args.payload) if args.payload else None
    gpu_fw = regular_file(parser, args.gpu_fw) if args.gpu_fw else None
    build_dir = args.build_dir.resolve() if args.build_dir else OUTPUT
    if args.ready_exit and os.environ.get("FENIX86_KEEP_TEST_IMAGES") != "1":
        def dispose_test_media():
            for name in ("boot.img", "vars.fd", "overlay-1.qcow2", "overlay-2.qcow2", "companion.iso",
                         "esp/FENIX86.PAK", "esp/GPUFW.PAK", f"esp/EFI/BOOT/BOOT{args.arch.upper()}.EFI"):
                (temp / name).unlink(missing_ok=True)
            for name in ("esp/EFI/BOOT", "esp/EFI", "esp"):
                if (temp / name).is_dir():
                    (temp / name).rmdir()

        atexit.register(dispose_test_media)

    handoff = b"after ExitBootServices" if args.firmware == "uefi" else b"after BIOS handoff"
    cpu = b"x86-64" if args.arch == "x64" else b"IA-32"
    required = MARKERS + [handoff + b" " + cpu]
    if args.svm_test:
        required += [b"Fenix86: AMD-V guest backend active", b"Fenix86: AMD-V entered guest firmware"]
    elif payload:
        required.append(b"Fenix86: software CPU backend")
    required.extend(item.encode() for item in args.expect)

    machine = "qemu-system-x86_64.exe" if args.arch == "x64" or args.svm_test else "qemu-system-i386.exe"
    default_cpu = "qemu64" if args.arch == "x64" else (
        "qemu32" if args.firmware == "uefi" else "pentium3"
    )
    if args.svm_test:
        default_cpu = "max,svm=on,npt=on"
    command = [
        qemu / machine, "-L", firmware, "-machine", "pc,accel=tcg",
        "-cpu", args.cpu or default_cpu, "-smp", args.smp, "-m", "512M",
        "-no-reboot", "-no-shutdown", "-nic", "none", "-display", "none",
        "-monitor", "none", "-qmp", "stdio", "-serial", "file:serial.log",
    ]
    if args.virgl or args.virgl_vga:
        command[command.index("-display") + 1] = "sdl,gl=on"
        model = "virtio-vga-gl" if args.virgl_vga else "virtio-gpu-gl-pci"
        command += ["-vga", "none", "-device", f"{model},addr=08"]
    if args.boot_image:
        shutil.copyfile(regular_file(parser, args.boot_image), temp / "boot.img")
    if args.firmware == "uefi":
        if not args.boot_image:
            bootdir = temp / "esp/EFI/BOOT"
            bootdir.mkdir(parents=True)
            efi_name = f"boot{args.arch}.efi"
            shutil.copyfile(build_dir / efi_name, bootdir / efi_name.upper())
            if payload:
                shutil.copyfile(payload, temp / "esp/FENIX86.PAK")
            if gpu_fw:
                shutil.copyfile(gpu_fw, temp / "esp/GPUFW.PAK")
        kind = "x86_64" if args.arch == "x64" else "i386"
        shutil.copyfile(firmware / "edk2-i386-vars.fd", temp / "vars.fd")
        command += [
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={firmware}/edk2-{kind}-code.fd",
            "-drive", "if=pflash,format=raw,unit=1,file=vars.fd",
        ]
    elif not args.boot_image:
        build = [sys.executable, ROOT / "native/bios-image.py", args.arch, temp / "boot.img",
                 "--bios-dir", str(build_dir)]
        if payload:
            build += ["--payload", payload]
        if gpu_fw:
            build += ["--gpu-fw", gpu_fw]
        subprocess.run(build, check=True)

    boot_disk = "format=vvfat,snapshot=on,file=fat:esp" if args.firmware == "uefi" and not args.boot_image else (
        "format=raw,snapshot=on,file=boot.img"
    )
    command += ["-drive", f"if=ide,index=0,{boot_disk}"]
    if args.no_edid:
        command += ["-vga", "none", "-device", "VGA,edid=off"]
    usb_input = args.xhci_keyboard or args.xhci_mouse or hotplug
    uhci_model = args.uhci_model or ("piix3-usb-uhci" if args.mixed_usb_input else None)
    if uhci_model and (usb_input or args.storage == "usb"):
        command += ["-device", f"{uhci_model},id=uhci"]
    if args.uhci_split:
        command += ["-device", f"{args.uhci_model},id=uhci-second"]
    if args.ohci:
        command += ["-device", "pci-ohci,id=ohci"]
    if ((usb_input and not (uhci_model or args.ohci)) or args.mixed_usb_input or
        (args.storage == "usb" and not (args.ehci_model or uhci_model or args.ohci)) or args.usb_wav):
        command += ["-device", f"{args.xhci_model},id=xhci"]
    if args.ehci_model:
        command += ["-device", f"{args.ehci_model},id=ehci"]
    if args.ehci_companion:
        command += ["-device", "ich9-usb-uhci1,id=companion,masterbus=ehci.0,firstport=0",
                    "-device", "usb-kbd,id=companion-keyboard,bus=ehci.0,port=2,usb_version=1"]
    if usb_input or args.ehci_companion:
        command[command.index("-machine") + 1] += ",i8042=off"
    controller = "OHCI" if args.ohci else ("UHCI" if args.uhci_model else "xHCI")
    input_bus = controller.lower() + ".0"
    hub_path = ""
    for i in range(args.xhci_hubs or args.uhci_input_hubs):
        command += ["-device", f"usb-hub,id=hub{i},bus={input_bus},port={hub_path}1,ports=4,port-power=on"]
        hub_path += "1."
    port = 1
    if args.mixed_usb_input:
        keyboard_bus = "uhci.0" if args.mixed_usb_input == "uhci-keyboard" else "xhci.0"
        mouse_bus = "xhci.0" if keyboard_bus == "uhci.0" else "uhci.0"
        command += ["-device", f"usb-mouse,bus={mouse_bus},port=1",
                    "-device", f"usb-kbd,bus={keyboard_bus},port=1"]
    if not args.mixed_usb_input and (args.xhci_mouse or args.xhci_mouse_first):
        if args.uhci_split:
            command += ["-device", "usb-mouse,bus=uhci-second.0,port=1"]
        else:
            command += ["-device", f"usb-mouse,bus={input_bus},port={hub_path}{port}"]
            port += 1
    if args.xhci_keyboard and not args.mixed_usb_input:
        command += ["-device", f"usb-kbd,bus={input_bus},port={hub_path}{port}"]
        port += 1
    late_bot = None
    for index, image in enumerate((args.companion, args.games), 1):
        if image:
            image = regular_file(parser, image)
            name = f"overlay-{index}.qcow2"
            backing_format = args.companion_format if index == 1 else "raw"
            if backing_format == "qcow2":
                info = json.loads(subprocess.check_output(
                    [img, "info", "--output=json", "-f", backing_format, image]
                ))
                details = info.get("format-specific", {}).get("data", {})
                if "backing-filename" in info or "data-file" in details:
                    parser.error("the companion qcow2 must be a self-contained image")
            subprocess.run([img, "create", "-f", "qcow2", "-F", backing_format, "-b", image, name],
                           check=True, cwd=temp)
            if args.storage == "ahci":
                if index == 1:
                    command += ["-device", "ich9-ahci,id=sata"]
                disk_id = f"storage{index}"
                command += ["-drive", f"if=none,id={disk_id},format=qcow2,file={name}",
                            "-device", f"ide-hd,bus=sata.{index - 1},drive={disk_id}"]
            elif args.storage == "nvme":
                size = args.block_size if index == 1 or not args.games_block_size else args.games_block_size
                disk_id = f"storage{index}"
                command += ["-drive", f"if=none,id={disk_id},format=qcow2,readonly=on,file={name}"]
                geometry = f"logical_block_size={size},physical_block_size={size}"
                if args.games:
                    if index == 1:
                        command += ["-device", "nvme,id=nvme,serial=Fenix86-test"]
                    command += ["-device", f"nvme-ns,bus=nvme,nsid={index},drive={disk_id},{geometry}"]
                else:
                    command += ["-device", f"nvme,serial=Fenix86-test,drive={disk_id},{geometry}"]
            elif args.storage == "usb":
                size = args.block_size
                usb_bus = "ehci.0" if args.ehci_model else input_bus
                usb_port = "1" if args.ehci_model else f"{hub_path}{port}"
                for hub in range(args.uhci_hubs or args.ohci_hubs):
                    command += ["-device", f"usb-hub,id=storage-hub{hub},bus={usb_bus},port={usb_port},ports=4,port-power=on"]
                    usb_port += ".1"
                bus = f"{usb_bus},port={usb_port}"
                command += ["-drive", f"if=none,id=storage,format=qcow2,file={name}"]
                geometry = f"logical_block_size={size},physical_block_size={size}"
                if args.usb_nonzero_lun and args.firmware == "uefi":
                    late_bot = (usb_bus, usb_port)
                elif args.usb_nonzero_lun:
                    command += ["-device", f"usb-bot,id=bot,bus={bus}",
                                "-device", "scsi-cd,bus=bot.0,lun=0",
                                "-device", f"scsi-hd,bus=bot.0,lun=1,drive=storage,{geometry}"]
                else:
                    command += ["-device", f"usb-storage,bus={bus},drive=storage,{geometry}"]
                if not args.ehci_model:
                    port += 1
            else:
                command += ["-drive", f"if=ide,index={index},format=qcow2,file={name}"]
    if args.cd:
        cd = regular_file(parser, args.cd)
        if not cd.stat().st_size or cd.stat().st_size % 2048:
            parser.error("CD image must contain whole 2048-byte blocks")
        shutil.copyfile(cd, temp / "companion.iso")
        command += ["-drive", "if=ide,index=3,media=cdrom,format=raw,readonly=on,file=companion.iso"]
    if args.usb_wav:
        command += ["-audiodev", "wav,id=analog,path=audio.wav",
                    "-device", f"usb-audio,bus=xhci.0,port={hub_path}{port},audiodev=analog"]
    if args.hda_wav:
        command += ["-audiodev", "wav,id=analog,path=audio.wav",
                    "-device", "intel-hda", "-device", "hda-output,audiodev=analog"]
    if args.ac97_wav:
        command += ["-audiodev", "wav,id=analog,path=audio.wav", "-device", "AC97,audiodev=analog"]
    if args.ethernet:
        command += ["-netdev", "user,id=isolated,restrict=on",
                    "-device", f"{args.nic_model},id=isolated-nic,netdev=isolated,mac=52:54:00:12:34:56"]
    if args.host_s3:
        if not args.acpi_button_test:
            parser.error("--host-s3 requires --acpi-button-test")
        # Limit the translated block trace to the low-memory trampoline range.
        command += ["-d", "in_asm", "-dfilter", "0x10000..0x9ffff", "-D", "wake.log"]
    if args.acpi_button_test:
        (temp / "test-lid.aml").write_bytes(test_lid_ssdt())
        command += ["-acpitable", "file=test-lid.aml"]
    for trace_opt in args.trace:
        command += ["-trace", trace_opt]

    with (temp / "qemu.log").open("w") as stderr:
        vm = subprocess.Popen(command, cwd=temp, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=stderr, text=True)
        try:
            monitor = Monitor(vm)
            log = temp / "serial.log"
            if late_bot:
                # Avoid an OVMF USB driver fault with this emulated multi-LUN
                # device. Attach after firmware hands control to Fenix86.
                wait_serial(vm, log, "Fenix86: after ExitBootServices", 45, poll_interval=0.001)
                monitor.call("stop")
                bus, port = late_bot
                monitor.call("device_add", driver="usb-bot", id="bot", bus=bus, port=port)
                monitor.call("device_add", driver="scsi-cd", bus="bot.0", lun=0)
                monitor.call("device_add", driver="scsi-hd", bus="bot.0", lun=1, drive="storage",
                             logical_block_size=args.block_size, physical_block_size=args.block_size)
                monitor.call("qom-set", path="/machine/peripheral/bot", property="attached", value=True)
                monitor.call("cont")
            if args.capture_splash:
                wait_serial(vm, log, "Fenix86: splash displayed", 30)
                monitor.call("screendump", filename="splash.ppm")
            if args.ethernet_link_cycle:
                wait_serial(vm, log, "ARP before OK", args.seconds)
                monitor.call("set_link", name="isolated-nic", up=False)
                time.sleep(.25)
                monitor.call("human-monitor-command", **{"command-line": "sendkey a 100"})
                wait_serial(vm, log, "PTX CRS down OK", args.seconds)
                monitor.call("set_link", name="isolated-nic", up=True)
                time.sleep(2)
                monitor.call("human-monitor-command", **{"command-line": "sendkey b 100"})
                wait_serial(vm, log, "ARP recovered OK", args.seconds)
            elif args.acpi_button_test:
                for prompt in ("guest waiting for host SCI", "guest cleared first power event"):
                    wait_serial(vm, log, prompt, args.seconds)
                    if args.host_s3 and prompt == "guest cleared first power event":
                        exercise_host_sleep(vm, monitor, log, args.seconds)
                    monitor.call("system_powerdown")
                wait_serial(vm, log, "guest host SCI delivery OK", args.seconds)
                opened = "Fenix86: host power confirmation opened"
                cancelled = "Fenix86: host power cancelled"
                if opened.encode() in log.read_bytes():
                    raise AssertionError("power prompt intercepted the ACPI guest")
                for attempt in (1, 2, 3):
                    monitor.call("system_powerdown")
                    wait_serial(vm, log, opened, args.seconds, attempt)
                    time.sleep(.25)
                    if attempt == 1:
                        monitor.call("screendump", filename="power.ppm")
                        # A second physical press must not confirm or change focus.
                        monitor.call("system_powerdown")
                        time.sleep(.2)
                    else:
                        monitor.call("human-monitor-command", **{"command-line": "sendkey right 80"})
                        time.sleep(.3)
                    key = "esc" if attempt == 2 else "ret"
                    monitor.call("human-monitor-command", **{"command-line": f"sendkey {key} 80"})
                    if attempt < 3:
                        wait_serial(vm, log, cancelled, args.seconds, attempt)
                        time.sleep(.25)
                wait_host_s5(vm, monitor, log, args.seconds)
            elif args.legacy_off_test:
                wait_serial(vm, log, "Fenix86: OSD opened", args.seconds)
                if b"requested host shutdown" in log.read_bytes():
                    raise AssertionError("raw port writes triggered a host shutdown")
                def key(name):
                    monitor.call("human-monitor-command", **{"command-line": f"sendkey {name} 80"})
                    time.sleep(.28)
                key("down")  # Desktop: Power off computer follows Reset guest.
                key("ret")
                wait_serial(vm, log, "host power confirmation opened", args.seconds)
                key("ret")   # Cancel is the default.
                wait_serial(vm, log, "host power cancelled", args.seconds)
                key("ret")
                wait_serial(vm, log, "host power confirmation opened", args.seconds, 2)
                key("right")
                key("ret")
                wait_host_s5(vm, monitor, log, args.seconds)
            elif args.guest_s5_test:
                wait_host_s5(vm, monitor, log, args.seconds)
                if b"host power confirmation opened" in log.read_bytes():
                    raise AssertionError("guest S5 incorrectly opened physical button prompt")
            elif args.wait_for:
                wait_serial(vm, log, args.wait_for, args.seconds)
            elif args.ready_exit:
                wait_serial(vm, log, "Fenix86: runtime ready", args.seconds)
            else:
                time.sleep(args.seconds)
            if args.ehci_companion:
                companion_keyboard(vm, monitor, log)
            if args.xhci_hubs:
                wait_serial(vm, log, "Fenix86: xHCI USB 2 hub ready", args.seconds, args.xhci_hubs)
            if args.xhci_keyboard_hotplug:
                keyboard_hotplug(vm, monitor, log, input_bus, controller, hub_path + "1")
            if args.xhci_mouse_hotplug:
                mouse_hotplug(vm, monitor, log, input_bus, controller, hub_path + "1")
            if args.uhci_input_hubs:
                if args.xhci_keyboard or args.xhci_keyboard_hotplug:
                    wait_serial(vm, log, "Fenix86: UHCI keyboard behind hub ready", args.seconds)
                if args.xhci_mouse or args.xhci_mouse_hotplug:
                    wait_serial(vm, log, "Fenix86: UHCI mouse behind hub ready", args.seconds)
            if args.ohci and args.xhci_keyboard and args.xhci_mouse:
                wait_serial(vm, log, "Fenix86: OHCI boot keyboard ready", args.seconds)
                wait_serial(vm, log, "Fenix86: OHCI boot mouse ready", args.seconds)
            if args.uhci_split or args.mixed_usb_input:
                keyboard_controller = "xHCI" if args.mixed_usb_input == "xhci-keyboard" else "UHCI"
                mouse_controller = "xHCI" if args.mixed_usb_input == "uhci-keyboard" else "UHCI"
                wait_serial(vm, log, f"Fenix86: {keyboard_controller} boot keyboard ready", args.seconds)
                wait_serial(vm, log, f"Fenix86: {mouse_controller} boot mouse ready", args.seconds)
            if args.ps2_wheel:
                ps2_wheel(vm, monitor, log)
            if args.mouse_move:
                x, y = args.mouse_move
                monitor.call("human-monitor-command", **{"command-line": f"mouse_move {x} {y}"})
                time.sleep(1)
            for injection in args.inject:
                key, _, wait = injection.partition(":")
                monitor.call("human-monitor-command", **{"command-line": f"sendkey {key}"})
                time.sleep(float(wait) if wait else 0.4)
            if args.ready_exit:
                wait_required_serial(vm, log, required, args.seconds)
            monitor.call("screendump", filename="screen.ppm")
            status = monitor.call("query-status")
            monitor.call("quit")
            vm.wait(timeout=5)
        finally:
            if vm.poll() is None:
                vm.kill()
                vm.wait()

    serial = (temp / "serial.log").read_bytes()
    sys.stdout.write(serial.decode("ascii", errors="replace"))
    reached = status["status"] == "shutdown" if args.acpi_button_test or args.guest_s5_test or args.legacy_off_test else status["running"]
    if not reached or any(marker not in serial for marker in required):
        raise SystemExit(f"Fenix86 boot gate failed. See {temp}")


if __name__ == "__main__":
    main()
