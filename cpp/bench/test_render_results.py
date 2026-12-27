#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""@brief Tests for the results page's static small multiples (#3426).

    python3 cpp/bench/test_render_results.py
"""
from __future__ import annotations

import pathlib
import re
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import render_results as rr  # noqa: E402

DATES = [f"2026-12-{d:02d}" for d in range(1, 31)] * 4


def _series(points: dict[float, list[list[float]]]) -> list[dict]:
    return [{"label": f"{int(x)} B", "pv": x, "pts": pts} for x, pts in points.items()]


def _payload(series: list[dict], fam: str = "payload", metric: str = "p99 latency",
             releases: list[dict] | None = None) -> dict:
    suite = {"shas": [f"{i:07x}" for i in range(len(DATES))], "dates": DATES,
             "releases": releases or []}
    return {"suites": {"latency": suite},
            "charts": [{"id": fam, "metrics": [{"name": metric, "suite": "latency",
                                                "fmt": "ns", "series": series}]}]}


class Pick(unittest.TestCase):
    def test_a_point_at_the_reference_commit_is_solid(self):
        d = rr.pick(_series({64.0: [[3, 10.0], [9, 12.0]]}), 9, None, DATES)
        self.assertEqual(d["pts"], [(64.0, 12.0, False)])

    def test_an_older_point_inside_the_window_is_drawn_stale(self):
        d = rr.pick(_series({64.0: [[5, 10.0]]}), 9, None, DATES)
        self.assertEqual(d["pts"], [(64.0, 10.0, True)])

    def test_a_point_older_than_the_window_is_named_not_drawn(self):
        old = 1
        ref = old + rr.WINDOW + 1
        d = rr.pick(_series({64.0: [[old, 10.0]], 128.0: [[ref, 11.0]]}), ref, None, DATES)
        self.assertEqual([p[0] for p in d["pts"]], [128.0])
        self.assertEqual(d["gone"], [(64.0, DATES[old])])

    def test_the_release_line_reads_at_or_before_the_tag(self):
        d = rr.pick(_series({64.0: [[2, 7.0], [4, 8.0], [9, 12.0]]}), 9, 5, DATES)
        self.assertEqual(d["rel"], [(64.0, 8.0)])


class Panels(unittest.TestCase):
    def test_a_payload_axis_reaches_64_kib_with_the_named_ticks(self):
        d = {"pts": [(64.0, 10.0, False), (1024.0, 12.0, False)], "rel": [], "gone": []}
        svg = rr.panel_svg("p99", [("write", d)], "bytes", "ns", "payload")
        labels = re.findall(r'<text class="pr-tick"[^>]*text-anchor="middle">([^<]+)</text>', svg)
        for tick in ("1K", "4K", "16K", "64K"):
            self.assertIn(tick, labels)

    def test_every_point_carries_its_value(self):
        d = {"pts": [(64.0, 10.0, False), (128.0, 12.0, True)], "rel": [], "gone": []}
        svg = rr.panel_svg("p99", [("write", d)], "bytes", "ns", "payload")
        self.assertIn("<title>write · 64: 10 ns</title>", svg)
        self.assertIn("(older commit)", svg)
        self.assertIn("pr-stale", svg)

    def test_an_empty_panel_says_so(self):
        svg = rr.panel_svg("p99", [], "bytes", "ns", "payload")
        self.assertIn("no trusted point", svg)

    def test_the_linear_axis_covers_the_largest_value(self):
        ticks = rr._lin_ticks(137.0)
        self.assertGreaterEqual(ticks[-1], 137.0)


class Sections(unittest.TestCase):
    SEC = dict(id="t", title="A question", rows=[dict(
        x="bytes", xlabel="payload", read_x=1024, desc="What the row shows.",
        panels=[("p99 latency", "p99 latency", [("payload", "write")])])])

    def test_a_row_is_a_description_then_its_panels_and_no_script(self):
        series = _series({64.0: [[9, 10.0]], 1024.0: [[9, 12.0]]})
        md = rr.store_section(self.SEC, _payload(series))
        self.assertTrue(md.startswith("## A question"))
        self.assertIn("What the row shows. At 1 KiB, write: p99 latency 12 ns.", md)
        self.assertLess(md.index("What the row shows."), md.index("<svg"))
        self.assertNotIn("<script", md)

    def test_a_lost_point_is_listed_under_the_row(self):
        series = _series({64.0: [[1, 10.0]], 1024.0: [[1 + rr.WINDOW + 5, 12.0]]})
        md = rr.store_section(self.SEC, _payload(series))
        self.assertIn(f"write at 64: no trusted point since {DATES[1]}", md)

    def test_the_previous_release_is_drawn_and_named(self):
        series = _series({64.0: [[2, 9.0], [9, 10.0]], 1024.0: [[2, 11.0], [9, 12.0]]})
        md = rr.store_section(self.SEC, _payload(
            series, releases=[{"i": 3, "label": "v9.9.9", "approx": False}]))
        self.assertIn('class="pr-rel', md)
        self.assertIn("v9.9.9", md)

    def test_a_missing_family_is_a_note_not_a_crash(self):
        md = rr.store_section(self.SEC, {"suites": {}, "charts": []})
        self.assertIn("no trusted point in this build's store", md)

    def test_every_section_names_families_the_history_page_knows(self):
        import render_history
        known = {f["id"] for f in render_history.FAMILIES}
        for sec in rr.SECTIONS:
            fams = [b["family"] for b in sec.get("bars", [])]
            fams += [f for r in sec.get("rows", []) for _, _, ls in r["panels"] for f, _ in ls]
            self.assertTrue(set(fams) <= known, (sec["id"], set(fams) - known))


class Compare(unittest.TestCase):
    @staticmethod
    def _rows() -> list[dict]:
        out = []
        for sys_ in ("libtracer", "zenoh"):
            for size in (64, 1024, 65536):
                out.append(dict(sys=sys_, mode="inproc", size=size, fan=1, ep=1, pub=1.0,
                                deliv=1e6, mbps=1.0, p50=100.0, p99=200.0, mean=1.0))
        return out

    def test_both_engines_on_the_same_x(self):
        md = rr.compare_section(self._rows())
        self.assertIn("libtracer", md)
        self.assertIn("Zenoh", md)
        self.assertEqual(md.count('<svg class="pr-panel"'), 3)

    def test_one_engine_alone_is_not_a_comparison(self):
        rows = [r for r in self._rows() if r["sys"] == "libtracer"]
        self.assertEqual(rr.compare_section(rows), "")


if __name__ == "__main__":
    unittest.main()
