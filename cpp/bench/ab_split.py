#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Split a dispatched A/B bench's commands between its two bench jobs (#3712).

perf-local.yml's A/B bench runs as two jobs, because the bench host reserves CPUs per job:
`ab-bench-st` times the single-threaded commands on CPU 3 (the runner's own processes on 2),
and `ab-bench-mt` the rest on CPUs 3-6. This decides which command goes where.

A `bench_libtracer` command is single-threaded when the family or mode it names is tagged
SINGLE in the head tree's `kFamilies` / `kModes` tables (`bench_libtracer.cpp`), or when it
asks for `--family-set single`. Such a process narrows itself to the lowest CPU of its mask
(`bench::pin_to_one_cpu`), so on CPUs 3-6 it already ran on CPU 3 alone, and on CPU 3 it
runs the same. Everything else goes to the multi-threaded job, on CPUs 3-6 as before: the
default sweep (it runs both sets), a MULTI family or mode, an unknown word, and every other
bench binary, whose threading this tool does not know.

Both arms are placed by the HEAD tree's tables. An A/B across a retag (a family the base tags
MULTI and the head tags SINGLE) therefore runs the base arm on CPU 3 alone, with fewer threads
than it had on CPUs 3-6; read such a row as a placement change, not a code change.

  ab_split.py plan --source bench_libtracer.cpp --commands FILE   # the plan, one JSON line
  ab_split.py lines --phase single|multi --plan JSON              # "<index>\\t<command>" lines

The index is the command's line in FILE, so the two jobs' raw files sit side by side in one
directory and the verdict reads them as one job's.
"""
from __future__ import annotations

import json
import re
import sys

PHASES = ("single", "multi")


def tables(source: str) -> dict[str, dict[str, str]]:
    """@brief `{"family": {name: set}, "mode": {name: set}}` from `bench_libtracer.cpp`'s
    `kFamilies` and `kModes` tables; a set is `single` or `multi`."""
    out: dict[str, dict[str, str]] = {}
    for kind, table in (("family", "kFamilies"), ("mode", "kModes")):
        body = re.search(rf"constexpr bench_\w+_t {table}\[\] = \{{(.*?)\n\}};", source, re.S)
        rows = re.findall(r'\{"([^"]+)",\s*[^,{}]+,\s*family_set_t::(SINGLE|MULTI)\}',
                          body.group(1) if body else "")
        out[kind] = {name: s.lower() for name, s in rows}
    return out


def phase_of(command: str, sets: dict[str, dict[str, str]]) -> str:
    """@brief The job that times @p command: `single` only when it is provably one thread."""
    w = command.split()
    if w[:1] != ["bench_libtracer"] or len(w) < 2:
        return "multi"
    if w[1] == "--family-set":
        return "single" if w[2:3] == ["single"] else "multi"
    if w[1] == "--family":
        return sets["family"].get(w[2] if len(w) > 2 else "", "multi")
    return sets["mode"].get(w[1], "multi")


def plan(commands: list[str], sets: dict[str, dict[str, str]]) -> dict:
    """@brief The commands, and the indices each phase times, in command order."""
    out: dict = {"commands": commands, "single": [], "multi": []}
    for i, c in enumerate(commands):
        out[phase_of(c, sets)].append(i)
    return out


def main(argv: list[str]) -> int:
    def opt(name: str) -> str:
        return argv[argv.index(name) + 1]
    if argv[:1] == ["plan"]:
        with open(opt("--source"), encoding="utf-8") as f:
            sets = tables(f.read())
        with open(opt("--commands"), encoding="utf-8") as f:
            cmds = [c for c in f.read().splitlines() if c.strip()]
        print(json.dumps(plan(cmds, sets)))
        return 0
    if argv[:1] == ["lines"] and opt("--phase") in PHASES:
        p = json.loads(opt("--plan"))
        for i in p[opt("--phase")]:
            print(f"{i}\t{p['commands'][i]}")
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
