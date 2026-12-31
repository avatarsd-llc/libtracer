#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""@brief The Zenoh pairing tripwire (#3424): two unpaired runs pass, three trip, a paired run
in between resets the count, and entries from before per-run pairing are not counted.

    python3 cpp/bench/test_zenoh_pairing.py
"""
from __future__ import annotations

import contextlib
import io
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
        self.assertEqual(zp.streak(_entries("puu")), 2)

    def test_three_unpaired_runs_trip(self):
        self.assertEqual(zp.streak(_entries("puuu")), 3)

    def test_a_paired_run_in_between_resets(self):
        self.assertEqual(zp.streak(_entries("uuupuu")), 2)
        self.assertEqual(zp.streak(_entries("uuuup")), 0)

    def test_a_commit_banked_twice_counts_twice(self):
        # A push and its tag bank the same commit: two banked runs, both counted.
        entries = _entries("puu")
        entries[2]["commit"]["id"] = entries[1]["commit"]["id"]
        self.assertEqual(zp.streak(entries), 2)

    def test_entries_before_per_run_pairing_are_not_counted(self):
        # Nine pre-pairing pushes, then one eligible unpaired run: 1, not 10.
        entries = _entries("u" * 10)
        newest = entries[-1]["commit"]["id"]
        self.assertEqual(zp.streak(entries, lambda sha: sha == newest), 1)


class Main(unittest.TestCase):
    def _run(self, pattern: str) -> int:
        """@brief Run the tripwire; its stdout lands in `self.out`, not in the job log (#3582)."""
        with tempfile.TemporaryDirectory() as d:
            data = pathlib.Path(d, "data.js")
            data.write_text("window.BENCHMARK_DATA = " + json.dumps({"entries": {
                "libtracer bench-local latency (ns, smaller is better, fixed pinned host)":
                    _entries(pattern)}}) + ";\n")
            with contextlib.redirect_stdout(io.StringIO()) as out:
                rc = zp.main(["--data", str(data)])
        self.out = out.getvalue()
        return rc

    def test_two_missing_pass(self):
        self.assertEqual(self._run("puu"), 0)

    def test_three_missing_red(self):
        self.assertEqual(self._run("puuu"), 1)
        self.assertIn("::error::the newest 3 banked bench-local runs", self.out)

    def test_pairing_in_between_resets(self):
        self.assertEqual(self._run("uuupuu"), 0)


if __name__ == "__main__":
    unittest.main()
