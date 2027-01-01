#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for the esp32c6 WebSocket client rx stack gate (`tools/esp_stack_gate.py`, #2871).

The gate reads GCC `-fcallgraph-info=su` output, so these drive it with that output's shape,
built by a small helper, without a cross toolchain. The names here are already demangled, so an
identity "demangler" stands in for c++filt:

* a TU-local node's file prefix is dropped, and an inline function emitted in two TUs keeps
  its larger frame;
* the worst path follows direct calls, and an indirect call only where the gate resolves one,
  and only at a call site whose source line makes that edge's call (#2877): a router frame
  whose indirect call is an allocator charges no link send, and a call site whose source
  cannot be read fails the run:
  the receive side into the arm's router thunk, a remote edge into the router's delivery
  lambda, a woken await into its thunk, the router (and only fwd_router.cpp's file-local
  helpers) into the link's send, and CAN into its raw link; an edge that resolves no caller or
  no target fails the run;
* each arm leaves out the other arm's thunk, the platform's frames and the reported-only paths,
  and the one-piece arm the rope tier, so its path runs from the rope thunk into the span tier;
* a row up to +16 B over its pin passes with a warning (#3474); the gate fails a
  row past that band, a build by another compiler, a walk that misses an arm's
  anchor frame, and an unbounded dynamic frame on the path; a recursion is cut and named.

Run with ``python3 -m unittest discover -s tools/tests`` (no third-party deps).
"""
import atexit
import contextlib
import io
import shutil
import os
import pathlib
import sys
import tempfile
import unittest
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tools"))

import esp_stack_gate as gate  # noqa: E402

RECV = "tr::net::ws_client_transport_t::on_conn(void*, tr::net::wait_source_t&, unsigned char)"
INGRESS = "int tr::net::frame_ingress_t<14u>::advance<X>(Y)"
SPAN = "tr::net::fwd_router_t::attach_link(Z)::{lambda(void*, std::span<std::byte const>)#2}"
ROPE = "tr::net::fwd_router_t::attach_link(Z)::{lambda(void*, tr::view::rope_t)#1}"
IMPL = "tr::net::fwd_router_t::on_frame_impl(A)"
ROPE_IMPL = "tr::net::fwd_router_t::on_frame_rope_impl(A)"
TERM = "tr::net::fwd_router_t::resolve_terminus(B)"
RESOLVE = "tr::graph::op_resolver_t::resolve(C)"
WRITE = "tr::graph::graph_t::write(D)"
BRANCH = "tr::graph::graph_t::write_branch(E)"
SEND = "tr::net::ws_client_transport_t::send(F)"
WAKE = "tr::graph::vertex_t::wake_waiters()"
REMOTE_EDGE = "tr::graph::graph_t::deliver_pair(G)"
FANOUT = "tr::graph::graph_t::fan_out(N)"
AWAIT_THUNK = "tr::net::fwd_router_t::await_fired_thunk(void*, tr::graph::await_waiter_t&)"
REMOTE = "tr::net::fwd_router_t::deliver_thunk(H)"
ANSWER = "tr::net::fwd_router_t::answer_await(I)"
DELIVER = "tr::net::fwd_router_t::deliver_remote(J)"
CAN_SEND = "tr::net::can_transport_t::send(K)"
TWAI = "tr::net::twai_link_t::write_raw(L)"
ASSERT = "__assert_func"
TOOLCHAIN = gate.PINNED_TOOLCHAIN

# The source lines the fixture's indirect calls sit on, one per line of one file, so the gate
# reads them the way it reads a real build's (GCC labels each indirect call `file:line:col`).
SITES_DIR = tempfile.mkdtemp()
atexit.register(shutil.rmtree, SITES_DIR, True)
SITES_FILE = os.path.join(SITES_DIR, "sites.cpp")
SITE_LINES: list[str] = []
# What each kind of indirect call's source line says.
RX = "if (s.span_fn != nullptr) s.span_fn(s.span_ctx, frame);"
FIRE = "fired->fire(fired->ctx, *fired);"
SINK = "send->fn(*send,"
EDGE_CALL = "e.deliver(e.ctx, value);"
REPLY = "in.send_to(in.inbound_reply_to(), iov);"
CAN_RAW = "link_->write_raw(out);"
ALLOC = "void* const raw = link_src_->try_alloc(bytes, alignof(T));"
HANDLER = "R operator()(A... args) const { return fn(ctx, static_cast<A&&>(args)...); }"


def site(text):
    """@brief An indirect call on a source line reading @p text, as a `.ci` edge target."""
    if text not in SITE_LINES:
        SITE_LINES.append(text)
        pathlib.Path(SITES_FILE).write_text("\n".join(SITE_LINES) + "\n")
    return (gate.INDIRECT, f"{SITES_FILE}:{SITE_LINES.index(text) + 1}:5")


def ci(nodes, edges, tu="a.cpp", qual=None):
    """@brief One `.ci` file: {name: frame bytes} nodes, [(src, dst)] edges, prefixed by @p tu.

    @p qual maps a name to its GCC qualifier (default `static`).
    """
    qual = qual or {}
    out = [f'graph: {{ title: "{tu}"']
    for n, b in nodes.items():
        out.append(f'node: {{ title: "/src/{tu}:{n}" label: "{n}\\n/src/{tu}:1:1\\n{b} bytes '
                   f'({qual.get(n, "static")})" }}')
    for s, d in edges:
        dst, label = d if isinstance(d, tuple) else (f"/src/{tu}:{d}", "x")
        out.append(f'edge: {{ sourcename: "/src/{tu}:{s}" targetname: "{dst}" '
                   f'label: "{label}" }}')
    return "\n".join(out + ["}"])


def run(texts, arm):
    """@brief The gate's walk over @p texts: (total, [(bytes, name)]) for @p arm."""
    frames, edges = gate.load(texts)
    names = {s: s for s in set(frames) | set(edges)}
    r = gate.worst_path(frames, edges, names, arm)
    return r["total"], [(b, n) for b, _q, n in r["path"]]


def walk(texts, arm):
    """@brief The gate's full result for @p arm."""
    frames, edges = gate.load(texts)
    return gate.worst_path(frames, edges, {s: s for s in set(frames) | set(edges)}, arm)


def gate_main(texts, target="esp32c6", toolchain=TOOLCHAIN, callers=None):
    """@brief Run the gate's `main` over @p texts in a temp build dir: (exit code, output).

    The names are already demangled, so `cat` stands in for c++filt. EDGE_CALLERS is pinned to
    @p callers, by default the callers the fixture's EDGES resolve.
    """
    with tempfile.TemporaryDirectory() as d, \
            mock.patch.dict(gate.EDGE_CALLERS, callers or FIXTURE_CALLERS, clear=True):
        for i, t in enumerate(texts):
            pathlib.Path(d, f"t{i}.ci").write_text(t)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = gate.main(["--build", d, "--toolchain", toolchain, "--target", target,
                            "--cxxfilt", "cat"])
        return rc, out.getvalue()


# The hook, send and CAN nodes sit off the path (nothing calls them) unless a test links them,
# so every indirect edge resolves and the base path stays the receive and terminus path.
FRAMES = {RECV: 200, INGRESS: 250, SPAN: 64, ROPE: 80, IMPL: 600, ROPE_IMPL: 608, TERM: 560,
          RESOLVE: 880, WRITE: 128, SEND: 176, ASSERT: 300, WAKE: 32, REMOTE_EDGE: 48,
          AWAIT_THUNK: 16, REMOTE: 0, ANSWER: 240, DELIVER: 208, CAN_SEND: 48, TWAI: 48,
          FANOUT: 96}
EDGES = [(RECV, INGRESS), (INGRESS, site(RX)), (SPAN, IMPL), (ROPE, ROPE_IMPL), (ROPE, IMPL),
         (ROPE_IMPL, IMPL), (IMPL, TERM), (TERM, RESOLVE), (TERM, site(REPLY)),
         (RESOLVE, WRITE), (WRITE, ASSERT), (WAKE, site(FIRE)),
         (FANOUT, site(EDGE_CALL)), (REMOTE_EDGE, site(SINK)), (AWAIT_THUNK, ANSWER), (ANSWER, site(REPLY)),
         (REMOTE, DELIVER), (DELIVER, site(REPLY)), (CAN_SEND, site(CAN_RAW))]
# The callers EDGES resolves per edge, as EDGE_CALLERS pins them (names without parameters).
FIXTURE_CALLERS = {
    "receiver thunk": (gate._base(INGRESS),), "edge delivery": (gate._base(FANOUT),),
    "remote delivery": (gate._base(REMOTE_EDGE),),
    "await fired": (gate._base(WAKE),),
    "router sends": tuple(gate._base(n) for n in (TERM, ANSWER, DELIVER)),
    "CAN raw link": (gate._base(CAN_SEND),),
}


class StackGateTest(unittest.TestCase):
    def test_owning_arm_takes_the_rope_thunk(self):
        total, path = run([ci(FRAMES, EDGES)], "owning")
        self.assertIn(ROPE_IMPL, [n for _, n in path])
        self.assertNotIn(SPAN, [n for _, n in path])
        self.assertEqual(total, 200 + 250 + 80 + 608 + 600 + 560 + 880 + 128)

    def test_one_piece_arm_leaves_out_the_rope_tier(self):
        total, path = run([ci(FRAMES, EDGES)], "one-piece owning")
        names = [n for _, n in path]
        self.assertEqual(names[names.index(ROPE) + 1], IMPL)
        self.assertNotIn(ROPE_IMPL, names)
        self.assertEqual(total, 200 + 250 + 80 + 600 + 560 + 880 + 128)

    def test_one_piece_arm_fails_when_only_the_rope_tier_reaches_the_span_tier(self):
        r = walk([ci(FRAMES, [e for e in EDGES if e != (ROPE, IMPL)])], "one-piece owning")
        self.assertIn(gate.ANCHORS["one-piece owning"][1], r["missing"])

    def test_reply_send_counts_when_it_is_the_deeper_branch(self):
        frames = dict(FRAMES, **{SEND: 2000})
        _total, path = run([ci(frames, EDGES)], "owning")
        self.assertEqual(path[-1][1], SEND)

    def test_other_indirect_calls_are_not_resolved(self):
        edges = EDGES + [(RESOLVE, site(ALLOC))]
        frames = dict(FRAMES, **{SEND: 2000})
        _total, path = run([ci(frames, edges)], "owning")
        self.assertEqual([n for _, n in path][-2:], [TERM, SEND])

    def test_a_fired_await_walks_into_its_answer_and_the_link_send(self):
        frames = dict(FRAMES, **{SEND: 3000})
        _total, path = run([ci(frames, EDGES + [(WRITE, WAKE)])], "owning")
        self.assertEqual([n for _, n in path][-5:], [WRITE, WAKE, AWAIT_THUNK, ANSWER, SEND])

    def test_a_remote_edge_walks_into_the_router_lambda_and_its_delivery(self):
        frames = dict(FRAMES, **{SEND: 3000})
        _total, path = run([ci(frames, EDGES + [(WRITE, FANOUT)])], "owning")
        self.assertEqual([n for _, n in path][-5:], [FANOUT, REMOTE_EDGE, REMOTE, DELIVER, SEND])

    def test_a_frame_that_calls_only_an_app_handler_resolves_no_hook(self):
        gated = "tr::graph::graph_t::read_handler_gated(M) const"
        frames = dict(FRAMES, **{SEND: 0, gated: 3000})
        edges = EDGES + [(WRITE, gated), (gated, site(HANDLER))]
        _total, path = run([ci(frames, edges)], "owning")
        self.assertEqual(path[-1][1], gated)

    def test_a_file_local_send_caller_counts_only_in_the_router_tu(self):
        mangled = "_ZN2tr3net12_GLOBAL__N_14helpEv"
        frames = dict(FRAMES, **{SEND: 3000})
        for tu, sends in (("fwd_router.cpp", True), ("other.cpp", False)):
            texts = [ci(frames, EDGES),
                     ci({mangled: 16, WRITE: 128}, [(mangled, site(REPLY)), (WRITE, mangled)],
                        tu=tu)]
            loaded = gate.load(texts)
            names = {s: s for s in set(loaded[0]) | set(loaded[1])}
            key = f"{tu}:{mangled}"
            names[key] = f"{tu}:tr::net::(anonymous namespace)::help()"
            with self.subTest(tu=tu):
                self.assertIn(key, loaded[0])
                r = gate.worst_path(*loaded, names, "owning")
                # Through the helper, the send sits below the deep resolver; elsewhere the
                # worst path is the terminus's own send and never visits the helper.
                self.assertEqual(names[key] in [n for _b, _q, n in r["path"]], sends)

    def test_a_router_frame_resolves_a_send_only_at_a_send_call_site(self):
        # #2877: a router frame on the path whose only indirect call is an allocator, or an
        # application's reply sink, is not a send's caller; the same frame with a send is.
        alloc = "tr::net::fwd_router_t::acquire_ctx(N)"
        frames = dict(FRAMES, **{SEND: 3000, alloc: 16})
        for text, sends in ((ALLOC, False), ("sink.fn(sink.ctx, *reply);", False),
                            ("child.send(std::span<const std::span<const std::byte>>(iov));",
                             True)):
            edges = EDGES + [(RESOLVE, alloc), (alloc, site(text))]
            with self.subTest(text=text):
                _total, path = run([ci(frames, edges)], "owning")
                self.assertEqual([n for _, n in path][-2:] == [alloc, SEND], sends)

    def test_a_call_site_from_another_build_dir_is_read_from_this_checkout(self):
        line = gate.source_line("/ci-build/123-transport-footprint-0/src/tools/esp_stack_gate.py"
                                ":1:1")
        self.assertEqual(line, "#!/usr/bin/env python3")

    def test_a_call_site_on_line_zero_is_unreadable(self):
        self.assertIsNone(gate.source_line(f"{SITES_FILE}:0:1"))
        self.assertIsNotNone(gate.source_line(f"{SITES_FILE}:1:1"))

    def test_a_caller_lost_or_gained_fails_until_re_pinned(self):
        # A reformat that splits a send's callee from its `(` drops that caller's edge while
        # the edge keeps its other callers; a new hook call adds one. Either fails.
        split = site("in.send_to")
        lost = [(s, split) if s == DELIVER and isinstance(d, tuple) else (s, d) for s, d in EDGES]
        rc, out = gate_main([ci(FRAMES, lost)])
        self.assertEqual(rc, 1, out)
        self.assertIn("re-pin callers", out)
        self.assertIn(f"router sends lost {gate._base(DELIVER)}", out)
        extra = "tr::net::fwd_router_t::sample_stats(O)"
        gained = EDGES + [(extra, site(REPLY))]
        rc, out = gate_main([ci(dict(FRAMES, **{extra: 8}), gained)])
        self.assertEqual(rc, 1, out)
        self.assertIn(f"router sends gained {gate._base(extra)}", out)

    def test_an_unreadable_call_site_fails_closed(self):
        missing = (gate.INDIRECT, os.path.join(SITES_DIR, "gone.cpp") + ":3:1")
        edges = [(s, missing) if s == ANSWER and d != AWAIT_THUNK and isinstance(d, tuple)
                 else (s, d) for s, d in EDGES]
        with self.assertRaises(KeyError):
            run([ci(FRAMES, edges)], "owning")
        rc, out = gate_main([ci(FRAMES, edges)])
        self.assertEqual(rc, 1)
        self.assertIn("cannot read the source", out)

    def test_a_can_send_walks_into_its_raw_link(self):
        frames = dict(FRAMES, **{SEND: 0, CAN_SEND: 3000})
        _total, path = run([ci(frames, EDGES)], "owning")
        self.assertEqual([n for _, n in path][-3:], [TERM, CAN_SEND, TWAI])

    def test_an_edge_that_resolves_nothing_fails_closed(self):
        # Each edge's one target or caller renamed away: either router thunk, the remote
        # edge's dispatcher, the await's waker, the CAN raw link.
        for gone in ({AWAIT_THUNK}, {REMOTE}, {REMOTE_EDGE}, {WAKE}, {TWAI}):
            frames = {k: v for k, v in FRAMES.items() if k not in gone}
            edges = [e for e in EDGES if not gone & set(e)]
            with self.subTest(gone=sorted(gone)), self.assertRaises(KeyError):
                run([ci(frames, edges)], "owning")
        frames = {k: v for k, v in FRAMES.items() if k != TWAI}
        rc, out = gate_main([ci(frames, [e for e in EDGES if TWAI not in e])])
        self.assertEqual(rc, 1)
        self.assertIn("'CAN raw link' resolved", out)

    def test_main_lists_the_edges_it_resolved(self):
        _rc, out = gate_main([ci(FRAMES, EDGES)])
        self.assertIn("- remote delivery: 1 caller(s) -> 1 target(s)", out)
        self.assertIn("- await fired: 1 caller(s) -> 1 target(s)", out)
        self.assertIn(f"  from {gate._base(DELIVER)}", out)
        self.assertIn("- router sends: 3 caller(s) -> 2 target(s)", out)

    def test_inline_frames_merge_across_tus_at_their_largest(self):
        other = ci({TERM: 700}, [], tu="b.cpp")
        total, _ = run([ci(FRAMES, EDGES), other], "owning")
        self.assertEqual(total, 200 + 250 + 80 + 608 + 600 + 700 + 880 + 128)

    def test_branch_writes_are_on_the_pinned_rows(self):
        frames = dict(FRAMES, **{BRANCH: 640})
        total, path = run([ci(frames, EDGES + [(WRITE, BRANCH)])], "owning")
        self.assertEqual(path[-1][1], BRANCH)
        self.assertEqual(total, 200 + 250 + 80 + 608 + 600 + 560 + 880 + 128 + 640)

    def test_platform_cut_matches_the_name_without_its_parameters(self):
        name = "tr::graph::graph_t::write2(heap_caps_t)"
        frames = dict(FRAMES, **{name: 9000})
        _total, path = run([ci(frames, EDGES + [(WRITE, name)])], "owning")
        self.assertEqual(path[-1][1], name)

    def test_recursion_is_cut_and_named(self):
        r = walk([ci(FRAMES, EDGES + [(WRITE, IMPL)])], "owning")
        self.assertIn((WRITE, IMPL), r["recursion"])

    def test_qualifier_is_kept_and_unbounded_dynamic_is_flagged(self):
        r = walk([ci(FRAMES, EDGES, qual={RESOLVE: "dynamic"})], "owning")
        self.assertIn((880, "dynamic", RESOLVE), r["path"])
        self.assertEqual(r["unbounded"], [RESOLVE])
        r = walk([ci(FRAMES, EDGES, qual={RESOLVE: "dynamic,bounded"})], "owning")
        self.assertEqual(r["unbounded"], [])

    def test_missing_anchor_is_named(self):
        frames = {k: v for k, v in FRAMES.items() if k != TERM}
        edges = [e for e in EDGES if TERM not in e] + [(IMPL, RESOLVE)]
        r = walk([ci(frames, edges)], "owning")
        self.assertEqual(r["missing"], [gate.ANCHORS["owning"][2]])

    def test_main_passes_at_or_under_the_pins(self):
        rc, out = gate_main([ci(FRAMES, EDGES)])
        self.assertEqual(rc, 0, out)
        self.assertIn("re-pin down", out)  # the fixture is far under the real pins

    def test_main_fails_a_row_over_its_pin(self):
        frames = dict(FRAMES, **{RESOLVE: 20000})
        rc, out = gate_main([ci(frames, EDGES)])
        self.assertEqual(rc, 1)
        self.assertIn("over its pin", out)

    def test_main_passes_within_the_band_with_a_warning_and_fails_past_it(self):
        # #3474: a stack row up to +16 B over its pin warns; past that it fails.
        owning = walk([ci(FRAMES, EDGES)], "owning")["total"]
        one_piece = walk([ci(FRAMES, EDGES)], "one-piece owning")["total"]
        for over, rc_want in ((16, 0), (17, 1)):
            pins = {"owning": owning - over, "one-piece owning": one_piece}
            with mock.patch.dict(gate.STACK_PINS, pins, clear=True):
                rc, out = gate_main([ci(FRAMES, EDGES)])
            self.assertEqual(rc, rc_want, out)
            if rc_want:
                self.assertIn("past the +16 B band", out)
            else:
                self.assertIn("::warning::", out)
                self.assertIn(f"+{over} B within the +16 B band", out)

    def test_the_data_file_pins_every_arm(self):
        self.assertEqual(set(gate.STACK_PINS), set(gate.ARM_CUTS))
        self.assertEqual(set(gate.STACK_PINS), set(gate.ANCHORS))

    def test_main_fails_another_toolchain_on_esp32c6_only(self):
        rc, out = gate_main([ci(FRAMES, EDGES)], toolchain="g++ 99")
        self.assertEqual(rc, 1)
        self.assertIn("not the pinned toolchain", out)
        rc, _ = gate_main([ci(FRAMES, EDGES)], target="esp32s3", toolchain="g++ 99")
        self.assertEqual(rc, 0)

    def test_main_fails_a_missing_anchor_and_an_unbounded_frame(self):
        frames = {k: v for k, v in FRAMES.items() if k != TERM}
        edges = [e for e in EDGES if TERM not in e] + [(IMPL, RESOLVE)]
        rc, out = gate_main([ci(frames, edges)])
        self.assertEqual(rc, 1)
        self.assertIn("missing anchor", out)
        rc, out = gate_main([ci(FRAMES, EDGES, qual={IMPL: "dynamic"})])
        self.assertEqual(rc, 1)
        self.assertIn("unbounded dynamic frame", out)

    def test_main_fails_without_call_graph_files(self):
        rc, out = gate_main([])
        self.assertEqual(rc, 1)
        self.assertIn("no -fcallgraph-info", out)

    def test_missing_root_is_an_error(self):
        frames = {k: v for k, v in FRAMES.items() if k != RECV}
        with self.assertRaises(KeyError):
            run([ci(frames, [e for e in EDGES if RECV not in e])], "owning")


if __name__ == "__main__":
    unittest.main()
