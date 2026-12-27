#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""The esp32c6 flash and stack pins, as tripwire bands read from one sorted data file (#3474).

tools/esp_size_gate.py (per-transport flash rows) and tools/esp_stack_gate.py (worst static
stack rows) compare what they measure with the pins in `tools/esp_pins.jsonl`. Each pin is one
JSON object on its own line, `{"gate": "flash"|"stack", "image": ..., "row": ..., "pin": N}`,
sorted by (gate, image, row) with a blank line between rows, so changes to two different rows
never touch the same or adjacent lines and two pull requests that move different rows merge
without a conflict. Why a pin moved lives in the git history of that file, not beside it.

A pin is a tripwire, not a budget:

* a row at or under its pin passes; under it, the report says "re-pin down" (info, never a
  failure), and the next re-pin tightens the ratchet;
* a row over its pin by at most its gate's band (BANDS: flash +64 B, stack +16 B) passes with
  a `::warning::`;
* a row past the band fails until it is re-pinned.

Re-pin a row, which rewrites the file in sorted order:

    python3 tools/esp_pins.py set flash full_node "datagram (UDP)" 2360

A pin of `-` removes the row. Stdlib only.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import sys

PINS_FILE = pathlib.Path(__file__).resolve().parent / "esp_pins.jsonl"
# The band a row may sit over its pin and still pass, per gate.
BANDS = {"flash": 64, "stack": 16}


def load(path: pathlib.Path = PINS_FILE) -> dict[tuple[str, str, str], int]:
    """Return {(gate, image, row): pin bytes} from the data file; blank lines are separators."""
    pins: dict[tuple[str, str, str], int] = {}
    for n, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip():
            continue
        r = json.loads(line)
        key = (r["gate"], r["image"], r["row"])
        if r["gate"] not in BANDS or not isinstance(r["pin"], int) or key in pins:
            raise ValueError(f"{path.name}:{n}: bad or duplicate pin row: {line}")
        pins[key] = r["pin"]
    return pins


def pins_for(gate: str, image: str, path: pathlib.Path = PINS_FILE) -> dict[str, int]:
    """Return {row: pin bytes} for one gate on one image."""
    return {row: pin for (g, i, row), pin in load(path).items() if (g, i) == (gate, image)}


def dump(pins: dict[tuple[str, str, str], int]) -> str:
    """The data file's text: one row per line, sorted, a blank line between rows."""
    rows = [json.dumps({"gate": g, "image": i, "row": r, "pin": p}, ensure_ascii=False)
            for (g, i, r), p in sorted(pins.items())]
    return "\n\n".join(rows) + "\n"


def judge(got: int, pin: int, gate: str) -> tuple[str, bool, str | None]:
    """Compare @p got with @p pin in @p gate's band: (verdict, failed, warning or None)."""
    band = BANDS[gate]
    if got > pin + band:
        return (f"FAIL (+{got - pin:,} B over its pin, past the +{band} B band: re-pin)", True,
                None)
    if got > pin:
        return (f"PASS (+{got - pin:,} B within the +{band} B band)", False,
                f"+{got - pin:,} B over its pin {pin:,} B, within the +{band} B band")
    if got < pin:
        return f"PASS ({pin - got:,} B under: re-pin down)", False, None
    return "PASS", False, None


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("set", help="re-pin one row (pin `-` removes it); rewrites sorted")
    s.add_argument("gate", choices=sorted(BANDS))
    s.add_argument("image")
    s.add_argument("row")
    s.add_argument("pin")
    s.add_argument("--file", type=pathlib.Path, default=PINS_FILE)
    args = ap.parse_args(argv)

    pins = load(args.file)
    key = (args.gate, args.image, args.row)
    if args.pin == "-":
        if pins.pop(key, None) is None:
            print(f"no pin for {key}", file=sys.stderr)
            return 1
    else:
        pins[key] = int(args.pin)
    args.file.write_text(dump(pins), encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
