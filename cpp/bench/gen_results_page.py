#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Generate docs/performance.md from LIVE harness output — so the published page is
auto-generated test+perf results, not a hand-maintained snapshot (ADR-0032 §auto-published).

Runs the cross-core conformance driver (run-all.py), the in-process perf bench
(bench_libtracer), the cross-core codec benches (cpp-core bench_codec + ts-core
perf.mjs + rust-core `cargo run --example perf`), and the coverage audit, and
renders a MyST page: the cross-match matrix, the per-family trend charts (one chart
idiom throughout, distributed into the chapter each family belongs to), the
cross-core codec comparison, and the zenoh comparison. CI regenerates this in-place before
sphinx-build (docs.yml); the committed copy is the last snapshot. Each codec
runner degrades gracefully if its toolchain is missing (a note, not a crash).

  python3 cpp/bench/gen_results_page.py            # write docs/performance.md
Env: LIBTRACER_CXX_HARNESS (conformance_runner path); falls back to build dirs.
Stdlib only.
"""
from __future__ import annotations

import dataclasses
import datetime
import os
import pathlib
import re
import shutil
import statistics
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import counted_ledger  # noqa: E402  (sibling module in cpp/bench/)
import render_compare  # noqa: E402  (sibling module in cpp/bench/)
import render_history  # noqa: E402  (sibling module in cpp/bench/)
import step_detect  # noqa: E402  (sibling module in cpp/bench/)

REPO = pathlib.Path(__file__).resolve().parents[2]
OUT = REPO / "docs" / "performance.md"
BENCH = REPO / "cpp" / "bench" / "build" / "bench_libtracer"
BENCH_ZENOH = REPO / "cpp" / "bench" / "build" / "bench_zenoh"
CODEC = REPO / "cpp" / "bench" / "build" / "bench_codec"
# How many rounds the comparison sweep ran: docs.yml runs it best-of-3, and not at all on a
# pull request (a preview, see zenoh_compare_block).
ROUNDS = "best of 3 rounds"
# A pull request's docs build is a PREVIEW (#2348): it skips the parts of this page that
# only render a result another workflow already gates on (the cross-core driver is
# conformance.yml's gate, the ts and rust cores are ts.yml's and conformance.yml's, ctest is
# build-test's) and says so where they would be. main, nightly and tags run them all.
PREVIEW = os.environ.get("LIBTRACER_DOCS_PREVIEW") == "1"
VECTORS = REPO / "conformance" / "vectors" / "v1"
CXX = os.environ.get("LIBTRACER_CXX_HARNESS") or str(REPO / "build" / "tests" / "conformance_runner")



def _missing(binary: str, hint: str) -> str:
    """A bench binary is absent: degrade locally, FAIL the published build.

    A placeholder is fine in a local preview. On the live site it is not: the prose around
    these blocks asserts measured figures ("87 ns", "-36%"), so a reader meets an assertion
    with a "not built" note where its evidence should be and reasonably reads the assertion
    as measured. That is exactly what §2b did — `bench_forward_demux` was never in the docs
    workflow's build target list, so the published page carried a placeholder under live
    numbers. `LIBTRACER_DOCS_STRICT=1` (set only in docs.yml) turns that into a build
    failure, so the page can never again publish prose whose evidence is missing.
    """
    if os.environ.get("LIBTRACER_DOCS_STRICT") == "1":
        sys.exit(f"gen_results_page: {binary} not built, and LIBTRACER_DOCS_STRICT=1. "
                 f"Build it ({hint}) or drop the section that cites it.")
    return f"_({binary} not built — `{hint}`)_"


def timed(label: str, fn, *args):
    """@brief Call fn(*args) and log its wall time to stderr, so the docs job's log shows
    where this step's minutes go without a local run."""
    t0 = time.monotonic()
    out = fn(*args)
    print(f"gen_results_page: {label} took {time.monotonic() - t0:.1f}s", file=sys.stderr)
    return out


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=REPO, **kw).stdout


def cross_core_block() -> str:
    if PREVIEW:
        return ("- _(not run on PR previews: conformance.yml runs this driver and is the gate)_",
                False)
    env = dict(os.environ, LIBTRACER_CXX_HARNESS=CXX)
    out = subprocess.run([sys.executable, "conformance/run-all.py"],
                         capture_output=True, text=True, cwd=REPO, env=env).stdout
    # Pull the per-core summary + the gate verdict for a compact table.
    summary = [ln.strip() for ln in out.splitlines()
               if re.match(r"\s*(cpp|ts|rust):", ln) or ln.startswith(("Type codes:", "Opt bits:", "COVERAGE:", "CONFORMANCE:"))]
    body = "\n".join(f"- {s}" for s in summary) or "- (driver produced no summary)"
    return body, ("CONFORMANCE: PASS" in out)


# ---------------------------------------------------------------------------
# the page's own chapter list — numbering and cross-references are DERIVED
# ---------------------------------------------------------------------------
# Chapter numbers used to be typed into the heading AND into every sentence that
# referenced one ("§4's counted bytes", "see #8-raw-data-provenance"). They drifted:
# the surface table pointed at §1-§6 while the chapters it described were §5-§10, and
# the raw-browser link in `charts_for` pointed at an anchor no heading produced. One
# ordered list, numbered here, is what stops that.
CHAPTERS: tuple[tuple[str, str], ...] = (
    ("metrics", "What the metrics mean"),
    ("gates", "What actually stops a regression"),
    ("ledger", "Counted-metrics ledger (the peer-path gate)"),
    ("noise", "Noise, variance, and what one number is worth"),
    ("surfaces", "The measurement surfaces, and the instruments behind them"),
    ("conformance", "Cross-core conformance (every native core must agree byte-for-byte)"),
    ("dispatch", "Dispatch — in-process latency & throughput"),
    ("routing", "Wire & routing — what a framed hop costs"),
    ("memory", "Memory & allocation"),
    ("zenoh", "libtracer vs Zenoh — measured, absolute"),
    ("codec", "Cross-core codec performance (decode→encode roundtrip, same v1 vectors)"),
    ("tests", "Test rollup (live ctest, unified with the perf surface)"),
    ("repro", "Reproducing this page locally"),
    ("raw", "Raw data & provenance"),
)
_CH_NUM = {cid: n for n, (cid, _) in enumerate(CHAPTERS, start=1)}
_CH_TITLE = dict(CHAPTERS)


def ch(cid: str) -> str:
    """@brief A chapter cross-reference (`§7`), numbered from CHAPTERS."""
    return f"§{_CH_NUM[cid]}"


def head(cid: str) -> str:
    """@brief A chapter's `##` heading line, numbered from CHAPTERS."""
    return f"## {_CH_NUM[cid]} · {_CH_TITLE[cid]}"


def anchor(cid: str) -> str:
    """@brief The MyST heading anchor a chapter's heading produces."""
    # MyST's own rule (`default_slugify`, GitHub style): lowercase, each space becomes
    # "-", then every character that is not a word character, "-" or a space is dropped.
    # So "14 · Raw data & provenance" is "14--raw-data--provenance"; collapsing the runs
    # names an anchor no heading produces.
    text = f"{_CH_NUM[cid]} · {_CH_TITLE[cid]}".lower().replace(" ", "-")
    return "#" + re.sub(r"[^\w\- ]", "", text)


# ---------------------------------------------------------------------------
# the instrument registry — every table on this page is derived from it
# ---------------------------------------------------------------------------
@dataclasses.dataclass(frozen=True)
class surface_t:
    """@brief One measurement surface: the unit of comparability on this page."""

    id: str
    title: str
    measures: str
    rule: str
    extra: tuple[str, ...] = ()     # harnesses that are not a `cpp/bench/bench_*.cpp`
    extra_at: tuple[str, ...] = ()  # chapters those extra harnesses appear in


SURFACES: tuple[surface_t, ...] = (
    surface_t("conformance", "Cross-core conformance", "byte-exactness across cores, not speed",
              "any DISAGREE fails CI", ("conformance/run-all.py",), ("conformance",)),
    surface_t("inproc", "In-process timing", "per-operation latency and throughput in one process",
              "gated per PR and per `main` push, same-runner"),
    surface_t("framed", "Framed-hop timing", "what one wire frame costs, before and after the payload",
              "batch-amortized against the host clock, self-calibrating"),
    surface_t("counted", "Allocation counting", "exact allocations and bytes around ONE operation — counted, never timed",
              "forward hop hard-gated at zero; per-vertex block count ratcheted exactly"),
    surface_t("net", "Network timing", "one-way latency over a real socket, two processes",
              "same topology for both engines; p50, the p99 tail and the p999 deep tail — "
              "published, never gated"),
    surface_t("compare", "Engine comparison", "libtracer and Zenoh side by side, absolute",
              f"same runner, {ROUNDS} — no ratios"),
    surface_t("codec", "Cross-core codec", "decode→encode roundtrip per implementation",
              "the same v1 vectors for every core",
              ("typescript/…/bench/perf.mjs", "rust/examples/perf.rs"),
              ("codec",)),
    surface_t("scaling", "Concurrency & scaling", "how one shared object behaves as threads are added",
              "many-core host, run on demand — not part of the published sweep"),
    surface_t("meta", "Instrument self-check", "that the harness's own estimator reproduces a distribution it was given",
              "run before trusting a published percentile; touches neither clock nor library"),
)


@dataclasses.dataclass(frozen=True)
class instrument_t:
    """@brief One harness: what it drives, what it reports, and where that lands.

    `what` is the whole description a reader gets — one or two sentences, present
    tense, no history. If a bench needs more than that to be understood, the place
    for it is the bench's own file header, an ADR, or the CHANGELOG.
    """

    src: str
    surface: str
    sections: tuple[str, ...]  # chart sections this bench feeds; () = not charted here
    what: str
    units: str
    gate: str = "—"


