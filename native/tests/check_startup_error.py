#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Boot a disposable copy with a malformed private volume header. Test Restart."""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from smoke import Monitor, wait_serial


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", choices=("bios", "uefi64"))
    parser.add_argument("installed", type=Path, help="Fresh check_install.py 512-byte SATA image")
    parser.add_argument("work", type=Path)
    parser.add_argument("--qemu", type=Path, default=Path("C:/Program Files/qemu"))
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir()
    disk = work / "copy.img"
    if not args.installed.is_file():
        parser.error("Use a regular image file")
    shutil.copyfile(args.installed, disk)
    with disk.open("r+b") as f:
        mbr = f.read(512)
        assert mbr[466] == 0xda
        start = int.from_bytes(mbr[470:474], "little") * 512
        f.seek(start)
        assert f.read(4) == b"B86V"
        f.seek(start)
        f.write(b"BAD!")
    uefi = args.firmware == "uefi64"
    arch = "x86_64" if uefi else "i386"
    q = args.qemu.resolve()
    cmd = [q / f"qemu-system-{arch}.exe", "-L", q / "share", "-machine", "pc,accel=tcg",
           "-cpu", "qemu64" if uefi else "qemu32", "-m", "512M", "-display", "none",
           "-nic", "none", "-serial", "file:serial.log", "-monitor", "none", "-qmp", "stdio",
           "-no-reboot", "-drive", "if=none,id=os,format=raw,file=copy.img",
           "-device", "ich9-ahci,id=sata", "-device", "ide-hd,bus=sata.0,drive=os,bootindex=1"]
    if uefi:
        shutil.copyfile(q / "share/edk2-i386-vars.fd", work / "vars.fd")
        cmd += ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={q}/share/edk2-{arch}-code.fd",
                "-drive", "if=pflash,format=raw,unit=1,file=vars.fd",
                "-device", "qemu-xhci,id=usb", "-device", "usb-kbd,bus=usb.0"]
    log = work / "serial.log"
    with (work / "qemu.log").open("w") as err:
        vm = subprocess.Popen(cmd, cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=err, text=True)
        try:
            monitor = Monitor(vm)
            wait_serial(vm, log, "Fenix86 fatal:", 100)
            time.sleep(.6)
            monitor.call("screendump", filename="failure.ppm")
            monitor.call("human-monitor-command", **{"command-line": "sendkey esc"})
            time.sleep(.5)
            assert vm.poll() is None
            monitor.call("human-monitor-command", **{"command-line": "sendkey ret"})
            assert vm.wait(timeout=12) == 0
            assert "startup restart requested" in log.read_text()
            print(args.firmware, "startup failure, Esc ignored and explicit host restart verified")
        finally:
            if vm.poll() is None:
                vm.terminate()
                vm.wait(timeout=10)


if __name__ == "__main__":
    main()
