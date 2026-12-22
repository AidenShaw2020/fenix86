#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Copy a raw guest hard disk into a prepared Fenix86 persistent SATA, NVMe or USB image."""

import argparse
import os
import struct
from pathlib import Path

IDE_FOOTER = struct.Struct('<16sI492x')
IDE_IDENTITY = b'BARE86-IDE1'
PCI_IDENTITY = b'BARE86-DISK1'
PCI_HEADER = struct.Struct('<16sQI')


def prepare(source, target, block_size=512, *, ide=False):
    if block_size not in (512, 4096) or (ide and block_size != 512):
        raise ValueError('unsupported logical block size')
    with source.open('rb') as guest:
        size = os.fstat(guest.fileno()).st_size
        maximum = (128 << 30) if ide else (2 << 40)
        if not 0 < size <= maximum - block_size or size % block_size:
            raise ValueError('raw guest disk must contain whole logical blocks and leave room for the identity')
        if guest.read(4) == b'QFI\xfb':
            raise ValueError('source is QCOW2, convert it to raw first')
        for candidate in (512, 4096):
            if size < candidate:
                continue
            guest.seek(size - candidate)
            if guest.read(16).rstrip(b'\0') in (IDE_IDENTITY, PCI_IDENTITY):
                raise ValueError('source already has a Fenix86 persistent disk identity')
        footer = (IDE_FOOTER.pack(IDE_IDENTITY, size // 512) if ide else
                  PCI_HEADER.pack(PCI_IDENTITY, size, block_size).ljust(block_size, b'\0'))
        guest.seek(0)
        with target.open('xb') as disk:
            remaining = size
            while remaining:
                data = guest.read(min(remaining, 1024 * 1024))
                if not data:
                    raise ValueError('source was truncated during copy')
                disk.write(data)
                remaining -= len(data)
            disk.write(footer)


def main(*, ide=False):
    description = 'Copy a raw guest disk into a prepared Fenix86 persistent IDE image.' if ide else __doc__
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument('source', type=Path)
    parser.add_argument('target', type=Path)
    if not ide:
        parser.add_argument('--block-size', type=int, choices=(512, 4096), default=512,
                            help='Logical block size of the companion drive')
    args = parser.parse_args()
    try:
        prepare(args.source, args.target, 512 if ide else args.block_size, ide=ide)
    except (OSError, ValueError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