INSTRUMENTS: tuple[instrument_t, ...] = (
    # -- the published sweep ------------------------------------------------
    instrument_t(
        "bench_libtracer.cpp", "inproc", ("dispatch", "routing", "memory"),
        "Drives the in-process hot path — resolve a vertex, write a value, notify, deliver — "
        "swept over fan-out, payload size, topic count, thread count, endpoint type, value "
        "backend and dispatch mode. Below 1 KiB an `inproc` op includes the producer's own "
        "allocation and copy of the value; from 1 KiB the value is built and freed off the "
        "clock and the op is the write alone. `inproc-borrow` copies no payload but still "
        "allocates per write. "
        "The `inproc` fan-out and payload sweeps, `inproc-borrow` and the `inproc-path` "
        "topic sweep also publish a `<mode>-batch` twin timed over a calibrated batch, and "
        "`inproc-pool` has its own in the `inproc-pool-batch` family; the grid, `topics-*`, "
        "`inproc-deliver`, `inproc-target-*`, `eptype-*`, `mixed` and `inproc-mt*` rows have "
        "none. "
        "Delivery rates are counted at the subscriber, and a `dce-canary` row fails the run "
        "if timed work is optimized away. Its `fold-*`, `lkv-*` and "
        "`*alloc-mt*` rows are what the routing and memory chapters chart. The data-path "
        "rows run over a payload ladder up to 64 KiB, and the `cliff-alloc-*` rows time one "
        "segment alloc/free at every size of the allocator-cliff ladder.",
        "ns p50 / p99 / mean · deliveries/s",
        "per-PR + per-push gate, thirty-five canonical points"),
    instrument_t(
        "bench_forward_demux.cpp", "framed", ("routing",),
        "Drives one FWD forward hop through the inbound link's own receiver against a registry "
        "of N links, with the target child registered first (`fixed`) or last (`scan`). It "
        "never resolves a vertex, so it measures routing alone.",
        "ns p50, batch-amortized",
        "recorded per `main` push"),
    instrument_t(
        "bench_chain_delivery.cpp", "framed", ("routing",),
        "Drives the Nth `FWD{WRITE}` of an established stream over its PAIR chain — the steady "
        "state every stream delivery takes — resolved at its "
        "terminus (`chain-terminus`) or forwarded one hop downstream (`chain-forward`), plus the "
        "per-link state a hop keeps for it.",
        "ns p50 · allocations per frame · RSS",
        "recorded per `main` push"),
    instrument_t(
        "bench_forward_heap.cpp", "counted", ("memory",),
        "Replaces the global allocator with a counting wrapper and arms it around exactly one "
        "operation, so every number is an exact count rather than a sample. Eight probes: the "
        "forward hop, a terminus resolve, five resident-vertex shapes, and a wire-driven "
        "registration's escape from the injected memory seam.",
        "allocations · live usable-size bytes",
        "forward hop = 0 allocations; per-vertex bytes +2%, block counts exact"),
    instrument_t(
        "bench_codec.cpp", "codec", ("codec",),
        "Decodes and re-encodes every shared v1 conformance vector through the C++ core — the "
        "`lang` axis of the cross-core codec surface, run identically by the TypeScript and "
        "Rust cores over the same inputs.",
        "ns per roundtrip · roundtrips/s",
        "—"),
    instrument_t(
        "bench_zenoh.cpp", "compare", ("zenoh",),
        "The Zenoh side of the in-process comparison: intra-session peer pub/sub over zenoh-c, "
        "sweeping the same fan-out / payload / endpoint matrix and emitting the same RESULT rows.",
        "ns p50 / p99 · deliveries/s",
        "—"),
    instrument_t(
        "bench_transports.cpp", "net", ("zenoh",),
        "libtracer's network latency: a publisher and a subscriber process on one host, one "
        "transport each (UDP / TCP / WebSocket), payload carrying a send timestamp so one-way "
        "latency is valid across the two processes. Every paced probe is kept, so the same run "
        "yields the deep tail and the sample count that backs it.",
        "ns p50 / p99 / p999 / max, one-way · samples per point",
        "—"),
    instrument_t(
        "bench_zenoh_net.cpp", "net", ("zenoh",),
        "The Zenoh side of the same two-process network measurement, over a configured UDP "
        "endpoint with multicast scouting disabled so the pair talks only over that socket. It "
        "shares the subscriber-side accumulator with the libtracer arm, so both engines' tails "
        "are estimated by the same code from the same number of samples.",
        "ns p50 / p99 / p999 / max, one-way · samples per point",
        "—"),
    instrument_t(
        "bench_compose_net.cpp", "net", (),
        "libtracer's composition-throughput arm: a publisher process ships a K-link rope as one "
        "`sendmsg(iovec)` and a subscriber process counts the values it observes arriving, swept "
        "over K. The rate is the receiver's own count over the receiver's own clock, and the run "
        "is refused outright if it observed no values or any malformed record. Its numbers reach "
        "no chart here: the comparison's publication is a separate, reviewed step.",
        "values/s and messages/s observed · values per message · ns one-way per K-value group"),
    instrument_t(
        "bench_zenoh_compose.cpp", "net", (),
        "The Zenoh arm of the same measurement, over a configured loopback UDP endpoint with "
        "multicast scouting disabled. It has no composite send, so the same K values are K puts; "
        "it shares the subscriber-side counter with the libtracer arm, so a value means the same "
        "thing on both sides. Its publisher is audited for wire use before any number is taken, "
        "so a run in which it never transmitted cannot report one.",
        "values/s and messages/s observed · values per message · ns one-way per K-value group"),
    # -- the wire plane, run on demand --------------------------------------
    instrument_t(
        "bench_forward_rope.cpp", "framed", (),
        "Forwards a frame that arrives as a multi-link rope, where TLV headers straddle link "
        "boundaries and every peek is a walk with stitching, swept over link count at a fixed "
        "frame and registry size.",
        "ns p50 · allocations per hop"),
    instrument_t(
        "bench_terminus_tier.cpp", "framed", (),
        "Resolves the same frame through both reader tiers — the eager arena reader and the "
        "lazy rope reader — plus a flatten-then-arena arm, swept over frame size and link count.",
        "ns p50 · allocations per resolve"),
    instrument_t(
        "bench_subscriber_suspend.cpp", "inproc", (),
        "Writes to one producer with N live callback edges alone, beside N cleared slots and "
        "beside N suspended edges, swept over fan-out and payload size, and times the "
        "control-plane switch from one suspended edge to another against an unsubscribe plus "
        "re-subscribe.",
        "ns per write · deliveries/s · ns per switch"),
    instrument_t(
        "bench_subscription_selector.cpp", "inproc", (),
        "Switches a subscription selector between two options at fan-out 1, 32 and 1024, "
        "through the host API and through the `active` field write, and writes to a producer "
        "whose delivering edges stand beside a selector's suspended ones, swept over payload size.",
        "ns per switch · ns per write · deliveries/s"),
    instrument_t(
        "bench_admission_gate.cpp", "inproc", (),
        "Times a write through an `on_admit` filter and through a payload-right table, 64 B "
        "to 16 KiB, with and without re-registration churn at a sibling address: the "
        "declaration gate's walk stays flat under churn. A diagnostic, not a gate.",
        "ns/op · ns p50 / p99 · churn bytes"),
    instrument_t(
        "bench_retire_park.cpp", "inproc", (),
        "Retires and revives one vertex with no `collect()` between, in ten windows up to "
        "the park's bound (`kParkEntries`): a park that grows geometrically keeps the cycle "
        "rate flat as it fills. A diagnostic, not a gate. A window is a tenth of the bound: "
        "rows recorded with other window sizes are not comparable with these.",
        "cycles/s per window · last/first"),
    instrument_t(
        "bench_walk_writer.cpp", "inproc", (),
        "Times a vertex registration, which takes the map lock exclusively, while 0, 1, 2, 4 "
        "or 8 threads run composed reads over a 99,856-vertex branch: since #2846 a walk "
        "yields to the waiting writer, so the latency should not grow with the reader count. "
        "A diagnostic, not a gate.",
        "writer µs p50 / max · walks · yields"),
    instrument_t(
        "bench_write_spelling.cpp", "framed", (),
        "Times one remote write, request in and acknowledgement out, through a `fwd_router_t` "
        "whose link hands each request up as the WebSocket server does: `write-path` names the "
        "target by its canonical path, `write-pair` by the compact PAIR element the client "
        "learned. Target depth 2, 4 and 8 segments, payload 64 B to 16 KiB, with and without "
        "ACL enforcement; the two spellings alternate at each point. A diagnostic, not a gate.",
        "ns p50 / p99 · instructions per write · dst bytes"),
    instrument_t(
        "bench_plain_value.cpp", "inproc", (),
        "Reads the payload of one plain `VALUE` TLV from a span through `plain_value_payload` "
        "and through `tlv_node_t::over`, with an A/A repeat of the `over` arm; payload 4 B to "
        "16 KiB, no trailer, so both arms should be flat across sizes. A diagnostic, not a gate.",
        "ns per read · instructions per read"),
    instrument_t(
        "bench_field_write.cpp", "framed", (),
        "Times one acknowledged field write (`:settings.app.kp`), request in and acknowledgement "
        "out, through a `fwd_router_t` with one link, beside the same write with no selector, with "
        "no acknowledgement and from a per-writer session; payload 64 B to 16 KiB. "
        "`run_resolve_profile.sh` runs it under callgrind to split the terminus by phase. "
        "A diagnostic, not a gate.",
        "ns p50 / p99 · instructions per write"),
    instrument_t(
        "bench_chain_delivery_pair.cpp", "framed", (),
        "Stream delivery over the RFC-0029 PAIR chain at 1 and 3 hops, 64 B to 16 KiB, "
        "unbatched and with BATCH, with the reply leg priced separately. A report, not a gate.",
        "ns p50 per frame · wire bytes per hop"),
    instrument_t(
        "bench_can_reassembly.cpp", "framed", (),
        "Two CAN transport ends on an in-process bus, classic and FD, 4 B to 64 KiB: the "
        "thread CPU of one send plus its reassembly and delivery, and the receiver's RX-store "
        "bytes. A report, not a gate.",
        "CPU ns per send · RX-store bytes"),
    instrument_t(
        "bench_transport_iov.cpp", "counted", (),
        "Assembles the real transports' `::iovec` table at rising span counts to find the width "
        "at which it stops fitting inline and allocates.",
        "allocations · bytes, per span count"),
    instrument_t(
        "bench_iov_spill_cost.cpp", "counted", (),
        "Censuses the egress span counts the rope forward arm actually hands a transport, then "
        "times the gather at the spill width against an inline control pair at the same +1 delta.",
        "spans per frame · ns p50"),
    instrument_t(
        "bench_wire_heap.cpp", "counted", (),
        "Drives real loopback TCP/UDP/WS sockets with thread-local allocation counters, so one "
        "frame's egress cost on the sending thread and its ingress cost on the transport's "
        "receive thread are attributed separately.",
        "allocations · bytes, per frame per direction"),
    instrument_t(
        "bench_conn_ram.cpp", "counted", ("memory",),
        "Stands up a real server transport and drives K raw client peers at it, reading the live "
        "balance of the link's memory seam and the heap when the server is up and quiesced, at "
        "K established connections, and after teardown.",
        "live bytes per link · live bytes per connection",
        "per-connection bytes drift past a measured ±8 B / ±0.5% band — FAILS the counted "
        "ledger before a merge, WARNS on the pinned host after it (cpp/bench/ram_census_pins.json "
        "carries the pins and the activation mode, fail since #2827)"),
    instrument_t(
        "bench_peer_counts.cpp", "counted", ("ledger",),
        "Relays paced FWD{WRITE} frames from a writer process through one node to a remote "
        "subscriber over TCP and WS, counting the node's memcpy/memmove bytes, socket syscalls "
        "and voluntary task switches per frame at 64 B to 16 KiB, then counts idle wakeups per "
        "second with 32 peers and no traffic.",
        "bytes copied · syscalls · switches, per frame · wakeups per second",
        "any counted row past its pin (cpp/bench/ledger/) fails every PR (counted-ledger.yml); a "
        "fall fails too, with a re-pin"),
    instrument_t(
        "bench_ram_census_tcp.cpp", "counted", ("memory",),
        "Prices a 100-vertex node — mixed int, array and stream values, 4–64 B each — stage by "
        "stage on the live heap balance: empty graph, vertices registered, values written, TCP "
        "listener up, a second-process peer connected, and the steady state after a mixed op "
        "storm, with a null arm and residual check bracketing every run.",
        "live bytes · blocks, per stage · bytes per vertex"),
    instrument_t(
        "bench_lean_value_path.cpp", "counted", ("memory",),
        "Counts every allocation and byte one publish costs, stage by stage along the value "
        "path — a local write with callback subscribers, the same write to a vertex that "
        "retains nothing, the same write fanned to K stored target vertices and to K HANDLER "
        "targets, a producer handing over "
        "its own bytes, a FWD{WRITE} through the terminus "
        "below and at-or-above the copy-or-share threshold, egress through the base "
        "scatter-gather, and the "
        "RFC-0028 one-block prototype — over a warm window of 1,000 publishes.",
        "allocs · heap bytes · payload copies, per publish per stage"),
    instrument_t(
        "bench_failable_census.cpp", "counted", (),
        "Counts the blocks each peer-driven control-plane operation draws from the injected "
        "resource against those that escape to the global heap, and A/Bs the two growable-array "
        "guard shapes a nothrow migration chooses between.",
        "blocks per operation · ns per growth"),
    instrument_t(
        "bench_tcp_fanin.cpp", "net", (),
        "Raises the number of simultaneous TCP peers against the server's single poll thread and "
        "counts frames delivered, to find where that thread saturates before the host does.",
        "frames/s, per peer count"),
    instrument_t(
        "bench_pin_ratio.cpp", "counted", (),
        "Times the WRITE store leg over a (payload x segment) grid with the copy branch and the "
        "shared-subview branch rotating as interleaved copy-or-share THRESHOLD arms inside one "
        "process (RFC-0028 §5.3), and reports each cell's share/copy split two independent ways "
        "so no timing is read off an arm that never reached the branch. Pairs with "
        "`bench_pin_net.cpp`; the control is the copy-always arm (threshold `SIZE_MAX`) of this "
        "same binary.",
        "ns per store · pins and copies per cell"),
    instrument_t(
        "bench_scale_sweep.cpp", "inproc", (),
        "Sweeps the REGISTERED-VERTEX POPULATION over 10^3/10^4/10^5/10^6 and decomposes what "
        "grows with it. Each candidate leg is measured in isolation against the same population, "
        "in one process: a write through a pre-bound handle touching all N vertices, `find()` "
        "alone over the same N addresses, a probe address of fixed depth and fixed per-level "
        "fan-out (the ADR-0057 population-independence claim, verified rather than assumed), and "
        "a working-set control that keeps N vertices resident while touching exactly one — the "
        "arm that separates resident-set size from touched-set size. Beside them it prices "
        "`register_vertex_key` descent, the O(N) `vertex_slot` reverse scan, `for_each_vertex` "
        "enumeration, and the MEASURED heap and RSS bytes per vertex. Diagnostic: nothing here "
        "is gated, because a population axis this new has no stability record to gate against.",
        "ns per operation, by leg · bytes per vertex"),
    instrument_t(
        "bench_subscribe_index.cpp", "counted", (),
        "Prices the per-link departure index (`graph_t::index_link_vertex`) on the remote "
        "SUBSCRIBE path, swept over 4/8/16/32/65 distinct link names at a held-constant vertex "
        "population. Four arms rotate inside one binary — a no-index sentinel, the shipped "
        "name-keyed index transcribed line for line, the same index keyed by a token the caller "
        "already holds, and the graph-only re-key that must still hash the arriving name — "
        "beside the live `subscribe_wire` for proportion. A counting `std::pmr::memory_resource` "
        "reports bytes at rest on the same axis, and the run refuses to report unless the "
        "transcription reproduces the shipped index byte for byte and allocation for allocation. "
        "The A/A null is carried in the run as two ABBA-interleaved tags, so every delta is read "
        "against a band from its own window.",
        "ns per index operation · bytes at rest per link"),
    instrument_t(
        "bench_reply_leg.cpp", "framed", (),
        "Drives the PRODUCER fan-out leg: one write to a vertex with N remote subscribers, which "
        "runs `deliver_remote` N times and opens each with a registry scan for the subscriber's "
        "link. Swept over fan-out, registry width and scan position (the link registered first "
        "against last), with the deliveries counted at the destination link and the resolutions "
        "counted exactly by addressing the subscribers through the bus-peer tier.",
        "ns per write, median with range \u00b7 deliveries and resolutions per write"),
    instrument_t(
        "bench_reply_dispatch.cpp", "framed", (),
        "Drives a READ through the router's receive path to its reply on the same stub link, "
        "once on a link with no per-peer identity and once on a link whose delivering session "
        "has a handle, interleaved; the rows are reply-p2p and reply-flat-handle.",
        "ns per answered READ, best of rounds"),
    instrument_t(
        "bench_target_binding.cpp", "inproc", (),
        "Prices `graph::target_binding_t` on the LOCAL target-edge delivery leg: the "
        "same `dispatch_edge_target` in ONE binary, taking its bound `deref_vertex_slot` "
        "spelling or its canonical `find_ptr` fallback according to the shipped mint rule "
        "(a target registered before the subscribe binds; one registered after does not), "
        "swept over the target key's DEPTH. Each point's leg is COUNTED by "
        "`graph_t::target_canonical_resolves()` rather than assumed, and the canonical arm's "
        "own instrumentation atomic is priced in the same binary and subtracted.",
        "ns per delivery, p50 · canonical resolutions per delivery"),
    instrument_t(
        "bench_mount_resolve.cpp", "framed", (),
        "Drives one whole forward hop — peek, mount descent, head rebuild, egress — through a "
        "registry of N mounts of width W segments, addressed to the last-registered mount, and "
        "counts the frames that actually reached the intended egress link so no cell's timing is "
        "read off a hop that fell to the terminus instead. Written to compile unchanged against "
        "the pre-lift tree, so the two binaries interleave as A/B arms on one machine.",
        "ns per hop, p50 · hits vs iters per cell"),
    instrument_t(
        "bench_pin_net.cpp", "net", (),
        "Drives FWD{WRITE} across two processes over real UDP into a receiver whose RX backend is "
        "a bounded pool, counting deliveries in the receiver's own graph and sampling the pool's "
        "free-slot floor and refusal count while the load runs — so the throughput figure is a "
        "receiver's count and the RAM figure is an observed exhaustion rather than arithmetic.",
        "deliveries/s · free slots · rx drops"),
    instrument_t(
        "bench_qos_census.cpp", "counted", (),
        "Counts, per vertex shape, whether an extension block is allocated at all — the "
        "pay-for-what-you-use split RFC-0022 §3.B widened by deleting the registration "
        "parameter that could force one. Classifies through `vertex_t::has_extension_block`, "
        "the census observable that replaced comparing `settings()`'s returned address "
        "against a shared defaults constant.",
        "vertices per bucket"),
    instrument_t(
        "bench_tcp_peer_scaling.cpp", "net", (),
        "Separates the single poll thread's three costs by moving one axis at a time: an "
        "`idle-fanout` arm holds the load at one active sender and raises the number of "
        "connected-but-silent peers, so any loss is descriptor scanning alone, and an "
        "`active-fanout` arm raises active peers below the core count to price the thread "
        "itself. Reports each point as a median with min/max and declines to state a ratio "
        "when the sweep's ends overlap.",
        "frames/s + ns p50 / p99, per peer count"),
    instrument_t(
        "bench_stream_egress.cpp", "net", (),
        "One WebSocket session fed back to back at 64 B, 1 KiB, 4 KiB and 16 KiB, by one "
        "publisher (solo: the uncontended write and role release every send pays) or by two "
        "racing for the session's writer role (pair: the write-interest handoff of #3396).",
        "deliveries/s · send-call ns p50 / p99 / mean, per size"),
    instrument_t(
        "bench_tcp_baseline.cpp", "net", (),
        "The same fan-in topology with timestamped payloads, on a fresh server per sweep point, "
        "so aggregate throughput and the full one-way latency distribution come from one run.",
        "frames/s · ns p50 / p99 / p999 / max"),
    instrument_t(
        "bench_noise_link.cpp", "net", (),
        "The Noise link harness's libtracer arms: one warm link pair per arm on loopback — the "
        "plain UDP link, and the Noise link (#2073) over the same carrier behind a build "
        "switch — timed for one request and its echo, for a blast stream with 1-in-64 frames "
        "stamped, and for a fresh pair's setup to first reply (the handshake, on a secured "
        "link), at 64 B, 1 KiB, 4 KiB, "
        "16 KiB and the datagram bound, with the heap, resident set and threads one pair costs. "
        "The stream is a libtracer LINK, unbatched (one frame per send); a stream-batch twin "
        "packs K values per send with compose_batch. The composed-graph comparison with Zenoh "
        "is run_compose.sh's.",
        "ns p50 / p99 RTT and one-way · exchanges/s, frames/s, MB/s · bytes per pair"),
    instrument_t(
        "bench_zenoh_link.cpp", "net", (),
        "The Zenoh arms of the same harness, through the same driver: a warm session pair over "
        "plain UDP, and over TLS and QUIC as the secured counterpart of the Noise link — "
        "different security protocols with the same goal, authenticated encryption — with "
        "setup (the handshake) on its own row. Request/reply uses express publishers; the "
        "stream is a Zenoh SESSION, batched by default, so it is not a link-for-link "
        "throughput comparison (run_compose.sh is).",
        "ns p50 / p99 RTT and one-way · exchanges/s, frames/s, MB/s · bytes per pair"),
    instrument_t(
        "bench_noise_crypto.cpp", "framed", (),
        "Prices the Noise_NNpsk0_25519_ChaChaPoly_SHA256 session on every crypto backend the "
        "build found (libsodium, OpenSSL, mbedTLS PSA): ChaCha20-Poly1305 seal and open per "
        "frame up to the datagram bound, X25519, HKDF and each side's whole handshake, with "
        "the heap, allocations and stack each holds. Every backend must first reproduce the "
        "RFC 7748 vector and every other backend's handshake transcript byte for byte.",
        "ns p50 / p99 per op · frames/s, MB/s · bytes, allocations"),
    # -- concurrency & scaling, run locally on a many-core host -------------
    instrument_t(
        "bench_fanout_clone_storm.cpp", "scaling", (),
        "T threads clone and release one shared segment view — the per-subscriber delivery "
        "primitive, with T standing in for fan-out width — as T scales 1 → 128.",
        "clone+release/s, aggregate and per thread"),
    instrument_t(
        "bench_await_wakeup_storm.cpp", "scaling", (),
        "One writer storms writes at a hot vertex while W threads each loop on `await` for it, "
        "as W scales 1 → 128.",
        "writes/s · wakeups/s"),
    instrument_t(
        "bench_rx_source_topology.cpp", "scaling", (),
        "T receive threads forward rope frames with the RX block source shared across all "
        "children, one pool shared, or one pool per child. One seam; the whole-node instrument "
        "is `bench_store_sweep.cpp`.",
        "frames/s per thread count"),
    instrument_t(
        "bench_store_sweep.cpp", "scaling", (),
        "Composes a whole node under four allocation-store configurations — the shipped all-heap "
        "baseline plus ADR-0079's WIDE, MID and NARROW, at equal total slab — and drives one "
        "workload that draws all four of its allocation channels: a rope forward hop (router "
        "`rx` plus the transport egress gather), a graph write (the `std::pmr` channel) and a "
        "composed subtree read (the failable `ctl` channel). Reports each leg's latency, "
        "fan-out throughput as receive threads scale 1 → 24, and each store's deterministic "
        "high-water; its `calibrate` mode fails the run if any channel served nothing.",
        "ns p50 · ops/s per thread · store bytes",
        "store bytes + the T=1 latency cell recorded per `main` push, occupancy additionally "
        "warn-ratcheted; the T=1 p50 of every leg on NARROW and WIDE gated per PR; "
        "the T-sweep stays diagnostic — see cpp/bench/README.md"),
    instrument_t(
        "bench_store_escape.cpp", "counted", (),
        "The memory half of the store sweep, in its own binary so a global `operator new` "
        "override cannot bias the timed arms: it composes the same four configurations and "
        "counts what still ESCAPES to the process heap, standing the node up and then per "
        "workload iteration. Non-zero in every arm while vertex placement remains on the global "
        "heap, which is the point of the number.",
        "heap bytes and allocations, per arm and window",
        "never gated — a process-heap high-water moves 66% across runs"),
    instrument_t(
        "bench_source_role.cpp", "inproc", (),
        "The same write at a vertex that RETAINS a last-known-value and at one that retains "
        "nothing, swept over subscriber width 0/1/4 and value link count 1/4 — the axis "
        "`inproc-target-*` does not cover, because that pair sweeps the role of the delivery "
        "TARGET and this one sweeps the role of the vertex being WRITTEN. Fan-out ZERO isolates "
        "the write from delivery. Also times the clone term alone across the rope's "
        "inline/spill boundary.",
        "ns p50 · writes/s, per role, fan-out and link count",
        "diagnostic, never gated — its rows are absent from the default sweep the gate joins on"),
    instrument_t(
        "bench_source_role_alloc.cpp", "counted", (),
        "The heap half of that question, in its own binary for the reason bench_store_escape "
        "gives: how many process-heap blocks one write costs at each role and link count. A "
        "block drawn on every write is a shed-on-OOM exposure, so the count is the check: a "
        "HANDLER reads exactly one block per write below the retaining role at every link "
        "count.",
        "allocations and frees per write, per role and link count",
        "never gated — a decision input, reported as a count"),
    instrument_t(
        "bench_publish_leg.cpp", "inproc", (),
        "Separates the two halves of a write at 0 and 1 subscribers: `assign`, which performs "
        "RFC-0008's state transition and sends nothing, against `write`, which then delivers. "
        "The in-tree instrument for the producer-side publish leg of RFC-0025 §4.6.2; its "
        "`assign` row is the `vertex_t::store`-alone figure that section states on a "
        "host-stamped basis.",
        "ns p50 / p99 / mean · operations/s, per verb and subscriber count",
        "never gated — every arm is a subset of the already-gated `inproc` point"),
    instrument_t(
        "bench_writer_fanin.cpp", "scaling", (),
        "N writers on ONE vertex, plain last-writer-wins against a STREAM retaining a bounded "
        "history, swept 1 → 8 writers with the two arms run back to back at each width so the "
        "stream/lock-free ratio is same-run. The committed instrument for §4.6.2's four-writer "
        "leg; it prices receiving-vertex retention (RFC-0025 §4.6.1 Amendment 2).",
        "aggregate and per-thread ops/s · the same-run ratio",
        "never gated — a many-thread aggregate rate is a property of the host"),
    instrument_t(
        "bench_lkv_slot.cpp", "scaling", (),
        "Concurrent publishers and readers on one last-known-value slot across five reclamation "
        "arms, plus `graph_t::write` driven from T threads against distinct vertices that share "
        "nothing but a lock stripe.",
        "ops/s · ns p50, per thread count"),
    instrument_t(
        "bench_hazard_node.cpp", "scaling", (),
        "Isolates hazard-slot NODE ACQUISITION, which every other LKV bench amortizes away: it "
        "holds thousands of never-written slots live so that each publish takes the allocating "
        "arm rather than the free list, and reports that arm, the retire-scan-free path and a "
        "free-list-hit control separately. Each arm is timed as one block, so its rate is the "
        "only figure it reports.",
        "acquisitions/s · releases/s"),
    instrument_t(
        "bench_contention.cpp", "scaling", (),
        "Measures the machine rather than libtracer: nine arms isolating a thread-private "
        "counter, a shared read, contended read-modify-writes, false sharing and lock costs, so "
        "a claim about a shared line can be checked against the box in front of you.",
        "ns per op · ops/s, per thread count"),
    # -- the instrument that measures an instrument -------------------------
    instrument_t(
        "bench_tail_validate.cpp", "meta", (),
        "Feeds the shared latency accumulator distributions whose quantiles are known by "
        "construction and prints measured against analytic. It touches neither the clock nor "
        "libtracer, so a failure is a defect in the estimator and nowhere else.",
        "quantile ns, measured vs analytic"),
)


