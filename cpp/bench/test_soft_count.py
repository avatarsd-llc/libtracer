#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""@brief `soft_count.py`'s rules, on literal counts: no build, no valgrind."""
import json
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import perf_gate as pg  # noqa: E402
import soft_count as sc  # noqa: E402


class SoftCount(unittest.TestCase):
    def test_a_row_past_the_floor_is_named_higher_and_one_inside_it_is_not(self):
        rows, uncounted = sc.compare({"a": 1000.0, "b": 1000.0, "c": 1000.0},
                                     {"a": 1006.0, "b": 1004.0, "c": 990.0}, ["a", "b", "c"])
        text = sc.report(rows, uncounted)
        self.assertIn("1 row(s) higher, 1 lower, 1 within", text)
        self.assertIn("| a | 1,000.0 | 1,006.0 | +0.60% higher |", text)
        self.assertIn("| b | 1,000.0 | 1,004.0 | +0.40% |", text)

    def test_a_row_one_arm_did_not_count_is_reported_and_never_passes_silently(self):
        for base, cand in (({"a": 1.0}, {}), ({}, {"a": 1.0}), ({}, {}), ({"a": 0.0}, {"a": 1.0})):
            rows, uncounted = sc.compare(base, cand, ["a"])
            self.assertEqual((rows, uncounted), ([], ["a"]))
            self.assertIn("NOT COUNTED", sc.report(rows, uncounted))

    def test_a_history_point_records_the_raw_count_and_names_the_time_an_estimate(self):
        fitted, plain = sc.history({"b": 2000.0, "c": 7.0}, {"b": [50.0, 9.0]})
        self.assertEqual((fitted["value"], fitted["unit"]), (2000.0, "instructions/op"))
        self.assertIn("estimated 100.0 ns", fitted["extra"])
        self.assertIn("NOT a measured time", fitted["extra"])
        self.assertEqual(plain["value"], 7.0)
        self.assertNotIn("ns", plain["extra"])

    def test_every_fitted_row_is_a_row_this_counts(self):
        rows = json.loads(sc.PS_PER_INSTR.read_text())["rows"]
        self.assertTrue(rows)
        self.assertFalse(set(rows) - set(sc.gated_rows()))

    def test_the_multi_threaded_rows_are_left_to_the_bench(self):
        rows = sc.gated_rows()
        self.assertEqual(len(rows), len(pg.POINTS) - len(pg.MULTI_THREADED))
        self.assertFalse(pg.MULTI_THREADED & set(rows))
        self.assertLessEqual(pg.MAY_BE_ABSENT, pg.MULTI_THREADED)

    def test_a_one_worker_row_is_not_wanted_nor_reported_uncounted(self):
        """poolalloc-mt1 is a worker thread's row that every host emits (#3674): callgrind
        cannot count it, so neither a missing nor a one-armed count of it is NOT COUNTED."""
        key = "poolalloc-mt1/64/1/1"
        self.assertIn(key, {f"{m}/{s}/{f}/{e}" for (_b, m, s, f, e) in pg.POINTS})
        self.assertNotIn(key, sc.gated_rows())
        rows, uncounted = sc.compare({key: 160.4}, {}, sc.gated_rows())
        self.assertNotIn(key, uncounted)
        self.assertNotIn(key, [r[0] for r in rows])
        self.assertEqual(sc.history({key: 160.4}, {}), [])


if __name__ == "__main__":
    unittest.main()
