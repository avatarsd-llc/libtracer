#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""What each part of the baremetal node costs (#3260), read from its link map.

    python3 tools/baremetal_footprint.py <node.map|check.map> [--pins] [--objects]

One row per part, in bytes of flash (code and constants), .data (flash and RAM) and .bss. The
linker already dropped what the image does not reach, so a row is what the part really adds.
`--objects` lists every object under its part. `--pins` fails when a pinned part grew past its
figure, and skips the comparison on another compiler than the pins' (#1138). The lwIP and C library
rows are reported and never pinned: neither is libtracer's code. The map counts a merged string
once per object that has it, so the flash total reads up to 1% over `size`. Stdlib only.
"""
from __future__ import annotations

import argparse
import collections
import re

from cortexm0_footprint import PINNED_TOOLCHAIN, _repo_root, _toolchain_id

# (part, object path fragment), first match wins.
PARTS = (
    ("lwip-raw block", r"(raw_socket|wait_lwip_raw|socket_send_raw)\.cpp"),
    ("platform: BSD names, runtime", r"(bsd_calls|runtime)\.cpp"),
    ("socket endpoint block", r"posix_endpoint\.cpp"),
    ("udp link", "libtracer_udp"),
    ("tcp link", "libtracer_tcp"),
    ("links/common", "libtracer_links_common"),
    ("router and resolver", r"core\.a\((fwd_|op_resolve)"),
    ("graph and memory", "libtracer_core"),
    ("lwIP", "lwipcore"),
    ("C and C++ library", r"arm-none-eabi|/lib/gcc/"),
    ("application", ""),
)
SECTIONS = {".text": 0, ".ARM.exidx": 0, ".ARM.extab": 0, ".init_array": 0, ".init": 0, ".fini": 0,
            ".data": 1, ".tdata": 1, ".tbss": 2, ".bss": 2}
# Flash plus .data, and .bss, for a Cortex-M0 at -Os with 8 descriptor records of 124 B.
PINS = {"lwip-raw block": (2919, 996)}


def read_map(path: str) -> dict[str, dict[str, list[int]]]:
    """{part: {object: [flash, data, bss]}} of the sections the linker kept."""
    text = open(path, encoding="utf-8").read().split("Linker script and memory map", 1)[1]
    parts: dict[str, dict[str, list[int]]] = {name: {} for name, _ in PARTS}
    column = None
    # An input section whose name is long puts its address on the next line: join the two.
    for line in re.sub(r"\n (\S+)\n +0x", r"\n \1 0x", text).splitlines():
        head = re.match(r"(\.\S+)", line)
        if head:
            column = SECTIONS.get(head.group(1))
        row = re.match(r" (\S+) +0x[0-9a-f]+ +0x([0-9a-f]+) (\S.*)$", line)
        if column is None or not row or not int(row.group(2), 16) or row.group(1) == "*fill*":
            continue
        obj = row.group(3)
        part = next(name for name, pattern in PARTS if re.search(pattern, obj))
        parts[part].setdefault(obj, [0, 0, 0])[column] += int(row.group(2), 16)
    return parts


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("map")
    ap.add_argument("--pins", action="store_true")
    ap.add_argument("--objects", action="store_true")
    args = ap.parse_args()
    parts = read_map(args.map)
    total = collections.Counter()
    over = []
    print("| Part | Flash | .data | .bss |\n| --- | ---: | ---: | ---: |")
    for part, objects in parts.items():
        text, data, bss = (sum(o[i] for o in objects.values()) for i in range(3))
        total.update(text=text, data=data, bss=bss)
        print(f"| {part} | {text:,} | {data:,} | {bss:,} |")
        if args.objects:
            for obj, (t, d, b) in sorted(objects.items(), key=lambda kv: -sum(kv[1])):
                print(f"|   {obj.rsplit('/', 1)[-1]} | {t:,} | {d:,} | {b:,} |")
        if part in PINS and (text + data > PINS[part][0] or bss > PINS[part][1]):
            over.append(f"{part}: flash {text + data:,} B, .bss {bss:,} B, pinned "
                        f"{PINS[part][0]:,} B and {PINS[part][1]:,} B")
    print(f"| **Total** | {total['text']:,} | {total['data']:,} | {total['bss']:,} |")
    if not args.pins:
        return 0
    got = _toolchain_id("arm-none-eabi-g++", _repo_root())
    if got != PINNED_TOOLCHAIN:
        print(f"::notice::the pins are for {PINNED_TOOLCHAIN}, this is {got}: not compared")
        return 0
    for line in over:
        print(f"::error::{line}")
    return 1 if over else 0


if __name__ == "__main__":
    raise SystemExit(main())