@dataclasses.dataclass(frozen=True)
class probe_t:
    """@brief One armed window of the allocation-counting instrument."""

    id: str
    what: str
    gate: str


PROBES: tuple[probe_t, ...] = (
    # The two instrument self-checks come first here for the same reason they are emitted
    # first by the bench: every other row on this table is worthless if either one reddens.
    # They carry no series — their rows lead with `mr_served=` precisely so the emitter and
    # the ratchet skip them — so they appear here as documentation of the guard, not a trend.
    probe_t("canary_seam_only",
            "a `std::pmr::vector` filled over the INJECTED seam — the seam must serve and "
            "nothing may escape, which is what makes `reg_escape`'s two columns disjoint",
            "**hard** — instrument self-check, aborts the run"),
    probe_t("canary_heap_escape",
            "the identical vector filled over the PROCESS HEAP — the escape must be SEEN, "
            "so an operator-new override gone blind cannot hand every zero below a free pass",
            "**hard** — instrument self-check, aborts the run"),
    probe_t("forward", "one FWD forward hop, from arrival to egress",
            "**zero** allocations, every CI run (ADR-0038 §16KB-RAM)"),
    probe_t("terminus", "one terminus resolve, which may allocate (ADR-0041)", "report-only"),
    probe_t("vertex", "a bare default leaf vertex at rest", "bytes +2% · blocks exact"),
    probe_t("vertex_value", "the same leaf plus the increment one small LKV write adds",
            "bytes +2% · blocks exact"),
    probe_t("vertex_app5", "a leaf carrying an owning five-field app descriptor table (ADR-0058)",
            "bytes +2% · blocks exact"),
    probe_t("vertex_app5_static", "the same table installed borrowed, its slots viewing caller flash",
            "bytes +2% · blocks exact"),
    probe_t("fanout_wide", "one publish at a large subscriber count", "report-only"),
    probe_t("reg_escape",
            "a wire-driven `/net/<module>/<name>` registration on a graph with a memory resource "
            "injected — what the resource never saw. Target: zero (ADR-0065), pinned there",
            "**zero** — any block or byte fails (`MEM_ZERO_POINTS`)"),
)


