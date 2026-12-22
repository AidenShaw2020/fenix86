#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the native display audio protocol fixture in an isolated QEMU UEFI VM."""

import argparse
import shutil
import subprocess
import sys
from pathlib import Path

NATIVE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(NATIVE))
from smoke import Monitor, wait_serial


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arch", choices=("ia32", "x64"))
    parser.add_argument("work", type=Path)
    parser.add_argument("--llvm", type=Path, default=Path("C:/Program Files/LLVM/bin"))
    parser.add_argument("--qemu", type=Path, default=Path("C:/Program Files/qemu"))
    args = parser.parse_args()
    work = args.work.resolve()
    esp = work / "esp/EFI/BOOT"
    esp.mkdir(parents=True, exist_ok=False)
    qemu = args.qemu.resolve()
    llvm = args.llvm.resolve()
    firmware = qemu / "share"
    root = NATIVE.parent

    width = args.arch == "x64"
    clang_target = "x86_64-unknown-windows" if width else "i686-w64-windows-gnu"
    link_flags = ["-machine:x64"] if width else ["-machine:x86", "-safeseh:no"]
    target = "x86_64" if width else "i386"
    objects = []
    for source in (NATIVE / "hda_display.c", NATIVE / "tests/hda_display.c"):
        obj = work / f"{source.parent.name}-{source.stem}.obj"
        subprocess.run([llvm / "clang.exe", f"--target={clang_target}", "-O2", "-ffreestanding",
                        "-fno-builtin", "-fno-stack-protector", "-mno-stack-arg-probe",
                        "-nostdlibinc", "-Wall", "-Wextra", "-Werror",
                        "-I", NATIVE, "-I", root / "efi/libc/include", "-c", source, "-o", obj],
                       check=True)
        objects.append(obj)
    subprocess.run([llvm / "lld-link.exe", *link_flags, "-subsystem:efi_application",
                    "-entry:fixture", "-nodefaultlib", f"-out:{esp / f'BOOT{args.arch.upper()}.EFI'}",
                    *objects], check=True)
    shutil.copyfile(firmware / "edk2-i386-vars.fd", work / "vars.fd")
    log = work / "serial.log"
    command = [qemu / f"qemu-system-{target}.exe", "-L", firmware, "-machine", "pc,accel=tcg",
               "-m", "128M", "-display", "none", "-nic", "none", "-monitor", "none",
               "-qmp", "stdio", "-serial", "file:serial.log",
               "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={firmware}/edk2-{target}-code.fd",
               "-drive", "if=pflash,format=raw,unit=1,file=vars.fd",
               "-drive", "if=ide,format=vvfat,snapshot=on,file=fat:esp"]
    with (work / "qemu.log").open("w") as errors:
        vm = subprocess.Popen(command, cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=errors, text=True)
        try:
            monitor = Monitor(vm)
            wait_serial(vm, log, "HDA display protocol ", 40)
            monitor.call("quit")
            vm.wait(timeout=5)
        finally:
            if vm.poll() is None:
                vm.kill()
                vm.wait()
    if b"HDA display protocol OK" not in log.read_bytes():
        raise SystemExit(f"Display protocol fixture failed. See {log}")
    print(f"UEFI {args.arch}: HDA display protocol OK")


if __name__ == "__main__":
    main()
