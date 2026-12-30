#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""@brief The results page's charts: static SVG small multiples, no script (#3426).

One section per question. Each row is a description of two or three lines and then the
panels it describes, side by side on a shared x axis: p50 | p99 | throughput, or the unit
set that applies. Every panel is always drawn. x is the swept parameter (payload, fan-out,
topics, threads), never the commit; the commit history is the history page's job.

Inputs are rows that already exist:

- the bench-local store, as `render_history.build()` assembles it. A line draws each
  series' newest trusted point at the row's reference commit. A series whose newest
  trusted point is older than that, but inside `WINDOW` recorded commits, is drawn hollow
  at its own commit. One older still is left off and named under the row ("no trusted
  point since <date>"), so a line never silently loses an end. The previous release's
  values are drawn as a faint dashed line, so a regression shows without a trend view.
- the build's own libtracer-vs-Zenoh pass (`render_compare.parse` rows), for the
  comparison rows: both engines from one pass on one runner, over the same x values.

Stdlib only; a pure function of its inputs, so `test_render_results.py` drives it with
literal stores.
"""
from __future__ import annotations

import html
import math

import render_compare as rc

# How far behind the row's reference commit a series' newest trusted point may be and
# still be drawn (hollow), in recorded commits of the store's axis.
WINDOW = 40

# Payload axes always reach 64 KiB, with a labelled tick at 1, 4, 16 and 64 KiB: the sizes
# a reader sizes a deployment by. A row that stops short leaves the gap visible.
PAYLOAD_TICKS = (1, 16, 64, 256, 1024, 4096, 16384, 65536)
PAYLOAD_MAX = 65536

W, H = 236, 172
ML, MR, MT, MB = 46, 8, 20, 30

_FMT = {"ns": rc.f_ns, "rate": rc.f_rate, "mb": rc.f_mb}


def fmt(kind: str, v: float) -> str:
    """@brief A value in the unit a panel's axis is drawn in."""
    if kind in _FMT:
        return _FMT[kind](v)
    if kind == "bytes":
        return f"{v / 1024:.1f} KiB" if v >= 10240 else f"{v:.0f} B"
    return f"{v:.3g}" if v < 1000 else rc.f_count(int(v))


def fmt_x(kind: str, v: float) -> str:
    """@brief An x tick label: a payload in B / KiB, anything else as a count."""
    if kind == "bytes":
        return f"{int(v) // 1024}K" if v >= 1024 else f"{int(v)}"
    return rc.f_count(int(v))


def fmt_at(kind: str, v: float) -> str:
    """@brief An x value in a sentence: `1 KiB`, `64 B`, `1024`."""
    if kind == "bytes":
        return f"{int(v) // 1024} KiB" if v >= 1024 else f"{int(v)} B"
    return f"{int(v)}"


def _esc(s: str) -> str:
    return html.escape(str(s), quote=True)


# ---------------------------------------------------------------------------
# what the results page shows
# ---------------------------------------------------------------------------
# A panel: (metric name in the store, panel title, [(family id, line label), ...]).
# A row: one x axis, its panels, the x a reading is quoted at, and its description.
# Line labels are global: one label keeps one color across the whole page.
SECTIONS: list[dict] = [
    dict(id="local", title="Local delivery: what one write costs, by payload",
         ref="local", rows=[dict(
             x="bytes", xlabel="payload", read_x=1024,
             desc="One writer, one subscriber, one topic, in one process. The first panel is "
                  "the cost per write with the clock's quantum amortized over a calibrated "
                  "batch; p99 and throughput are timed one operation at a time. A loaned "
                  "write hands over a buffer instead of copying it; a STREAM write queues "
                  "into the reader's own ring. Below 1 KiB a write's time includes building "
                  "the value; from 1 KiB the value is built off the clock (#1905), which is "
                  "the step in the write line.",
             panels=[("p50 latency", "per write (batch-amortized)",
                      [("batch-payload", "write"), ("batch-borrow-payload", "loaned write")]),
                     ("p99 latency", "p99 latency",
                      [("payload", "write"), ("borrow-payload", "loaned write"),
                       ("eptype-stream-payload", "STREAM write")]),
                     ("throughput", "deliveries / s",
                      [("payload", "write"), ("borrow-payload", "loaned write"),
                       ("eptype-stream-payload", "STREAM write")])])]),
    dict(id="fanout", title="Fan-out: what each subscriber adds",
         ref="fanout", rows=[dict(
             x="count", xlabel="subscribers", read_x=1024,
             desc="A 64 B value to N subscribers of one topic. `write` is the whole operation "
                  "(store, notify, deliver); `deliver only` is the propagation leg alone. "
                  "Throughput counts deliveries, so it rises with N until the per-subscriber "
                  "cost dominates.",
             panels=[("p50 latency", "p50 latency",
                      [("fan", "write"), ("deliver-fan", "deliver only")]),
                     ("p99 latency", "p99 latency",
                      [("fan", "write"), ("deliver-fan", "deliver only")]),
                     ("throughput", "deliveries / s",
                      [("fan", "write"), ("deliver-fan", "deliver only")])])]),
    dict(id="topics", title="Addressing: does cost grow with the number of topics?",
         ref="topics", rows=[dict(
             x="count", xlabel="topics registered", read_x=None,
             desc="A 64 B write by path, one subscriber, with N topics registered beside it. "
                  "The address is resolved inside every timed write, so a flat line means "
                  "lookup cost does not depend on how many topics the node holds.",
             panels=[("p50 latency", "per write (batch-amortized)",
                      [("batch-topics", "write by path")]),
                     ("p99 latency", "p99 latency", [("topics", "write by path")]),
                     ("throughput", "writes / s", [("topics", "write by path")])])]),
    dict(id="threads", title="Threads: how it scales with writers",
         ref="threads", rows=[
             dict(x="count", xlabel="worker threads", read_x=None,
                  desc="N threads, each writing its own vertex. Throughput is the sum over "
                       "threads; flat per-write latency with rising throughput is linear "
                       "scaling.",
                  panels=[("p50 latency", "p50 latency", [("mt", "own vertex")]),
                          ("p99 latency", "p99 latency", [("mt", "own vertex")]),
                          ("throughput", "deliveries / s", [("mt", "own vertex")])]),
             dict(x="count", xlabel="writer threads", read_x=None,
                  desc="N threads writing the same STREAM vertex. The p99 is the contention "
                       "between them; the median write is barely touched.",
                  panels=[("p50 latency", "p50 latency", [("stream-writers", "one STREAM vertex")]),
                          ("p99 latency", "p99 latency", [("stream-writers", "one STREAM vertex")]),
                          ("throughput", "deliveries / s",
                           [("stream-writers", "one STREAM vertex")])])]),
    dict(id="hop", title="A forwarded hop: what routing costs per frame",
         ref="hop", rows=[dict(
             x="bytes", xlabel="payload", read_x=1024,
             desc="A framed value arriving on a link, by payload. `terminus` decodes and "
                  "delivers it locally, `forward` relays it to the next hop, `demux` picks "
                  "the outgoing link for a value. Measured per frame in process, with no "
                  "socket in the way.",
             panels=[("p50 latency", "p50 per frame",
                      [("chain-terminus", "terminus"), ("chain-forward", "forward"),
                       ("demux-value", "demux")]),
                     ("throughput", "frames / s",
                      [("chain-terminus", "terminus"), ("chain-forward", "forward"),
                       ("demux-value", "demux")])])]),
    dict(id="ram", title="RAM: what a vertex, a node and a connection hold",
         ref="ram", bars=[
             dict(family="mem-vertex-bytes",
                  desc="Resident bytes one vertex holds, by what it carries. Counted, not "
                       "sampled: the allocator's balance across the operation."),
             dict(family="mem-node-census",
                  desc="A 100-vertex node, built up stage by stage, as live heap bytes."),
             dict(family="mem-conn-ram",
                  desc="One connection's RAM by transport, and what stays after it is torn "
                       "down."),
         ]),
    dict(id="frame", title="Per relayed frame: copies and idle wakeups",
         ref="frame", bars=[
             dict(family="ledger-copies",
                  desc="Bytes copied to relay one 16 KiB frame, by path. These are the counted "
                       "ledger's rows; the pinned limits and the gate are on the history page."),
             dict(family="ledger-idle",
                  desc="Wakeups per second of an idle node holding 32 peers. Nothing is "
                       "sent, so every wakeup is overhead."),
         ]),
]

# The palette slot of each line label, so a label keeps its color across every panel.
_COLORS: dict[str, int] = {}


def _ci(label: str) -> int:
    return _COLORS.setdefault(label, len(_COLORS) % 8)


# ---------------------------------------------------------------------------
# picking points out of the store
# ---------------------------------------------------------------------------
def _metric(chart: dict, name: str) -> dict | None:
    for v in chart.get("metrics", []):
        if v["name"] == name:
            return v
    return None


def _at_or_before(pts: list, i: int) -> list | None:
    """@brief The newest point at or before slot `i`, or None."""
    best = None
    for p in pts:
        if p[0] <= i:
            best = p
    return best


def pick(series: list[dict], ref: int, rel: int | None, dates: list[str]) -> dict:
    """@brief One line's points at `ref`, its previous-release points, and what is missing.

    Returns {"pts": [(x, y, stale)], "rel": [(x, y)], "gone": [(x, date)]}. `stale` marks a
    point taken from an older commit than `ref` (inside `WINDOW`); `gone` names each x whose
    newest trusted point is older than that, with the date it was taken.
    """
    pts, relp, gone = [], [], []
    for s in series:
        x = s.get("pv")
        if x is None:
            continue
        p = _at_or_before(s["pts"], ref)
        if p is not None and ref - p[0] <= WINDOW:
            pts.append((x, p[1], p[0] != ref))
        elif s["pts"]:
            last = s["pts"][-1][0]
            gone.append((x, dates[last] if last < len(dates) else ""))
        if rel is not None:
            q = _at_or_before(s["pts"], rel)
            if q is not None and rel - q[0] <= WINDOW:
                relp.append((x, q[1]))
    return {"pts": sorted(pts), "rel": sorted(relp), "gone": sorted(gone)}


def _ref_index(charts: list[dict]) -> int:
    """@brief The newest slot where any of these charts has a trusted point."""
    best = -1
    for c in charts:
        for v in c.get("metrics", []):
            for s in v["series"]:
                if s["pts"]:
                    best = max(best, s["pts"][-1][0])
    return best


# ---------------------------------------------------------------------------
# drawing
# ---------------------------------------------------------------------------
def _log_ticks(lo: float, hi: float) -> list[float]:
    """@brief Decade ticks, with 2 and 5 between them when the range is under two decades."""
    a, b = math.floor(math.log10(lo)), math.ceil(math.log10(hi))
    steps = (1, 2, 5) if b - a <= 2 else (1,)
    return [m * 10 ** e for e in range(a, b + 1) for m in steps if lo <= m * 10 ** e <= hi]


def _lin_ticks(hi: float) -> list[float]:
    """@brief 0 and three or four round steps up to `hi`."""
    raw = hi / 4
    mag = 10 ** math.floor(math.log10(raw))
    step = next(m * mag for m in (1, 2, 2.5, 5, 10) if m * mag >= raw)
    return [k * step for k in range(math.ceil(hi / step) + 1)]


def _x_ticks(kind: str, lo: float, hi: float) -> list[float]:
    if kind == "bytes":
        return [t for t in PAYLOAD_TICKS if lo <= t <= hi]
    span = math.log2(hi / lo) if hi > lo else 0
    base = 2 if span <= 4 else 4
    out, t = [], 1.0
    while t <= hi:
        if t >= lo:
            out.append(t)
        t *= base
    return out


def panel_svg(title: str, lines: list[tuple[str, dict]], xkind: str, ykind: str,
              xlabel: str) -> str:
    """@brief One panel: every line's points against the swept parameter, log x.

    y is log when the drawn values span more than 30x, else linear from zero, so a flat
    line reads as flat and a 1000x fan-out reads at all.
    """
    xs = [p[0] for _, d in lines for p in d["pts"] + d["rel"]]
    ys = [p[1] for _, d in lines for p in d["pts"] + d["rel"]]
    head = (f'<svg class="pr-panel" viewBox="0 0 {W} {H}" role="img" '
            f'aria-label="{_esc(title)} by {_esc(xlabel)}">'
            f'<text class="pr-ptitle" x="{ML}" y="12">{_esc(title)}</text>')
    if not xs:
        return (head + f'<text class="pr-none" x="{W / 2}" y="{H / 2}" text-anchor="middle">'
                "no trusted point</text></svg>")
    x0, x1 = min(xs), max(xs)
    if xkind == "bytes":
        x1 = max(x1, PAYLOAD_MAX)
    if x1 == x0:
        x0, x1 = x0 / 2, x1 * 2
    ypos = [y for y in ys if y > 0]
    ylog = bool(ypos) and min(ypos) > 0 and max(ypos) / min(ypos) > 30
    if ylog:
        y0, y1 = 10 ** math.floor(math.log10(min(ypos))), 10 ** math.ceil(math.log10(max(ypos)))
        yt = _log_ticks(y0, y1)
    else:
        yt = _lin_ticks(max(ys) * 1.08 if max(ys) > 0 else 1)
        y0, y1 = 0.0, yt[-1]
    pw, ph = W - ML - MR, H - MT - MB

    def sx(x):
        return ML + pw * (math.log2(x / x0) / math.log2(x1 / x0))

    def sy(y):
        if ylog:
            y = max(y, y0)
            return MT + ph * (1 - math.log10(y / y0) / math.log10(y1 / y0))
        return MT + ph * (1 - (y - y0) / (y1 - y0))

    out = [head]
    for t in yt:
        out.append(f'<line class="pr-grid" x1="{ML}" x2="{W - MR}" y1="{sy(t):.1f}" y2="{sy(t):.1f}"/>'
                   f'<text class="pr-tick" x="{ML - 4}" y="{sy(t) + 3:.1f}" text-anchor="end">'
                   f"{_esc(fmt(ykind, t))}</text>")
    for t in _x_ticks(xkind, x0, x1):
        out.append(f'<line class="pr-grid" x1="{sx(t):.1f}" x2="{sx(t):.1f}" y1="{MT}" y2="{MT + ph}"/>'
                   f'<text class="pr-tick" x="{sx(t):.1f}" y="{MT + ph + 12}" text-anchor="middle">'
                   f"{_esc(fmt_x(xkind, t))}</text>")
    out.append(f'<text class="pr-axis" x="{ML + pw / 2}" y="{H - 3}" text-anchor="middle">'
               f"{_esc(xlabel)}</text>")
    for label, d in lines:
        c = _ci(label)
        if len(d["rel"]) > 1:
            pts = " ".join(f"{sx(x):.1f},{sy(y):.1f}" for x, y in d["rel"])
            out.append(f'<polyline class="pr-rel pr-c{c}" points="{pts}"/>')
        if len(d["pts"]) > 1:
            pts = " ".join(f"{sx(x):.1f},{sy(y):.1f}" for x, y, _ in d["pts"])
            out.append(f'<polyline class="pr-line pr-c{c}" points="{pts}"/>')
        for x, y, stale in d["pts"]:
            cls = "pr-dot pr-stale" if stale else "pr-dot"
            tip = f"{label} · {fmt_x(xkind, x)}: {fmt(ykind, y)}" + (" (older commit)" if stale else "")
            out.append(f'<circle class="{cls} pr-c{c}" cx="{sx(x):.1f}" cy="{sy(y):.1f}" r="2.4">'
                       f"<title>{_esc(tip)}</title></circle>")
    out.append("</svg>")
    return "".join(out)


def bars_svg(title: str, bars: list[tuple[str, float, bool]], kind: str) -> str:
    """@brief One horizontal bar per label, its value printed at the bar's end."""
    rowh, lw, vw = 20, 210, 70
    width = 560
    height = MT + rowh * len(bars) + 6
    top = max((v for _, v, _ in bars), default=0) or 1
    bw = width - lw - vw
    out = [f'<svg class="pr-bars" viewBox="0 0 {width} {height}" role="img" '
           f'aria-label="{_esc(title)}"><text class="pr-ptitle" x="0" y="12">{_esc(title)}</text>']
    for k, (label, v, stale) in enumerate(bars):
        y = MT + k * rowh
        w = bw * v / top
        cls = "pr-bar pr-stale" if stale else "pr-bar"
        out.append(f'<text class="pr-blabel" x="{lw - 6}" y="{y + 13}" text-anchor="end">{_esc(label)}</text>'
                   f'<rect class="{cls} pr-c0" x="{lw}" y="{y + 3}" width="{max(w, 1):.1f}" height="{rowh - 7}">'
                   f"<title>{_esc(label)}: {_esc(fmt(kind, v))}</title></rect>"
                   f'<text class="pr-tick" x="{lw + w + 4:.1f}" y="{y + 13}">{_esc(fmt(kind, v))}</text>')
    out.append("</svg>")
    return "".join(out)


def _legend(labels: list[str], rel_name: str | None, stale: bool) -> str:
    """@brief The row's key: one swatch per line, then the release and older-commit marks."""
    items = "".join(f'<span class="pr-key"><i class="pr-sw pr-c{_ci(l)}"></i>{_esc(l)}</span>'
                    for l in labels)
    if rel_name:
        items += f'<span class="pr-key"><i class="pr-sw pr-swrel"></i>{_esc(rel_name)}</span>'
    if stale:
        items += '<span class="pr-key"><i class="pr-sw pr-swstale"></i>older commit</span>'
    return f'<div class="pr-legend">{items}</div>'


def _block(desc_md: str, body: str) -> str:
    """@brief A row: its Markdown description, then its charts as one raw-HTML block."""
    return f"{desc_md}\n\n:::{{raw}} html\n<div class=\"pr-row\">{body}</div>\n:::\n"


# ---------------------------------------------------------------------------
# sections from the bench-local store
# ---------------------------------------------------------------------------
def _reading(label: str, panels: list[tuple[str, str, list]], x: float | None,
             xkind: str) -> str:
    """@brief The row's numbers to remember: its first line, read at `x`, in every panel."""
    if x is None:
        return ""
    parts = []
    for title, ykind, lines in panels:
        for lab, d in lines:
            if lab != label:
                continue
            for px, py, _ in d["pts"]:
                if px == x:
                    parts.append(f"{title} {fmt(ykind, py)}")
    if not parts:
        return ""
    return f" At {fmt_at(xkind, x)}, {label}: " + " · ".join(parts) + "."


def store_section(sec: dict, payload: dict) -> str:
    """@brief One question's rows from the bench-local payload, or a note why it is empty."""
    charts = {c["id"]: c for c in payload.get("charts", [])}
    suites = payload.get("suites", {})
    out = [f"## {sec['title']}\n"]
    if "bars" in sec:
        for b in sec["bars"]:
            c = charts.get(b["family"])
            if not c:
                out.append(f"{b['desc']} _(no trusted point in this build's store)_\n")
                continue
            v = c["metrics"][0]
            dates = suites.get(v["suite"], {}).get("dates", [])
            ref = _ref_index([c])
            bars = []
            for s in v["series"]:
                p = _at_or_before(s["pts"], ref)
                if p is not None and ref - p[0] <= WINDOW:
                    bars.append((s["label"], p[1], p[0] != ref))
            when = dates[ref] if 0 <= ref < len(dates) else ""
            sha = suites.get(v["suite"], {}).get("shas", [""] * (ref + 1))[ref] if ref >= 0 else ""
            out.append(_block(b["desc"], bars_svg(c["title"], bars, v["fmt"])
                              + f'<p class="pr-foot">bench-local · commit <code>{_esc(sha)}</code>'
                                f" of {_esc(when)}</p>"))
        return "\n".join(out)
    for row in sec["rows"]:
        fams = [charts[f] for _, _, ls in row["panels"] for f, _ in ls if f in charts]
        if not fams:
            out.append(f"{row['desc']} _(no trusted point in this build's store)_\n")
            continue
        ref = _ref_index(fams)
        first_suite = fams[0]["metrics"][0]["suite"]
        meta = suites.get(first_suite, {})
        dates = meta.get("dates", [])
        rels = [r for r in meta.get("releases", []) if r["i"] < ref]
        rel = rels[-1] if rels else None
        drawn, labels, gone = [], [], []
        for metric, title, lines in row["panels"]:
            pl = []
            ykind = "ns"
            for fam, label in lines:
                c = charts.get(fam)
                v = _metric(c, metric) if c else None
                if v is None:
                    continue
                ykind = v["fmt"]
                d = pick(v["series"], ref, rel["i"] if rel else None,
                         suites.get(v["suite"], {}).get("dates", dates))
                pl.append((label, d))
                if label not in labels:
                    labels.append(label)
                gone += [(label, x, when) for x, when in d["gone"]]
            drawn.append((title, ykind, pl))
        panels = "".join(panel_svg(t, pl, row["x"], k, row["xlabel"]) for t, k, pl in drawn)
        gone = sorted(set(gone), key=lambda g: (g[0], g[1]))
        notes = "".join(f"<li>{_esc(l)} at {_esc(fmt_x(row['x'], x))}: no trusted point since "
                        f"{_esc(w or 'the store began')}</li>" for l, x, w in gone)
        when = dates[ref] if 0 <= ref < len(dates) else ""
        sha = meta.get("shas", [""] * (ref + 1))[ref] if ref >= 0 else ""
        foot = (f'<p class="pr-foot">bench-local · commit <code>{_esc(sha)}</code> of {_esc(when)}'
                + (f" · dashed: {_esc(rel['label'])}" if rel else "") + "</p>"
                + (f'<ul class="pr-gone">{notes}</ul>' if notes else ""))
        read = _reading(labels[0], drawn, row["read_x"], row["x"]) if labels else ""
        out.append(_block(row["desc"] + read,
                          f'<div class="pr-panels">{panels}</div>'
                          + _legend(labels, rel["label"] if rel else None,
                                    any(p[2] for _, _, pl in drawn for _, d in pl for p in d["pts"]))
                          + foot))
    return "\n".join(out)


# ---------------------------------------------------------------------------
# the comparison, from the build's own pass
# ---------------------------------------------------------------------------
_ENGINES = (("libtracer", "libtracer"), ("zenoh", "Zenoh"))


def _pass_line(rows, sys, mode, fixed, axis, col) -> dict:
    pts = [(p[0], p[1], False) for p in rc._series(rows, sys, mode, fixed, axis, [col]) if p[1] > 0]
    return {"pts": pts, "rel": [], "gone": []}


COMPARE_ROWS: list[dict] = [
    dict(mode="inproc", fixed={"fan": 1, "ep": 1}, axis="size", x="bytes", xlabel="payload",
         read_x=1024,
         desc="In process, one subscriber, one topic, by payload. Both engines resolve nothing "
              "per write here: a bound handle against a declared publisher.",
         panels=[("p50", "p50 latency", "ns"), ("p99", "p99 latency", "ns"),
                 ("deliv", "deliveries / s", "rate")]),
    dict(mode="inproc", fixed={"size": rc.REF_SIZE, "ep": 1}, axis="fan", x="count",
         xlabel="subscribers", read_x=None,
         desc="In process, a 64 B value to N subscribers of one topic.",
         panels=[("p50", "p50 latency", "ns"), ("p99", "p99 latency", "ns"),
                 ("deliv", "deliveries / s", "rate")]),
    dict(mode="inproc-path", fixed={"size": rc.REF_SIZE, "fan": 1}, axis="ep", x="count",
         xlabel="topics registered", read_x=None,
         desc="In process, a 64 B write by path against a put by key: both engines resolve the "
              "destination inside every operation.",
         panels=[("p50", "p50 latency", "ns"), ("p99", "p99 latency", "ns"),
                 ("pub", "writes / s", "rate")]),
    dict(mode="net-udp", fixed={"fan": 1, "ep": 1}, axis="size", x="bytes", xlabel="payload",
         read_x=1024,
         desc="UDP over loopback, two processes, one paced value at a time; one-way latency on "
              "one clock.",
         panels=[("p50", "p50 latency", "ns"), ("p99", "p99 latency", "ns")]),
    dict(mode="net-tcp", fixed={"fan": 1, "ep": 1}, axis="size", x="bytes", xlabel="payload",
         read_x=1024,
         desc="TCP over loopback, two processes, one paced value at a time; one-way latency on "
              "one clock.",
         panels=[("p50", "p50 latency", "ns"), ("p99", "p99 latency", "ns")]),
]


def compare_section(rows: list[dict]) -> str:
    """@brief The comparison rows: both engines, the build's own pass, the same x values."""
    out = []
    for r in COMPARE_ROWS:
        drawn = []
        for col, title, ykind in r["panels"]:
            pl = []
            for key, label in _ENGINES:
                d = _pass_line(rows, key, r["mode"], r["fixed"], r["axis"], col)
                if d["pts"]:
                    pl.append((label, d))
            drawn.append((title, ykind, pl))
        have = {label for _, _, pl in drawn for label, _ in pl}
        xs = {pt[0] for _, _, pl in drawn for _, d in pl for pt in d["pts"]}
        if len(have) < 2 or len(xs) < 2:
            # A comparison needs both engines, and a sweep needs two x values: a run of the
            # payload sweep alone also holds the fan-out sweep's first point. The history page
            # says which rows ran.
            continue
        panels = "".join(panel_svg(t, pl, r["x"], k, r["xlabel"]) for t, k, pl in drawn)
        read = "".join(_reading(label, drawn, r["read_x"], r["x"]) for _, label in _ENGINES)
        out.append(_block(r["desc"] + read,
                          f'<div class="pr-panels">{panels}</div>'
                          + _legend([l for _, l in _ENGINES], None, False)))
    return "\n".join(out)
