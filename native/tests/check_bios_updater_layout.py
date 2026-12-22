#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check that CHS padding belongs only to the standalone update disk."""
import runpy
import struct
import sys
import tempfile
import zlib
from pathlib import Path

NATIVE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(NATIVE))
installer = runpy.run_path(str(NATIVE / "install-image.py"))
pack = installer["pack_bios_updater"]
sector = installer["SECTOR"]


def check(build):
    with tempfile.TemporaryDirectory() as work:
        standalone = Path(work) / "standalone.img"
        embedded = Path(work) / "embedded.img"
        pack(standalone, build)
        pack(embedded, build, standalone=False)
        image = standalone.read_bytes()
        small = embedded.read_bytes()
        magic, count, checksum = struct.unpack_from("<8sII", small, 33 * sector)
        assert magic == b"B86BIOU1"
        assert len(small) == (34 + count) * sector
        assert zlib.crc32(small[34 * sector:]) == checksum
        assert len(small) <= installer["SPLASH"] * sector
        cylinder = 16 * 63 * sector
        assert image == small + bytes(-len(small) % cylinder)
        print(f"PASS BIOS updater layout ({len(small)} embedded, {len(image)} standalone)")


if __name__ == "__main__":
    check(Path(sys.argv[1]) if len(sys.argv) > 1 else installer["BUILD"])
