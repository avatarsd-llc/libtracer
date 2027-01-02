#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Tests for ab_split.py: which A/B bench job times which command (#3712)."""
from __future__ import annotations

import contextlib
import io
import json
import pathlib
import re
import sys
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ab_split as ab  # noqa: E402

SOURCE = (HERE / "bench_libtracer.cpp").read_text(encoding="utf-8")


class Tables(unittest.TestCase):
    def test_every_family_and_mode_of_the_source_is_read_with_its_set(self):
        sets = ab.tables(SOURCE)
        for kind, table in (("family", "kFamilies"), ("mode", "kModes")):
            body = re.search(rf"{table}\[\] = \{{(.*?)\n\}};", SOURCE, re.S).group(1)
            names = re.findall(r'\{"([^"]+)",', body)
            with self.subTest(table=table):
                self.assertTrue(names, f"no {table} table found — this test has rotted")
                self.assertEqual(sorted(sets[kind]), sorted(names))
                self.assertTrue(set(sets[kind].values()) <= {"single", "multi"})
        self.assertEqual(sets["family"]["inproc-mt"], "multi")
        self.assertEqual(sets["family"]["inproc-fan"], "single")
        self.assertEqual(sets["mode"]["acl"], "multi")


class PhaseOf(unittest.TestCase):
    SETS = {"family": {"inproc-fan": "single", "inproc-mt": "multi"},
            "mode": {"fan": "single", "acl": "multi"}}

    def test_only_a_provably_single_threaded_command_goes_to_the_single_job(self):
        cases = {"bench_libtracer --family inproc-fan": "single",
                 "bench_libtracer --family inproc-mt": "multi",
                 "bench_libtracer --family-set single": "single",
                 "bench_libtracer --family-set multi": "multi",
                 "bench_libtracer fan": "single",
                 "bench_libtracer acl": "multi",
                 "bench_libtracer": "multi",             # the default sweep runs both sets
                 "bench_libtracer --family nope": "multi",
                 "bench_libtracer nope": "multi",
                 "bench_field_write": "multi",           # threading unknown: CPUs 3-6
                 "bench_forward_demux fan": "multi"}
        for cmd, want in cases.items():
            with self.subTest(cmd=cmd):
                self.assertEqual(ab.phase_of(cmd, self.SETS), want)

    def test_the_plan_keeps_each_commands_index(self):
        cmds = ["bench_field_write", "bench_libtracer fan", "bench_libtracer acl",
                "bench_libtracer --family inproc-fan"]
        p = ab.plan(cmds, self.SETS)
        self.assertEqual(p, {"commands": cmds, "single": [1, 3], "multi": [0, 2]})
        self.assertEqual(sorted(p["single"] + p["multi"]), list(range(len(cmds))))


class Cli(unittest.TestCase):
    def run_main(self, argv: list[str]) -> tuple[int, str]:
        with contextlib.redirect_stdout(io.StringIO()) as out, \
                contextlib.redirect_stderr(io.StringIO()):
            rc = ab.main(argv)
        return rc, out.getvalue()

    def test_plan_then_lines(self):
        with tempfile.TemporaryDirectory() as d:
            cmds = pathlib.Path(d) / "c.txt"
            cmds.write_text("bench_libtracer acl\nbench_libtracer --family inproc-fan\n\n")
            rc, out = self.run_main(["plan", "--source", str(HERE / "bench_libtracer.cpp"),
                                     "--commands", str(cmds)])
        self.assertEqual(rc, 0)
        p = json.loads(out)
        self.assertEqual((p["single"], p["multi"]), ([1], [0]))
        self.assertEqual(self.run_main(["lines", "--phase", "single", "--plan", out]),
                         (0, "1\tbench_libtracer --family inproc-fan\n"))
        self.assertEqual(self.run_main(["lines", "--phase", "multi", "--plan", out]),
                         (0, "0\tbench_libtracer acl\n"))

    def test_an_unknown_phase_refuses(self):
        self.assertEqual(self.run_main(["lines", "--phase", "both", "--plan", "{}"])[0], 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
