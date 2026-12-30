#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""No owning std type in the installed core headers: a ratchet toward zero (#1781).

ADR-0083 Decision 11: no owning std type crosses core's public API. Inputs are views and
outputs go into caller buffers or core containers (``tr::mem::bytes_t``,
``tr::mem::block_array_t``, ``tr::mem::string_t``). Every header under
``cpp/core/include/libtracer``, a link module's ``cpp/links/<module>/include/libtracer``, a
platform's or a platform block's ``include/libtracer`` (#3253) and a module's of the
esp-idf (#3256) or stm32-freertos (#3262) platform is installed, so this scans all of their code:
signatures,
public and private members, and inline bodies. A header's inline body is compiled into
the embedder's translation unit, so an owning std type there reaches the embedder's heap
exactly as a signature would.

Comments and string literals are stripped first, so prose that names a std type (for
history, or for the host-side spelling a caller may keep) is never counted.

* RATCHET. ``tools/public_std_baseline.json`` pins each header's count per std type,
  with the ticket that removes it. A count may only go down. A rise fails, and so does a
  header or a type the baseline does not list. A drop also fails until ``--repin``
  lowers the pin, so the baseline never sits above the truth. ``--repin`` only lowers
  or removes pins; it never adds one.
* ZERO is the acceptance of #1781, with ONE exception: the ``path.hpp`` pins (the storage
  of ``path_t`` / ``field_path_t`` and their path adjuncts) are owned by RFC-0029 S2 and stay
  until that step reshapes them. Every other pin reaches zero; then the scan finds no owning
  std type in any installed header outside that excepted set.

* CORE ISOLATION (#3251). The same ratchet holds the core module to no I/O and no platform
  code: no platform header (``<sys/...>``, ``<linux/...>``, ``<unistd.h>``, sockets, lwIP,
  FreeRTOS, ESP-IDF), no thread header (``<thread>``, ``<mutex>``, ...) and no libtracer
  header outside ``libtracer/core/`` in any core header, core source or private header a
  core source reaches, transitively. Such an include counts under the key
  ``include:<name>``. What core blocks, yields, fences or waits with comes from the seam
  contract (#3253): the header names ``libtracer/platform/<seam>.hpp`` every platform
  provides (``SEAMS``), which core and the links may include, and only those. A core source
  group that is missing or names no source fails the gate, so it never scans nothing.
* LINKS/COMMON ISOLATION (#3252). The links/common module is held the same way, with core and
  the seams as what it may include besides itself: its headers, the sources of its groups and
  every private header they reach.
* LINK MODULE ISOLATION (#3254). Each link module (tcp, udp, http, ws, can, noise) is held the
  same way, with core, links/common, the seams and the modules it declares as its dependencies
  (ws: http) as what it may include besides itself. The socket links (tcp, udp, ws) may also name
  the posix-sockets block's stream endpoint, ``libtracer/platform/posix_endpoint.hpp``, which
  they are written on. Every link module's groups must exist and name a source, as core's do;
  noise is header-only and has none.

Usage::

    python3 tools/check_public_std.py            # gate (exit 1 on a failure)
    python3 tools/check_public_std.py --list     # print every hit with its line
    python3 tools/check_public_std.py --repin    # lower/remove pins that dropped
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import NamedTuple

ROOT = Path(__file__).resolve().parent.parent
BASELINE = ROOT / "tools" / "public_std_baseline.json"
SCAN_ROOTS = ("cpp/core/include/libtracer", "cpp/links/*/include/libtracer",
              "cpp/platform/*/include/libtracer", "cpp/platform/blocks/*/include/libtracer",
              "cpp/platform/esp-idf/*/include/libtracer",
              "cpp/platform/stm32-freertos/*/include/libtracer")
SOURCE_LIST = "cpp/core/cmake/libtracer_sources.cmake"


class module_t(NamedTuple):
    """@brief One isolated module: its public headers, its source folder and groups, the
    libtracer header folders (its own and its dependencies') it may include, and the platform
    block headers beyond the seams it may name."""

    name: str
    headers: str
    src: str
    groups: tuple[str, ...]
    allowed: tuple[str, ...]
    blocks: tuple[str, ...] = ()


def link_module(name: str, groups: tuple[str, ...], deps: tuple[str, ...] = (),
                blocks: tuple[str, ...] = ()) -> module_t:
    """@brief A link module under cpp/links/ (#3254), which may include core, links/common, the
    modules @p deps and itself."""
    return module_t(f"links/{name}", f"cpp/links/{name}/include/libtracer/{name}",
                    f"cpp/links/{name}/src", groups, ("core", "common", *deps, name), blocks)


# The posix-sockets block's stream endpoint, which the socket links are written on.
SOCKET_ENDPOINT = ("posix_endpoint",)


MODULES = (
    module_t("core", "cpp/core/include/libtracer/core", "cpp/core/src",
             ("CORE", "CORE_NET_PLANE"), ("core",)),
    module_t("links/common", "cpp/links/common/include/libtracer/common", "cpp/links/common/src",
             ("LINKS_COMMON", "SELF_HEAL_LINKS"), ("core", "common")),
    link_module("tcp", ("TRANSPORT_TCP", "BUILTIN_TCP"), blocks=SOCKET_ENDPOINT),
    link_module("udp", ("TRANSPORT_UDP", "BUILTIN_UDP"), blocks=SOCKET_ENDPOINT),
    link_module("http", ("TRANSPORT_HTTP",)),
    link_module("ws", ("TRANSPORT_WS", "BUILTIN_WS_DIAL", "BUILTIN_WS_LISTEN"), ("http",),
                SOCKET_ENDPOINT),
    link_module("can", ("TRANSPORT_CAN",)),
    link_module("noise", ()),
)

# The seam contract (#3253): the header names every platform provides under
# `libtracer/platform/`, the one platform spelling core and the links may include.
SEAMS = ("sync", "thread_id", "random", "socket", "wait", "bus", "crypto")

# What a module never includes (#3251, #3252): platform and thread headers, and any libtracer
# header outside the modules it may include and the seams. Checked on the raw `#include` line,
# so a comment never counts.
PLATFORM_OR_THREAD = (
    r"^(?:sys/|linux/|netinet/|arpa/|net/|lwip/|freertos/|FreeRTOS|esp_|driver/|hal/|soc/)"
    r"|^(?:unistd|pthread|poll|fcntl|signal|sched|termios|netdb)\.h$"
    r"|^(?:thread|mutex|shared_mutex|condition_variable|semaphore|future|latch|barrier"
    r"|stop_token)$")


def forbidden(module: module_t) -> re.Pattern[str]:
    """@brief The includes @p module may not make."""
    own = "".join(f"(?!{m}/)" for m in module.allowed)
    seams = r"(?!platform/(?:" + "|".join(SEAMS + module.blocks) + r")\.hpp$)"
    return re.compile(PLATFORM_OR_THREAD + r"|^libtracer/" + own + seams
                      + r"(?!config_override\.hpp$)")


FORBIDDEN_INCLUDE = forbidden(MODULES[0])
INCLUDE_LINE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)

# The owning std types. A view (`string_view`, `span`), a non-owning callable reference,
# `array`, `optional`, `expected` and `pmr::memory_resource` own no heap block of their own,
# so they are not listed. `make_shared` / `make_unique` mint an owning pointer, so they
# count even where the pointer type is spelled `auto`.
OWNING = (
    "string", "wstring", "u8string", "u16string", "u32string", "basic_string",
    "vector", "deque", "list", "forward_list", "queue", "stack", "priority_queue",
    "map", "multimap", "set", "multiset",
    "unordered_map", "unordered_multimap", "unordered_set", "unordered_multiset",
    "function", "move_only_function", "any",
    "unique_ptr", "shared_ptr", "make_unique", "make_shared",
    "stringstream", "ostringstream", "istringstream",
)
PATTERN = re.compile(r"\bstd::(?:pmr::)?(" + "|".join(OWNING) + r")\b(?![\w])")


def strip(text: str) -> str:
    """@brief Blank comments, string and character literals, keeping line numbers."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif c == "/" and nxt == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * text.count("\n", i, j))
            i = j
        elif c == "R" and nxt == '"' and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")):
            k = text.find("(", i + 2)
            delim = ")" + text[i + 2:k] + '"'
            j = text.find(delim, k)
            j = n if j < 0 else j + len(delim)
            out.append('""' + "\n" * text.count("\n", i, j))
            i = j
        elif c == "'" and i > 0 and text[i - 1].isalnum():
            out.append(c)  # a digit separator (`1'000`), not a character literal
            i += 1
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            out.append(c + c)
            i = j + 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def scan_text(text: str) -> list[tuple[int, str, str]]:
    """@brief Every owning std type in @p text as (line, type, stripped line)."""
    hits = []
    for lineno, line in enumerate(strip(text).split("\n"), 1):
        for m in PATTERN.finditer(line):
            hits.append((lineno, m.group(1), line.strip()))
    return hits


def scan_tree(root: Path = ROOT) -> dict[str, list[tuple[int, str, str]]]:
    """@brief Every installed header's hits, keyed by its repo-relative path."""
    found = {}
    for path in sorted(p for r in SCAN_ROOTS for d in root.glob(r) for p in d.rglob("*")):
        if path.suffix not in (".h", ".hpp") or not path.is_file():
            continue
        hits = scan_text(path.read_text(encoding="utf-8"))
        if hits:
            found[path.relative_to(root).as_posix()] = hits
    return found


class SourceListError(Exception):
    """@brief The source list lacks a group the guard reads, so it would scan nothing."""


def module_files(module: module_t, root: Path = ROOT) -> list[Path]:
    """@brief @p module's files: its headers, its sources and every private header they
    reach, transitively.

    Raises SourceListError when one of its groups is missing from the source list or names no
    source: a guard that silently scans nothing would pass every change.
    """
    files = sorted(p for p in (root / module.headers).rglob("*") if p.suffix in (".h", ".hpp"))
    text = (root / SOURCE_LIST).read_text(encoding="utf-8")
    src = root / module.src
    queue: list[Path] = []
    for group in module.groups:
        m = re.search(r"set\(LIBTRACER_SOURCES_" + group + r"\s(.*?)\)", text, re.S)
        names = re.findall(r"/([\w.]+\.cpp)\"", m.group(1)) if m else []
        if not names:
            raise SourceListError(f"{SOURCE_LIST}: LIBTRACER_SOURCES_{group} is missing or "
                                  f"names no .cpp, so the {module.name} guard would scan nothing")
        queue += [src / n for n in names]
    seen = set(files)
    while queue:
        path = queue.pop()
        if path in seen:
            continue
        seen.add(path)
        files.append(path)
        for inc in INCLUDE_LINE.findall(path.read_text(encoding="utf-8")):
            if (src / inc).is_file():
                queue.append(src / inc)
    return files


def scan_includes(text: str, rule: re.Pattern[str] = FORBIDDEN_INCLUDE) -> list[tuple[int, str, str]]:
    """@brief Every include in @p text that @p rule forbids, as (line, key, line text)."""
    hits = []
    for lineno, line in enumerate(text.split("\n"), 1):
        m = INCLUDE_LINE.match(line)
        if m and rule.search(m.group(1)):
            hits.append((lineno, "include:" + m.group(1), line.strip()))
    return hits


def scan_modules(root: Path = ROOT,
                 modules: tuple[module_t, ...] = MODULES) -> dict[str, list[tuple[int, str, str]]]:
    """@brief Every forbidden include of each of @p modules' files, keyed by repo-relative path."""
    found = {}
    for module in modules:
        rule = forbidden(module)
        for path in module_files(module, root):
            hits = scan_includes(path.read_text(encoding="utf-8"), rule)
            if hits:
                found[path.relative_to(root).as_posix()] = hits
    return found


def label(key: str) -> str:
    """@brief How a counted key reads in a message: `include:<x>` as is, a type as std::T."""
    return key if key.startswith("include:") else f"std::{key}"


def counts(found: dict[str, list[tuple[int, str, str]]]) -> dict[str, dict[str, int]]:
    """@brief The per-header, per-type counts the baseline pins."""
    out: dict[str, dict[str, int]] = {}
    for f, hits in found.items():
        per = out.setdefault(f, {})
        for _, t, _ in hits:
            per[t] = per.get(t, 0) + 1
    return out


def check(measured: dict[str, dict[str, int]], pins: dict) -> list[str]:
    """@brief The ratchet's failures: a rise, an unpinned hit, or a stale (dropped) pin."""
    errors = []
    for f, per in sorted(measured.items()):
        pinned = pins.get(f, {}).get("counts", {})
        for t, n in sorted(per.items()):
            p = pinned.get(t)
            if p is None:
                errors.append(f"{f}: {label(t)} x{n} is new (not in the baseline)")
            elif n > p:
                errors.append(f"{f}: {label(t)} rose {p} -> {n}")
            elif n < p:
                errors.append(f"{f}: {label(t)} dropped {p} -> {n}; run --repin")
    for f, entry in sorted(pins.items()):
        for t, p in sorted(entry.get("counts", {}).items()):
            if measured.get(f, {}).get(t, 0) == 0:
                errors.append(f"{f}: {label(t)} dropped {p} -> 0; run --repin")
    return errors


def repin(measured: dict[str, dict[str, int]], pins: dict) -> dict:
    """@brief Lower every pin to its measured count and drop the zeros; never add or raise."""
    out = {}
    for f, entry in pins.items():
        kept = {}
        for t, p in entry.get("counts", {}).items():
            n = measured.get(f, {}).get(t, 0)
            if n > 0:
                kept[t] = min(n, p)
        if kept:
            out[f] = dict(entry, counts=dict(sorted(kept.items())))
    return dict(sorted(out.items()))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--list", action="store_true", help="print every hit with its line")
    ap.add_argument("--repin", action="store_true", help="lower/remove pins that dropped")
    args = ap.parse_args(argv)

    found = scan_tree()
    try:
        core_found = scan_modules()
    except SourceListError as e:
        print(f"FAIL {e}")
        return 1
    for f, hits in core_found.items():
        found.setdefault(f, []).extend(hits)
    measured = counts(found)
    pins = json.loads(BASELINE.read_text(encoding="utf-8")) if BASELINE.exists() else {}

    if args.list:
        for f, hits in found.items():
            for lineno, t, line in hits:
                print(f"{f}:{lineno}: {label(t)}: {line}")
    if args.repin:
        BASELINE.write_text(json.dumps(repin(measured, pins), indent=2) + "\n", encoding="utf-8")
        pins = json.loads(BASELINE.read_text(encoding="utf-8"))

    owning = sum(n for per in measured.values() for t, n in per.items() if ":" not in t)
    includes = sum(n for per in measured.values() for t, n in per.items() if ":" in t)
    errors = check(measured, pins)
    for e in errors:
        print(f"FAIL {e}")
    print(f"public-std: {owning} owning std type(s) in installed headers, {includes} "
          f"forbidden include(s) in core and the link modules; {len(errors)} failure(s)")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
