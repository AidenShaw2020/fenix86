#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure a lower bound for visible frame changes on an existing QEMU display."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import socket
import statistics
import tempfile
import time


def qmp_request(stream, command, **arguments):
    stream.write(json.dumps({"execute": command, "arguments": arguments}).encode() + b"\n")
    stream.flush()
    while reply := stream.readline():
        message = json.loads(reply)
        if "error" in message:
            raise RuntimeError(message["error"])
        if "return" in message:
            return message["return"]
    raise EOFError(f"QEMU closed the connection during {command}")


def measure(port, seconds, crop, name, capture_hz=None):
    from PIL import Image

    interval = 0 if capture_hz is None else 1 / capture_hz
    with socket.create_connection(("127.0.0.1", port), timeout=5) as conn, \
            conn.makefile("rwb") as stream, tempfile.TemporaryDirectory(prefix="fenix86-fps-") as work:
        if "QMP" not in json.loads(stream.readline()):
            raise ValueError("the connected service is not QMP")
        qmp_request(stream, "qmp_capabilities")
        if qmp_request(stream, "query-name").get("name") != name:
            raise ValueError("QEMU instance does not match the requested test")
        if qmp_request(stream, "query-status")["status"] != "running":
            raise ValueError("QEMU must be running during the measurement")
        capture = Path(work) / "screen.ppm"
        previous = None
        timestamps = []
        changed = 0
        next_capture = 0
        while not timestamps or timestamps[-1] - timestamps[0] < seconds:
            remaining = next_capture - time.monotonic()
            if remaining > 0:
                time.sleep(remaining)
            before = time.monotonic()
            qmp_request(stream, "screendump", filename=str(capture))
            timestamps.append((before + time.monotonic()) / 2)
            with Image.open(capture) as image:
                if not (0 <= crop[0] < crop[2] <= image.width and 0 <= crop[1] < crop[3] <= image.height):
                    raise ValueError(f"crop is outside the {image.width}x{image.height} output")
                digest = hashlib.blake2s(image.crop(crop).tobytes()).digest()
            if previous is not None and digest != previous:
                changed += 1
            previous = digest
            next_capture = before + interval

    elapsed = timestamps[-1] - timestamps[0]
    gaps = [b - a for a, b in zip(timestamps, timestamps[1:])]
    return {"metric": "observed visible changes, lower bound on distinct frame rate",
            "crop": crop, "seconds": elapsed, "screenshots": len(timestamps),
            "visible_changes": changed, "visible_changes_per_second": changed / elapsed,
            "target_capture_hz": capture_hz, "capture_rate": len(gaps) / elapsed,
            "median_capture_gap_ms": statistics.median(gaps) * 1000,
            "max_capture_gap_ms": max(gaps) * 1000}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--name", required=True)
    parser.add_argument("--seconds", type=float, default=20)
    parser.add_argument("--capture-hz", type=float,
                        help="pace QMP captures at this maximum rate")
    parser.add_argument("--crop", type=int, nargs=4, required=True, metavar=("LEFT", "TOP", "RIGHT", "BOTTOM"))
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    if not 0 < args.seconds < float("inf"):
        parser.error("--seconds must be positive and finite")
    if args.capture_hz is not None and not (
            0 < args.capture_hz < float("inf") and math.isfinite(1 / args.capture_hz)):
        parser.error("--capture-hz must be positive and finite")
    result = json.dumps(measure(args.port, args.seconds, args.crop, args.name, args.capture_hz), indent=2)
    if args.report:
        with args.report.open("x", encoding="utf-8") as report:
            report.write(result + "\n")
    print(result)


if __name__ == "__main__":
    main()
