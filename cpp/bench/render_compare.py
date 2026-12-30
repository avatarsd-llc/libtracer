#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Render the libtracer-vs-Zenoh comparison as an interactive, absolute-value chart
block for the Performance docs page (and a plain-text table for a PR comment).

Input is the combined ``RESULT`` stream from ``bench_libtracer grid`` +
``bench_zenoh grid`` (the mode-tagged 12-field line in bench_common.hpp), plus the
``RESULT_TAIL`` companion line the two-process transport benches emit for their paced
one-way probes — p999, worst sample, sample count, and the accumulator's own verdict on
whether that count backs a p999 at all. We plot
ABSOLUTE measured values — throughput / latency / bandwidth vs fan-out, payload,
and topic count — with libtracer and Zenoh as two series on shared axes. No speed-up
ratios and no prose claim that isn't a measured point: every "reading" under a chart
is computed from the data's own endpoints at render time.

Two series on shared axes is the default, not a rule: a sweep whose two arms are not the
SAME OPERATION gets one arm, because a shared axis is itself a claim of comparability.
The topic-count pair was that case until #1910: its Zenoh grid arm published through a
declared handle while libtracer's resolves an address per publish. Both now resolve per
operation (see the comment in ``build``), so it charts both engines again.

The charts are emitted in the SAME payload shape as cpp/bench/render_history.py and drawn
by the SAME renderer (``docs/_static/perf_history.js``) — one chart idiom for the whole
Performance page. The only difference is the x-axis: a history chart's x is a recorded
commit, a comparison chart's x is the swept parameter, which the payload declares as
``xkind: "param"``. There is deliberately no second chart engine.

  cat results.tsv | python3 cpp/bench/render_compare.py --html      # the docs block
  cat results.tsv | python3 cpp/bench/render_compare.py --md        # a markdown table (PR comment)

Stdlib only.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys

REF_SIZE = 64  # the fixed payload for the fan-out / topic sweeps (must be a kGridSizes point)


# ---- formatters (mirror perf_history.js so the PR table and the axes read identically) ----
def f_rate(v: float) -> str:
    if v >= 1e6:
        return f"{v/1e6:.1f} M" if v < 1e7 else f"{v/1e6:.0f} M"
    if v >= 1e3:
        return f"{v/1e3:.0f} k"
    return f"{v:.0f}"


def f_ns(v: float) -> str:
    if v >= 1e6:
        return f"{v/1e6:.1f} ms" if v < 1e7 else f"{v/1e6:.0f} ms"
    if v >= 1e3:
        return f"{v/1e3:.1f} µs" if v < 1e4 else f"{v/1e3:.0f} µs"
    return f"{v:.0f} ns"


def f_bytes(v: int) -> str:
    return f"{v//1024} KB" if v >= 1024 else f"{v} B"


def f_mb(v: float) -> str:
    return f"{v/1000:.1f} GB/s" if v >= 1000 else f"{v:.0f} MB/s"


def f_count(v: int) -> str:
    return f"{v//1000}k" if v >= 1000 else f"{v}"


