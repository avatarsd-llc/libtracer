#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""@brief Instructions per operation counted in SOFTWARE, A against B, for a host with no PMU.

`perf_gate.py` decides on `instructions:u` from the hardware counter, which a GitHub-hosted VM
does not have: there it can only say INCONCLUSIVE. This counts the same gated rows by running
the same benches under `valgrind --tool=callgrind`, which needs no counter and no quiet machine.

  soft_count.py --baseline-build DIR --candidate-build DIR [--jobs N] [--json FILE]
                [--history FILE]

Both builds take `-DCMAKE_CXX_FLAGS="-falign-functions=64 -DBENCH_SOFT_COUNT"` and the same
bench sources. `BENCH_SOFT_COUNT` (bench_common.hpp) swaps the counter for callgrind's and
fixes every row's operation count, so a single-threaded row executes the same instructions in
every run: one run per arm is enough, and other work on the machine does not move it.

IT IS ADVISORY AND IT IS NOT THE BENCH. A higher count is reported and never fails; exit 1 means
a row could not be counted. It cannot see anything but the number of instructions: not cache
misses, branch misses, memory bandwidth, or an instruction that became slower. Valgrind runs one
thread at a time, so contention does not happen under it and the multi-threaded rows are not
counted at all. Valgrind also presents its own CPU to the program (no AVX-512), so a library
routine picked by CPU may differ from the bench host's, and these counts are compared with each
other only, never with a bench-host count or a bench-host series.

`--history` writes the candidate's counts as one point of this instrument's own store
(`dev/bench-count` on gh-pages, soft-count.yml). THE COUNT IS WHAT IS RECORDED. Beside it, in
the tooltip, a row of `soft_count_ps.json` also gets a time ESTIMATED from the count: count x
that row's picoseconds per instruction, fitted to what the bench host timed. It moves only
when the count moves, so it cannot show a change the count does not.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import pathlib
import queue
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import perf_gate as pg  # noqa: E402

# What `bench_process.hpp` re-executes itself to set. The re-exec would replace valgrind, so
# the environment is given up front instead.
ALLOC_ENV = {
    "LIBTRACER_BENCH_ALLOC_PINNED": "1",
    "GLIBC_TUNABLES": "glibc.malloc.mmap_threshold=131072:"
                      "glibc.malloc.trim_threshold=33554432:glibc.malloc.arena_max=8",
}
# The single-threaded families of `bench_libtracer` that carry a gated row.
FAMILIES = ("inproc-size", "eptype", "inproc-fan", "inproc-borrow", "inproc-path", "mixed", "fold",
            "lkv", "target", "cliff-heap")
# A row is named when its count moved by more than the hardware gate's own floor.
FLOOR = pg.INSTR_FLOOR
TIMEOUT_S = 1500
# Row -> [picoseconds per instruction, the estimate's worst error in the fit, in %].
PS_PER_INSTR = pathlib.Path(__file__).resolve().parent / "soft_count_ps.json"


def gated_rows() -> list[str]:
    """@brief The gated keys this can count: every POINT but the multi-threaded ones."""
    return [k for k in (f"{m}/{s}/{f}/{e}" for (_b, m, s, f, e) in pg.POINTS)
            if k not in pg.MULTI_THREADED]


def count(build: pathlib.Path, key: str, args: tuple[str, ...],
          cpus: queue.Queue) -> dict[str, float]:
    """@brief Run one bench of @p build under callgrind; its gated rows' instructions per op.

    It runs on a CPU of its own from @p cpus: a single-threaded bench pins itself to the first
    CPU it may use, so runs that share a mask would all queue on one."""
    exe = build.resolve() / pg.BENCH_BY_KEY[key]
    cpu = cpus.get()
    try:
        return run_counted(exe, key, args, cpu)
    finally:
        cpus.put(cpu)


def run_counted(exe: pathlib.Path, key: str, args: tuple[str, ...],
                cpu: int) -> dict[str, float]:
    """@brief @ref count's one execution, on CPU @p cpu."""
    with tempfile.TemporaryDirectory(prefix="soft-count-") as d:
        out = f"{d}/cost"
        p = subprocess.run(
            ["taskset", "-c", str(cpu), "valgrind", "--tool=callgrind", "--dump-line=no", f"--callgrind-out-file={out}",
             f"--log-file={d}/log", str(exe), *args],
            env={**os.environ, **ALLOC_ENV, "BENCH_SOFT_COUNT_FILE": out},
            capture_output=True, text=True, timeout=TIMEOUT_S)
    if p.returncode != 0:
        raise RuntimeError(f"{exe.name} {' '.join(args)} exited {p.returncode}: "
                           f"{p.stderr.strip()[-400:]}")
    return {k: v["instr"] for k, v in pg.step_metrics(key, pg.parse_rows(p.stdout)).items()
            if "instr" in v}


