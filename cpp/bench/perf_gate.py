#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Per-loop performance gate: user-mode instructions per operation, A against B (#3559).

Runs the libtracer in-process benchmarks of two builds on ONE runner, interleaved, and
decides each gated row on **instructions per operation** (`instructions:u`, counted by
`perf_event_open` inside the bench, `bench_common.hpp`). A count does not move with the core
clock, and the bench host's cores run anywhere from 1.2 to 4.12 GHz, so the decision carries
no frequency noise. Two figures are reported beside it and never decide: core cycles per
operation (`cycles:u`) and the row's nanoseconds (p50, mean, deliveries/s) from the verified
TSC timer. TSC ticks are not cycles: the TSC counts at a fixed reference rate.

  ./perf_gate.py --baseline-bench PATH   # interleave PATH (base) vs the candidate
  ./perf_gate.py --pairs N               # interleaved ABBA pairs per family (default 8)
  ./perf_gate.py --tier blocking         # a breached ratchet stops the job (see TIERS)
  ./perf_gate.py --tier advisory         # the same comparison, reported, never fails
  ./perf_gate.py --sample-note "..."     # host_guard's per-sample verdict (see TIERS)
  ./perf_gate.py --samples-out FILE      # also write every pair's figures as JSON
  ./perf_gate.py --regressions-out FILE  # also write the rows that failed on instructions
                                         # (the nightly ratchet's tracking issues, ratchet_issue.py)
  ./perf_gate.py --bench PATH            # run PATH as the CANDIDATE instead of the build output
  ./perf_gate.py --bench-fwd PATH        # probe PATH for the candidate's per-vertex memory
  ./perf_gate.py --baseline-bench-fwd P  # the baseline binary's per-vertex memory
  ./perf_gate.py --phase single|multi --part-out FILE
                                         # time one phase of the plan, for the split job (#3712)
  ./perf_gate.py merge --tier T --part F1 --part F2 [--samples-out F] [--regressions-out F]
                                         # the verdict of the two phases' parts
  ./perf_gate.py bank-null --samples F [--samples F2 ...] --out instr_null.json
                                         # bank an A/A run's per-row spreads (see INSTR_NULL)

A row FAILS when the median per-pair instruction ratio cand/base is past the row's threshold,
the bootstrap interval of that median excludes 1, and the arms' second-best samples are past
it too (@ref paired_verdict). The threshold comes from an A/A run of main against main on the
bench host (`instr_null.json`, @ref instr_factor). A counter that could not be opened or read
on either arm makes the verdict INCONCLUSIVE: the gate never falls back to time.

There is no recorded-baseline mode: without `--baseline-bench` there is nothing to compare
against, and the gate refuses (exit 2).