def parse(text: str) -> list[dict]:
    """@brief The combined stream -> one dict per measured point, tail folded in.

    Two tags are read, not one. ``RESULT`` carries the twelve historical columns;
    ``RESULT_TAIL`` (bench_common.hpp ``emit_tail``) carries the same point's p999,
    worst sample, sample count and the instrument's own adequacy flag. They ride
    separate lines because five parsers gate on the RESULT line's exact arity and a
    thirteenth column would make all five match ZERO rows — silently, since a table
    that renders empty looks like "nothing measured", not like a broken parser.

    Both tags happen to be twelve fields wide, so the arity test alone does NOT
    separate them; the tag test does, which is why the branch below is on ``f[0]``
    and the width check is shared.

    The join is on the full ``(system, mode, size, fanout, endpoints)`` key the two
    lines share, so a tail can never attach to the wrong point. Points with no tail
    line — every in-process row today, since only the two-process net bench emits one —
    keep zeroed tail fields and ``tail_ok=False``, which is what stops them being
    charted as a tail of zero nanoseconds.
    """
    rows: list[dict] = []
    keys: list[tuple] = []
    tails: dict[tuple, dict] = {}
    for line in text.splitlines():
        f = line.rstrip("\n").split("\t")
        # run_compose.sh's per-point loss line (#3424): `COMPOSE_LOSS engine K sent=N
        # observed=N loss=F`, where sent is the values the publisher sent and observed the
        # values the receiver counted. It joins the point's compose-udp row as `delivered`,
        # a whole percent floored in integers: a float floor of 100 * 29 / 100 prints 28.
        if f[0] == "COMPOSE_LOSS" and len(f) == 6:
            kv = dict(x.split("=", 1) for x in f[3:])
            sent, seen = int(kv["sent"]), int(kv["observed"])
            tails.setdefault((f[1], "compose-udp", f[2]), {})["delivered"] = (
                100 * seen // sent if sent > 0 else 0)
            continue
        if len(f) != 12:
            continue
        key = (f[1], f[2], f[3], f[4], f[5])
        if f[0] == "RESULT":
            rows.append(dict(sys=f[1], mode=f[2], size=int(f[3]), fan=int(f[4]), ep=int(f[5]),
                             pub=float(f[6]), deliv=float(f[7]), mbps=float(f[8]),
                             p50=float(f[9]), p99=float(f[10]), mean=float(f[11]),
                             p999=0, lat_max=0, lat_n=0, tail_ok=False))
            keys.append(key)
        elif f[0] == "RESULT_TAIL":
            tails[key] = dict(lat_n=int(f[6]), p999=int(f[9]), lat_max=int(f[10]),
                              tail_ok=f[11] == "1")
    for row, key in zip(rows, keys):
        row.update(tails.get(key, {}))
        if row["mode"] == "compose-udp":
            row.update(tails.get((row["sys"], row["mode"], str(row["fan"])), {}))
    return rows


def _series(rows, sys, mode, fixed, axis, cols):
    """Sorted [ [axis, *cols] ] for one system/mode slice, deduped on the axis value."""
    sel = [r for r in rows if r["sys"] == sys and r["mode"] == mode
           and all(r[k] == v for k, v in fixed.items())]
    seen, out = set(), []
    for r in sorted(sel, key=lambda r: r[axis]):
        if r[axis] in seen:
            continue
        seen.add(r[axis])
        out.append([r[axis]] + [r[c] for c in cols])
    return out


def has_zenoh(rows) -> bool:
    return any(r["sys"] == "zenoh" for r in rows)


def tail_ready(rows: list[dict], mode: str) -> tuple[bool, str]:
    """@brief May this transport's p999 be charted, and if not, the reason to publish.

    A p999 is the order statistic at ``floor(0.999 * n)``, so the number of samples
    strictly above it is ``n - 1 - floor(0.999 * n)`` — three at n=4000, zero at
    n<=1000. Below the accumulator's own floor the figure is not an estimate of a tail,
    it is a draw from one, and charting it would put a line on this page that moves for
    reasons the code never touched.

    The floor itself is NOT duplicated here. `bench::kTailSampleFloor` lives in
    bench_common.hpp and the emitter already resolved the comparison into the
    ``tail_ok`` column, so this reads the verdict rather than re-deriving it; a change
    to the floor propagates without a second edit on the Python side. The observed
    sample count is quoted in the note only so a reader can see how far short it fell.

    Returns ``(chartable, why_not)`` — the reason is surfaced in the transport-coverage
    note, never swallowed, because an absent tail chart beside a present p50 chart
    otherwise reads as "this transport has no tail worth showing".
    """
    sel = [r for r in rows if r["mode"] == mode]
    if not sel:
        return False, ""
    if not any(r["lat_n"] for r in sel):
        return False, ("no <code>RESULT_TAIL</code> rows — the transport bench that produced "
                       "these numbers predates the tail instrument")
    short = sorted({r["lat_n"] for r in sel if not r["tail_ok"]})
    if short:
        counts = ", ".join(f"{n:,}" for n in short)
        return False, (f"p999 not charted — only {counts} paced probes per point, below the "
                       "accumulator's own adequacy floor, so the figure would be one of the "
                       "top few draws rather than an estimate of the tail (p50 and p99 are "
                       "unaffected and are charted)")
    return True, ""


# ---- history picker (#1771) -------------------------------------------------------------
# The in-process sweeps the bench-local store banks per commit, as chart id -> lines. Each
# line is (series key, store-name pattern with the swept value as its one group, metric,
# bytes-scaled). The pattern is the store spelling of the same (mode, fixed point) the
# live chart draws, and a line's two engines come from the SAME pass on the same pinned
# CPU, which is what lets a picked point be read as one comparison. "Bytes-scaled" turns
# deliveries/s into MB/s exactly as the bench does (`deliv_s * size / 1e6`), since the
# store banks the rate and not the bandwidth. The topic pair carries both engines: the
# store's `zenoh inproc-path` rows put by key, resolved per put, since #1809 (older points
# used a declared publisher, which is why that series steps there). The network charts
# have no entry: the store banks no `net-*` rows, so they stay single-pass.
_FAN = r"64B/fan(\d+)/1ep"
_PAY = r"(\d+)B/fan1/1ep"
HIST_SPECS: dict[str, list[tuple]] = {
    "ltz-tp-fan": [("libtracer", f"inproc {_FAN}", "throughput", False),
                   ("libtracer-deliver", f"inproc-deliver {_FAN}", "throughput", False),
                   ("zenoh", f"zenoh inproc {_FAN}", "throughput", False)],
    "ltz-lat-fan": [("libtracer", f"inproc {_FAN}", "p50 latency", False),
                    ("libtracer-deliver", f"inproc-deliver {_FAN}", "p50 latency", False),
                    ("zenoh", f"zenoh inproc {_FAN}", "p50 latency", False)],
    "ltz-tp-size": [("libtracer", f"inproc {_PAY}", "throughput", False),
                    ("zenoh", f"zenoh inproc {_PAY}", "throughput", False)],
    "ltz-mb-size": [("libtracer", f"inproc {_PAY}", "throughput", True),
                    ("zenoh", f"zenoh inproc {_PAY}", "throughput", True)],
    "ltz-lat-size": [("libtracer", f"inproc {_PAY}", "p50 latency", False),
                     ("zenoh", f"zenoh inproc {_PAY}", "p50 latency", False)],
    "ltz-tp-ep": [("libtracer", r"inproc-path 64B/fan1/(\d+)ep", "throughput", False),
                  ("zenoh", r"zenoh inproc-path 64B/fan1/(\d+)ep", "throughput", False)],
    "ltz-lat-ep": [("libtracer", r"inproc-path 64B/fan1/(\d+)ep", "p50 latency", False),
                   ("zenoh", r"zenoh inproc-path 64B/fan1/(\d+)ep", "p50 latency", False)],
}


def history(store: dict | None) -> dict | None:
    """@brief The bench-local store, reshaped into per-commit sweeps for the history picker.

    Returns ``{"picks": [...], "charts": {chart_id: {key: {"xs", "v"}}}}`` or None when the
    store is absent or banks none of the swept rows. ``picks`` is one entry per recorded
    commit, oldest first: short sha, subject line and, when a release tag resolves to that
    commit, its name (``≈`` when the tag commit is not itself recorded and the marker sits
    on the nearest following one, exactly as the history charts mark it). ``v[k]`` is the
    line's value at each ``xs`` for pick ``k``, or None where that pass recorded no value.

    Untrusted points are dropped through the same per-row rule the history charts use
    (#1890), so a picked point is never one the trend charts refuse to draw. Commits are keyed by full
    sha across the two suites (latency and throughput are banked separately), so a pick
    reads both from the same recorded pass.
    """
    if not store or not store.get("entries"):
        return None
    import render_history  # sibling; deferred so --md / --standalone stay git-free

    order: list[str] = []
    meta: dict[str, dict] = {}
    values: dict[str, dict[str, float]] = {}  # sha -> store name -> value
    for entries in store["entries"].values():
        skip = render_history._untrusted_cells(entries)
        rels = {r["i"]: ("≈ " if r["approx"] else "") + r["label"]
                for r in render_history.release_annotations(entries)}
        for i, e in enumerate(entries):
            sha = e.get("commit", {}).get("id", "")
            if not sha:
                continue
            if sha not in meta:
                order.append(sha)
                meta[sha] = {"sha": sha[:7],
                             "msg": render_history._first_line(e["commit"].get("message", ""))}
            if i in rels:
                meta[sha]["rel"] = rels[i]
            hidden = skip[i][1] if i in skip else set()
            if hidden is None:
                continue
            got = values.setdefault(sha, {})
            for b in e.get("benches", []):
                if b.get("name") in hidden:
                    continue
                try:
                    got[b["name"]] = float(b["value"])
                except (KeyError, TypeError, ValueError):
                    continue
    charts: dict[str, dict] = {}
    for cid, lines in HIST_SPECS.items():
        out: dict[str, dict] = {}
        for key, pat, metric, scaled in lines:
            rx = re.compile(f"^{pat} {re.escape(metric)}$")
            per: list[dict[int, float]] = []
            for sha in order:
                pts: dict[int, float] = {}
                for name, v in values.get(sha, {}).items():
                    m = rx.match(name)
                    if m:
                        x = int(m.group(1))
                        pts[x] = float(f"{v * x / 1e6 if scaled else v:.4g}")
                per.append(pts)
            xs = sorted({x for pts in per for x in pts})
            if xs:
                out[key] = {"xs": xs,
                            "v": [[pts.get(x) for x in xs] if pts else None for pts in per]}
        if out:
            charts[cid] = out
    if not charts:
        return None
    return {"picks": [meta[s] for s in order], "charts": charts}


def _attach_history(data: dict, hist: dict | None) -> None:
    """@brief Hang each chart's banked lines on it, labelled and colored like its live lines.

    A banked line carries the live chart's legend text and color index for the same key, so
    a picked commit is drawn in the idiom of the pass it replaces; a key the live pass did
    not draw (a deliver row this build skipped) takes the spelled-out default label.
    """
    if not hist:
        return
    names = {k: (lab, ci) for k, lab, ci in LINES}
    used = False
    for c in data["charts"]:
        banked = hist["charts"].get(c["id"])
        if not banked:
            continue
        live = {s["key"]: s for s in c["series"]}
        c["hist"] = [dict(key=k, label=live[k]["label"] if k in live else names[k][0],
                          ci=names[k][1], **banked[k])
                     for k, _, _ in LINES if k in banked]
        used = True
    if used:
        data["hist"] = {"picks": hist["picks"]}


# The engine is the LINE dimension here, exactly as fan-out or payload is the line
# dimension on a history chart. Labels are spelled out rather than keyed by system id
# so the legend reads as prose and so the write-vs-deliver distinction — the one that
# decides whether the Zenoh row is a fair counterpart — is visible on the chart itself
# instead of only in the prose above it.
LINES = [("libtracer", "libtracer — write (store+notify+deliver)", 0),
         ("libtracer-deliver", "libtracer — deliver-only (propagate)", 1),
         ("zenoh", "Zenoh — zenoh-c 1.10.0, peer mode (put)", 2)]


def build(rows: list[dict], hist: dict | None = None) -> dict:
    """Assemble the chart configs + raw table from measured rows.

    `hist` is @ref history's reshaped bench-local store; when given, each sweep it banks
    gains a history picker over it (#1771).
    """
    def two(mode, fixed, axis, col):
        return {sys: [[p[0], p[1]] for p in _series(rows, sys, mode, fixed, axis, [col])]
                for sys in ("libtracer", "zenoh")}

    def chart(cid, title, cond, series, x, fmt, ylabel, log, read, labels=None):
        """One chart in the render_history payload shape (see perf_history.js).

        `labels` overrides a line's legend text for one chart. A single global label per
        series key was fine while every chart drew the same operation; the topic-count
        pair draws a different one (a resolution inside every operation), and a curve whose
        legend understates what it measures is the exact failure the spelled-out labels
        exist to prevent.
        """
        out = []
        for key, label, ci in LINES:
            pts = series.get(key) or []
            if pts:
                out.append({"key": key, "label": (labels or {}).get(key, label), "ci": ci,
                            "pts": pts})
        if not out:
            return None
        return {"id": cid, "section": "zenoh", "suite": "compare", "xkind": "param",
                "title": title, "cond": cond, "fmt": fmt, "ylabel": ylabel, "log": log,
                "px": x, "series": out, "reading": read}

    fan = {"mode": "inproc", "fixed": {"size": REF_SIZE, "ep": 1}, "axis": "fan"}
    pay = {"mode": "inproc", "fixed": {"fan": 1, "ep": 1}, "axis": "size"}
    top = {"mode": "inproc-path", "fixed": {"size": REF_SIZE, "fan": 1}, "axis": "ep"}

    def reading(series, ffmt, unit_first="at fan-out 1", label_x=f_count):
        lt, zn = series.get("libtracer", []), series.get("zenoh", [])
        if not lt:
            return ""
        parts = [f"libtracer {ffmt(lt[0][1])} → {ffmt(lt[-1][1])}"]
        if zn:
            parts.append(f"Zenoh {ffmt(zn[0][1])} → {ffmt(zn[-1][1])}")
        return (f"Across the sweep ({label_x(lt[0][0])} → {label_x(lt[-1][0])}): "
                + "; ".join(f"<b>{p}</b>" for p in parts) + ".")

    def add_deliver(series, col):
        """The deliver-only (propagate) fan sweep as a third series next to the write
        row — same fixed point (REF_SIZE, ep=1), mode `inproc-deliver`."""
        dl = _series(rows, "libtracer", "inproc-deliver", {"size": REF_SIZE, "ep": 1},
                     "fan", [col])
        if dl:
            series["libtracer-deliver"] = [[p[0], p[1]] for p in dl]
        return series

    charts = []

    def add(*a, **kw):
        c = chart(*a, **kw)
        if c:
            charts.append(c)

    X_FAN = {"log": True, "fmt": "count", "label": "subscribers per topic (fan-out)"}
    X_SIZE = {"log": True, "fmt": "bytes", "label": "payload size"}
    X_EP = {"log": True, "fmt": "count", "label": "number of topics"}
    REF = f_bytes(REF_SIZE)

    s = add_deliver(two(**{**fan, "col": "deliv"}), "deliv")
    add("ltz-tp-fan", "Throughput vs fan-out", f"{REF} payload · 1 topic · in-process",
        s, X_FAN, "rate", "deliveries / second", True, reading(s, f_rate))
    s = add_deliver(two(**{**fan, "col": "p50"}), "p50")
    add("ltz-lat-fan", "p50 latency vs fan-out", f"{REF} payload · 1 topic · in-process",
        s, X_FAN, "ns", "p50 latency", True, reading(s, f_ns))
    s = two(**{**pay, "col": "deliv"})
    add("ltz-tp-size", "Throughput vs payload", "1 subscriber · 1 topic · in-process",
        s, X_SIZE, "rate", "deliveries / second", True, reading(s, f_rate, label_x=f_bytes))
    s = two(**{**pay, "col": "mbps"})
    add("ltz-mb-size", "Bandwidth vs payload", "1 subscriber · 1 topic · in-process",
        s, X_SIZE, "mb", "application bandwidth", True, reading(s, f_mb, label_x=f_bytes))
    s = two(**{**pay, "col": "p50"})
    add("ltz-lat-size", "p50 latency vs payload", "1 subscriber · 1 topic · in-process",
        s, X_SIZE, "ns", "p50 latency", True, reading(s, f_ns, label_x=f_bytes))
    # --- topic count: resolution against resolution (#1910) -------------------------
    # Both arms resolve the destination inside every timed operation: libtracer's
    # `inproc-path` writes by a pre-parsed address, and Zenoh's grid `inproc-path` puts by a
    # pre-built `KeyExpr`. Until #1910 the Zenoh grid arm published through a declared
    # `Publisher` and resolved nothing per put, so a resolution term sat inside one arm only
    # and this pair was charted for libtracer alone (#1485 measured both spellings on both
    # engines and retired the asymmetric pair). The bound spelling is `topics-bound`, charted
    # from the bench-local store by render_history.py.
    TOP_LABEL = {"libtracer": "libtracer — write by path (address resolved per write)",
                 "zenoh": "Zenoh — put by key (key expression resolved per put)"}
    TOP_COND = (f"{REF} · 1 subscriber · destination resolved inside every operation, on "
                "both engines · the bound spelling is the "
                '<a href="https://github.com/avatarsd-llc/libtracer/issues/1485">#1485 '
                "decomposition</a>")
    s = two(**{**top, "col": "pub"})
    add("ltz-tp-ep", "Throughput vs topic count", TOP_COND,
        s, X_EP, "rate", "publishes / second", False, reading(s, f_rate), labels=TOP_LABEL)
    s = two(**{**top, "col": "p50"})
    add("ltz-lat-ep", "p50 latency vs topic count", TOP_COND,
        s, X_EP, "ns", "p50 latency", False, reading(s, f_ns), labels=TOP_LABEL)

    # --- network transports: per-transport libtracer-vs-Zenoh over the real kernel path ---
    # Present only if the transport benches ran (mode `net-<proto>`); each transport gets a
    # p50 and a p99 chart vs payload, both engines on shared axes.
    #
    # We chart p50 AND the p99 TAIL per transport: for a latency-first substrate the tail
    # (jitter, determinism) is the load-bearing number, so it earns its own axis rather
    # than a footnote. The network THROUGHPUT comparison is the composed chart after this
    # loop, from its own two-process harness.
    #
    # EVERY transport gets a note when it is not charted — including the case where NEITHER
    # engine produced rows. That case used to emit nothing at all, so a transport the prose
    # promised simply vanished while the WS and QUIC notes stayed visible, implying the
    # missing one HAD been charted and tied.
    #
    # THREE percentiles per transport, not two. p50 says what a message usually costs;
    # p99 says what one in a hundred costs; p999 says what one in a thousand costs, and
    # on a control path that is the number a deadline is missed by. The three are charted
    # separately rather than as one "latency" chart because they are three orders of
    # magnitude apart here — a shared axis would flatten the p50 curve into the x-axis.
    #
    # p999 is charted only when the accumulator says the sample count backs it (see
    # `tail_ready`); otherwise the reason goes in the coverage note. That is deliberately
    # a HARDER bar than p50/p99 face, because the tail is where too few samples stops
    # being a wide error bar and starts being a different quantity altogether.
    net_notes: list[str] = []
    for proto in ("udp", "tcp", "ws", "quic"):
        mode = f"net-{proto}"
        fixed = {"fan": 1, "ep": 1}
        p50 = two(mode, fixed, "size", "p50")
        p99 = two(mode, fixed, "size", "p99")
        p999 = two(mode, fixed, "size", "p999")
        have_lt, have_zn = bool(p50["libtracer"]), bool(p50["zenoh"])
        if have_lt and have_zn:
            add(f"ltz-net-lat-{proto}", f"{proto.upper()} — p50 latency vs payload",
                "one-way, same-clock · loopback kernel path · single value",
                p50, X_SIZE, "ns", "p50 latency", True, reading(p50, f_ns, label_x=f_bytes))
            add(f"ltz-net-p99-{proto}", f"{proto.upper()} — p99 tail latency vs payload",
                "one-way, same-clock · loopback · single value · TAIL (jitter / determinism)",
                p99, X_SIZE, "ns", "p99 latency", True, reading(p99, f_ns, label_x=f_bytes))
            ok, why = tail_ready(rows, mode)
            if ok:
                add(f"ltz-net-p999-{proto}", f"{proto.upper()} — p999 tail latency vs payload",
                    "one-way, same-clock · loopback · single value · DEEP TAIL "
                    "(1 message in 1000 — the deadline-miss number)",
                    p999, X_SIZE, "ns", "p999 latency", True,
                    reading(p999, f_ns, label_x=f_bytes))
            elif why:
                net_notes.append(f"<b>{proto.upper()}</b>: {why}.")
        elif have_lt or have_zn:
            who = "libtracer" if have_lt else "Zenoh"
            net_notes.append(f"<b>{proto.upper()}</b>: measured for {who} only — not charted "
                             "(a comparison needs both engines on the same transport).")
        elif proto == "ws":
            net_notes.append("<b>WS</b>: not charted — libtracer's WebSocket transport shows large "
                             "single-run p50 latency spikes (held until understood), and Zenoh has no "
                             "WebSocket transport to compare against.")
        elif proto == "quic":
            net_notes.append("<b>QUIC</b>: not charted — needs the optional <code>LIBTRACER_WITH_QUIC</code> "
                             "module (msquic + TLS), gated like the dedicated quic CI job.")
        else:
            net_notes.append(f"<b>{proto.upper()}</b>: not measured in this run — neither engine "
                             "produced rows, so there is nothing to compare (the transport bench "
                             "did not come up).")

    # --- composed network throughput (run_compose.sh, #3424) -------------------------
    # Values a separate subscriber process observed per second as the composition width K
    # grows, both engines over loopback UDP. A version of this chart was withdrawn (#568):
    # its Zenoh publisher had no peer, so nothing reached the wire, and its libtracer side
    # multiplied a send rate by K. The harness behind this one counts deliveries at the
    # receiver on the receiver's clock, and prints a RESULT row only for a point whose
    # publisher passed the strace wire-use audit and whose receiver met its sample floor.
    # A failed point therefore leaves a width with one engine only, so the chart is drawn
    # only when both engines have the same widths, never one engine alone on the axes.
    # Single-pass like the network charts: the store banks no compose rows.
    comp = two("compose-udp", {"ep": 1}, "fan", "deliv")
    lt_k = [p[0] for p in comp["libtracer"]]
    zn_k = [p[0] for p in comp["zenoh"]]
    if lt_k and lt_k == zn_k:
        vb = sorted({r["size"] for r in rows if r["mode"] == "compose-udp"})
        vbytes = " / ".join(f_bytes(v) for v in vb)

        def delivered(sys_: str, name: str) -> str:
            """@brief The engine's share of sent values the receiver counted, over K."""
            got = [r["delivered"] for r in rows
                   if r["sys"] == sys_ and r["mode"] == "compose-udp" and "delivered" in r]
            if len(got) != len(lt_k):
                return f"{name}'s delivery was not reported at every width"
            lo, hi = min(got), max(got)
            pct = f"{lo} %" if lo == hi else f"{lo}–{hi} %"
            return f"{name} delivered {pct} of the values sent"
        loss = delivered("libtracer", "libtracer") + "; " + delivered("zenoh", "Zenoh")
        add("ltz-net-compose-udp", "UDP — composed throughput vs composition width K",
            f"K values of {vbytes} per group · libtracer sends a group as ONE composite "
            "datagram; Zenoh has no composite send, so it sends K messages · two processes "
            "per engine over loopback UDP · the rate is counted by the receiver on its own "
            "clock · every point passed the wire-use audit (publisher under strace) · "
            + loss,
            comp, {"log": True, "fmt": "count", "label": "values per group (K)"}, "rate",
            "values / second at the receiver", True,
            reading(comp, f_rate, label_x=lambda k: f"K={k}"),
            labels={"libtracer": "libtracer — one composite datagram per group",
                    "zenoh": "Zenoh — zenoh-c 1.10.0, peer mode (K puts per group)"})
    elif lt_k or zn_k:
        miss = sorted(set(lt_k) ^ set(zn_k))
        net_notes.append("<b>Composed throughput</b>: not charted — the engines do not have "
                         "the same widths (" + ", ".join(f"K={k}" for k in miss) + " is "
                         "measured for one engine only), and a point that failed its wire-use "
                         "audit or sample floor prints no row.")

    out = {"charts": charts, "net_notes": net_notes}
    _attach_history(out, hist)
    return out


def raw_table(rows: list[dict]) -> list[dict]:
    """@brief Every plotted point as absolute numbers, for the PR-comment table.

    This lives outside `build` because only `markdown_table` consumes it. The docs page
    charts hover every point — including the interior ones, which carry no printed label
    and which the generated one-line reading (endpoints only) does not name — so an
    in-page duplicate of the same numbers is weight. That hover is a precondition for
    dropping the table, not a happy accident: without it a five-point sweep would publish
    three numbers and hide two. `--md` emits the table for a PR comment, which has no
    JavaScript and therefore does still need it.
    """
    fan = {"mode": "inproc", "fixed": {"size": REF_SIZE, "ep": 1}, "axis": "fan"}
    pay = {"mode": "inproc", "fixed": {"fan": 1, "ep": 1}, "axis": "size"}
    top = {"mode": "inproc-path", "fixed": {"size": REF_SIZE, "fan": 1}, "axis": "ep"}
    table = []
    # The per-sweep engine list stays explicit: a sweep whose two arms are different
    # operations must not be printed side by side when the chart refuses to draw them so.
    # The topic sweep is resolution against resolution on both engines since #1910.
    both = ("libtracer", "zenoh")
    sweeps = [("fan-out", fan, f_count, "deliv", None, both),
              ("payload", pay, f_bytes, "deliv", "mbps", both),
              ("topics (resolved per op)", top, f_count, "pub", None, both)]
    for si, (label, spec, xf, rate_col, bw_col, systems) in enumerate(sweeps):
        for sys in systems:
            cols = [rate_col, "p50"] + ([bw_col] if bw_col else [])
            pts = _series(rows, sys, spec["mode"], spec["fixed"], spec["axis"], cols)
            for ri, p in enumerate(pts):
                table.append({
                    "sweep": label if (sys == "libtracer" and ri == 0) else "",
                    "grp": si > 0 and sys == "libtracer" and ri == 0,
                    "system": sys, "x": xf(p[0]),
                    "throughput": f_rate(p[1]) + "/s",
                    "bandwidth": f_mb(p[3]) if bw_col else "—",
                    "p50": f_ns(p[2]),
                })
    return table



def _tail_note_html(rows: list[dict]) -> str:
    """@brief What the published tail figures ARE, computed from this pass's own rows.

    Every number in this note is derived from the `RESULT_TAIL` lines that produced the
    charts above it — the sample count behind each percentile, how many samples sit
    above the p999, the worst single message of the pass, and how far the deep tail
    runs from the median. Nothing is hand-maintained, so nothing here can go stale
    against the charts the way a written-in figure would.

    It exists because a percentile with no sample count beside it is not a
    measurement a reader can weigh. The p50 rows on this page are backed by thousands
    of samples each; the p999 row is backed by whatever is left above index
    ``floor(0.999 n)``, and that number belongs next to the chart, not in a commit
    message.
    """
    sel = [r for r in rows if r["mode"].startswith("net-") and r["lat_n"]]
    if not sel:
        return ""
    ns = sorted({r["lat_n"] for r in sel})
    above = min(n - 1 - int(0.999 * n) for n in ns)
    worst = max(r["lat_max"] for r in sel)
    ratios = [r["p999"] / r["p50"] for r in sel if r["p50"] and r["p999"]]
    ok = all(r["tail_ok"] for r in sel)
    count = " / ".join(f"{n:,}" for n in ns)
    spread = (f" Across the charted points the p999 runs <b>{min(ratios):.0f}×–"
              f"{max(ratios):.0f}×</b> the p50 of the same point." if ratios else "")
    verdict = ("Every charted point clears the accumulator's adequacy floor."
               if ok else "Points below that floor are named in the coverage note above; "
                          "their p999 is withheld rather than drawn.")
    return ('<div class="ph-note ph-tail"><b>What one tail point is worth</b><p>'
            f"Each percentile here comes from <b>{count}</b> paced one-way probes at that "
            f"payload, so at least <b>{above}</b> samples sit above the p999 and the worst "
            f"single message of the whole pass was <b>{f_ns(worst)}</b>.{spread} {verdict}</p>"
            "<p>These are <b>published, not gated</b>. A two-process loopback tail is "
            "dominated by scheduler wake-up, not by either engine's code path, and it is "
            "unstable run-to-run by far more than the gate thresholds — measured, and "
            "quoted, in the noise chapter above. Read the deep tail as the jitter floor a "
            "real-time consumer on this topology inherits, and read engine-vs-engine on the "
            "p50 and p99 charts, which are stable enough to carry a comparison.</p></div>")


def _net_notes_html(net_notes: list[str]) -> str:
    """A labeled 'transport coverage' note — what could NOT be charted, and why. Surfaced
    rather than silently dropped, so an absent transport is never read as a tie."""
    if not net_notes:
        return ""
    items = "".join(f"<li>{n}</li>" for n in net_notes)
    return ('<div class="ph-note ph-coverage"><b>Transport coverage</b>'
            f"<ul>{items}</ul></div>")


def html_block(rows: list[dict], provenance: str, hist: dict | None = None
               ) -> tuple[str, dict[str, str]]:
    """@brief The comparison charts, in the page's ONE chart idiom.

    `hist` (@ref history over the bench-local store) adds the history picker to every
    sweep the store banks: this build's pass by default (#3424), release tags marked, and
    a compare mode overlaying two picks on the same axes (#1771).

    Emits a `.ph-hist` root exactly like a history section, so `perf_history.js` picks it
    up with no special case and the charts look and behave identically to every other
    chart on the page — same axes, same legend, same colors, same formatters.

    Returns (block, files): the payload is not embedded (#3426) but written as
    `compare.json` beside the history store files, which the block names.

    The CSS and JS are NOT inlined here: the history sections above this one already
    inlined both, and `perf_history.js` defers its bootstrap to `DOMContentLoaded`, so a
    root emitted after the script tag is still drawn. That is the whole benefit of there
    being one engine — this block is data, not machinery.
    """
    import render_history  # the history page's data directory, defined once there
    data = build(rows, hist)
    files = {"compare.json": json.dumps(data, separators=(",", ":"))}
    src = render_history.DATA_URL + "compare.json"
    picker = ("" if "hist" not in data else
              '\n  <p class="ph-note">The in-process sweeps carry a <b>history picker</b> over the '
              "<b>bench-local</b> store: each banked commit is one pass on one pinned CPU with both "
              "engines in it, so a picked point is as like-for-like as this build's own pass. "
              "It opens on <i>this build</i>; 🏷 marks a release tag; <b>compare</b> "
              "overlays a second pick, dashed, on the same axes. <i>this build</i> is the pass "
              "described above. The network charts are this build's pass only: the store banks "
              "no transport rows.</p>")
    return f""":::{{raw}} html
<div class="ph-hist">
  <p class="ph-note">Measured on the same runner in the same rounds — the whole grid swept
  3 times with each point keeping its best observation, both engines in the same loop — so
  this is like-for-like on identical hardware. libtracer is compiled from source at
  <code>-O3</code> here; Zenoh is the upstream <b>zenoh-c 1.10.0 prebuilt release</b> binary
  (<code>cpp/bench/fetch_zenoh.sh</code>
  downloads it — we do not build it, so its optimization profile is upstream's, not a flag we
  set). Both are optimized builds. Absolute values on absolute
  axes — no ratios, and every "reading" under a chart is computed from that chart's own
  endpoints at render time. Read trends and orders of magnitude, not the third digit;
  shared-runner variance is real. x-axis = the swept parameter (these are the only charts on
  the page whose x-axis is not a commit).</p>{picker}
  <div class="ph-grid ph-charts"></div>
  {_net_notes_html(data.get("net_notes", []))}
  {_tail_note_html(rows)}
  <p class="ph-prov">{provenance}</p>
  <script type="application/json" class="ph-data" data-src="{src}"></script>
</div>
:::""", files


def standalone_html(rows: list[dict], provenance: str) -> str:
    """A self-contained HTML page for offline local preview (cpp/bench/grid.sh): the
    comparison rows the results page draws, static SVG with the results stylesheet, so it
    opens from a file with no script and no fetch."""
    import render_results
    css = (pathlib.Path(__file__).resolve().parents[2] / "docs" / "_static"
           / "perf_results.css").read_text()
    inner = re.sub(r":::\{raw\} html\n(.*?)\n:::", r"\1", render_results.compare_section(rows),
                   flags=re.S)
    return (f"<!doctype html><html><head><meta charset='utf-8'>"
            f"<title>libtracer vs Zenoh</title><style>{css}</style>"
            f"<style>:root{{color-scheme:light dark}}"
            f"body{{margin:2rem;max-width:1100px;font-family:system-ui,sans-serif}}</style>"
            f"</head><body><h1>libtracer vs Zenoh — absolute</h1>{inner}"
            f"<p>{provenance}</p></body></html>")


def markdown_table(rows: list[dict]) -> str:
    """Absolute-number table for a PR comment (no ratios)."""
    table = raw_table(rows)
    out = ["| sweep | system | point | throughput | bandwidth | p50 latency |",
           "| --- | --- | --- | ---: | ---: | ---: |"]
    for r in table:
        out.append(f"| {r['sweep']} | {r['system']} | {r['x']} | {r['throughput']} | "
                   f"{r['bandwidth']} | {r['p50']} |")
    return "\n".join(out)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--standalone", action="store_true",
                    help="emit a self-contained HTML preview page (the default)")
    ap.add_argument("--md", action="store_true", help="emit a markdown absolute-number table")
    ap.add_argument("--prov", default="", help="provenance line for the html block")
    args = ap.parse_args()
    rows = parse(sys.stdin.read())
    if not has_zenoh(rows):
        sys.stderr.write("render_compare: no zenoh rows (run cpp/bench/fetch_zenoh.sh + build)\n")
    prov = args.prov or "local build — not a CI deploy"
    if args.md:
        print(markdown_table(rows))
    else:
        print(standalone_html(rows, prov))
    return 0


if __name__ == "__main__":
    sys.exit(main())