def _sources() -> set[str]:
    """@brief Every bench translation unit on disk, the registry's join key."""
    return {p.name for p in (REPO / "cpp" / "bench").glob("bench_*.cpp")}


def check_registry() -> None:
    """@brief Fail the build on a registry that has drifted from the tree.

    Three ways a hand-maintained list goes stale, and all three are checked here
    rather than noticed later: a bench lands with no description, a description
    outlives the bench it describes, or a chart section is drawn on this page with
    no instrument claiming it. Failing the docs build is the point — a new bench
    cannot reach the page without a sentence saying what it does.
    """
    on_disk, described = _sources(), {i.src for i in INSTRUMENTS}
    if missing := sorted(on_disk - described):
        raise SystemExit("gen_results_page: bench(es) with no INSTRUMENTS entry — add one "
                         f"sentence saying what each drives and reports: {', '.join(missing)}")
    if extra := sorted(described - on_disk):
        raise SystemExit(f"gen_results_page: INSTRUMENTS describes deleted bench(es): {', '.join(extra)}")
    known = {s.id for s in SURFACES}
    if bad := sorted({i.surface for i in INSTRUMENTS} - known):
        raise SystemExit(f"gen_results_page: unknown surface(s) in INSTRUMENTS: {', '.join(bad)}")
    charted = {f.get("section", "other") for f in render_history.FAMILIES}
    claimed = {s for i in INSTRUMENTS for s in i.sections}
    if orphan := sorted(charted - claimed):
        raise SystemExit("gen_results_page: chart section(s) with no instrument behind them: "
                         f"{', '.join(orphan)}")
    if ghost := sorted(claimed - set(_CH_NUM)):
        raise SystemExit(f"gen_results_page: instrument(s) claim a chapter that does not exist: {', '.join(ghost)}")
    probed = {m.group(1) for f in render_history.FAMILIES
              for name, _ in f.get("names", [])
              if (m := re.match(r"heap (?:allocs|bytes) per (\w+) \(probe\)", name))}
    if gap := sorted(probed - {p.id for p in PROBES}):
        raise SystemExit(f"gen_results_page: charted probe(s) with no PROBES entry: {', '.join(gap)}")