The comparison is the same on every machine; what differs is whether a breached ratchet is
allowed to STOP the job. That is the caller's TIER, declared on the command line — see
`TIERS` below. Exit 0 = PERF: PASS, 1 = PERF: FAIL, 3 = PERF: INCONCLUSIVE on the blocking
tier. The memory points come from bench_forward_heap (counting allocator, deterministic) and
are probed once per binary and ratchet exactly; supplying that binary for one arm and not
the other is a wiring error and FAILS, supplying it for neither prints an explicit SKIP.
Stdlib only; no zenoh needed.
"""
from __future__ import annotations

import contextlib
import dataclasses
import io
import json
import math
import multiprocessing
import os
import pathlib
import queue
import random
import re
import shutil
import statistics
import subprocess
import sys
import time
from typing import Callable

HERE = pathlib.Path(__file__).resolve().parent
BENCH = HERE / "build" / "bench_libtracer"
BENCH_FWD = HERE / "build" / "bench_forward_heap"
# The gated points no longer all come from one binary (#1173). Each POINTS entry names
# the binary that produces its RESULT rows. All but one emit bench_common's shared 12-column
# format, which `parse_rows` reads unchanged; `bench_store_sweep`'s own row is folded
# into the same shape there (#1869).
BENCH_BY_KEY = {
    "main": "bench_libtracer",
    "chain": "bench_chain_delivery",
    "demux": "bench_forward_demux",
    "store": "bench_store_sweep",
    "door": "bench_door_round_trip",
}
# `bench_store_sweep` (#1869) does not speak the 12-column `RESULT` format: its latency mode
# prints `RESULT_STORE_LAT round tag arm leg p50ps p99ps meanps n batch`, one row per
# (store profile, workload leg). `parse_rows` folds each into a POINTS-shaped row keyed
# `store-lat-<profile>-<leg>/<value bytes>/1/1`. The workload writes one fixed value size,
# `store_sweep_node.hpp`'s `kValueBytes`, which the row does not print; this is that number,
# and `test_perf_gate.py` reads the header to keep the two equal.
STORE_LAT_PREFIX = "store-lat-"
STORE_LAT_VALUE_BYTES = 32

# `is_contaminated` is host_guard.py's single contamination predicate, and it is IMPORTED
# rather than re-derived here on purpose: "what counts as a suspect sample" has to be
# decided in one place, or the tool that writes the flag and the tool that reads it drift
# apart. host_guard.py sits beside this file, which is on sys.path for both the CLI
# (script directory) and the tests (they insert it), but say so explicitly so a caller
# that runs this file from elsewhere fails on the import instead of on the rule.
sys.path.insert(0, str(HERE))
from host_guard import is_contaminated  # noqa: E402
import bench_conditions as bc  # noqa: E402
import host_guard as hg  # noqa: E402

# --- MEASUREMENT CONDITIONS (#1676): only a clean run may PASS or FAIL ---------------
# Every TIMED bench execution below goes through `bench_conditions.measure`, which samples
# the bench CPU's foreign time and the host's CPU pressure around it, re-runs a contended
# execution up to `bc.DEFAULT_ATTEMPTS` times, and records the kept attempt in `LEDGER`.
# The gate never reads /proc itself: "were the conditions clean?" is decided in that one
# module, and the only thing this file does with the answer is refuse to render PASS or
# FAIL on a ledger that is not clean (`render_verdict` -> INCONCLUSIVE, exit 3 on the
# blocking tier). The memory probes are NOT routed through it: allocation counts do not
# move with load, so there is nothing for contention to contaminate.
#
# `BENCH_CPU` pins every timed execution (the pinned host sets it); unset — every hosted
# runner — runs unpinned and is classified over the process's whole affinity set.
LEDGER = bc.Ledger()
# Every `CLOCK res_ns sample_ns` line the timed transcripts carried (#1804): the clock's
# resolution and the measured cost of one timed sample, printed under the verdict.
CLOCK_FLOORS: list[tuple[float, float]] = []
# Every `ALLOC state tunables` line the timed transcripts carried (#1903): the allocator
# settings each bench process ran under (`pinned` = exactly bench_process.hpp's fixed set),
# printed under the verdict. A binary that predates the line contributes nothing.
ALLOC_STATES: list[tuple[str, str]] = []
CPUS = bc.cpus_from_env()
# The ONE logical CPU a single-threaded step is pinned to (#1807): `BENCH_CPU_SINGLE`, or the
# first CPU of `BENCH_CPU`; None when unpinned. See "HOW THE GATE TIMES THE FAMILIES".
CPU_SINGLE = bc.single_cpu_from_env(CPUS)
# Every timed execution that exited non-zero (#1847). A crashed or aborted bench emits a
# partial transcript, and its missing rows used to read as "absent — not gated": a gate
# that measured nothing printed PASS. A non-zero exit is not a verdict on the code either
# way, so it makes the verdict INCONCLUSIVE, the same as a contended run.
BENCH_ERRORS: list[str] = []
EXIT_INCONCLUSIVE = 3
# The bench timer's own verification lines (`TIMER`, `TIMER_EXIT`, bench_common.hpp) from
# every timed execution, summarized under the verdict by `host_guard.timer_line`.
TIMER_LINES: list[str] = []
# The exit code of a bench whose TSC failed verification (`kClockRefusedExit`): it printed
# `BENCH_CLOCK_REFUSED`, so the verdict is INCONCLUSIVE like any non-zero exit.
EXIT_CLOCK_REFUSED = bc.EXIT_CLOCK_REFUSED


def timed_run(argv: list[str], timeout: float, score_pressure: bool = True,
              cpus: tuple[int, ...] | None = None) -> bc.Measurement:
    """@brief Run one timed bench execution under the classifier; its kept attempt.
    @p score_pressure False judges it on foreign time only (a MULTI family, #1803).
    @p cpus is the pin; None = `CPUS` (`BENCH_CPU`, or unpinned when that is unset)."""
    m = LEDGER.add(bc.measure(argv, cpus=CPUS if cpus is None else cpus, timeout=timeout,
                              log=print, score_pressure=score_pressure))
    timer = [ln for ln in m.stdout.splitlines() if ln.startswith("TIMER")]
    TIMER_LINES.extend(timer)
    calibrated = sum(ln.startswith("TIMER\t") for ln in timer)
    if m.returncode == 0 and calibrated > sum(ln.startswith("TIMER_EXIT\t") for ln in timer):
        name = pathlib.Path(argv[0]).name
        BENCH_ERRORS.append(f"{name} printed no TIMER_EXIT (its exit re-check did not report)")
        print(f"perf_gate: {name} printed no TIMER_EXIT — the verdict will be INCONCLUSIVE")
    if m.returncode != 0:
        name = pathlib.Path(argv[0]).name + "".join(f" {a}" for a in argv[1:])
        refusal = [ln for ln in m.stderr.splitlines() if "BENCH_CLOCK_REFUSED" in ln]
        why = (f"refused its timer ({(refusal or ['BENCH_CLOCK_REFUSED'])[0]})"
               if m.returncode == EXIT_CLOCK_REFUSED else f"exited {m.returncode}")
        BENCH_ERRORS.append(f"{name} {why}")
        print(f"perf_gate: {name} {why} — the verdict will be INCONCLUSIVE")
    return m


def timed(argv: list[str], timeout: float, score_pressure: bool = True,
          cpus: tuple[int, ...] | None = None) -> str:
    """@brief @ref timed_run's kept stdout."""
    return timed_run(argv, timeout, score_pressure, cpus).stdout

# --- VERDICT TIERS (#1251): who a breached ratchet is allowed to stop --------------
# The two-tier policy used to live in a `perf.yml` comment, which meant the gate could
# neither obey nor violate it: `perf_gate.py` had no tier concept at all, so "the pinned
# host blocks, the GitHub runners warn" was a claim about a mechanism that did not exist.
# It is a flag now, and the workflow DECLARES its tier on the command line.
#
#   blocking  — a breached ratchet fails the job. The comparison stops a merge.
#   advisory  — the SAME comparison, on the same thresholds, printed with the same
#               numbers; the breach is announced (verdict line + a `::warning::`
#               annotation) and the process still exits 0.
#
# The tier changes NOTHING about how the comparison is made. It is not a second, looser
# threshold set and it must never become one: an advisory run that quietly measured
# something weaker than a blocking run would make the two tiers incomparable, and the
# whole value of the advisory tier is that its output can be read as "this is what the
# blocking tier would have said here".
#
# DEFAULT = advisory, and the reasoning is about the callers rather than about taste.
# Every CI caller passes `--tier` explicitly (test_perf_gate.py's `WorkflowsDeclareTheirTier`
# fails the build if one does not), so the default is never what gates a PR — it is what a
# maintainer gets from `./perf_gate.py` on an unpinned laptop against yesterday's numbers.
# On that machine a blocking default fails on the machine rather than on the code, and the
# lesson a reader takes from a red run they cannot reproduce is to stop reading the gate.
# A forgotten flag therefore under-enforces LOUDLY (the breach is still printed, still
# annotated, and the workflow lint reds) rather than false-failing quietly.
TIERS = ("blocking", "advisory")
DEFAULT_TIER = "advisory"

# Canonical points: (mode, size, fanout, endpoints). Every one is decided on instructions per
# operation since #3559 (@ref gate_paired); where the notes below give a timed leg's threshold,
# tick guard or backstop, that is the record of why the row was added, and none of it decides
# any more. RESULT cols (collate.py):
# RESULT sys mode size fan ep pub_s deliv_s mb_s p50ns p99ns meanns
# One point per GATED family, so a regression on any of these legs is caught —
# not just the 1:1 write. This is NOT the whole dispatch surface: inproc-deliver, the
# -batch twins and the eptype-* sweep's two LEAN arms are charted and published but
# ungated. Do not restate this list as "anywhere on the dispatch surface" —
# docs/methodology.md did, and that sentence reaches the public performance page (#1041):
#   inproc / inproc-borrow  — the canonical 1:1 writes: owned copy (producer alloc+copy
#                             included below 1 KiB; built and freed off the clock from
#                             1 KiB, #1905)
#                             / loaned view (no copy, still two allocs a write)
#   fan-out 1024            — the subscriber fan-out loop
#   inproc-path @ 8192 ep   — the resolver canary (registry lookup per write)
#   mixed                   — the composed realistic topology
#   fold-b4                 — the L0 rope fold walk, `to_iovec` over 4 links (batch-amortized)
#   lkv-store-{heap,pool}   — the L1 rope->contiguous copy (`rope_t::materialize`)
#   lkv-{store,alloc}-heap @ 1024 B — the heap backend's large-segment layout (#1768)
#   inproc-target-{handler,stored} @ fan 8 — the path-target dispatch legs
#   eptype-stream           — the STREAM role's bounded-history retention leg
#   the 16 KiB ladder rows  — inproc, inproc-borrow, lkv-store-{heap,pool}, eptype-stream,
#                             chain-forward and fwd-demux-value at 16384 B (#1806)
#
# The 16 KiB rows are there because before #1806 no gated family had a payload above 8 KiB,
# and the standing rule is that every perf report tracks values above 1 KiB. One size per
# family, and 16 KiB rather than 4 KiB: 4 KiB was the ingress share threshold (the deleted
# `kShareThresholdBytes`, now a trait of the block source, RFC-0022 Amendment 3), where a
# received value switched from copied to shared by design, so a gated row there would have sat
# on a designed step; 16 KiB is clearly past it on every path.
# Every ladder size, the 16 KiB one included, has a line on a size-axis chart of the
# Performance page (`render_history.FAMILIES`: payload, borrow-payload, eptype-stream-payload,
# lkv, chain-forward, demux-value); only the 16 KiB row is gated. Like the other `main`
# rows these cost no extra process: the default sweep emits them. The chain and demux rows run at a quarter of their
# binary's budget, as all their ladder rows do.
#
# `eptype-stream` is gated and its two siblings are NOT, and the asymmetry is the whole
# reason it is here. `eptype-lean` and `eptype-lean-cached` are `run_inproc` re-emitted
# under an endpoint-type name (`run_eptype`), so they are the SAME code as `inproc/64/1/1`
# and `inproc-borrow/64/1/1` — already gated, twice over, and gating them again would buy
# correlated evidence rather than coverage. `eptype-stream` is not a re-emission: it is
# the only point on this list that runs `vertex_policy_t::retention` and therefore the only one
# downstream of the STREAM role's bounded-ring RETENTION work, which every write to a
# STREAM vertex pays before fan-out. Nothing else here touches that path, so a pullback
# confined to retention was invisible to all fourteen predecessors — the same guard-gap
# shape as #1250 (`rope_t::materialize`) and #1173 (`compact-forward`), and a live one
# while RFC-0025's stream work (#1204) is reshaping exactly that ring.
#
# It costs NO extra wall-clock: `bench_libtracer`'s default sweep already emits this row
# (`run_eptype_stream`), so the gate reads one more key out of output it was already
# collecting — the same deal as the `lkv-store-*` and `inproc-target-*` pairs.
#
# All three legs gate at the nominal +15% / +12% / -12%: measured on a (busy) host at
# 190 ns p50 / 190 ns mean over 5 rounds, best-of-rounds, which is far above the 100 ns
# band where `LAT_TICK_NS` would demand an extra +25 ns absolute and blunt the latency
# legs the way it blunts `fold-b4`. The p50 read 190 ns in every one of the five rounds.
#
# The two `inproc-target-*` legs are here because of #1077, and fan 8 rather than any
# other width for two measured reasons. That issue was opened on a ~+5.5% step at
# `inproc-target-handler` fan 8 that no gate could see; the step was later absorbed by
# ordinary fan-out/store work (#1129, #1174) and HEAD now runs ~11% FASTER than v0.8.0
# there — but the guard gap it exposed is what kept the issue open, and #1235 is a live
# instance of the same gap costing a sustained +10.5% / -10.4% step that walked under
# these thresholds unwatched. Fan 8 is the width to watch because it sits exactly on
# `vertex_t::kInlineFanout`, the no-heap small-fan-out boundary, so the narrow-fan
# snapshot path is what it prices; and because the layout control run of 2026-08-14
# measured it as the most layout-STABLE point of the whole sweep (0.62% spread across
# three `-falign-functions` placements, against 15% for `fold-b4`), so the false-red
# risk from code placement here is near zero. BOTH legs are gated: `stored` carries the
# same shape as `handler`, and it is only readable at all now that `cpp/bench/host_guard.py`
# (#1236) rejects the contaminated windows that once put its own A/A null at -14.7%.
# Like the `lkv-store-*` pair these cost NO extra wall-clock — `bench_libtracer`'s
# default sweep already emits both rows at every width in `kFanouts`; the gate simply
# reads two more keys out of output it was already collecting.
#
# These two rows are NOT tick-quantized, unlike `fold-b4`. The p50/mean columns of a
# fan-8 row time the whole 8-subscriber publish, not one delivery: measured ~640 ns p50 /
# ~680 ns mean (`handler`) and ~800 / ~1030 (`stored`), against per-DELIVERY costs of
# ~62-80 ns. Both baselines are far over the 100 ns line at which `LAT_TICK_NS` starts
# demanding an absolute +25 ns, so all three legs gate at their nominal +15% / +12% /
# -12% and the ~5-8% class of step this issue was opened on is inside their reach on the
# mean leg. Do not read the ns figures here as per-delivery numbers; the published
# charts derive those from deliv/s.
#
# The two `lkv-store-*` legs are here because of what happened without them (#1250):
# reshaping `rope_t::flatten`'s wrapper cost 25-48% on EVERY `materialize` path — branch
# and field writes, `op_resolve` reads, the FWD COMPACT emission of the time, the RX span
# sink — and not one of the then-ten points is downstream of that call, so every gate stayed green
# through a release. They cost NOTHING extra to run: `bench_libtracer`'s default sweep
# already emits these rows (`run_lkv_store_rows`), so this is two more keys read out of
# output the gate was already collecting, not two more measurements — the added
# wall-clock is zero. They were taken at 64 B only, on the argument that the sweep's
# 1024 B twins move with them (measured, #1250) and a second size would buy correlated
# evidence. #1768 disproved that for the HEAP rows: RFC-0028 slice 10 put the segment header
# and payload in one block, which made 64 B ~30% faster and 1024 B ~2x slower (a 1072 B
# request misses glibc's 1032 B tcache), and v0.17.0 shipped with the gate green because both
# directions met on one size. So the heap backend is also gated at 1024 B, on both rows:
# `lkv-store-heap` (alloc + copy) and `lkv-alloc-heap` (the alloc/free alone; the ADR-0060
# pool/heap ratio below is report-only, so this row is its only gate). The pool
# rows stay at 64 B: a pool slot's layout does not depend on the payload size. These two
# rows also come from output the default sweep already emits, so they too add no wall-clock.
# Both run in the sub-100 ns band, so `LAT_TICK_NS` tick-guards their latency legs and the
# throughput leg (bulk-timed) carries them; the #1768 step (17.6 -> 47 ns, 27 -> 54 ns)
# clears every leg. Since #1905 those latency legs are their own measurement (a batch run
# of the operation, in picoseconds) rather than the bulk figure read again; they stay
# tick-guarded until the A/A null carries them.
#
# EDITORS: this list is the answer to "how many points does the per-PR gate watch?",
# and `docs/methodology.md` (§What actually stops a regression) states that count and
# names every entry — by its `mode/size/fan/ep` key — in prose. That doc is HAND-WRITTEN
# and is spliced into the published performance page by `gen_results_page.py`, so a
# stale count is not an internal note: it is the PUBLIC description of what the gate
# covers. The same generator's instrument registry states the count a second time, in
# the table at the top of that page. Neither can track this list on its own — the
# sibling MEM_POINTS count rotted exactly that way, silently, until #792. Adding to or
# removing from POINTS means editing docs/methodology.md AND that registry row in the
# same commit; `PointsAreDocumented` in cpp/bench/test_perf_gate.py fails until it does
# (#1041).
POINTS = [
    ("main", "inproc", 64, 1, 1),
    ("main", "inproc-borrow", 64, 1, 1),
    ("main", "inproc", 64, 1024, 1),
    ("main", "inproc-path", 64, 1, 8192),
    ("main", "mixed", 0, 6, 128),
    ("main", "fold-b4", 512, 1, 1),
    ("main", "lkv-store-heap", 64, 1, 1),
    ("main", "lkv-store-pool", 64, 1, 1),
    ("main", "lkv-store-heap", 1024, 1, 1),
    ("main", "lkv-alloc-heap", 1024, 1, 1),
    ("main", "inproc-target-handler", 64, 8, 1),
    ("main", "inproc-target-stored", 64, 8, 1),
    ("main", "eptype-stream", 64, 1, 1),
    # The stream-delivery pair (#1951): the PAIR-chain form every stream delivery takes since
    # COMPACT was retired, forwarded one hop and resolved at its terminus.
    ("chain", "chain-forward", 64, 1, 1),
    ("chain", "chain-terminus", 64, 1, 1),
    # Keyed by the frame the bench EMITS (`frame.size()`): 61 B since RFC-0018's packed
    # PATH records (1fe92124). They were keyed 79 for seven weeks after that and silently
    # matched nothing, which is why a key the candidate does not emit now fails (#1847).
    ("demux", "fwd-demux-fixed", 61, 1, 1),
    ("demux", "fwd-demux-scan", 61, 64, 64),
    # The payload ladder's gated rows (#1806): one row of 16 KiB per data-path family, so a
    # cost that only shows on large values fails the gate instead of reaching the page alone.
    ("main", "inproc", 16384, 1, 1),
    ("main", "inproc-borrow", 16384, 1, 1),
    ("main", "lkv-store-heap", 16384, 1, 1),
    ("main", "lkv-store-pool", 16384, 1, 1),
    ("main", "eptype-stream", 16384, 1, 1),
    ("chain", "chain-forward", 16384, 1, 1),
    ("demux", "fwd-demux-value", 16384, 1, 1),
    # MULTI-threaded rows (#1803): each family timed on every bench CPU and judged on
    # foreign CPU time only (see HOW THE GATE TIMES THE FAMILIES). T=4 because the gate's
    # bench CPU set is four CPUs; a host with fewer reports them absent, not failed.
    ("main", "inproc-mt4", 64, 1, 4),
    ("main", "acl-inherit-d4-mt4", 64, 1, 4),
    ("main", "poolalloc-mt4", 64, 1, 1),
    # The thread-safe pool's alloc/free at one and two workers (#3674), beside the four-worker
    # row above. Recorded from the start, judged by nothing: `poolalloc-mt1` went from 516 to
    # ~3,270 instructions a sample between two banked points and no gate said so (#3675).
    # One worker counts the same every run (160.400 in 48 of 48 runs, A/A 0.000%), so it is judged;
    # two contend for the lock as four do, and are report-only (INSTR_REPORT_ONLY).
    ("main", "poolalloc-mt1", 64, 1, 1),
    ("main", "poolalloc-mt2", 64, 1, 1),
    # The store-latency rows (#1869): bench_store_sweep's four workload legs, single-threaded,
    # on the NARROW and the WIDE store profile. They were banked and charted but never gated,
    # so a slower store read or write merged without the gate saying anything. The workload's
    # value is 32 B, the only size the sweep has: no row above 1 KiB exists to gate. Blocking
    # like every POINT: an A/A null of 40 runs on one pinned CPU put every row's robust spread
    # (MAD) under 1.3% of its median and failed 0 of 160 four-pair A/A verdicts at +15%. That
    # null is one binary; across layouts the cap caught net-fwd, full and NARROW graph-read,
    # which is why they were gated on instructions first (#3108). All of them are now.
    ("store", "store-lat-narrow-net-fwd", 32, 1, 1),
    ("store", "store-lat-narrow-graph-write", 32, 1, 1),
    ("store", "store-lat-narrow-graph-read", 32, 1, 1),
    ("store", "store-lat-narrow-full", 32, 1, 1),
    ("store", "store-lat-wide-net-fwd", 32, 1, 1),
    ("store", "store-lat-wide-graph-write", 32, 1, 1),
    ("store", "store-lat-wide-graph-read", 32, 1, 1),
    ("store", "store-lat-wide-full", 32, 1, 1),
    # A request round trip through a door (#1946): the requester's door, token and match plus
    # the responder's terminus, a read at 64 B and 16 KiB and an acknowledged write at 64 B.
    ("door", "door-rt-read", 64, 1, 1),
    ("door", "door-rt-read", 16384, 1, 1),
    ("door", "door-rt-write", 64, 1, 1),
]
# The only POINTS a correct candidate may legitimately not emit: the MULTI rows above run
# only on a host with at least four usable CPUs (`bench::usable_cpus() >= 4`), two for
# `poolalloc-mt2`. Every other
# gated key the candidate does not emit is a FAIL (#1847) — a renamed mode, a changed frame
# size or a sibling binary that was not built must never read as "not gated" again.
MAY_BE_ABSENT = frozenset({"inproc-mt4/64/1/4", "acl-inherit-d4-mt4/64/1/4",
                           "poolalloc-mt4/64/1/1", "poolalloc-mt2/64/1/1"})
# Every gated row a MULTI family emits: the rows above, and `poolalloc-mt1`, which runs on any
# host but is still a worker thread's row. soft_count.py leaves all of them to the bench host
# (callgrind runs one thread at a time, #3674).
MULTI_THREADED = MAY_BE_ABSENT | {"poolalloc-mt1/64/1/1"}


def missing_point(k: str) -> str:
    """@brief The fail line for a gated key the candidate's run did not emit (#1847)."""
    print(f"::error::perf gate: gated point {k} was not emitted by the candidate — "
          f"re-key POINTS to the row the bench emits, or build its binary")
    return (f"{k} not measured: the candidate emitted no row for this gated point "
            f"(re-key POINTS or build the binary — a missing key is never 'not gated')")
# --- p99 / p999: PUBLISHED, NOT GATED (measured decision, do not re-litigate blind) -
# The RESULT line has carried a p99 since the first bench and `RESULT_TAIL` now adds a
# p999; neither gates, and that is a measurement, not an oversight.
#
# Base-vs-base on one binary, 18 runs on an idle 24-core host, replayed through this
# file's own estimator (per-run median of repeated rows, then best-of-3 across runs),
# worst ratio over all 15 disjoint group pairs:
#
#   leg     worst base-vs-base    threshold that would be false-fail-free
#   p50            1.158x                        +16%
#   mean           1.222x                        +22%
#   deliv          1.355x                        -36%
#   p99            1.667x                        +67%
#
# A p99 gate would have to sit near +67% to stop firing on its own noise, and a +67%
# latency regression already trips the +15% p50 gate several times over. So the p99 leg
# would add no detection the existing legs lack, while adding a new false-fail source
# on every PR.
#
# The two-process net bench's p999 is worse again, and its instability is mostly SAMPLE
# COUNT rather than the transport. Five repeats per configuration, same idle host, only
# the probe count changed:
#
#   probes/point    p50      p99     p999    worst sample
#   4 000          1.09x    5.01x     62x       21x
#   10 000         1.09x    1.40x     17x       13x
#
# The median is indifferent; the tails tighten ~3.6x purely from more samples, which is
# why run_net.sh now pays for 10 000. Even then the p999 stays 17x unstable — a loopback
# deep tail is scheduler wake-up, not either engine's code — so it is charted and never
# gated. The p99, at the published count, IS stable enough to compare engines with, and
# it is charted for that; it still does not gate, because the gate does not run the
# two-process bench at all.
#
# They are published instead — charted per transport on docs/performance.md — because
# an ungated number is still worth having when the alternative is not measuring the
# tail at all. What would change this verdict is a per-point measurement showing some
# specific point's p99 is stable to within a threshold tighter than its own p50 gate.
# Nothing in POINTS is, today.

# --- memory footprint gate (bench_forward_heap counting-allocator probes) --------
# The live usable-size bytes a default leaf vertex holds at rest, plus the increment
# an LKV write / a 5-field app table adds. These are EXACT — the counting allocator
# is deterministic, not timed — so unlike latency they need neither best-of-N nor
# interleaving, and they ratchet tightly: a few bytes per vertex is real on the
# constrained target's ~16 KB budget. Same-runner correctness comes from probing BOTH
# binaries in the same pass (`--baseline-bench-fwd` beside `--bench-fwd`); keys are
# `mem:`-namespaced so they never collide with the latency points.
#
# Two independent quantities ride on the same probe rows and BOTH ratchet (#571):
#
#   bytes=  — live usable-size bytes per vertex. Host-allocator-dependent (glibc rounds
#             to 16 with an 8 B header where ESP-IDF TLSF rounds to 4 with 4), so it is
#             comparable only against a baseline measured on the SAME runner, and it
#             carries a tolerance because a lone size-class flip is not a regression.
#   allocs= — the NUMBER of heap blocks a vertex costs. Host-INdependent (it counts
#             operator-new calls, not sizes) and exactly reproducible, so it needs no
#             tolerance at all: one extra block per vertex is a regression, full stop.
#             This is the quantity #546's 7→3 win moved and that nothing was protecting
#             — it was pushed to the history store and charted, but never gated.
#
# `reg_escape` is the odd one out and the reason the alloc ratchet earns its keep: it
# counts the blocks a RUNTIME vertex registration takes that the graph's injected
# memory_resource never sees (ADR-0039's seam, which RFC-0014 turned into a wire-driven
# path — #551). Its target is ZERO, every slice of that work lowers it, and the exact
# ratchet is what stops it drifting back up between slices.
#
# EDITORS: this list is the answer to "how many memory probes does the gate check?",
# and `docs/methodology.md` (§the per-PR hard gate) states that count and names every
# entry in prose. That doc is HAND-WRITTEN, not generated, so it cannot track this list
# on its own — it already went stale once at three points (#792). Adding to or removing
# from MEM_POINTS means editing docs/methodology.md in the same commit.
MEM_POINTS = ["vertex", "vertex_value", "vertex_app5", "vertex_app5_static", "reg_escape"]
# Points whose TARGET is reached and is zero: any block or byte they read fails outright,
# whatever the paired baseline says (a baseline that escapes too would otherwise excuse it).
# `reg_escape` reached zero with #1991 (the name spill moved onto the graph's source; #2672
# keeps every name in the graph's name block on that source).
MEM_ZERO_POINTS = frozenset({"mem:reg_escape"})
MEM_REGRESS = 1.02   # fail if live bytes/vertex > baseline * 1.02 ...
MEM_TICK_B = 1       # ... AND grew by more than one byte (ignore a lone bucket flip)
_MEM_RE = re.compile(r"^RESULT zeroheap (\w+) allocs=(\d+) frees=\d+ bytes=(\d+)")

# --- CHARGED steps: the one thing this ratchet must be able to say yes to --------
# A per-vertex cost a ratified RFC PRICES is not a pullback; it is the step the RFC
# bought, and a ratchet with no way to accept one can only be satisfied by lying to
# it. So a charge is declared HERE, by point, in bytes, naming the clause that
# charges it — and it is spent narrowly:
#
#   * it absorbs AT MOST that many bytes. A step of exactly the charged size passes;
#     charged+1 fails, and the failure names the overshoot rather than the total, so
#     an unpriced byte riding along with a priced one is still caught;
#   * it is PRINTED on every run, charged or not, so a reader of CI output sees the
#     allowance and its clause rather than a gate that quietly moved;
#   * it EXPIRES on its own. The paired baseline is built from `main`, so the moment
#     the step lands there the delta is zero and the charge stops applying to
#     anything. An entry whose step has landed is dead weight, and the review that
#     follows deletes it.
#
# What a charge is NOT: a tolerance. It does not scale, it does not accumulate, and
# it is not a per-point budget to spend later — two charged steps to one point mean
# two reviews, each pricing its own.
#
# EMPTY, and that is the mechanism working rather than the mechanism unused. The one
# entry this table has ever carried — RFC-0024 §6.4's 8 B/vertex index slot, on the four
# points a vertex allocation touches — landed on `main` with the routing car, so the
# paired baseline now contains it, the delta is zero, and the charge would print UNSPENT
# on every run while excusing nothing. Deleted on the expiry rule it was written with: a
# charge outlives its step only as dead weight, and dead weight in a ratchet is the first
# byte of a tolerance. The next priced step declares its own.
MEM_CHARGED: dict[str, tuple[int, str]] = {}

# --- ADR-0060 LKV copy-store ratio (pool-vs-heap), REPORTED, never gated -------------
# The pooled value_backend vs the default heap on the write-path alloc/free op, as a ratio
# within one run. The pool's acceptance is NOT a speed ratio (maintainer, #1695, 2026-10-03):
# its only goal is never to take an allocation from the system heap. That claim is gated
# structurally, by `bench_forward_heap`'s LKV-ROUTE window: the pool arm's alloc/free loop
# must make ZERO global operator new/delete calls, with the heap arm as its control, and CI
# runs it again with LKV_ROUTE_BREAK=1 and requires it to fail. That is the ONLY blocking
# pool check. A slower pool path is caught as a row, `lkv-store-pool/64/1/1` in POINTS.
#
# The ratio is printed for the record and fails nothing. It was gated before (a 2.0x floor,
# paired against main by #1745, with a 1.25x fallback threshold), and it measured the runner:
# over 254 per-arm best-of-3 CI readings on healthy code (2026-09-29..10-03) S=64 ran
# 1.4x-6.5x, median 3.0x, bimodal, with main and an identical candidate at 2.1x/1.6x in the
# SAME session. The paired form stays so the report sets main's same-session ratio beside
# the candidate's: the arms run interleaved, alternating which starts, and each keeps its
# BEST observation of each row (best-of-rounds: contamination is one-sided).
LKV_ROUNDS = 3             # the paired form's pair count
LKV_ROWS = ("lkv-alloc-heap", "lkv-alloc-pool")


def lkv_parse(out: str) -> dict[int, dict[str, float]]:
    """@brief The lkv-alloc rows of one `bench_libtracer lkv` run: {size: {row: ops/s}}."""
    rows: dict[int, dict[str, float]] = {}
    for line in out.splitlines():
        f = line.split("\t")
        if len(f) == 12 and f[0] == "RESULT" and f[2] in LKV_ROWS:
            rows.setdefault(int(f[3]), {})[f[2]] = float(f[6])  # f[6] = deliveries/s (ops/s)
    return rows


def lkv_best(runs: list[dict[int, dict[str, float]]]) -> dict[int, float]:
    """@brief Best-of-rounds per row (max ops/s), then the pool/heap ratio per size.

    Each row keeps its own best: the heap and the pool rows are separate executions, and a
    neighbour that slowed one of them in a round says nothing about the other."""
    best: dict[int, dict[str, float]] = {}
    for run in runs:
        for size, r in run.items():
            b = best.setdefault(size, {})
            for row, ops in r.items():
                b[row] = max(b.get(row, 0.0), ops)
    out = {}
    for size, b in best.items():
        h, p = b.get("lkv-alloc-heap"), b.get("lkv-alloc-pool")
        if h and p:
            out[size] = p / h
    return out


def lkv_line(size: int, cand: float, base: float | None) -> str:
    """@brief One size's report line: the candidate's best-of ratio, and main's beside it.

    @param cand The candidate's best-of-rounds pool/heap ratio.
    @param base Main's ratio from the SAME interleaved session, or None (legacy form, or a
                main binary without the rows).
    """
    line = f"  lkv-alloc S={size:<6} pool/heap alloc/free = {cand:>4.1f}x"
    if base is not None:
        line += f"  (main {base:.1f}x, same session)"
    return line + "  (reported, not gated — LKV-ROUTE is the pool gate, #1695)"


def lkv_ratio_report_paired(bench: pathlib.Path, base_bench: pathlib.Path,
                            pairs: int = LKV_ROUNDS) -> None:
    """@brief The per-PR form (#1745): main and the candidate interleaved, best-of-pairs.
    Fails nothing."""
    runs: dict[str, list] = {"cand": [], "base": []}
    for i in range(max(1, pairs)):
        order = [("base", base_bench), ("cand", bench)]
        if i % 2:
            order.reverse()
        for arm, path in order:
            runs[arm].append(lkv_parse(timed([str(path), "lkv"], timeout=120, cpus=CPU_SINGLE)))
    cand, base = lkv_best(runs["cand"]), lkv_best(runs["base"])
    for size in sorted(cand):
        print(lkv_line(size, cand[size], base.get(size)))


# --- HOW THE GATE TIMES THE FAMILIES (#1803, #1807) -----------------------------------
# `bench_libtracer`'s default sweep is a list of families, each tagged SINGLE- or MULTI-
# threaded (`bench_libtracer --families`), and each one can be run on its own as
# `bench_libtracer --family NAME`. The gate times FAMILY BY FAMILY (#1807), not sweep by sweep:
#
#   - Each family is one step. Its pairs run back to back, A B / B A / A B / ... (ABBA), so
#     the two arms of a pair are seconds apart and share whatever the machine was doing.
#   - A SINGLE family runs pinned to ONE logical CPU (`CPU_SINGLE`: `BENCH_CPU_SINGLE`, or
#     the first CPU of `BENCH_CPU`), judged on that CPU's foreign time and on own-cgroup
#     pressure. Unpinned (no `BENCH_CPU`), the family still narrows itself to one CPU, the
#     lowest of its mask (`bench::pin_to_one_cpu`, #1906), and is judged over the whole set.
#     With `BENCH_SHARD` > 1 the SINGLE steps run at once, each on its own one CPU of the set
#     (#2467, see run_sharded); a step's pairs never leave that CPU. The methodology's own rule is one CPU per single-threaded measurement; the
#     old whole-sweep invocation needed several CPUs only because MULTI rows rode along.
#   - A MULTI family runs on every bench CPU (`BENCH_CPU`), judged on foreign time only: its
#     own threads raise the bench slice's pressure (#1803). It sizes T from its affinity mask
#     (`bench::usable_cpus`), so T never exceeds the CPUs it was given. MULTI steps run after
#     every SINGLE step, so no pressure-scored launch inherits their residue.
#   - The sibling binaries (`BENCH_BY_KEY`, other than `main`) are one SINGLE step each.
#
# The condition check therefore judges each family's own window. A pair whose invocation
# stayed contended through its re-runs is DROPPED for that family (both arms, so the pairing
# holds); the family still gates on its other pairs. Only a family that emits a gated row and
# lost more than `MAX_DROPPED_PAIRS` pairs makes the verdict INCONCLUSIVE — one contended
# second no longer voids a ten-minute run.
#
# Both arms must speak `--families` or neither is split: a baseline built before family
# sets refuses it (exit 2), and then each arm sweeps everything in one invocation on every
# bench CPU, pressure scored, as before #1803. A family only one arm lists runs on that arm
# alone; its rows are then absent from the other ("not gated" if the baseline predates it).
MAX_DROPPED_PAIRS = 2


@dataclasses.dataclass(frozen=True)
class Step:
    """@brief One timed unit of the gate: a family (or a sibling binary) run once per arm."""

    label: str                          # what the log and an INCONCLUSIVE line name
    key: str                            # BENCH_BY_KEY key of the binary it runs
    args: dict[int, tuple[str, ...]]    # arm index -> extra argv; an arm absent here skips it
    cpus: tuple[int, ...] | None        # the pin (None: unpinned)
    score_pressure: bool                # False for a MULTI family (#1803)
    multi: bool = False                 # timed by the multi-threaded job (#3712): a MULTI
    #                                     family, or the whole-sweep fallback that carries them


def list_families(bench: pathlib.Path) -> dict[str, str] | None:
    """@brief `bench --families` as {name: "single"|"multi"}, or None when @p bench
    predates family selection (it refuses the flag) or cannot be run."""
    try:
        p = subprocess.run([str(bench), "--families"], capture_output=True, text=True,
                           timeout=30)
    except (OSError, subprocess.TimeoutExpired):
        return None
    out = {}
    for line in p.stdout.splitlines() if p.returncode == 0 else []:
        name, _, kind = line.partition("\t")
        if kind in ("single", "multi"):
            out[name] = kind
    return out or None


def gate_plan(*arms: dict[str, pathlib.Path] | None,
              probe: Callable[[pathlib.Path], dict[str, str] | None] | None = None) -> list[Step]:
    """@brief The gate's steps for @p arms (candidate first): SINGLE families, then the
    sibling binaries, then MULTI families. @p probe defaults to @ref list_families, looked
    up at call time so tests can patch it."""
    probe = probe or list_families
    present = [(i, a) for i, a in enumerate(arms) if a]
    listed = {i: probe(a["main"]) for i, a in present if "main" in a}
    single: list[Step] = []
    multi: list[Step] = []
    if listed and all(v is not None for v in listed.values()):
        names: dict[str, str] = {}
        for i in sorted(listed):
            for name, kind in listed[i].items():
                names.setdefault(name, kind)
        for name, kind in names.items():
            args = {i: ("--family", name) for i in listed if name in listed[i]}
            if kind == "multi":
                multi.append(Step(name, "main", args, CPUS, False, True))
            else:
                single.append(Step(name, "main", args, CPU_SINGLE, True))
    elif listed:
        single.append(Step("bench_libtracer (whole sweep)", "main", {i: () for i in listed},
                           CPUS, True, True))
    for key, name in BENCH_BY_KEY.items():
        have = {i: () for i, a in present if key != "main" and key in a}
        if have:
            single.append(Step(name, key, have, CPU_SINGLE, True))
    return single + multi


# --- ONE GATE, TWO JOBS (#3712) ---------------------------------------------------------
# The bench host reserves CPUs per job, so gate-pr runs as two jobs, each timing one PHASE of
# the plan above, plus a verdict job that merges them:
#   - `--phase single`: every step that is not `multi` (the SINGLE families and the sibling
#     binaries), the lkv ratio report and the memory ratchet. It needs one bench CPU.
#   - `--phase multi`: the `multi` steps only. It needs the whole `BENCH_CPU` set.
# Each phase writes what it measured to `--part-out` (@ref measure), and `merge` renders the
# verdict from both parts with the function a one-job run uses (@ref render), so the verdict
# of two parts is the verdict of one run that measured the same pairs. A phase also judges
# its own part (the rows it emitted, its own contention) and exits with that verdict's code, so
# a re-run of the failed jobs re-measures the phase that made the verdict red.
PHASES = ("single", "multi")


def phase_plan(plan: list[Step], phase: str | None) -> list[Step]:
    """@brief The steps of @p plan one phase times; every step when @p phase is None."""
    return plan if phase is None else [s for s in plan if s.multi == (phase == "multi")]


def parse_rows(out: str) -> list[tuple]:
    """@brief The rows of one transcript: each 12-column RESULT row as a 7-tuple
    `(mode, size, fan, ep, deliv_s, p50_ns, mean_ns)`, each RESULT_PMU line (#3559) as an
    8-tuple `("pmu", mode, size, fan, ep, instr, cycles, scope)`; records its CLOCK (#1804) and
    ALLOC (#1903) lines."""
    rows = []
    for line in out.splitlines():
        f = line.split("\t")
        if len(f) == 9 and f[0] == "RESULT_PMU":
            # bench_store_sweep prints its arm in capitals; its rows are keyed lower-case.
            mode = f[2].lower() if f[2].lower().startswith(STORE_LAT_PREFIX) else f[2]
            rows.append(("pmu", mode, int(f[3]), int(f[4]), int(f[5]), float(f[6]),
                         float(f[7]), f[8]))
        elif len(f) == 12 and f[0] == "RESULT":
            # Latency columns are read as floats: a batch row prints them to the picosecond
            # (#1804), and int() here would re-quantize exactly what that change removed.
            rows.append((f[2], int(f[3]), int(f[4]), int(f[5]), float(f[7]), float(f[9]),
                         float(f[11])))
        elif len(f) == 10 and f[0] == "RESULT_STORE_LAT":
            # p50 only, in ns from the row's ps (#1869): the mean and deliveries columns are 0,
            # which every leg below reads as "not measured" and skips.
            rows.append((f"{STORE_LAT_PREFIX}{f[3].lower()}-{f[4]}", STORE_LAT_VALUE_BYTES, 1, 1,
                         0.0, int(f[5]) / 1000.0, 0.0))
        elif f[0] == "CLOCK" and len(f) == 3:
            CLOCK_FLOORS.append((float(f[1]), float(f[2])))
        elif f[0] == "ALLOC" and len(f) == 3:
            ALLOC_STATES.append((f[1], f[2]))
    return rows


def run_step(bench: pathlib.Path, step: Step, arm: int) -> tuple[list[tuple], bool]:
    """@brief Run @p step for one arm: its rows, and whether the kept attempt ran clean."""
    if not bench.exists():
        print(f"perf_gate: {bench} not built — run: cmake -S {HERE} -B {HERE}/build "
              f"-DCMAKE_BUILD_TYPE=Release && cmake --build {HERE}/build -j", file=sys.stderr)
        sys.exit(2)
    m = timed_run([str(bench), *step.args[arm]], timeout=180,
                  score_pressure=step.score_pressure, cpus=step.cpus)
    return parse_rows(m.stdout), m.clean


def run_bench_once(bench: pathlib.Path, extra: tuple[str, ...] = (),
                   score_pressure: bool = True) -> list[tuple]:
    """@brief One whole invocation of @p bench on every bench CPU; its rows."""
    return run_step(bench, Step(bench.name, "", {0: extra}, CPUS, score_pressure), 0)[0]


def metric(rows, mode, size, fan, ep):
    """Median across one run's repeated rows for the point: the timed figures, and the
    instructions and cycles per operation of its RESULT_PMU line (#3559) with that line's
    scope under `pmu` (None: the run printed no count for the row; `unavailable`: the counter
    could not be read)."""
    key = (mode, size, fan, ep)
    timed = [r for r in rows if len(r) == 7 and r[:4] == key]
    if not timed:
        return None
    pmu = [r for r in rows if len(r) == 8 and r[1:5] == key]
    out = {"p50_ns": statistics.median(r[5] for r in timed),
           "deliv_s": statistics.median(r[4] for r in timed),
           "mean_ns": statistics.median(r[6] for r in timed), "pmu": None}
    if pmu:
        scopes = {r[7] for r in pmu}
        out["pmu"] = "unavailable" if "unavailable" in scopes else "/".join(sorted(scopes))
        if out["pmu"] != "unavailable":
            out["instr"] = statistics.median(r[5] for r in pmu)
            out["cycles"] = statistics.median(r[6] for r in pmu)
    return out


def step_metrics(key: str, rows: list[tuple]) -> dict[str, dict]:
    """@brief Every gated key one step's rows carry: the POINTS its binary declares, plus
    (for `main`) every allocator-cliff row (#1806) — keyed `mode/size/fan/ep`."""
    out = {}
    for (b, m, s, f, e) in POINTS:
        if b == key:
            v = metric(rows, m, s, f, e)
            if v:
                out[f"{m}/{s}/{f}/{e}"] = v
    if key == "main":
        out.update(cliff_rows(rows))
    return out


# --- PAIRED (interleaved) comparison, decided on instructions per operation (#3559) ---------
# The two binaries run INTERLEAVED, alternating which one starts each pair, so whatever the
# host does is shared by both arms (#763). Each pair gives, per gated row, the candidate's and
# the baseline's instructions per operation, and the decision is on that population:
#
#   threshold — PER ROW, from an A/A run of main against main on the bench host, banked in
#               `instr_null.json` (`bank-null` below): INSTR_K x the row's worst per-pair
#               |ratio - 1| between the two arms of that run, never below INSTR_FLOOR. A row
#               the bank lacks takes INSTR_UNBANKED and says so. A row whose banked spread
#               is past INSTR_CAP is UNJUDGEABLE: its count is not near-deterministic, so a
#               threshold wide enough to hold it would pass a real regression. It never
#               widens the threshold and never passes; it makes the run INCONCLUSIVE, unless
#               it is listed in INSTR_REPORT_ONLY, where it is reported and named, not gated.
#   evidence  — the per-pair ratio cand/base, its median, a bootstrap interval on that median
#               (`BOOT_N` resamples, `BOOT_CONF`) that must exclude 1, and the arms' second-best
#               samples past the threshold too (@ref paired_verdict). A count is near-
#               deterministic, so on most rows all three hold or none does.
#
# Cycles and nanoseconds are printed for every row beside the deciding figure, with their
# own per-pair ratio, and never decide: they move with the core clock.
#
# Cost. `PAIRS_DEFAULT` pairs of every family, each arm once per pair. The sweep's families
# total ~15 s per arm and the sibling binaries ~30 s, so 8 pairs are ~12 min of timed work.
PAIRS_DEFAULT = 8
# CPUs of `BENCH_CPU` the single-threaded steps shard across (#2467): see run_sharded.
SHARD_DEFAULT = 1
BOOT_N = 2000
BOOT_CONF = 0.95
# The instruction thresholds (#3559). INSTR_K multiplies a row's banked A/A spread; INSTR_FLOOR
# keeps a row whose two arms counted identically from failing on one stray instruction's worth
# of noise; INSTR_UNBANKED is a row the bank does not carry yet (a new gated row).
INSTR_NULL_FILE = HERE / "instr_null.json"
# Accepted instruction costs (#3559): a PR that adds instructions on purpose raises the row's pin
# in the same diff (tools/check_instr_pins.py refuses one moved without measured code); the pin
# multiplies that row's threshold until main carries the cost, then it is deleted.
INSTR_PINS_FILE = HERE / "instr_pins.json"
INSTR_K = 3.0
INSTR_FLOOR = 0.005
INSTR_UNBANKED = 0.02
INSTR_CAP = 0.02
# Gated rows whose banked instruction spread is past INSTR_CAP, reported and named on every
# run instead of judged. poolalloc-mt4's four workers contend for one pool lock, so how many
# times each retries varies from run to run: 7.0% between the arms of an A/A run, where every
# single-threaded row stays under 0.11%. Its timed rows are no steadier (p50 12.5%).
# A listed row is reported whether or not the bank carries it yet: poolalloc-mt2's spread was
# measured by the A/B bench (perf-local run 53159778853, 8 rounds, worst A/A pair) before any
# gate A/A run banked it, and an unbanked row would otherwise be judged at INSTR_UNBANKED.
INSTR_REPORT_ONLY = {
    "poolalloc-mt4/64/1/1": "lock contention: its retry count spreads 7.0% A/A, past the cap",
    "poolalloc-mt2/64/1/1": "lock contention: its retry count spreads 14.6% A/A, past the cap",
}
# EVERY COUNTED ROW IS ACCOUNTED FOR (#3674). A row the gate's binaries print a count for
# (RESULT_PMU) is one of: a gated key (POINTS, or an allocator-cliff row); a LADDER SIBLING,
# a row whose mode has a gated point at another size, fan-out or endpoint count, charted on
# the Performance page beside it; or a mode matched below, charted and not judged, with why.
# Anything else fails the gate by name (@ref unaccounted), so a new bench row is either gated
# or listed here in the PR that adds it; it is never skipped in silence, as `poolalloc-mt1`
# and `poolalloc-mt2` were until #3674. Matched with re.fullmatch against the mode. "No
# ruling gates it" is the status quo, not a ruling that it must stay ungated.
REPORT_ONLY_MODES = {
    r".+-batch": "the window-calibrated twin of a per-sample row; the same code, timed again",
    r"inproc-deliver": "the store-free counterpart of the gated inproc fan-out rows",
    r"eptype-lean(-cached)?": "the same code as the gated inproc and inproc-borrow 64/1/1 rows",
    r"acl-inherit-d4": "the one-thread twin of the gated acl-inherit-d4-mt4 row",
    r"inproc-mt[0-9]+": "the thread-count ladder of the gated inproc-mt4 row",
    r"acl-inherit-d4-mt[0-9]+": "the thread-count ladder of the gated acl-inherit-d4-mt4 row",
    r"poolalloc-mt[0-9]+": "the thread-count ladder past the gated poolalloc-mt1/2/4 rows",
    r"heapalloc-mt[0-9]+": "glibc malloc's contention baseline for the pool rows (ADR-0060 §2): "
                           "it prices the C library, not libtracer",
    r"fold-b[0-9]+": "the fold-width ladder of the gated fold-b4 row",
    r"dce-canary": "a proof that the timed work survives the optimizer (it exits 2), not a cost",
    r"topics-(bound|addr)": "the Zenoh topic-count chart's libtracer arm (#1809)",
    r"path-parse": "charted; no ruling gates it",
    r"inproc-pool(-borrow)?": "charted; no ruling gates it",
    r"lkv-alloc-pool": "charted; the pool/heap ratio it feeds is report-only",
    r"lkv-(alloc|store)-heap-aged": "the aged-heap variant of the gated lkv-*-heap rows (#1803)",
    r"stream-(spill|defer|w[0-9]+)": "charted (#1808); no ruling gates it",
    r"seam-.+": "the alloc-seam class selection and fallback rows (#1808), charted",
    r"fwd-demux-.+": "a variant of the gated fwd-demux rows (ACL, pair, rebuild, resolve), "
                     "charted; no ruling gates it",
    r"store-lat-(h-baseline|mid)-.+": "a store profile other than the gated NARROW and WIDE "
                                      "(#1869), charted",
}


def unaccounted(rows: list[tuple]) -> set[str]:
    """@brief The counted rows of one transcript (@ref parse_rows) that are neither gated, a
    ladder sibling of a gated row, INSTR_REPORT_ONLY nor matched by REPORT_ONLY_MODES."""
    gated = {f"{m}/{s}/{f}/{e}" for (_b, m, s, f, e) in POINTS}
    gated_modes = {m for (_b, m, _s, _f, _e) in POINTS} | set(CLIFF_MODES)
    out = set()
    for r in rows:
        if len(r) != 8:
            continue
        k = f"{r[1]}/{r[2]}/{r[3]}/{r[4]}"
        if (k in gated or k in INSTR_REPORT_ONLY or r[1] in gated_modes
                or any(re.fullmatch(p, r[1]) for p in REPORT_ONLY_MODES)):
            continue
        out.add(k)
    return out


def unaccounted_fail(k: str) -> str:
    """@brief The fail line for a counted row nothing accounts for (#3674)."""
    print(f"::error::perf gate: row {k} is counted but neither gated nor listed report-only")
    return (f"{k}: counted by the candidate but neither gated (POINTS) nor listed in "
            f"REPORT_ONLY_MODES; gate it or list it with why (#3674)")


# The legs the bank and the A/A table read, and their labels: instructions decide, the rest
# are reported.
AA_LEGS = (("instr", "instr:u"), ("cycles", "cycles:u"), ("p50_ns", "p50 ns"),
           ("mean_ns", "mean ns"))

# --- the layout readout: a TIME figure, reported, never deciding --------------------------
# `aa_null.json` is the last bank of the timed gate this file replaced (#1807, #2906): per
# row and timed leg, the robust spread of one source built at several function alignments.
# Nothing decides on it any more. `step_detect.py` and the release comparisons read it to
# say how much of a timed step code placement alone could explain (@ref layout_null).
NULL_FILE = HERE / "aa_null.json"
LEGS = ("p50_ns", "mean_ns", "deliv_s")
LAYOUT_K = 2.0
# The bound a layout readout is capped at: the old flat timed thresholds.
_FLAT = {"p50_ns": 1.15, "mean_ns": 1.12, "deliv_s": 0.88}


def load_null(path: pathlib.Path = NULL_FILE) -> dict[str, dict[str, float]]:
    """@brief The layout readout's per-row spreads, {key: {leg: spread}}; {} when absent."""
    try:
        return json.loads(path.read_text()).get("rows", {})
    except (OSError, ValueError):
        return {}


def layout_spread(k: str, leg: str, null: dict | None = None) -> float | None:
    """@brief Row @p k's banked layout spread on timed @p leg, or None when the bank lacks it."""
    s = ((load_null() if null is None else null).get(k) or {}).get(leg)
    return None if s is None else float(s)


def layout_null(k: str, leg: str, null: dict | None = None) -> float | None:
    """@brief The relative timed move a layout change alone explains on row @p k, @p leg
    (#2906): `LAYOUT_K` x the banked spread, capped at `_FLAT`. None when the bank lacks the
    row or banks a zero spread. It never gates."""
    s = layout_spread(k, leg, null)
    if s is None or s <= 0:
        return None
    flat = (1 / _FLAT[leg] - 1) if leg == "deliv_s" else (_FLAT[leg] - 1)
    return min(LAYOUT_K * s, flat)


def within_layout_null(ratio: float, bar: float | None) -> bool:
    """@brief Whether a ratio is inside a @ref layout_null @p bar, in either direction:
    max(r, 1/r) <= 1 + bar. False with no bar."""
    return bar is not None and ratio > 0 and max(ratio, 1 / ratio) <= 1 + bar


def load_instr_null(path: pathlib.Path = INSTR_NULL_FILE) -> dict[str, dict[str, float]]:
    """@brief The banked A/A spreads of instructions per operation, {key: {"instr": spread}};
    {} when the bank is absent."""
    try:
        return json.loads(path.read_text()).get("rows", {})
    except (OSError, ValueError):
        return {}


def load_instr_pins(path: pathlib.Path = INSTR_PINS_FILE) -> dict[str, dict]:
    """@brief {row: {"ratio", "reason"}} from @p path; {} when it is absent."""
    return json.loads(path.read_text()).get("rows", {}) if path.exists() else {}


def spendable_pins(cand: dict[str, dict], base: dict[str, dict]) -> dict[str, dict]:
    """@brief The pins this comparison may spend: a pin spends ONCE, against the baseline
    whose own instr_pins.json lacks it (the PR that adds the cost). A pin the baseline already
    carries is spent, so a second cost on the same row fails; a pin the candidate raised over
    the baseline's spends only the increase."""
    out = {}
    for k, v in cand.items():
        ratio = float(v["ratio"]) / float(base[k]["ratio"]) if k in base else float(v["ratio"])
        if ratio > 1.0:
            out[k] = dict(v, ratio=ratio)
    return out


# The candidate's pins until main() narrows them to the ones the baseline tree lacks.
INSTR_PINS: dict[str, dict] = load_instr_pins()


def pinned(k: str, factor: float, source: str) -> tuple[float, str]:
    """@brief Row @p k's threshold @p factor widened by its accepted-cost pin, if any."""
    pin = INSTR_PINS.get(k)
    if not pin:
        return factor, source
    return factor * float(pin["ratio"]), f"{source} + pin x{float(pin['ratio']):.3f} ({pin['reason']})"


def instr_factor(k: str, null: dict[str, dict[str, float]]) -> tuple[float | None, str]:
    """@brief Row @p k's instruction threshold as a ratio, and where it came from: `A/A` (the
    banked spread, INSTR_K x, floor INSTR_FLOOR), `unbanked` (INSTR_UNBANKED), or None and
    `unjudgeable` when the banked spread is past INSTR_CAP."""
    s = (null.get(k) or {}).get("instr")
    if s is None:
        return 1 + INSTR_UNBANKED, "unbanked"
    if float(s) > INSTR_CAP:
        return None, "unjudgeable"
    return 1 + max(INSTR_FLOOR, INSTR_K * float(s)), "A/A"


# Every timed run is a FRESH COPY of its arm's binary (#2215). A process's speed can depend
# on where its executable's pages sit in memory, and those pages stay where they are for
# as long as the file does, so one build file is one placement for every pair of a job.
# Measured on the bench host: eight byte-identical copies of main's bench_store_sweep read
# store-lat-narrow-net-fwd at 220-235 ns, except one copy at 265 ns in every run of it; and
# PRs whose binary was byte-identical to their baseline's (#2211) or whose hot path was
# (#2201) failed that row and inproc-target-handler 8/8 with disjoint ranges. With a copy
# per run, the pairs sample as many placements as they have runs, so one unlucky file moves
# one pair instead of all of them. The copies sit beside the binary (so a sibling lookup
# still resolves) and are removed when the step ends; a step's copies all live until then,
# so no two runs of one step can share a file's pages.
PAIR_COPY_DIR = ".pair-copies"
# The baseline arm is ONE binary run from as many copies as it has pairs, so its spread on
# a row is a placement A/A at no extra cost; a row past this is named under the samples.
PLACEMENT_NOTE = 1.10


def fresh_copy(src: pathlib.Path, n: int | str) -> pathlib.Path:
    """@brief A new file holding @p src's bytes (#2215), the job's @p n-th; @p src
    itself when it does not exist, so `run_step` still prints its build hint."""
    if not src.exists():
        return src
    d = src.parent / PAIR_COPY_DIR / str(n)  # its own directory: the name is unchanged
    dst = d / src.name
    for attempt in range(3):  # a sharded step on another CPU may rmdir the shared parent
        try:
            d.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
            return dst
        except FileNotFoundError:
            if attempt == 2:
                raise
    return dst


def placement_spread(base: dict[str, list[dict]]) -> list[tuple[str, float, float]]:
    """@brief The baseline arm's rows whose p50 spreads past @ref PLACEMENT_NOTE across its
    copies: (key, min, max). Every sample of that arm is the same bytes (#2215)."""
    out = []
    for k, vs in sorted(base.items()):
        p = [v["p50_ns"] for v in vs if v.get("p50_ns")]
        if len(p) > 1 and min(p) > 0 and max(p) / min(p) > PLACEMENT_NOTE:
            out.append((k, min(p), max(p)))
    return out


def pair_step(step: Step, arms: dict[str, tuple[int, dict[str, pathlib.Path]]],
              pairs: int, tag: int, sweep: bool = True) -> dict:
    """@brief Run @p step's ABBA pairs, both arms on @p step's own pin.

    Returns {"cand"|"base": {key: [per-pair metric dict, ...]}, "clean": clean pairs,
    "gated": whether either arm emitted a gated row}. @p tag names the step's copies, so
    no copy path repeats across the job, even when steps run at once on several CPUs.
    @p sweep (every serial step) removes the whole `.pair-copies` afterwards, as before
    sharding, which also clears copies a killed job left behind; a sharded step removes only
    its own runs' directories, since other CPUs' steps share that parent.
    """
    got_all: dict = {"cand": {}, "base": {}, "clean": 0, "gated": False, "unaccounted": set()}
    copied: set[pathlib.Path] = set()
    n = 0
    try:
        for i in range(max(1, pairs)):
            order = ["base", "cand"] if i % 2 == 0 else ["cand", "base"]
            got, ok = {}, True
            for arm in order:
                idx, bins = arms[arm]
                if idx in step.args and step.key in bins:
                    n += 1
                    exe = fresh_copy(bins[step.key], f"{tag}-{n}")
                    if exe != bins[step.key]:
                        copied.add(exe.parent)  # this run's own directory only: another
                        # step on another CPU may be using the same `.pair-copies`
                    rows, clean = run_step(exe, step, idx)
                    got[arm] = step_metrics(step.key, rows)
                    if arm == "cand":
                        got_all["unaccounted"] |= unaccounted(rows)
                    ok = ok and clean
                    got_all["gated"] = got_all["gated"] or bool(got[arm])
            if not ok:
                continue  # contended through every re-run: drop the pair, both arms
            got_all["clean"] += 1
            for arm, kv in got.items():
                for k, v in kv.items():
                    got_all[arm].setdefault(k, []).append(v)
    finally:
        if sweep:
            for d in {c.parent for c in copied}:
                shutil.rmtree(d, ignore_errors=True)
        for d in copied:
            shutil.rmtree(d, ignore_errors=True)
        for d in {c.parent for c in copied}:
            try:
                d.rmdir()  # the last step out removes `.pair-copies`; a busy one stays
            except OSError:
                pass
    return got_all


# --- SHARDING the single-threaded families across the bench CPUs (#2467) ---------------
# The single-threaded steps run AT ONCE, one per bench CPU: `SHARD_CPUS` worker processes,
# each owning one CPU of `BENCH_CPU`, take the next step off a shared queue and run ALL of its
# ABBA pairs on that CPU. Both arms of every pair, and every pair of a step, run on one core,
# so a core-to-core difference never enters a comparison; it only moves which core a family
# lands on. Nothing else runs in parallel: the MULTI families keep the whole `BENCH_CPU` set
# to themselves, after the sharded phase, and whole replicas or batches never overlap.
#
# Workers are processes, not threads: the condition check reads the bench process's own CPU
# time from RUSAGE_CHILDREN, which is per process, so two threads would bill each other's
# children as their own. Each worker's ledger, clock and allocator lines and exit errors go
# back to the parent with its step's samples. A step's CPU is foreign-time judged alone;
# the bench slice's pressure stays the scored source, and four single-threaded benches on
# four CPUs leave nothing runnable waiting.
#
# `BENCH_SHARD` sets how many CPUs of `BENCH_CPU` the phase uses (its first N; 1 = every
# single-threaded step on `CPU_SINGLE`, as before). Unpinned runs never shard.
def shard_cpus(cpus: tuple[int, ...] | None = CPUS,
               n: str | None = None) -> tuple[int, ...]:
    """@brief The CPUs the single-threaded steps are sharded across; () when not sharded."""
    n = os.environ.get("BENCH_SHARD", str(SHARD_DEFAULT)) if n is None else n
    k = int(n) if n.strip() else SHARD_DEFAULT
    return tuple(cpus[:k]) if cpus and k > 1 else ()


def _shard_worker(cpu: int, steps: list[Step], arms: dict, pairs: int, tasks, results) -> None:
    """@brief One shard: run each step index taken from @p tasks on @p cpu until None."""
    while (i := tasks.get()) is not None:
        LEDGER.entries.clear()
        del CLOCK_FLOORS[:], ALLOC_STATES[:], BENCH_ERRORS[:], TIMER_LINES[:]
        t0 = time.monotonic()
        try:
            r = pair_step(dataclasses.replace(steps[i], cpus=(cpu,)), arms, pairs, i,
                          sweep=False)
        except Exception as e:  # noqa: BLE001 - reported to the parent, which fails the run
            r = {"error": f"{steps[i].label} on CPU {cpu}: {e!r}"}
        r.update(i=i, cpu=cpu, wall=time.monotonic() - t0, ledger=list(LEDGER.entries),
                 clock=list(CLOCK_FLOORS), alloc=list(ALLOC_STATES), errors=list(BENCH_ERRORS),
                 timer=list(TIMER_LINES))
        sys.stdout.flush()
        results.put(r)


def run_sharded(steps: list[Step], arms: dict, pairs: int,
                cpus: tuple[int, ...]) -> dict[int, dict]:
    """@brief @ref pair_step for every step, one worker process per CPU of @p cpus; the
    results by step index, each worker's side records merged into this process's."""
    ctx = multiprocessing.get_context("fork")
    tasks, results = ctx.Queue(), ctx.Queue()
    for i in range(len(steps)):
        tasks.put(i)
    for _ in cpus:
        tasks.put(None)
    sys.stdout.flush()
    procs = [ctx.Process(target=_shard_worker, args=(c, steps, arms, pairs, tasks, results))
             for c in cpus]
    for pr in procs:
        pr.start()
    out: dict[int, dict] = {}
    try:
        while len(out) < len(steps):
            try:
                r = results.get(timeout=30)
            except queue.Empty:
                if any(pr.exitcode not in (None, 0) for pr in procs):
                    raise SystemExit("perf_gate: a shard worker died — no verdict")
                continue
            if "error" in r:
                raise SystemExit(f"perf_gate: {r['error']}")
            LEDGER.entries.extend(r["ledger"])
            CLOCK_FLOORS.extend(r["clock"])
            ALLOC_STATES.extend(r["alloc"])
            BENCH_ERRORS.extend(r["errors"])
            TIMER_LINES.extend(r["timer"])
            print(f"  [cpu {r['cpu']}] {steps[r['i']].label}: {r['clean']} clean pair(s), "
                  f"{r['wall']:.1f}s")
            out[r["i"]] = r
    finally:
        for pr in procs:
            pr.join(timeout=5)
            if pr.is_alive():
                pr.terminate()
    return out


def paired_samples(cand: dict[str, pathlib.Path], base: dict[str, pathlib.Path],
                   pairs: int, plan: list[Step] | None = None,
                   shard: tuple[int, ...] | None = None, phase: str | None = None) -> dict:
    """@brief Run candidate and baseline interleaved, family by family, ABBA.

    Returns {"cand"|"base": {key: [per-pair metric dict, …]}, "dropped": {family: n},
    "inconclusive": [reason, …]} with index `i` of both arms drawn from the SAME clean pair,
    so the lists can be compared element-wise. The single-threaded steps are sharded across
    @p shard (default @ref shard_cpus) when it names more than one CPU. @p phase narrows the
    default plan to one phase (@ref phase_plan).
    """
    out: dict = {"cand": {}, "base": {}, "dropped": {}, "inconclusive": [], "unaccounted": set()}
    plan = phase_plan(gate_plan(cand, base), phase) if plan is None else plan
    shard = shard_cpus() if shard is None else shard
    n_multi = sum(not s.score_pressure for s in plan)
    pin = ','.join(map(str, CPU_SINGLE)) if CPU_SINGLE else 'nothing (unpinned)'
    where = f"sharded across CPUs {','.join(map(str, shard))}" if shard else f"pinned to {pin}"
    print(f"  {len(plan)} steps ({n_multi} multi-threaded), {max(1, pairs)} ABBA pairs each; "
          f"single-threaded {where}")
    arms = {"cand": (0, cand), "base": (1, base)}
    # A step sharded is one pinned to CPU_SINGLE; the whole-sweep fallback and every MULTI
    # step keep their own set and run after the sharded phase, one at a time.
    sharded = [s for s in plan if shard and s.score_pressure and s.cpus == CPU_SINGLE]
    # Longest first, so no long step starts last and runs alone: the sibling binaries (each
    # a whole binary, `bench_forward_demux` the longest step of all) before the families.
    sharded.sort(key=lambda s: s.key == "main")
    results = run_sharded(sharded, arms, pairs, shard) if sharded else {}
    done = {id(s): results[i] for i, s in enumerate(sharded)}
    for tag, step in enumerate(plan):
        got = done.get(id(step)) or pair_step(step, arms, pairs, tag)
        for arm in ("cand", "base"):
            out[arm].update(got[arm])
        out["unaccounted"] |= got["unaccounted"]
        lost = max(1, pairs) - got["clean"]
        if lost:
            out["dropped"][step.label] = lost
            print(f"  {step.label}: {lost} of {max(1, pairs)} pair(s) dropped (contended)")
            if got["gated"] and lost > MAX_DROPPED_PAIRS:
                out["inconclusive"].append(
                    f"{step.label}: only {got['clean']}/{max(1, pairs)} pairs ran clean "
                    f"(more than {MAX_DROPPED_PAIRS} contended)")
    for k, lo, hi in placement_spread(out["base"]):
        print(f"  placement A/A: {k} p50 {lo:.1f}..{hi:.1f} ns (x{hi / lo:.3f}) across "
              f"the baseline's copies")
    return out


def bootstrap_ci(ratios: list[float], n_boot: int = BOOT_N, conf: float = BOOT_CONF,
                 seed: int = 1807) -> tuple[float, float]:
    """@brief Percentile bootstrap interval of the median of @p ratios (pairs resampled
    with replacement). Seeded, so one sample set always gets one verdict."""
    if len(ratios) < 2:
        return (ratios[0], ratios[0]) if ratios else (1.0, 1.0)
    rng = random.Random(seed)
    n = len(ratios)
    meds = sorted(statistics.median(rng.choices(ratios, k=n)) for _ in range(n_boot))
    tail = (1 - conf) / 2
    return meds[int(tail * n_boot)], meds[min(n_boot - 1, int((1 - tail) * n_boot))]


def paired_verdict(cand: list[float], base: list[float], factor: float) -> dict:
    """@brief Decide one row from its interleaved A/B pairs (higher is worse).

    Fails only when the median per-pair ratio cand/base is past @p factor (effect) AND its
    bootstrap interval excludes 1.0 (significant) AND the arms' second-best samples are past
    @p factor too (`fast_mode`, #2168). The ranges and the per-pair breach count are reported.
    """
    n = min(len(cand), len(base))
    cs, bs = cand[:n], base[:n]
    ratios = [c / b for c, b in zip(cs, bs)]
    r = statistics.median(ratios)
    lo, hi = bootstrap_ci(ratios)
    k = min(1, n - 1)  # the second-best sample; the only one when n is 1
    fast = sorted(cs)[k] / sorted(bs)[k]
    effect = r > factor
    significant = lo > 1.0
    return {"n": n, "cand_med": statistics.median(cs), "base_med": statistics.median(bs),
            "ratio": r, "ci": (lo, hi), "factor": factor, "cand_range": (min(cs), max(cs)),
            "base_range": (min(bs), max(bs)), "fast_mode": fast, "fast_mode_moved": fast > factor,
            "pairs_breached": sum(1 for x in ratios if x > factor),
            "effect": effect, "significant": significant,
            "fail": effect and significant and fast > factor}


def paired_report(v: dict, source: str) -> str:
    """@brief The deciding line of one row: medians, ranges, the median ratio with its
    interval, and the threshold with its source."""
    cr, br = v["cand_range"], v["base_range"]
    lo, hi = v["ci"]
    line = (f"      {'instr:u':<9} base {v['base_med']:>11,.3f} [{br[0]:,.3f}..{br[1]:,.3f}]  "
            f"cand {v['cand_med']:>11,.3f} [{cr[0]:,.3f}..{cr[1]:,.3f}]  "
            f"x{v['ratio']:.4f} CI [{lo:.4f}..{hi:.4f}] vs x{v['factor']:.4f} ({source})  DECIDES")
    if v["effect"]:
        line += (f"  | effect YES, pairs {v['pairs_breached']}/{v['n']}, CI "
                 f"{'excludes' if v['significant'] else 'includes'} 1, fast mode "
                 f"x{v['fast_mode']:.4f}" + ("" if v["fail"] else " -> not failed"))
    return line


def reported_line(k: str, leg: str, label: str, unit: str, cs: list[dict],
                  bs: list[dict]) -> str | None:
    """@brief One reported (never deciding) figure of a row: both medians and the median
    per-pair ratio. None when either arm does not measure it (0 = "not measured", #553)."""
    c = [float(x.get(leg) or 0) for x in cs]
    b = [float(x.get(leg) or 0) for x in bs]
    n = min(len(c), len(b))
    if n == 0 or min(c[:n]) <= 0 or min(b[:n]) <= 0:
        return None
    r = statistics.median(x / y for x, y in zip(c[:n], b[:n]))
    bar = layout_null(k, leg) if leg in LEGS else None
    return (f"      {label:<9} base {statistics.median(b):>11,.3f}{unit}  "
            f"cand {statistics.median(c):>11,.3f}{unit}  x{r:.4f}  reported"
            + (f" (layout ±{bar:.1%})" if bar is not None else ""))


# The rows @ref gate_paired failed on instructions this run, for `--regressions-out`.
REGRESSED: list[dict] = []


def instr_verdict(k: str, cs: list[dict], bs: list[dict],
                  null: dict) -> tuple[str, dict | None, str]:
    """@brief How row @p k can be judged on instructions: ("judge", verdict, source), or
    ("fail" | "inconclusive" | "skip", None, why).

    - the candidate printed no count for the row: a wiring FAIL (the row must say what it
      cost, #1847's rule for a missing figure);
    - either arm's counter could not be opened or read (`unavailable`): INCONCLUSIVE, never a
      fall-back to time;
    - INSTR_REPORT_ONLY lists the row: not gated, named with its measured spread;
    - the row's banked A/A spread is past INSTR_CAP: INCONCLUSIVE (UNJUDGEABLE);
    - the baseline printed no count, or counted a different span (a baseline that predates
      this row's counter): not gated, said so;
    - otherwise judged by @ref paired_verdict against @ref instr_factor.
    """
    cscope = {x.get("pmu") for x in cs}
    bscope = {x.get("pmu") for x in bs}
    if None in cscope:
        return "fail", None, (f"{k}: the candidate printed no instruction count (RESULT_PMU) "
                              f"for this gated row; every gated row must state what it cost")
    for arm, sc in (("candidate", cscope), ("baseline", bscope)):
        if "unavailable" in sc:
            return "inconclusive", None, (f"{k}: the {arm}'s instruction counter could not be "
                                          f"opened or read (no PMU, or perf_event_paranoid too "
                                          f"high); a count is the only thing this gate decides on")
    mode, size = k.split("/")[:2]
    if mode in CLIFF_MODES and int(size) > INSTR_LAST_CLASS:
        return "skip", None, "past the last size class the host's malloc serves it, two modes apart"
    if None in bscope:
        return "skip", None, "the baseline prints no instruction count for it (it predates #3559)"
    if cscope != bscope:
        return "skip", None, (f"the arms counted different spans (candidate "
                              f"{'/'.join(sorted(cscope))}, baseline {'/'.join(sorted(bscope))}): "
                              f"the baseline predates this row's counter")
    if k in INSTR_REPORT_ONLY:
        return "skip", None, f"reported only: {INSTR_REPORT_ONLY[k]} (cap {INSTR_CAP:.0%})"
    factor, source = instr_factor(k, null)
    if factor is None:
        spread = float(null[k]["instr"])
        return "inconclusive", None, (f"{k}: UNJUDGEABLE, its banked instruction A/A spread "
                                      f"{spread:.1%} is past the {INSTR_CAP:.0%} cap, so no "
                                      f"threshold can both hold its noise and catch a "
                                      f"regression; report it or gate it on another statistic")
    factor, source = pinned(k, factor, source)
    return "judge", paired_verdict([float(x["instr"]) for x in cs],
                                   [float(x["instr"]) for x in bs], factor), source


REPORTED = (("cycles", "cycles:u", ""), ("p50_ns", "p50", "ns"), ("mean_ns", "mean", "ns"),
            ("deliv_s", "deliv/s", ""))


def gated_keys(samples: dict) -> list[str]:
    """@brief Every key the gate judges: the POINTS, then every allocator-cliff row either
    arm emitted (#1806), by mode and size."""
    cliff = {k for arm in ("cand", "base") for k in samples[arm] if k.split("/")[0] in CLIFF_MODES}
    return ([f"{m}/{s}/{f}/{e}" for (_b, m, s, f, e) in POINTS]
            + sorted(cliff, key=lambda x: (x.split("/")[0], int(x.split("/")[1]))))


def gate_paired(cand: dict[str, pathlib.Path], base: dict[str, pathlib.Path],
                pairs: int, null: dict | None = None,
                samples: dict | None = None,
                present_only: bool = False) -> tuple[list[str], list[str]]:
    """@brief The interleaved per-PR gate, on instructions per operation. Prints every row's
    deciding and reported figures; returns (fails, inconclusive reasons). @p present_only
    (one phase judging its own part, #3712) passes over a key neither arm emitted: the other
    phase times it, and the merged verdict fails it if nobody did."""
    null = load_instr_null() if null is None else null
    samples = paired_samples(cand, base, pairs) if samples is None else samples
    fails: list[str] = []
    inconclusive = list(samples.get("inconclusive", []))
    print(f"Interleaved A/B perf gate on INSTRUCTIONS PER OPERATION ({pairs} ABBA pairs per "
          f"family; fail: median per-pair ratio past the row's A/A threshold, {INSTR_K:g}x its "
          f"banked spread, floor {INSTR_FLOOR:.1%}, {INSTR_UNBANKED:.0%} unbanked; "
          f"{len(null)} banked rows). cycles:u and ns are reported, never deciding:")
    if pairs < 3:
        print(f"  WARNING: {pairs} pair(s) — the bootstrap interval cannot discriminate "
              f"below 3. Treat a FAIL here as a prompt to re-run at the default.")
    judged = skipped = 0
    fails.extend(unaccounted_fail(k) for k in sorted(samples.get("unaccounted", ())))
    for k in gated_keys(samples):
        cs, bs = samples["cand"].get(k), samples["base"].get(k)
        if present_only and not cs and not bs:
            continue
        if not cs and (k not in MAY_BE_ABSENT or bs):
            print(f"  {k:<22} (absent from the candidate — FAIL, see below)")
            fails.append(missing_point(k))
            continue
        if not cs or not bs:
            print(f"  {k:<22} (absent from one arm — not gated)")
            skipped += 1
            continue
        what, v, why = instr_verdict(k, cs, bs, null)
        print(f"  {k}")
        if what == "fail":
            fails.append(why)
        elif what == "inconclusive":
            inconclusive.append(why)
        elif what == "skip":
            print(f"      instr:u   not gated: {why}")
            skipped += 1
        else:
            judged += 1
            print(paired_report(v, why))
            if k in INSTR_PINS and v["ratio"] <= v["factor"] / float(INSTR_PINS[k]["ratio"]):
                print(f"      instr:u   pin UNSPENT: the baseline already carries this cost; "
                      f"delete {k!r} from instr_pins.json")
            if v["fail"]:
                lo, hi = v["ci"]
                REGRESSED.append({"row": k, "cand": v["cand_med"], "base": v["base_med"],
                                  "ratio": v["ratio"], "ci": [lo, hi], "factor": v["factor"],
                                  "source": why})
                fails.append(f"{k} instructions per op: {v['cand_med']:,.3f} vs base "
                             f"{v['base_med']:,.3f} (median pair ratio x{v['ratio']:.4f}, "
                             f"{BOOT_CONF:.0%} CI [{lo:.4f}..{hi:.4f}], threshold "
                             f"x{v['factor']:.4f} {why})")
        for leg, label, unit in REPORTED:
            line = reported_line(k, leg, label, unit, cs, bs)
            if line:
                print(line)
    print(f"  {judged} row(s) judged on instructions, {skipped} not gated (named above)")
    return fails, inconclusive


# --- THE ALLOCATOR-CLIFF FAMILY (#1806) ---------------------------------------------
# `bench_libtracer`'s `cliff-heap` and `cliff-pool` families run one alloc/free of a segment at
# every size of the cliff ladder: 960..1096 B in steps of 8 plus 985 B, and 2^k, 2^k ± the 48 B
# segment header up to 64 KiB. Each is a batch row, and each size is judged on its own against
# main on instructions per operation like a POINT (@ref gate_paired). The exact half is the
# segment-draw ratchet below (`segdraw_gate`): it counts what the heap backend asks for at
# every ladder size.
CLIFF_MODES = ("cliff-alloc-heap", "cliff-alloc-pool")


def cliff_rows(rows: list[tuple]) -> dict[str, dict]:
    """@brief The cliff family's rows of one run, keyed `mode/size/1/1`, medianed like a
    POINT (@ref metric)."""
    keys = sorted({(r[0], r[1], r[2], r[3]) for r in rows if len(r) == 7 and r[0] in CLIFF_MODES})
    out = {}
    for (m, s, f, e) in keys:
        v = metric(rows, m, s, f, e)
        if v:
            out[f"{m}/{s}/{f}/{e}"] = v
    return out


# --- THE SEGMENT-DRAW RATCHET (#1806): the cliff family's exact half ------------------
# `bench_forward_heap` counts what ONE heap-backend segment asks the host allocator for, at
# every cliff-ladder size: `RESULT segdraw S=<size> draws=<n> bytes=<total> max_block=<max>`.
# It is `cpp/core/tests/mem_heap_request_size_test.cpp`'s measurement, promoted to a gate. Two
# rules, both exact (a count, not a clock):
#
#   ceiling — no draw is bigger than glibc's per-thread-cache ceiling (SEGDRAW_CEILING) unless
#             the payload alone is. This needs no baseline: it is the invariant #1768
#             restored, and reverting #1768's split breaks it at 985 B (one 1033 B block);
#   ratchet — against main, at every size, `draws`, `bytes` and `max_block` may not grow.
#             A change that means to draw differently shows up here and is waived on purpose.
SEGDRAW_CEILING = 1032
_SEGDRAW_RE = re.compile(r"^RESULT segdraw S=(\d+) draws=(\d+) bytes=(\d+) max_block=(\d+)")
_FWD_OUT: dict[str, str] = {}


def fwd_output(bench_fwd: pathlib.Path) -> str:
    """@brief `bench_forward_heap`'s stdout, run once per binary per gate (deterministic)."""
    key = str(bench_fwd)
    if key not in _FWD_OUT:
        _FWD_OUT[key] = subprocess.run([key], capture_output=True, text=True,
                                       timeout=180).stdout
    return _FWD_OUT[key]


def segdraw_parse(out: str) -> dict[int, dict[str, int]]:
    """@brief The segment-draw rows of one `bench_forward_heap` run: {size: counts}."""
    got = {}
    for line in out.splitlines():
        m = _SEGDRAW_RE.match(line)
        if m:
            got[int(m.group(1))] = {"draws": int(m.group(2)), "bytes": int(m.group(3)),
                                    "max_block": int(m.group(4))}
    return got


def segdraw_probe(bench_fwd: pathlib.Path) -> dict[int, dict[str, int]]:
    """@brief The segment-draw rows of @p bench_fwd; empty when it cannot be run, which
    @ref segdraw_gate reports as "not gated" rather than passing in silence."""
    try:
        return segdraw_parse(fwd_output(bench_fwd))
    except (OSError, subprocess.TimeoutExpired):
        return {}


def segdraw_gate(cur: dict[int, dict[str, int]],
                 base: dict[int, dict[str, int]] | None) -> list[str]:
    """@brief The ceiling rule on the candidate, and the exact ratchet against main."""
    fails: list[str] = []
    if not cur:
        print("  segment-draw ratchet: the candidate emitted no segdraw rows — not gated")
        return fails
    changed = 0
    for size in sorted(cur):
        c = cur[size]
        if size <= SEGDRAW_CEILING < c["max_block"]:
            fails.append(f"segdraw S={size}: one draw of {c['max_block']} B is past the "
                         f"{SEGDRAW_CEILING} B fast-path ceiling though the payload fits it "
                         f"(the #1768 layout split is gone)")
        b = (base or {}).get(size)
        if b is None:
            continue
        grew = [f"{f} {b[f]} -> {c[f]}" for f in ("draws", "bytes", "max_block") if c[f] > b[f]]
        if grew:
            fails.append(f"segdraw S={size}: {', '.join(grew)} (exact ratchet vs main)")
        changed += c != b
    print(f"  segment-draw ratchet: {len(cur)} sizes, {changed} differ from main, "
          f"{len(fails)} fail")
    return fails


# --- THE INSTRUCTION RATCHET (#2030): the allocator's exact counts -------------------------
# `bench_forward_heap` counts the user-mode instructions of one heap-backend alloc/free pair
# at every cliff-ladder size (and 64 B / 1 KiB): `RESULT instr S=<size> x100=<n>`, and of one
# copy-store (`RESULT instr-store B=<heap|pool> S=<size> x100=<n>`, #2039), the figure x100 so
# a fraction survives. Nine builds of one source (default link order and eight shuffled ones)
# read the same count at every size, so these are probed once per arm and ratcheted against
# main directly. Fail: more than INSTR_REGRESS over main AND more than INSTR_TICK instructions
# over (a ~100-instruction pair, so 10% more instructions is ten and fails; one stray
# instruction does not). A host with no counter prints `INSTR-UNAVAILABLE` and no rows: the
# verdict is then INCONCLUSIVE (#3559), never a pass.
INSTR_REGRESS = 1.02
INSTR_TICK = 2.0
_INSTR_RE = re.compile(r"^RESULT instr S=(\d+) x100=(\d+)")
_INSTR_STORE_RE = re.compile(r"^RESULT instr-store B=(\w+) S=(\d+) x100=(\d+)")
# A cliff size past the heap backend's last size class (64 KiB + the segment header) is served
# by the host's malloc itself, whose state flips a process between two modes (65584 B counts
# 475 or 660 instructions, one binary, one source). That count is not the library's, so the
# paired gate reports those cliff rows and does not judge them.
INSTR_LAST_CLASS = 65536
# Counters that could not be read anywhere in this run (#3559): each makes the verdict
# INCONCLUSIVE.
COUNTER_UNAVAILABLE: list[str] = []


def instr_parse(out: str) -> dict:
    """@brief The instruction rows of one `bench_forward_heap` run: {size: instructions x100}
    for the alloc/free pair and {"store-<heap|pool>/<size>": instructions x100} for the
    copy-store (#2039)."""
    got: dict = {}
    for line in out.splitlines():
        m = _INSTR_RE.match(line)
        if m:
            got[int(m.group(1))] = int(m.group(2))
        m = _INSTR_STORE_RE.match(line)
        if m:
            got[f"store-{m.group(1)}/{m.group(2)}"] = int(m.group(3))
    return got


def instr_probe(bench_fwd: pathlib.Path) -> dict:
    """@brief The instruction rows of @p bench_fwd; empty when it cannot be run or the host has
    no counter, which @ref instr_gate makes INCONCLUSIVE."""
    try:
        return instr_parse(fwd_output(bench_fwd))
    except (OSError, subprocess.TimeoutExpired):
        return {}


def _instr_label(key) -> str:
    """@brief `S=64` for an alloc/free size, `store-heap/64` for a copy-store row."""
    return f"S={key}" if isinstance(key, int) else str(key)


def _instr_unit(key) -> str:
    return "alloc/free pair" if isinstance(key, int) else "copy-store"


def instr_gate(cur: dict, base: dict | None) -> list[str]:
    """@brief Instructions per alloc/free pair (and per copy-store, #2039) may not grow against
    main at any size.

    A size main counts and the candidate does not is a FAIL (#1847's rule); no rows on either
    arm means no counter, which is INCONCLUSIVE (@ref COUNTER_UNAVAILABLE)."""
    fails: list[str] = []
    base = base or {}
    if not cur and not base:
        COUNTER_UNAVAILABLE.append("instruction ratchet (#2030): bench_forward_heap counted no "
                                   "instructions on either arm (no counter on this host)")
        print("  instruction ratchet (#2030): no instruction rows on either arm — INCONCLUSIVE")
        return fails
    for size in sorted(base, key=str):
        if size not in cur:
            fails.append(f"instr {_instr_label(size)}: main counts this size and the candidate "
                         f"does not (a missing key is never 'not gated', #1847)")
    if not base:
        print(f"  instruction ratchet (#2030): main has no instruction rows, "
              f"{len(cur)} sizes counted on the candidate, nothing to ratchet against")
        return fails
    worst = 0.0
    for size in sorted(cur, key=str):
        b = base.get(size)
        if b is None:
            continue
        c = cur[size]
        worst = max(worst, c / b if b else 1.0)
        limit, _ = pinned(f"instr {_instr_label(size)}", INSTR_REGRESS, "")
        if c > b * limit and (c - b) / 100 > INSTR_TICK:
            REGRESSED.append({"row": f"instr {_instr_label(size)}", "cand": c / 100,
                              "base": b / 100, "ratio": c / b, "ci": None,
                              "factor": limit, "source": "ratchet vs main"})
            fails.append(f"instr {_instr_label(size)}: {b / 100:g} -> {c / 100:g} instructions per "
                         f"{_instr_unit(size)} (x{c / b:.3f}; ratchet vs main, over "
                         f"x{INSTR_REGRESS} and {INSTR_TICK:g})")
    print(f"  instruction ratchet (#2030): {len(cur)} sizes, worst x{worst:.3f} of main, "
          f"{len(fails)} fail")
    return fails


# --- THE #1808 EXACT ROWS: RAM probes, blocks per write, STREAM stripe sections -------------
# `bench_forward_heap` prints three more kinds of exact row (cpp/bench/exact_rows.hpp), every
# per-unit figure multiplied by 1000 so a fraction survives:
#
#   RESULT ramprobe <what> blocks_x1000= bytes_x1000= n=        RAM per edge / link / value
#   RESULT writeblocks <input> S=<size> seam_x1000= seam_bytes_x1000= heap_x1000= n=
#   RESULT streamlock <case> sections_x1000= [heap_x1000=] delivered_x1000= n=
#   RESULT seamclass S=<size> blocks_x1000= req_bytes_x1000= class_bytes_x1000= oversize_x1000= n=
#
# `seamclass` (#1908) is the size classes one write selects on the host slab pool's table,
# segment and record together, at each payload-ladder size.
#
# Rules, all counts and none timed:
#   ratchet   — against main, a block, section or class-byte count may not grow at all, and a ramprobe's
#               live bytes may not grow past MEM_REGRESS and by more than one byte per unit
#               (the per-vertex rule; bytes are host-allocator dependent, blocks are not);
#   presence  — a key main emits that the candidate does not is a FAIL, never "not gated"
#               (#1847's rule, for these rows);
#   invariant — #1713's claims, needing no baseline: the steady STREAM write (`w1`), the
#               spilling write (`spill`) and two or four concurrent writers (`w2`, `w4`) take
#               exactly ONE stripe-lock section per write; `w1` takes nothing from the global
#               heap; and a write whose spill is refused (`defer`) delivers nothing until the
#               next one. And #1777's, widened by #1990: every ladder write up to and
#               including the 64 KiB payload (SEAMCLASS_LAST) is served by classes, with no
#               oversize block.
#
# EDITORS: RAM_POINTS is the list docs/methodology.md names as the gated RAM probes.
RAM_POINTS = ["edge_callback", "edge_wire", "link", "vertex_value_1k"]
_EXACT_RES = (
    ("ramprobe", re.compile(r"^RESULT ramprobe (\w+) blocks_x1000=(?P<blocks_x1000>\d+) "
                            r"bytes_x1000=(?P<bytes_x1000>\d+)")),
    ("writeblocks", re.compile(r"^RESULT writeblocks (\w+ S=\d+) seam_x1000=(?P<seam_x1000>\d+) "
                               r"seam_bytes_x1000=(?P<seam_bytes_x1000>\d+) "
                               r"heap_x1000=(?P<heap_x1000>\d+)")),
    ("streamlock", re.compile(r"^RESULT streamlock (\w+) sections_x1000=(?P<sections_x1000>\d+)"
                              r"(?: heap_x1000=(?P<heap_x1000>\d+))? "
                              r"delivered_x1000=(?P<delivered_x1000>\d+)")),
    ("seamclass", re.compile(r"^RESULT seamclass (S=\d+) blocks_x1000=(?P<blocks_x1000>\d+) "
                             r"req_bytes_x1000=(?P<req_bytes_x1000>\d+) "
                             r"class_bytes_x1000=(?P<class_bytes_x1000>\d+) "
                             r"oversize_x1000=(?P<oversize_x1000>\d+)")),
)
# Fields that may not grow against main at all. `delivered_x1000` is not one: more delivered
# is not a regression, and the `defer` invariant below pins the one case where it must be 0.
_EXACT_RATCHET = ("blocks_x1000", "seam_x1000", "seam_bytes_x1000", "heap_x1000",
                  "sections_x1000", "req_bytes_x1000", "class_bytes_x1000", "oversize_x1000")
ONE_SECTION_CASES = ("w1", "spill", "w2", "w4")
# The largest ladder payload the host table (`config_t::kSizeClasses`) classes, segment header
# and all: its last row is 64 KiB plus that header (#1990), so no ladder write falls back.
SEAMCLASS_LAST = 65536


def exact_parse(out: str) -> dict[str, dict[str, int]]:
    """@brief The #1808 exact rows of one `bench_forward_heap` run, keyed `<kind>:<what>`."""
    got: dict[str, dict[str, int]] = {}
    for line in out.splitlines():
        for kind, rx in _EXACT_RES:
            m = rx.match(line)
            if m:
                got[f"{kind}:{m.group(1)}"] = {k: int(v) for k, v in m.groupdict().items()
                                               if v is not None}
    return got


def exact_probe(bench_fwd: pathlib.Path) -> dict[str, dict[str, int]]:
    """@brief The #1808 exact rows of @p bench_fwd; empty when it cannot be run."""
    try:
        return exact_parse(fwd_output(bench_fwd))
    except (OSError, subprocess.TimeoutExpired):
        return {}


def exact_invariants(cur: dict[str, dict[str, int]]) -> list[str]:
    """@brief #1713's STREAM claims and #1777's classed-write claim on the candidate alone
    (see the block comment above)."""
    fails = []
    if any(k.startswith("ramprobe:") for k in cur):
        fails += [f"ramprobe:{p} is a gated RAM probe and the candidate did not emit it"
                  for p in RAM_POINTS if f"ramprobe:{p}" not in cur]
    for case in ONE_SECTION_CASES:
        row = cur.get(f"streamlock:{case}")
        if row is not None and row["sections_x1000"] != 1000:
            fails.append(f"streamlock {case}: {row['sections_x1000'] / 1000:g} stripe-lock "
                         f"sections per STREAM write, not exactly one (#1713)")
    w1 = cur.get("streamlock:w1")
    if w1 is not None and w1.get("heap_x1000", 0) != 0:
        fails.append(f"streamlock w1: {w1['heap_x1000'] / 1000:g} global-heap blocks per "
                     f"steady-state STREAM write, not zero (#1713)")
    defer = cur.get("streamlock:defer")
    if defer is not None and defer["delivered_x1000"] != 0:
        fails.append("streamlock defer: a write whose spill was refused delivered part of its "
                     "window instead of deferring it (#477, #1713)")
    for key, row in sorted(cur.items()):
        if not key.startswith("seamclass:S="):
            continue
        size = int(key.removeprefix("seamclass:S="))
        if size <= SEAMCLASS_LAST and row["oversize_x1000"] != 0:
            fails.append(f"seamclass S={size}: {row['oversize_x1000'] / 1000:g} oversize blocks "
                         f"per write; up to a 64 KiB payload every block is classed "
                         f"(#1777, #1990)")
    return fails


def exact_gate(cur: dict[str, dict[str, int]],
               base: dict[str, dict[str, int]] | None) -> list[str]:
    """@brief Ratchet, presence and invariant rules for the #1808 and #1908 exact rows."""
    fails = exact_invariants(cur)
    for key, b in sorted((base or {}).items()):
        c = cur.get(key)
        if c is None:
            fails.append(f"{key}: main emits this exact row and the candidate does not "
                         f"(a missing key is never 'not gated', #1847)")
            continue
        grew = [f"{f} {b[f] / 1000:g} -> {c[f] / 1000:g}" for f in _EXACT_RATCHET
                if f in b and f in c and c[f] > b[f]]
        if grew:
            fails.append(f"{key}: {', '.join(grew)} per unit (exact ratchet vs main)")
        if "bytes_x1000" in b and "bytes_x1000" in c:
            over = c["bytes_x1000"] - b["bytes_x1000"]
            if c["bytes_x1000"] > b["bytes_x1000"] * MEM_REGRESS and over > MEM_TICK_B * 1000:
                fails.append(f"{key}: live bytes {b['bytes_x1000'] / 1000:g} -> "
                             f"{c['bytes_x1000'] / 1000:g} per unit (+{over / 1000:g} B)")
    if cur or base:
        print(f"  exact rows (#1808): {len(cur)} in the candidate, {len(base or {})} on main, "
              f"{len(fails)} fail")
    return fails


def mem_probe(bench_fwd: pathlib.Path) -> dict[str, dict]:
    """Live usable-size bytes AND heap-block count per vertex from the counting-allocator
    probes — one run (deterministic). Returns {"mem:<what>": {"bytes": N, "allocs": M}};
    empty when the binary is absent or emits no probe rows, so memory gating degrades to
    a note, never a crash."""
    if not bench_fwd.exists():
        return {}
    out = fwd_output(bench_fwd)
    got: dict[str, dict] = {}
    for line in out.splitlines():
        m = _MEM_RE.match(line)
        if m and m.group(1) in MEM_POINTS:
            got[f"mem:{m.group(1)}"] = {"bytes": int(m.group(3)), "allocs": int(m.group(2))}
    return got


def mem_gate(cur: dict, base: dict | None) -> list[str]:
    """@brief The exact per-vertex memory ratchet — bytes with a tolerance, heap-block
    count with none. Deterministic (a counting allocator, not a clock), so it is probed
    once per binary and never interleaved."""
    fails: list[str] = []
    for k, v in cur.items():
        if not k.startswith("mem:") or "bytes" not in v:
            continue
        line = f"  {k:<22} live={v['bytes']:>6} B/vertex  blocks={v['allocs']:>2}"
        if k in MEM_ZERO_POINTS and (v["bytes"] or v["allocs"]):
            fails.append(f"{k} must read zero: {v['allocs']} heap blocks, {v['bytes']}B per "
                         f"vertex escape the injected source (#1991)")
        b = base.get(k) if base else None
        charge, why = MEM_CHARGED.get(k, (0, ""))
        # A 0 B base is a real base (reg_escape's target IS zero), so test for the key,
        # not for truthiness.
        if b is not None and "bytes" in b:
            grew = v["bytes"] - b["bytes"]
            # The charge is subtracted from the GROWTH, never from the measurement: the
            # printed live figure stays the real one, and only the amount a ratified
            # clause paid for is excused.
            over = grew - charge
            if v["bytes"] - charge > b["bytes"] * MEM_REGRESS and over > MEM_TICK_B:
                # Growth from zero has no percentage; name it instead of dividing by 0.
                pct = (f"+{(v['bytes'] / b['bytes'] - 1) * 100:.1f}%" if b["bytes"]
                       else "from 0 B")
                fails.append(f"{k} memory pullback: {v['bytes']}B vs base {b['bytes']}B "
                             f"({pct})"
                             + (f"; {charge}B of that is charged to {why}, "
                                f"the other {over}B is not" if charge else ""))
            if charge:
                # Said out loud on every run, spent or not: an allowance nobody can see in
                # the log is a moved gate.
                state = f"charged {min(max(grew, 0), charge)}/{charge}B" if grew > 0 \
                    else f"charge {charge}B UNSPENT (step already on main — delete the entry)"
                print(f"  {'':<22} {state} — {why}")
            line += f"   (base {b['bytes']}B"
            # Block COUNT ratchets exactly — no tolerance, no tick guard. It is a
            # count of operator-new calls, identical on every host, so any increase
            # is the code allocating more per vertex. Guarded on presence so a
            # baseline binary that predates the key degrades to bytes-only gating
            # rather than crashing.
            if "allocs" in b:
                if v["allocs"] > b["allocs"]:
                    fails.append(f"{k} allocation pullback: {v['allocs']} heap blocks per "
                                 f"vertex vs base {b['allocs']} (+{v['allocs'] - b['allocs']})")
                line += f", {b['allocs']} blocks"
            line += ")"
        print(line)
    return fails


def _mem_arm(label: str, p: pathlib.Path | None, flag: str) -> str:
    """@brief One arm's supply state, worded for a human reading CI output."""
    if p is None:
        return f"{label}: not supplied ({flag})"
    return f"{label}: {'present' if p.exists() else 'MISSING'} at {p}"


def mem_ratchet(bench_fwd: pathlib.Path | None, base_fwd: pathlib.Path | None) -> list[str]:
    """@brief Decide whether the paired per-vertex memory ratchet runs, skips, or fails.

    `mem_probe` returns `{}` for an absent binary and `mem_gate` iterates the candidate
    dict, so an absent CANDIDATE used to print nothing and pass — a skipped gate that is
    indistinguishable from a gate that passed, which is exactly the blind spot this file
    warns about two lines below (#792, same class as #464). The rule now:

      * both arms present  -> probe both and ratchet (unchanged behaviour);
      * NEITHER arm present -> print an explicit SKIP and pass. There is nothing to
        compare and no claim is being hidden, but it is said out loud;
      * exactly ONE arm present -> FAIL. An asymmetric supply is a wiring error: one side
        of a same-runner comparison was built and handed over and the other was not, so
        whatever the present arm measures cannot be ratcheted against anything. Failing
        here is what keeps a dropped `--baseline-bench-fwd` (or an unbuilt
        `bench_forward_heap` target) from reading as a clean gate.
    """
    cand_ok = bench_fwd is not None and bench_fwd.exists()
    base_ok = base_fwd is not None and base_fwd.exists()
    cand = _mem_arm("candidate", bench_fwd, "--bench-fwd")
    base = _mem_arm("baseline", base_fwd, "--baseline-bench-fwd")
    if cand_ok and base_ok:
        return (mem_gate(mem_probe(bench_fwd), mem_probe(base_fwd))
                + segdraw_gate(segdraw_probe(bench_fwd), segdraw_probe(base_fwd))
                + instr_gate(instr_probe(bench_fwd), instr_probe(base_fwd))
                + exact_gate(exact_probe(bench_fwd), exact_probe(base_fwd)))
    if not cand_ok and not base_ok:
        # Say so. A skipped gate that prints nothing is indistinguishable from a
        # gate that passed, which is how a guard becomes a blind spot.
        print(f"  SKIP: the per-vertex memory ratchet is NOT run — neither arm supplied a "
              f"bench_forward_heap ({cand}; {base}). Build the `bench_forward_heap` target "
              f"on both arms and pass --baseline-bench-fwd to gate memory.")
        return []
    missing, present = (cand, base) if base_ok else (base, cand)
    return [f"memory ratchet wiring error: bench_forward_heap was supplied for one arm but "
            f"not the other, so the per-vertex memory points cannot be ratcheted — "
            f"{present}, but {missing}. This is not a skip: an asymmetric supply hides the "
            f"gate rather than running it (#792)."]


def enforces(tier: str, sample_note: str | None = None) -> tuple[bool, str]:
    """@brief May THIS run's fails stop the job, and if not, what is the reason?

    Two things can take the teeth out of a comparison, and they are different claims:

      * the caller's tier is `advisory` — this runner is not one whose noise floor the
        blocking bar was calibrated against, so its verdict is reported, not enforced;
      * the SAMPLE is flagged. `host_guard.py` brackets the measured run with an A/A
        null pair and flags the sample when the machine moved underneath it. Such a
        sample is FLAGGED, never deleted — and the rule that makes flagging worth
        anything is that a gating consumer stops believing it. A contaminated sample
        that could still fail a PR would be the guard measuring the host and then
        billing the code for it.

    Returns (enforced, reason). `reason` is empty when the run enforces.
    """
    if tier != "blocking":
        return False, "this caller's tier is advisory — reported, not enforced"
    if is_contaminated(sample_note):
        return False, (f"the sample is FLAGGED contaminated ({sample_note}) — the "
                       f"blocking tier does not render a verdict on a sample taken "
                       f"while the machine was moving")
    return True, ""


def render_verdict(fails: list[str], warns: list[str], tier: str,
                   sample_note: str | None = None,
                   conditions: bc.Ledger | None = None,
                   bench_errors: list[str] | None = None,
                   inconclusive: list[str] | None = None) -> int:
    """@brief Print the verdict under its tier and return the process exit code.

    Same numbers, same lines, same markers in both tiers — `!` for a breached ratchet,
    `~` for the pre-existing soft-warn list (#792/#464), which is a DIFFERENT mechanism
    and is untouched by the tier: it is a comparison the gate declines to call a
    failure at all, in any tier, and it prints under its own marker either way.

    The only thing the tier changes is the verdict line and the exit code, and an
    unenforced breach is never quiet: it names itself in the verdict line AND raises a
    `::warning::` annotation, because a downgraded failure that printed nothing would
    be indistinguishable from a point that never regressed.

    INCONCLUSIVE (#1676) comes first and overrides both: when @p conditions says a timed
    execution stayed contended through every re-run, the comparison was made on a
    machine that was not ours, so neither PASS nor FAIL is true. The numbers still print
    (under `?`, never `!`); the blocking tier exits `EXIT_INCONCLUSIVE` so the job is
    re-run rather than merged on an unverified green, and the advisory tier exits 0.

    @p bench_errors (#1847) makes the verdict INCONCLUSIVE the same way: a bench process
    that exited non-zero left a partial transcript, so the comparison is not complete.

    @p inconclusive (#1807) is the paired gate's per-family form of the same rule: each entry
    names a family that emits a gated row and lost more than `MAX_DROPPED_PAIRS` pairs to
    contention. A family that lost fewer was judged on its clean pairs and is not listed.
    """
    contended = conditions is not None and not conditions.clean
    if contended or bench_errors or inconclusive:
        mark = "::error::" if tier == "blocking" else "::warning::"
        if contended:
            kept = conditions.kept()
            bad = sum(not c.clean for c in kept)
            print(f"PERF: INCONCLUSIVE  [tier={tier}] — {bad} of {len(kept)} timed "
                  f"execution(s) ran on a contended bench CPU through every re-run; this is "
                  f"not a verdict on the code. Re-run the job.")
            print(f"{mark}perf gate INCONCLUSIVE — {conditions.note()}; "
                  f"re-run on a quiet runner (a PASS or FAIL needs clean conditions)")
        if inconclusive:
            print(f"PERF: INCONCLUSIVE  [tier={tier}] — {len(inconclusive)} gated row(s) or "
                  f"family(ies) could not be judged (too many pairs lost to a contended bench "
                  f"CPU, or no instruction counter); this is not a verdict on the code.")
            print(f"{mark}perf gate INCONCLUSIVE — {inconclusive[0]}"
                  + (f" +{len(inconclusive) - 1} more" if len(inconclusive) > 1 else "")
                  + "; re-run on a quiet runner with the PMU counters")
            for x in inconclusive:
                print("  ? " + x)
        if bench_errors:
            print(f"PERF: INCONCLUSIVE  [tier={tier}] — {len(bench_errors)} bench "
                  f"execution(s) exited non-zero; the comparison is incomplete, not passed.")
            print(f"{mark}perf gate INCONCLUSIVE — {bench_errors[0]}"
                  + (f" +{len(bench_errors) - 1} more" if len(bench_errors) > 1 else "")
                  + "; fix the bench, then re-run")
            for x in bench_errors:
                print("  ? " + x)
        why = "not judged" if contended or inconclusive else "a bench exited non-zero"
        for x in fails:
            print("  ? " + x + f"  (unverified — {why})")
        for x in warns:
            print("  ~ " + x)
        return EXIT_INCONCLUSIVE if tier == "blocking" else 0
    enforced, why = enforces(tier, sample_note)
    if not fails:
        print(f"PERF: PASS  [tier={tier}]")
    elif enforced:
        print("PERF: FAIL  [tier=blocking — this comparison stops the job]")
    else:
        print(f"PERF: FAIL (ADVISORY — {why}; this job is NOT failed) [tier={tier}]")
        print(f"::warning::perf gate: {len(fails)} comparison(s) past the ratchet, "
              f"reported but not failing this job — {why}")
    for x in fails:
        print("  ! " + x)
    # Warnings print AFTER the verdict and under their own marker, never merged into
    # the fail list. A downgraded failure that printed nothing would be indistinguishable
    # from a point that never regressed, which is how a guard turns into a blind spot.
    for x in warns:
        print("  ~ " + x)
    return 1 if (fails and enforced) else 0


def _tier(args: list[str]) -> str:
    """@brief The declared tier, or `DEFAULT_TIER`. An unknown tier REFUSES to run.

    Exit 2 (a wiring error), not a silent fall-back to either tier: falling back to
    blocking would fail a job on a typo, and falling back to advisory would turn one
    into a gate that measures and never enforces.
    """
    if "--tier" not in args:
        return DEFAULT_TIER
    tier = args[args.index("--tier") + 1]
    if tier not in TIERS:
        print(f"perf_gate: unknown --tier {tier!r}; expected one of {', '.join(TIERS)}",
              file=sys.stderr)
        sys.exit(2)
    return tier


def _opt(args: list[str], name: str, default: pathlib.Path | None) -> pathlib.Path | None:
    """@brief Resolve an optional path-valued flag."""
    return pathlib.Path(args[args.index(name) + 1]).resolve() if name in args else default


def _siblings(bench: pathlib.Path) -> dict[str, pathlib.Path]:
    """@brief The gated binaries in @p bench's build directory, keyed as POINTS names them.

    A binary that is absent is OMITTED rather than defaulted, so its points are never
    compared against a stale build: absent from the baseline they are "not gated" (a point
    the baseline predates), absent from the candidate they FAIL (#1847).
    """
    out = {}
    for key, name in BENCH_BY_KEY.items():
        path = bench if name == bench.name else bench.parent / name
        if path.exists():
            out[key] = path
    return out


def bank_null(args: list[str]) -> int:
    """@brief `perf_gate.py bank-null`: an A/A run's per-row spreads, banked.

    Reads one or more `--samples-out` files of a gate run whose two arms build the same source
    (main against main), takes each row's worst per-pair |cand/base - 1| on every leg of
    `AA_LEGS`, writes the instruction spreads to `--out` (`instr_null.json`, which
    @ref instr_factor reads) and prints the A/A table: per row, the median of each figure,
    its spread, and the instruction threshold it yields."""
    files = [pathlib.Path(args[i + 1]) for i, a in enumerate(args) if a == "--samples"]
    out = pathlib.Path(args[args.index("--out") + 1]) if "--out" in args else None
    if not files:
        print("perf_gate bank-null: --samples FILE is required (repeatable)", file=sys.stderr)
        return 2
    pairs: dict[str, list[tuple[dict, dict]]] = {}
    for f in files:
        s = json.loads(f.read_text())
        for k, cs in s["cand"].items():
            pairs.setdefault(k, []).extend(zip(cs, s["base"].get(k, [])))
    rows: dict[str, dict[str, float]] = {}
    table = ["| row | pairs | " + " | ".join(f"{lab} (median) | {lab} A/A spread"
                                            for _, lab in AA_LEGS) + " | instr threshold |",
             "|---|---:|" + "---:|---:|" * len(AA_LEGS) + "---:|"]
    for k in sorted(pairs):
        ps = [(c, b) for c, b in pairs[k] if c.get("pmu") not in (None, "unavailable")
              and c.get("pmu") == b.get("pmu")]
        cells = []
        for leg, _ in AA_LEGS:
            r = [float(c[leg]) / float(b[leg]) for c, b in ps if c.get(leg) and b.get(leg)]
            if not r:
                cells += ["-", "-"]
                continue
            spread = max(abs(x - 1) for x in r)
            if leg == "instr":
                rows[k] = {"instr": round(spread, 6)}
            med = statistics.median(float(c[leg]) for c, _ in ps if c.get(leg))
            cells += [f"{med:,.3f}", f"{spread:.3%}"]
        f = instr_factor(k, rows)[0] if k in rows else None
        thr = "-" if k not in rows else f"x{f:.4f}" if f else "UNJUDGEABLE"
        table.append(f"| `{k}` | {len(ps)} | " + " | ".join(cells) + f" | {thr} |")
    print("\n".join(table))
    if out is not None:
        out.write_text(json.dumps({"meta": {"k": INSTR_K, "floor": INSTR_FLOOR,
                                            "statistic": "worst per-pair |cand/base - 1| of an "
                                                         "A/A gate run (main against main)",
                                            "sources": [f.name for f in files]},
                                   "rows": rows}, indent=1, sort_keys=True) + "\n")
        print(f"banked {len(rows)} rows -> {out}")
    return 0


def _phase(args: list[str]) -> str | None:
    """@brief The declared `--phase` (#3712), or None: one job times every step. An unknown
    phase refuses to run (exit 2), as an unknown tier does."""
    if "--phase" not in args:
        return None
    phase = args[args.index("--phase") + 1]
    if phase not in PHASES:
        print(f"perf_gate: unknown --phase {phase!r}; expected one of {', '.join(PHASES)}",
              file=sys.stderr)
        sys.exit(2)
    return phase


def measure(args: list[str], tier: str, phase: str | None) -> dict | None:
    """@brief Time @p phase's steps (every step when None) and return what the verdict needs,
    as a JSON-safe PART (#3712): the paired samples, what the lkv report and the memory ratchet
    printed and decided, and every side record the verdict prints (conditions ledger, clock,
    allocator and timer lines, bench errors, unreadable counters), plus the thresholds and pins
    it judged against. None when no baseline was given (the caller exits 2)."""
    bench = _opt(args, "--bench", BENCH)
    bench_fwd = _opt(args, "--bench-fwd", BENCH_FWD)
    base_bench = _opt(args, "--baseline-bench", None)
    base_fwd = _opt(args, "--baseline-bench-fwd", None)
    if base_bench is None:
        print("perf_gate: --baseline-bench is required — the gate compares instructions per "
              "operation of two builds on one runner (#3559); there is no recorded-baseline "
              "mode", file=sys.stderr)
        return None
    # The sibling binaries live beside the one named by --bench, so a caller that points
    # the gate at a baseline BUILD DIRECTORY gets that build's chain/demux arms too —
    # rather than silently comparing a candidate's chain binary against the candidate's.
    cand_bins = _siblings(bench)
    base_bins = _siblings(base_bench)
    pairs = int(args[args.index("--pairs") + 1]) if "--pairs" in args else PAIRS_DEFAULT
    global INSTR_PINS
    pre = io.StringIO()
    with contextlib.redirect_stdout(pre):
        # The baseline tree's own pins sit beside its bench sources (`<tree>/build/<binary>`).
        base_pins = load_instr_pins(pathlib.Path(base_bench).resolve().parent.parent
                                    / INSTR_PINS_FILE.name)
        for k in sorted(set(INSTR_PINS) & set(base_pins)):
            if float(INSTR_PINS[k]["ratio"]) <= float(base_pins[k]["ratio"]):
                print(f"  instr pin {k!r}: already in the baseline, so spent; delete it from "
                      f"instr_pins.json")
        INSTR_PINS = spendable_pins(INSTR_PINS, base_pins)
        # The lkv ratio report runs FIRST: it is single-threaded, and the gate's
        # last pass is the MULTI family set, whose own-pressure residue it must not inherit.
        if phase != "multi":
            lkv_ratio_report_paired(bench, base_bench)  # ADR-0060 ratio: reported (#1695)
    samples = paired_samples(cand_bins, base_bins, pairs, phase=phase)
    post = io.StringIO()
    with contextlib.redirect_stdout(post):
        # The forward-hop instruction ratchet (instr_gate, run by mem_ratchet) appends to
        # REGRESSED; the part carries those rows, and the verdict lists them after the paired
        # rows, as one run always has.
        fails = mem_ratchet(bench_fwd, base_fwd) if phase != "multi" else []
    part = {"phase": phase or "all", "tier": tier, "pairs": pairs, "null": load_instr_null(),
            "pins": INSTR_PINS, "pre": pre.getvalue(), "post": post.getvalue(),
            "samples": {"cand": samples.get("cand", {}), "base": samples.get("base", {}),
                        "dropped": samples.get("dropped", {}),
                        "inconclusive": samples.get("inconclusive", []),
                        "unaccounted": sorted(samples.get("unaccounted", ()))},
            "fails": fails, "regressed": list(REGRESSED),
            "counter_unavailable": list(COUNTER_UNAVAILABLE), "bench_errors": list(BENCH_ERRORS),
            "ledger": list(LEDGER.entries), "clock": list(CLOCK_FLOORS),
            "alloc": list(ALLOC_STATES), "timer": list(TIMER_LINES)}
    # What the verdict reads is exactly what a part file carries, on one job or two.
    return json.loads(json.dumps(part))


def render(args: list[str], tier: str, sample_note: str | None, parts: list[dict],
           present_only: bool = False) -> int:
    """@brief The verdict of @p parts (@ref measure), in plan order, and its exit code.

    The side records are put back from the parts, the samples are merged the way one run
    merges its steps (later steps' keys update earlier ones), and the paired gate, the memory
    ratchet's lines and fails, the conditions block and the verdict print as one run prints
    them. @p present_only is a phase judging its own part: keys neither arm emitted are the
    other phase's, and no output file is written."""
    global INSTR_PINS
    INSTR_PINS = parts[0]["pins"]
    LEDGER.entries[:] = [e for p in parts for e in p["ledger"]]
    CLOCK_FLOORS[:] = [tuple(x) for p in parts for x in p["clock"]]
    ALLOC_STATES[:] = [tuple(x) for p in parts for x in p["alloc"]]
    TIMER_LINES[:] = [x for p in parts for x in p["timer"]]
    BENCH_ERRORS[:] = [x for p in parts for x in p["bench_errors"]]
    COUNTER_UNAVAILABLE[:] = [x for p in parts for x in p["counter_unavailable"]]
    REGRESSED.clear()
    samples: dict = {"cand": {}, "base": {}, "dropped": {}, "inconclusive": [],
                     "unaccounted": set()}
    for p in parts:
        s = p["samples"]
        for k in ("cand", "base", "dropped"):
            samples[k].update(s[k])
        samples["inconclusive"] += s["inconclusive"]
        samples["unaccounted"] |= set(s["unaccounted"])
    pairs = parts[0]["pairs"]
    print(f"Per-loop perf gate (libtracer in-process, INTERLEAVED baseline/candidate, tier "
          f"{tier}; decides on instructions per operation, reports cycles and ns)")
    for p in parts:
        print(p["pre"], end="")
    if "--samples-out" in args and not present_only:
        pathlib.Path(args[args.index("--samples-out") + 1]).write_text(
            json.dumps({k: samples[k] for k in ("cand", "base")}, indent=1) + "\n")
    fails, inconclusive = gate_paired({}, {}, pairs, parts[0]["null"], samples,
                                      present_only=present_only)
    for p in parts:
        print(p["post"], end="")
        fails += p["fails"]
        REGRESSED.extend(p["regressed"])
    # Issues are filed on a FAIL only, never on an INCONCLUSIVE run (#3559): its rows are
    # unverified, so the file then lists none and the verdict says why.
    if "--regressions-out" in args and not present_only:
        verdict = ("INCONCLUSIVE" if inconclusive or COUNTER_UNAVAILABLE or BENCH_ERRORS
                   else "FAIL" if fails else "PASS")
        pathlib.Path(args[args.index("--regressions-out") + 1]).write_text(json.dumps(
            {"verdict": verdict, "rows": REGRESSED if verdict == "FAIL" else []},
            indent=1) + "\n")
    inconclusive += COUNTER_UNAVAILABLE
    print_conditions()
    # The ledger is printed, not judged: a contended pair was dropped for its family
    # alone, and `inconclusive` names any gated family that lost too many (#1807), and any
    # counter that could not be read (#3559).
    return render_verdict(fails, [], tier, sample_note, None, BENCH_ERRORS, inconclusive)


def merge(args: list[str]) -> int:
    """@brief `perf_gate.py merge --tier T --part SINGLE --part MULTI`: the verdict of the two
    phases' parts (#3712), with `--samples-out`, `--regressions-out` and `--sample-note` as a
    one-job run takes them. Refuses (exit 2) unless the parts are one `single` and one `multi`
    phase measured at tier T against the same thresholds, pins and pair count."""
    tier = _tier(args)
    sample_note = args[args.index("--sample-note") + 1] if "--sample-note" in args else None
    parts = [json.loads(pathlib.Path(args[i + 1]).read_text())
             for i, a in enumerate(args) if a == "--part"]
    parts.sort(key=lambda p: PHASES.index(p["phase"]) if p.get("phase") in PHASES else -1)
    why = ("the parts are not one `single` and one `multi` phase"
           if [p.get("phase") for p in parts] != list(PHASES)
           else "a part was measured at another tier" if any(p["tier"] != tier for p in parts)
           else "the parts were judged against different thresholds, pins or pair counts"
           if len({json.dumps([p[k] for k in ("null", "pins", "pairs")], sort_keys=True)
                   for p in parts}) != 1 else None)
    if why:
        print(f"perf_gate merge: {why} — no verdict", file=sys.stderr)
        return 2
    return render(args, tier, sample_note, parts)


def main() -> int:
    args = sys.argv[1:]
    if args[:1] == ["bank-null"]:
        return bank_null(args[1:])
    if args[:1] == ["merge"]:
        return merge(args[1:])
    tier = _tier(args)
    # The A/A-bracket verdict for the sample this run is about, when the caller has one
    # (`host_guard.py bracket` emits it as a step output). Absent = nothing is known
    # about the machine, which is the state every GitHub runner is in.
    sample_note = args[args.index("--sample-note") + 1] if "--sample-note" in args else None
    phase = _phase(args)
    part = measure(args, tier, phase)
    if part is None:
        return 2
    if phase is None:
        return render(args, tier, sample_note, [part])
    if "--part-out" not in args:
        print("perf_gate: --phase needs --part-out FILE, which the merge reads",
              file=sys.stderr)
        return 2
    pathlib.Path(args[args.index("--part-out") + 1]).write_text(json.dumps(part) + "\n")
    print(f"perf_gate: phase {phase!r} measured; its own rows, judged alone, follow. The "
          f"verdict of record is the merge of both phases (`perf_gate.py merge`).")
    return render(args, tier, sample_note, [part], present_only=True)


def print_conditions() -> None:
    """@brief The measurement-conditions block every verdict is printed under (#1676)."""
    print(f"Measurement conditions ({'CLEAN' if LEDGER.clean else 'CONTENDED'}; "
          f"contended = foreign > {bc.FOREIGN_MAX_PCT:g}% on the bench CPU or "
          f"CPU pressure > {bc.PRESSURE_MAX:g} (the bench slice's; host pressure is logged only), re-run up to {bc.DEFAULT_ATTEMPTS}x):")
    print(f"  {LEDGER.line()}")
    for x in LEDGER.report(notable_only=True):
        print(x)
    # The clock floor every transcript recorded (#1804): resolution and per-sample cost, ns.
    if CLOCK_FLOORS:
        res = sorted({r for r, _ in CLOCK_FLOORS})
        cost = [c for _, c in CLOCK_FLOORS]
        print(f"  clock floor: resolution {'/'.join(f'{r:g}' for r in res)} ns, "
              f"{min(cost):.1f}..{max(cost):.1f} ns per timed sample "
              f"({len(cost)} transcript(s))")
    print(f"  {hg.timer_line(chr(10).join(TIMER_LINES))}")
    print(alloc_line(ALLOC_STATES))


def alloc_line(states: list[tuple[str, str]]) -> str:
    """@brief The allocator settings the timed processes ran under, as one line (#1903).

    Every bench process prints `ALLOC <pinned|unpinned> <GLIBC_TUNABLES>`; a run whose
    processes were all pinned to one set reads `allocator: pinned <tunables> (N process(es))`.
    Any unpinned process is named with its count, since its rows ran under glibc's sliding
    thresholds and are not comparable to a pinned arm's."""
    if not states:
        return "  allocator: not recorded (the binaries predate the ALLOC line)"
    tun = sorted({s for _, s in states})
    unpinned = sum(1 for st, _ in states if st != "pinned")
    if unpinned == 0 and len(tun) == 1:
        return f"  allocator: pinned {tun[0]} ({len(states)} process(es))"
    return (f"  allocator: WARNING {unpinned} of {len(states)} process(es) unpinned; "
            f"tunables seen: {' | '.join(tun)}")


if __name__ == "__main__":
    sys.exit(main())
