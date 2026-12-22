#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Create a dedicated Fenix86 settings disk image."""
import argparse
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("output", type=Path)
parser.add_argument("--block-size", type=int, choices=(512, 4096), default=512,
                    help="Logical block size of the dedicated settings medium")
args = parser.parse_args()
with args.output.open("xb") as disk:
    disk.write(b"BARE86-SETTINGS4K1" if args.block_size == 4096 else b"BARE86-SETTINGS1")
    disk.truncate(2048 * 512)
