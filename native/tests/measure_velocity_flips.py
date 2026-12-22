#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure Velocity9x primary flips confirmed by the scanout in a running QEMU VM."""

import argparse
import json
from pathlib import Path
import socket
import time

from measure_scanout import qmp_request

COUNTER_OFFSET = 0x095c
COMPLETE_MAGIC = 0x31434656
DWORD_MASK = (1 << 32) - 1


def read_counter(stream, address):
    before = time.monotonic()
    reply = qmp_request(stream, "human-monitor-command", **{
        "command-line": f"xp/2wx {address:#x}",
    })
    after = time.monotonic()
    location, separator, words = reply.strip().partition(":")
    if not separator or int(location, 16) != address:
        raise ValueError(f"unexpected QEMU memory reply: {reply!r}")
    count, signature = (int(word, 16) for word in words.split())
    if not 0 <= count <= DWORD_MASK or signature != COMPLETE_MAGIC:
        raise ValueError("the Velocity9x VFC1 counter is unavailable")
    return count, (before + after) / 2


def measure(port, name, aperture, seconds):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as conn, conn.makefile("rwb") as stream:
        if "QMP" not in json.loads(stream.readline()):
            raise ValueError("the connected service is not QMP")
        qmp_request(stream, "qmp_capabilities")
        if qmp_request(stream, "query-name").get("name") != name:
            raise ValueError("QEMU instance does not match the requested test")
        if qmp_request(stream, "query-status")["status"] != "running":
            raise ValueError("QEMU must be running during the measurement")
        address = aperture + COUNTER_OFFSET
        start_count, start = read_counter(stream, address)
        time.sleep(seconds)
        end_count, end = read_counter(stream, address)
    count = (end_count - start_count) & DWORD_MASK
    elapsed = end - start
    return {"metric": "completed Velocity9x primary flips", "seconds": elapsed,
            "completed_before": start_count, "completed_after": end_count,
            "completed_flips": count, "completed_fps": count / elapsed}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--name", required=True, help="exact QEMU instance name")
    parser.add_argument("--aperture", type=lambda value: int(value, 0), required=True,
                        help="physical address of the QEMU RAM backing the F86GCU aperture")
    parser.add_argument("--seconds", type=float, default=20)
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    if args.aperture <= 0 or args.aperture & 3 or args.aperture > (1 << 64) - 8 - COUNTER_OFFSET:
        parser.error("--aperture must be a positive, DWORD-aligned physical address")
    if not 0 < args.seconds < float("inf"):
        parser.error("--seconds must be positive and finite")
    result = json.dumps(measure(args.port, args.name, args.aperture, args.seconds), indent=2)
    if args.report:
        with args.report.open("x", encoding="utf-8") as report:
            report.write(result + "\n")
    print(result)


if __name__ == "__main__":
    main()