def compare(base: dict[str, float], cand: dict[str, float], wanted: list[str],
            predates: frozenset[str] = frozenset()) -> tuple[list[tuple[str, float, float, float]],
                                                          list[str]]:
    """@brief (rows, uncounted): each row as (key, base, cand, change), and every wanted or
    one-armed key an arm has no count for. A key in @p predates comes from a binary the
    baseline does not build (it predates it), so it is not gated, as perf_gate.py reads it."""
    keys = [k for k in wanted if k not in predates]
    keys += sorted((set(base) | set(cand)) - set(keys) - pg.MULTI_THREADED - predates)
    rows = [(k, base[k], cand[k], cand[k] / base[k] - 1)
            for k in keys if base.get(k, 0) > 0 and cand.get(k, 0) > 0]
    counted = {r[0] for r in rows}
    return rows, [k for k in keys if k not in counted]


def report(rows: list[tuple[str, float, float, float]], uncounted: list[str]) -> str:
    """@brief The comparison as a markdown table under its one-line summary."""
    up = [r for r in rows if r[3] > FLOOR]
    down = [r for r in rows if r[3] < -FLOOR]
    lines = [f"**Software instruction count (advisory): {len(up)} row(s) higher, {len(down)} "
             f"lower, {len(rows) - len(up) - len(down)} within {FLOOR:.1%}, "
             f"{len(uncounted)} not counted.**", "",
             "It sees instructions only: not cache misses, contention or the multi-threaded rows.",
             "", "| row | baseline | candidate | change |", "| --- | ---: | ---: | ---: |"]
    for k, b, c, d in sorted(rows, key=lambda r: -r[3]):
        mark = " higher" if d > FLOOR else " lower" if d < -FLOOR else ""
        lines.append(f"| {k} | {b:,.1f} | {c:,.1f} | {d:+.2%}{mark} |")
    lines += [f"| {k} | | | NOT COUNTED |" for k in uncounted]
    return "\n".join(lines)


def history(counts: dict[str, float], ps: dict[str, list[float]]) -> list[dict]:
    """@brief One benchmark-action point: each row's raw count, and its estimated time as text."""
    out = []
    for k, n in sorted(counts.items()):
        if k in pg.MULTI_THREADED:
            continue
        note = "counted in software (callgrind)"
        if k in ps:
            rate, err = ps[k]
            note += (f"\nestimated {n * rate / 1000:.1f} ns, within {err:.0f}% in the fit: the count "
                     f"x {rate:.1f} ps per instruction, NOT a measured time")
        out.append({"name": f"{k} instructions/op", "unit": "instructions/op",
                    "value": round(n, 3), "extra": note})
    return out


def main() -> int:
    """@brief Count both arms and print the comparison; 1 when a row could not be counted."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--baseline-build", type=pathlib.Path, required=True)
    ap.add_argument("--candidate-build", type=pathlib.Path, required=True)
    ap.add_argument("--jobs", type=int, default=len(os.sched_getaffinity(0)))
    ap.add_argument("--json", type=pathlib.Path, help="also write every row's counts here")
    ap.add_argument("--history", type=pathlib.Path,
                    help="also write the candidate's counts here, as a benchmark-action point")
    a = ap.parse_args()
    steps = [("main", ("--family", f)) for f in FAMILIES]
    steps += [(k, ()) for k in pg.BENCH_BY_KEY if k != "main"]
    arms = {"base": a.baseline_build, "cand": a.candidate_build}
    got: dict[str, dict[str, float]] = {"base": {}, "cand": {}}
    cpus: queue.Queue = queue.Queue()
    for cpu in sorted(os.sched_getaffinity(0))[:max(1, a.jobs)]:
        cpus.put(cpu)
    # A sibling binary the baseline does not build is one it predates: its rows are not gated.
    absent = {k for k, _ in steps
              if not (a.baseline_build.resolve() / pg.BENCH_BY_KEY[k]).exists()}
    predates = frozenset(f"{m}/{s}/{f}/{e}" for (b, m, s, f, e) in pg.POINTS if b in absent)
    for k in sorted(absent):
        print(f"soft_count: the baseline predates {pg.BENCH_BY_KEY[k]}: not gated", file=sys.stderr)
    with concurrent.futures.ThreadPoolExecutor(max_workers=cpus.qsize()) as pool:
        runs = {pool.submit(count, b, k, args, cpus): (arm, k, args)
                for k, args in steps for arm, b in arms.items()
                if not (arm == "base" and k in absent)}
        for f in concurrent.futures.as_completed(runs):
            arm, k, args = runs[f]
            name = " ".join([pg.BENCH_BY_KEY[k], *args])
            try:
                got[arm].update(f.result())
                print(f"soft_count: {arm} {name} counted", file=sys.stderr)
            except (RuntimeError, OSError, subprocess.TimeoutExpired) as e:
                print(f"::error::soft_count: {arm} {name}: {e}", file=sys.stderr)
    rows, uncounted = compare(got["base"], got["cand"], gated_rows(), predates)
    print(report(rows, uncounted))
    if a.json:
        a.json.write_text(json.dumps(got, indent=1, sort_keys=True) + "\n")
    if a.history:
        ps = json.loads(PS_PER_INSTR.read_text())["rows"]
        a.history.write_text(json.dumps(history(got["cand"], ps), indent=1) + "\n")
    return 1 if uncounted else 0


if __name__ == "__main__":
    sys.exit(main())