def surfaces_table() -> str:
    """@brief The comparability table. Harness and chapter columns are JOINED from
    INSTRUMENTS, so a surface can never claim a bench that no longer feeds it."""
    rows = ["| surface | what it measures | harness | where it appears | discipline |",
            "| --- | --- | --- | --- | --- |"]
    for s in SURFACES:
        members = [i for i in INSTRUMENTS if i.surface == s.id]
        harness = ", ".join([f"`{n}`" for n in s.extra] + [f"`{i.src[:-4]}`" for i in members])
        where = [ch(c) for c in dict.fromkeys(s.extra_at + tuple(c for i in members for c in i.sections))]
        if any(not i.sections for i in members):
            where.append("on demand")
        rows.append(f"| {s.title} | {s.measures} | {harness} | {', '.join(where) or 'on demand'} "
                    f"| {s.rule} |")
    return "\n".join(rows)


def lands(i: instrument_t) -> str:
    """@brief Where one instrument's numbers actually end up — chapters, gate, or nowhere.

    Derived from the same two fields the rest of the page is built from, so it cannot
    disagree with the charts: `sections` is where the numbers are drawn, `gate` is
    whether anything at all watches them between builds. An instrument with neither
    produces numbers that live only in the terminal of whoever last ran it — a real
    state, worth naming on the page rather than hiding. Some of those are deliberate
    (the many-core scaling arms have no shared-runner equivalent) and some are a
    standing gap; the surface column is what tells them apart.

    This deliberately does NOT try to classify `gate` as "gates" versus "records". That
    field is free prose describing a discipline, and a keyword sniff over it gets the
    answer wrong — `bench_forward_heap`'s "forward hop = 0 allocations" is one of the
    hardest gates in the tree and contains no such keyword. The exact discipline is
    already printed verbatim in the same row's **Gate:** clause, so this column answers
    only the question the row cannot otherwise answer: does anything watch it at all.
    """
    where = [ch(c) for c in i.sections]
    if i.gate != "—":
        where.append("watched")
    return ", ".join(where) if where else "**neither** — on demand only"


def instruments_table(section: str | None = None) -> str:
    """@brief What each harness does, in one or two sentences. `section` filters to a chapter.

    The full table carries a "where it lands" column and the per-chapter ones do not:
    inside a chapter every listed instrument lands in that chapter by construction, so
    the column would repeat the heading. In the full table it is the only place a
    reader can see that a bench exists whose numbers reach no chart and no gate.
    """
    picked = [i for i in INSTRUMENTS if section is None or section in i.sections]
    full = section is None
    head_row = "| harness | what it does | reports |"
    rows = [head_row + (" where it lands |" if full else ""),
            "| --- | --- | --- |" + (" --- |" if full else "")]
    for i in picked:
        gate = "" if i.gate == "—" else f" **Gate:** {i.gate}."
        rows.append(f"| [`{i.src[:-4]}`](https://github.com/avatarsd-llc/libtracer/blob/main/"
                    f"cpp/bench/{i.src}) | {i.what}{gate} | {i.units} |"
                    + (f" {lands(i)} |" if full else ""))
    return "\n".join(rows)


def unpublished_note() -> str:
    """@brief A counted, derived statement of the gap — not a hand-kept list.

    Every previous attempt to keep a list of "benches that are not published" went
    stale within a release, because nothing failed when it did. This one is computed
    from INSTRUMENTS at render time, so it is correct by construction or the docs build
    is broken. `check_registry` already guarantees the registry covers the tree.
    """
    orphans = [i for i in INSTRUMENTS if not i.sections and i.gate == "—"]
    if not orphans:
        return ("Every harness in the table above reaches a chart or a gate — there is no"
                " bench whose numbers land nowhere.")
    by_surface: dict[str, list[str]] = {}
    for i in orphans:
        by_surface.setdefault(i.surface, []).append(f"`{i.src[:-4]}`")
    parts = "; ".join(f"**{dict((s.id, s.title) for s in SURFACES)[k]}** — {', '.join(v)}"
                      for k, v in by_surface.items())
    return (f"**{len(orphans)} of {len(INSTRUMENTS)} harnesses reach neither a chart on this"
            f" page nor a gate**, by surface: {parts}. They are run on demand and read in a"
            " terminal. That is a deliberate state for the concurrency arms — they need a"
            " many-core host and a shared CI runner cannot produce a number worth recording"
            " — and a standing gap for the rest. A measurement that is neither published nor"
            " gated decays into a number nobody can check, so this count is derived here"
            " rather than kept in a list that could quietly go stale.")


def probes_table() -> str:
    """@brief The armed windows of the allocation-counting instrument, and what ratchets."""
    rows = ["| probe | what is armed around | gate |", "| --- | --- | --- |"]
    rows += [f"| `{p.id}` | {p.what} | {p.gate} |" for p in PROBES]
    return "\n".join(rows)


ROUTING_NOTES = """\
### Reading the two demux arms

`fixed` registers the target child first, so its lookup hits on the first compare and the
chart isolates the size-independent part of a hop. `scan` registers it last, so the lookup
walks the whole table. The rise of `scan` over `fixed` at the same registry size **is** the
scan's marginal cost. Read them as a pair; neither means anything alone.

Per-module keying does not narrow that scan — it changes the key, not the container, and a
node's links overwhelmingly sit in one module. It earns its place by keeping two modules'
same-named connections distinct, which is correctness, not lookup time (ADR-0061).

### What the scan costs a real frame

| path | registry work per frame |
| --- | --- |
| plain `FWD` write | mount descent + inbound lookup, **per frame** — the frame carries the full path, so there is nothing to cache against |
| remote delivery to a subscriber | one lookup by link name, **per frame** — the subscriber record holds a name |

The dominant term in a hop is TLV header parsing — the FWD header, the op, the `dst` PATH and
its segments, the selector peek and the `src` PATH on rebuild, each read exactly once — and it
sits at a local optimum for that structure. At `-O3` the parse inlines with values flowing in
registers into the narrow struct's stores, so there is no intermediate object to remove:
forcing the inline, or narrowing the header struct, each *regress* the hop by about 10 %.

A forwarded `FWD` builds no frame: the rebuilt head goes to a stack buffer and the payload is
handed to the transport by reference as a scatter-gather list, which is why the forward charts
are flat in payload size. Zero allocations **in the router** is not zero on the wire —
a transport that does not override the gather form concatenates once in
`transport_t::send(iov)`.

### Retired series

`compact-forward`, `compact-terminus` and `route-handle-egress-*` are no longer produced. They
measured RFC-0004 §E.1's per-link route handle (`ADVERTISE` / `COMPACT` / `HANDLE_NACK`), which
RFC-0032 removed from the protocol and the router; delivery is chain delivery: a `FWD{WRITE}` addressed by
the subscription edge's chain, one element consumed per hop, no state held. Their history stays in the
charts as a closed record and is not comparable to later points; `chain-forward` and
`chain-terminus` (`bench_chain_delivery`) are the standing rows. The cost chain delivery pays is
bytes on the wire, not time per hop, and RFC-0032 accepts that multi-hop byte cost: the
benches report it and never veto on it. `BATCH` is the application's tool for
amortising headers on a steady flow."""


def _parse_codec(out: str) -> list[tuple[int, float, float, float]]:
    """Parse `RESULT\\t...\\tcodec\\t...` lines (12 fields) -> (size, pub_s, p50, mean)."""
    rows = []
    for ln in out.splitlines():
        f = ln.split("\t")
        if len(f) == 12 and f[0] == "RESULT" and f[2] == "codec":
            rows.append((int(f[3]), float(f[6]), float(f[9]), float(f[11])))
    return rows


