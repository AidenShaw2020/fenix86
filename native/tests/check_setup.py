#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the graphical setup tests in an isolated VM without a destination disk."""
import argparse
import array
import hashlib
import statistics
import shutil
import struct
import subprocess
import sys
import time
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from smoke import Monitor, wait_serial


def check_sound(recording):
    with wave.open(str(recording)) as f:
        assert f.getsampwidth() == 2
        assert f.getnchannels() == 2, "stereo capture required"
        raw = array.array('h', f.readframes(f.getnframes()))
        if sys.byteorder == "big":
            raw.byteswap()
        samples, right = raw[::2], raw[1::2]
        width = f.getframerate() // 10
    # PCM sweep and noise burst, then an extended FM melody.
    windows = []
    for i in range(0, len(samples)-width, width):
        segment = samples[i:i+width]
        amplitude = max(segment)-min(segment)
        hz = sum(a < 0 <= b for a, b in zip(segment, segment[1:])) * 10
        windows.append((amplitude, hz))
    burst = [i for i, (amp, hz) in enumerate(windows) if amp > 5000 and hz > 1300]
    assert len(burst) >= 4, "missing launch noise envelope"
    ramp = windows[max(0, burst[0]-8):burst[0]]
    assert any(amp > 2500 and 350 < hz < 810 for amp, hz in ramp), "missing rising PCM"
    fm = [hz for amp, hz in windows[burst[-1]+1:] if 500 < amp < 6000 and 200 <= hz <= 600]
    assert len(fm) >= 20 and max(fm)-min(fm) >= 150, "missing changing FM melody"
    # OPL3 NEW mode routes the two banks separately. A duplicated mono
    # recording would have the same zero-crossing rate on both channels.
    stereo = 0
    for i, (amp, melody) in enumerate(windows):
        if i <= burst[-1] or amp < 500 or not 200 <= melody <= 600:
            continue
        bass = right[i*width:(i+1)*width]
        hz = sum(a < 0 <= b for a, b in zip(bass, bass[1:])) * 10
        if max(bass)-min(bass) > 400 and 40 <= hz <= 150 and melody >= 2*hz:
            stereo += 1
    assert stereo >= 16, f"missing independent OPL3 bass channel ({stereo} windows)"
    print(f"OPL3 stereo verified in {stereo} windows")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", choices=("bios", "uefi32", "uefi64"))
    parser.add_argument("media", type=Path)
    parser.add_argument("work", type=Path)
    parser.add_argument("--source", choices=("ide", "ehci", "xhci"), default="ide")
    parser.add_argument("--debug", action="store_true", help="Exercise Debug and log export on a disposable snapshot")
    parser.add_argument("--speed", action="store_true", help="Time setup and three CPU samples on the same VM")
    parser.add_argument("--removable", action="store_true", help="Provide read-only FDC and IDE CD test media")
    parser.add_argument("--no-nic", action="store_true", help="Check N/A for missing Ethernet and drives")
    parser.add_argument("--native-disk", type=Path,
                        help="Test a fresh installed disk, SATA 512 or NVMe 4Kn on uefi64")
    parser.add_argument("--broken-header", action="store_true",
                        help="Damage only the test copy of the installation header")
    parser.add_argument("--qemu", type=Path, default=Path("C:/Program Files/qemu"))
    args = parser.parse_args()
    if args.speed and (args.native_disk or args.removable or args.no_nic):
        parser.error("--speed needs the standard diagnostic VM without additional test modes")
    media = args.media.resolve(strict=True)
    if not media.is_file():
        parser.error("Use a regular image file")
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    qemu = args.qemu.resolve()
    share = qemu / "share"
    arch = "x86_64" if args.firmware == "uefi64" else "i386"
    cpu = {"uefi32": "qemu32", "uefi64": "qemu64", "bios": "pentium"}[args.firmware]
    if args.speed and args.firmware == "bios":
        cpu = "n270"
    command = [qemu / f"qemu-system-{arch}.exe", "-L", share, "-machine", "pc,accel=tcg",
               "-cpu", cpu, "-m", "512M", "-display", "none", "-nic", "none", "-qmp", "stdio",
               "-monitor", "none", "-serial", "file:serial.log", "-no-reboot",
               "-audiodev", "wav,id=snd,path=tones.wav", "-device", "AC97,audiodev=snd",
               "-device", "piix3-usb-uhci"]
    if not args.no_nic:
        command += ["-device", "e1000"]
    if args.removable:
        floppy = bytearray(1440*1024)
        struct.pack_into("<H", floppy, 11, 512)
        struct.pack_into("<H", floppy, 19, 2880)
        struct.pack_into("<HH", floppy, 24, 18, 2)
        (work/"floppy.img").write_bytes(floppy)
        (work/"disc.iso").write_bytes(bytes(range(256))*8192)
        command += ["-boot", "order=c", "-drive", "if=floppy,format=raw,readonly=on,file=floppy.img",
                    "-drive", "if=ide,index=2,media=cdrom,format=raw,readonly=on,file=disc.iso"]
    if args.source == "ide":
        command += ["-drive", f"if=ide,index=0,snapshot=on,format=raw,file={media}"]
    else:
        model = "qemu-xhci" if args.source == "xhci" else "usb-ehci"
        command += ["-drive", f"if=none,id=stick,snapshot=on,format=raw,file={media}",
                    "-device", f"{model},id=usb", "-device", "usb-storage,bus=usb.0,drive=stick,bootindex=1"]
        if args.source == "xhci":
            command += ["-device", "usb-kbd,bus=usb.0", "-device", "usb-mouse,bus=usb.0"]
    if args.firmware != "bios":
        shutil.copyfile(share / "edk2-i386-vars.fd", work / "vars.fd")
        command += ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={share}/edk2-{arch}-code.fd",
                    "-drive", "if=pflash,format=raw,unit=1,file=vars.fd"]
    if args.native_disk:
        if not args.native_disk.is_file() or args.source == "ide":
            parser.error("Use a regular installed image and a USB source")
        disk = work / "copy.img"
        shutil.copyfile(args.native_disk, disk)
        nvme = args.firmware == "uefi64"
        with disk.open("r+b") as f:
            mbr = f.read(512)
            assert mbr[466] == 0xda
            start = int.from_bytes(mbr[470:474], "little") * (4096 if nvme else 512)
            f.seek(start)
            assert f.read(4) == b"B86V"
            if args.broken_header:
                f.seek(start)
                f.write(b"BAD!")
        def digest():
            with disk.open("rb") as f:
                return hashlib.file_digest(f, "sha256").digest()
        before = digest()
        command += ["-drive", "if=none,id=target,format=raw,file=copy.img"]
        if nvme:
            command += ["-device", "nvme,serial=Test,drive=target,bootindex=2,"
                        "logical_block_size=4096,physical_block_size=4096"]
        else:
            command += ["-device", "ich9-ahci,id=sata", "-device",
                        "ide-hd,bus=sata.0,drive=target,bootindex=2"]
    log = work / "serial.log"
    with (work / "qemu.log").open("w") as err:
        vm = subprocess.Popen(command, cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=err, text=True)
        try:
            monitor = Monitor(vm)

            def wait(marker, count=1):
                wait_serial(vm, log, marker, 150, count=count)

            def send(command):
                monitor.call("human-monitor-command", **{"command-line": command})
                time.sleep(.21)

            def key(name):
                send("sendkey " + name)

            def screenshot(name):
                time.sleep(.24)
                monitor.call("screendump", filename=f"{name}.ppm")

            wait("installer: main menu")
            screenshot("menu")
            if args.debug:
                # Third from the bottom whether or not Update is available.
                for k in ("up", "up", "up", "ret"):
                    key(k)
                wait("Debug menu ready")
                screenshot("debug")
                key("ret")
                wait("Computer info page")
                screenshot("computer")
                key("right")
                assert log.read_text().count("Computer info page") == 1
                key("ret")
                wait("Computer info page", 2)
                screenshot("devices")
                # PS/2 pointer starts in the centre. Move over Next, then
                # Previous and Back. Test actual clicks rather than key aliases.
                def click(dx, dy):
                    for _ in range(2):
                        send(f"mouse_move {dx} {dy}")
                    send("mouse_button 1")
                    send("mouse_button 0")
                click(80, 80)
                wait("Computer info page", 3)
                screenshot("next-click")
                for _ in range(2):
                    send("mouse_move -80 0")
                click(-80, 0)
                wait("Computer info page", 4)
                click(80, 0)
                wait("Debug menu ready", 2)
                # Pointer is still on Back at 320,400. Each result must
                # preserve it and accept a click without keyboard help.
                for i, marker in enumerate(("cpu", "ram", "timer", "events")):
                    key("down")
                    key("ret")
                    wait("Debug result ready", i+1)
                    screenshot(marker)
                    send("mouse_button 1")
                    send("mouse_button 0")
                    wait("Debug menu ready", i+3)
                key("down")
                key("ret")
                wait("Debug run finished")
                for marker in ("iterations/s", "RAM benchmark verified", "debug timer sampled", "ACPI EVENTS"):
                    assert marker in log.read_text(), marker
                screenshot("results")
                for i in range(2):
                    key("down")
                    key("ret")
                    wait("debug log not saved" if args.source == "ide" else "debug log verified", i+1)
                    screenshot(f"export-{i+1}")
                    send("mouse_button 1")
                    send("mouse_button 0")
                    wait("Debug menu ready", 8+i)
                key("down")
                key("ret")
                wait("Restart computer")
                key("ret")
                wait("Debug menu ready", 10)
                print(args.firmware, args.source, "Debug inventory, navigation, measurements and export passed")
                return
            if args.speed:
                key("down")
                key("ret")
                wait("host ready")
                started = time.monotonic()
                key("ret")
                wait("host VMX=")
                handoff = time.monotonic()
                wait("splash displayed")
                splash = time.monotonic()
                wait("software CPU backend")
                backend = time.monotonic()
                wait("HARDWARE TEST")
                ready = time.monotonic()
                print(f"Setup {ready-started:.2f}s, handoff {handoff-started:.2f}s, "
                      f"to splash {splash-handoff:.2f}s, to backend {backend-splash:.2f}s, "
                      f"to test menu {ready-backend:.2f}s", flush=True)
                screenshot("suite")
                for _ in range(6):
                    key("down")
                samples = []
                for i in range(3):
                    key("ret")
                    wait("iterations/s", i+1)
                    output = log.read_text().rsplit("iterations/s", 1)[0]
                    samples.append(int(output.rstrip().splitlines()[-1]))
                    assert samples[-1] > 0
                    wait("HARDWARE TEST", i+2)
                    print(f"CPU sample {i+1}: {samples[-1]} iterations/s", flush=True)
                print(f"Median: {statistics.median(samples)} iterations/s", flush=True)
                screenshot("result")
                return
            if args.no_nic:
                for k in ("down", "ret"):
                    key(k)
                wait("host ready")
                key("ret")
                wait("HARDWARE TEST")
                screenshot("initial")
                for k in ("up", "up", "up", "ret"):
                    key(k)
                wait("Host NIC unavailable")
                screenshot("no-nic")
                wait("HARDWARE TEST", 2)
                for i, marker in enumerate(("CD table ready", "floppy table ready")):
                    key("up")
                    key("ret")
                    wait(marker)
                    screenshot(f"absent-{i}")
                    key("ret")
                    wait("HARDWARE TEST", i+3)
                screenshot("unavailable")
                assert log.read_text().count("\nN/A") >= 3, log.read_text()[-800:]
                print("Absent Ethernet, CD and floppy N/A verified")
                return
            if args.native_disk:
                # Fourth from the bottom regardless of the Update entry.
                for k in ("up", "up", "up", "up", "ret"):
                    key(k)
                wait("host ready")
                screenshot("hardware")
                key("ret")
                wait("HARDWARE TEST")
                screenshot("suite")
                for k in ("up", "up", "up", "up", "up", "up", "ret"):
                    key(k)
                wait("native disk table ready")
                screenshot("native")
                result = log.read_text()
                bus = "NVMe 1" if nvme else "AHCI 0"
                status = "FAIL   Fenix86 header mismatch" if args.broken_header else "PASS"
                assert f"native disk test {bus}   {status}" in result, result[-600:]
                if not args.broken_header:
                    assert "Fenix86 header OK" in result
                key("ret")
                wait("HARDWARE TEST", 2)
                screenshot("returned")
                key("ret")
                wait("native disk table ready", 2)
                key("esc")
                wait("HARDWARE TEST", 3)
                assert log.read_text().count("native disk test " + bus) == 1
                key("esc")
                key("ret")
                wait("Restart computer")
                key("right")
                key("ret")
                vm.wait(timeout=12)
                assert digest() == before, "native test modified disk contents"
                print(args.firmware, bus, status, "verified, no disk changes")
                return
            for k in ("down", "ret"):
                key(k)
            wait("host ready")
            for i in range(4):
                key("down")
                key("ret")
                wait("installer: test result", i + 1)
                screenshot(f"host-{i+1}")
                key("ret")
            wait("[  PASS  ]", 2)
            wait("8086:100E")
            wait("USB         " if args.source != "ide" else "8086:7020")
            screenshot("host")
            key("esc")
            wait("installer: main menu", 2)
            for k in ("down", "ret"):
                key(k)
            wait("host ready", 6)
            key("ret")
            wait("HARDWARE TEST")
            screenshot("suite")
            for k in ("up", "up", "ret"):
                key(k)
            for i, marker in enumerate(("VGA 2D", "3D PIPELINE", "SOUND BLASTER", "OPL3 STEREO", "KEYBOARD", "MOUSE")):
                wait(" /  " + marker)
                if i in (2, 3):
                    wait("PCM waveform ready" if i == 2 else "FM score ready")
                    time.sleep(.65 if i == 2 else 1.4)
                screenshot(f"test-{i+1}")
                if i < 4:
                    wait("B86 confirm", i+1+(i >= 2))
                if i == 1:
                    key("spc")
                    wait("Windows RGB565 OK")
                    wait("B86 confirm", 3)
                    screenshot("windows-3d")
                key("spc")
                wait("\nSKIP", i+1)
            wait("VGA 2D CPU")
            wait("Voodoo2 RGB565 OK")
            wait("Windows 3D D3D / Glide backend")
            for i, marker in enumerate(("CPU SPEED", "GUEST RAM", "IDE DISK", "NATIVE DISK TEST", "FLOPPY", "CD-ROM", "ETHERNET")):
                wait(" /  " + marker)
                if i == 4: wait("floppy table ready")
                if i == 5: wait("CD table ready")
                screenshot(f"test-{i+7}")
            wait("HARDWARE TEST", 2)
            for result in ("iterations/s", "30\r\nMiB verified", "IDE readback OK",
                           "Host NIC attached", "NE2000 RAM OK"):
                wait(result)
            if args.removable:
                assert "Floppy test FDC PASS 2880 blocks" in log.read_text()
                assert "CD-ROM test IDE PASS 1024 blocks" in log.read_text()
            screenshot("devices")
            for _ in range(6):
                key("down")
            assert log.read_text().count("HARDWARE TEST") == 2, "navigation repainted the whole menu"
            key("ret")
            wait("05  /  KEYBOARD", 2)
            for k in ("a", "b", "c", "ret"):
                key(k)
            wait("\nPASS", 5)
            wait("HARDWARE TEST", 3)
            key("down")
            key("ret")
            wait("06  /  MOUSE", 2)
            time.sleep(.4)
            # Compare the actual frames. Every pixel vacated by the cursor must
            # match the unoccupied panel in the following frame.
            screenshot("pointer-0")
            for i in (1, 2):
                send("mouse_move 25 10")
                screenshot(f"pointer-{i}")
            def pixels(i):
                ppm = (work / f"pointer-{i}.ppm").read_bytes()
                return ppm.split(b"\n", 3)[3]
            frames = [pixels(i) for i in range(3)]
            amber = bytes((255, 208, 103))
            positions = [{j for j in range(0, len(frame), 3) if frame[j:j+3] == amber}
                         for frame in frames]
            # A scaled 10x10 cursor may span one more pixel at a new origin.
            assert all(positions)
            assert max(map(len, positions)) <= min(map(len, positions)) * 1.22
            for i in (1, 2):
                assert positions[i-1].isdisjoint(positions[i]), "pointer did not move"
                for j in positions[i-1]:
                    assert frames[i][j:j+3] == bytes((40, 24, 23)), "pointer left a trail"
            send("mouse_button 1")
            send("mouse_button 0")
            wait("\nPASS", 6)
            if args.source == "xhci":
                wait("xHCI mouse report received")
            screenshot("summary")
            wait("HARDWARE TEST", 4)
            key("esc")
            key("ret")
            wait("Restart computer")
            screenshot("restart")
            key("ret")
            wait("HARDWARE TEST", 5)
            key("ret")
            wait("Restart computer", 2)
            key("right")
            key("ret")
            vm.wait(timeout=12)
            assert "confirmed diagnostic restart" in log.read_text(), "missing restart confirmation"
        finally:
            if vm.poll() is None:
                vm.terminate()
                vm.wait(timeout=10)
    check_sound(work / "tones.wav")
    print(f"{args.firmware} hardware menu, skip, RGB565, input and WAV checks passed")


if __name__ == "__main__":
    main()
