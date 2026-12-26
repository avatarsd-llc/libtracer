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

  ctest_shard.py ran OUT CTEST_LOG KEY
      Record how many tests a ctest pass ran into OUT/plan.json.

  ctest_shard.py verify DIR
      The partition job: DIR holds one directory per shard artifact (shard-<leg>-<n>). Per
      leg, fail unless every shard reports the same suite and assignment digests, the
      shards' lists are disjoint and cover the suite, and every recorded pass ran exactly
      its shard's planned count.

  ctest_shard.py plan BUILD SHARD COUNT OUT
      After configuring: read the codemodel reply and ``ctest --show-only=json-v1``,
      map every test to the executable targets its command, arguments and environment
      name, keep tests that share a target or a fixture together, and deal the groups
      over COUNT shards by compile cost (largest first, onto the lightest shard). Writes
      OUT/targets (one target per line), OUT/tests (one test name per line) and
      OUT/regex (an anchored ``ctest -R`` alternation of those names), and prints a
      summary. SHARD counts from 1. COUNT 1 is the whole suite, built target by target.

Within a shard the planner refuses any plan in which a listed test is missing or dealt
twice, or whose count differs from ``ctest -N``. Across shards nothing is assumed: each
shard records its plan (plan.json), and ``verify`` (core-ci's shard-partition job) proves
the leg's shards computed one plan that partitions the suite and ran all of it. It prints a digest of the whole test
list so two shards that disagree are visible side by side. Every test that names no
built executable goes to the CATCH-ALL, the last shard: a ``cmake`` tripwire building
its own target or a direct compiler call checking a header needs nothing prebuilt, and any other unexplained test makes the
catch-all build every target. No test is ever left unrun.
"""

from __future__ import annotations

import hashlib
import json
import re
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


_ARG = re.compile(r'\[(=*)\[(.*?)\]\1\]|"((?:[^"\\]|\\.)*)"|([^\s()]+)', re.S)


def testfile_commands(build: Path) -> dict[str, list[str]]:
    """Each test's command as configure wrote it into the CTestTestfile.cmake tree.

    `ctest --show-only=json-v1` resolves a command only once its executable exists, so
    before the build it lists most tests with no command at all (the second CI run: 333
    of 334). The test files carry the full path from configure on."""
    out: dict[str, list[str]] = {}
    for f in build.rglob("CTestTestfile.cmake"):
        text = f.read_text(errors="replace")
        for m in re.finditer(r"^\s*add_test\((.*?)\)\s*$", text, re.M | re.S):
            args = [a.group(2) if a.group(2) is not None else a.group(3) if a.group(3) is not None else a.group(4)
                    for a in _ARG.finditer(m.group(1))]
            if len(args) >= 2 and args[0] not in out:
                out[args[0]] = args[1:]
    return out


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
    # The CATCH-ALL is the last shard. Every group holding a test that names no built
    # executable goes there, so no test is ever left out. A test that is itself a `cmake`
    # or compiler call (a tripwire, a header check) needs nothing prebuilt; any other
    # unexplained test makes the catch-all build every target.
    commands = {t["name"]: strings(t.get("command", [])) for t in tests}

    def self_building(n):
        # cmake/ctest tripwires build their own target; a direct compiler call (the
        # `-fsyntax-only` header checks) reads sources and headers, never a built target.
        tool = Path(commands[n][0]).name if commands[n] else ""
        return tool in ("cmake", "ctest") or re.fullmatch(r"(c\+\+|g\+\+|gcc|cc|clang\+\+|clang)(-[0-9.]+)?", tool) is not None

    weighted = []
    catch_all: list[str] = []
    build_all = False
    for members in groups.values():
        tg = set().union(*(need[m] for m in members))
        orphans = [m for m in members if not need[m]]
        if orphans:
            catch_all.extend(members)
            build_all |= any(not self_building(m) for m in orphans)
            continue
        weighted.append((sum(cost.get(x, 1) for x in tg) + len(members), sorted(members), sorted(tg)))
    weighted.sort(key=lambda g: (-g[0], g[1][0]))
    load = [0] * count
    out = [([], set()) for _ in range(count)]
    if catch_all:
        out[-1][0].extend(catch_all)
        out[-1][1].update(*(need[m] for m in catch_all))
        load[-1] = (sum(cost.values()) if build_all else sum(cost.get(x, 1) for x in out[-1][1])) + len(catch_all)
    for w, members, tg in weighted:
        i = min(range(count), key=lambda k: (load[k], k))
        load[i] += w
        out[i][0].extend(members)
        out[i][1].update(tg)
    shards = [(sorted(t), sorted(g)) for t, g in out]
    check(names, shards)
    mine_tests, mine_targets = shards[shard - 1]
    # An empty target list makes the job build everything (core-ci passes no --target).
    if build_all and shard == count:
        mine_targets = []
    return mine_tests, mine_targets, load


def check(names: list[str], shards) -> None:
    """Every listed test is in exactly one shard; anything else is a planner bug."""
    dealt = [n for tests, _ in shards for n in tests]
    if len(dealt) != len(names) or len(set(dealt)) != len(dealt) or set(dealt) != set(names):
        raise SystemExit(f"shard plan does not partition the suite: {len(names)} tests listed, "
                         f"{len(dealt)} dealt, {len(dealt) - len(set(dealt))} twice, "
                         f"{len(set(names) - set(dealt))} missing")


def regex(names: list[str]) -> str:
    def esc(n):
        return "".join("\\" + c if c in ".^$*+?()[]{}|\\" else c for c in n)

    return "^(" + "|".join(esc(n) for n in names) + ")$"


def ran(out: Path, log: Path, key: str) -> int:
    """Record how many tests a ctest pass ran (its "out of N" line) into OUT/plan.json."""
    m = re.findall(r"tests? failed out of (\d+)", log.read_text(errors="replace"))
    if not m:
        print(f"{log} has no ctest summary line", file=sys.stderr)
        return 1
    p = out / "plan.json"
    rec = json.loads(p.read_text())
    rec["ran"][key] = int(m[-1])
    p.write_text(json.dumps(rec, indent=1))
    print(f"{key}: ran {m[-1]} of {len(rec['tests'])} planned")
    return 0


def verify(records: dict[str, list[dict]]) -> list[str]:
    """The cross-shard rule, per leg: one plan, a partition of the suite, every test run."""
    bad = []
    for leg, recs in sorted(records.items()):
        recs = sorted(recs, key=lambda r: r["shard"])
        n = recs[0]["shards"]
        if [r["shard"] for r in recs] != list(range(1, n + 1)) or any(r["shards"] != n for r in recs):
            bad.append(f"{leg}: shards {[r['shard'] for r in recs]} reported, expected 1..{n}")
            continue
        if len({r["suite_digest"] for r in recs}) != 1 or len({r["assignment_digest"] for r in recs}) != 1:
            bad.append(f"{leg}: the shards computed different plans (suite digests "
                       f"{[r['suite_digest'] for r in recs]}, assignment digests "
                       f"{[r['assignment_digest'] for r in recs]})")
        suite = recs[0]["suite"]
        dealt = [t for r in recs for t in r["tests"]]
        lost = sorted(set(suite) - set(dealt))
        twice = sorted({t for t in dealt if dealt.count(t) > 1})
        extra = sorted(set(dealt) - set(suite))
        if lost or twice or extra:
            bad.append(f"{leg}: shard lists do not partition the {len(suite)}-test suite: "
                       f"{len(lost)} in no shard {lost[:5]}, {len(twice)} twice {twice[:5]}, "
                       f"{len(extra)} not in the suite {extra[:5]}")
        for r in recs:
            if not r["ran"]:
                bad.append(f"{leg} shard {r['shard']}: no ctest pass recorded")
            for key, count in sorted(r["ran"].items()):
                if count != len(r["tests"]):
                    bad.append(f"{leg} shard {r['shard']}: {key} ran {count} tests, planned {len(r['tests'])}")
    return bad


def main(argv: list[str]) -> int:
    if len(argv) == 3 and argv[1] == "query":
        query(Path(argv[2]))
        return 0
    if len(argv) == 5 and argv[1] == "ran":
        return ran(Path(argv[2]), Path(argv[3]), argv[4])
    if len(argv) == 3 and argv[1] == "verify":
        # One directory per uploaded shard artifact, named shard-<leg>-<n>.
        records: dict[str, list[dict]] = {}
        for p in sorted(Path(argv[2]).glob("*/plan.json")):
            leg = p.parent.name.rsplit("-", 1)[0]
            records.setdefault(leg, []).append(json.loads(p.read_text()))
        if not records:
            print("no shard plans downloaded", file=sys.stderr)
            return 1
        bad = verify(records)
        for b in bad:
            print(f"::error::{b}")
        for leg, recs in sorted(records.items()):
            print(f"{leg}: {len(recs)} shards, {[len(r['tests']) for r in recs]} tests of "
                  f"{len(recs[0]['suite'])}, ran {[r['ran'] for r in sorted(recs, key=lambda r: r['shard'])]}")
        return 1 if bad else 0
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
    from_files = testfile_commands(build)
    for t in tests:
        if not t.get("command"):
            t["command"] = from_files.get(t["name"], [])
    if not tests:
        print("ctest lists no tests; nothing to shard", file=sys.stderr)
        return 1
    by_path, cost = executables(build)
    mine, targets, load = plan(tests, by_path, cost, shard, count)
    if not mine:
        print(f"shard {shard}/{count} received no test; use fewer shards", file=sys.stderr)
        return 1
    # THROWAWAY (proof that shard-partition fails): the last shard silently drops one test,
    # as a runner-dependent configure could make it.
    if shard == count:
        mine = mine[:-1]
    out.mkdir(parents=True, exist_ok=True)
    (out / "tests").write_text("".join(n + "\n" for n in mine))
    (out / "targets").write_text("".join(t + "\n" for t in targets))
    (out / "regex").write_text(regex(mine))
    suite = sorted(t["name"] for t in tests)
    digest = hashlib.sha256("\n".join(suite).encode()).hexdigest()[:16]
    # The whole assignment, every shard's list, so the partition job can prove the shards of
    # a leg computed ONE plan (each shard configures on its own runner).
    assignment = [plan(tests, by_path, cost, i, count)[0] for i in range(1, count + 1)]
    assign_digest = hashlib.sha256(json.dumps(assignment).encode()).hexdigest()[:16]
    (out / "plan.json").write_text(json.dumps({
        "shard": shard, "shards": count, "suite_digest": digest, "assignment_digest": assign_digest,
        "suite": suite, "tests": mine, "ran": {}}, indent=1))
    unmapped = [t for t in tests if not any("/" in s and Path(s).name in by_path for s in strings(t.get("command", [])))]
    print(f"suite: {len(tests)} tests (digest {digest}), {len(unmapped)} name no built executable")
    for t in unmapped[:20]:
        print(f"  unmapped: {t['name']}: {' '.join(strings(t.get('command', [])))[:200]}")
    # The ctest -N count is the suite; json-v1 must list the same number (check() already
    # proved the shards partition that list).
    n_listed = subprocess.run(["ctest", "--test-dir", str(build), "-N"], check=True, capture_output=True, text=True).stdout
    total = next((int(line.split(":")[1]) for line in n_listed.splitlines() if line.startswith("Total Tests:")), -1)
    if total != len(tests):
        print(f"ctest -N counts {total} tests but the plan dealt {len(tests)}", file=sys.stderr)
        return 1
    what = "every target (catch-all)" if not targets else f"{len(targets)} targets"
    print(f"shard {shard}/{count}: {len(mine)} tests, building {what}; cost per shard {load}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
