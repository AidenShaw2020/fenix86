#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Test installed OSD settings on a disposable qcow2 overlay, then cold boot."""
import argparse
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from smoke import Monitor, wait_serial


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", choices=("bios", "uefi32", "uefi64"))
    parser.add_argument("installed", type=Path, help="128 MiB guest profile on a fresh QEMU install")
    parser.add_argument("work", type=Path)
    parser.add_argument("--qemu", type=Path, default=Path("C:/Program Files/qemu"))
    parser.add_argument("--keys", action="store_true", help="Exercise installed keyboard bindings")
    parser.add_argument("--test-stick", type=Path,
                        help="Disposable FAT image with one folder containing one ISO followed by one standard IMG")
    args = parser.parse_args()
    q = args.qemu.resolve()
    target = args.installed.resolve(strict=True)
    work = args.work.resolve()
    work.mkdir()
    nv = args.firmware == "uefi64"
    bios = args.firmware == "bios"
    arch = "x86_64" if nv else "i386"
    sector = 4096 if nv else 512
    with target.open("rb") as f:
        mbr = f.read(512)
        assert mbr[466] == 0xda
        start = struct.unpack_from("<I", mbr, 470)[0] * sector
        f.seek(start)
        assert f.read(4) == b"B86V"
        f.seek(start + 1048576)
        assert not any(f.read(512)), "use a fresh test installation"
    subprocess.run([q/"qemu-img.exe", "create", "-q", "-f", "qcow2", "-F", "raw",
                    "-b", target, "test.qcow2"], cwd=work, check=True)
    command = [q/f"qemu-system-{arch}.exe", "-L", q/"share", "-machine", "pc,accel=tcg",
               "-cpu", "pentium" if bios else "qemu64" if nv else "qemu32", "-m", "512M",
               "-display", "none", "-nic", "none", "-qmp", "stdio", "-monitor", "none",
               "-no-reboot", "-drive", "if=none,id=os,format=qcow2,file=test.qcow2"]
    if not bios:
        shutil.copyfile(q/"share/edk2-i386-vars.fd", work/"vars.fd")
        command += ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={q}/share/edk2-{arch}-code.fd",
                    "-drive", "if=pflash,format=raw,unit=1,file=vars.fd"]
    if nv:
        command += ["-device", "nvme,serial=Test,drive=os,bootindex=1,logical_block_size=4096,physical_block_size=4096"]
    elif bios:
        command += ["-device", "ide-hd,bus=ide.0,unit=0,drive=os,bootindex=1"]
    else:
        command += ["-device", "ich9-ahci,id=sata", "-device", "ide-hd,bus=sata.0,drive=os,bootindex=1"]
    if args.test_stick:
        stick = args.test_stick.resolve(strict=True)
        if not stick.is_file():
            parser.error("Pass a regular FAT image file")
        command += ["-device", "qemu-xhci,id=usb", "-drive",
                    f"if=none,id=stick,format=raw,readonly=on,file={stick}",
                    "-device", "usb-storage,bus=usb.0,drive=stick"]
    for phase in ("save", "restore"):
        log = work/f"{phase}.log"
        with (work/f"{phase}-qemu.log").open("w") as err:
            p = subprocess.Popen(command + ["-serial", f"file:{log.name}"], cwd=work, stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=err, text=True)
            try:
                monitor = Monitor(p)

                def key(name):
                    monitor.call("human-monitor-command", **{"command-line": "sendkey "+name})
                    time.sleep(.65)

                wait_serial(p, log, "software CPU backend", 100)
                # Wait until SeaBIOS has probed the empty CD drive. Pausing
                # mid-command correctly prevents removing an active medium.
                time.sleep(32 if args.test_stick and phase == "restore" else 4)
                if args.keys and phase == "restore":
                    key("meta_l-f6")
                    wait_serial(p, log, "master volume 15 ", 10)
                    key("f8")
                    wait_serial(p, log, "master volume 0 ", 10)
                    key("f8")
                    wait_serial(p, log, "master volume 15 ", 10, count=2)
                    key("meta_l-f7")
                    wait_serial(p, log, "master volume 16 ", 10)
                    key("f9")
                    wait_serial(p, log, "master volume 16 headphones 15", 10)
                    key("f10")
                    wait_serial(p, log, "master volume 16 headphones 16", 10, count=2)
                key("meta_l-f11")
                wait_serial(p, log, "settings opened", 20)
                if phase == "save":
                    key("left")
                    monitor.call("screendump", filename="save.ppm")
                    if args.keys:
                        for k in ["tab"]*3 + ["down"]*4:
                            key(k)
                        key("spc")
                        key("meta_l-f11")
                        monitor.call("screendump", filename="reserved.ppm")
                        key("meta_l-f6")
                        key("down")
                        key("spc")
                        key("meta_l-f6")
                        monitor.call("screendump", filename="duplicate.ppm")
                        key("meta_l-f7")
                        for value in ("f8", "f9", "f10", "meta_l-s", "meta_l-d"):
                            key("down")
                            key("spc")
                            key(value)
                        monitor.call("screendump", filename="bindings.ppm")
                    key("ret")
                    wait_serial(p, log, "settings saved and verified", 30)
                else:
                    wait_serial(p, log, "saved settings restored", 20)
                    monitor.call("screendump", filename="restore.ppm")
                    for tab in ("gpu", "sound", "input", "power"):
                        key("tab")
                        monitor.call("screendump", filename=tab+".ppm")
                        if tab == "sound" and args.keys:
                            key("up")
                            monitor.call("screendump", filename="sound-last.ppm")
                            key("down")
                    if args.keys:
                        key("esc")
                        key("meta_l-s")
                        wait_serial(p, log, "settings opened", 10, count=2)
                        key("esc")
                        key("meta_l-d")
                        wait_serial(p, log, "OSD opened", 10, count=3)
                        key("esc")
                    key("meta_l-f12")
                    wait_serial(p, log, "OSD opened", 20, count=4 if args.keys else 2)
                    if args.test_stick:
                        # Two independent floppy RAM copies, two ATA hard disk
                        # images and an ISO. The fixture lists ISO before IMG.
                        for i in range(5):
                            if i:
                                key("down")
                            key("ret")
                            key("ret")
                            wait_serial(p, log, "USB image browser opened", 30, count=2*i+1)
                            key("ret")
                            wait_serial(p, log, "USB image browser opened", 30, count=2*i+2)
                            if i in (2, 4):
                                key("down")
                            monitor.call("screendump", filename=f"files-{i}.ppm")
                            key("ret")
                            wait_serial(p, log, "OSD media inserted", 30, count=i+1)
                        monitor.call("screendump", filename="mounted.ppm")
                        for i in range(5):
                            if i:
                                key("up")
                            key("ret")
                            monitor.call("screendump", filename=f"eject-{i}.ppm")
                            wait_serial(p, log, "OSD media ejected", 20, count=i+1)
                        monitor.call("screendump", filename="empty.ppm")
                    key("esc")
                monitor.call("quit")
                p.wait(timeout=10)
            finally:
                if p.poll() is None:
                    p.terminate()
                    p.wait(timeout=10)
    subprocess.run([q/"qemu-img.exe", "convert", "-O", "raw", "test.qcow2", "result.img"], cwd=work, check=True)
    with target.open("rb") as original, (work/"result.img").open("rb") as result:
        for i in range(0, target.stat().st_size, 1048576):
            a, b = original.read(1048576), result.read(1048576)
            if i == start:
                assert a[:4096] == b[:4096] and a[4608:] == b[4608:]
                assert b[4096:4104] == b"B86CFG01"
                if args.keys:
                    assert struct.unpack_from("<7HB", b, 4096+64) == (
                        256+64, 256+65, 66, 67, 68, 256+31, 256+32, 1)
                assert b[4096+50] == 64, "expected saved 64 MiB machine profile"
            else:
                assert a == b, f"unexpected change at block {i}"
    print(args.firmware, "settings saved, restored and confined to the first record")


if __name__ == "__main__":
    main()
