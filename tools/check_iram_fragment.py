#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Hold the ESP-IDF hot-path linker fragments to the code they name (#3288).

``cpp/platform/esp-idf/libtracer/iram/*.lf`` place functions in IRAM by mangled name, and
ESP-IDF's linker-script generator ignores a name that matches nothing: a rename or a changed
parameter would quietly send a function back to flash. Three checks, each run by what it needs:

(no option)       The fragments against the sources, with no build: each names an object that a
                  source file compiles to, once, with the ``noflash_text`` scheme; and every
                  function the symbol ratchet pins (``cpp/bench/symbol_ratchet.json``) is placed
                  by one of them or has a ``# not placed: <symbol>: <reason>`` line.
--archive LIB     Every name has its own section in the built ``libtracer.a``. A missing one
                  fails: renamed, or split by the compiler (the clone is then named).
--map MAP         Every name the link kept lies in the IRAM output section, and so does every clone
                  the compiler made of one (``<name>.part.0``, ``.constprop.0``, ``.isra.0``): a
                  fragment places a clone only when an entry names it. The bytes of each group
                  and function are printed. A name the linker dropped as unreferenced is listed,
                  not failed; a group with nothing placed fails.
--archive with --map
                  What the placed functions call, from the archive's relocations. A call to a
                  function that only a group this build leaves off places fails: the group
                  does not stand alone. Every other called function of libtracer.a that the
                  link put in flash is listed, not failed.
--off-map MAP     A build with the option off places nothing of libtracer.a in IRAM.

``--groups`` limits the built checks to the groups that build enables.
Exit status: 0 clean, 1 a finding, 2 the input could not be read.
"""
import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FRAGMENTS = ROOT / "cpp" / "platform" / "esp-idf" / "libtracer" / "iram"
RATCHET = ROOT / "cpp" / "bench" / "symbol_ratchet.json"
SCHEME = "noflash_text"
ARCHIVE = "libtracer.a"

ENTRY_RE = re.compile(r"^\s+([A-Za-z0-9_]+):([A-Za-z0-9_$.]+)\s+\((\w+)\)\s*$")
NOT_PLACED_RE = re.compile(r"^#\s+not placed: (.+?): (\S.*)$")
# `objdump -h`: a member's heading, and a section row.
MEMBER_RE = re.compile(r"^(\S+?)(?:\.cpp)?\.(?:obj|o):\s+file format")
SECTION_RE = re.compile(r"^\s*\d+\s+(\.\S+)\s+([0-9a-f]+)\s")
# `objdump -r`: a section's relocations, and one row (the target, without its addend).
RELOC_HEAD_RE = re.compile(r"^RELOCATION RECORDS FOR \[(\.\S+)\]:")
RELOC_ROW_RE = re.compile(r"^[0-9a-f]+\s+R_\S+\s+(\S+?)(?:[+-]0x[0-9a-f]+)?$")
# GNU ld's map: an output section at column 0, an input section one column in. The address may
# sit on the next line when the name is long.
OUTPUT_RE = re.compile(r"^(\.\S+)(?:\s|$)")
INPUT_RE = re.compile(r"^ (\.\S+)(?:\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(.*))?$")
PLACE_RE = re.compile(r"^\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(.*)$")
FILE_RE = re.compile(r"(?:^|[/\\])" + re.escape(ARCHIVE) + r"\(([^)]+?)(?:\.cpp)?\.(?:obj|o)\)")
TEXT_PREFIXES = (".text.", ".literal.")  # Xtensa keeps a function's literals beside its code


class InputError(Exception):
    """An input that is missing or not what it should be."""


def parse_fragment(text, name):
    """Return ``(entries, not_placed, errors)`` of one .lf file."""
    entries, not_placed, errors = [], {}, []
    archives = re.findall(r"^archive:\s*(\S+)\s*$", text, re.M)
    if archives != [ARCHIVE]:
        errors.append(f"{name}: wants one mapping with `archive: {ARCHIVE}`, has {archives}")
    in_entries = False
    for number, line in enumerate(text.splitlines(), 1):
        declined = NOT_PLACED_RE.match(line)
        if declined:
            not_placed[declined.group(1)] = declined.group(2)
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        if line.startswith("entries:"):
            in_entries = True
        elif in_entries:
            match = ENTRY_RE.match(line)
            if not match:
                errors.append(f"{name}:{number}: not an `object:symbol (scheme)` entry")
            elif match.group(3) != SCHEME:
                errors.append(f"{name}:{number}: scheme {match.group(3)}, expected {SCHEME}")
            else:
                entries.append((match.group(1), match.group(2)))
    if not entries:
        errors.append(f"{name}: names no function")
    return entries, not_placed, errors


def mangled_core(symbol):
    """The nested-name part of @p symbol's mangled form: ``tr::graph::graph_t::fan_out(`` gives
    ``2tr5graph7graph_t7fan_out``. Return type, arguments and template arguments are dropped."""
    depth, plain = 0, []
    for char in symbol:
        depth += (char == "<") - (char == ">")
        if depth == 0 and char != ">":
            plain.append(char)
    name = "".join(plain).split("(")[0].split()[-1]
    return "".join(f"{len(part)}{part}" for part in name.split("::"))


def check_sources(groups, not_placed, ratchet, source_names):
    """The checks that need no build. @p groups maps a group to its entries."""
    errors, seen = [], {}
    for group, entries in groups.items():
        for obj, symbol in entries:
            if symbol in seen:
                errors.append(f"{group}: {symbol} is already in {seen[symbol]}")
            seen[symbol] = group
            if obj not in source_names:
                errors.append(f"{group}: object {obj}: no source file {obj}.cpp under cpp/")
    for pinned in ratchet:
        core = mangled_core(pinned)
        placed = any(core + "E" in s or core + "I" in s for s in seen)
        declined = [k for k in not_placed if mangled_core(k) == core]
        if placed and declined:
            errors.append(f"{pinned}: placed, and also marked `not placed`")
        elif not placed and not declined:
            errors.append(f"{pinned}: the symbol ratchet pins it as hot, and no fragment places it; "
                          "add an entry, or a `# not placed: <symbol>: <reason>` line")
    ratcheted = {mangled_core(p) for p in ratchet}
    for declined in not_placed:
        if mangled_core(declined) not in ratcheted:
            errors.append(f"`not placed: {declined}`: the symbol ratchet does not pin it; remove "
                          "the line")
    return errors


def archive_sections(text):
    """``{(object, section): bytes}`` from `objdump -h` of an archive."""
    sections, member = {}, None
    for line in text.splitlines():
        heading = MEMBER_RE.match(line)
        if heading:
            member = heading.group(1)
            continue
        row = SECTION_RE.match(line)
        if row and member:
            sections[(member, row.group(1))] = int(row.group(2), 16)
    if not sections:
        raise InputError("no object sections found: is this `objdump -h` of an archive?")
    return sections


def check_archive(groups, sections):
    """One finding for each named function without a section of its own in the archive."""
    errors = []
    for group, entries in groups.items():
        for obj, symbol in entries:
            if (obj, ".text." + symbol) in sections:
                continue
            text = f"{group}: {obj}:{symbol}: not in the built {ARCHIVE}"
            clones = [s for o, s in sections if o == obj and s.startswith(f".text.{symbol}.")]
            others = [o for o, s in sections if s == ".text." + symbol]
            if clones:
                text += f"; the compiler split it into {', '.join(sorted(clones))}"
            elif others:
                text += f"; it is in {', '.join(sorted(others))}"
            errors.append(text)
    return errors


def archive_calls(text):
    """``{(object, function): {symbol}}``: what each function's code and literals refer to, from
    `objdump -r` of an archive. A reference to a section (``.text.<name>``) gives ``<name>``."""
    calls, member, function = {}, None, None
    for line in text.splitlines():
        heading = MEMBER_RE.match(line)
        if heading:
            member, function = heading.group(1), None
            continue
        head = RELOC_HEAD_RE.match(line)
        if head:
            name = head.group(1)
            prefix = next((p for p in TEXT_PREFIXES if name.startswith(p)), None)
            function = name[len(prefix):] if prefix and member else None
            continue
        row = RELOC_ROW_RE.match(line)
        if row and function:
            target = row.group(1)
            prefix = next((p for p in TEXT_PREFIXES if target.startswith(p)), None)
            calls.setdefault((member, function), set()).add(target[len(prefix):] if prefix
                                                            else target)
    return calls


def check_calls(groups, built, calls, placed):
    """Return ``(errors, report)`` of what the placed functions of the @p built groups call."""
    owner = {symbol: group for group, entries in groups.items() for _, symbol in entries}
    where = {name: section for (_, name), (section, _) in placed.items()}
    errors, report = [], []
    for group, entries in built.items():
        in_flash = set()
        for key in entries:
            if not is_iram(placed.get(key, ("", 0))[0]):
                continue
            for target in sorted(calls.get(key, ())):
                if target == key[1] or target not in where or is_iram(where[target]):
                    continue
                other = owner.get(target) or owner.get(target.split(".")[0])
                if other and other not in built:
                    errors.append(f"{group}: {key[1]} calls {target}, which only the group "
                                  f"{other} places, and this build leaves {other} off")
                else:
                    in_flash.add(target)
        report.append(f"{group}: {len(in_flash)} called functions of {ARCHIVE} in flash")
        report += [f"  {target}" for target in sorted(in_flash)]
    return errors, report


def map_placements(text):
    """``{(object, function): (output section, bytes)}`` of ARCHIVE's code, from a linker map."""
    start = text.find("Linker script and memory map")
    if start < 0:
        raise InputError("no `Linker script and memory map`: is this a GNU ld map?")
    placed, output, pending = {}, None, None
    for line in text[start:].splitlines():
        if pending:
            name, pending = pending, None
            place = PLACE_RE.match(line)
        else:
            head = OUTPUT_RE.match(line)
            if head:
                output = head.group(1)
                continue
            row = INPUT_RE.match(line)
            if not row:
                continue
            name = row.group(1)
            if row.group(2) is None:
                pending = name
                continue
            place = re.match(r"([0-9a-f]+) ([0-9a-f]+) (.*)", " ".join(row.group(2, 3, 4)))
        if not place or int(place.group(2), 16) == 0:
            continue
        member = FILE_RE.search(place.group(3))
        prefix = next((p for p in TEXT_PREFIXES if name.startswith(p)), None)
        if member and prefix:
            key = (member.group(1), name[len(prefix):])
            size = int(place.group(2), 16) + placed.get(key, (output, 0))[1]
            placed[key] = (output, size)
    if not placed:
        raise InputError(f"the map places no function of {ARCHIVE}")
    return placed


def is_iram(section):
    """Whether an output section is the chips' instruction RAM."""
    return section.startswith(".iram")


def check_map(groups, placed):
    """Return ``(errors, report)`` of the linked image's placements."""
    errors, report = [], []
    for group, entries in groups.items():
        sizes, dropped = {}, []
        for key in entries:
            errors += [f"{group}: {obj}:{name}: a clone of {key[1]}, linked into {section}, not "
                       "IRAM; name it in the fragment" for (obj, name), (section, _) in
                       placed.items() if obj == key[0] and name.startswith(key[1] + ".")
                       and not is_iram(section) and (obj, name) not in entries]
            if key not in placed:
                dropped.append(key[1])
                continue
            section, size = placed[key]
            if is_iram(section):
                sizes[key] = size
            else:
                errors.append(f"{group}: {key[0]}:{key[1]}: linked into {section}, not IRAM")
        report.append(f"{group}: {sum(sizes.values())} bytes of IRAM, {len(sizes)} of "
                      f"{len(entries)} functions")
        report += [f"  {size:6} {obj}:{name}" for (obj, name), size in
                   sorted(sizes.items(), key=lambda item: -item[1])]
        report += [f"  unreferenced in this image, so not linked: {s}" for s in dropped]
        if not sizes:
            errors.append(f"{group}: no function of the group is in IRAM")
    return errors, report


def read(path):
    """The text of @p path, or an InputError."""
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        raise InputError(str(error)) from error


def load_groups(folder):
    """Every fragment under @p folder: ``(groups, not_placed, errors)``."""
    groups, not_placed, errors = {}, {}, []
    for path in sorted(folder.glob("*.lf")):
        entries, declined, bad = parse_fragment(read(path), path.name)
        groups[path.stem] = entries
        not_placed.update(declined)
        errors += bad
    if not groups:
        raise InputError(f"no fragment in {folder}")
    return groups, not_placed, errors


def objdump(args, flag):
    """`objdump <flag>` of the archive @p args names."""
    dump = subprocess.run([args.objdump, flag, args.archive], capture_output=True, text=True,
                          check=False)
    if dump.returncode:
        raise InputError(dump.stderr.strip() or f"{args.objdump} failed")
    return dump.stdout


def run(args):
    """Run the checks @p args asks for; returns the findings."""
    groups, not_placed, errors = load_groups(args.fragments)
    if args.groups:
        unknown = set(args.groups) - set(groups)
        if unknown:
            raise InputError(f"no such group: {', '.join(sorted(unknown))}")
    if not (args.archive or args.map or args.off_map):
        ratchet = [entry["symbol"] for entry in json.loads(read(RATCHET))["symbols"]]
        names = {p.stem for p in (ROOT / "cpp").glob("**/src/*.cpp")}
        errors += check_sources(groups, not_placed, ratchet, names)
        count = sum(map(len, groups.values()))
        print(f"{count} functions in {len(groups)} fragments, {len(ratchet)} ratchet symbols")
    built = {g: e for g, e in groups.items() if not args.groups or g in args.groups}
    if args.archive:
        errors += check_archive(built, archive_sections(objdump(args, "-h")))
    if args.map:
        placed = map_placements(read(args.map))
        found, report = check_map(built, placed)
        if args.archive:
            called, listed = check_calls(groups, built, archive_calls(objdump(args, "-r")), placed)
            found, report = found + called, report + listed
        errors += found
        print("\n".join(report))
    if args.off_map:
        for (obj, name), (section, size) in sorted(map_placements(read(args.off_map)).items()):
            if is_iram(section):
                errors.append(f"option off, yet {obj}:{name} ({size} bytes) is in {section}")
    return errors


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--fragments", type=Path, default=FRAGMENTS)
    parser.add_argument("--groups", nargs="+", help="the groups this build enables (default: all)")
    parser.add_argument("--archive", help="the built libtracer.a")
    parser.add_argument("--objdump", default="objdump", help="the target's objdump")
    parser.add_argument("--map", help="the linker map of an image built with the option on")
    parser.add_argument("--off-map", help="the linker map of an image built with it off")
    args = parser.parse_args(argv)
    try:
        errors = run(args)
    except (InputError, FileNotFoundError) as error:
        print(f"check_iram_fragment: {error}", file=sys.stderr)
        return 2
    for error in errors:
        print(f"ERROR: {error}")
    if not errors:
        print("ok: the IRAM fragments match")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
