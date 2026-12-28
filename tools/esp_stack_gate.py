#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Static stack gate for the esp32c6 WebSocket client's receive path (#2871).

The application sizes a task's stack once, on NARROW targets, and the outgoing WebSocket
client delivers every message in-call on the task that drives it (the node's wait module, or
the client's own thread without one): the router, the terminus, the
graph write, its fan-out and the replies they send all run on it. Growth on that path that
nothing gates turns a library upgrade into a stack overflow on the device with no build-time
signal; from v0.21.0 to 51ef6574e it grew by about 1 KiB before anyone noticed (#2871).

This reads the GCC `-fcallgraph-info=su` files (`*.ci`: each function's frame, its
static/dynamic qualifier and its call edges) that esp-idf.yml's transport-footprint job writes
for its image, which links the client and attaches it to a router. From the client's wait
callback, `ws_client_transport_t::on_conn`, it takes the worst static path, frame by frame, on
the client's one delivery arm:

* **owning** (the client always delivers ropes): the rope receiver thunk and the worst of its
  two tiers, which is `on_frame_rope_impl` for a rope of several links;
* **one-piece owning**: the same receiver with the rope tier left out, which is the path every
  single-piece frame takes (#2342). The receiver thunk hands a one-link rope to
  `on_frame_impl` itself, so this row is the borrowed path's frames below the thunk: the cut
  and the anchors fail the row if a frame of the rope tier comes back between them.

The row is compared with its pin in STACK_PINS, the way tools/esp_size_gate.py
compares the per-transport flash rows: on esp32c6, built by PINNED_TOOLCHAIN (shared with that
gate, since both read the same pinned-digest image). A row over its pin fails; a row under it
passes and says to re-pin down. Raising a pin needs a maintainer ruling. Every in-call path
is pinned, branch writes included (#2879): their decode draws from the graph's table source,
not a stack array, so no path is left out of a row.

A row fails, whatever its total, when the walk did not reach the arm's anchor frames
(ANCHORS: a renamed function or a lost edge must not shrink the path into a pass), or when a
frame on the path is dynamic and unbounded (an `alloca` or a VLA: its depth is not static).

What the path counts, and what it leaves out, is fixed here so the number means one thing:

* Indirect calls are resolved where the library makes them on this task (INDIRECT_EDGES): the
  receiver slot into the router's thunk for the arm, the graph's write hooks into the router's
  remote-delivery and await-fired thunks, and the router's sends into each link's `send`.
* Only real call sites resolve (#2877). GCC labels each indirect call in the `.ci` with its
  source location; a caller resolves an edge only when one of its indirect calls sits on a
  source line that makes that edge's call (the edge's `site`, e.g. `->fire(` for a fired
  await). A frame whose indirect calls are an allocator's `try_alloc`, a link's
  `peer_name` or an application handler charges no hook's frames. A call site whose source
  cannot be read fails the run, so a moved checkout cannot shrink a row into a pass.
* Every other indirect call is left out: an application handler or a subscriber's `on_write`
  is the application's frame, not the library's.
* The platform's frames (newlib, FreeRTOS, lwIP, the heap, locks, logging, assert) are left out
  (PLATFORM_CUTS, matched on the function's name without its parameters): their depth is
  IDF's and does not move with a library change.
* A call back into a function already on the path is cut there and named in the report. The
  walk memoizes each function's worst path below it, so a function first reached under a cut
  keeps that answer when it is reached again elsewhere: it can leave out a path through an
  ancestor. On this graph that only drops a recursion, which no finite stack holds anyway.
* Every indirect edge must resolve at least one caller and one target, or the run fails: a
  renamed hook must not shrink the path into a pass. The report lists what each resolved.

Exit 0 = every pinned row within its pin (or reported only, off esp32c6), 1 = broken input,
a row over its pin, a missing anchor, an unbounded dynamic frame, or an esp32c6 build by
another compiler. Stdlib only.
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from esp_size_gate import PINNED_TARGET, PINNED_TOOLCHAIN  # noqa: E402  (one toolchain pin)

# The worst static path in bytes, per pinned row, measured on transport_footprint @ esp32c6
# with PINNED_TOOLCHAIN in the image esp-idf.yml pins by digest (#2830). A raise needs a
# maintainer ruling; a cut re-pins down.
STACK_PINS = {
    # The borrowed row's notes, kept for the write and reply path the owning row still measures
    # (that row is gone: the core WebSocket client always delivers ropes, #2816):
    # #2871: 6,048 B at 9964668f0, cut by 832 B. The arena tier no longer copies selector names
    # into a 512 B buffer, the reply table carries 4 stack entries, not 16, and the framing's
    # body/data/hand_up frames merge into the ingress's. (On the receive and terminus path
    # alone, before the graph's hooks were resolved: 4,080 B at v0.21.0, 5,232 B at
    # 9964668f0, 4,496 B here.)
    # #2879: the row widens to branch writes, which no longer carry a 4 KiB stack
    # array. Between write_impl and fan_out the worst path is now write_branch (384) and
    # fan_out_slice (80) instead of handler_write_deliver, deliver_vertex and bubble_up (288),
    # so the pin moves to 5,392 B; no frame that was pinned before grew. The path through a
    # branch write fell from 9,536 B to 5,392 B. Then cut by 96 B: the decode is scoped and
    # parse_branch_node kept out of line, so write_branch's frame is 288 B, not 384 B.
    # #3060: +80 B. One 4-byte word, the registration generation, is carried down the write
    # path and rounds four frames up by 16 B each: dispatch_edge_target (80 -> 96 B),
    # store_value's rope overload (96 -> 112 B), handler_write_rope, and handler_write net of
    # the write context, whose 32 B moved from handler_write (80 -> 64 B) into
    # handler_write_rope (144 -> 208 B). The last 16 B is one more saved register in
    # handler_write_rope. Measured in the pinned IDF image (transport_footprint, esp32c6).
    # #1932: +16 B in op_resolver_t::resolve's arena instantiation (880 -> 896 B): the 12-byte
    # identity VALUE an append's RESULT carries, plus field_path_t +4 B on ILP32 (its entry
    # generation). The selector now decodes into the caller's field_path_t, which removed a
    # whole copy and returned 48 B of that frame's growth. Measured in the pinned IDF image
    # (transport_footprint, esp32c6).
    # #2152: the reply path runs on the application's task into core's WebSocket server:
    # send_delivery 224, send_record 320, send_one 176, write_frame 256, write_all_iov 112.
    # Measured in the pinned IDF image (transport_footprint, esp32c6) on main after #3184
    # (own ESP-IDF WebSocket server). Trim: #3170.
    # #2152 with #2857: +16 B in send_record (304 -> 320 B). The WebSocket client no longer
    # keeps an atomic<bool> link flag, so too few loads remain in transport_ws.cpp for GCC to
    # keep std::atomic<bool>::load out of line, and send_record inlines it. No source change.
    # #3199: -16 B in send_record (320 -> 304 B), the #2857 step undone: the server's new
    # atomic<bool> loads (a closing pending session's messages are checked against its
    # condemned flag) bring GCC back to std::atomic<bool>::load out of line. No source change
    # in send_record. Measured in the pinned IDF image (transport_footprint, esp32c6).
    # The owning row:
    # #2871: 6,864 B at 9964668f0, cut by 352 B by the same reply table and framing merges; the
    # multi-link terminus (rope tier) keeps its name copy. (Receive and terminus path alone:
    # 5,776 B at v0.21.0, 6,048 B at 9964668f0, 5,792 B here.)
    # #2879: the same widening, +176 B by the same two frames; the path through a
    # branch write fell from 10,832 B to 6,688 B, then 6,592 B by the same 96 B cut.
    # #2872: +32 B in resolve_terminus_rope (576 -> 608 B), the walk tables'
    # receiver source: 16 B for inbound_ref_t::walk (24 -> 28 B on rv32, a 16 B frame step)
    # and 16 B for rx_for evaluated before the resolve call.
    # #3070: +16 B in on_frame_rope_impl (608 -> 624 B), the mount descent carries the resolved
    # session to the egress. Measured in the pinned IDF image (transport_footprint, esp32c6).
    # #3060: +80 B, the same five frames as the borrowed row.
    # #1932: +48 B in op_resolver_t::resolve's view instantiation (2,032 -> 2,080 B), for the
    # same two causes as the borrowed row: the 12-byte identity VALUE and field_path_t +4 B on
    # ILP32.
    # #2152: the reply path runs on the application's task into core's WebSocket server,
    # through the same frames as the borrowed row. Measured in the pinned IDF image
    # (transport_footprint, esp32c6). Trim: #3170.
    # #2152 with #2857: +16 B in send_record, as the borrowed row.
    # #3199: -16 B in send_record (320 -> 304 B), as the borrowed row.
    # #2816: +192 B. The root is the core WS client's wait callback, ws_client_transport_t::on_conn
    # (48 B), replacing the IDF client's receive task, recv_loop (224 B); frame ingress's read()
    # (384 B, its 256 B throwaway scratch for a refused body) replaces the IDF client's
    # single-buffer read, and advance is 240 B (256 B before). The path from deliver_rope down
    # is unchanged. Measured in the pinned IDF image (transport_footprint, esp32c6).
    # #2342: +16 B, the rope receiver thunk in add_child (80 -> 96 B). It now hands a one-link
    # host rope to on_frame_impl itself, which takes on_frame_rope_impl (640 B) off the
    # single-piece path: that path fell by 624 B (one-piece owning row below), and this worst
    # case, a rope of several links, pays only the thunk's 16 B. Raised by maintainer ruling
    # (2026-12-25, #2342). Measured in the pinned IDF image (transport_footprint, esp32c6).
    # #3353: +32 B, slot_server_t::send_one alone (176 -> 208 B): the direct write takes the
    # send's frame builder (by value, dead with the policy off). The disassembly of both builds
    # (esp-idf run 52125319594, image build objdump_symbols) shows the inlining unchanged,
    # egress_t::send and the direct lambda folded into send_one on main as on #3353, and two
    # more callee-saved registers (s10, s11) plus one 2-word slot, likely the function_ref
    # builder kept live across the inlined call; 16 B frame alignment makes it +32. Raised by
    # maintainer decision (2026-12-26, #3353).
    # #3428 handle generation (two-word handle; get() outlined at -Os): +32 B. A vertex handle
    # is two words, so frames that hold or pass one carry 4 B more on rv32, and
    # vertex_handle_t::get() is its own 16 B frame at -Os (esp-idf run 52203054049). Raised by
    # maintainer ruling 424 (2026-12-28, #3428).
    "owning": 7728,
    # The owning row with the rope tier left out: the path a single-piece frame takes.
    # #2342: 6,400 B. The rope receiver thunk hands a one-link host rope to on_frame_impl, so
    # on_frame_rope_impl's frame (640 B) is no longer beneath it. The same path on the base
    # ran through on_frame_rope_impl: 7,024 B, so a single-piece frame needs 624 B less. The
    # thunk grows 80 -> 96 B; the borrowed thunk is 64 B, so this row is the borrowed path plus
    # 32 B. Measured in the pinned IDF image (transport_footprint, esp32c6).
    # #3353: +32 B, the same send_one frame as the owning row (176 -> 208 B). Raised by
    # maintainer decision (2026-12-26, #3353).
    # #3428 handle generation (two-word handle; get() outlined at -Os): +32 B, as the owning row.
    # Raised by maintainer ruling 424 (2026-12-28, #3428).
    "one-piece owning": 6464,
}

ROOT = r"^tr::net::ws_client_transport_t::on_conn\("
# Thunks the router installs per link (fwd_router_t::attach_link): one of the two per arm.
SPAN_THUNK = r"(attach_link|add_child)\(.*lambda\(void\*, std::span"
ROPE_THUNK = r"(attach_link|add_child)\(.*lambda\(void\*, tr::view::rope_t"
# (callers, site, targets): an indirect call made by a caller matching the first, on a source
# line matching the second, is resolved to every function matching the third. The caller
# pattern scopes an edge to the code that installs its hook; the site keeps only the call
# sites that make the hook's call, so each resolved caller is a real edge of the build.
# GCC labels a call with the line its callee expression starts on, so KEEP EACH OF THESE CALLS
# ON ONE LINE: callee and `(` together. A reformat that splits them drops the caller, and
# EDGE_CALLERS below then fails the run until the call is joined again or the set re-pinned.
INDIRECT_EDGES = (
    # The receive side's sink call (`receiver_slot_t`), into the router's receiver thunks.
    ("receiver thunk",
     r"^([^(]* )?tr::net::(ws_client_transport_t::|receiver_slot|frame_ingress|ws_framing)",
     r"\b(span|rope)_fn\(", f"{SPAN_THUNK}|{ROPE_THUNK}"),
    # The graph's write hooks the router installs. A remote edge's delivery is made only by
    # `dispatch_edge_remote` (kept out of line), into the router's remote-delivery lambda.
    ("remote delivery", r"^([^(]* )?tr::graph::graph_t::dispatch_edge_remote\(",
     r"\bsink\.fn\(",
     r"^tr::net::fwd_router_t::fwd_router_t\(.*lambda\(void\*, tr::graph::remote_delivery_t"),
    # A fired await is woken by `vertex_t::wake_waiters` (`fired->fire(...)`), wherever the
    # graph inlines it.
    ("await fired", r"^([^(]* )?tr::graph::", r"->fire\(",
     r"^tr::net::fwd_router_t::await_fired_thunk\("),
    # The router's sends into each link's own (a reply or a refusal, a remote delivery, an
    # await's answer, a forward hop). A file-local caller is matched with its TU, so another
    # file's helpers do not count.
    ("router sends", r"^([^(]* )?tr::net::fwd_router_t::"
     r"|^fwd_router\.cpp:([^(]* )?tr::net::\(anonymous namespace\)::",
     r"(\.|->)send(_to|_on)?\(",
     r"^tr::net::(ws_client_transport_t|ws_server_transport_t|can_transport_t)::send(_on)?\("),
    # The CAN transport's frames into its raw link, the TWAI link this image links.
    ("CAN raw link", r"^tr::net::can_transport_t::", r"->write_raw\(",
     r"^tr::net::twai_link_t::write_raw\("),
)
PLATFORM_CUTS = (r"__assert_func|esp_log|^abort$|heap_caps|malloc|calloc|realloc|pvPortMalloc"
                 r"|xQueue|xTask|vPort|lock_acquire|_lock_|pthread_|gettimeofday"
                 r"|esp_system_abort|connect_once|printf|__cxa|operator new|std::__throw"
                 r"|^lwip_|^netconn_|^tcpip_|^sys_|^[a-z_]+_socket$|^esp_|^rtc_|^getrandom$")
# The callers each edge resolves on transport_footprint @ esp32c6 (names without parameters),
# compared like STACK_PINS: a caller gained or lost in either direction fails the run until it
# is re-pinned here, so a reformatted call site or a new hook call can never move a row
# silently (#2877).
EDGE_CALLERS = {
    "receiver thunk": (
        "tr::net::receiver_slot_t<>::deliver_rope",
        "tr::net::receiver_slot_t<tr::net::peer_handle_t>::deliver_rope",
    ),
    "remote delivery": ("tr::graph::graph_t::dispatch_edge_remote",),
    "await fired": ("tr::graph::vertex_t::wake_waiters",),
    "router sends": (
        "fwd_router.cpp:tr::net::(anonymous namespace)::reply_to_asker",
        "tr::net::fwd_router_t::answer_await",
        "tr::net::fwd_router_t::deliver_remote",
        "tr::net::fwd_router_t::route_fwd_forward<tr::wire::grammar::rope_cursor_t>",
        "tr::net::fwd_router_t::route_fwd_forward<tr::wire::grammar::span_cursor_t>",
        "void tr::net::fwd_router_t::route_fwd_forward<tr::wire::grammar::rope_cursor_t>",
        "void tr::net::fwd_router_t::route_fwd_forward<tr::wire::grammar::span_cursor_t>",
    ),
    "CAN raw link": ("tr::net::can_transport_t::emit_windows",),
}
# Each arm leaves out the borrowed receiver and its thunk, which the client never calls; the
# one-piece arm leaves out the rope tier too.
ARM_CUTS = {
    "owning": rf"deliver_borrowed|{SPAN_THUNK}",
    "one-piece owning": (rf"deliver_borrowed|{SPAN_THUNK}"
                         r"|^tr::net::fwd_router_t::on_frame_rope_impl\("),
}
# Frames the walk must reach on each arm, or the row fails.
ANCHORS = {
    "owning": (ROPE_THUNK, r"^tr::net::fwd_router_t::on_frame_rope_impl\(",
               r"^tr::net::fwd_router_t::resolve_terminus",
               r"^tr::graph::op_resolver_t::resolve\("),
    "one-piece owning": (ROPE_THUNK, r"^tr::net::fwd_router_t::on_frame_impl\(",
                          r"^tr::net::fwd_router_t::resolve_terminus\(",
                          r"^tr::graph::op_resolver_t::resolve\("),
}

NODE_RE = re.compile(r'node: \{ title: "([^"]+)" label: "([^"]*)"')
EDGE_RE = re.compile(r'edge: \{ sourcename: "([^"]+)" targetname: "([^"]+)"(?: label: "([^"]*)")?')
FRAME_RE = re.compile(r"\\n(\d+) bytes \(([a-z,]+)\)")
INDIRECT = "__indirect_call"
SITE = INDIRECT + "@"  # one node per indirect call site: SITE + its `file:line:col`


def _norm(title: str) -> str:
    """A node's symbol: GCC prefixes a TU-local or inline one with its source file's path.

    The path is dropped, so an inline function emitted in several TUs is one node, except for
    an anonymous-namespace symbol: that one is TU-local by definition and keeps its file's
    base name (`fwd_router.cpp:_ZN...`, demangled as `fwd_router.cpp:tr::net::(anonymous
    namespace)::...`), so an edge can name the TU it means.
    """
    m = re.match(r"^(?:[^:]*/)?([^:/]*\.(?:c|cc|cpp|cxx|s|S)):", title)
    if not m:
        return title
    rest = title[m.end():]
    return f"{m.group(1)}:{rest}" if "_GLOBAL__N_" in rest else rest


def _base(name: str) -> str:
    """A demangled name without its parameter list (the text from its first `(`)."""
    return re.split(r"\((?!anonymous namespace\))", name, maxsplit=1)[0]


def load(ci_texts: list[str]) -> tuple[dict[str, tuple[int, str]], dict[str, set[str]]]:
    """Merge `.ci` files into ({symbol: (frame bytes, qualifier)}, {symbol: callees}).

    An inline function emitted in several TUs keeps its largest frame. An indirect call is
    the callee `SITE + file:line:col`, the call's source location as GCC labels it.
    """
    frames: dict[str, tuple[int, str]] = {}
    edges: dict[str, set[str]] = {}
    for txt in ci_texts:
        for title, label in NODE_RE.findall(txt):
            m = FRAME_RE.search(label)
            if m:
                sym = _norm(title)
                got = (int(m.group(1)), m.group(2))
                if got[0] >= frames.get(sym, (-1, ""))[0]:
                    frames[sym] = got
        for src, dst, label in EDGE_RE.findall(txt):
            edges.setdefault(_norm(src), set()).add(SITE + label if dst == INDIRECT else _norm(dst))
    return frames, edges


def demangle(symbols: list[str], cxxfilt: str) -> dict[str, str]:
    """Demangled names, in one c++filt run."""
    out = subprocess.run([cxxfilt], input="\n".join(symbols), capture_output=True, text=True,
                         check=True).stdout.split("\n")
    return dict(zip(symbols, out))


REPO = pathlib.Path(__file__).resolve().parent.parent


def source_line(site: str) -> str | None:
    """The source line an indirect call site (`file:line:col`) sits on; None if unreadable.

    The path is the compiler's, which a cached object may carry from another build directory
    (ccache keys container builds without it). This checkout's copy is read first, as the
    path's longest tail (two components or more) under it, so a stale file another job left at
    the compiler's path is never read; the compiler's path only for a file outside the
    checkout (the IDF's own headers).
    """
    path, _, _col = site.rpartition(":")
    path, _, line = path.rpartition(":")
    parts = pathlib.PurePath(path).parts
    tails = [REPO.joinpath(*parts[i:]) for i in range(1, len(parts) - 1)]
    for p in tails + [pathlib.Path(path)]:
        if p.is_file():
            try:
                n = int(line)
                return p.read_text(errors="replace").splitlines()[n - 1] if n >= 1 else None
            except (OSError, ValueError, IndexError):
                return None
    return None


def worst_path(frames: dict[str, tuple[int, str]], edges: dict[str, set[str]],
               names: dict[str, str], arm: str, read_site=source_line) -> dict:
    """The worst static path from ROOT for @p arm; @p read_site maps a call site to its line.

    @return {"total", "path": [(bytes, qualifier, name)], "missing": [anchor regex],
             "unbounded": [name], "recursion": [(caller, callee)]}.
    """
    name = lambda s: names.get(s, s)  # noqa: E731
    edges = {k: set(v) for k, v in edges.items()}
    syms = sorted(set(frames) | set(edges))
    resolved = []
    lines: dict[str, str | None] = {}
    for label, callers, site, targets in INDIRECT_EDGES:
        dsts = {s for s in syms if s in frames and re.search(targets, name(s))}
        srcs = []
        for s in syms:
            calls = [c[len(SITE):] for c in edges.get(s, ()) if c.startswith(SITE)]
            if not calls or not re.search(callers, name(s)):
                continue
            for c in calls:
                if c not in lines:
                    lines[c] = read_site(c)
                if lines[c] is None:
                    raise KeyError(f"cannot read the source of {name(s)[:80]}'s indirect "
                                   f"call at {c}")
            if any(re.search(site, lines[c]) for c in calls):
                srcs.append(s)
        # Fail closed: an edge that resolves nothing would shrink every row into a pass.
        if not dsts or not srcs:
            raise KeyError(f"indirect edge {label!r} resolved {len(srcs)} caller(s) and "
                           f"{len(dsts)} target(s); both must be found")
        for s in srcs:
            edges[s] |= dsts
        resolved.append((label, sorted(name(c) for c in srcs), sorted(name(d) for d in dsts)))
    platform = re.compile(PLATFORM_CUTS)
    cut = re.compile(ARM_CUTS[arm])
    roots = [s for s in syms if s in frames and re.search(ROOT, name(s))]
    if len(roots) != 1:
        raise KeyError(f"expected one {ROOT!r} in the call graph, found {len(roots)}")
    memo: dict[str, tuple[int, list[str]]] = {}
    on_stack: list[str] = []
    cycles: set[tuple[str, str]] = set()
    sys.setrecursionlimit(max(10000, sys.getrecursionlimit()))

    def best(s: str) -> tuple[int, list[str]]:
        if s in memo:
            return memo[s]
        on_stack.append(s)
        below: tuple[int, list[str]] = (0, [])
        for d in edges.get(s, ()):
            if d in on_stack:
                cycles.add((s, d))
                continue
            if platform.search(_base(name(d))) or cut.search(name(d)):
                continue
            r = best(d)
            if r[0] > below[0]:
                below = r
        on_stack.pop()
        memo[s] = (frames.get(s, (0, ""))[0] + below[0], [s] + below[1])
        return memo[s]

    total, path = best(roots[0])
    on_path = set(path)
    return {
        "total": total,
        "path": [(*frames.get(s, (0, "none")), name(s)) for s in path],
        "missing": [a for a in ANCHORS[arm] if not any(re.search(a, name(s)) for s in path)],
        "unbounded": [name(s) for s in path if frames.get(s, (0, ""))[1] == "dynamic"],
        "recursion": sorted((name(a), name(b)) for a, b in cycles if a in on_path),
        "edges": resolved,
        "callers": caller_drift(resolved),
    }


def caller_drift(resolved: list[tuple[str, list[str], list[str]]]) -> list[str]:
    """What each edge resolved that EDGE_CALLERS does not pin, and what it pins that it did not."""
    out = []
    for label, srcs, _dsts in resolved:
        got, pinned = {_base(s) for s in srcs}, set(EDGE_CALLERS[label])
        out += [f"{label} gained {c[:90]}" for c in sorted(got - pinned)]
        out += [f"{label} lost {c[:90]}" for c in sorted(pinned - got)]
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--build", required=True, help="the image's build dir (searched for *.ci)")
    ap.add_argument("--toolchain", required=True, help="the compiler's --version first line")
    ap.add_argument("--target", required=True)
    ap.add_argument("--cxxfilt", default="c++filt")
    ap.add_argument("--out-json")
    args = ap.parse_args(argv)

    texts = [p.read_text(errors="replace") for p in pathlib.Path(args.build).rglob("*.ci")]
    if not texts:
        print(f"::error::no -fcallgraph-info=su output (*.ci) under {args.build}")
        return 1
    try:
        frames, edges = load(texts)
        names = demangle(sorted(set(frames) | set(edges)), args.cxxfilt)
        rows = {arm: worst_path(frames, edges, names, arm) for arm in STACK_PINS}
    except (KeyError, OSError, subprocess.CalledProcessError) as e:
        print(f"::error::esp32c6 WS client rx stack gate could not read the call graph: {e}")
        return 1

    compared = args.target == PINNED_TARGET
    toolchain_ok = args.toolchain == PINNED_TOOLCHAIN
    lines = ["## WebSocket client rx path, worst static stack (#2871)", "",
             f"| Row | Stack | {PINNED_TARGET} pin | Verdict |", "|---|---:|---:|---|"]
    failed = []
    for row, r in rows.items():
        pin = STACK_PINS[row]
        broken = ([f"missing anchor {a}" for a in r["missing"]]
                  + [f"unbounded dynamic frame in {n[:80]}" for n in r["unbounded"]])
        if broken:
            verdict = "FAIL (" + "; ".join(broken) + ")"
            failed.append(f"{row}: " + "; ".join(broken))
        elif not compared:
            verdict = f"REPORTED (pins hold for {PINNED_TARGET} only)"
        elif not toolchain_ok:
            verdict = "FAIL (not the pinned toolchain)"
            failed.append(f"{row}: not the pinned toolchain")
        elif r["callers"]:
            verdict = "FAIL (indirect-edge callers changed: re-pin callers)"
            failed.append(f"{row}: indirect-edge callers changed, re-pin EDGE_CALLERS: "
                          + "; ".join(r["callers"]))
        elif r["total"] > pin:
            verdict = "FAIL (over its pin: a raise needs a maintainer ruling)"
            failed.append(f"{row}: {r['total']:,} B > pin {pin:,} B")
        else:
            under = pin - r["total"]
            verdict = "PASS" if under == 0 else f"PASS ({under:,} B under: re-pin down)"
        lines.append(f"| {row} | {r['total']:,} B | {pin:,} B | {verdict} |")
    lines += ["", f"Toolchain: `{args.toolchain}`; pins measured with `{PINNED_TOOLCHAIN}`.", "",
              "Indirect edges resolved:", ""]
    for label, srcs, dsts in next(iter(rows.values()))["edges"]:
        lines.append(f"- {label}: {len(srcs)} caller(s) -> {len(dsts)} target(s)")
    lines += ["", "<details><summary>Indirect edges: callers and targets</summary>", "", "```"]
    for label, srcs, dsts in next(iter(rows.values()))["edges"]:
        lines += [f"{label}:"] + [f"  from {_base(c)}" for c in srcs]
        lines += [f"  to   {_base(d)}" for d in dsts]
    lines += ["```", "</details>", ""]
    for row, r in rows.items():
        lines += [f"<details><summary>{row}: {r['total']:,} B</summary>", "", "```"]
        acc = 0
        for b, qual, n in r["path"]:
            acc += b
            lines.append(f"{b:6d} {acc:6d} {qual:16s} {n[:150]}")
        for a, b in r["recursion"]:
            lines.append(f"recursion cut: {a[:70]} -> {b[:70]}")
        lines += ["```", "</details>", ""]
    report = "\n".join(lines)
    print(report)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as f:
            f.write(report + "\n")
    if args.out_json:
        with open(args.out_json, "w", encoding="utf-8") as f:
            json.dump({"target": args.target, "toolchain": args.toolchain,
                       "rows": [{"row": row, "arm": row, "stack_bytes": r["total"],
                                 "pin_bytes": STACK_PINS[row],
                                 "missing_anchors": r["missing"], "recursion": r["recursion"],
                                 "path": [{"frame": b, "qualifier": q, "fn": n}
                                          for b, q, n in r["path"]]}
                                for row, r in rows.items()]}, f, indent=2)
    if failed:
        print(f"::error::the esp32c6 WebSocket client rx stack rows failed (#2871): "
              f"{'; '.join(failed)}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
