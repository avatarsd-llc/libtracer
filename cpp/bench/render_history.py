#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Render UNIFIED per-family benchmark-history charts for the Performance page.

The benchmark-action store (gh-pages ``dev/bench/data.js``) tracks >130 flat
series; the stock /dev/bench page draws one tiny chart per series, which makes
comparing related series (fan-out sweep, payload sweep, MT scaling, ...) nearly
impossible. This module groups the series into FAMILIES and emits one chart per
family with every series as a line on shared axes — plus, for families whose
series differ by a *numeric* parameter (fan-out, payload bytes, topic count,
fold width, threads), the full three-axis view set drawn client-side by
``docs/_static/perf_history.js``: trend (value vs commit, one line per
parameter), sweep (value vs parameter, one line per commit, recency-faded),
heatmap (commit x parameter, color = value), and an isometric 3D surface
(commit x parameter x value).

Release tags (``v*``) are resolved to recorded commits via git and drawn as
labeled vertical markers on every history chart: an exact marker when the tag's
commit is itself a recorded point, else a '≈' marker at the nearest FOLLOWING
recorded commit (ancestor test). Everything degrades to a note, never a crash:
no store -> the caller skips the block; no git/tags -> charts without markers.

The emitted markup is a self-contained MyST ``:::{raw} html`` block with the
committed ``docs/_static/perf_history.{css,js}`` assets INLINED (same rationale
as render_compare: path-independent, no CDN, self-contained page). Stdlib only.
"""
from __future__ import annotations

import functools
import json
import pathlib
import re
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[2]

# The contamination predicate lives with the guard that writes it (#1236), so the
# renderer and the workflow can never disagree about what "contaminated" means.
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import host_guard  # noqa: E402
import step_detect  # noqa: E402

# ---------------------------------------------------------------------------
# family specs
# ---------------------------------------------------------------------------
# Each family: a regex over series names in ONE suite ("latency"/"throughput"),
# a label + numeric-parameter extractor for the capture, and axis metadata.
# `px` (the parameter axis) is present only when the captured key is numeric —
# it unlocks the sweep/heatmap/3D views; label-keyed families stay trend-only.


def _num(m: re.Match) -> float:
    return float(m.group(1))


# Every metric the emitter records per measured point, in the order a card offers
# them. A family below names a POINT pattern only — `^inproc 64B/fan(\d+)/1ep` —
# and each metric here appends its own suffix to make a series name.
#
# This exists because the families used to hardcode one metric each, which quietly
# made most of the recorded data undrawable: of 323 emitted series, 160 appeared on
# no chart at all, and `p99 latency` was 70-for-70 dark. Nothing had decided p99 was
# uninteresting — no family had ever been written for it. Deriving the metric axis
# instead of spelling it out per family means a new mode charts every metric it
# emits, without anyone remembering to add three more entries.
#
# `suite` matters: the emitter splits smaller-is-better from bigger-is-better into
# two stores, so a card's x-axis comes from the ACTIVE metric's suite, not the card's.
METRICS: list[dict] = [
    dict(name="p50 latency", suite="latency", fmt="ns", ylabel="p50 latency",
         blurb="The MEDIAN operation: half are faster. The typical cost."),
    dict(name="p99 latency", suite="latency", fmt="ns", ylabel="p99 latency",
         blurb="The 99th percentile: 1 op in 100 is slower. This is the tail a "
               "latency claim lives or dies on — a good p50 with a bad p99 means "
               "occasional stalls users actually feel."),
    dict(name="ns/delivery", suite="latency", fmt="ns", ylabel="ns / delivery",
         blurb="Throughput re-expressed as time per delivery (1e9 / deliveries-per-second). "
               "Unlike p50 it is an AVERAGE over the bulk run, so it includes every cost "
               "the percentile loop excludes."),
    dict(name="throughput", suite="throughput", fmt="rate", ylabel="deliveries / second",
         blurb="Deliveries completed per second during the bulk phase — the same "
               "measurement as ns/delivery, in its natural direction (higher is better)."),
    # The counts beside the time (#3559), recorded wherever the bench read the counters.
    # Not every row that has one has the other: a fixed-clock chip records cycles and
    # derives ns from its clock, with no instruction count. The page stacks whichever of
    # p50 / cycles / instructions a card has as one trend (perf_history.js `TRIO`).
    dict(name="instructions/op", suite="latency", fmt="perop", ylabel="instructions / op",
         blurb="User-mode instructions retired per operation: the figure the per-PR perf "
               "gate decides on. It does not move with the core clock, so it holds still "
               "where ns drifts with boost and thermals."),
    dict(name="cycles/op", suite="latency", fmt="perop", ylabel="core cycles / op",
         blurb="User-mode core cycles per operation: reported, never deciding. Core cycles, "
               "not TSC ticks: the core clock boosts, so cycles and ns differ by a clock "
               "that moves, and cycles also count stalls that instructions do not."),
]


# The RATIO spec a paired family carries. A family qualifies when its series come in
# arms that pair across a product prefix — the same measured shape run by two engines in
# the SAME pass on the SAME runner — which is exactly what the `(zenoh )?` families are.
#
# The ratio is computed CLIENT-SIDE from same-run pairs (same store, same suite, same
# recorded commit), never precomputed here, because the page charts two stores and lets
# the reader slice a commit range: a server-side ratio would have to be emitted once per
# store per range and would go stale the moment either control moved.
#
# Why it earns a view of its own: on bench-local both arms of a point come from ONE pass on
# one pinned machine, so its speed on the day divides out of the quotient to first order.
# The cancellation is partial, not total, and it is measured rather than asserted: at p50
# over bench-local's full 12-run store the quotient's coefficient of variation is about a
# third below the libtracer line's own.
#
# The ratio is offered ONLY on a same-pass store (`build(..., same_pass=True)`, which is
# bench-local). The hosted store keeps the best of three runners *per series*, so a point's
# two arms need not come from one runner's transcript: its quotient divides one machine by
# another, and on that store it damped the spread by only about a tenth (last 60 recorded
# commits). A quotient of two different passes is not a comparison, so the hosted cards
# carry no ratio toggle at all (#1769).
#
# `arm` names which side of the quotient a series is (num = zenoh, den = libtracer),
# `shape` is the pairing key (two series pair iff their shapes are equal) and `pv` is the
# numeric parameter the ratio view's sweep / heatmap / 3D axes are drawn over.
def _zenoh_ratio(shape, pv, px: dict) -> dict:
    return dict(label="ratio (zenoh ÷ libtracer)", arm=lambda m: "num" if m.group(1) else "den",
                shape=shape, pv=pv, px=px)


# What every libtracer-vs-Zenoh card states it compares (#1809). Each clause is a condition the
# two harnesses meet for every paired row, so a reader can see what the quotient holds equal.
_ZENOH_MATCHED = (
    "Matched: one fresh process per engine and family; the same CPU pin, Zenoh's runtime "
    "threads included (their CPU share is in the transcript's `NOTE zenoh-runtime` lines); "
    "equal payload bytes (Zenoh puts the bytes of libtracer's VALUE TLV, header included); "
    "resolution against resolution (a by-path write against a `Session::put` on a key, a "
    "bound handle against a declared `Publisher`); the producer's build on the same side of "
    "the clock (inside it below 1 KiB; from 1 KiB built and freed outside it, #1905). Before #1809 the Zenoh "
    "arm ran every row in one process and put the bare value, so its line steps at that "
    "commit; both engines' lines from 1 KiB step again at #1905")

FAMILIES: list[dict] = [
    # -- latency suite ------------------------------------------------------
    dict(id="fan", section="dispatch", title="In-process write — by fan-out",
         cond="inproc · 64 B payload · 1 topic — one line per fan-out; each op includes the "
              "producer's own allocation and copy of the value",
         pat=r"^inproc 64B/fan(\d+)/1ep",
         label=lambda m: f"fan {m.group(1)}", key=_num, log=True,
         px=dict(label="fan-out (subscribers)", log=True, fmt="count")),
    dict(id="payload", section="dispatch", title="In-process write — by payload size",
         cond="inproc · fan-out 1 · 1 topic — one line per payload; below 1 KiB each op "
              "includes the producer's own allocation and S-byte copy of the value, from "
              "1 KiB the value is built and freed off the clock and the op is the write alone (#1905), "
              "so those lines step at that commit",
         pat=r"^inproc (\d+)B/fan1/1ep",
         label=lambda m: f"{m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    dict(id="borrow-payload", section="dispatch",
         title="Loaned (zero-copy) write — by payload size",
         cond="inproc-borrow · fan-out 1 · 1 topic — one line per payload; no payload copy, "
              "but not allocation-free: a borrowed-segment header and the stored-value block "
              "per write",
         pat=r"^inproc-borrow (\d+)B/fan1/1ep",
         label=lambda m: f"borrow {m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    dict(id="topics", section="dispatch", title="Write-by-path — by topic count",
         cond="inproc-path · 64 B · fan-out 1 — one line per registry size (resolver canary)",
         pat=r"^inproc-path 64B/fan1/(\d+)ep",
         label=lambda m: f"{m.group(1)} topics", key=_num, log=False,
         px=dict(label="topic count", log=True, fmt="count")),
    # `mixed` is ONE point (the composed realistic topology), so it can never form a
    # multi-line comparison — which is why it charted nowhere at all until now, despite
    # being one of perf_gate.py's canonical gated points. A gated number with no visible
    # history is the exact blind spot these charts exist to remove, so it opts in to a
    # single-line trend.
    # libtracer AND Zenoh on one axes, over commits. Zenoh's version is PINNED, so its
    # line is expected to be flat and is read as a CONTROL: libtracer moving while Zenoh
    # holds still is the code; both moving together is the runner, which on shared CI
    # varies about 2x. Until the emitter was keyed by system these two could not coexist
    # as series at all — a `zenoh` row and a libtracer row with the same mode were
    # medianed into one number.
    dict(id="vs-zenoh-fan", section="dispatch",
         title="libtracer vs Zenoh — by fan-out, over commits",
         cond="inproc · 64 B · 1 topic · same runner, same pass — Zenoh is version-pinned, so "
              "its line is mostly the runner's own drift. Note the pin CHANGED on 2026-08-21 "
              "(zenoh-c 1.9.0 → 1.10.0): the step at that commit is an upstream version "
              "change, not runner drift and not a libtracer effect. The `ratio` toggle "
              "divides the two arms per commit, which cancels drift but NOT that step. "
              + _ZENOH_MATCHED,
         # `\d+` already spans the deep fans (1024, 8192) the store records for BOTH arms,
         # so the fan sweep needs no widening — only the check that says so.
         pat=r"^(zenoh )?inproc 64B/fan(\d+)/1ep",
         label=lambda m: ("zenoh" if m.group(1) else "libtracer") + " fan " + m.group(2),
         key=lambda m: ("z" if m.group(1) else "l") + f"-{int(m.group(2)):05d}", log=True,
         ratio=_zenoh_ratio(lambda m: f"fan {m.group(2)}", lambda m: float(m.group(2)),
                            dict(label="fan-out (subscribers)", log=True, fmt="count"))),
    # The payload arm of the same comparison. The store has carried both engines across the
    # whole 1 B .. 8 KB sweep for as long as it has carried the fan sweep, but no family
    # named it, so half the paired data was drawn nowhere — the same omission the metric
    # axis above was written to stop, one axis over.
    dict(id="vs-zenoh-payload", section="dispatch",
         title="libtracer vs Zenoh — by payload size, over commits",
         cond="inproc · fan-out 1 · 1 topic · same runner, same pass — the payload arm of the "
              "comparison, the payload ladder above 1 KiB included; `ratio` divides the two "
              "engines per commit. " + _ZENOH_MATCHED,
         pat=r"^(zenoh )?inproc (\d+)B/fan1/1ep",
         label=lambda m: ("zenoh" if m.group(1) else "libtracer") + f" {m.group(2)} B",
         key=lambda m: ("z" if m.group(1) else "l") + f"-{int(m.group(2)):06d}", log=True,
         ratio=_zenoh_ratio(lambda m: f"{m.group(2)} B", lambda m: float(m.group(2)),
                            dict(label="payload size", log=True, fmt="bytes"))),
    # The topic-count arm, by path on both sides (#1809). Zenoh's `inproc-path` used to put
    # through a declared Publisher, so this pair compared a per-write resolution with none;
    # it now puts through `Session::put` on a pre-built key, as libtracer writes by a
    # pre-parsed path. The bound spelling has its own pair, below.
    dict(id="vs-zenoh-path", section="dispatch",
         title="libtracer vs Zenoh — write by path, by topic count, over commits",
         cond="inproc-path · 64 B · fan-out 1 · same runner, same pass — both engines "
              "resolve the destination on every write. Zenoh's line steps at #1809, where "
              "its row switched from a declared Publisher to a put by key. " + _ZENOH_MATCHED,
         pat=r"^(zenoh )?inproc-path 64B/fan1/(\d+)ep",
         label=lambda m: ("zenoh" if m.group(1) else "libtracer") + f" {m.group(2)} topics",
         key=lambda m: ("z" if m.group(1) else "l") + f"-{int(m.group(2)):05d}", log=True,
         ratio=_zenoh_ratio(lambda m: f"{m.group(2)} topics", lambda m: float(m.group(2)),
                            dict(label="topic count", log=True, fmt="count"))),
    # The #1485 addendum-C pair, in the default charts (#1809): one card per spelling, each
    # engine's row paired with the same spelling on the other, so the bound quotient and the
    # by-address quotient are read apart and each card's ratio sweeps one topic axis.
    *(dict(id=f"vs-zenoh-{arm}", section="dispatch",
           title=f"libtracer vs Zenoh — {arm}, by topic count, over commits",
           cond=f"{arm} · 64 B · fan-out 1 · same runner, same pass — {what}. "
                + _ZENOH_MATCHED,
           pat=rf"^(zenoh )?{arm} 64B/fan1/(\d+)ep",
           label=lambda m: ("zenoh" if m.group(1) else "libtracer") + f" {m.group(2)} topics",
           key=lambda m: ("z" if m.group(1) else "l") + f"-{int(m.group(2)):05d}", log=True,
           ratio=_zenoh_ratio(lambda m: f"{m.group(2)} topics", lambda m: float(m.group(2)),
                              dict(label="topic count", log=True, fmt="count")))
      for arm, what in (
          ("topics-bound", "a write through a pre-bound handle against a declared Publisher"),
          ("topics-addr", "a write by pre-parsed path against `Session::put` on a pre-built "
                          "key: both resolve the destination on every write"))),
    dict(id="mixed", section="dispatch", title="Mixed workload — the composed topology",
         cond="mixed · 128 topics · varied fan-out and payloads — one gated point, tracked "
              "over time rather than compared against a sibling",
         pat=r"^mixed 0B/fan6/128ep", min_series=1,
         label=lambda m: "mixed", key=lambda m: "mixed", log=False,),
    dict(id="dispatch", section="dispatch", title="Dispatch modes compared",
         cond="64 B · fan-out 1 · 1 topic — the four dispatch paths on one axes",
         pat=r"^(inproc|inproc-borrow|inproc-path|inproc-mt1) 64B/fan1/1ep",
         label=lambda m: m.group(1), key=lambda m: m.group(1), log=False,),
    # The #553 pair. Each `-batch` series measures the SAME operation as the series
    # beside it, timed over a calibrated batch instead of one at a time — so the gap
    # between a mode and its `-batch` twin IS the clock's contribution, read directly off
    # the chart. Both are kept because they answer different questions: the quantized
    # series is the unbroken long-run history and the only one with a real p99, the batch
    # series is the one that can resolve a few nanoseconds.
    dict(id="quantization", section="dispatch",
         title="Clock quantization — per-op vs batch-amortized",
         cond="64 B · fan-out 1 · 1 topic — each mode against its own batch-amortized twin; "
              "the gap is what the clock costs, not what the code costs",
         pat=r"^(inproc|inproc-borrow|inproc-path)(-batch)? 64B/fan1/1ep",
         label=lambda m: m.group(1) + (" (batch)" if m.group(2) else " (per-op)"),
         key=lambda m: m.group(1) + (m.group(2) or ""), log=False,),
    dict(id="batch-payload", section="dispatch",
         title="Batch-amortized write — by payload size",
         cond="inproc-batch · fan-out 1 · 1 topic — the clock-free twin of the payload sweep",
         pat=r"^inproc-batch (\d+)B/fan1/1ep",
         label=lambda m: f"{m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    dict(id="batch-fan", section="dispatch",
         title="Batch-amortized write — by fan-out",
         cond="inproc-batch · 64 B payload · 1 topic — the clock-free twin of the fan-out sweep; "
              "converges on its per-op twin as the operation outgrows the clock",
         pat=r"^inproc-batch 64B/fan(\d+)/1ep",
         label=lambda m: f"fan {m.group(1)}", key=_num, log=True,
         px=dict(label="fan-out (subscribers)", log=True, fmt="count")),
    dict(id="batch-borrow-payload", section="dispatch",
         title="Batch-amortized loaned write — by payload size",
         cond="inproc-borrow-batch · fan-out 1 · 1 topic — the clock-free twin of the loaned "
              "payload sweep, where the per-op reading is flat at the clock's own floor",
         pat=r"^inproc-borrow-batch (\d+)B/fan1/1ep",
         label=lambda m: f"borrow {m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    dict(id="batch-topics", section="dispatch",
         title="Batch-amortized write-by-path — by topic count",
         cond="inproc-path-batch · 64 B · fan-out 1 — the clock-free twin of the resolver canary",
         pat=r"^inproc-path-batch 64B/fan1/(\d+)ep",
         label=lambda m: f"{m.group(1)} topics", key=_num, log=False,
         px=dict(label="topic count", log=True, fmt="count")),
    dict(id="stream-writers", section="dispatch",
         title="STREAM write — by concurrent writers on one vertex",
         cond="stream-w<T> · 64 B · one STREAM vertex, 16-deep ring, one subscriber · "
              "delivery counted at the subscriber (#1808)",
         pat=r"^stream-w(\d+) 64B/fan1/1ep",
         label=lambda m: f"w{m.group(1)}", key=_num, log=False,
         px=dict(label="writer threads", log=True, fmt="count")),
    dict(id="stream-cycles", section="dispatch",
         title="STREAM admission — spill and deferral cycles",
         cond="64 B · batch-timed per CYCLE: stream-spill = 6 assigns + one write that spills "
              "its take; stream-defer = 4 assigns + one covering propagate (#1808)",
         pat=r"^(stream-spill|stream-defer) 64B/fan1/1ep",
         label=lambda m: m.group(1), key=lambda m: m.group(1), log=False,),
    dict(id="pool-batch", section="dispatch",
         title="Write through an injected pool — batch-timed, by payload",
         cond="inproc-pool-batch · fan-out 1 · window-calibrated twin of inproc-pool (#1808)",
         pat=r"^inproc-pool-batch (\d+)B/fan1/1ep",
         label=lambda m: f"pool {m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    dict(id="mt", section="dispatch", title="Multi-thread scaling — by thread count",
         cond="64 B · fan-out 1 — ns/delivery per worker count (lower = better scaling)",
         pat=r"^inproc-mt(\d+) 64B/fan1/\d+ep",
         label=lambda m: f"mt{m.group(1)}", key=_num, log=False,
         px=dict(label="worker threads", log=True, fmt="count")),
    # The `stream` arm is the only GATED point downstream of the STREAM receiver's ring, and
    # the only place the ring's per-write cost is banked at all — read as its DISTANCE from
    # `lean`, which is the identical write with no retention, emitted from the same pass of
    # the same binary. The two arms therefore share a runner point-for-point, which the
    # cross-run series do not: the caption says so because a reader looking at the gap is
    # entitled to know it is the one comparison on this card that drift does not move.
    dict(id="eptype", section="dispatch", title="Endpoint-type family",
         cond="eptype-* · 64 B · fan-out 1 · 1 topic — `lean` and `lean-cached` re-emit the "
              "plain and loaned writes; `stream` is the same write into a depth-16 STREAM "
              "vertex, so `stream` − `lean` is the RECEIVER-side ring cost (retire, admit by "
              "byte reservation, append). The ring moved from the producer to the receiver "
              "at bdd1066b (RFC-0025 §4.6.1 Amendment 2) — the bench and the row are "
              "unchanged, the mechanism under them is not, which is the signal this line is "
              "here to show. Both arms come from one pass on one runner; the COMMIT axis "
              "does not, and is a trend",
         # The `(?<!-batch)` is load-bearing, not defensive clutter: without it a future
         # `eptype-lean-batch` row would land here labelled as a THIRD endpoint type
         # rather than as the same type measured with a different instrument (#553).
         pat=r"^eptype-([\w-]+)(?<!-batch) 64B/fan1/1ep",
         label=lambda m: f"eptype-{m.group(1)}", key=lambda m: m.group(1), log=False,),
    dict(id="eptype-stream-payload", section="dispatch",
         title="STREAM-role write — by payload size",
         cond="eptype-stream · fan-out 1 · 1 topic — the bounded-history retention leg over the "
              "payload ladder (#1806); the 64 B line is the one above",
         pat=r"^eptype-stream (\d+)B/fan1/1ep",
         label=lambda m: f"stream {m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    # Re-pointed from `fold-n*` to `fold-b*`: the old rows timed ONE ~11 ns op between two
    # clock reads, so every width published p50=30 and this chart was four identical flat
    # lines. The batch-amortized `fold-b*` rows resolve the widths (~1/2/3/6 ns), so the
    # chart shows the fold-width story it was drawn for. A re-pointed family charts a NEW
    # series set with no history — the old `fold-n*` series stop here rather than being
    # silently continued under a name whose meaning changed.
    dict(id="fold", section="routing", title="Fold family — by width",
         cond="fold-b* · 512 B · fan-out 1 — batch-amortized ns/delivery per fold width",
         pat=r"^fold-b(\d+) 512B/fan1/1ep",
         label=lambda m: f"fold n{m.group(1)}", key=_num, log=False,
         px=dict(label="fold width n", log=True, fmt="count")),
    dict(id="acl", section="dispatch", title="ACL-inherit family",
         cond="acl-inherit depth 4 · 64 B — single-thread vs mt4",
         pat=r"^(acl-inherit-d4(?:-mt4)?) 64B/fan\d+/\d+ep",
         label=lambda m: m.group(1), key=lambda m: m.group(1), log=False,),
    # The per-vertex probes: LIVE usable-size bytes a resident object holds, as opposed
    # to the transient per-op churn in `lat-heap`. These are the series the memory
    # chapter's prose argues from (the vertex diet, #361, and the ADR-0058 borrowed
    # app-field erratum that took a leaf from 592 to 392 B) — they were recorded for
    # months and charted nowhere, so the argument had no picture under it.
    dict(id="mem-vertex-bytes", section="memory", suite="latency",
         title="Resident bytes per vertex — what a live object holds",
         cond="allocator probe · LIVE usable-size bytes, not per-op churn — a bare leaf, "
              "the increment one small LKV write adds, and both app-field installs (ADR-0058)",
         names=[("heap bytes per vertex (probe)", "bare leaf"),
                ("heap bytes per vertex_value (probe)", "+ one LKV write"),
                ("heap bytes per vertex_app5 (probe)", "+ owning 5-field table"),
                ("heap bytes per vertex_app5_static (probe)", "+ borrowed 5-field table"),
                ("heap bytes per fanout_wide (probe)", "wide fan-out publish")],
         log=True, fmt="bytes", ylabel="live bytes"),
    dict(id="mem-vertex-allocs", section="memory", suite="latency",
         title="Allocations per vertex — how many blocks that footprint costs",
         cond="allocator probe · block COUNT for the same five probes — fragmentation "
              "pressure on an MCU allocator, which the byte total alone does not show",
         names=[("heap allocs per vertex (probe)", "bare leaf"),
                ("heap allocs per vertex_value (probe)", "+ one LKV write"),
                ("heap allocs per vertex_app5 (probe)", "+ owning 5-field table"),
                ("heap allocs per vertex_app5_static (probe)", "+ borrowed 5-field table"),
                ("heap allocs per fanout_wide (probe)", "wide fan-out publish")],
         log=False, fmt="num", ylabel="allocations"),
    # Kept OUT of the two per-vertex families above on purpose. Those measure a leaf on a
    # DEFAULT graph; this measures a connection-shaped vertex (long peer-chosen name, one
    # handler) on an INJECTED one. Drawing them on shared axes would invite reading "4 vs
    # 3 blocks" as a regression when it is two different fixtures. Both series here head
    # for ZERO — that is the whole point of the chart (#551).
    dict(id="mem-seam-escape", section="memory", suite="latency",
         title="ADR-0039 seam escapes — what a runtime registration allocates OUTSIDE the resource",
         cond="allocator probe · a wire-driven `/net/<module>/<name>` registration on a graph with "
              "an injected memory_resource — blocks and live bytes that bypass it. Target: zero",
         names=[("heap allocs per reg_escape (probe)", "blocks escaping the seam"),
                ("heap bytes per reg_escape (probe)", "live bytes escaping the seam")],
         log=True, fmt="num", ylabel="value (per-series units)"),
    # The two RAM censuses (#1228). Recorded on the PINNED host only — the hosted store
    # has no census points, so on that source these cards simply do not appear, which is
    # the same behaviour as any other bench-local-only family. Charted rather than merely
    # gated because the ratchet is warn-first: a warning nobody reads still leaves a
    # picture, and the picture is what shows a 4-byte-per-commit creep that never trips
    # any single run's band.
    dict(id="mem-conn-ram", section="memory", suite="latency",
         title="Per-connection RAM — what one connection costs, by transport",
         cond="bench_conn_ram · pinned host · live bytes one connection adds on the default "
              "slab root, counted through the link's memory seam (#2134), and what "
              "is still held after it is torn down (target: the same number, and no growth "
              "at all across a connect/disconnect cycle)",
         names=[("conn-ram tcp-server per_conn", "TCP · per connection"),
                ("conn-ram ws-server per_conn", "WS · per connection"),
                ("conn-ram tcp-server after_td", "TCP · retained after teardown"),
                ("conn-ram ws-server after_td", "WS · retained after teardown")],
         log=False, fmt="bytes", ylabel="bytes per connection"),
    dict(id="ledger-copies", section="ledger", suite="latency",
         title="Counted ledger — copies per relayed 16 KiB frame",
         cond="bench_peer_counts · pinned host · memcpy/memmove bytes node B makes per paced "
              "FWD{WRITE}, ingress to a remote subscriber (#2137). Goal (#2136): 0 on a server "
              "egress, one mask pass on a WS client egress",
         names=[("ledger copies tcp-relay-srv copy_bytes@16384", "TCP in, server out"),
                ("ledger copies tcp-relay-cli copy_bytes@16384", "TCP in, client out"),
                ("ledger copies ws-relay-srv copy_bytes@16384", "WS in, server out"),
                ("ledger copies ws-relay-cli copy_bytes@16384", "WS in, client out")],
         log=False, fmt="bytes", ylabel="bytes copied per frame"),
    dict(id="ledger-idle", section="ledger", suite="latency",
         title="Counted ledger — idle wakeups per second, 32 peers",
         cond="bench_peer_counts · pinned host · voluntary switches of every library thread over "
              "one idle second (#2137). Goal (#2136): 0",
         names=[("ledger idle_wakeups tcp-idle-32 wakeups_per_s", "TCP, server + 32 dialers"),
                ("ledger idle_wakeups ws-idle-32 wakeups_per_s", "WS, server + 32 dialers"),
                ("ledger idle_wakeups udp-idle-32 wakeups_per_s", "UDP, 32 links")],
         log=False, fmt="count", ylabel="wakeups per second"),
    dict(id="mem-node-census", section="memory", suite="latency",
         title="Whole-node RAM census — a 100-vertex node, stage by stage",
         cond="bench_ram_census_tcp · pinned host · the 4..64 B mixed arm, live heap at each "
              "stage from an empty graph to steady state under a real remote peer process. "
              "TREND-ONLY: nothing here is gated. Points before the #2542 instrument marker are "
              "KNOWN-BLIND from S_B1 to S_E: the census counted only operator new, which the "
              "default slab root bypasses, so those stages read flat. S_A changes meaning at "
              "the same marker: a default graph before it, an injected-root graph after",
         names=[("node-census mixed S_A_bytes", "empty graph"),
                ("node-census mixed S_B1_bytes", "+ 100 vertices registered"),
                ("node-census mixed S_B_bytes", "+ their values written"),
                ("node-census mixed S_C_bytes", "+ router & SPEC-created listener"),
                ("node-census mixed S_D_bytes", "+ peer process connected"),
                ("node-census mixed S_E_bytes", "steady state after the op storm")],
         log=True, fmt="bytes", ylabel="live heap bytes"),
    dict(id="mem-heap", section="memory", suite="latency", title="Heap & memory footprint",
         cond="allocator probe (allocs / bytes per hop) — mixed units, log axis",
         names=[("heap allocs per forward (probe)", "allocs/forward"),
                ("heap allocs per terminus (probe)", "allocs/terminus"),
                ("heap bytes per forward (probe)", "bytes/forward"),
                ("heap bytes per terminus (probe)", "bytes/terminus")],
         log=True, fmt="num", ylabel="value (per-series units)"),
    dict(id="mem-exact", section="memory", suite="latency",
         title="RAM per edge, per link and per 1 KiB value",
         cond="bench_forward_heap ramprobe · live usable-size bytes per unit over 256 units, "
              "kept to a thousandth · exact and gated (#1808)",
         names=[("live bytes per edge_callback (ramprobe)", "callback edge"),
                ("live bytes per edge_wire (ramprobe)", "wire subscriber edge"),
                ("live bytes per link (ramprobe)", "link (router child)"),
                ("live bytes per vertex_value_1k (ramprobe)", "1 KiB value")],
         log=True, fmt="bytes", ylabel="live bytes per unit"),
    dict(id="mem-seamclass", section="memory", suite="latency",
         title="Size classes one write selects on the host slab pool",
         cond="bench_forward_heap seamclass · segment + record per write, each block rounded "
              "to its class in config_t::kSizeClasses (the 64 KiB payload's segment is "
              "oversize, its own block from the root) · exact and gated (#1908)",
         names=[
                ("class bytes per write 64B (seamclass)", "64 B payload"),
                ("class bytes per write 984B (seamclass)", "984 B payload"),
                ("class bytes per write 985B (seamclass)", "985 B payload"),
                ("class bytes per write 1024B (seamclass)", "1024 B payload"),
                ("class bytes per write 4096B (seamclass)", "4096 B payload"),
                ("class bytes per write 16384B (seamclass)", "16384 B payload"),
                ("class bytes per write 65536B (seamclass)", "65536 B payload")],
         log=True, fmt="bytes", ylabel="class bytes per write"),
    dict(id="mem-family-rss", section="memory", suite="latency",
         title="RSS each bench family adds to its fresh process",
         cond="bench_libtracer · `RSS family=` peak minus start, per family (#1808), and the "
              "single-family bench_chain_delivery and bench_forward_demux (#1908); replaces "
              "the whole-run max RSS, which was the harness peak",
         names=[("inproc-size RSS delta", "inproc-size"),
                ("inproc-fan RSS delta", "inproc-fan"),
                ("inproc-path RSS delta", "inproc-path"),
                ("eptype RSS delta", "eptype"),
                ("lkv RSS delta", "lkv"),
                ("stream RSS delta", "stream"),
                ("stream-mt RSS delta", "stream-mt"),
                ("inproc-pool-batch RSS delta", "inproc-pool-batch"),
                ("chain-delivery RSS delta", "chain-delivery"),
                ("forward-demux RSS delta", "forward-demux")],
         log=True, fmt="num", ylabel="KB"),
    # -- throughput suite ---------------------------------------------------
    dict(id="deliver-fan", section="dispatch",
         title="Deliver-only (propagate) — by fan-out",
         cond="inproc-deliver · 64 B · 1 topic — the value is stored once and each op only "
              "delivers (Zenoh `put` semantics)",
         pat=r"^inproc-deliver 64B/fan(\d+)/1ep",
         label=lambda m: f"fan {m.group(1)}", key=_num, log=True,
         px=dict(label="fan-out (subscribers)", log=True, fmt="count")),
    dict(id="target-fan", section="dispatch",
         title="Path-target dispatch — by fan-out",
         cond="inproc-target-* · 64 B · 1 topic — edges carrying a `target_key` (the wire "
              "SUBSCRIBER form) rather than a callback; `stored` lands in the target's LKV, "
              "`handler` in its on_write. Read against the `inproc` fan-out chart, which is "
              "the callback leg.",
         pat=r"^inproc-target-(\w+) 64B/fan(\d+)/1ep",
         label=lambda m: f"{m.group(1)} fan {m.group(2)}",
         key=lambda m: f"{m.group(1)}-{int(m.group(2)):05d}", log=True,),
    dict(id="pool-payload", section="dispatch",
         title="Pooled value backend — by payload size",
         cond="inproc-pool · fan-out 1 · 1 topic — the value backend is a `synchronized_pool_t<>` "
              "(ADR-0060) instead of the default heap",
         pat=r"^inproc-pool (\d+)B/fan1/1ep",
         label=lambda m: f"pool {m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    dict(id="pool-borrow-payload", section="dispatch",
         title="Pooled loaned path — by payload size",
         cond="inproc-pool-borrow · fan-out 1 · 1 topic — pooled backend on the borrowed view",
         pat=r"^inproc-pool-borrow (\d+)B/fan1/1ep",
         label=lambda m: f"pool-borrow {m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    # -- routing / wire (latency suite) -------------------------------------
    # The two demux arms are separate families rather than one chart: `fixed` sweeps
    # fan(N)/1ep and `scan` sweeps fan(N)/Nep, so a single family would need two
    # different patterns, and each arm's parameter sweep is what carries the story
    # (flat for `fixed`, rising for `scan`).
    dict(id="demux-fixed", section="routing",
         title="Forward demux — target registered FIRST",
         cond="fwd-demux-fixed · one line per registry size — the size-independent part of a hop",
         pat=r"^fwd-demux-fixed (?:61|79)B/fan(\d+)/1ep",
         label=lambda m: f"{m.group(1)} links", key=_num, log=False,
         px=dict(label="registered links", log=True, fmt="count")),
    dict(id="demux-scan", section="routing",
         title="Forward demux — target registered LAST",
         cond="fwd-demux-scan · one line per registry size — the lookup walks the whole table, "
              "so the rise over the chart above is the scan's marginal cost",
         pat=r"^fwd-demux-scan (?:61|79)B/fan(\d+)/\d+ep",
         label=lambda m: f"{m.group(1)} links", key=_num, log=False,
         px=dict(label="registered links", log=True, fmt="count")),
    dict(id="chain-terminus", section="routing",
         title="Stream delivery at its terminus — by payload size",
         cond="chain-terminus · a stream's FWD{WRITE} over its PAIR chain, resolved at its "
              "terminus (#1951)",
         pat=r"^chain-terminus (\d+)B/fan1/1ep",
         label=lambda m: f"terminus {m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    dict(id="chain-forward", section="routing",
         title="Stream delivery through a forwarding hop — by payload size",
         cond="chain-forward · the zero-allocation forward path (ADR-0038 §3) on a stream's PAIR "
              "chain — flat with payload is the property this chart exists to show",
         pat=r"^chain-forward (\d+)B/fan1/1ep",
         label=lambda m: f"forward {m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    # The payload ladder (#1806): rows at 64 B .. 64 KiB, one line per size, so the 1/4/16/64 KiB
    # rows (and the gated 16 KiB point) each have a chart line.
    dict(id="demux-value", section="routing",
         title="Forward demux — by VALUE payload size",
         cond="fwd-demux-value · one link, target first · keyed by the VALUE payload, not the "
              "frame (#1806) — the sinks copy nothing, so a rise with payload is the hop's own",
         pat=r"^fwd-demux-value (\d+)B/fan1/1ep",
         label=lambda m: f"value {m.group(1)} B", key=_num, log=False,
         px=dict(label="payload size", log=True, fmt="bytes")),
    dict(id="path-parse", section="routing",
         title="`path_t::parse` — by segment count",
         cond="path-parse · one line per segment count — the address parse every by-path "
              "write pays before it reaches the registry",
         pat=r"^path-parse \d+B/fan(\d+)/1ep",
         label=lambda m: f"{m.group(1)} segments", key=_num, log=False,
         px=dict(label="segments", log=True, fmt="count")),
    dict(id="lkv", section="memory",
         title="LKV publish — pooled vs heap value backend",
         cond="lkv-{alloc,store}-{heap,pool} · fan-out 1 · 1 topic — `alloc` isolates the "
              "value allocation, `store` the full publish; `heap` runs on a fresh heap, "
              "`heap-aged` on a deliberately fragmented one (#1803)",
         pat=r"^lkv-(alloc|store)-(heap-aged|heap|pool) (\d+)B/fan1/1ep",
         label=lambda m: f"{m.group(1)} {m.group(2)} {m.group(3)} B",
         key=lambda m: f"{m.group(1)} {m.group(2)} {int(m.group(3)):06d}", log=False,),
    # The allocator-cliff family (#1806): one segment alloc/free at every cliff-ladder size,
    # heap and pool in separate families. A step between neighbouring sizes is the cliff.
    dict(id="alloc-seam", section="memory",
         title="Allocation seam — class selection and upstream fallback",
         cond="64 B try_alloc+release · seam-class-c<C>: the class is the last of C · "
              "seam-fallback: a full bump over a pool, vs seam-direct on that pool (#1808)",
         pat=r"^(seam-class-c\d+|seam-direct|seam-fallback) 64B/fan1/1ep",
         label=lambda m: m.group(1), key=lambda m: m.group(1), log=False,),
    dict(id="alloc-slab", section="memory",
         title="Host slab pool — value and table sub-pools by request size",
         cond="try_alloc+release on tr::mem::host_root() · seam-values: the value sub-pool, "
              "through this thread's cache · seam-tables: the table sub-pool, one class lock "
              "per request · 65600 B is past the last class and falls back to the root "
              "(#1908, #1990)",
         pat=r"^(seam-values|seam-tables) (\d+)B/fan1/1ep",
         label=lambda m: f"{m.group(1)} {m.group(2)} B",
         key=lambda m: f"{m.group(1)} {int(m.group(2)):06d}", log=False,),
    dict(id="cliff-heap", section="memory",
         title="Allocator cliff — heap segment alloc/free by size",
         cond="cliff-alloc-heap · fresh process · batch-timed · 960–1096 B in steps of 8, "
              "985 B, and 2^k ± 48 B to 64 KiB (#1806)",
         pat=r"^cliff-alloc-heap (\d+)B/fan1/1ep",
         label=lambda m: f"heap {m.group(1)} B", key=_num, log=False,
         px=dict(label="segment size", log=True, fmt="bytes")),
    dict(id="cliff-pool", section="memory",
         title="Allocator cliff — pool segment alloc/free by size",
         cond="cliff-alloc-pool · one 64 KiB slot fits every size, so the line should be flat "
              "(#1806)",
         pat=r"^cliff-alloc-pool (\d+)B/fan1/1ep",
         label=lambda m: f"pool {m.group(1)} B", key=_num, log=False,
         px=dict(label="segment size", log=True, fmt="bytes")),
    dict(id="alloc-mt", section="memory",
         title="Allocator under contention — pooled vs heap, by thread count",
         cond="{pool,heap}alloc-mt* · 64 B — alloc+free of one value block per op, every "
              "thread instrumented. This is the chart behind the ADR-0060 erratum: the pool "
              "does not stay ahead of the heap as threads are added.",
         pat=r"^(pool|heap)alloc-mt(\d+) 64B/fan1/1ep",
         label=lambda m: f"{m.group(1)} mt{m.group(2)}",
         key=lambda m: f"{m.group(1)} {int(m.group(2)):03d}", log=False,),]


# ---------------------------------------------------------------------------
# release-tag resolution (directive: mark releases on graph history)
# ---------------------------------------------------------------------------
def _release_tags() -> list[tuple[str, str]]:
    """@brief All ``v*`` tags as (name, peeled commit sha), version-sorted oldest first
    (so the newest release is always last — lexicographic name order would misplace
    ``v0.10.0`` before ``v0.2.0``); [] when git/tags absent."""
    try:
        p = subprocess.run(
            ["git", "for-each-ref", "refs/tags/v*", "--sort=version:refname",
             "--format=%(refname:short) %(objectname) %(*objectname)"],
            capture_output=True, text=True, cwd=REPO, timeout=30)
    except (OSError, subprocess.TimeoutExpired):
        return []
    tags = []
    for ln in p.stdout.splitlines():
        f = ln.split()
        if len(f) >= 2:
            tags.append((f[0], f[2] if len(f) >= 3 else f[1]))  # peeled sha for annotated tags
    return tags


@functools.lru_cache(maxsize=None)
def _is_ancestor(a: str, b: str) -> bool:
    """@brief Whether commit `a` is an ancestor of `b`, memoized per process.

    Release markers walk every tag against every recorded commit, once per suite and
    once more for the comparison sweeps' history picker (render_compare.history): about
    13 s of `git merge-base` per pass over the bench-local store. Ancestry of two fixed
    shas cannot change within one page build, so every walk after the first is free.
    """
    try:
        return subprocess.run(["git", "merge-base", "--is-ancestor", a, b],
                              capture_output=True, cwd=REPO, timeout=30).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


# ---------------------------------------------------------------------------
# instrument-change markers (directive: "create markers if test has been changed")
# ---------------------------------------------------------------------------
# A release marker says "the CODE changed here". These say "the INSTRUMENT changed here",
# which is a different and more urgent statement: points either side of one are not
# comparable, because the thing doing the measuring is not the same thing.
#
# This is not hypothetical. Within one week this repo found a bench whose filler link names
# were rejected on length before ever reaching the comparison it claimed to time; a history
# emitter that silently recorded nothing; a latency column quantized so coarsely that a 6%
# improvement read as zero; and fold rows that published one constant for four different
# widths. Every one of those changed a published number without changing the code under
# test, and nothing on the chart said so.
#
# `cpp/core/**` is deliberately NOT a source here. A core change moving the line is the SIGNAL
# the chart exists to show. Mixing the two would make the marker mean "something happened",
# which is worth nothing. Presentation-only files (gen_results_page.py, render_*.py, docs/**)
# are excluded for the same reason inverted: they cannot move a number.
INSTRUMENT_SOURCES: list[tuple[str, list[str]]] = [
    (r"^(inproc|inproc-borrow|inproc-path|inproc-deliver|inproc-pool|inproc-pool-borrow"
     r"|inproc-target-\w+"
     r"|inproc-mt\d+|eptype-[\w-]+|fold-b\d+|acl-\S+|mixed|path-parse|lkv-\S+"
     r"|poolalloc-mt\d+|heapalloc-mt\d+|cliff-alloc-\w+|inproc-pool-batch|stream-\w+"
     r"|seam-\S+|dce-canary)\b",
     ["cpp/bench/bench_libtracer.cpp", "cpp/bench/delivery_count.hpp"]),
    (r"^zenoh ", ["cpp/bench/bench_zenoh.cpp"]),
    (r"^fwd-demux-", ["cpp/bench/bench_forward_demux.cpp"]),
    (r"^chain-", ["cpp/bench/bench_chain_delivery.cpp"]),
    (r"^heap (allocs|bytes) per ", ["cpp/bench/bench_forward_heap.cpp"]),
    (r" RSS delta$", ["cpp/bench/bench_libtracer.cpp", "cpp/bench/bench_process.hpp",
                      "cpp/bench/bench_chain_delivery.cpp", "cpp/bench/bench_forward_demux.cpp"]),
    (r"\(ramprobe\)$|\(seamclass\)$|^seam blocks per |^heap blocks per \w+ write "
     r"|^stripe sections ",
     ["cpp/bench/bench_forward_heap.cpp", "cpp/bench/exact_rows.cpp"]),
    (r"^conn-ram ", ["cpp/bench/bench_conn_ram.cpp"]),
    (r"^node-census ", ["cpp/bench/bench_ram_census_tcp.cpp"]),
    (r"^ledger ", ["cpp/bench/bench_peer_counts.cpp"]),
]
# Shared harness: a change here can move EVERY series, so it marks all of them.
HARNESS_SOURCES = ["cpp/bench/bench_common.hpp", "cpp/bench/CMakeLists.txt",
                   "cpp/bench/perf_emit_benchmark.py", ".github/workflows/perf.yml"]


def _touching_commits(path: str, first: str, last: str) -> list[str]:
    """@brief Commits in (first, last] that touched @p path, newest first.

    `--first-parent` is MANDATORY, not an optimization. gh-pages records the merge commits
    on main, so a plain `git log` returns the topic-branch commits that are not recorded
    points and the markers would land nowhere. Measured on this repo for
    bench_libtracer.cpp: plain log = 1 of 20 are merges; --first-parent = 17 of 20.
    """
    try:
        p = subprocess.run(["git", "log", "--first-parent", "--format=%H",
                            f"{first}..{last}", "--", path],
                           capture_output=True, text=True, cwd=REPO, timeout=30)
    except (OSError, subprocess.TimeoutExpired):
        return []
    return [ln.strip() for ln in p.stdout.splitlines() if ln.strip()]


def _substantive(sha: str, path: str) -> bool:
    """@brief True if @p sha changed @p path's CODE, not just comments/whitespace.

    A comment-only edit cannot move a number, and marking it would train readers to ignore
    the markers — which is the failure mode that makes an alerting mechanism worthless. On
    any error we return True: over-marking is a visible annotation, under-marking is a
    silent discontinuity, and the whole point is to stop those.
    """
    try:
        par = subprocess.run(["git", "rev-parse", f"{sha}^1"], capture_output=True,
                             text=True, cwd=REPO, timeout=30).stdout.strip()
        if not par:
            return True
        before = subprocess.run(["git", "show", f"{par}:{path}"], capture_output=True,
                                text=True, cwd=REPO, timeout=30).stdout
        after = subprocess.run(["git", "show", f"{sha}:{path}"], capture_output=True,
                               text=True, cwd=REPO, timeout=30).stdout
    except (OSError, subprocess.TimeoutExpired):
        return True
    return _strip_noise(before, path) != _strip_noise(after, path)


def _strip_noise(text: str, path: str) -> str:
    """@brief Drop comments and collapse whitespace, so formatting is not a 'change'."""
    if path.endswith((".cpp", ".hpp")):
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        text = re.sub(r"//[^\n]*", "", text)
    else:
        text = re.sub(r"(?m)^\s*#[^\n]*", "", text)
    return re.sub(r"\s+", " ", text).strip()


def instrument_annotations(series_names: list[str], entries: list[dict]) -> list[dict]:
    """@brief Commits where the INSTRUMENT behind @p series_names changed.

    Returned in the same shape as @ref release_annotations so the renderer draws both from
    one code path: ``{"i": <index>, "label": str, "approx": bool}``. A marked commit that is
    not itself a recorded point resolves to the nearest FOLLOWING one, exactly as a release
    tag does — the discontinuity is real either way and the reader needs to see it somewhere.
    """
    shas = [e.get("commit", {}).get("id", "") for e in entries]
    if len(shas) < 2:
        return []
    paths: set[str] = set(HARNESS_SOURCES)
    for pat, srcs in INSTRUMENT_SOURCES:
        if any(re.match(pat, n) for n in series_names):
            paths.update(srcs)
    hits: dict[int, set[str]] = {}
    for path in sorted(paths):
        for sha in _touching_commits(path, shas[0], shas[-1]):
            if not _substantive(sha, path):
                continue
            idx = next((i for i, s in enumerate(shas) if s == sha), None)
            approx = False
            if idx is None:
                idx = next((i for i, s in enumerate(shas) if s and _is_ancestor(sha, s)), None)
                approx = True
            if idx is not None:
                hits.setdefault(idx, set()).add((pathlib.Path(path).name, approx)[0])
    return [{"i": i, "label": "instrument: " + ", ".join(sorted(names)), "approx": False}
            for i, names in sorted(hits.items())]


def release_annotations(entries: list[dict]) -> list[dict]:
    """@brief Map each ``v*`` tag onto this suite's recorded-commit axis.

    Exact when the tag's commit is itself a recorded point; else ``approx``
    (drawn with '≈') at the nearest FOLLOWING recorded commit — the first entry
    that has the tag commit as an ancestor. A tag reachable from no recorded
    commit (or unresolvable shas, e.g. a shallow clone) is silently skipped.

    At most ONE marker per index. Every tag older than a store's first recorded point
    resolves approximately to that same first point, so a store that started recently
    stacks its whole release history on entry 0 — the bench-local store opened after
    v0.7.0 and drew five overprinted '≈' labels on its first commit, which is unreadable
    and reads as five events. Where several land together the NEWEST wins (tags come out
    of `_release_tags` in version order, oldest first, so the newest is the last one
    to land on an index), and an exact hit always beats an approximate one: the older
    releases at that index are strictly implied by it, and neither was measured on
    that point anyway.
    """
    shas = [e.get("commit", {}).get("id", "") for e in entries]
    at: dict[int, dict] = {}
    for name, sha in _release_tags():
        idx, approx = None, False
        for i, s in enumerate(shas):
            if s == sha:
                idx = i
                break
        if idx is None:
            for i, s in enumerate(shas):
                if s and _is_ancestor(sha, s):
                    idx, approx = i, True
                    break
        if idx is None:
            continue
        prev = at.get(idx)
        if prev is None or prev["approx"] or not approx:
            at[idx] = {"i": idx, "label": name, "approx": approx}
    return [at[i] for i in sorted(at)]


# ---------------------------------------------------------------------------
# family assembly
# ---------------------------------------------------------------------------
def _suite_key(suite_name: str) -> str:
    if "latency" in suite_name:
        return "latency"
    if "throughput" in suite_name:
        return "throughput"
    return suite_name


def _untrusted_cells(entries: list[dict]) -> dict[int, tuple[str, set[str] | None]]:
    """@brief entry index -> (reason, hidden row names or None for the whole run).

    The pinned host is a shared workstation, so a sample can measure a parallel build
    instead of the commit (#1236). `host_guard.untrusted_cells` owns the rule — which
    flagged runs are hidden whole, and which rows of the others are hidden per row
    (#1890) — and this is the one place the renderer asks.
    """
    return host_guard.untrusted_cells(entries)


def _series_by_name(entries: list[dict],
                    skip: dict[int, tuple[str, set[str] | None]] | None = None
                    ) -> tuple[dict[str, list[list[float]]], dict[str, list[list[float]]]]:
    """@brief (trusted, suspect): each name -> [[entry_idx, value], ...], sparse.

    Untrusted points (@p skip, from `_untrusted_cells`) stay off the LINE: a quarter of
    the board stepping at one commit reads as a regression at that commit, and it was the
    machine. They are no longer dropped, though (2026-10-07). On 2026-10 almost every run
    carried the run-level flag, so dropping them left the trend board mostly holes. They
    go to `suspect`, which the trend view draws as a hollow ring at the measured value,
    off the line and named in the tooltip. A flagged run hidden whole puts every row
    there; one hidden in part, only the rows `host_guard` hides. A series with only
    suspect points is still listed in `trusted`, with no points, so its card shows it.
    """
    skip = skip or {}
    out: dict[str, list[list[float]]] = {}
    sus: dict[str, list[list[float]]] = {}
    for i, e in enumerate(entries):
        rows = skip[i][1] if i in skip else set()
        for b in e.get("benches", []):
            try:
                pt = [i, float(b["value"])]
            except (KeyError, TypeError, ValueError):
                continue
            if rows is None or b.get("name") in rows:
                sus.setdefault(b["name"], []).append(pt)
                out.setdefault(b["name"], [])
            else:
                out.setdefault(b["name"], []).append(pt)
    return out, sus


def _first_line(msg: str, limit: int = 72) -> str:
    ln = (msg or "").splitlines()[0] if msg else ""
    ln = ln.replace("<", "&lt;").replace(">", "&gt;")
    return ln[: limit - 1] + "…" if len(ln) > limit else ln


def _family_sources(samples: list[str]) -> list[str]:
    """@brief The bench source a family's series come from, as a repo-relative path.

    Resolved through INSTRUMENT_SOURCES rather than a second per-family field. That
    table already maps series-name patterns to the files that produce them — it is what
    puts the "instrument changed" markers on these charts — so a separate `src=` per
    family would be a duplicate free to disagree with it. One list, two uses.

    Takes REAL matched series names, never the family's own pattern: two families begin
    with a regex construct rather than a literal (`^(pool|heap)alloc-mt`, and an
    `eptype-` pattern carrying a negative lookbehind), so pattern-probing silently
    resolved 20 of 22 and would have quietly dropped the link on exactly the two
    families whose names are hardest to guess from the chart.

    Returns EVERY distinct source, not the first: the libtracer-vs-Zenoh family draws two
    engines from two different harnesses, and naming only one would credit a chart to code
    that produced half of it.
    """
    out: list[str] = []
    for sample in samples:
        for pat, srcs in INSTRUMENT_SOURCES:
            if re.match(pat, sample) and srcs[0] not in out:
                out.append(srcs[0])
                break
    return out


def _host_meta(entries: list[dict]) -> dict:
    """@brief The host descriptor a store's points were measured on, if it records one.

    benchmark-action carries a free-form `extra` string per bench. The bench-local
    store puts the HOST descriptor there (`studio · pinned cpu2 · <cpu> · …`) on every
    point, because that store's whole claim is "same silicon every point" and a reader
    must be able to check it. The hosted store records no `extra` at all, so this
    returns {} there and the tooltip gains nothing.

    Emitted as ONE string per suite when every point agrees (`host`), and only as a
    per-entry list (`hosts`) when they do not — a per-POINT copy would repeat a ~110-char
    descriptor 368 times per entry and dominate the blob for zero added information.
    """
    def esc(s: str) -> str:
        # The descriptor is free-form store text rendered into the tooltip's innerHTML —
        # same escaping the commit subject already gets in _first_line.
        return s.replace("<", "&lt;").replace(">", "&gt;")

    per_entry: list[str] = []
    for e in entries:
        vals = {esc(b["extra"]) for b in e.get("benches", []) if b.get("extra")}
        # More than one descriptor in one entry is not a fault to hide: the runner
        # changed mid-run, and the reader should see both rather than one of them.
        per_entry.append(" / ".join(sorted(vals)))
    if not any(per_entry):
        return {}
    uniq = {h for h in per_entry if h}
    if len(uniq) == 1:
        return {"host": next(iter(uniq))}
    return {"hosts": per_entry}


def build(data: dict, colors: dict[str, int] | None = None, same_pass: bool = True,
          steps: bool = False) -> dict:
    """@brief Assemble the chart payload perf_history.js draws.

    Returns {"suites": {key: {shas, msgs, releases}}, "charts": [...]} — each
    chart carries its family's series as sparse [entry_idx, value] point lists,
    a global per-label color index (same label == same color on every chart),
    and, for numeric-parameter families, the parameter axis meta + per-series
    numeric parameter value (pv) that unlocks the sweep/heatmap/3D views.

    `colors` is the label -> color-index map, passed IN so two stores charted on the
    same page (the hosted store and the bench-local one, switched by the page's source
    selector) agree on it. Built independently, "fan 8" would be one color before the
    switch and another after it, and the switch would read as a data change.

    `same_pass` says whether both arms of a paired point were measured in ONE pass on one
    machine. Only then is the zenoh ÷ libtracer quotient a comparison, so only then does a
    paired family carry its `ratio` view. bench-local is same-pass; the hosted store (best of
    three runners per series) is not, and is built with `same_pass=False` (#1769).

    `steps` attaches each series' sustained steps (`step_detect.find_steps`) as
    `"steps": [[entry_idx, before, after], ...]`, which the trend view marks. The detector
    reads the row's EVERY point, contaminated ones included (see `step_detect` for why),
    so it is fed from the unfiltered store rather than the drawn points. Only bench-local
    is built with it: on the hosted store consecutive points swing by up to ~50%, so a
    per-row threshold there would sit above every step worth reporting (#1770).
    """
    suites: dict[str, dict] = {}
    suite_series: dict[str, dict[str, list[list[float]]]] = {}
    suite_sus: dict[str, dict[str, list[list[float]]]] = {}
    suite_rows: dict[str, dict[str, dict]] = {}  # unfiltered rows, for the step detector
    for suite_name, entries in data.get("entries", {}).items():
        if not entries:
            continue
        k = _suite_key(suite_name)
        # Resolved once per suite: the same map decides which points the series omit
        # and which samples the page names as skipped, so the gap in the line and the
        # explanation for it can never disagree.
        untrusted = _untrusted_cells(entries)
        suites[k] = {
            "shas": [e.get("commit", {}).get("id", "")[:7] for e in entries],
            "msgs": [_first_line(e.get("commit", {}).get("message", "")) for e in entries],
            "releases": release_annotations(entries),
            # Markers for commits where the INSTRUMENT changed. Computed per suite over
            # the series that suite actually carries, so a bench_forward_demux edit does
            # not annotate the in-process charts. See instrument_annotations.
            "instruments": instrument_annotations(
                sorted({b.get("name", "") for e in entries for b in e.get("benches", [])}),
                entries),
            # Sample index -> why it is not drawn. Carried into the payload so the gap
            # is explained where it appears instead of reading as missing data. A flagged
            # run that is drawn in part is listed under `partial`, with the number of its
            # rows hidden (#1890).
            "contaminated": {str(i): r for i, (r, rows) in untrusted.items() if rows is None},
            "partial": {str(i): len(rows) for i, (_, rows) in untrusted.items() if rows},
            **_axis_meta(entries),
            **_host_meta(entries),
        }
        suite_series[k], suite_sus[k] = _series_by_name(entries, untrusted)
        if steps:
            suite_rows[k] = step_detect.rows_of(entries)

    if colors is None:
        colors = {}
    charts: list[dict] = []
    seen: list[str] = []  # one real series name per family, for source resolution

    def collect(fam: dict, names: dict, pat: str | None, suite: str) -> list[dict]:
        """@brief The family's series within one metric's suite, or [] if it has none there.

        Returns fewer than two entries as [] on purpose: a single line is not a
        comparison, and a card offering a metric that draws one line is worse than a
        card that does not offer it.
        """
        rat = fam.get("ratio")
        picked: list[tuple] = []  # (sort_key, label, pv, pts, ratio_meta, name)
        if "names" in fam:  # explicit fixed list (heap/memory probes, not point-swept)
            for i, (name, label) in enumerate(fam["names"]):
                if name in names:
                    seen.append(name)
                    picked.append((i, label, None, names[name], None, name))
        else:
            for name in names:
                m = re.match(pat, name)
                if not m:
                    continue
                seen.append(name)
                key = fam["key"](m)
                pv = key if isinstance(key, float) else None
                # A paired family carries, per series, which ARM of the quotient it is,
                # the shape it pairs on, and the numeric parameter the ratio view sweeps.
                rm = (dict(arm=rat["arm"](m), rk=rat["shape"](m), rpv=rat["pv"](m))
                      if rat else None)
                picked.append((key, fam["label"](m), pv, names[name], rm, name))
        picked.sort(key=lambda t: (t[0],) if not isinstance(t[0], str) else (float("inf"), t[0]))
        if len(picked) < fam.get("min_series", 2):
            return []
        out = []
        rows = suite_rows.get(suite, {})
        for _, label, pv, pts, rm, name in picked:
            # Color is global BY LABEL across every chart and every metric, so "fan 8"
            # is one color everywhere — switching metric must not reshuffle the legend.
            ci = colors.setdefault(label, len(colors))
            s = {"label": label, "ci": ci, "pts": pts}
            sus = suite_sus.get(suite, {}).get(name)
            if sus:
                s["sus"] = sus
            if pv is not None:
                s["pv"] = pv
            if rm is not None:
                s.update(rm)
            if name in rows:
                found = step_detect.find_steps(rows[name]["pts"])
                if found:
                    s["steps"] = [[st["i"], st["before"], st["after"]] for st in found]
            out.append(s)
        return out

    for fam in FAMILIES:
        variants: list[dict] = []
        del seen[:]
        if "names" in fam:
            # A fixed-name probe family names whole series itself, so there is no metric
            # suffix to vary — it carries exactly the one it declares.
            series = collect(fam, suite_series.get(fam["suite"], {}), None, fam["suite"])
            if series:
                variants.append({"name": fam.get("metric", fam["ylabel"]), "suite": fam["suite"],
                                 "fmt": fam["fmt"], "ylabel": fam["ylabel"], "series": series})
        else:
            for met in METRICS:
                series = collect(fam, suite_series.get(met["suite"], {}),
                                 fam["pat"] + " " + met["name"] + "$", met["suite"])
                if series:
                    variants.append({"name": met["name"], "suite": met["suite"],
                                     "fmt": met["fmt"], "ylabel": met["ylabel"],
                                     "blurb": met["blurb"], "series": series})
        if not variants:
            continue
        first = variants[0]
        src = _family_sources(seen)
        chart = {"id": fam["id"], "section": fam.get("section", "other"),
                 "title": fam["title"], "cond": fam["cond"], "log": fam["log"],
                 "src": src or None,
                 "metrics": variants,
                 # The active-metric fields are mirrored at the top level so a renderer
                 # that never switches metric reads exactly what it read before.
                 "suite": first["suite"], "fmt": first["fmt"], "ylabel": first["ylabel"],
                 "series": first["series"]}
        if "px" in fam and all(all("pv" in s for s in v["series"]) for v in variants):
            chart["px"] = fam["px"]
        # The ratio view is offered only when BOTH arms of at least one shape survived into
        # every metric — a card advertising a quotient it cannot compute is worse than a
        # card without the toggle.
        if same_pass and "ratio" in fam and all(
                {s["rk"] for s in v["series"] if s.get("arm") == "num"}
                & {s["rk"] for s in v["series"] if s.get("arm") == "den"}
                for v in variants):
            chart["ratio"] = {"label": fam["ratio"]["label"], "px": fam["ratio"]["px"]}
        charts.append(chart)
    return {"suites": suites, "charts": charts}


# ---------------------------------------------------------------------------
# emission
# ---------------------------------------------------------------------------
# The noise band's default trailing window, in recorded points (#1848). The page script
# owns the band; this mirrors its `BAND_N` for the chart note, and a test keeps them equal.
BAND_N = 10


def _assets() -> tuple[str, str]:
    """@brief The committed chart CSS + JS, read at generate time to be INLINED
    (same reasoning as render_compare._assets: performance.md renders one
    directory deep, so a relative _static href would 404; inlining is
    path-independent and keeps the page self-contained — no CDN)."""
    static = REPO / "docs" / "_static"
    return (static / "perf_history.css").read_text(), (static / "perf_history.js").read_text()


def _source_selector(local_ok: bool, why: str) -> str:
    """@brief The two-way store selector that heads every chart block.

    The page charts TWO stores that answer different questions — the GitHub-hosted
    series (portability envelope, best-across-three-runners) and the bench-local series
    (absolute trend, one pinned host). They must never be drawn on the same axes, so the
    control is a selector rather than an overlay: one store at a time, switched in place.

    `local` (bench-local) is the default and comes first, because it is the trend
    instrument: one pinned CPU, both arms of each point from the same pass. The hosted
    store's consecutive points swing by up to about 50% (bimodal — two runner machine
    types), and a 2x step in one row, such as the 2026-10-01 1 KiB LKV heap regression
    (27 -> 54 ns on bench-local), disappears in that noise (#1769). Hosted stays one click
    away, labelled as what it is: the portability envelope.

    When the bench-local store is unreachable at generate time (a fork with no
    `gh-pages`, an offline build) its button renders DISABLED and carries `why` as its
    title, rather than vanishing — a control that silently disappears reads as "this
    page has one store", which is false — and the hosted button starts selected.

    The selector carries the TREND caveat beside it because this is the one element that
    heads every chart block on the page, so it is the only place a caveat about banked
    series is guaranteed to sit next to one. A banked point and its banked baseline can
    come from different machines under different load, and the quotient of two such
    absolutes is drift, not a verdict: a rolling drift check once warned +300 % on a point
    whose interleaved same-runner A/B, on the identical commit, read 1.02x. Cross-run
    series are read as trends; the paired same-runner A/B is what gates.
    """
    if local_ok:
        lattr, hon = ' title="one pinned self-hosted CPU, both arms of each point from the same ' \
            'pass — the trend instrument (default)"', ""
        lon = " on"
    else:
        lattr, hon, lon = f' disabled title="{why}"', " on", ""
    return (
        '<div class="ph-srcsel" role="group" aria-label="benchmark data source">'
        '<span class="ph-srclab">source</span>'
        f'<button type="button" class="ph-srcbtn{lon}" data-src="local"{lattr}>'
        'bench-local · trend</button>'
        f'<button type="button" class="ph-srcbtn{hon}" data-src="hosted"'
        ' title="GitHub-hosted runners, best of three per series — points swing up to ~50%;'
        ' read as a portability envelope, not a trend">'
        'GitHub-hosted · portability envelope</button>'
        '<span class="ph-srcnote" title="A banked point and its baseline can come from '
        'different machines under different load; a rolling drift check once read +300% on '
        'a point whose same-runner interleaved A/B, at the identical commit, read 1.02x.">'
        'cross-run series are a TREND instrument — the paired same-runner A/B is the gate'
        '</span>'
        '</div>')


# Where the history page finds the files `html_blocks` writes: `docs/_static/perf/`, which
# Sphinx copies to `_static/perf/`, one directory above the page (`docs/`).
DATA_URL = "../_static/perf/"


def html_blocks(data: dict, local: dict | None = None
                ) -> tuple[dict[str, str], dict[str, str]]:
    """@brief One MyST raw-html chart block per SECTION, keyed by section name.

    The page places each block under the chapter it belongs to, so a chart sits
    next to the prose that explains it instead of all thirty-odd landing in one
    undifferentiated grid. Every block is the SAME renderer with the SAME payload
    schema — that uniformity is the point: a reader who learns to read one chart
    can read all of them.

    Two things must stay whole across the split:

    - the **color index** is global (assigned in `build`), so "fan 8" is one
      color on every chart in every section;
    - the **suite metadata** (commit shas, release markers, instrument markers)
      is repeated into each block, because a block must be independently
      renderable — a section whose axis data was emitted elsewhere would draw
      no axes at all.

    These blocks carry NO assets. The renderer is emitted once by
    `assets_block()`, which the page emits unconditionally — because these blocks
    are conditional (no store, malformed store, no chartable family all yield
    `{}`) and the comparison block is not, so hanging the only copy of the engine
    off one of them left the comparison charts undrawn whenever the store was
    unreachable. An offline build, a fork PR with no `gh-pages`, and a malformed
    store are all documented-normal conditions, so that is not a corner.

    `local` is the bench-local store (one pinned self-hosted CPU) — the DEFAULT view and
    the only same-pass one, so it alone is built with the ratio view (#1769). Neither
    payload is embedded (#3426): inlined, the stores made the page 34 MB and drew nothing
    until all of it had parsed. Returns (blocks, files): each block names its section's
    file per store, and `files` maps a file name under `DATA_URL` to its JSON text. The
    commit metadata (shas, subjects, releases, markers) is one file per store, shared by
    every section, instead of a copy in each. Both are built through
    the same `build()` with a SHARED color map, so switching store keeps every legend
    color put. A section the second store has no chart for still gets an (empty) payload,
    so the selector can say "no bench-local data for this chapter yet" instead of drawing
    an empty axis.

    Each store is first put on ONE commit axis (@ref align_store, #1801), so every trend
    chart of a store shares the same domain and tick spacing whichever suite it draws.
    """
    # bench-local, the trend instrument, is drawn on `main`'s own axis: a slot per
    # first-parent commit, carried forward or marked where it has no point. The hosted
    # store keeps its stored axis; it is the portability envelope, not a trend.
    data, local = align_store(data), onto_main_axis(align_store(local))
    colors: dict[str, int] = {}
    # bench-local is built FIRST so the shared color map is assigned in the default view's
    # order; the hosted store is built without the ratio view (not same-pass).
    lpayload = build(local, colors, same_pass=True, steps=True) if local else None
    payload = build(data, colors, same_pass=False) if data else {"suites": {}, "charts": []}
    if not payload["charts"] and not (lpayload and lpayload["charts"]):
        return {}, {}
    for built, store in ((payload, data), (lpayload, local)):
        if built and store:
            stamp_dates(built, store)
    # Section ORDER follows the bench-local store (the default view); a section only the
    # hosted store carries is appended rather than dropped.
    sections = list(dict.fromkeys([c["section"] for c in (lpayload or {"charts": []})["charts"]]
                                  + [c["section"] for c in payload["charts"]]))
    out: dict[str, str] = {}
    files: dict[str, str] = {}

    def put(name: str, obj) -> str:
        files[name] = json.dumps(obj, separators=(",", ":"))
        return DATA_URL + name

    hsuites = put("suites-hosted.json", payload["suites"])
    lsuites = put("suites-local.json", lpayload["suites"]) if lpayload else ""
    for sec in sections:
        charts = [c for c in payload["charts"] if c["section"] == sec]
        hattr = f' data-src="{put(f"{sec}-hosted.json", {"charts": charts})}" data-suites="{hsuites}"'
        if lpayload is None:
            lattr = ""
        else:
            lcharts = [c for c in lpayload["charts"] if c["section"] == sec]
            # `bands` turns on the trailing-window noise band (#1848), on this payload only:
            # every bench-local point shares one host, so a band there is the row's own
            # noise. On the hosted store it would mostly measure the runner mix.
            lsrc = put(f"{sec}-local.json", {"charts": lcharts, "bands": True})
            lattr = f' data-src="{lsrc}" data-suites="{lsuites}"'
        # Count every metric variant, not just the active one: the card carries all
        # four, and reporting only the default understates the block by ~4x. The count
        # describes the store the page opens on — bench-local when it was embedded.
        shown = charts if lpayload is None else lcharts
        nser = sum(len(v["series"]) for c in shown for v in c["metrics"])
        sel = _source_selector(
            lpayload is not None,
            "the bench-local store was not reachable when this page was generated")
        out[sec] = f""":::{{raw}} html
<div class="ph-hist ph-sourced">
  {sel}
  <p class="ph-note"><span class="ph-count">{len(shown)} family charts \u00b7 {nser} series</span> \u00b7 x-axis = recorded
  <code>main</code> commits (oldest \u2192 newest) \u00b7 \U0001f3f7 dashed verticals mark release
  tags (<b>\u2248</b> = tag commit itself is not a recorded point; marker sits at the nearest
  following recorded commit) \u00b7 \U0001f527 dotted verticals mark commits where the BENCH
  changed \u2014 points either side of one are not comparable. Each card carries every METRIC that point\n  recorded \u2014 <b>p50</b> / <b>p99</b> / <b>ns per delivery</b> / <b>throughput</b> / <b>instructions</b> and <b>core cycles per op</b> \u2014 pick one under the title; where a row recorded the counts, its trend stacks p50, cycles and instructions per op on one commit axis (instructions per op is the figure the per-PR gate decides on). Families with a numeric parameter\n  axis also offer <b>trend</b> / <b>sweep</b> / <b>heatmap</b> / <b>3D</b> views \u2014 same data,\n  three axes (commit \u00d7 parameter \u00d7 value), over a selectable <b>commit range</b>. The paired\n  libtracer-vs-Zenoh cards add a <b>ratio</b> toggle on <b>bench-local</b>: both engines run in the\n  same pass on one pinned CPU, so their per-commit quotient cancels runner speed and is the\n  comparison to read across a long history. The hosted store keeps the best runner per series,\n  so its two arms need not share a pass and its cards carry no ratio. On <b>bench-local</b>, a\n  <b>\u25b2</b> / <b>\u25bc</b> on a trend line marks a sustained <b>step</b> (the row moved past its own\n  noise threshold and held for {step_detect.HOLD_POINTS} points), at the first commit that measured the new level.\n  Also on <b>bench-local</b>, a trend line carries a <b>noise band</b>: over each series' last N recorded points\n  (default {BAND_N}, picked per card) the p10\u2013p90 is shaded and min/max drawn faint, and the legend and\n  tooltip give the window's coefficient of variation, so a dip can be read against the row's own\n  noise. A series with fewer than N points gets no band.\n  Hover any chart for exact per-commit values.</p>
  <div class="ph-grid ph-charts"></div>
  <script type="application/json" class="ph-data"{hattr}></script>
  <script type="application/json" class="ph-data-local"{lattr}></script>
</div>
:::"""
    return out, files


def assets_block() -> str:
    """@brief The chart CSS + JS, inlined once for the whole page.

    Emit this UNCONDITIONALLY and exactly once. It is separate from the chart
    blocks because those are conditional and the comparison block is not: when
    the history store is unreachable there are no history blocks, and if the
    engine rode along with one of them the comparison charts would silently
    render as an empty grid.

    Inlined rather than linked because `docs/conf.py` registers neither file in
    `html_css_files` / `html_js_files`, and `performance.md` renders one
    directory deep, so a relative `_static/` href would 404. Placement in the
    document does not matter: `perf_history.js` defers its bootstrap to
    `DOMContentLoaded` when the document is still parsing.
    """
    css, js = _assets()
    return f""":::{{raw}} html
<style>{css}</style>
<script>{js}</script>
:::"""


# ---------------------------------------------------------------------------
# one commit axis per store (#1801)
# ---------------------------------------------------------------------------
def align_store(data: dict | None) -> dict | None:
    """@brief The store with every suite on one shared commit axis: one slot per commit.

    benchmark-action banks the latency and throughput suites independently, so a store's
    suites drift apart: a run that emitted only one of them, or a re-run of a commit,
    adds a slot to one suite and not the other. On the hosted store the two suites were
    647 and 623 entries long, so a latency card and a throughput card drew the same
    history at different horizontal scales, and a re-run commit took two slots.

    The aligned store has, in every suite, one entry per distinct commit, in the order
    commits were first recorded in any suite. A re-run keeps its LAST entry (the newest
    measurement of that commit). A commit a suite never recorded gets an entry with no
    benches, so its series show a gap in that slot instead of compressing the axis. Every
    consumer downstream (series, release and instrument markers, contamination, host
    descriptors, the step detector) reads entry indices, so they all land on the shared
    axis with no change of their own.
    """
    if not data or not data.get("entries"):
        return data
    first: dict[str, tuple] = {}  # sha -> (first run date, discovery order)
    for entries in data["entries"].values():
        for e in entries:
            sha = e.get("commit", {}).get("id", "")
            if sha and sha not in first:
                first[sha] = (e.get("date") or 0, len(first))
    order = sorted(first, key=lambda sha: first[sha])
    commits: dict[str, dict] = {}
    out = {k: v for k, v in data.items() if k != "entries"}
    out["entries"] = {}
    for name, entries in data["entries"].items():
        last = {}
        for e in entries:
            sha = e.get("commit", {}).get("id", "")
            if sha:
                last[sha] = e
                commits.setdefault(sha, e["commit"])
        if not last:
            out["entries"][name] = entries
            continue
        out["entries"][name] = [last.get(sha) or {"commit": commits.get(sha, {"id": sha}),
                                                  "benches": []} for sha in order]
    # A placeholder made before a later suite revealed the commit's metadata gets it now.
    for entries in out["entries"].values():
        for e in entries:
            if not e["benches"] and "message" not in e["commit"]:
                e["commit"] = commits.get(e["commit"].get("id", ""), e["commit"])
    return out


# The inputs perf-local.yml builds and measures: its `paths:` filter, and the density
# leg's git-log pathspec. A first-parent `main` commit that touched none of them built
# byte-identical bench binaries to its nearest ancestor that did. test_render_history
# checks this against the workflow file, so the three lists cannot drift apart.
BENCH_PATHS = ["cpp/core", "cpp/links", "cpp/platform", "cpp/bench", ".github/workflows/perf-local.yml"]


def _git_lines(*args: str) -> list[str] | None:
    """@brief A git command's stdout lines in the repository, or None when it fails."""
    try:
        p = subprocess.run(["git", *args], capture_output=True, text=True, cwd=REPO,
                           timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return p.stdout.splitlines() if p.returncode == 0 else None


def _main_history() -> tuple[list[tuple[str, str, str]], set[str]] | None:
    """@brief (first-parent `main`, oldest first, as (sha, iso date, subject); the shas
    that touched `BENCH_PATHS`), or None without a usable history.

    `origin/main` where it resolves, so a pull request's docs build draws the axis of
    `main` and not of its own merge commit; HEAD otherwise (a local checkout).
    """
    ref = "origin/main" if _git_lines("rev-parse", "--verify", "-q", "origin/main") else "HEAD"
    log = _git_lines("log", "--first-parent", "--reverse", "--format=%H%x09%cI%x09%s", ref)
    files = _git_lines("log", "--first-parent", "--format=@%H", "--name-only", ref, "--",
                       *BENCH_PATHS)
    if not log or files is None:
        return None
    hist = []
    for ln in log:
        f = ln.split("\t", 2)
        if len(f) == 3:
            hist.append((f[0], f[1], f[2]))
    # A commit whose bench-input change is Markdown only (a release merge edits nothing in
    # cpp/core/ but cpp/core/CHANGELOG.md) builds the same binaries, so it is not a new version.
    touched, sha = set(), ""
    for ln in files:
        if ln.startswith("@"):
            sha = ln[1:]
        elif ln.strip() and not ln.endswith(".md"):
            touched.add(sha)
    return hist, touched


def onto_main_axis(data: dict | None, history=None) -> dict | None:
    """@brief The aligned store on `main`'s axis: one slot per first-parent commit.

    The stored axis had a slot only per MEASURED commit, so a commit the `paths:` filter
    skipped, a run the busy-host guard skipped and a run a newer push superseded all
    vanished without a trace, and a backfilled point landed at the end of the axis. From
    2026-09-23 to 2026-10-07, 144 commits reached `main` and 48 had a point.

    Each first-parent commit from the store's first one to the tip of `main` gets a
    slot. A commit with no stored point gets an empty entry carrying `axis`:

    - `{"same_as": sha}` when a commit with the SAME bench inputs (no commit changing a
      non-Markdown file under `BENCH_PATHS` between them) has a point: the binaries are identical, so the page
      carries that point forward, marked "no code change, same as <sha>". The nearest
      earlier such point wins, else the nearest later one.
    - `{"unmeasured": reason}` otherwise: its code changed and was never measured, or
      its run is still pending at the tip.

    A stored commit that is not on the first-parent line keeps its place after the
    stored commit before it. Without a git history (a fork, a shallow clone) the store
    is returned unchanged. @p history is (`_main_history`'s value), injected for tests.
    """
    if not data or not data.get("entries"):
        return data
    got = history if history is not None else _main_history()
    if not got:
        return data
    hist, touched = got
    suites = data["entries"]
    first = next(iter(suites.values()))
    stored = [e.get("commit", {}).get("id", "") for e in first]
    pos = {sha: i for i, (sha, _, _) in enumerate(hist)}
    on_main = [pos[s] for s in stored if s in pos]
    if not on_main:
        return data
    span = hist[min(on_main):]
    # The code version of every commit: the nearest first-parent ancestor (itself
    # included) that touched the bench inputs. Walked over the WHOLE history, so the
    # first slot of the span knows its version too.
    version: dict[str, str] = {}
    cur = ""
    for sha, _, _ in hist:
        if sha in touched or not cur:
            cur = sha
        version[sha] = cur
    axis = [sha for sha, _, _ in span]
    # Off-line stored commits go after the stored commit before them.
    prev = None
    for s in stored:
        if s in pos:
            prev = s
        elif s:
            at = axis.index(prev) + 1 if prev in axis else 0
            while at < len(axis) and axis[at] not in pos:
                at += 1  # after any earlier off-line commit already placed there
            axis.insert(at, s)
            version[s] = s
    meta = {sha: (date, subj) for sha, date, subj in span}
    out = {k: v for k, v in data.items() if k != "entries"}
    out["entries"] = {}
    for name, entries in suites.items():
        by = {e.get("commit", {}).get("id", ""): e for e in entries}
        groups: dict[str, list[int]] = {}  # code version -> measured slots, ascending
        for j, sha in enumerate(axis):
            if by.get(sha, {}).get("benches"):
                groups.setdefault(version.get(sha, sha), []).append(j)
        last_measured = max((js[-1] for js in groups.values()), default=-1)
        rows = []
        for j, sha in enumerate(axis):
            e = by.get(sha)
            if e and e.get("benches"):
                rows.append(e)
                continue
            date, subj = meta.get(sha, ("", ""))
            commit = (e or {}).get("commit") or {"id": sha, "message": subj, "timestamp": date}
            same = groups.get(version.get(sha, sha), [])
            before = [x for x in same if x < j]
            if same:
                axis_note = {"same_as": axis[before[-1] if before else same[0]]}
            elif j > last_measured:
                axis_note = {"unmeasured": "not measured yet: its perf-local run has not "
                                           "banked a point"}
            else:
                axis_note = {"unmeasured": "not measured: cpp/core/ or cpp/bench/ changed here and "
                                           "no perf-local run banked a point"}
            rows.append({"commit": commit, "benches": [], "axis": axis_note})
        out["entries"][name] = rows
    return out


def _axis_meta(entries: list[dict]) -> dict:
    """@brief A suite's carried-forward and unmeasured slots (`onto_main_axis`).

    `carried` maps a slot to `[source slot, source short sha]`, the point it repeats;
    `unmeasured` maps a slot to why it has none. Both are keyed by the slot index as a
    string, like `contaminated`.
    """
    idx = {e.get("commit", {}).get("id", ""): i for i, e in enumerate(entries)
           if e.get("benches")}
    carried, unmeasured = {}, {}
    for i, e in enumerate(entries):
        note = e.get("axis") or {}
        if note.get("same_as") in idx:
            carried[str(i)] = [idx[note["same_as"]], note["same_as"][:7]]
        elif "unmeasured" in note:
            unmeasured[str(i)] = note["unmeasured"]
    out = {}
    if carried:
        out["carried"] = carried
    if unmeasured:
        out["unmeasured"] = unmeasured
    return out


def stamp_dates(payload: dict, store: dict) -> None:
    """@brief Give each suite of a built payload its commits' dates, for the hover label.

    Read from the commit timestamp (``YYYY-MM-DD``), not the run date: the axis is one
    slot per commit, so the point is labelled with when that commit landed.
    """
    for name, entries in store.get("entries", {}).items():
        suite = payload["suites"].get(_suite_key(name))
        if suite is not None:
            suite["dates"] = [str(e.get("commit", {}).get("timestamp", ""))[:10]
                              for e in entries]
