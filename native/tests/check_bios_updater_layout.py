#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check dynamic BIOS layout, runtime growth and standalone CHS padding."""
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


def check_runtime(build):
    bios = runpy.run_path(str(NATIVE / "bios-image.py"))
    for name, bits in (("ia32", 32), ("x64", 64)):
        pe = bytearray((build / f"bios-{name}.pe").read_bytes())
        size_field = struct.unpack_from("<I", pe, 60)[0] + 24 + 56
        size = max(24 << 20, struct.unpack_from("<I", pe, size_field)[0])
        struct.pack_into("<I", pe, size_field, size)
        assert len(bios["flatten"](pe, bits)[0]) == size
        for invalid in (size - 1, 0xfffff000):
            struct.pack_into("<I", pe, size_field, invalid)
            try:
                bios["flatten"](pe, bits)
            except ValueError:
                continue
            raise AssertionError("invalid runtime size accepted")


def check(build):
    check_runtime(build)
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
        layout = installer["installer_layout"]
        assert layout(65304 * sector, 73728 * sector) == (139264, 65536)
        for size in (len(small), 65304 * sector + 1, 128 << 20):
            header, diag = layout(size, (64 << 20) + 1)
            assert size <= (diag - 232) * sector
            assert (header - diag) * sector >= (64 << 20) + 1
        cylinder = 16 * 63 * sector
        assert image == small + bytes(-len(small) % cylinder)
        print(f"PASS BIOS updater layout ({len(small)} embedded, {len(image)} standalone)")


if __name__ == "__main__":
    check(Path(sys.argv[1]) if len(sys.argv) > 1 else installer["BUILD"])
