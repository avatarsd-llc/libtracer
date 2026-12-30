#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for tools/check_instr_pins.py (#3559): a pin moves only with measured code.

Run with ``python3 -m unittest discover -s tools/tests``.
"""
import os
import sys
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tools"))

import check_instr_pins as cip  # noqa: E402

TREES = ["cpp/core/", "cpp/links/", "cpp/platform/", "cpp/bench/"]
PIN = {"rows": {"inproc/64/1/1": {"ratio": 1.06, "reason": "#9999 adds a bounds check"}}}


class InstrPinGuard(unittest.TestCase):
    def test_the_trees_come_from_perf_yml(self):
        with open(os.path.join(REPO, cip.PERF_WORKFLOW)) as f:
            trees = cip.measured_trees(f.read())
        self.assertIn("cpp/core/", trees)
        self.assertIn("cpp/bench/", trees)

    def test_a_pin_raised_with_measured_code_passes(self):
        changed = [cip.PINS, "cpp/core/src/graph.cpp"]
        self.assertEqual(cip.problems({}, PIN, changed, TREES), [])

    def test_a_pin_raised_alone_fails_named(self):
        bad = cip.problems({}, PIN, [cip.PINS, "docs/methodology.md"], TREES)
        self.assertEqual(len(bad), 1)
        self.assertIn("inproc/64/1/1", bad[0])
        self.assertIn("no measured-code change", bad[0])

    def test_scripts_and_data_under_bench_are_not_measured_code(self):
        changed = [cip.PINS, "cpp/bench/perf_gate.py", "cpp/bench/instr_null.json"]
        self.assertEqual(len(cip.problems({}, PIN, changed, TREES)), 1)

    def test_a_raise_of_an_existing_pin_needs_code_a_cut_does_not(self):
        higher = {"rows": {"inproc/64/1/1": dict(PIN["rows"]["inproc/64/1/1"], ratio=1.09)}}
        self.assertEqual(len(cip.problems(PIN, higher, [cip.PINS], TREES)), 1)
        self.assertEqual(cip.problems(higher, PIN, [cip.PINS], TREES), [])
        self.assertEqual(cip.problems(PIN, {"rows": {}}, [cip.PINS], TREES), [])

    def test_a_pin_without_a_reason_fails(self):
        bare = {"rows": {"inproc/64/1/1": {"ratio": 1.06, "reason": " "}}}
        bad = cip.problems({}, bare, [cip.PINS, "cpp/core/src/graph.cpp"], TREES)
        self.assertEqual(len(bad), 1)
        self.assertIn("no reason", bad[0])


if __name__ == "__main__":
    unittest.main()