def _codec_cpp() -> tuple[list | None, str | None]:
    if not CODEC.exists():
        return None, "bench not built (`cmake --build cpp/bench/build --target bench_codec`)"
    rows = _parse_codec(run([str(CODEC), str(VECTORS)]))
    return (rows, None) if rows else (None, "bench produced no codec results")


def _codec_ts() -> tuple[list | None, str | None]:
    if shutil.which("node") is None:
        return None, "node toolchain not available"
    perf = REPO / "typescript" / "packages" / "core" / "bench" / "perf.mjs"
    if not perf.exists():
        return None, "ts perf bench missing"
    proc = subprocess.run(["node", str(perf), str(VECTORS)],
                          capture_output=True, text=True, cwd=REPO)
    rows = _parse_codec(proc.stdout)
    return (rows, None) if rows else (None, "ts-core bench produced no results")


def _codec_rust() -> tuple[list | None, str | None]:
    if shutil.which("cargo") is None:
        return None, "cargo toolchain not available"
    proc = subprocess.run(["cargo", "run", "--release", "--quiet", "--manifest-path",
                           "rust/Cargo.toml", "--example", "perf", "--", str(VECTORS)],
                          capture_output=True, text=True, cwd=REPO)
    rows = _parse_codec(proc.stdout)
    return (rows, None) if rows else (None, "rust-core bench unavailable (cargo build/run failed)")


def codec_block() -> str:
    """Cross-core codec comparison: run all three codec benches over the v1 vectors
    and tabulate the median throughput + p50/mean latency per core. Each runner
    degrades gracefully (a note instead of a crash) if its toolchain is absent, so
    the docs build never hard-fails on a missing core."""
    cores = [("cpp-core", _codec_cpp), ("ts-core", _codec_ts), ("rust-core", _codec_rust)]
    rows = ["| core | throughput (median) | p50 latency (median) | mean (median) |",
            "| --- | --- | --- | --- |"]
    notes: list[str] = []
    if PREVIEW:
        cores = cores[:1]
        notes.append("- _ts-core, rust-core: not run on PR previews (ts.yml and conformance.yml"
                     " build and test them)_")
    any_ok = False
    for name, fn in cores:
        try:
            data, err = timed(f"codec {name}", fn)
        except OSError as e:  # toolchain present but blew up — degrade, don't crash
            data, err = None, str(e)
        if not data:
            notes.append(f"- _{name}: unavailable — {err}_")
            continue
        any_ok = True
        pub = statistics.median(r[1] for r in data)
        p50 = statistics.median(r[2] for r in data)
        mean = statistics.median(r[3] for r in data)
        rows.append(f"| {name} | {pub / 1e6:.1f} M roundtrips/s | {int(p50)} ns | {int(mean)} ns |")
    body = "\n".join(rows)
    if not any_ok:
        body = "_(no core codec bench available in this environment — toolchains absent)_"
    if notes:
        body += "\n\n" + "\n".join(notes)
    return body


def how_to_read() -> str:
    """@brief The reader's obligations: comparability, then the one chart idiom.

    Everything derivable was removed from here rather than restated. The surface
    table below is joined from INSTRUMENTS; what stops a regression and what one
    number is worth against runner noise are chapters of their own, spliced from
    `docs/methodology.md`, and are not summarized twice.
    """
    return f"""\
## How to read this page

Every number here belongs to exactly ONE **measurement surface**, and **a value is only
comparable to values from the same surface** — surfaces use different harnesses, processes
and units. A surface is a property of the series, not of the chapter it is drawn in: a
chapter groups by subject, a subject can be answered by more than one instrument, and this
table is what settles whether two numbers may be compared at all.

{surfaces_table()}

{ch("gates")} is what stops a regression, {ch("noise")} is what one number is worth against
the runner lottery, and {ch("surfaces")} says what each harness actually drives.

### Every chart on this page is the same chart

One idiom, learned once. A **family** is a set of series answering one question, drawn as
lines on shared axes; the x-axis is recorded `main` commits, oldest to newest, except in
{ch("zenoh")} where it is the swept parameter. Each chart names its own swept variable and
pinned scenario beneath its title — which is also why two charts both titled "throughput"
are not comparable to each other: different denominator, by construction.

- 🏷 *dashed* marker = a release tag (**≈** when the tag's commit is not itself a recorded
  point). 🔧 *dotted* = **the bench changed** at that commit, so points either side were
  taken with different rulers and are not comparable. Core changes are deliberately not
  marked: a core change moving the line is the signal the chart exists to show.
- A series label keeps one color across every history chart. The {ch("zenoh")} comparison
  charts use a fixed engine palette instead — their line dimension is which engine, not
  which parameter.
- Families with a numeric parameter carry four switchable views — trend, sweep, heatmap and
  an isometric 3D surface — drawn only over the commits where **every** series of the family
  has a value, so a series that started late cannot fake a trend.
- Every commit-axis view is drawn over a selectable **commit range** (two sliders per card,
  the full history by default). Narrowing it re-bases the axis and the release/instrument
  markers with it, so a short window is a real chart rather than a zoom.
- The paired libtracer-vs-Zenoh cards (fan-out and payload) add a **ratio** toggle on the
  **bench-local** store: zenoh ÷ libtracer per recorded commit, dimensionless, with a parity
  line at 1×. On a latency metric a quotient above 1 means libtracer is faster; on
  throughput the same statement is a quotient below 1, and the y-axis says which. This is
  the comparison to read across a long history: on bench-local both arms of a point are
  measured in the **same pass on one pinned CPU**, so that machine's speed on the day
  divides out of the quotient to first order, while the absolute lines carry the full
  spread. Each point pairs the two engines at one commit; a commit where only one arm
  recorded contributes no point. Measured over bench-local's full store of 12 runs, the
  quotient's spread is about a third lower than the libtracer line's own. The ratio is
  computed from **same-pass arms only**: the hosted store records the best of three runners
  *per series*, so a point's two arms need not be the same runner's, and its cards carry no
  ratio toggle.
- A `source` selector heads each chart block: **bench-local** (the default — one pinned
  self-hosted CPU, the trend instrument) or **GitHub-hosted** (best of three runners per
  series, the portability envelope). One store at a time, page-wide, never overlaid — the
  two answer different questions ({ch("raw")}). A family the selected store has not
  recorded says so instead of drawing an empty axis.
- Hover any point for its exact value, the commit and its subject line — plus the host
  descriptor when the store records one, which the bench-local store does on every point.
  That descriptor carries the run's **clock floor**: the clock's resolution and the measured
  cost of one timed sample, the finest a per-op row could resolve on that host. It also
  carries the **allocator settings** every family process ran under (`alloc pinned` plus the
  fixed glibc mmap and trim thresholds and arena count).

### Two latency series per in-process mode

Every `<mode>` row is timed one operation at a time; every `<mode>-batch` row times a
calibrated batch of the same operation and divides. The clock is a large fraction of a
sub-100 ns write, so the per-op percentiles snap to coarse steps and read high at small
fan-out, converging on the batch row as the operation outgrows the clock — the *Clock
quantization* chart in {ch("dispatch")} plots exactly that gap. Use `-batch` to resolve a
small delta; use the per-op row for **tail shape**, since it is the one with a real p99. A
percentile of batch means measures interference between batches rather than the tail of an
operation, so the `-batch` rows publish no p99 at all rather than a fabricated one. Every
batch row's window is at least 20 µs and its figure is kept to the picosecond, so a 3 ns row
is not stepped in whole nanoseconds."""


def compare_intro() -> str:
    """@brief The comparison chapter's lede. Fairness is the methodology section below it."""
    return f"""\
{head("zenoh")}

Both engines on **one runner, {ROUNDS}**, so the numbers are directly comparable on
identical hardware: two **in-process** comparison axes — subscriber fan-out and payload size
— and a **network latency** comparison over the real loopback kernel path, one socket and
one paced value per transport in two processes. The charts plot **absolute** throughput,
latency and bandwidth as series on shared axes; there are no speed-up ratios.

The **topic-count** pair compares resolution with resolution: libtracer's row resolves the
destination address inside every timed write, and Zenoh's puts by key, resolving the key
expression inside every put. Both engines run their grid in one process, pinned to one
logical CPU, Zenoh's runtime threads included, with equal payload bytes. The bound spelling
of the same ladder (`topics-bound`) and the decomposition that set this pairing are in the
methodology below.

Above 256 topics those rows take **fewer samples**, the same for both engines: 50 000 puts
and 10 000 latency samples at 1024 topics, 12 500 puts and 2500 latency samples at 4096.
Read the p99 and tail there with that count in mind; the methodology says why.

libtracer is compiled from source at `-O3`; Zenoh is the upstream prebuilt `zenoh-c 1.10.0`
release binary that `cpp/bench/fetch_zenoh.sh` downloads, so its optimization profile is
upstream's rather than a flag this repo sets. Both are optimized builds. Which rows do equal
work, why there is no network *throughput* comparison, and which transports are absent and
why, are all below — as are the three **designated model boundaries**, which say what the
two engines are respectively buying with the costs these charts show, and the matched
`topics-bound` / `topics-addr` decomposition of topic count."""


