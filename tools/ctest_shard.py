#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Split one configured ctest suite into N shards that each build only what they run.

The long core-ci legs (the ASan and TSan legs, the membarrier TSan leg) spend most of
their time compiling a sanitized Debug tree, not running it: on batch #3343 the
membarrier leg compiled for 19 minutes and tested for 4. Striping ``ctest -I`` alone
would leave every shard compiling the whole tree. So a shard here is a set of TESTS plus
the set of TARGETS those tests execute, and the job builds only those targets.

  ctest_shard.py query BUILD
      Write the CMake file-api codemodel query into BUILD. Run it before configuring.

  ctest_shard.py plan BUILD SHARD COUNT OUT
      After configuring: read the codemodel reply and ``ctest --show-only=json-v1``,
      map every test to the executable targets its command, arguments and environment
      name, keep tests that share a target or a fixture together, and deal the groups
      over COUNT shards by compile cost (largest first, onto the lightest shard). Writes
      OUT/targets (one target per line), OUT/tests (one test name per line) and
      OUT/regex (an anchored ``ctest -R`` alternation of those names), and prints a
      summary. SHARD counts from 1. COUNT 1 is the whole suite, built target by target.

Every shard computes the same plan from the same configure, so the shards partition
the suite: each test lands in exactly one, and the plan prints a digest of the whole
test list so two shards that disagree are visible side by side. A test that names no
built target (a ``cmake -P`` or a tripwire that builds its own target) still runs, in
the shard the dealing gives it; if it needed something unbuilt it fails, never passes.
"""

from __future__ import annotations

import hashlib
import json
import subprocess
import sys
from pathlib import Path


def query(build: Path) -> None:
    q = build / ".cmake" / "api" / "v1" / "query"
    q.mkdir(parents=True, exist_ok=True)
    (q / "codemodel-v2").touch()


def executables(build: Path) -> tuple[dict[str, str], dict[str, int]]:
    """Map each executable artifact's file name to its target, and each target to its source count.

    Keyed by file name, not path: the first CI run showed the codemodel's artifact paths
    and the paths ctest records disagree in spelling (333 of 334 tests unmatched by path),
    while an executable's file name is its OUTPUT_NAME on both sides. Two targets with one
    file name both map, so the shard builds both."""
    reply = build / ".cmake" / "api" / "v1" / "reply"
    index = json.loads(max(reply.glob("index-*.json")).read_text())
    model = next(o for o in index["objects"] if o["kind"] == "codemodel")
    codemodel = json.loads((reply / model["jsonFile"]).read_text())
    by_path: dict[str, set[str]] = {}
    cost: dict[str, int] = {}
    for ref in codemodel["configurations"][0]["targets"]:
        t = json.loads((reply / ref["jsonFile"]).read_text())
        cost[t["name"]] = max(1, len(t.get("sources", [])))
        if t["type"] == "EXECUTABLE":
            for a in t.get("artifacts", []):
                by_path.setdefault(Path(a["path"]).name, set()).add(t["name"])
    return by_path, cost


def strings(value) -> list[str]:
    if isinstance(value, str):
        return [value]
    if isinstance(value, list):
        return [s for v in value for s in strings(v)]
    if isinstance(value, dict):
        return [s for v in value.values() for s in strings(v)]
    return []


def plan(tests: list[dict], by_path: dict[str, str], cost: dict[str, int], shard: int, count: int):
    names = [t["name"] for t in tests]
    need: dict[str, set[str]] = {}
    fixtures: dict[str, set[str]] = {}
    for t in tests:
        props = {p["name"]: p["value"] for p in t.get("properties", [])}
        found = set()
        for s in strings(t.get("command", [])) + strings(props.get("ENVIRONMENT", [])):
            for part in [s] + s.split("=")[1:]:
                if "/" in part:
                    found |= by_path.get(Path(part).name, set())
        need[t["name"]] = found
        for key in ("FIXTURES_SETUP", "FIXTURES_CLEANUP", "FIXTURES_REQUIRED"):
            for f in strings(props.get(key, [])):
                fixtures.setdefault(f, set()).add(t["name"])
    # Union-find: tests that share a target or a fixture travel together (ctest -R pulls a
    # required fixture's setup and cleanup tests in, so their targets must be built too).
    parent = {n: n for n in names}

    def find(n):
        while parent[n] != n:
            parent[n] = parent[parent[n]]
            n = parent[n]
        return n

    owner: dict[str, str] = {}
    for n in names:
        for tgt in need[n]:
            if tgt in owner:
                parent[find(n)] = find(owner[tgt])
            else:
                owner[tgt] = n
    for members in fixtures.values():
        first, *rest = sorted(members)
        for m in rest:
            parent[find(m)] = find(first)
    groups: dict[str, list[str]] = {}
    for n in names:
        groups.setdefault(find(n), []).append(n)
    weighted = []
    for members in groups.values():
        tg = set().union(*(need[m] for m in members))
        weighted.append((sum(cost.get(x, 1) for x in tg) + len(members), sorted(members), sorted(tg)))
    weighted.sort(key=lambda g: (-g[0], g[1][0]))
    load = [0] * count
    out = [([], set()) for _ in range(count)]
    for w, members, tg in weighted:
        i = min(range(count), key=lambda k: (load[k], k))
        load[i] += w
        out[i][0].extend(members)
        out[i][1].update(tg)
    mine_tests, mine_targets = out[shard - 1]
    return sorted(mine_tests), sorted(mine_targets), load


def regex(names: list[str]) -> str:
    def esc(n):
        return "".join("\\" + c if c in ".^$*+?()[]{}|\\" else c for c in n)

    return "^(" + "|".join(esc(n) for n in names) + ")$"


def main(argv: list[str]) -> int:
    if len(argv) == 3 and argv[1] == "query":
        query(Path(argv[2]))
        return 0
    if len(argv) != 6 or argv[1] != "plan":
        print(__doc__, file=sys.stderr)
        return 2
    build, shard, count, out = Path(argv[2]).resolve(), int(argv[3]), int(argv[4]), Path(argv[5])
    if not 1 <= shard <= count:
        print(f"shard {shard} is outside 1..{count}", file=sys.stderr)
        return 2
    listing = subprocess.run(["ctest", "--test-dir", str(build), "--show-only=json-v1"],
                             check=True, capture_output=True, text=True).stdout
    tests = json.loads(listing)["tests"]
    if not tests:
        print("ctest lists no tests; nothing to shard", file=sys.stderr)
        return 1
    by_path, cost = executables(build)
    mine, targets, load = plan(tests, by_path, cost, shard, count)
    if not mine:
        print(f"shard {shard}/{count} received no test; use fewer shards", file=sys.stderr)
        return 1
    out.mkdir(parents=True, exist_ok=True)
    (out / "tests").write_text("".join(n + "\n" for n in mine))
    (out / "targets").write_text("".join(t + "\n" for t in targets))
    (out / "regex").write_text(regex(mine))
    digest = hashlib.sha256("\n".join(sorted(t["name"] for t in tests)).encode()).hexdigest()[:16]
    unmapped = [t for t in tests if not any("/" in s and Path(s).name in by_path for s in strings(t.get("command", [])))]
    print(f"suite: {len(tests)} tests (digest {digest}), {len(unmapped)} name no built executable")
    for t in unmapped[:5]:
        print(f"  unmapped: {t['name']}: {' '.join(strings(t.get('command', [])))[:200]}")
    # A plan that maps most of the suite to nothing would build next to nothing and fail
    # every test as Not Run; refuse it here, named, instead.
    if len(unmapped) * 5 > len(tests):
        print("more than a fifth of the suite names no built executable; the planner is wrong, not the suite", file=sys.stderr)
        return 1
    print(f"shard {shard}/{count}: {len(mine)} tests, {len(targets)} targets; cost per shard {load}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
