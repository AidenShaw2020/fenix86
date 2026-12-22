#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the freestanding runtime's RGB splash from the supplied PNG."""

from pathlib import Path
from PIL import Image

HERE = Path(__file__).resolve().parent
with Image.open(HERE / "fenix86-splash.png") as logo:
    pixels = logo.convert("RGB").resize((640, 424), Image.Resampling.LANCZOS)
    (HERE / "fenix86-splash.rgb").write_bytes(pixels.tobytes())