def raw_data() -> str:
    """@brief Where the store comes from and how to read it directly."""
    return f"""\
{head("raw")}

The charts above are one view of the two persisted stores this section describes — the
selector at the head of each chart block says which one you are reading. Every push to
`main` runs the full bench
on **three independently-drawn runners**, archives all raw transcripts as a per-commit CI
artifact (`bench-results-<sha>`, on the `perf` workflow run), and records every
`(mode, size, fanout, endpoints)` point — latency, throughput and memory footprint as
**separate series** — to a build-to-build history on the machine-maintained `gh-pages` branch
([benchmark-action/github-action-benchmark](https://github.com/benchmark-action/github-action-benchmark)).
Per point the recorded values are the **best runner's whole tuple** (its p50, p99 and
throughput together, never a per-metric minimum across runners), which approximates the
code's capability rather than the machine lottery.

The store carries roughly three times as many series as this page charts — every recorded
point, including the ones no family groups. **[Open the raw per-series trend
browser ↗](https://libtracer.avatarsd.com/dev/bench/)** — one chart per series, zoomable,
with per-point commit links. It is the archive; the families above are the reading.

A second, parallel store records the same transcript set from a **fixed self-hosted
machine** (`perf-local` workflow), pinned to one logical CPU — **[the bench-local trend
browser ↗](https://libtracer.avatarsd.com/dev/bench-local/)**. Every family chart above
draws **one store at a time**, chosen by the `source` selector at the head of each chart
block (**bench-local** by default); switching redraws every chart on the page from the
other store and the choice is remembered. Both raw browsers are stock
benchmark-action pages with no selector of their own, so the deploy overlays a
three-way nav banner on the mirrored copies — each one names the other store and links
back here — rather than leaving a reader there believing the site has a single store. A family the selected store has not recorded
says so rather than drawing an empty axis. The two stores answer
different questions and are never mixed. **bench-local is the trend instrument, and the
page opens on it**: same silicon every point, and both arms of each paired point come from
the same pass. GitHub-hosted points swing by up to about 50% between consecutive commits —
bimodally, which looks like two runner machine types — so a 2× step in one row disappears
there: the 1 KiB LKV heap regression of 2026-10-01 reads 27 → 54 ns on bench-local and is
invisible on the hosted store. The hosted store therefore reads as a **portability
envelope** (best-across-three-runners per series): what the code does on whatever machine
a stranger rents. bench-local records host characteristics on every point (each point's tooltip carries the
host descriptor and, beside it, the measurement conditions the point was taken under — the
bench CPU's foreign time, CPU pressure and context switches, with a `CONTAMINATED` flag on a
sample that stayed contended; `host.txt` next to the store holds the full `lscpu` capture). A
flagged sample is not dropped from the charts: the rows that failed their own A/A check or sit
outside their own neighbours' spread (all of them when more than half do) stay off the line and
are drawn as **dashed hollow rings at their measured value**, named *suspect* in the tooltip;
gating keeps the whole-sample verdict. The bench-local trend axis has **one slot per `main`
commit**. A commit that changed no bench input (nothing under `cpp/core/` or `cpp/bench/` but Markdown)
built the same binaries as the commit before it, so it carries that commit's point forward as a
faint dot on the line, its tooltip saying *no code change, same as &lt;sha&gt;*. A commit whose
code changed and that has no point is drawn as a hollow ring on a dashed bridge, with the reason
(not measured, or its run still pending) in its tooltip, so a gap reads as missing rather than
as noise (#1890). A two-point
regression verdict is only ever read from the bench-local store or from a same-host
interleaved A/B, never from the hosted one."""


LEDGER_INTRO = """\
Every row below is a COUNT, pinned per target in `cpp/bench/ledger/*.json`: copies, syscalls and
task switches per relayed frame, RAM per peer, and idle wakeups per second. WIDE rows (the
x86 host) are measured on every pull request by `counted-ledger.yml`; a row that rises
fails it, and a row that falls fails it too until the PR re-pins it, so a pin is always the
current value. MID rows (the ESP32-C6) are static counts read from the code, with the
reading recorded beside each pin; for them the pin is the count, and a PR may not raise one
without a waiver. *Goal* is the value the peer-path spec (#2136) sets for the row (*hold*:
the spec gives no number, the row must not rise). *Moved by* names the change that last
moved the pin. *Banked on `main`* is the bench-local history: one point per merge."""


def ledger_block(history: dict | None) -> str:
    """@brief The ledger tables, generated from the pin files and the bench-local history."""
    try:
        return counted_ledger.render_markdown(counted_ledger.load_ledger(), history)
    except SystemExit as e:  # a malformed pin file fails its own CI gate, not the docs build
        return f"_(the ledger pins could not be read in this build: {e})_"


def _load_history(store: str = "dev/bench/data.js") -> dict | None:
    """@brief Load a benchmark-action store (a gh-pages `data.js`) as JSON.

    Source order: a local copy of `store` (present when a caller pre-mirrored the
    branch), else a best-effort shallow fetch of `origin/gh-pages` + `git show`.
    Returns None (a note, not a crash) when the store is unreachable — e.g. a fork
    without the branch or an offline build.

    Parameterized by path because the page now charts TWO stores: `dev/bench/data.js`
    (the GitHub-hosted series) and `dev/bench-local/data.js` (the fixed pinned host).
    They live on the same branch in the same format and differ only in which machine
    produced them, so a second loader would be a copy free to drift. The loader also reads
    the `data-archive-*.js` files beside a store (#2229), so a pruned store keeps its
    long-range history.
    """
    import store_load
    local = REPO / pathlib.Path(store)
    try:
        if local.exists():
            return store_load.load_path(local) if local.stat().st_size else None
        subprocess.run(["git", "fetch", "--depth=1", "origin", "gh-pages"],
                       capture_output=True, cwd=REPO)
        for ref in ("FETCH_HEAD", "origin/gh-pages"):
            doc = store_load.load_git(ref, store, REPO)
            if doc is not None:
                return doc
    except ValueError:
        pass
    return None


def history_sections(data: dict | None, local: dict | None = None) -> tuple[dict[str, str], str]:
    """@brief The family trend charts, split into the page's chapters.

    Every chart on this page is the same kind of object: one series-family, all
    its series as lines on shared axes, release + instrument markers, and — for
    numeric-parameter families — the sweep / heatmap / 3D views. There is
    deliberately no second chart style anywhere; a reader learns the idiom once.

    Returns (section -> raw-html block, reason-this-is-empty). The reason matters:
    three different things produce no blocks and they are NOT interchangeable —
    the store was unreachable, the store was reachable but unparseable, or the
    store was read fine and simply carries no family with two or more series yet.
    Reporting all three as "unreachable" publishes a false cause, and does it on
    a page that may be showing live charts from that same store two chapters up.

    `local` is the bench-local store (`dev/bench-local/data.js`). It is passed through
    to the renderer, which embeds BOTH payloads in every block behind the page's source
    selector. It is optional and its absence is not an error: the bench-local runner is
    ours, a fork has no such series, and the page must still build there — the selector
    just renders its second option disabled.
    """
    if not data and not local:
        return {}, ("the per-commit history store was not reachable in this build")
    try:
        blocks = render_history.html_blocks(data, local)
    except Exception as e:  # a malformed store must never break the docs build
        return {}, f"the history store could not be rendered in this build — {e}"
    return blocks, "the history store carries no chartable family for this chapter yet"


def charts_for(sections: tuple[dict[str, str], str], name: str) -> str:
    """@brief One chapter's chart block, or a note naming why it is absent."""
    blocks, reason = sections
    if name in blocks:
        return blocks[name]
    return (f"_({reason} — the [raw per-series browser]({anchor('raw')})"
            " serves the full store once published)_")


def tests_block() -> str:
    """@brief The unified test rollup: live ctest summary inline on this page,
    with the per-suite detail remaining on the Test report page."""
    try:
        import gen_test_report as tr
        if PREVIEW:
            return tr.PREVIEW_NOTE
        results = tr.run_ctest_junit(tr.BUILD, run=False)
    except Exception:
        results = []
    if not results:
        return ("_(no ctest results in this pass: `cpp/bench/gen_test_report.py` runs ctest and"
                " this rollup reads its JUnit file — see the [full test report](test-report.md))_")
    total = len(results)
    passed = sum(1 for _, s, _ in results if s == "pass")
    wall = sum(t for _, _, t in results)
    cats: dict[str, list[int]] = {}
    for name, s, _ in results:
        c = cats.setdefault(tr.category_of(name), [0, 0])
        c[0] += 1
        c[1] += 1 if s == "pass" else 0
    verdict = "✅ all green" if passed == total else f"❌ {total - passed} failing"
    rows = " · ".join(f"{k} {v[1]}/{v[0]}" for k, v in sorted(cats.items()))
    return (f"| suites | passing | wall time | verdict |\n| --- | --- | --- | --- |\n"
            f"| {total} | {passed}/{total} | {wall:.2f}s | {verdict} |\n\n"
            f"By area: {rows}. Full per-suite detail: [Test report](test-report.md).")


def zenoh_compare_block(local: dict | None = None) -> str:
    """Run both grids and render the absolute-value comparison charts.

    `local` is the bench-local store: the sweeps it banks gain a history picker over it
    (#1771). Its absence only drops the picker.

    Two absences are treated differently on purpose:

    - **Zenoh missing** is soft. `docs.yml` builds `bench_zenoh` best-effort and says so
      in its own comment: a failed vendor must never break a deploy. The chapter degrades
      to a note and libtracer's own numbers stand.
    - **libtracer's own rows missing** is hard under `LIBTRACER_DOCS_STRICT`. That means
      the sweep did not run at all, and the surrounding prose describes charts that are
      not there. CI always creates the TSV file (`|| true` in the workflow), so an EMPTY
      file is the shape this failure actually takes — checking that the path exists is
      not enough to catch it, which is why the check is on the parsed rows.
    """
    if PREVIEW:
        return ("_(not run on PR previews: main, nightly and tags run the comparison sweep,"
                " and perf-local measures on bench-local every night)_")
    tsv = os.environ.get("LIBTRACER_COMPARE_TSV")
    combined = ""
    if tsv and pathlib.Path(tsv).exists():
        combined = pathlib.Path(tsv).read_text()  # CI runs the sweep once, in docs.yml
    if not combined.strip() and BENCH.exists():
        combined = run([str(BENCH), "grid"])
        if BENCH_ZENOH.exists():
            combined += "\n" + run([str(BENCH_ZENOH), "grid"])
    rows = render_compare.parse(combined)
    if not any(r["sys"] == "libtracer" for r in rows):
        return _missing("bench_libtracer (comparison sweep produced no rows)",
                        "cmake --build cpp/bench/build --target bench_libtracer")
    if not render_compare.has_zenoh(rows):
        return ("_(Zenoh not vendored in this build, so the comparison charts are omitted."
                " Run [`cpp/bench/fetch_zenoh.sh`](https://github.com/avatarsd-llc/libtracer/tree/main/cpp/bench)"
                " before the bench build to generate them; the libtracer numbers above still apply.)_")
    return render_compare.html_block(rows, provenance(), render_compare.history(local))


