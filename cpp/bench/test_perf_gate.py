#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Decision-rule tests for the perf gate (`paired_verdict` and the memory ratchet).

These are the gate's OWN unit tests, and they exist because #763 was a defect in the
gate rather than in anything it measured: the shapes below are the recorded sample sets
from the three false failures (#708, #758 twice) and from the real regressions the gate
must keep catching (#385's +33% fan-out step, and the measured -20% synthetic fold-b4
ablation used to demonstrate this fix). A change to the rules that loses either
direction fails here, in a second, instead of on a release train.

The memory-ratchet cases cover the other defect class the gate has now shown: not a
wrong verdict but an ABSENT one — a probe that could not run, printed nothing, and
passed (#792).

The TIER cases cover a third: a rule that existed only as prose. The two-tier verdict
policy lived in a `perf.yml` comment while `perf_gate.py` had no tier concept at all,
so the policy could be neither obeyed nor violated (#1251). These pin the disposition
of a fail under each tier, the default when no tier is declared, and the rule that a
sample `host_guard.py` FLAGGED cannot fail a PR through the blocking tier.

    python3 cpp/bench/test_perf_gate.py            # or: python3 -m unittest discover -s bench
"""
from __future__ import annotations

import contextlib
import io
import json
import os
import pathlib
import random
import re
import sys
import tempfile
import time
import unittest
import unittest.mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import perf_gate as pg  # noqa: E402


class MemoryRatchetIsNeverSilent(unittest.TestCase):
    """@brief #792: an absent `bench_forward_heap` must never read as a passing gate.

    `mem_probe` returns `{}` for a missing binary and `mem_gate` iterates the CANDIDATE
    dict, so before this fix a candidate that was never built produced no output and no
    fail — the gate vanished. These pin the three supply shapes.
    """

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = pathlib.Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)
        self._probes: dict[pathlib.Path, dict] = {}
        real_probe = pg.mem_probe
        # The ratchet's decision is about SUPPLY, not about running a compiled binary:
        # stub the probe so these tests need no build, and restore it after.
        # `{}` for an unknown path is the real `mem_probe`'s contract for a binary that
        # is absent — the exact input that used to make the gate disappear.
        pg.mem_probe = lambda p: self._probes.get(p, {})  # noqa: E731
        self.addCleanup(setattr, pg, "mem_probe", real_probe)

    def binary(self, name: str, points: dict) -> pathlib.Path:
        """@brief A present bench_forward_heap whose probe yields `points`."""
        p = self.dir / name
        p.write_text("#!/bin/sh\n")
        self._probes[p] = points
        return p

    def run_ratchet(self, cand, base) -> tuple[list[str], str]:
        """@brief (fails, stdout) for one paired-mode ratchet decision."""
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            fails = pg.mem_ratchet(cand, base)
        return fails, buf.getvalue()

    def test_symmetric_absence_prints_skip_and_passes(self):
        """Neither arm built: nothing to compare, but the gate must say so out loud."""
        missing = self.dir / "bench_forward_heap"
        for cand, base in ((missing, None), (missing, self.dir / "base_fwd"), (None, None)):
            with self.subTest(cand=cand, base=base):
                fails, out = self.run_ratchet(cand, base)
                self.assertEqual(fails, [])          # a genuine skip does not fail the gate
                self.assertIn("SKIP", out)           # ... and is never silent
                self.assertIn("memory ratchet", out)

    def test_asymmetric_absence_fails_and_names_the_missing_binary(self):
        """Baseline supplied, candidate missing — the shape #792 was reported for."""
        base = self.binary("base_fwd", {"mem:vertex": {"bytes": 100, "allocs": 3}})
        cand = self.dir / "bench_forward_heap"  # never built
        fails, out = self.run_ratchet(cand, base)
        self.assertEqual(len(fails), 1)
        self.assertIn("wiring error", fails[0])
        self.assertIn(str(cand), fails[0])       # the missing binary is named
        self.assertIn("MISSING", fails[0])
        self.assertNotIn("SKIP", out)            # a wiring error is not a skip

    def test_asymmetric_absence_mirror_case_also_fails(self):
        """Candidate built, baseline arm never supplied: same wiring error, same fail."""
        cand = self.binary("bench_forward_heap", {"mem:vertex": {"bytes": 100, "allocs": 3}})
        for base in (None, self.dir / "base_fwd"):
            with self.subTest(base=base):
                fails, out = self.run_ratchet(cand, base)
                self.assertEqual(len(fails), 1)
                self.assertIn("wiring error", fails[0])
                self.assertIn("baseline", fails[0])
                self.assertNotIn("SKIP", out)

    def test_both_present_runs_the_ratchet(self):
        """The existing behaviour is what the fix must not cost: probe both, compare."""
        base = self.binary("base_fwd", {"mem:vertex": {"bytes": 100, "allocs": 3}})
        cand = self.binary("bench_forward_heap", {"mem:vertex": {"bytes": 100, "allocs": 3}})
        fails, out = self.run_ratchet(cand, base)
        self.assertEqual(fails, [])
        self.assertIn("mem:vertex", out)         # the point is printed, not skipped
        self.assertIn("base 100B", out)

    def test_both_present_still_catches_a_regression(self):
        """Detection is not what was traded away: a real pullback fails through it."""
        base = self.binary("base_fwd", {"mem:vertex": {"bytes": 100, "allocs": 3}})
        cand = self.binary("bench_forward_heap", {"mem:vertex": {"bytes": 130, "allocs": 4}})
        fails, _ = self.run_ratchet(cand, base)
        self.assertEqual(len(fails), 2)          # bytes pullback + allocation pullback
        self.assertTrue(any("memory pullback" in f for f in fails))
        self.assertTrue(any("allocation pullback" in f for f in fails))


class MemChargedSteps(unittest.TestCase):
    """@brief An RFC-priced per-vertex step passes; one byte more does not.

    The charge is the one thing that lets a strict ratchet say yes to a cost a ratified
    clause already bought. It has to be exactly as narrow as it claims, so these pin both
    edges — a charge that absorbed more than its bytes would be a tolerance wearing a
    citation, and the whole point of declaring it is that it cannot become one."""

    def gate(self, cur_bytes, base_bytes, charged):
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf), \
                unittest.mock.patch.object(pg, "MEM_CHARGED", charged):
            fails = pg.mem_gate({"mem:vertex": {"bytes": cur_bytes, "allocs": 3}},
                                {"mem:vertex": {"bytes": base_bytes, "allocs": 3}})
        return fails, buf.getvalue()

    CHARGE = {"mem:vertex": (8, "RFC-0024 §6.4 vertex-index slot")}

    def test_exactly_the_charged_step_passes(self):
        fails, out = self.gate(144, 136, self.CHARGE)
        self.assertEqual(fails, [])
        self.assertIn("charged 8/8B", out)
        self.assertIn("RFC-0024", out)
        self.assertIn("144", out)  # the PRINTED figure is the real one, not the excused one

    def test_one_byte_over_the_charge_still_fails(self):
        fails, _ = self.gate(153, 136, self.CHARGE)
        self.assertEqual(len(fails), 1)
        self.assertIn("memory pullback", fails[0])
        self.assertIn("the other 9B is not", fails[0])

    def test_without_the_charge_the_same_step_fails(self):
        """The ablation: the charge, not the threshold, is what admits 136 -> 144."""
        fails, _ = self.gate(144, 136, {})
        self.assertEqual(len(fails), 1)
        self.assertIn("memory pullback", fails[0])

    def test_a_landed_charge_says_so(self):
        """Once the step is on main the delta is zero and the entry is dead weight."""
        fails, out = self.gate(144, 144, self.CHARGE)
        self.assertEqual(fails, [])
        self.assertIn("UNSPENT", out)
        self.assertIn("delete the entry", out)

    def test_every_charge_names_a_point_the_gate_probes(self):
        for key in pg.MEM_CHARGED:
            self.assertIn(key.removeprefix("mem:"), pg.MEM_POINTS,
                          f"{key} is charged but never probed — a charge against nothing")

    def test_every_charge_cites_a_clause(self):
        for key, (nbytes, why) in pg.MEM_CHARGED.items():
            self.assertGreater(nbytes, 0, f"{key}: a zero-byte charge is not a charge")
            self.assertIn("RFC-", why, f"{key}: a charge must name the clause that prices it")


class MemGrowthFromZeroBase(unittest.TestCase):
    """@brief Growth from a 0 B baseline is a named FAIL, never a crash.

    `reg_escape`'s baseline is ZERO by design, so the first byte a candidate escapes is
    exactly the growth the gate exists to catch — and a percentage of zero is undefined.
    It used to raise ZeroDivisionError and take the whole gate down with a traceback."""

    def gate(self, cur, base):
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            fails = pg.mem_gate({"mem:reg_escape": cur}, {"mem:reg_escape": base})
        return fails, buf.getvalue()

    def test_growth_from_zero_fails_by_name(self):
        fails, out = self.gate({"bytes": 24, "allocs": 1}, {"bytes": 0, "allocs": 0})
        self.assertTrue(any("mem:reg_escape memory pullback" in f and "from 0 B" in f
                            and "%" not in f for f in fails), fails)
        self.assertIn("(base 0B, 0 blocks)", out)

    def test_zero_stays_zero_passes(self):
        fails, out = self.gate({"bytes": 0, "allocs": 0}, {"bytes": 0, "allocs": 0})
        self.assertEqual(fails, [])
        self.assertIn("(base 0B", out)  # a 0 B base is still a base, not "no baseline"


class MemZeroPointsArePinned(unittest.TestCase):
    """@brief A point whose zero target is reached fails on any escape, even against a
    baseline that escapes the same (#1991): the paired ratchet alone would excuse it."""

    def gate(self, cur, base):
        with contextlib.redirect_stdout(io.StringIO()):
            return pg.mem_gate({"mem:reg_escape": cur}, {"mem:reg_escape": base})

    def test_escape_fails_against_an_escaping_base(self):
        fails = self.gate({"bytes": 24, "allocs": 1}, {"bytes": 24, "allocs": 1})
        self.assertTrue(any("mem:reg_escape must read zero" in f for f in fails), fails)

    def test_escape_fails_with_no_base(self):
        with contextlib.redirect_stdout(io.StringIO()):
            fails = pg.mem_gate({"mem:reg_escape": {"bytes": 0, "allocs": 1}}, None)
        self.assertTrue(any("must read zero" in f for f in fails), fails)

    def test_zero_passes_and_other_points_are_not_pinned(self):
        self.assertEqual(self.gate({"bytes": 0, "allocs": 0}, {"bytes": 0, "allocs": 0}), [])
        with contextlib.redirect_stdout(io.StringIO()):
            fails = pg.mem_gate({"mem:vertex": {"bytes": 96, "allocs": 1}},
                                {"mem:vertex": {"bytes": 96, "allocs": 1}})
        self.assertEqual(fails, [])

    def test_every_zero_point_is_probed(self):
        for key in pg.MEM_ZERO_POINTS:
            self.assertIn(key.removeprefix("mem:"), pg.MEM_POINTS)


class MemPointsAreDocumented(unittest.TestCase):
    """@brief docs/methodology.md states the memory-probe COUNT in prose and is not
    generated, so it can only rot silently (#792 found it stale at three). This pins the
    doc to the list — an editor who changes MEM_POINTS fails here until the doc follows."""

    DOC = pathlib.Path(__file__).resolve().parents[2] / "docs" / "methodology.md"

    def test_methodology_names_every_mem_point(self):
        if not self.DOC.exists():          # cpp/bench/ checked out alone
            self.skipTest(f"{self.DOC} not present")
        text = self.DOC.read_text()
        words = {2: "two", 3: "three", 4: "four", 5: "five", 6: "six", 7: "seven"}
        n = len(pg.MEM_POINTS)
        # `assertTrue` rather than `assertIn`: the doc is 300 lines and a failing
        # `assertIn` dumps the whole of it over the real message.
        self.assertTrue(f"**{words[n]} memory probes**" in text,
                        f"{self.DOC} does not say '{words[n]} memory probes' — "
                        f"MEM_POINTS now has {n} entries and the doc has rotted (#792)")
        for point in pg.MEM_POINTS:
            self.assertTrue(f"`{point}`" in text,
                            f"{point} is gated but not named in {self.DOC}")


class PointsAreDocumented(unittest.TestCase):
    """@brief The same pin for the gated latency/throughput points (#1041).

    `MEM_POINTS` had this guard and `POINTS` did not, though both lists are edited by the
    same kind of change. docs/methodology.md states the point COUNT in prose and is
    spliced into the published performance page by `gen_results_page.py`, so a stale count
    is the PUBLIC description of what the per-PR gate covers — and the doc is not
    generated, so it can only rot silently, which is how the memory-probe count reached
    #792 stale at three.

    The count is published from TWO hand-written places, so both are pinned: the prose in
    docs/methodology.md, and the `gate` column of `gen_results_page.py`'s instrument
    registry, which renders the same claim into the instrument table at the top of the
    same page. Pinning one of the two would leave the page able to contradict itself."""

    DOC = pathlib.Path(__file__).resolve().parents[2] / "docs" / "methodology.md"
    GEN = pathlib.Path(__file__).resolve().parent / "gen_results_page.py"
    WORDS = {2: "two", 3: "three", 4: "four", 5: "five", 6: "six", 7: "seven",
             8: "eight", 9: "nine", 10: "ten", 11: "eleven", 12: "twelve",
             13: "thirteen", 14: "fourteen", 15: "fifteen", 16: "sixteen",
             17: "seventeen", 18: "eighteen", 19: "nineteen", 20: "twenty",
             **{20 + i: f"twenty-{w}" for i, w in enumerate(
                 ("one", "two", "three", "four", "five", "six", "seven", "eight", "nine"),
                 start=1)},
             30: "thirty",
             **{30 + i: f"thirty-{w}" for i, w in enumerate(
                 ("one", "two", "three", "four", "five", "six", "seven", "eight", "nine"),
                 start=1)}, 40: "forty"}

    def test_methodology_names_every_point(self):
        if not self.DOC.exists():          # cpp/bench/ checked out alone
            self.skipTest(f"{self.DOC} not present")
        text = self.DOC.read_text()
        words = self.WORDS
        n = len(pg.POINTS)
        # `assertTrue` rather than `assertIn`: the doc is 300 lines and a failing
        # `assertIn` dumps the whole of it over the real message.
        self.assertTrue(f"**{words[n]} canonical points**" in text,
                        f"{self.DOC} does not say '{words[n]} canonical points' — "
                        f"POINTS now has {n} entries and the doc has rotted (#1041)")
        # The key form is the one the gate itself prints (`paired_samples`), so the doc
        # names each point exactly as a failure line will name it.
        for (_binary, mode, size, fan, ep) in pg.POINTS:
            key = f"{mode}/{size}/{fan}/{ep}"
            self.assertTrue(f"`{key}`" in text,
                            f"{key} is gated but not named in {self.DOC}")

    def test_instrument_registry_states_the_count(self):
        """The published instrument table repeats the count in its own words."""
        if not self.GEN.exists():          # perf_gate.py vendored alone
            self.skipTest(f"{self.GEN} not present")
        n = len(pg.POINTS)
        self.assertTrue(f"{self.WORDS[n]} canonical points" in self.GEN.read_text(),
                        f"{self.GEN}'s instrument registry does not say "
                        f"'{self.WORDS[n]} canonical points' — POINTS now has {n} entries "
                        f"and the published instrument table has rotted (#1041)")


class PicosecondBatchRows(unittest.TestCase):
    """@brief Batch rows reach the gate to the picosecond, and a 0 is "not measured" (#1804).

    A batch row prints p50 and mean with three decimals; reading them with int() would
    re-quantize the very figures the change exists to keep. A bulk-only row (`lkv-*`) now
    publishes 0 latency, which must skip that leg, never divide by it or fail on it."""

    TRANSCRIPT = ("CLOCK\t1.000\t21.874\n"
                  "ALLOC\tpinned\tglibc.malloc.arena_max=8\n"
                  "RESULT\tlibtracer\tfold-b4\t512\t1\t1\t250000000\t250000000\t0.0"
                  "\t3.912\t0\t3.950\n"
                  "RESULT\tlibtracer\tlkv-store-heap\t64\t1\t1\t40000000\t40000000"
                  "\t2560.0\t0\t0\t0\n")

    def rows(self):
        with tempfile.TemporaryDirectory() as d:
            p = pathlib.Path(d) / "bench_libtracer"
            p.write_text("")
            with unittest.mock.patch.object(pg, "timed_run",
                                            lambda a, *_x, **_k: _measurement(a, self.TRANSCRIPT)), \
                    unittest.mock.patch.object(pg, "CLOCK_FLOORS", []), \
                    unittest.mock.patch.object(pg, "ALLOC_STATES", []):
                rows = pg.run_bench_once(p)
                floors = list(pg.CLOCK_FLOORS)
                self.allocs = list(pg.ALLOC_STATES)
        return rows, floors

    def test_fractional_ns_survive_the_parse(self):
        rows, _ = self.rows()
        v = pg.metric(rows, "fold-b4", 512, 1, 1)
        self.assertEqual((v["p50_ns"], v["mean_ns"]), (3.912, 3.950))

    def test_clock_line_is_recorded_not_a_row(self):
        rows, floors = self.rows()
        self.assertEqual(floors, [(1.0, 21.874)])
        self.assertEqual(len(rows), 2)

    def test_alloc_line_is_recorded_not_a_row(self):
        """#1903: the allocator state each process printed reaches the verdict's block."""
        rows, _ = self.rows()
        self.assertEqual(self.allocs, [("pinned", "glibc.malloc.arena_max=8")])
        self.assertEqual(len(rows), 2)
        self.assertIn("pinned glibc.malloc.arena_max=8 (2 process(es))",
                      pg.alloc_line(self.allocs * 2))

    def test_alloc_line_names_an_unpinned_process(self):
        line = pg.alloc_line([("pinned", "a"), ("unpinned", "-")])
        self.assertIn("WARNING 1 of 2 process(es) unpinned", line)
        self.assertIn("not recorded", pg.alloc_line([]))

def lkv_out(heap64, pool64, heap1k=None, pool1k=None):
    """@brief A doctored `bench_libtracer lkv` stdout: the two lkv-alloc rows per size."""
    def row(mode, size, ops):
        return "\t".join(["RESULT", "libtracer", mode, str(size), "1", "1", str(ops),
                           str(ops), "0", "0", "0", "0"])
    lines = [row("lkv-alloc-heap", 64, heap64), row("lkv-alloc-pool", 64, pool64)]
    if heap1k is not None:
        lines += [row("lkv-alloc-heap", 1024, heap1k), row("lkv-alloc-pool", 1024, pool1k)]
    return "\n".join(lines + ["noise line", "RESULT\ttoo\tshort"]) + "\n"


class LkvRatioReport(unittest.TestCase):
    """@brief The ADR-0060 pool/heap ratio (#1745, #1695) is reported and NEVER fails.

    The pool's acceptance is not a speed ratio: its only goal is never to take an
    allocation from the system heap, which `bench_forward_heap`'s LKV-ROUTE count gates
    structurally. So no ratio, not even a pool that costs what the heap costs, may reach
    the fail list. The doctored shapes are #1739's and #1695's (1.5-1.6x on runners where
    identical code read 2.1-3.2x) and a ~1.0x fallback."""

    SHAPES = [(102, 150), (98, 320), (155, 160), (160, 210), (140, 300), (300, 310)]

    def run_paired(self, cand_out, base_out, pairs=3):
        """@brief The paired report over doctored outputs, keyed by which binary ran."""
        def fake_timed(argv, timeout, **_k):
            return cand_out(argv) if argv[0] == "cand" else base_out(argv)
        with unittest.mock.patch.object(pg, "timed", fake_timed), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            ret = pg.lkv_ratio_report_paired(pathlib.Path("cand"), pathlib.Path("base"), pairs)
        return ret, out.getvalue()

    def test_ratio_never_fails_paired(self):
        """Every shape, a heap-cost pool included, returns no fail and says so."""
        for cand, base in self.SHAPES:
            ret, out = self.run_paired(lambda a: lkv_out(100, cand), lambda a: lkv_out(100, base))
            self.assertIsNone(ret)
            self.assertIn("reported, not gated", out)
            self.assertIn(f"main {base / 100:.1f}x, same session", out)

    def test_no_ratio_threshold_survives(self):
        """The thresholds were deleted, not parked: nothing for a later edit to re-arm."""
        for name in ("LKV_MIN_RATIO", "LKV_FALLBACK_RATIO", "lkv_verdict", "lkv_ratio_gate",
                     "lkv_ratio_gate_paired"):
            self.assertFalse(hasattr(pg, name), name)

    def test_both_sizes_reported(self):
        _, out = self.run_paired(lambda a: lkv_out(100, 300, 100, 470),
                                 lambda a: lkv_out(100, 310, 100, 480))
        self.assertIn("S=64", out)
        self.assertIn("S=1024", out)

    def test_best_of_pairs_not_one_round(self):
        """One contaminated pool round must not decide the report: the best observation wins."""
        rounds = iter([lkv_out(100, 140), lkv_out(100, 300), lkv_out(100, 290)])
        _, out = self.run_paired(lambda a: next(rounds), lambda a: lkv_out(100, 300))
        self.assertIn("3.0x", out)

    def test_interleaved_alternating_start(self):
        """Pairs alternate which arm runs first (A B / B A / A B)."""
        seen = []
        def rec(a):
            seen.append(a[0])
            return lkv_out(100, 300)
        self.run_paired(rec, rec, pairs=3)
        self.assertEqual(seen, ["base", "cand", "cand", "base", "base", "cand"])

    def test_main_without_rows_reports_the_candidate_alone(self):
        _, out = self.run_paired(lambda a: lkv_out(100, 105), lambda a: "no rows\n")
        self.assertIn("1.1x", out)
        self.assertNotIn("same session", out)


class VerdictTier(unittest.TestCase):
    """@brief #1251: the two-tier policy, as a rule the gate can actually apply.

    Before this the policy was a `perf.yml` comment and `perf_gate.py` had no tier
    concept, so "the pinned host blocks, the runners warn" described a mechanism that
    did not exist. What the tier decides is the DISPOSITION of a fail — never how the
    comparison is made — so every case below feeds the two tiers the SAME fail list.
    """

    FAILS = ["inproc/64/1/1 p50 pullback: 130ns vs base 100ns (+30%), reproduced in "
             "4/4 interleaved pairs with disjoint ranges"]
    # Exactly the shape `host_guard.py stamp` writes into a point's `extra`.
    FLAGGED = ("box · pinned cpu2 · gcc 15.1.0 · "
               "CONTAMINATED (A/A bracket 9.4% > 6.0% band)")

    def verdict(self, fails, tier, note=None, warns=()):
        """@brief (exit_code, stdout) for one rendered verdict."""
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = pg.render_verdict(list(fails), list(warns), tier, note)
        return rc, buf.getvalue()

    def test_blocking_fails_on_a_breached_ratchet(self):
        rc, out = self.verdict(self.FAILS, "blocking")
        self.assertEqual(rc, 1)
        self.assertIn("PERF: FAIL", out)
        self.assertIn("tier=blocking", out)
        self.assertNotIn("ADVISORY", out)

    def test_advisory_does_not_fail_on_the_same_input(self):
        """The load-bearing pair: identical input, identical numbers, exit 0."""
        rc, out = self.verdict(self.FAILS, "advisory")
        self.assertEqual(rc, 0)
        self.assertIn("PERF: FAIL", out)          # the comparison is still reported ...
        self.assertIn("ADVISORY", out)            # ... and says why it is not enforced
        self.assertIn("::warning::", out)         # ... loudly enough to be seen

    def test_the_tier_never_hides_the_numbers(self):
        """An unenforced breach prints exactly what an enforced one prints."""
        _, blocking = self.verdict(self.FAILS, "blocking")
        _, advisory = self.verdict(self.FAILS, "advisory")
        for line in self.FAILS:
            self.assertIn("  ! " + line, blocking)
            self.assertIn("  ! " + line, advisory)

    def test_a_flagged_sample_cannot_fail_the_blocking_tier(self):
        """host_guard.py FLAGS a suspect sample, never deletes it — and the whole value
        of flagging is that a gating consumer stops believing it. A contaminated sample
        that could still red a PR would bill the code for the machine."""
        rc, out = self.verdict(self.FAILS, "blocking", self.FLAGGED)
        self.assertEqual(rc, 0)
        self.assertIn("FLAGGED contaminated", out)
        self.assertIn("::warning::", out)         # downgraded, never silent
        self.assertIn("  ! " + self.FAILS[0], out)

    def test_a_clean_sample_note_still_enforces(self):
        """The ablation for the case above: it is the FLAG that disarms the tier, not
        the mere presence of a note. A host descriptor with no verdict on it enforces."""
        rc, _ = self.verdict(self.FAILS, "blocking", "box · pinned cpu2 · gcc 15.1.0")
        self.assertEqual(rc, 1)

    def test_contamination_is_decided_by_host_guards_own_predicate(self):
        """One rule, one place. `enforces` imports `is_contaminated` rather than
        re-deriving the token, so the writer and the reader cannot drift apart."""
        import host_guard
        self.assertIs(pg.is_contaminated, host_guard.is_contaminated)
        self.assertTrue(host_guard.is_contaminated(self.FLAGGED))

    def test_a_passing_run_is_a_pass_in_either_tier(self):
        for tier in pg.TIERS:
            with self.subTest(tier=tier):
                rc, out = self.verdict([], tier)
                self.assertEqual(rc, 0)
                self.assertIn("PERF: PASS", out)
                self.assertIn(f"tier={tier}", out)

    def test_the_soft_warn_list_is_a_different_mechanism_and_survives(self):
        """`warns` (#792/#464) is a comparison the gate declines to call a failure in
        ANY tier — measured, reported, never fatal. It is not the tier and the tier
        must not have absorbed it: it keeps its own `~` marker and never reads as a
        fail, including in the blocking tier."""
        warn = ("fold-b4/512/1/1 throughput pullback — NOT FAILED: the same point's "
                "latency legs contradict it")
        for tier in pg.TIERS:
            with self.subTest(tier=tier):
                rc, out = self.verdict([], tier, warns=[warn])
                self.assertEqual(rc, 0)
                self.assertIn("PERF: PASS", out)
                self.assertIn("  ~ " + warn, out)
                self.assertNotIn("  ! ", out)

    def test_default_tier_is_advisory(self):
        """A forgotten flag must under-enforce LOUDLY rather than red a machine the bar
        was never calibrated against. The workflow lint below is what keeps that safe."""
        self.assertEqual(pg.DEFAULT_TIER, "advisory")
        self.assertEqual(pg._tier([]), "advisory")
        self.assertEqual(pg._tier(["--pairs", "4"]), "advisory")

    def test_a_declared_tier_wins_over_the_default(self):
        for tier in pg.TIERS:
            with self.subTest(tier=tier):
                self.assertEqual(pg._tier(["--tier", tier, "--pairs", "4"]), tier)

    def test_an_unknown_tier_refuses_to_run(self):
        """Neither fall-back is honest: to blocking would red a job on a typo, to
        advisory would turn a gate into an instrument that never enforces."""
        with self.assertRaises(SystemExit) as cm, \
                contextlib.redirect_stderr(io.StringIO()):
            pg._tier(["--tier", "warn"])
        self.assertEqual(cm.exception.code, 2)


def _measurement(argv, stdout: str = "", clean: bool = True, rc: int = 0) -> "pg.bc.Measurement":
    """@brief A kept attempt with the given output and verdict, for a patched `timed_run`."""
    cond = pg.bc.Conditions(cpus=(3,), pinned=True, wall_s=1.0, foreign_pct=0.0 if clean else 9.0,
                            own_cpu_s=1.0, nivcsw=0, pressure=0.0,
                            verdict=pg.bc.CLEAN if clean else pg.bc.CONTENDED,
                            reason="" if clean else "foreign 9.0% > 2%")
    return pg.bc.Measurement(list(argv), stdout, "", rc, [cond])


class GateTimesFamilyByFamily(unittest.TestCase):
    """@brief The gate times each family on its own, ABBA, pinned by its set (#1807).

    A SINGLE family runs on ONE logical CPU, pressure scored; a MULTI family on every bench
    CPU, judged on foreign time only (#1803), after every SINGLE step. A contended pair is
    dropped for its family alone, and only a gated family that lost more than
    MAX_DROPPED_PAIRS makes the verdict INCONCLUSIVE.
    """

    MULTI_POINTS = {"inproc-mt4/64/1/4", "acl-inherit-d4-mt4/64/1/4", "poolalloc-mt4/64/1/1",
                    "poolalloc-mt1/64/1/1", "poolalloc-mt2/64/1/1"}
    FAMILIES = {"inproc-fan": "single", "inproc-mt": "multi", "fold": "single"}

    def bins(self, root: pathlib.Path, tag: str) -> dict:
        out = {}
        for key, name in pg.BENCH_BY_KEY.items():
            p = root / tag / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("")
            out[key] = p
        return out

    def test_the_multi_threaded_rows_are_gated_points(self):
        keys = {f"{m}/{s}/{f}/{e}" for (_b, m, s, f, e) in pg.POINTS}
        self.assertLessEqual(self.MULTI_POINTS, keys)

    def plan(self, probe) -> list:
        with tempfile.TemporaryDirectory() as d, \
                unittest.mock.patch.object(pg, "CPUS", (3, 4, 5, 6)), \
                unittest.mock.patch.object(pg, "CPU_SINGLE", (3,)):
            return pg.gate_plan(self.bins(pathlib.Path(d), "c"), self.bins(pathlib.Path(d), "b"),
                                probe=probe)

    def test_single_families_then_siblings_then_multi(self):
        plan = self.plan(lambda p: self.FAMILIES)
        labels = [s.label for s in plan]
        siblings = [n for k, n in pg.BENCH_BY_KEY.items() if k != "main"]
        self.assertEqual(labels, ["inproc-fan", "fold", *siblings, "inproc-mt"])
        for s in plan:
            if s.label == "inproc-mt":
                self.assertEqual((s.cpus, s.score_pressure), ((3, 4, 5, 6), False))
            else:
                self.assertEqual((s.cpus, s.score_pressure), ((3,), True), s.label)
        self.assertEqual(plan[0].args, {0: ("--family", "inproc-fan"),
                                        1: ("--family", "inproc-fan")})

    def test_an_arm_without_families_makes_both_sweep_everything(self):
        plan = self.plan(lambda p: self.FAMILIES if "/c/" in str(p) else None)
        main = [s for s in plan if s.key == "main"]
        self.assertEqual(len(main), 1)
        self.assertEqual((main[0].args, main[0].cpus, main[0].score_pressure),
                         ({0: (), 1: ()}, (3, 4, 5, 6), True))

    def test_a_family_only_the_candidate_lists_runs_on_the_candidate_alone(self):
        plan = self.plan(lambda p: {**self.FAMILIES, "new": "single"} if "/c/" in str(p)
                         else self.FAMILIES)
        new = next(s for s in plan if s.label == "new")
        self.assertEqual(new.args, {0: ("--family", "new")})

    def run_paired(self, contended: set[tuple[str, int]] = frozenset(), pairs: int = 4,
                   families: dict | None = None):
        """@brief paired_samples over doctored runs; @p contended = {(family, pair)}."""
        seen: list[tuple[str, str]] = []
        count: dict[str, int] = {}

        def fake(argv, timeout, score_pressure=True, cpus=None):
            fam = argv[2] if len(argv) > 2 else pathlib.Path(argv[0]).name
            arm = "cand" if "/c/" in argv[0] else "base"
            seen.append((fam, arm))
            n = count[fam] = count.get(fam, 0) + 1
            row = _row("inproc", 64, 1, 1) if fam == "inproc-fan" else ""
            return _measurement(argv, row + "\n", ((fam, (n - 1) // 2) not in contended))
        with tempfile.TemporaryDirectory() as d, \
                unittest.mock.patch.object(pg, "list_families",
                                           lambda p: families or self.FAMILIES), \
                unittest.mock.patch.object(pg, "timed_run", fake), \
                contextlib.redirect_stdout(io.StringIO()):
            s = pg.paired_samples(self.bins(pathlib.Path(d), "c"),
                                  self.bins(pathlib.Path(d), "b"), pairs)
        return s, seen

    def test_each_run_is_a_fresh_copy_of_its_arms_binary(self):
        """#2215: no two runs of a step share a file, none runs the build file itself, every
        copy holds its binary's bytes, and the copies are gone once the step is done."""
        runs: list[tuple[pathlib.Path, bytes]] = []
        with tempfile.TemporaryDirectory() as d:
            cand, base = self.bins(pathlib.Path(d), "c"), self.bins(pathlib.Path(d), "b")
            for arm in (cand, base):
                for key, path in arm.items():
                    path.write_bytes(f"{path.parent.name}:{key}".encode())

            def fake(argv, timeout, score_pressure=True, cpus=None):
                exe = pathlib.Path(argv[0])
                runs.append((exe, exe.read_bytes()))
                fam = argv[2] if len(argv) > 2 else exe.name
                row = _row("inproc", 64, 1, 1) if fam == "inproc-fan" else ""
                return _measurement(argv, row + "\n", True)
            with unittest.mock.patch.object(pg, "list_families", lambda p: self.FAMILIES), \
                    unittest.mock.patch.object(pg, "timed_run", fake), \
                    contextlib.redirect_stdout(io.StringIO()):
                pg.paired_samples(cand, base, 4)
            builds = {p: p.read_bytes() for arm in (cand, base) for p in arm.values()}
            for exe, data in runs:
                self.assertNotIn(exe, builds, "a run used the build file itself")
                src = next(p for p in builds if p.name == exe.name and
                           p.parent == exe.parent.parent.parent)
                self.assertEqual(data, builds[src], f"{exe} is not a copy of {src}")
            self.assertEqual(len({exe for exe, _ in runs}), len(runs), "a copy was reused")
            self.assertEqual(list(pathlib.Path(d).rglob(pg.PAIR_COPY_DIR)), [],
                             "the copies outlived their step")

    def test_the_baselines_spread_across_its_copies_is_named(self):
        base = {"store-lat-narrow-net-fwd/32/1/1": [{"p50_ns": 220.0}, {"p50_ns": 265.0}],
                "inproc/64/1/1": [{"p50_ns": 100.0}, {"p50_ns": 104.0}]}
        self.assertEqual(pg.placement_spread(base),
                         [("store-lat-narrow-net-fwd/32/1/1", 220.0, 265.0)])

    def test_each_family_runs_its_pairs_back_to_back_abba(self):
        _, seen = self.run_paired(pairs=4)
        fan = [arm for fam, arm in seen if fam == "inproc-fan"]
        self.assertEqual(fan, ["base", "cand", "cand", "base"] * 2)
        first = [fam for fam, _ in seen]
        self.assertEqual(first[:8], ["inproc-fan"] * 8, "one family's pairs are contiguous")
        last_single = max(i for i, (f, _) in enumerate(seen) if f != "inproc-mt")
        first_multi = min(i for i, (f, _) in enumerate(seen) if f == "inproc-mt")
        self.assertLess(last_single, first_multi)

    def test_a_contended_pair_is_dropped_for_its_family_only(self):
        s, _ = self.run_paired({("inproc-fan", 1)}, pairs=4)
        self.assertEqual(len(s["cand"]["inproc/64/1/1"]), 3)
        self.assertEqual(len(s["base"]["inproc/64/1/1"]), 3)
        self.assertEqual(s["dropped"], {"inproc-fan": 1})
        self.assertEqual(s["inconclusive"], [])

    def test_a_gated_family_that_lost_too_many_pairs_is_inconclusive(self):
        lost = {("inproc-fan", i) for i in range(pg.MAX_DROPPED_PAIRS + 1)}
        s, _ = self.run_paired(lost, pairs=8)
        self.assertEqual(len(s["inconclusive"]), 1)
        self.assertIn("inproc-fan", s["inconclusive"][0])

    def test_an_ungated_family_never_makes_the_run_inconclusive(self):
        s, _ = self.run_paired({("fold", i) for i in range(8)}, pairs=8)
        self.assertEqual(s["dropped"]["fold"], 8)
        self.assertEqual(s["inconclusive"], [])

    def test_the_verdict_names_the_inconclusive_family(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = pg.render_verdict([], [], "blocking", None, None, [],
                                   ["inproc-fan: only 5/8 pairs ran clean"])
        self.assertEqual(rc, pg.EXIT_INCONCLUSIVE)
        self.assertIn("? inproc-fan: only 5/8", out.getvalue())
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(pg.render_verdict([], [], "advisory", None, None, [],
                                               ["inproc-fan: x"]), 0)

    def test_single_cpu_defaults_to_the_first_bench_cpu(self):
        with unittest.mock.patch.dict(pg.bc.os.environ, {"BENCH_CPU_SINGLE": ""}):
            self.assertEqual(pg.bc.single_cpu_from_env((3, 4, 5, 6)), (3,))
            self.assertIsNone(pg.bc.single_cpu_from_env(None))
        with unittest.mock.patch.dict(pg.bc.os.environ, {"BENCH_CPU_SINGLE": "5"}):
            self.assertEqual(pg.bc.single_cpu_from_env((3, 4, 5, 6)), (5,))

    def verdict_for(self, cond: "pg.bc.Conditions") -> tuple[int, str]:
        led = pg.bc.Ledger()
        led.add(pg.bc.measure(["./bench_libtracer"], run=lambda *a, **k: ("", "", 0, cond)))
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = pg.render_verdict([], [], "blocking", None, led)
        return rc, buf.getvalue()

    def run_cond(self, own_cpu_s: float, cg_psi: float, multi: bool) -> "pg.bc.Conditions":
        # cg_psi percent of the 10 s window as `some total=` stall microseconds.
        before = pg.bc.Sample(0, 0, 0, None, 0)
        after = pg.bc.Sample(10_000_000_000, 1000, 1000, None, round(cg_psi * 100_000))
        return pg.bc.classify(before, after, own_cpu_s=own_cpu_s, nivcsw=0, cpus=[3, 4, 5, 6],
                              pinned=True, clk_tck=100, score_pressure=not multi)

    def test_a_foreign_intruder_is_contended_on_either_set(self):
        # 12% of the window was someone else's CPU time; the bench slice's psi reads 0.
        for multi in (False, True):
            with self.subTest(multi=multi):
                rc, out = self.verdict_for(self.run_cond(8.8, 0.0, multi))
                self.assertEqual(rc, pg.EXIT_INCONCLUSIVE)
                self.assertIn("foreign", out)

    def test_own_pressure_is_scored_on_single_and_not_on_multi(self):
        rc, out = self.verdict_for(self.run_cond(10.0, 84.4, multi=False))
        self.assertEqual(rc, pg.EXIT_INCONCLUSIVE)
        self.assertIn("psi", out)
        rc, out = self.verdict_for(self.run_cond(10.0, 84.4, multi=True))
        self.assertEqual(rc, 0, out)
        self.assertIn("PERF: PASS", out)



class ShardedSingleThreadedSteps(unittest.TestCase):
    """@brief The single-threaded steps shard across the bench CPUs (#2467).

    Each step runs all of its ABBA pairs, both arms, on ONE CPU of the shard set; the steps
    spread over the set; every MULTI step still runs alone on the whole set, after the last
    sharded one; and the samples come back exactly as an unsharded run returns them.
    """

    FAMILIES = {"inproc-fan": "single", "inproc-mt": "multi", "fold": "single",
                "inproc-borrow": "single", "mixed": "single"}

    def run_paired(self, shard: tuple[int, ...], pairs: int = 4, contended=frozenset()):
        with tempfile.TemporaryDirectory() as d:
            log = pathlib.Path(d) / "runs.log"

            def fake(argv, timeout, score_pressure=True, cpus=None):
                fam = argv[2] if len(argv) > 2 else pathlib.Path(argv[0]).name
                arm = "cand" if "/c/" in argv[0] else "base"
                with log.open("a") as f:
                    f.write(f"{time.monotonic():.6f} {fam} {arm} {','.join(map(str, cpus))}\n")
                time.sleep(0.01)
                n = sum(1 for ln in log.read_text().splitlines() if f" {fam} " in ln)
                row = _row("inproc", 64, 1, 1) if fam == "inproc-fan" else ""
                return _measurement(argv, row + "\n", (fam, (n - 1) // 2) not in contended)
            with unittest.mock.patch.object(pg, "list_families", lambda p: self.FAMILIES), \
                    unittest.mock.patch.object(pg, "timed_run", fake), \
                    unittest.mock.patch.object(pg, "CPUS", (3, 4, 5, 6)), \
                    unittest.mock.patch.object(pg, "CPU_SINGLE", (3,)), \
                    contextlib.redirect_stdout(io.StringIO()):
                fam = GateTimesFamilyByFamily()
                s = pg.paired_samples(fam.bins(pathlib.Path(d), "c"),
                                      fam.bins(pathlib.Path(d), "b"), pairs, shard=shard)
            runs = [ln.split() for ln in log.read_text().splitlines()]
        return s, sorted(runs, key=lambda r: float(r[0]))

    def test_each_step_keeps_one_cpu_and_the_steps_spread(self):
        _, runs = self.run_paired((3, 4, 5, 6))
        by_step: dict[str, set[str]] = {}
        for _t, fam, _arm, cpus in runs:
            by_step.setdefault(fam, set()).add(cpus)
        for fam, cpus in by_step.items():
            self.assertEqual(len(cpus), 1, f"{fam} ran on {cpus}")
        self.assertEqual(by_step["inproc-mt"], {"3,4,5,6"})
        single = {c for f, cs in by_step.items() if f != "inproc-mt" for c in cs}
        self.assertLessEqual(single, {"3", "4", "5", "6"})
        self.assertGreater(len(single), 1, "the single-threaded steps did not spread")

    def test_each_step_stays_abba_on_its_cpu(self):
        _, runs = self.run_paired((3, 4, 5, 6))
        fan = [arm for _t, fam, arm, _c in runs if fam == "inproc-fan"]
        self.assertEqual(fan, ["base", "cand", "cand", "base"] * 2)

    def test_multi_steps_run_alone_after_the_sharded_phase(self):
        _, runs = self.run_paired((3, 4, 5, 6))
        last_single = max(i for i, r in enumerate(runs) if r[1] != "inproc-mt")
        first_multi = min(i for i, r in enumerate(runs) if r[1] == "inproc-mt")
        self.assertLess(last_single, first_multi)

    def test_samples_and_drops_match_an_unsharded_run(self):
        lost = {("inproc-fan", 1)}
        sharded, _ = self.run_paired((3, 4, 5, 6), contended=lost)
        serial, _ = self.run_paired((), contended=lost)
        self.assertEqual(sharded, serial)
        self.assertEqual(len(sharded["cand"]["inproc/64/1/1"]), 3)
        self.assertEqual(sharded["dropped"], {"inproc-fan": 1})

    def test_the_shard_set_is_the_first_n_bench_cpus(self):
        self.assertEqual(pg.shard_cpus((3, 4, 5, 6), "4"), (3, 4, 5, 6))
        self.assertEqual(pg.shard_cpus((3, 4, 5, 6), "2"), (3, 4))
        self.assertEqual(pg.shard_cpus((3, 4, 5, 6), "1"), ())
        self.assertEqual(pg.shard_cpus(None, "4"), (), "an unpinned run never shards")

def _row(mode: str, size: int, fan: int, ep: int) -> str:
    """@brief One 12-column RESULT line for @p mode at the given key."""
    return "\t".join(["RESULT", "libtracer", mode, str(size), str(fan), str(ep),
                      "1000000", "1000000", "0", "200", "300", "210"])


class TwoPhasesMergeToOneRun(unittest.TestCase):
    """@brief #3712: gate-pr runs as a single-threaded job and a multi-threaded job, and the
    verdict merged from their parts is the verdict of one job that measured the same pairs:
    the same rows, figures, conditions and timer line, the same verdict and exit code, and the
    same `--samples-out` and `--regressions-out` files."""

    FAMILIES = {"inproc-fan": "single", "inproc-mt": "multi", "fold": "single"}
    # (family, mode, size, fan, ep, candidate instructions per op at pair i)
    ROWS = [("inproc-fan", "inproc", 64, 1, 1, lambda i: 300.0 + (i % 3) * 0.01),
            ("inproc-fan", "inproc", 64, 1024, 1, lambda i: 9000.0),
            ("fold", "fold-b4", 512, 1, 1, lambda i: 450.0 * 1.2),  # a regression
            ("inproc-mt", "inproc-mt4", 64, 1, 4, lambda i: 800.0 + i),
            ("inproc-mt", "poolalloc-mt1", 64, 1, 1, lambda i: 120.0)]

    def fake(self, argv, timeout, score_pressure=True, cpus=None):
        fam = argv[2] if len(argv) > 2 else pathlib.Path(argv[0]).name
        cand = "/c/" in argv[0]
        n = self.count[(fam, cand)] = self.count.get((fam, cand), 0) + 1
        out = [f"TIMER\ttsc\t2600.000\t{10 + n}\t{len(cpus or (1,))}", "TIMER_EXIT\t2600.000\t1",
               "ALLOC\tpinned\tglibc.malloc.arena_max=1", "CLOCK\t1\t20"]
        for f, mode, size, fan, ep, instr in self.ROWS:
            if f == fam:
                base = instr(0) / 1.2 if mode == "fold-b4" else instr(0)
                v = instr(n) if cand else base
                out += [_row(mode, size, fan, ep),
                        f"RESULT_PMU\tlibtracer\t{mode}\t{size}\t{fan}\t{ep}\t{v}\t{2 * v}\tsample"]
        # One contended attempt in the multi family, so both parts carry a dropped pair.
        clean = not (fam == "inproc-mt" and n == 2)
        m = _measurement(argv, "\n".join(out) + "\n", clean)
        return self.record(m)

    def record(self, m):
        """@brief What the real `timed_run` keeps of a measurement: its ledger entry and its
        timer lines."""
        pg.LEDGER.add(m)
        pg.TIMER_LINES.extend(ln for ln in m.stdout.splitlines() if ln.startswith("TIMER"))
        return m

    def run_gate(self, d: pathlib.Path, argv_tail: list[str]) -> tuple[int, str]:
        self.count = {}
        tc, base = self.bins(d, "c"), self.bins(d, "b")
        argv = ["perf_gate.py", *argv_tail, "--bench", str(tc["main"]),
                "--baseline-bench", str(base["main"]), "--pairs", "4"]
        with unittest.mock.patch.object(sys, "argv", argv), \
                unittest.mock.patch.object(pg, "CPUS", (3, 4, 5, 6)), \
                unittest.mock.patch.object(pg, "CPU_SINGLE", (3,)), \
                unittest.mock.patch.object(pg, "LEDGER", pg.bc.Ledger()), \
                unittest.mock.patch.object(pg, "CLOCK_FLOORS", []), \
                unittest.mock.patch.object(pg, "ALLOC_STATES", []), \
                unittest.mock.patch.object(pg, "TIMER_LINES", []), \
                unittest.mock.patch.object(pg, "BENCH_ERRORS", []), \
                unittest.mock.patch.object(pg, "REGRESSED", []), \
                unittest.mock.patch.object(pg, "COUNTER_UNAVAILABLE", []), \
                unittest.mock.patch.object(pg, "INSTR_PINS", {}), \
                unittest.mock.patch.object(pg, "list_families", lambda p: self.FAMILIES), \
                unittest.mock.patch.object(pg, "timed_run", self.fake), \
                unittest.mock.patch.object(pg, "lkv_ratio_report_paired",
                                           lambda *a: print("  lkv-alloc S=64 reported")), \
                unittest.mock.patch.object(pg, "mem_ratchet",
                                           lambda *a: print("  memory ratchet ran") or
                                           ["mem: one fail"]), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            rc = pg.main()
        return rc, out.getvalue()

    def bins(self, root: pathlib.Path, tag: str) -> dict:
        return GateTimesFamilyByFamily.bins(self, root, tag)

    def verdict_text(self, out: str) -> str:
        """@brief A run's verdict: from the header line on (the progress lines before it are
        how a phase got there, printed live by the job that timed it)."""
        return out[out.index("Per-loop perf gate"):]

    def test_the_merged_verdict_is_the_one_job_verdict(self):
        with tempfile.TemporaryDirectory() as d:
            d = pathlib.Path(d)
            one = {k: d / f"one-{k}.json" for k in ("samples", "reg")}
            rc1, out1 = self.run_gate(d, ["--tier", "blocking", "--samples-out",
                                          str(one["samples"]), "--regressions-out",
                                          str(one["reg"])])
            rcs = {}
            for ph in ("multi", "single"):  # the order the jobs ran in does not matter
                rcs[ph], _ = self.run_gate(d, ["--tier", "blocking", "--phase", ph,
                                               "--part-out", str(d / f"{ph}.json")])
            two = {k: d / f"two-{k}.json" for k in ("samples", "reg")}
            argv = ["perf_gate.py", "merge", "--tier", "blocking", "--part",
                    str(d / "multi.json"), "--part", str(d / "single.json"), "--samples-out",
                    str(two["samples"]), "--regressions-out", str(two["reg"])]
            with unittest.mock.patch.object(sys, "argv", argv), \
                    unittest.mock.patch.object(pg, "LEDGER", pg.bc.Ledger()), \
                    unittest.mock.patch.object(pg, "REGRESSED", []), \
                    unittest.mock.patch.object(pg, "INSTR_PINS", {}), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                rc2 = pg.main()
            out2 = out.getvalue()
            for k in one:
                self.assertEqual(json.loads(one[k].read_text()), json.loads(two[k].read_text()), k)
        self.assertEqual(rc1, 1, out1)  # fold-b4 regressed, and the memory ratchet failed
        self.assertEqual(rc2, rc1)
        self.assertEqual(self.verdict_text(out2), self.verdict_text(out1))
        for needle in ("fold-b4/512/1/1", "inproc-mt4/64/1/4", "inproc/64/1/1",
                       "lkv-alloc S=64 reported", "memory ratchet ran", "mem: one fail",
                       "timer tsc reference rate", "PERF: FAIL"):
            self.assertIn(needle, out2)
        # Each phase judged its own part: the single phase holds the regression and the memory
        # fail, so it is red and a re-run of failed jobs re-measures it; the multi phase is green.
        self.assertEqual(rcs, {"single": 1, "multi": 0})

    def test_a_merge_refuses_parts_that_are_not_one_of_each_phase(self):
        with tempfile.TemporaryDirectory() as d:
            d = pathlib.Path(d)
            self.run_gate(d, ["--tier", "blocking", "--phase", "single", "--part-out",
                              str(d / "s.json")])
            self.run_gate(d, ["--tier", "advisory", "--phase", "multi", "--part-out",
                              str(d / "m.json")])
            for parts, tier in (([d / "s.json", d / "s.json"], "blocking"),
                                ([d / "s.json"], "blocking"),
                                ([d / "s.json", d / "m.json"], "blocking")):
                args = ["merge", "--tier", tier, *[x for f in parts for x in ("--part", str(f))]]
                with self.subTest(parts=[f.name for f in parts]), \
                        contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(pg.merge(args[1:]), 2)

    def test_the_verdict_takes_parts_from_this_attempt_only(self):
        """A run keeps an earlier attempt's artifacts, so a bench job that died before writing
        its part would leave the old one to be merged. The verdict therefore also needs both
        jobs' `part` output, which comes from each job's latest execution."""
        wf = (pathlib.Path(__file__).resolve().parents[2] / ".github/workflows/perf.yml").read_text()
        jobs = {}
        for name in ("gate-pr-st", "gate-pr-mt", "gate-pr"):
            body = wf.split(f"\n  {name}:\n", 1)[1]
            jobs[name] = body.split("\n  # ---", 1)[0].split("\n\n  gate-pr", 1)[0]
        for name in ("gate-pr-st", "gate-pr-mt"):
            with self.subTest(job=name):
                self.assertIn("      part: ${{ steps.part.outputs.part }}", jobs[name])
                self.assertIn('echo "part=written" >>"$GITHUB_OUTPUT"', jobs[name])
        check = jobs["gate-pr"].split("- name: Check both phases measured", 1)[1]
        check = check.split("\n      - ", 1)[0]
        self.assertIn("ST_PART: ${{ needs.gate-pr-st.outputs.part }}", check)
        self.assertIn("MT_PART: ${{ needs.gate-pr-mt.outputs.part }}", check)
        self.assertIn('[ "$wrote" = written ]', check)

    def test_a_phase_times_only_its_own_steps(self):
        with tempfile.TemporaryDirectory() as d:
            self.run_gate(pathlib.Path(d), ["--tier", "blocking", "--phase", "multi",
                                            "--part-out", str(pathlib.Path(d) / "m.json")])
            self.assertEqual({f for f, _ in self.count}, {"inproc-mt"})
            part = json.loads((pathlib.Path(d) / "m.json").read_text())
        self.assertEqual(part["pre"], "")   # the lkv report is the single phase's
        self.assertEqual(part["post"], "")  # and so is the memory ratchet
        self.assertEqual(part["fails"], [])
        self.assertEqual(sorted(part["samples"]["cand"]),
                         ["inproc-mt4/64/1/4", "poolalloc-mt1/64/1/1"])


class MissingGatedKeysFail(unittest.TestCase):
    """@brief #1847: a gated key nobody emits must FAIL, never read as "not gated".

    The two demux points were keyed `/79/` after RFC-0018 shrank the frame to 61 B, so for
    seven weeks neither arm emitted them and every run printed "absent from one arm — not
    gated" over a PASS. These pin the re-key against the bench source and make an absent
    key fail in both the paired and the legacy path."""

    def sample(self):
        return {"p50_ns": 200.0, "mean_ns": 210.0, "deliv_s": 1.0e6, "instr": 300.0,
                "cycles": 420.0, "pmu": "sample"}

    def gate(self, cand_keys, base_keys):
        fake = {"cand": {k: [self.sample() for _ in range(4)] for k in cand_keys},
                "base": {k: [self.sample() for _ in range(4)] for k in base_keys}}
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            fails, _ = pg.gate_paired({}, {}, 4, {}, fake)
        return fails, out.getvalue()

    def keys(self):
        return [f"{m}/{s}/{f}/{e}" for (_b, m, s, f, e) in pg.POINTS]

    def test_demux_points_match_the_frame_the_bench_emits(self):
        """The bench reports `frame.size()`, 61 B for the packed-PATH FWD frame since
        1fe92124 (main's history records `fwd-demux-fixed 61B/...`); pin both the size and
        the mode names the bench source emits."""
        demux = [(m, s) for (b, m, s, _f, _e) in pg.POINTS if b == "demux"]
        # The frame-keyed rows carry the frame size; the `fwd-demux-value` ladder row
        # (#1806) is keyed by its payload, so it is pinned separately.
        frame_keyed = [(m, s) for (m, s) in demux if m != "fwd-demux-value"]
        self.assertEqual(frame_keyed, [("fwd-demux-fixed", 61), ("fwd-demux-scan", 61)])
        self.assertEqual([x for x in demux if x[0] == "fwd-demux-value"],
                         [("fwd-demux-value", 16384)])
        src = (pg.HERE / "bench_forward_demux.cpp").read_text()
        self.assertIn('run_point(n, 1, "fwd-demux-fixed")', src)
        self.assertIn('run_point(n, n, "fwd-demux-scan")', src)
        self.assertIn('run_point(1, 1, "fwd-demux-value", p,', src)

    def test_every_point_present_passes(self):
        fails, _ = self.gate(self.keys(), self.keys())
        self.assertEqual(fails, [])

    def test_a_key_absent_from_both_arms_fails_loudly(self):
        k = "fwd-demux-fixed/61/1/1"
        present = [x for x in self.keys() if x != k]
        fails, out = self.gate(present, present)
        self.assertEqual(len(fails), 1)
        self.assertTrue(fails[0].startswith(k))
        self.assertIn("::error::", out)
        # The cliff family's own "not emitted ... not gated" line is about a different
        # family; the absent gated key must never be the one read as not gated.
        self.assertNotIn("absent from one arm", out)

    def test_a_key_absent_from_the_candidate_only_fails(self):
        k = "fwd-demux-scan/61/64/64"
        fails, _ = self.gate([x for x in self.keys() if x != k], self.keys())
        self.assertEqual([f.split()[0] for f in fails], [k])

    def test_a_key_absent_from_the_baseline_only_is_not_gated(self):
        k = "eptype-stream/64/1/1"  # a point the baseline build predates
        fails, out = self.gate(self.keys(), [x for x in self.keys() if x != k])
        self.assertEqual(fails, [])
        self.assertIn("not gated", out)

    def test_multi_rows_on_a_small_host_are_not_failed(self):
        present = [x for x in self.keys() if x not in pg.MAY_BE_ABSENT]
        fails, _ = self.gate(present, present)
        self.assertEqual(fails, [])

    def test_a_multi_row_the_baseline_has_but_the_candidate_dropped_fails(self):
        k = sorted(pg.MAY_BE_ABSENT)[0]
        fails, _ = self.gate([x for x in self.keys() if x != k], self.keys())
        self.assertEqual([f.split()[0] for f in fails], [k])

    def test_the_old_79_byte_rows_do_not_satisfy_the_gate(self):
        """The exact input of the seven-week gap: the bench emits 61 B rows only."""
        transcript = "\n".join([_row("fwd-demux-fixed", 61, 1, 1),
                                 _row("fwd-demux-scan", 61, 64, 64)]) + "\n"
        with tempfile.TemporaryDirectory() as d:
            p = pathlib.Path(d) / "bench_forward_demux"
            p.write_text("")
            with unittest.mock.patch.object(pg, "timed_run",
                                            lambda a, *_x, **_k: _measurement(a, transcript)):
                rows = pg.run_bench_once(p)
        for (b, m, s, f, e) in pg.POINTS:
            if b == "demux" and m != "fwd-demux-value":  # payload-keyed ladder row (#1806)
                self.assertIsNotNone(pg.metric(rows, m, s, f, e), m)
        self.assertIsNone(pg.metric(rows, "fwd-demux-fixed", 79, 1, 1))
        self.assertIsNone(pg.metric(rows, "fwd-demux-scan", 79, 64, 64))

class InstructionGate(unittest.TestCase):
    """@brief #3559: the gate decides on instructions per operation, and nothing else.

    ns and cycles are reported beside the count and never decide; a counter that could not be
    read makes the verdict INCONCLUSIVE, never a fall-back to time."""

    KEY = "inproc/64/1/1"

    def keys(self):
        return [f"{m}/{s}/{f}/{e}" for (_b, m, s, f, e) in pg.POINTS]

    def arm(self, instr=300.0, p50=200.0, cycles=420.0, pmu="sample", jitter=0.0):
        return [{"p50_ns": p50, "mean_ns": p50 + 10, "deliv_s": 1.0e6, "instr": instr + i * jitter,
                 "cycles": cycles, "pmu": pmu} for i in range(8)]

    def gate(self, cand_over=None, base_over=None, null=None):
        fake = {"cand": {k: self.arm() for k in self.keys()},
                "base": {k: self.arm() for k in self.keys()}}
        fake["cand"].update(cand_over or {})
        fake["base"].update(base_over or {})
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            fails, inconclusive = pg.gate_paired({}, {}, 8, {} if null is None else null, fake)
        return fails, inconclusive, out.getvalue()

    def test_identical_counts_pass(self):
        fails, inc, out = self.gate()
        self.assertEqual((fails, inc), ([], []))
        self.assertIn("DECIDES", out)
        self.assertIn("reported", out)

    def test_more_instructions_than_the_threshold_fail(self):
        fails, _, _ = self.gate({self.KEY: self.arm(instr=309.0)})  # +3% over the unbanked 2%
        self.assertEqual(len(fails), 1)
        self.assertTrue(fails[0].startswith(f"{self.KEY} instructions per op"), fails)

    def test_a_banked_row_takes_its_a_a_threshold(self):
        null = {self.KEY: {"instr": 0.0001}}  # tight A/A: the floor applies
        self.assertEqual(pg.instr_factor(self.KEY, null), (1 + pg.INSTR_FLOOR, "A/A"))
        self.assertEqual(pg.instr_factor(self.KEY, {self.KEY: {"instr": 0.01}})[0],
                         1 + pg.INSTR_K * 0.01)
        self.assertEqual(pg.instr_factor("x/1/1/1", {}), (1 + pg.INSTR_UNBANKED, "unbanked"))
        fails, _, _ = self.gate({self.KEY: self.arm(instr=303.0)}, null=null)  # +1% > 0.5%
        self.assertEqual(len(fails), 1)

    def test_a_wide_a_a_spread_plus_a_real_regression_never_passes(self):
        """A 7% A/A spread would derive x1.21 and pass +20%; past the 2% cap the row is
        UNJUDGEABLE instead: INCONCLUSIVE, never a PASS, and the threshold is not widened."""
        null = {self.KEY: {"instr": 0.07}}
        self.assertEqual(pg.instr_factor(self.KEY, null), (None, "unjudgeable"))
        fails, inc, _ = self.gate({self.KEY: self.arm(instr=360.0)}, null=null)  # +20%
        self.assertEqual(fails, [])
        self.assertEqual(len(inc), 1)
        self.assertIn("UNJUDGEABLE", inc[0])
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pg.render_verdict(fails, [], "blocking", inconclusive=inc),
                             pg.EXIT_INCONCLUSIVE)
        # at the cap it is still judged, and +20% fails
        fails, inc, _ = self.gate({self.KEY: self.arm(instr=360.0)},
                                  null={self.KEY: {"instr": pg.INSTR_CAP}})
        self.assertEqual((len(fails), inc), (1, []))

    def test_a_report_only_row_past_the_cap_is_named_not_judged(self):
        key = "poolalloc-mt4/64/1/1"
        self.assertIn(key, pg.INSTR_REPORT_ONLY)
        fails, inc, out = self.gate({key: self.arm(instr=360.0)}, null={key: {"instr": 0.07}})
        self.assertEqual((fails, inc), ([], []))
        self.assertIn("reported only", out)

    def test_a_report_only_row_the_bank_lacks_is_named_not_judged(self):
        key = "poolalloc-mt2/64/1/1"
        self.assertIn(key, pg.INSTR_REPORT_ONLY)
        fails, inc, out = self.gate({key: self.arm(instr=360.0)}, null={})
        self.assertEqual((fails, inc), ([], []))
        self.assertIn("reported only", out)

    def test_a_re_pin_accepts_its_cost_and_only_its_cost(self):
        """An accepted cost (instr_pins.json) widens that row's threshold by its ratio: +6%
        passes under a x1.06 pin, +9% still fails, and the pinned run says so."""
        pins = {self.KEY: {"ratio": 1.06, "reason": "bounds check, #9999"}}
        with unittest.mock.patch.object(pg, "INSTR_PINS", pins):
            fails, inc, out = self.gate({self.KEY: self.arm(instr=318.0)})  # +6%
            self.assertEqual((fails, inc), ([], []))
            self.assertIn("pin x1.060", out)
            fails, _, _ = self.gate({self.KEY: self.arm(instr=327.0)})  # +9%
            self.assertEqual(len(fails), 1)
            _, _, out = self.gate()  # main already carries the cost
            self.assertIn("pin UNSPENT", out)
        with unittest.mock.patch.object(pg, "INSTR_PINS", {"instr S=985": {"ratio": 1.5,
                                                                         "reason": "r"}}), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pg.instr_gate({985: 14000}, {985: 10000}), [])
            self.assertEqual(len(pg.instr_gate({985: 16000}, {985: 10000})), 1)

    def test_a_pin_spends_once_a_second_cost_on_the_same_row_fails(self):
        """PR A lands +6% under a x1.06 pin; PR B adds another +6% without touching the pin.
        Against B's baseline (A merged), whose instr_pins.json already carries the pin, it is
        spent: 10600 -> 11236 fails. A pin raised over the baseline's spends the increase."""
        pin = {"instr S=985": {"ratio": 1.06, "reason": "A's cost"}}
        self.assertEqual(pg.spendable_pins(pin, pin), {})
        self.assertEqual(pg.spendable_pins(pin, {}), pin)
        raised = {"instr S=985": {"ratio": 1.06 * 1.06, "reason": "B's cost"}}
        self.assertAlmostEqual(pg.spendable_pins(raised, pin)["instr S=985"]["ratio"], 1.06)
        with unittest.mock.patch.object(pg, "INSTR_PINS", pg.spendable_pins(pin, pin)), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(len(pg.instr_gate({985: 1123600}, {985: 1060000})), 1)
        with unittest.mock.patch.object(pg, "INSTR_PINS", pg.spendable_pins(pin, {})), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pg.instr_gate({985: 1060000}, {985: 1000000}), [])

    def test_main_reads_the_baseline_trees_own_pins(self):
        """main() narrows the candidate's pins to the ones the baseline tree lacks."""
        pin = {"rows": {self.KEY: {"ratio": 1.06, "reason": "A's cost"}}}
        with tempfile.TemporaryDirectory() as d:
            tree = pathlib.Path(d)
            (tree / "build").mkdir()
            (tree / "instr_pins.json").write_text(json.dumps(pin))
            seen = {}

            def gate(*_a, **_k):
                seen.update(pg.INSTR_PINS)
                return [], []
            argv = ["perf_gate.py", "--tier", "advisory",
                    "--baseline-bench", str(tree / "build" / "bench_libtracer")]
            with unittest.mock.patch.object(sys, "argv", argv), \
                    unittest.mock.patch.object(pg, "INSTR_PINS", dict(pin["rows"])), \
                    unittest.mock.patch.object(pg, "lkv_ratio_report_paired"), \
                    unittest.mock.patch.object(pg, "paired_samples", return_value={}), \
                    unittest.mock.patch.object(pg, "gate_paired", side_effect=gate), \
                    unittest.mock.patch.object(pg, "mem_ratchet", return_value=[]), \
                    unittest.mock.patch.object(pg, "print_conditions"), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                pg.main()
        self.assertEqual(seen, {})
        self.assertIn("already in the baseline, so spent", out.getvalue())

    def test_the_committed_pin_file_loads(self):
        self.assertIsInstance(pg.load_instr_pins(), dict)

    def test_time_and_cycles_never_decide(self):
        """Twice the ns and twice the cycles at the same count: reported, not failed."""
        fails, inc, out = self.gate({self.KEY: self.arm(p50=400.0, cycles=840.0)})
        self.assertEqual((fails, inc), ([], []))
        self.assertIn("x2.0000  reported", out)

    def test_fewer_instructions_never_fail(self):
        fails, _, _ = self.gate({self.KEY: self.arm(instr=200.0)})
        self.assertEqual(fails, [])

    def test_an_unavailable_counter_is_inconclusive(self):
        for side in ("cand", "base"):
            over = {self.KEY: self.arm(pmu="unavailable")}
            fails, inc, _ = (self.gate(over) if side == "cand" else self.gate(None, over))
            self.assertEqual(fails, [], side)
            self.assertEqual(len(inc), 1, side)
            self.assertIn("instruction counter could not be", inc[0])

    def test_an_unavailable_counter_makes_the_blocking_verdict_inconclusive(self):
        _, inc, _ = self.gate({k: self.arm(pmu="unavailable") for k in self.keys()})
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = pg.render_verdict([], [], "blocking", None, None, [], inc)
        self.assertEqual(rc, pg.EXIT_INCONCLUSIVE)
        self.assertIn("PERF: INCONCLUSIVE", out.getvalue())
        self.assertNotIn("PERF: PASS", out.getvalue())

    def test_a_candidate_without_a_count_fails(self):
        fails, _, _ = self.gate({self.KEY: self.arm(pmu=None)})
        self.assertEqual(len(fails), 1)
        self.assertIn("printed no instruction count", fails[0])

    def test_a_baseline_that_predates_the_count_is_not_gated(self):
        for over in ({self.KEY: self.arm(pmu=None)}, {self.KEY: self.arm(pmu="threads")}):
            fails, inc, out = self.gate(None, over)
            self.assertEqual((fails, inc), ([], []))
            self.assertIn("not gated", out.split(self.KEY)[1])

    def test_host_served_cliff_sizes_are_reported_not_judged(self):
        big, small = "cliff-alloc-heap/65584/1/1", "cliff-alloc-heap/1024/1/1"
        fails, _, out = self.gate({big: self.arm(instr=660.0), small: self.arm()},
                                  {big: self.arm(instr=475.0), small: self.arm()})
        self.assertEqual(fails, [])
        self.assertIn("host's malloc", out)
        fails, _, _ = self.gate({small: self.arm(instr=400.0)}, {small: self.arm()})
        self.assertEqual(len(fails), 1)

    def test_pmu_lines_parse_and_attach_to_their_row(self):
        transcript = ("RESULT\tlibtracer\tinproc\t64\t1\t1\t1\t1\t0\t200\t300\t210\n"
                      "RESULT_PMU\tlibtracer\tinproc\t64\t1\t1\t312.500\t401.250\tsample\n"
                      "RESULT_STORE_LAT\t0\tA\tNARROW\tfull\t300500\t0\t310000\t256\t128\n"
                      "RESULT_PMU\tlibtracer\tstore-lat-NARROW-full\t32\t1\t1\t-1\t-1\tunavailable\n")
        rows = pg.parse_rows(transcript)
        v = pg.metric(rows, "inproc", 64, 1, 1)
        self.assertEqual((v["instr"], v["cycles"], v["pmu"]), (312.5, 401.25, "sample"))
        self.assertEqual(pg.metric(rows, "store-lat-narrow-full", 32, 1, 1)["pmu"], "unavailable")
        self.assertNotIn("instr", pg.metric(rows, "store-lat-narrow-full", 32, 1, 1))

    def test_bank_null_writes_spreads_and_a_table(self):
        with tempfile.TemporaryDirectory() as d:
            f = pathlib.Path(d) / "aa.json"
            f.write_text(json.dumps({"cand": {self.KEY: self.arm(jitter=0.3)},
                                     "base": {self.KEY: self.arm()}}))
            out_f = pathlib.Path(d) / "instr_null.json"
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = pg.bank_null(["--samples", str(f), "--out", str(out_f)])
            self.assertEqual(rc, 0)
            banked = json.loads(out_f.read_text())["rows"]
        self.assertAlmostEqual(banked[self.KEY]["instr"], 2.1 / 300, places=5)
        self.assertIn(f"| `{self.KEY}` | 8 |", out.getvalue())

    def test_the_gate_blocks_only_on_the_self_hosted_bench_host(self):
        """A hosted VM has no PMU: its gate leg runs advisory, so a missing counter there is
        an INCONCLUSIVE that exits 0, while the bench host's stays blocking (#3559)."""
        wf = (pathlib.Path(__file__).resolve().parents[2] / ".github/workflows/perf.yml").read_text()
        self.assertIn("GATE_TIER: ${{ runner.environment == 'self-hosted' && 'blocking' || 'advisory' }}", wf)
        self.assertIn('perf_gate.py --tier "$GATE_TIER"', wf)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pg.render_verdict([], [], "advisory",
                                               inconclusive=["inproc/64/1/1: no counter"]), 0)
            self.assertEqual(pg.render_verdict([], [], "blocking",
                                               inconclusive=["inproc/64/1/1: no counter"]),
                             pg.EXIT_INCONCLUSIVE)

    def test_the_fwd_instruction_ratchet_with_no_rows_is_inconclusive(self):
        with unittest.mock.patch.object(pg, "COUNTER_UNAVAILABLE", []), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pg.instr_gate({}, {}), [])
            self.assertEqual(len(pg.COUNTER_UNAVAILABLE), 1)

    def test_no_baseline_binary_refuses(self):
        with unittest.mock.patch.object(sys, "argv", ["perf_gate.py", "--tier", "blocking"]), \
                contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(pg.main(), 2)

    def test_every_timed_row_prints_its_counts(self):
        """bench_common.hpp: both RESULT emitters print the row's RESULT_PMU line, and the
        batch and sample loops count; the store sweep prints its own."""
        src = (pg.HERE / "bench_common.hpp").read_text()
        self.assertEqual(src.count("emit_pmu(system, mode, size_bytes, fanout, endpoints,"), 2)
        # time_batches, time_staged_batches, and a counted build's count_batch (soft_count.py)
        self.assertEqual(src.count('"window")'), 3)
        self.assertIn('"sample")', src)
        self.assertIn("bench::emit_pmu(", (pg.HERE / "bench_store_sweep.cpp").read_text())

    def test_tsc_ticks_are_never_called_cycles(self):
        for name in ("bench_common.hpp", "perf_gate.py", "host_guard.py"):
            text = (pg.HERE / name).read_text().lower()
            self.assertNotRegex(text, r"tsc (cycles|clock cycles)|cycles of the tsc", name)


class EveryCountedRowIsAccountedFor(unittest.TestCase):
    """@brief #3674: a row the gate's binaries count is gated, a ladder sibling of a gated row,
    or listed report-only with why; anything else fails the gate by name.

    `poolalloc-mt1` and `poolalloc-mt2` were counted and banked for weeks and judged by
    nothing, so `poolalloc-mt1` moved x6.3 without a gate, ratchet or issue saying so."""

    @staticmethod
    def row(mode, size=64, fan=1, ep=1):
        return ("pmu", mode, size, fan, ep, 100.0, 50.0, "sample")

    def test_the_pool_rows_at_one_and_two_workers_are_gated(self):
        keys = {f"{m}/{s}/{f}/{e}" for (_b, m, s, f, e) in pg.POINTS}
        self.assertLessEqual({"poolalloc-mt1/64/1/1", "poolalloc-mt2/64/1/1"}, keys)
        # two workers need two CPUs; one worker runs on any host, so its row must be there
        self.assertIn("poolalloc-mt2/64/1/1", pg.MAY_BE_ABSENT)
        self.assertNotIn("poolalloc-mt1/64/1/1", pg.MAY_BE_ABSENT)

    def test_gated_ladder_and_listed_rows_are_accounted_for(self):
        rows = [self.row("inproc"), self.row("inproc", 4096),  # gated, ladder sibling
                self.row("poolalloc-mt1"), self.row("poolalloc-mt8"),  # gated, listed
                self.row("heapalloc-mt1"), self.row("inproc-batch", 1024),  # listed
                self.row("cliff-alloc-pool", 985),  # allocator-cliff row
                ("inproc-new", 64, 1, 1, 1.0, 2.0, 3.0)]  # a timed row, no count: not ours
        self.assertEqual(pg.unaccounted(rows), set())

    def test_a_new_counted_row_fails_the_gate_by_name(self):
        self.assertEqual(pg.unaccounted([self.row("inproc-new")]), {"inproc-new/64/1/1"})
        fake = {"cand": {}, "base": {}, "unaccounted": {"inproc-new/64/1/1"}}
        with contextlib.redirect_stdout(io.StringIO()):
            fails, _ = pg.gate_paired({}, {}, 8, {}, fake)
        self.assertEqual([f for f in fails if "inproc-new" in f and "REPORT_ONLY_MODES" in f],
                         [f for f in fails if "inproc-new" in f])
        self.assertTrue(any("inproc-new/64/1/1" in f for f in fails), fails)

    def test_a_step_collects_the_candidate_rows_only(self):
        """pair_step records what the candidate counted: a row only the baseline prints is a
        row the PR deleted, which is not this check's business."""
        step = pg.Step("fam", "main", {0: (), 1: ()}, None, True)
        out = {"cand": "RESULT_PMU\tlibtracer\tinproc-new\t64\t1\t1\t1\t1\tsample\n",
               "base": "RESULT_PMU\tlibtracer\tinproc-old\t64\t1\t1\t1\t1\tsample\n"}
        bins = {"cand": {"main": pathlib.Path("/c")}, "base": {"main": pathlib.Path("/b")}}

        def run(exe, _step, idx):
            return pg.parse_rows(out["cand" if idx == 0 else "base"]), True

        with unittest.mock.patch.object(pg, "run_step", run), \
                unittest.mock.patch.object(pg, "fresh_copy", lambda src, _n: src):
            got = pg.pair_step(step, {"cand": (0, bins["cand"]), "base": (1, bins["base"])}, 2, 0)
        self.assertEqual(got["unaccounted"], {"inproc-new/64/1/1"})

    def test_every_listed_pattern_is_a_valid_regex_with_a_reason(self):
        for pat, why in pg.REPORT_ONLY_MODES.items():
            re.compile(pat)
            self.assertTrue(why.strip(), pat)


class GatedRowsTimeWhatTheyClaim(unittest.TestCase):
    """@brief #1904: the timing rules every gated binary's source must keep.

    Static checks over the sources, because each rule is about how a row is MEASURED, which
    no transcript shows: a plateau-calibrated batch and a window-calibrated one print the
    same columns, and so do a measured p50 and a bulk rate inverted into one."""

    HERE = pathlib.Path(__file__).resolve().parent
    # `calibrate_batch(`, not `calibrate_batch_for_window(`: the plateau calibrator's batch is
    # a per-execution lottery (bench_common.hpp), so no gated row may be sized by it.
    PLATEAU = re.compile(r"\bcalibrate_batch\s*\(")
    # `Summary{x, x, x...}`: one bulk figure published as a p50, a p99 and a mean.
    TRIPLED = re.compile(r"Summary\s*\w*\s*\{\s*(\w+)\s*,\s*\1\s*,\s*\1\b")

    def gated_sources(self) -> dict[str, str]:
        return {name: (self.HERE / f"{name}.cpp").read_text()
                for name in pg.BENCH_BY_KEY.values()}

    def test_no_gated_binary_uses_the_plateau_calibrator(self):
        for name, src in self.gated_sources().items():
            with self.subTest(binary=name):
                self.assertIsNone(self.PLATEAU.search(src))

    def test_every_gated_binary_records_its_clock_floor(self):
        for name, src in self.gated_sources().items():
            with self.subTest(binary=name):
                self.assertIn("emit_clock_floor()", src)

    def test_no_bench_publishes_one_bulk_figure_three_times(self):
        """Bulk-only rows report ONE metric (the rate); their latency columns are 0."""
        for path in sorted(self.HERE.glob("*.cpp")):
            with self.subTest(source=path.name):
                self.assertIsNone(self.TRIPLED.search(path.read_text()))

    def test_the_rules_catch_what_they_forbid(self):
        self.assertIsNotNone(self.PLATEAU.search("const auto b = calibrate_batch(op);"))
        self.assertIsNone(self.PLATEAU.search("calibrate_batch_for_window(op)"))
        self.assertIsNotNone(self.TRIPLED.search("Latency::Summary lat{ns, ns, ns};"))
        self.assertIsNotNone(self.TRIPLED.search("Summary{q, q, q, q, q, n, ok}"))
        self.assertIsNone(self.TRIPLED.search("Summary{p50, p99, mean}"))


class StoreLatencyRowsAreGated(unittest.TestCase):
    """@brief #1869: bench_store_sweep's `RESULT_STORE_LAT` rows reach the gate as POINTS.

    They were banked and charted, never gated, so a store read or write that got slower
    merged with the gate silent. These pin the parser, the key shape, the profiles and legs
    covered, the missing-key rule and the absence of a clock-tick guard on batch rows."""

    TRANSCRIPT = ("# RESULT_STORE_LAT round tag arm leg p50ps p99ps meanps n batch\n"
                  "RESULT_STORE_LAT\t0\tA\tNARROW\tgraph-read\t300500\t490000\t310000"
                  "\t256\t128\n"
                  "RESULT_STORE_LAT\t0\tA\tWIDE\tgraph-write\t77125\t110000\t80000"
                  "\t256\t256\n")

    def rows(self) -> list[tuple]:
        with tempfile.TemporaryDirectory() as d:
            p = pathlib.Path(d) / "bench_store_sweep"
            p.write_text("")
            with unittest.mock.patch.object(pg, "timed_run",
                                            lambda a, *_x, **_k: _measurement(a, self.TRANSCRIPT)):
                return pg.run_bench_once(p)

    def test_rows_parse_to_point_keys_with_p50_only(self):
        rows = self.rows()
        v = pg.metric(rows, "store-lat-narrow-graph-read", 32, 1, 1)
        self.assertEqual(v, {"p50_ns": 300.5, "deliv_s": 0.0, "mean_ns": 0.0, "pmu": None})
        self.assertEqual(pg.metric(rows, "store-lat-wide-graph-write", 32, 1, 1)["p50_ns"],
                         77.125)

    def test_every_leg_is_gated_on_a_narrow_and_a_wide_profile(self):
        store = {m for (b, m, _s, _f, _e) in pg.POINTS if b == "store"}
        for profile in ("narrow", "wide"):
            for leg in ("net-fwd", "graph-write", "graph-read", "full"):
                self.assertIn(f"store-lat-{profile}-{leg}", store)
        src = (pg.HERE / "bench_store_sweep.cpp").read_text()
        for leg in ("net-fwd", "graph-write", "graph-read", "full"):
            self.assertIn(f'"{leg}"', src, f"bench_store_sweep no longer names leg {leg}")
        self.assertEqual(pg.BENCH_BY_KEY["store"], "bench_store_sweep")

    def test_every_gate_build_step_builds_every_gated_binary(self):
        """A binary the workflow does not build is a missing key on every run (#1847): each
        `cmake --build` step that builds `bench_libtracer` for the gate builds them all."""
        wf = pg.HERE.parent.parent / ".github" / "workflows" / "perf.yml"
        if not wf.exists():
            self.skipTest(f"{wf} not present")
        steps = re.findall(r"cmake --build [^\n]*--target bench_libtracer(?:[^\n]*\\\n)*[^\n]*",
                           wf.read_text())
        self.assertGreaterEqual(len(steps), 4)
        for step in steps:
            for name in pg.BENCH_BY_KEY.values():
                self.assertIn(name, step, f"perf.yml builds without {name}: {step}")

    def test_value_bytes_match_the_workload(self):
        """The row does not print its value size; the key's size is the header's constant."""
        hdr = (pg.HERE / "store_sweep_node.hpp").read_text()
        m = re.search(r"kValueBytes\s*=\s*(\d+)", hdr)
        self.assertIsNotNone(m)
        self.assertEqual(int(m.group(1)), pg.STORE_LAT_VALUE_BYTES)
        for (b, _m, s, _f, _e) in pg.POINTS:
            if b == "store":
                self.assertEqual(s, pg.STORE_LAT_VALUE_BYTES)

    def test_a_missing_store_key_fails(self):
        keys = [f"{m}/{s}/{f}/{e}" for (_b, m, s, f, e) in pg.POINTS]
        k = "store-lat-wide-graph-read/32/1/1"
        sample = {"p50_ns": 300.0, "mean_ns": 0.0, "deliv_s": 0.0, "instr": 900.0,
                  "cycles": 1200.0, "pmu": "window"}
        fake = {"cand": {x: [dict(sample) for _ in range(4)] for x in keys if x != k},
                "base": {x: [dict(sample) for _ in range(4)] for x in keys}}
        with contextlib.redirect_stdout(io.StringIO()):
            fails, _ = pg.gate_paired({}, {}, 4, {}, fake)
        self.assertEqual([f.split()[0] for f in fails], [k])

class NonZeroBenchExitIsInconclusive(unittest.TestCase):
    """@brief #1847: a bench that exited non-zero makes the verdict INCONCLUSIVE.

    Its partial transcript used to drop rows into "not gated" and the gate printed PASS
    over a crash. A non-zero exit is not a verdict on the code, so it is neither PASS nor
    FAIL: the blocking tier exits `EXIT_INCONCLUSIVE`, the advisory tier 0."""

    def timed_with_rc(self, rc: int, stderr: str = "boom") -> list[str]:
        errors: list[str] = []
        fake = pg.bc.Measurement(["./bench_forward_demux"], "", stderr, rc, [])
        with unittest.mock.patch.object(pg.bc, "measure", lambda *a, **k: fake), \
                unittest.mock.patch.object(pg, "LEDGER", unittest.mock.Mock(add=lambda m: m)), \
                unittest.mock.patch.object(pg, "BENCH_ERRORS", errors), \
                contextlib.redirect_stdout(io.StringIO()):
            pg.timed(["./bench_forward_demux"], timeout=1)
        return errors

    def test_timed_records_a_non_zero_exit(self):
        self.assertEqual(self.timed_with_rc(134), ["bench_forward_demux exited 134"])

    def test_timed_records_nothing_on_success(self):
        self.assertEqual(self.timed_with_rc(0), [])

    def test_a_refused_timer_is_named_and_inconclusive_never_pass(self):
        """A bench whose TSC failed verification exits `EXIT_CLOCK_REFUSED` with no figure:
        the gate names the refusal and the verdict is INCONCLUSIVE in both tiers."""
        why = "BENCH_CLOCK_REFUSED the TSC reference rate drifted (whole run, calibrated, GHz)"
        errors = self.timed_with_rc(pg.EXIT_CLOCK_REFUSED, f"{why}\n")
        self.assertEqual(errors, [f"bench_forward_demux refused its timer ({why})"])
        for tier, code in (("blocking", pg.EXIT_INCONCLUSIVE), ("advisory", 0)):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = pg.render_verdict([], [], tier, None, pg.bc.Ledger(), errors)
            self.assertEqual(rc, code)
            self.assertIn("PERF: INCONCLUSIVE", out.getvalue())
            self.assertNotIn("PERF: PASS", out.getvalue())
            self.assertIn("refused its timer", out.getvalue())

    def test_a_calibrated_run_without_its_exit_recheck_is_inconclusive(self):
        """A process that printed TIMER and exited 0 without TIMER_EXIT is not trusted."""
        errors: list[str] = []
        fake = pg.bc.Measurement(["./b"], "TIMER\ttsc\t2600.000\t40\t1\nRESULT\tx\n", "", 0, [])
        with unittest.mock.patch.object(pg.bc, "measure", lambda *a, **k: fake), \
                unittest.mock.patch.object(pg, "LEDGER", unittest.mock.Mock(add=lambda m: m)), \
                unittest.mock.patch.object(pg, "BENCH_ERRORS", errors), \
                unittest.mock.patch.object(pg, "TIMER_LINES", []), \
                contextlib.redirect_stdout(io.StringIO()):
            pg.timed(["./b"], timeout=1)
        self.assertEqual(len(errors), 1)
        self.assertIn("printed no TIMER_EXIT", errors[0])

    def test_the_timer_lines_of_every_execution_reach_the_summary(self):
        """Each timed execution's TIMER/TIMER_EXIT lines are kept for the verdict's summary."""
        lines: list[str] = []
        fake = pg.bc.Measurement(["./b"], "TIMER\ttsc\t2600.000\t40\t4\nRESULT\tx\n"
                                 "TIMER_EXIT\t2600.000\t0\n", "", 0, [])
        with unittest.mock.patch.object(pg.bc, "measure", lambda *a, **k: fake), \
                unittest.mock.patch.object(pg, "LEDGER", unittest.mock.Mock(add=lambda m: m)), \
                unittest.mock.patch.object(pg, "TIMER_LINES", lines), \
                contextlib.redirect_stdout(io.StringIO()):
            pg.timed(["./b"], timeout=1)
        self.assertIn("exit re-check ok in 1/1", pg.hg.timer_line("\n".join(lines)))

    def verdict(self, tier: str, fails: list[str]) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = pg.render_verdict(fails, [], tier, None, pg.bc.Ledger(),
                                   ["bench_forward_demux exited 134"])
        return rc, out.getvalue()

    def test_blocking_tier_is_inconclusive_not_pass(self):
        rc, out = self.verdict("blocking", [])
        self.assertEqual(rc, pg.EXIT_INCONCLUSIVE)
        self.assertIn("PERF: INCONCLUSIVE", out)
        self.assertNotIn("PERF: PASS", out)
        self.assertIn("exited 134", out)

    def test_inconclusive_overrides_the_missing_key_fails(self):
        rc, out = self.verdict("blocking", ["fwd-demux-fixed/61/1/1 not measured: ..."])
        self.assertEqual(rc, pg.EXIT_INCONCLUSIVE)
        self.assertIn("  ? fwd-demux-fixed/61/1/1", out)
        self.assertNotIn("  ! ", out)

    def test_advisory_tier_reports_and_exits_zero(self):
        rc, out = self.verdict("advisory", [])
        self.assertEqual(rc, 0)
        self.assertIn("PERF: INCONCLUSIVE", out)
        self.assertIn("::warning::", out)


class GateArmsAreAligned(unittest.TestCase):
    """@brief #2175: both arms of the PR gate and of the push ratchet build with every function
    aligned to 64 B, so a layout-only shift cannot move a row past its threshold. The flag is
    bench-only: no CMakeLists.txt carries it, so shipped and default builds never see it."""

    ROOT = pathlib.Path(__file__).resolve().parents[2]
    PERF = ROOT / ".github" / "workflows" / "perf.yml"
    # A bench-tree configure; group 1 is its build directory.
    CONFIGURE = re.compile(r"cmake -S \S+ -B (\S+)")
    TIMED_JOBS = ("gate-pr-st", "gate-pr-mt", "ratchet")  # compose-audit builds but times nothing

    def test_the_flag_is_64_byte_function_alignment(self):
        self.assertRegex(self.PERF.read_text(), r"(?m)^  BENCH_CXX_FLAGS: -falign-functions=64$")

    def test_every_timed_arm_configures_with_it(self):
        lines = self.PERF.read_text().splitlines()
        job, seen, arms = None, set(), 0
        for i, line in enumerate(lines):
            head = re.match(r"^  ([a-z][a-z0-9_-]*):$", line)
            if head:
                job, seen = head.group(1), set()
                continue
            m = self.CONFIGURE.search(line)
            if job not in self.TIMED_JOBS or line.lstrip().startswith("#") or not m:
                continue
            if m.group(1) in seen:
                continue  # a re-configure of a tree (the Zenoh control): its cache keeps the flag
            seen.add(m.group(1))
            arms += 1
            self.assertIn('-DCMAKE_CXX_FLAGS="$BENCH_CXX_FLAGS"', " ".join(lines[i:i + 2]),
                          f"perf.yml:{i + 1} configures a timed arm without the alignment flag")
        self.assertEqual(arms, 6, "two arms in each gate-pr bench job and the ratchet's two")

    def test_no_cmake_file_carries_it(self):
        for cm in (self.ROOT / "cpp" / "core" / "CMakeLists.txt", self.ROOT / "cpp" / "bench" / "CMakeLists.txt"):
            self.assertNotIn("falign-functions", cm.read_text(), cm)


class WorkflowsDeclareTheirTier(unittest.TestCase):
    """@brief Every CI invocation of the gate must name its tier on the command line.

    This is what makes an advisory DEFAULT safe. The default exists for a maintainer's
    laptop; if a workflow ever inherits it, the repo would silently hold a gate that
    measures and never enforces — the exact failure mode #1251 was filed about, one
    layer down. So the YAML has to say the word.
    """

    WORKFLOWS = pathlib.Path(__file__).resolve().parents[2] / ".github" / "workflows"
    # `python3 …/perf_gate.py`, and never `test_perf_gate.py` — the unit-test step is
    # not a gate invocation and has no tier to declare.
    INVOKE = re.compile(r"python3\s+\S*(?<!test_)perf_gate\.py")

    def invocations(self) -> list[tuple[str, str]]:
        """@brief (workflow name, whole shell command) for each gate invocation.

        Continuation lines are joined, because the tier flag may sit on any of them.
        """
        found = []
        for wf in sorted(self.WORKFLOWS.glob("*.yml")):
            lines = wf.read_text().splitlines()
            i = 0
            while i < len(lines):
                text = lines[i].strip()
                if not text.startswith("#") and self.INVOKE.search(text):
                    j = i
                    while text.endswith("\\") and j + 1 < len(lines):
                        j += 1
                        text = text[:-1] + " " + lines[j].strip()
                    found.append((wf.name, text))
                    i = j
                i += 1
        return found

    # The one runner-dependent tier allowed (#3559): both of its values are valid tiers.
    GATE_TIER = "GATE_TIER: ${{ runner.environment == 'self-hosted' && 'blocking' || 'advisory' }}"

    def test_there_is_at_least_one_invocation_to_check(self):
        """Without this the lint below passes loudest when it has nothing to read —
        a renamed workflow directory would make it vacuous rather than red."""
        if not self.WORKFLOWS.is_dir():        # cpp/bench/ checked out alone
            self.skipTest(f"{self.WORKFLOWS} not present")
        self.assertTrue(self.invocations(), f"no perf_gate.py invocation found under "
                                            f"{self.WORKFLOWS} — has the lint gone blind?")

    def test_every_invocation_declares_a_valid_tier(self):
        if not self.WORKFLOWS.is_dir():
            self.skipTest(f"{self.WORKFLOWS} not present")
        for name, cmd in self.invocations():
            with self.subTest(workflow=name):
                self.assertIn("--tier", cmd,
                              f"{name} invokes perf_gate.py without --tier, so its "
                              f"verdict policy is whatever the default happens to be: "
                              f"{cmd}")
                tier = cmd.split("--tier", 1)[1].split()[0]
                if tier == '"$GATE_TIER"':  # blocking on the bench host, advisory hosted
                    tier = "blocking" if self.GATE_TIER in (self.WORKFLOWS / name).read_text() \
                        else tier
                self.assertIn(tier, pg.TIERS, f"{name} declares --tier {tier}")


class ExactRows1808(unittest.TestCase):
    """@brief #1808's exact rows: RAM per edge / link / 1 KiB value, blocks per write and the
    STREAM write's stripe-lock sections. Counts, so every rule is exact."""

    # Recorded from `bench_forward_heap` at the commit that added the rows.
    MAIN = """RESULT ramprobe edge_callback blocks_x1000=1035 bytes_x1000=215687 n=256
RESULT ramprobe edge_wire blocks_x1000=8035 bytes_x1000=489187 n=256
RESULT ramprobe link blocks_x1000=13769 bytes_x1000=412187 n=256
RESULT ramprobe vertex_value_1k blocks_x1000=3000 bytes_x1000=1112812 n=256
RESULT writeblocks owned S=1024 seam_x1000=1000 seam_bytes_x1000=40000 heap_x1000=0 n=64
RESULT writeblocks rope2 S=16384 seam_x1000=1000 seam_bytes_x1000=64000 heap_x1000=0 n=64
RESULT streamlock w1 sections_x1000=1000 heap_x1000=0 delivered_x1000=1000 n=64
RESULT streamlock spill sections_x1000=1000 heap_x1000=2000 delivered_x1000=7000 n=64
RESULT streamlock defer sections_x1000=1000 heap_x1000=0 delivered_x1000=0 n=64
RESULT streamlock w4 sections_x1000=1000 delivered_x1000=1000 n=8000
"""

    def gate(self, cur: str, base: str | None) -> list[str]:
        with contextlib.redirect_stdout(io.StringIO()):
            return pg.exact_gate(pg.exact_parse(cur),
                                 pg.exact_parse(base) if base is not None else None)

    def test_every_row_kind_is_parsed(self):
        got = pg.exact_parse(self.MAIN)
        self.assertEqual(len(got), 10)
        self.assertEqual(got["ramprobe:edge_callback"]["blocks_x1000"], 1035)
        self.assertEqual(got["writeblocks:rope2 S=16384"]["seam_bytes_x1000"], 64000)
        self.assertNotIn("heap_x1000", got["streamlock:w4"])

    def test_main_against_itself_passes(self):
        self.assertEqual(self.gate(self.MAIN, self.MAIN), [])
        self.assertEqual(self.gate(self.MAIN, None), [])

    def test_a_fraction_of_a_block_more_fails(self):
        cur = self.MAIN.replace("edge_callback blocks_x1000=1035", "edge_callback blocks_x1000=1036")
        fails = self.gate(cur, self.MAIN)
        self.assertEqual(len(fails), 1)
        self.assertIn("ramprobe:edge_callback: blocks_x1000 1.035 -> 1.036", fails[0])

    def test_a_second_seam_block_per_write_fails(self):
        cur = self.MAIN.replace("owned S=1024 seam_x1000=1000", "owned S=1024 seam_x1000=2000")
        self.assertTrue(any("writeblocks:owned S=1024" in f for f in self.gate(cur, self.MAIN)))

    def test_live_bytes_have_the_per_vertex_tolerance(self):
        one_byte = self.MAIN.replace("bytes_x1000=412187", "bytes_x1000=413187")
        self.assertEqual(self.gate(one_byte, self.MAIN), [])
        many = self.MAIN.replace("bytes_x1000=412187", "bytes_x1000=432187")
        self.assertTrue(any("ramprobe:link: live bytes" in f for f in self.gate(many, self.MAIN)))

    def test_a_second_stripe_section_fails_without_a_baseline(self):
        """#1713's one-section claim needs no main to compare against."""
        for case in ("w1", "spill", "w4"):
            cur = self.MAIN.replace(f"streamlock {case} sections_x1000=1000",
                                    f"streamlock {case} sections_x1000=2000")
            fails = self.gate(cur, None)
            self.assertTrue(any(f.startswith(f"streamlock {case}: 2 stripe-lock") for f in fails),
                            fails)

    def test_heap_on_the_steady_stream_write_fails(self):
        cur = self.MAIN.replace("w1 sections_x1000=1000 heap_x1000=0",
                                "w1 sections_x1000=1000 heap_x1000=1000")
        self.assertTrue(any("streamlock w1: 1 global-heap" in f for f in self.gate(cur, None)))

    def test_a_refused_spill_that_delivers_fails(self):
        cur = self.MAIN.replace("defer sections_x1000=1000 heap_x1000=0 delivered_x1000=0",
                                "defer sections_x1000=1000 heap_x1000=0 delivered_x1000=4000")
        self.assertTrue(any("streamlock defer" in f for f in self.gate(cur, None)))

    def test_a_row_main_has_and_the_candidate_dropped_fails(self):
        cur = "\n".join(ln for ln in self.MAIN.splitlines() if "edge_wire" not in ln)
        fails = self.gate(cur, self.MAIN)
        self.assertTrue(any(f.startswith("ramprobe:edge_wire: main emits") for f in fails))
        self.assertTrue(any("ramprobe:edge_wire is a gated RAM probe" in f for f in fails))

    def test_a_main_without_the_rows_gates_only_the_invariants(self):
        self.assertEqual(self.gate(self.MAIN, ""), [])

    def test_ram_points_are_documented(self):
        doc = pathlib.Path(__file__).resolve().parents[2] / "docs" / "methodology.md"
        if not doc.exists():
            self.skipTest(f"{doc} not present")
        text = doc.read_text()
        for point in pg.RAM_POINTS:
            self.assertTrue(f"`{point}`" in text, f"{point} is gated but not named in {doc}")



class ExactRows1908(unittest.TestCase):
    """@brief #1908's exact rows: the size classes each write selects on the host slab pool's
    table (`seamclass`), and the two-writer STREAM case (`streamlock w2`)."""

    # Recorded from `bench_forward_heap` at the commit that added the rows.
    MAIN = """RESULT streamlock w4 sections_x1000=1000 delivered_x1000=1000 n=8000
RESULT streamlock w2 sections_x1000=1000 delivered_x1000=1000 n=4000
RESULT seamclass S=64 blocks_x1000=2000 req_bytes_x1000=152000 class_bytes_x1000=160000 oversize_x1000=0 n=64
RESULT seamclass S=1024 blocks_x1000=2000 req_bytes_x1000=1112000 class_bytes_x1000=1200000 oversize_x1000=0 n=64
RESULT seamclass S=16384 blocks_x1000=2000 req_bytes_x1000=16472000 class_bytes_x1000=18480000 oversize_x1000=0 n=64
RESULT seamclass S=65536 blocks_x1000=2000 req_bytes_x1000=65624000 class_bytes_x1000=65632000 oversize_x1000=0 n=64
"""

    def gate(self, cur: str, base: str | None) -> list[str]:
        with contextlib.redirect_stdout(io.StringIO()):
            return pg.exact_gate(pg.exact_parse(cur),
                                 pg.exact_parse(base) if base is not None else None)

    def test_seamclass_rows_are_parsed_by_size(self):
        got = pg.exact_parse(self.MAIN)
        self.assertEqual(got["seamclass:S=1024"]["class_bytes_x1000"], 1200000)
        self.assertEqual(got["seamclass:S=65536"]["req_bytes_x1000"], 65624000)
        self.assertEqual(got["seamclass:S=65536"]["oversize_x1000"], 0)
        self.assertEqual(got["streamlock:w2"]["sections_x1000"], 1000)

    def test_main_against_itself_passes(self):
        self.assertEqual(self.gate(self.MAIN, self.MAIN), [])
        self.assertEqual(self.gate(self.MAIN, None), [])

    def test_a_bigger_class_fails_exactly(self):
        """A placement change that pushes 1 KiB into the next class: no tolerance."""
        cur = self.MAIN.replace("class_bytes_x1000=1200000", "class_bytes_x1000=1328000")
        fails = self.gate(cur, self.MAIN)
        self.assertEqual(len(fails), 1, fails)
        self.assertIn("seamclass:S=1024: class_bytes_x1000 1200 -> 1328", fails[0])

    def test_a_byte_more_requested_fails_exactly(self):
        cur = self.MAIN.replace("req_bytes_x1000=152000", "req_bytes_x1000=153000")
        self.assertTrue(any("seamclass:S=64: req_bytes_x1000" in f
                            for f in self.gate(cur, self.MAIN)))

    def test_an_oversize_block_fails_exactly(self):
        cur = self.MAIN.replace("class_bytes_x1000=65632000 oversize_x1000=0",
                                "class_bytes_x1000=65632000 oversize_x1000=1000")
        self.assertTrue(any("seamclass:S=65536: oversize_x1000" in f
                            for f in self.gate(cur, self.MAIN)))

    def test_a_classed_size_falling_back_fails_without_a_baseline(self):
        """Every ladder write below 64 KiB is served by classes (#1777)."""
        cur = self.MAIN.replace("S=16384 blocks_x1000=2000 req_bytes_x1000=16472000 "
                                "class_bytes_x1000=18480000 oversize_x1000=0",
                                "S=16384 blocks_x1000=2000 req_bytes_x1000=16472000 "
                                "class_bytes_x1000=18480000 oversize_x1000=1000")
        fails = self.gate(cur, None)
        self.assertTrue(any(f.startswith("seamclass S=16384: 1 oversize") for f in fails), fails)

    def test_the_64k_payload_falling_back_fails_without_a_baseline(self):
        """The table has a class for the 64 KiB payload's segment, header and all (#1990)."""
        cur = self.MAIN.replace("class_bytes_x1000=65632000 oversize_x1000=0",
                                "class_bytes_x1000=65632000 oversize_x1000=1000")
        fails = self.gate(cur, None)
        self.assertTrue(any(f.startswith("seamclass S=65536: 1 oversize") for f in fails), fails)

    def test_two_writers_need_exactly_one_section(self):
        cur = self.MAIN.replace("w2 sections_x1000=1000", "w2 sections_x1000=1500")
        self.assertTrue(any(f.startswith("streamlock w2: 1.5 stripe-lock")
                            for f in self.gate(cur, None)))

    def test_seamclass_is_documented(self):
        doc = pathlib.Path(__file__).resolve().parents[2] / "docs" / "methodology.md"
        if not doc.exists():
            self.skipTest(f"{doc} not present")
        self.assertIn("`seamclass`", doc.read_text())

class HistoryKeepsOneRunnersTuple(unittest.TestCase):
    """@brief The history emitter records one runner's whole tuple per point (#1807)."""

    def test_the_best_p50_runner_brings_its_own_p99_and_throughput(self):
        import perf_emit_benchmark as pe
        a = {"p50_ns": 100.0, "p99_ns": 900.0, "deliv_s": 9.0e6}
        b = {"p50_ns": 105.0, "p99_ns": 300.0, "deliv_s": 9.9e6}
        self.assertEqual(pe.best_tuple([b, a]), a)  # never p99 300 beside p50 100

    def test_a_bulk_only_row_picks_by_throughput(self):
        import perf_emit_benchmark as pe
        a = {"p50_ns": 0.0, "p99_ns": 0.0, "deliv_s": 4.0e7}
        b = {"p50_ns": 0.0, "p99_ns": 0.0, "deliv_s": 4.4e7}
        self.assertEqual(pe.best_tuple([a, b]), b)


    def test_counts_are_new_series_and_time_series_keep_their_names(self):
        """#3559: instructions/op and cycles/op are added beside the time series of a counted
        row; every time series keeps its exact name and unit, and an unavailable counter
        records no count (a missing point, never a zero)."""
        import perf_emit_benchmark as pe
        transcript = ("RESULT\tlibtracer\tinproc\t64\t1\t1\t1000\t9000000\t0\t120\t300\t125\n"
                      "RESULT_PMU\tlibtracer\tinproc\t64\t1\t1\t312.000\t401.500\tsample\n"
                      "RESULT\tlibtracer\tmixed\t0\t6\t128\t1000\t9000000\t0\t900\t1300\t950\n"
                      "RESULT_PMU\tlibtracer\tmixed\t0\t6\t128\t-1\t-1\tunavailable\n")
        with tempfile.TemporaryDirectory() as d:
            raw, out = pathlib.Path(d) / "raw.txt", pathlib.Path(d) / "ns.json"
            raw.write_text(transcript)
            argv = ["perf_emit_benchmark.py", "--raw", str(raw), "--out-smaller", str(out)]
            with unittest.mock.patch.object(sys, "argv", argv), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(pe.main(), 0)
            got = {m["name"]: (m["unit"], m["value"]) for m in json.loads(out.read_text())}
        for name in ("inproc 64B/fan1/1ep p50 latency", "inproc 64B/fan1/1ep p99 latency",
                     "inproc 64B/fan1/1ep ns/delivery", "mixed 0B/fan6/128ep p50 latency"):
            self.assertEqual(got[name][0], "ns", name)
        self.assertEqual(got["inproc 64B/fan1/1ep instructions/op"], ("instructions", 312.0))
        self.assertEqual(got["inproc 64B/fan1/1ep cycles/op"], ("cycles", 401.5))
        self.assertNotIn("mixed 0B/fan6/128ep instructions/op", got)
        self.assertNotIn("mixed 0B/fan6/128ep cycles/op", got)


class RatchetIssueDedupe(unittest.TestCase):
    """@brief The nightly ratchet tracks each instruction regression in ONE issue per row,
    keyed by its exact title (#3559)."""

    REG = {"row": "inproc/64/1/1", "cand": 1452.3, "base": 1410.0, "ratio": 1.03,
           "ci": [1.029, 1.031], "factor": 1.005, "source": "A/A"}

    def plan(self, regs, found):
        import ratchet_issue as ri
        return ri.plan(regs, found, "https://example.invalid/run/1", "abc123")

    def test_a_new_row_opens_one_issue_with_the_exact_title(self):
        acts = self.plan([self.REG], [])
        self.assertEqual([(a[0], a[1]) for a in acts],
                         [("create", "perf ratchet: inproc/64/1/1 instructions")])
        self.assertIn("1,452.300", acts[0][2])
        self.assertIn("https://example.invalid/run/1", acts[0][2])

    def test_an_open_issue_with_the_exact_title_gets_a_comment(self):
        found = [{"number": 7, "title": "perf ratchet: inproc/64/1/1 instructions"},
                 {"number": 3, "title": "perf ratchet: inproc/64/1/1 instructions"},
                 {"number": 9, "title": "perf ratchet: inproc/64/1/1 instructions (old)"},
                 {"number": 5, "title": "perf ratchet: inproc/64/1/10 instructions"}]
        acts = self.plan([self.REG], found)
        self.assertEqual([(a[0], a[1]) for a in acts], [("comment", 3)])  # oldest exact match

    def test_a_row_listed_twice_is_one_action_and_rows_stay_apart(self):
        other = dict(self.REG, row="instr S=985", ci=None, factor=1.02, source="ratchet vs main")
        acts = self.plan([self.REG, self.REG, other], [])
        self.assertEqual([a[1] for a in acts], ["perf ratchet: inproc/64/1/1 instructions",
                                                "perf ratchet: instr S=985 instructions"])

    def test_a_fail_without_an_instruction_row_files_nothing(self):
        rc, calls = self.run_main({"verdict": "FAIL", "rows": []})
        self.assertEqual((rc, calls), (0, []))

    def test_a_regression_files_then_turns_the_run_red(self):
        rc, calls = self.run_main({"verdict": "FAIL", "rows": [self.REG]})
        self.assertEqual(rc, 1)
        self.assertEqual(calls, [("issue", "list"), ("issue", "create")])

    def test_a_forward_hop_instruction_regression_lands_in_regressions_out(self):
        """main() writes --regressions-out after the memory ratchet, whose instr_gate is what
        records a bench_forward_heap regression; written before it, that row was lost."""
        def fake_mem(_cur, _base):
            return pg.instr_gate({985: 30000}, {985: 10000})  # 100 -> 300 per alloc/free
        with tempfile.TemporaryDirectory() as d:
            out = pathlib.Path(d) / "reg.json"
            argv = ["perf_gate.py", "--tier", "advisory", "--baseline-bench", d,
                    "--regressions-out", str(out)]
            with unittest.mock.patch.object(sys, "argv", argv), \
                    unittest.mock.patch.object(pg, "REGRESSED", []), \
                    unittest.mock.patch.object(pg, "COUNTER_UNAVAILABLE", []), \
                    unittest.mock.patch.object(pg, "BENCH_ERRORS", []), \
                    unittest.mock.patch.object(pg, "lkv_ratio_report_paired"), \
                    unittest.mock.patch.object(pg, "paired_samples", return_value={}), \
                    unittest.mock.patch.object(pg, "gate_paired", return_value=([], [])), \
                    unittest.mock.patch.object(pg, "mem_ratchet", side_effect=fake_mem), \
                    unittest.mock.patch.object(pg, "print_conditions"), \
                    contextlib.redirect_stdout(io.StringIO()):
                pg.main()
            got = json.loads(out.read_text())
        self.assertEqual(got["verdict"], "FAIL")
        self.assertEqual([r["row"] for r in got["rows"]], ["instr S=985"])

    def test_an_inconclusive_run_lists_no_regression(self):
        """Issues are filed on a FAIL only: an INCONCLUSIVE run's rows are unverified."""
        def fake_mem(_cur, _base):
            return pg.instr_gate({985: 30000}, {985: 10000})
        with tempfile.TemporaryDirectory() as d:
            out = pathlib.Path(d) / "reg.json"
            argv = ["perf_gate.py", "--tier", "advisory", "--baseline-bench", d,
                    "--regressions-out", str(out)]
            with unittest.mock.patch.object(sys, "argv", argv), \
                    unittest.mock.patch.object(pg, "REGRESSED", []), \
                    unittest.mock.patch.object(pg, "COUNTER_UNAVAILABLE", []), \
                    unittest.mock.patch.object(pg, "BENCH_ERRORS", []), \
                    unittest.mock.patch.object(pg, "lkv_ratio_report_paired"), \
                    unittest.mock.patch.object(pg, "paired_samples", return_value={}), \
                    unittest.mock.patch.object(pg, "gate_paired",
                                               return_value=([], ["main: 3/8 pairs clean"])), \
                    unittest.mock.patch.object(pg, "mem_ratchet", side_effect=fake_mem), \
                    unittest.mock.patch.object(pg, "print_conditions"), \
                    contextlib.redirect_stdout(io.StringIO()):
                pg.main()
            self.assertEqual(json.loads(out.read_text()), {"verdict": "INCONCLUSIVE", "rows": []})

    def run_main(self, got, found=(), gh_out=None):
        import ratchet_issue as ri
        calls = []

        def fake(*args):
            calls.append(args[:2])
            if args[:2] == ("issue", "list"):
                return json.dumps(list(found))
            return "https://example.invalid/i/1\n"
        env = {"GITHUB_REPOSITORY": "o/r", "GITHUB_RUN_ID": "1", "GITHUB_SHA": "abc",
               "GITHUB_STEP_SUMMARY": ""}
        with tempfile.TemporaryDirectory() as d:
            f = pathlib.Path(d) / "r.json"
            f.write_text(json.dumps(got))
            with contextlib.redirect_stdout(io.StringIO()), \
                    unittest.mock.patch.object(ri, "gh", side_effect=fake), \
                    unittest.mock.patch.dict(os.environ, env):
                rc = ri.main(["ratchet_issue.py", str(f)])
        return rc, calls

    def test_an_inconclusive_run_files_and_closes_nothing_and_is_red(self):
        """Red, so ratchet_baseline.py (successful runs only) never takes it as a baseline."""
        rc, calls = self.run_main({"verdict": "INCONCLUSIVE", "rows": []})
        self.assertEqual((rc, calls), (1, []))

    def test_a_pass_against_the_first_parent_fallback_closes_nothing(self):
        """With a tracking issue open it is red too, so it never becomes the baseline from
        which an ordinary PASS would close that issue; with none open it is green."""
        found = [{"number": 4, "title": "perf ratchet: inproc/64/1/1 instructions"}]
        with unittest.mock.patch.dict(os.environ, {"RATCHET_FALLBACK": "1"}):
            rc, calls = self.run_main({"verdict": "PASS", "rows": []}, found)
            self.assertEqual((rc, calls), (1, [("issue", "list")]))
            rc, calls = self.run_main({"verdict": "PASS", "rows": []}, [])
            self.assertEqual((rc, calls), (0, [("issue", "list")]))
        wf = (pathlib.Path(__file__).resolve().parents[2] / ".github/workflows/perf.yml").read_text()
        self.assertIn('echo "RATCHET_FALLBACK=1" >>"$GITHUB_ENV"', wf)

    def test_the_tracking_step_runs_only_on_the_bench_host(self):
        """A hosted fallback (a fork's ratchet on ubuntu-24.04) has no counter, so its run is
        always INCONCLUSIVE; the tracking step must not turn every such run red."""
        wf = (pathlib.Path(__file__).resolve().parents[2] / ".github/workflows/perf.yml").read_text()
        step = wf.split("- name: Track each instruction regression in one issue per row", 1)[1]
        self.assertTrue(step.lstrip().startswith(
            "if: always() && runner.environment == 'self-hosted'"), step[:120])

    def test_the_first_pass_closes_every_open_tracking_issue(self):
        found = [{"number": 4, "title": "perf ratchet: inproc/64/1/1 instructions"},
                 {"number": 8, "title": "perf ratchet: instr S=985 instructions"},
                 {"number": 9, "title": "perf ratchet: notes on instructions in general"},
                 {"number": 2, "title": "perf ratchet:  instructions"}]
        rc, calls = self.run_main({"verdict": "PASS", "rows": []}, found)
        self.assertEqual(rc, 0)
        self.assertEqual(calls, [("issue", "list"), ("issue", "close"), ("issue", "close")])
        import ratchet_issue as ri
        self.assertEqual(ri.to_close(found), [4, 8])  # exact `perf ratchet: <row> instructions`

    def test_the_ratchet_job_files_issues_with_its_own_token_only(self):
        wf = (pathlib.Path(__file__).resolve().parents[2] / ".github/workflows/perf.yml").read_text()
        self.assertEqual(wf.count("issues: write"), 1)
        self.assertIn("--regressions-out", wf)
        self.assertIn("ratchet_issue.py", wf)


if __name__ == "__main__":
    unittest.main(verbosity=2)
