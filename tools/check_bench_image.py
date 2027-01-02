#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Check a staged delivery_bench image against the limits of the boards it is flashed onto (#3720).

The `delivery-bench-images` job in esp-idf.yml stages images that are flashed by hand onto
boards that carry other data, outside the image's own region. An image must leave that data
alone, so this tool fails the job when:

- the app ends at or past `APP_LIMIT`: its `flasher_args.json` offset plus the size of the
  `.bin` it names;
- a file the flasher writes (any `flash_files` entry, at its offset for its size) overlaps a
  `FORBIDDEN` range, the table is not at `TABLE_OFFSET` (in the manifest and as
  `CONFIG_PARTITION_TABLE_OFFSET`), or the app is not at `APP_OFFSET`;
- the BUILT partition table (the binary entries of `partition-table.bin`, not the CSV) is
  malformed (it fails closed: the entries must be followed by the MD5 record with a matching
  digest, then `0xFF` fill to the end), or declares an entry overlapping a `FORBIDDEN` range,
  an `nvs` or `phy_init` entry, or a factory app anywhere but `APP_OFFSET`;
- the app ELF links `nvs_flash_init` or any other `nvs_*` symbol (read with the toolchain's
  `nm`, from the ELF the build already produced), or `nm` lists no symbols at all;
- the build's `sdkconfig` is missing, or keeps PHY init data in a partition (`CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION=y`),
  which would read the `phy_init` partition the table must not declare.

On success it records `app_end`, `nvs: none` and the declared partitions in the staged
`image.json`, so a hand-flash request can quote them.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import subprocess
import sys
from pathlib import Path

APP_OFFSET = 0x10000
TABLE_OFFSET = 0x8000
APP_LIMIT = 0x1E0000
# [start, end) ranges no entry may touch: the boards' data below the app, and all above it.
FORBIDDEN = ((0x9000, 0xF000), (APP_LIMIT, 1 << 32))

ENTRY = struct.Struct("<2sBBII16sI")  # magic, type, subtype, offset, size, label, flags
MAGIC = b"\xaa\x50"
MD5_RECORD = b"\xeb\xeb" + b"\xff" * 14  # then the 16-byte MD5 of every entry before it
TYPE_APP, TYPE_DATA = 0, 1
SUBTYPE_FACTORY, SUBTYPE_PHY, SUBTYPE_NVS = 0, 1, 2
NVS_SYMBOL = re.compile(r"^(nvs_|nvs::)")
PHY_IN_PARTITION = "CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION=y"
TABLE_AT = f"CONFIG_PARTITION_TABLE_OFFSET={TABLE_OFFSET:#x}"


def parse_partitions(blob: bytes) -> list[dict]:
    """@brief The entries of a built partition table, in order. Raises ValueError on a malformed table.

    The format `gen_esp32part.py` writes: 32-byte entries, the MD5 record over them, then
    `0xFF` to the end. Anything else (a cut table, a wrong digest, a record that is neither,
    bytes after the digest) is refused rather than read as far as it parses.
    """
    if len(blob) % ENTRY.size:
        raise ValueError(f"the table is {len(blob)} B, not a whole number of {ENTRY.size}-byte records")
    at = 0
    while blob[at : at + 2] == MAGIC:
        at += ENTRY.size
    md5 = blob[at + len(MD5_RECORD) : at + ENTRY.size]
    if blob[at : at + len(MD5_RECORD)] != MD5_RECORD or md5 != hashlib.md5(blob[:at]).digest():
        raise ValueError(f"the record at {at:#x} is not the MD5 record over the {at // ENTRY.size} entries before it")
    if blob[at + ENTRY.size :].strip(b"\xff"):
        raise ValueError(f"the table holds data after its MD5 record at {at:#x}")
    parts = []
    for rec in range(0, at, ENTRY.size):
        _, ptype, subtype, offset, size, label, _ = ENTRY.unpack_from(blob, rec)
        name = label.split(b"\0", 1)[0].decode("ascii", "replace")
        parts.append({"name": name, "type": ptype, "subtype": subtype, "offset": offset, "size": size})
    return parts


def partition_errors(parts: list[dict]) -> list[str]:
    """@brief Every rule the declared partitions break, one message each."""
    errors = []
    factory = [p for p in parts if (p["type"], p["subtype"]) == (TYPE_APP, SUBTYPE_FACTORY)]
    if [p["offset"] for p in factory] != [APP_OFFSET]:
        errors.append(f"the factory app must be one entry at {APP_OFFSET:#x}; the table has {[hex(p['offset']) for p in factory]}")
    for p in parts:
        start, end = p["offset"], p["offset"] + p["size"]
        what = f"partition '{p['name']}' [{start:#x}, {end:#x})"
        if p["type"] == TYPE_DATA and p["subtype"] in (SUBTYPE_NVS, SUBTYPE_PHY):
            errors.append(f"{what} is a '{'nvs' if p['subtype'] == SUBTYPE_NVS else 'phy_init'}' partition; the image may declare neither")
        errors += [f"{what} overlaps the forbidden range [{lo:#x}, {hi:#x})" for lo, hi in FORBIDDEN if start < hi and lo < end]
    return errors


