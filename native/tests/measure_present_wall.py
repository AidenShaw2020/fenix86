#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Bracket the Velocity9x presentation probe's visible start and finish in QEMU."""

import argparse
import json
from pathlib import Path
import socket
import tempfile
import time

from PIL import Image

from measure_scanout import qmp_request


MARKERS = {
    "baseline": ((248, 0, 248), (255, 0, 255)),
    "work": ((8, 0, 0), (0, 16, 0)),
    "finish": ((0, 252, 248), (0, 255, 255)),
}


def marker(capture, point):
    x, y = point
    with Image.open(capture) as image:
        if not (0 <= x <= image.width - 8 and 0 <= y <= image.height - 8):
            raise ValueError(f"sampling region is outside the {image.width}x{image.height} output")
        patch = image.crop((x, y, x + 8, y + 8)).convert("RGB")
    if any(maximum - minimum > 2 for minimum, maximum in patch.getextrema()):
        return None
    rgb = patch.getpixel((4, 4))
    for phase, colors in MARKERS.items():
        if any(all(abs(a - b) <= 3 for a, b in zip(rgb, color)) for color in colors):
            return phase
    return None


def measure(port, name, point, timeout, enter=False):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as conn, \
            conn.makefile("rwb") as stream, tempfile.TemporaryDirectory(prefix="fenix86-present-") as work:
        if "QMP" not in json.loads(stream.readline()):
            raise ValueError("the connected service is not QMP")
        qmp_request(stream, "qmp_capabilities")
        if qmp_request(stream, "query-name").get("name") != name:
            raise ValueError("QEMU instance does not match the requested test")
        if qmp_request(stream, "query-status")["status"] != "running":
            raise ValueError("QEMU must be running during the measurement")
        if enter:
            qmp_request(stream, "human-monitor-command", **{"command-line": "sendkey ret 150"})
        capture = Path(work) / "screen.ppm"
        previous = None
        start = None
        armed = False
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            before = time.monotonic()
            qmp_request(stream, "screendump", filename=str(capture))
            after = time.monotonic()
            phase = marker(capture, point)
            if not armed:
                armed = phase == "baseline"
            elif start is None and phase == "work":
                start = (previous, after)
            elif start is not None and phase == "finish":
                stop = (previous, after)
                return {
                    "metric": "host time between observed first and last workload frames",
                    "clock": "host monotonic",
                    "sample_origin": point,
                    "pause_between_captures_ms": 80,
                    "start_uncertainty_ms": (start[1] - start[0]) * 1000,
                    "stop_uncertainty_ms": (stop[1] - stop[0]) * 1000,
                    "wall_seconds_min": stop[0] - start[1],
                    "wall_seconds_max": stop[1] - start[0],
                }
            previous = before
            time.sleep(.08)
    phase = "workload finish" if start else "workload start" if armed else "baseline marker"
    raise TimeoutError(f"no {phase} observed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--name", required=True)
    parser.add_argument("--point", type=int, nargs=2, required=True, metavar=("X", "Y"))
    parser.add_argument("--timeout", type=float, default=120)
    parser.add_argument("--report", type=Path)
    parser.add_argument("--enter", action="store_true", help="Press Enter on the verified Run dialog before sampling")
    args = parser.parse_args()
    if not 0 < args.timeout < float("inf"):
        parser.error("--timeout must be positive and finite")
    result = json.dumps(measure(args.port, args.name, args.point, args.timeout, args.enter), indent=2)
    if args.report:
        with args.report.open("x", encoding="utf-8") as file:
            file.write(result + "\n")
    print(result)


if __name__ == "__main__":
    main()



