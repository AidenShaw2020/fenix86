#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise FTP on a disposable installed QEMU disk with two blank filesystems.

Provide empty raw FAT16 (32 MiB) and NTFS (48 MiB) filesystem images.
Use a fresh disk produced by check_install.py. Only a private copy is changed.
The host forwards control and passive ports on loopback only.
"""
import argparse
import ftplib
import io
import secrets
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
    for name in ("installed", "fat", "ntfs", "work"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--setup", type=Path, help="Boot installer USB instead")
    parser.add_argument("--multi", action="store_true", help="Attach a second SATA installation")
    parser.add_argument("--system-write", action="store_true", help="Test local opt-in")
    parser.add_argument("--qemu", type=Path, default=Path("C:/Program Files/qemu"))
    opts = parser.parse_args()
    q = opts.qemu.resolve()
    target = opts.installed.resolve(strict=True)
    nv = x64 = opts.firmware == "uefi64"
    if opts.multi and nv:
        parser.error("Use SATA for the two-disk test")
    if not target.is_file() or (opts.setup and not opts.setup.is_file()):
        parser.error("Use regular disk images")
    for path, size in ((opts.fat, 32), (opts.ntfs, 48)):
        if not path.is_file() or path.stat().st_size != size * 1048576:
            parser.error(f"Expected {size} MiB in {path}")
    sector = 4096 if nv else 512
    fw = "bios" if opts.firmware == "bios" else "uefi"
    mode = "ftp"
    work = opts.work.resolve()
    work.mkdir()
    disk = work / "test.img"
    shutil.copyfile(target, disk)
    with disk.open('r+b') as f:
        m = f.read(512)
        start = struct.unpack_from('<I', m, 470)[0] * sector + 1048576
        assert m[466] == 0xda and m[510:] == b'\x55\xaa'
        f.seek(start)
        assert not any(f.read(512))
        assert struct.unpack_from('<I', m, 474)[0] * sector > 86 * 1048576
        a = bytearray(512)
        for i, (lba, fs, kind) in enumerate([(2048, 'fat', 6), (69632, 'ntfs', 7)]):
            path = getattr(opts, fs)
            struct.pack_into('<B3xII', a, 450 + i * 16, kind, lba, path.stat().st_size // 512)
            f.seek(start + lba * 512)
            with path.open('rb') as image:
                shutil.copyfileobj(image, f)
        a[510:] = b'\x55\xaa'
        f.seek(start)
        f.write(a)

    arch = 'x86_64' if x64 else 'i386'
    net = 'user,restrict=on,id=n,hostfwd=tcp:127.0.0.1:24210-:21'
    net += ''.join(f',hostfwd=tcp:127.0.0.1:{port}-:{port}' for port in range(49152, 49184))
    args = [q / f'qemu-system-{arch}.exe', '-L', q / 'share', '-machine', 'pc,accel=tcg',
            '-cpu', 'qemu64' if x64 else 'qemu32', '-m', '512M', '-display', 'none',
            '-netdev', net, '-device', 'e1000,netdev=n', '-qmp', 'stdio', '-monitor', 'none',
            '-serial', f'file:{mode}.log', '-no-reboot']
    if fw == 'uefi':
        shutil.copyfile(q / 'share/edk2-i386-vars.fd', work / (mode + '-vars.fd'))
        args += ['-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={q}/share/edk2-{arch}-code.fd',
                 '-drive', f'if=pflash,format=raw,unit=1,file={mode}-vars.fd']
    args += ['-drive', f'if=none,id=os,format=raw,file={disk.name}']
    if nv:
        args += ['-device', 'nvme,serial=Fenix86-test-1,drive=os,bootindex=2,logical_block_size=4096,physical_block_size=4096']
    else:
        args += ['-device', 'ich9-ahci,id=sata', '-device', 'ide-hd,bus=sata.0,drive=os,bootindex=2']
    if opts.setup:
        src = opts.setup.resolve(strict=True)
        args += ['-drive', f'if=none,id=stick,format=raw,readonly=on,file={src}',
                 '-device', 'qemu-xhci,id=usb', '-device', 'usb-storage,bus=usb.0,drive=stick,bootindex=1']
    if opts.multi:
        args += ['-drive', f'if=none,id=clone,format=raw,snapshot=on,file={target}',
                 '-device', 'ide-hd,bus=sata.1,drive=clone,bootindex=3']
    log = work / (mode + '.log')
    with (work / (mode + '-qemu.log')).open('w') as err:
        p = subprocess.Popen(args, cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err, text=True)
        try:
            mon = Monitor(p)

            def key(name):
                mon.call('human-monitor-command', **{'command-line': 'sendkey ' + name + ' 60'})
                time.sleep(0.2)
            if opts.setup:
                wait_serial(p, log, 'installer: main menu', 150)
                time.sleep(1)
                key('up')
                key('up')
                key('ret')
            else:
                wait_serial(p, log, 'FTP boot prompt', 75)
                key('x')
            wait_serial(p, log, 'FTP panel ready', 70)
            time.sleep(1)
            pw = ''.join(secrets.choice('1234567890') for _ in range(16))
            for k in pw:
                key(k)
            key('down')
            if opts.system_write:
                key('ret')
                key('y')
            key('down')
            key('ret')
            wait_serial(p, log, 'FTP network ready', 45)
            ftp = ftplib.FTP(timeout=75)
            ftp.connect('127.0.0.1', 24210)
            ftp.login('fenix86', pw)
            print('volumes', ftp.nlst(), flush=True)
            if opts.multi:
                assert 'Fenix86-Disk2' in ftp.nlst()
            print('SYS', ftp.nlst('/Fenix86')[:6], flush=True)

            def transfer(path):
                data = secrets.token_bytes(2033 if opts.setup else 17402)
                ftp.storbinary('STOR ' + path, io.BytesIO(data))
                got = io.BytesIO()
                ftp.retrbinary('RETR ' + path, got.write)
                assert data == got.getvalue()
                print('matched', path, ftp.size(path), flush=True)
                ftp.delete(path)
            if opts.system_write:
                transfer('/Fenix86/TEST.TXT')
            else:
                try:
                    ftp.storbinary('STOR /Fenix86/TEST.TXT', io.BytesIO(b'test'))
                except ftplib.error_perm as ex:
                    assert str(ex).startswith('550')
                else:
                    raise AssertionError('unexpected ESP write')
            for root in ['/Guest1', '/Guest2']:
                print(root, ftp.nlst(root)[:4], flush=True)
                transfer(root + '/TEST.TXT')
                ftp.mkd(root + '/Folder')
                transfer(root + '/Folder/Nested.txt')
                ftp.rmd(root + '/Folder')
                assert not ftp.nlst(root), 'guest test volume must be empty after deletion'
            ftp.quit()
            key('ret')
            wait_serial(p, log, 'FTP stopped', 10)
            print('FTP PASS', opts.firmware)
        finally:
            if p.poll() is None:
                p.terminate()
                p.wait(timeout=10)


if __name__ == "__main__":
    main()
