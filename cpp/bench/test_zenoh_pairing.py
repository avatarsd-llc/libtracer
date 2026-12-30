#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""@brief The Zenoh pairing tripwire (#3424): two unpaired runs pass, three trip, a paired run
in between resets the count.

    python3 cpp/bench/test_zenoh_pairing.py
"""
from __future__ import annotations

import json
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import zenoh_pairing as zp  # noqa: E402

LT = [{"name": "inproc 64B/fan1/1ep p50 latency", "value": 100.0, "unit": "ns"}]
BOTH = LT + [{"name": "zenoh inproc 64B/fan1/1ep p50 latency", "value": 300.0, "unit": "ns"}]


def _entries(pattern: str) -> list[dict]:
    """@brief One store entry per letter, oldest first: `p` paired, `u` libtracer only."""
    return [{"commit": {"id": f"{k:040d}"}, "benches": BOTH if c == "p" else LT}
            for k, c in enumerate(pattern)]


class Streak(unittest.TestCase):
    def test_two_unpaired_runs_pass(self):
        # One store entry without Zenoh after a paired one, and this run unpaired: 2.
        self.assertEqual(zp.streak(_entries("pu"), LT, "this"), 2)
        self.assertLess(zp.streak(_entries("pu"), LT, "this"), zp.LIMIT)

    def test_three_unpaired_runs_trip(self):
        self.assertEqual(zp.streak(_entries("puu"), LT, "this"), 3)
        self.assertGreaterEqual(zp.streak(_entries("puu"), LT, "this"), zp.LIMIT)

    def test_a_paired_run_in_between_resets(self):
        self.assertEqual(zp.streak(_entries("uupu"), LT, "this"), 2)
        self.assertEqual(zp.streak(_entries("uuuu"), BOTH, "this"), 0)

    def test_this_runs_store_entry_is_replaced_by_its_banked_rows(self):
        # The store already shows this run's commit (the push won the race): counted once.
        entries = _entries("pu")
        entries.append({"commit": {"id": "this"}, "benches": LT})
        self.assertEqual(zp.streak(entries, LT, "this"), 2)


class Main(unittest.TestCase):
    def _run(self, pattern: str, banked: list[dict]) -> int:
        with tempfile.TemporaryDirectory() as d:
            data = pathlib.Path(d, "data.js")
            data.write_text("window.BENCHMARK_DATA = " + json.dumps({"entries": {
                "libtracer bench-local latency (ns, smaller is better, fixed pinned host)":
                    _entries(pattern)}}) + ";\n")
            out = pathlib.Path(d, "banked.json")
            out.write_text(json.dumps(banked))
            return zp.main(["--data", str(data), "--banked", str(out), "--sha", "this"])

    def test_two_missing_pass(self):
        self.assertEqual(self._run("pu", LT), 0)

    def test_three_missing_red(self):
        self.assertEqual(self._run("puu", LT), 1)

    def test_pairing_in_between_resets(self):
        self.assertEqual(self._run("uuupu", LT), 0)


if __name__ == "__main__":
    unittest.main()