def provenance() -> str:
    """A one-line CI-generated stamp: date, commit, run, runner.

    In GitHub Actions the GITHUB_* / RUNNER_OS env vars pin exactly which deploy
    produced these numbers (so the figures are auditable per deploy, not a stale
    hand-edit). Off CI it degrades to a plain local-build note.
    """
    date = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    if os.environ.get("GITHUB_ACTIONS") != "true":
        return f"_Generated from a local build on {date} (not a CI deploy)._"
    sha = os.environ.get("GITHUB_SHA", "")
    server = os.environ.get("GITHUB_SERVER_URL", "https://github.com")
    repo = os.environ.get("GITHUB_REPOSITORY", "")
    run_id = os.environ.get("GITHUB_RUN_ID", "")
    runner = os.environ.get("RUNNER_OS", "")
    commit = f"[`{sha[:7]}`]({server}/{repo}/commit/{sha})" if sha and repo else "unknown commit"
    run = f"[run {run_id}]({server}/{repo}/actions/runs/{run_id})" if run_id and repo else "CI run"
    runner_note = f" · runner `{runner}`" if runner else ""
    return f"**🤖 CI-generated** on {date} · commit {commit} · {run}{runner_note}."


# ---------------------------------------------------------------------------
# methodology prose (docs/methodology.md, spliced in — not a page of its own)
# ---------------------------------------------------------------------------
METHODOLOGY = REPO / "docs" / "methodology.md"


def _methodology() -> dict[str, str]:
    """@brief Parse `docs/methodology.md` into {heading text: body}, both `##` and `###`.

    The methodology used to be a SEPARATE page, and the split had a cost the two
    pages could not see: they described the same six measurement surfaces in the
    same order, one saying what a surface measures and the other showing what it
    measured, so a reader had to hold two tabs open to read one number. Worse, the
    duplication drifted — a caveat updated on one page stayed stale on the other.

    Merging them by CONCATENATION would have kept that structure and just removed a
    click. Instead each surface's methodology is spliced next to its own results
    below, which is the same principle the chart sectioning already follows: the
    explanation sits with the thing it explains.

    The prose stays in its own Markdown file rather than moving into this
    generator's f-string, so it is still editable by anyone who can write Markdown
    and still reviewable as a diff. `docs/conf.py` drops it from `include_patterns`
    so it renders once, here, instead of twice.

    Heading levels are spliced UNCHANGED: the file's `###` subsections land under
    this page's `##` chapters, which is exactly one level down and satisfies
    `check_heading_depth`.
    """
    out: dict[str, str] = {}
    if not METHODOLOGY.exists():
        return out
    lines = METHODOLOGY.read_text().splitlines()
    cur: str | None = None
    lvl = 0
    buf: list[str] = []
    fenced = False
    for ln in lines:
        if ln.startswith("```"):
            fenced = not fenced
        if not fenced and ln.startswith("#"):
            n = len(ln) - len(ln.lstrip("#"))
            if n in (2, 3) and ln[n:n + 1] == " ":
                if cur is not None:
                    out[cur] = "\n".join(buf).strip()
                cur, lvl, buf = ln[n:].strip(), n, []
                continue
            if n == 1:  # the file's own title; the merged page supplies its own
                if cur is not None:
                    out[cur] = "\n".join(buf).strip()
                cur, buf = None, []
                continue
        if cur is not None:
            buf.append(ln)
    if cur is not None:
        out[cur] = "\n".join(buf).strip()
    return out


def mprose(sections: dict[str, str], heading: str, *, keep_heading: bool = False) -> str:
    """@brief One methodology section by heading, or a hard failure.

    Missing is an ERROR, never an empty string. A renamed heading would otherwise
    delete a paragraph from the published page silently, which is the same failure
    mode as a chart family that matches nothing — the page still builds and simply
    says less than it did. Fail the docs build instead.
    """
    if not sections:
        return ""  # file absent entirely (partial checkout) — degrade, do not crash
    if heading not in sections:
        raise SystemExit(
            f"gen_results_page: docs/methodology.md has no section {heading!r}.\n"
            f"  available: {sorted(sections)}\n"
            "  (renaming a methodology heading must be mirrored here — the splice is by name)")
    body = sections[heading]
    # `keep_heading` emits a CONSTANT subheading, never the source heading: the source
    # headings carry methodology's own chapter numbers ("2 · In-process latency"), which
    # collide with this page's numbering the moment they are spliced under it, and they
    # restate the chapter title they now sit beneath. One consistent line instead.
    return f"### How this surface is measured\n\n{body}" if keep_heading else body


def check_heading_depth(page: str) -> None:
    """@brief Fail the build on a heading hierarchy that skips a level.

    This is what shipped to the live page: a `##` section whose subsections
    were emitted at `####`, so the reader saw chapters belonging to nothing.
    It went unnoticed because each block owns its own heading level and no
    single file sees the assembled sequence — which is exactly why the
    assembled page is where the rule is enforced.

    Descending back up a level is legal and not flagged; only a downward jump
    of more than one is structurally wrong.

    Depth also has a hard ceiling here: `docs/conf.py` sets
    `myst_heading_anchors = 3`, so an `h4` gets **no anchor** and cannot be
    deep-linked. Nothing that a reader is meant to link to may sit below `###`;
    the tables under "Full history" are the only permitted `h4`, being an
    index rather than a destination.

    Fenced code blocks are skipped so a `#` comment inside one is never read as
    a heading.
    """
    depths: list[tuple[int, str]] = []
    fenced = False
    for line in page.splitlines():
        if line.startswith("```") or line.startswith(":::"):
            fenced = not fenced
            continue
        if fenced or not line.startswith("#"):
            continue
        level = len(line) - len(line.lstrip("#"))
        if level and line[level:level + 1] == " ":
            depths.append((level, line.strip()))
    prev = 0
    for level, text in depths:
        if prev and level > prev + 1:
            raise SystemExit(f"heading depth skips a level ({prev} -> {level}): {text}")
        prev = level


def main() -> int:
    check_registry()
    summary, passed = timed("cross-core driver", cross_core_block)
    M = _methodology()
    history = _load_history()
    history_local = _load_history("dev/bench-local/data.js")
    charts = timed("history charts", history_sections, history, history_local)
    assets = render_history.assets_block()
    page = f"""\
# Performance & Conformance

```{{note}}
This page is **auto-generated** from the live test + benchmark harnesses on each docs
build (`cpp/bench/gen_results_page.py`, ADR-0032) — the published response surface, not a
hand-edited snapshot. All rates and latencies are **absolute measured values**,
representative of the CI runner. Each chapter opens with the method for its own surface;
the cross-cutting rules are {ch("metrics")}–{ch("noise")}, and {ch("surfaces")} says what
every harness in `cpp/bench/` drives and reports.

{provenance()}
```

{how_to_read()}

{head("metrics")}

{mprose(M, "The metric taxonomy")}

{head("gates")}

{mprose(M, "What actually stops a regression")}

### Recent steps on bench-local

{step_detect.page_block(history_local)}

{head("ledger")}

{LEDGER_INTRO}

{timed("ledger", ledger_block, history_local)}

{charts_for(charts, "ledger")}

{head("noise")}

{mprose(M, "Reading the numbers (noise & variance)")}

{head("surfaces")}

{mprose(M, "The measurement surfaces")}

Every harness in [`cpp/bench/`](https://github.com/avatarsd-llc/libtracer/tree/main/cpp/bench),
including the ones whose results are not charted here — each one drives something specific
and reports it in its own units:

{instruments_table()}

{unpublished_note()}

{head("conformance")}

{mprose(M, "1 · Cross-core conformance (correctness, not speed)", keep_heading=True)}

Live driver summary:

{summary}

{head("dispatch")}

{mprose(M, "2 · In-process latency & throughput (the dispatch thesis)", keep_heading=True)}

{instruments_table("dispatch")}

{charts_for(charts, "dispatch")}

{head("routing")}

{mprose(M, "3b · Routing & delivery (the network plane, per frame)", keep_heading=True)}

{instruments_table("routing")}

{charts_for(charts, "routing")}

{ROUTING_NOTES}

{head("memory")}

{mprose(M, "3 · Memory footprint (allocations counted, not sampled)", keep_heading=True)}

{instruments_table("memory")}

Eight armed windows feed the store, each counted around exactly one operation:

{timed("probes", probes_table)}

Every probe reports two independent quantities and **both ratchet**: `bytes=`, the live
usable-size balance, and `allocs=`, the number of heap blocks. They ratchet on different
terms because they are different kinds of number — bytes carry a 2 % tolerance since an
allocator size-class flip is not a regression, block counts carry none.

{charts_for(charts, "memory")}

```{{note}}
**Allocation churn is not resident footprint, and this page charts both — separately.**
Resident bytes are what a live object *holds*; the heap-footprint series are the transient
churn of one operation; the timed rows are what it costs to get a block and give it back.
Neither number bounds the other: a release can take per-frame allocations to zero and move
resident bytes almost not at all. Churn also costs more on the target than these host
figures show — glibc's tcache serves a hot same-size malloc/free in tens of nanoseconds,
an MCU allocator in hundreds — so a host reading of churn is a *lower* bound.
```

{compare_intro()}

{mprose(M, "4 · libtracer vs Zenoh (absolute, best of 3 rounds, same runner)")}

### Designated model boundaries

{mprose(M, "Designated model boundaries")}

### Fairness in the comparison

{mprose(M, "Fairness in the Zenoh comparison")}

{timed("zenoh compare", zenoh_compare_block, history_local)}

{head("codec")}

{mprose(M, "5 · Cross-core codec (like-for-like across implementations)", keep_heading=True)}

{instruments_table("codec")}

{timed("codec block", codec_block)}

{head("tests")}

{timed("tests block", tests_block)}

{head("repro")}

{mprose(M, "Reproducing locally")}

{raw_data()}

### Provenance & auditability

{mprose(M, "Provenance & auditability")}

{assets}
"""
    check_heading_depth(page)
    OUT.write_text(page)
    print(f"wrote {OUT} ({'conformance PASS' if passed else 'conformance check ran'})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