def app_end(manifest: dict, image_dir: Path) -> int:
    """@brief Where the app image ends: its manifest offset plus the size of its `.bin`."""
    app = manifest["app"]
    return int(app["offset"], 16) + (image_dir / app["file"]).stat().st_size


def flash_file_errors(manifest: dict, image_dir: Path) -> list[str]:
    """@brief Every rule the files the flasher writes break: placement, and the forbidden ranges."""
    errors = [
        f"the {key} is at {manifest[key]['offset']}, not {want:#x}"
        for key, want in (("partition-table", TABLE_OFFSET), ("app", APP_OFFSET))
        if int(manifest[key]["offset"], 16) != want
    ]
    for offset, rel in manifest["flash_files"].items():
        start = int(offset, 16)
        end = start + (image_dir / rel).stat().st_size
        errors += [
            f"flashing {rel} writes [{start:#x}, {end:#x}), which overlaps the forbidden range [{lo:#x}, {hi:#x})"
            for lo, hi in FORBIDDEN
            if start < hi and lo < end
        ]
    return errors


def nvs_symbols(nm_text: str) -> list[str]:
    """@brief The `nvs_*` symbols in demangled `nm -C` output (`<addr> <kind> <name>` or `<kind> <name>`)."""
    names = (line.split(maxsplit=2)[-1] for line in nm_text.splitlines() if len(line.split(maxsplit=2)) >= 2)
    return sorted({n for n in names if NVS_SYMBOL.match(n)})


def check(image_dir: Path, nm_text: str, sdkconfig: str) -> tuple[list[str], dict]:
    """@brief All errors for a staged image, and the fields `image.json` records when there are none."""
    manifest = json.loads((image_dir / "flasher_args.json").read_text(encoding="utf-8"))
    end = app_end(manifest, image_dir)
    errors = [] if end < APP_LIMIT else [f"the app ends at {end:#x}, at or past the limit {APP_LIMIT:#x}"]
    errors += flash_file_errors(manifest, image_dir)
    try:
        parts = parse_partitions((image_dir / manifest["partition-table"]["file"]).read_bytes())
    except ValueError as e:
        parts = []
        errors.append(f"malformed partition table: {e}")
    errors += partition_errors(parts)
    if not nm_text.strip():
        errors.append("nm listed no symbols, so the NVS rule cannot be checked (a stripped ELF?)")
    errors += [f"the app ELF links {s}; the image may not touch NVS" for s in nvs_symbols(nm_text)]
    lines = sdkconfig.splitlines()
    if TABLE_AT not in lines:
        errors.append(f"the sdkconfig does not set {TABLE_AT}")
    if PHY_IN_PARTITION in lines:
        errors.append(f"the sdkconfig sets {PHY_IN_PARTITION}; PHY init data must not need a phy_init partition")
    ranges = [{"name": p["name"], "type": p["type"], "offset": hex(p["offset"]), "size": hex(p["size"])} for p in parts]
    return errors, {"app_end": hex(end), "nvs": "none", "partitions": ranges}


def main(argv: list[str] | None = None) -> int:
    """@brief CLI: check a staged image and, when it passes, extend its `image.json`."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--image", required=True, type=Path, help="the staged image directory (hil_flash.py stage --out)")
    parser.add_argument("--elf", required=True, type=Path, help="the app ELF the build produced")
    parser.add_argument("--sdkconfig", type=Path, help="the build's sdkconfig (default: the one staged beside the image)")
    parser.add_argument("--nm", default="riscv32-esp-elf-nm", help="the toolchain's nm")
    args = parser.parse_args(argv)
    nm_text = subprocess.run([args.nm, "-C", str(args.elf)], check=True, capture_output=True, text=True).stdout
    sdkconfig = args.sdkconfig or args.image / "sdkconfig"
    if not sdkconfig.is_file():
        print(f"::error::{args.image.name}: no sdkconfig at {sdkconfig}; the image cannot be checked without it")
        return 1
    errors, fields = check(args.image, nm_text, sdkconfig.read_text(encoding="utf-8"))
    for e in errors:
        print(f"::error::{args.image.name}: {e}")
    if errors:
        return 1
    meta_path = args.image / "image.json"
    meta = json.loads(meta_path.read_text(encoding="utf-8")) if meta_path.is_file() else {}
    meta.update(fields)
    meta_path.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print(f"{args.image.name}: app_end {fields['app_end']} < {APP_LIMIT:#x}, nvs none, partitions {fields['partitions']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
