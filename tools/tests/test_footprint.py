#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for the generated MCU footprint table (`docs/_ext/footprint.py`, #2380).

The MCU lane's footprint rows come from the latest release's consumption manifest and are
never typed. These tests build a manifest the way the release does
(`tools/consumption_manifest.py build`), from real node gate JSON
(`fixtures/footprint/footprint-cortexm0.json`, `fixtures/footprint/rv32-footprint.json`),
and pin the row each figure becomes. A manifest that predates the node rows, a missing one
and a corrupt one each render "starts with the next release", never a failed build.

Run with ``python3 -m unittest discover -s tools/tests`` (no third-party deps).
"""
import json
import os
import pathlib
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "docs", "_ext"))
sys.path.insert(0, os.path.join(REPO, "tools"))

import consumption_manifest as cm  # noqa: E402
import footprint  # noqa: E402

FIXTURES = pathlib.Path(REPO) / "tools" / "tests" / "fixtures" / "footprint"
SIZE = {"target": "esp32c6", "toolchain": "riscv32-esp-elf-g++ 15.3.0",
        "component_flash_bytes": 178098, "component_static_ram_bytes": 36629,
        "component_breakdown": {"Flash Code": 178098}, "transport_rows": []}
STACK = {"target": "esp32c6", "toolchain": "riscv32-esp-elf-g++ 15.3.0",
         "rows": [{"arm": "owning", "stack_bytes": 6592}]}
NEXT = footprint.NEXT_RELEASE


def manifest(nodes=True):
    """@brief A manifest built as the release builds it, with or without the node rows."""
    with tempfile.TemporaryDirectory() as d:
        size, stack = pathlib.Path(d) / "size.json", pathlib.Path(d) / "stack.json"
        size.write_text(json.dumps(SIZE))
        stack.write_text(json.dumps(STACK))
        node_args = [f"cortexm0={FIXTURES / 'footprint-cortexm0.json'}",
                     f"rv32={FIXTURES / 'rv32-footprint.json'}"] if nodes else []
        return cm.build("v9.9.9", "c" * 40, [f"full_node={size}"],
                        [f"transport_footprint={stack}"], node_args)


class RowsTest(unittest.TestCase):
    def test_every_figure_becomes_its_row(self):
        m0, rv, esp = footprint.rows(manifest())
        self.assertEqual([m0[0], rv[0], esp[0]],
                         ["Cortex-M0", "RV32 (ESP32-C6 core)", "ESP32-C6, ESP-IDF"])
        self.assertEqual((m0[1], m0[3], m0[4], m0[6]), ("NARROW", "14,192 B", "7,684 B", "v9.9.9"))
        self.assertIn("13.2.1", m0[5])
        self.assertEqual((rv[3], rv[4]), ("38,611 B", "7,268 B"))
        self.assertEqual((esp[1], esp[3], esp[4]), ("MID", "178,098 B", "36,629 B"))

    def test_a_manifest_without_the_node_rows_says_they_start_with_the_next_release(self):
        m0, rv, esp = footprint.rows(manifest(nodes=False))
        self.assertEqual((m0[3], rv[3]), (NEXT, NEXT))
        self.assertEqual(esp[3], "178,098 B")

    def test_no_manifest_is_three_next_release_rows(self):
        self.assertEqual([r[3] for r in footprint.rows(None)], [NEXT] * 3)
        self.assertIsNone(footprint.load("/nonexistent/consumption-manifest.json"))

    def test_a_corrupt_manifest_renders_next_release_and_never_fails_the_build(self):
        for bad in ("{not json", "[1, 2]", b"\xff\xfe"):
            with tempfile.TemporaryDirectory() as d:
                path = pathlib.Path(d) / "m.json"
                path.write_bytes(bad if isinstance(bad, bytes) else bad.encode())
                self.assertEqual([r[3] for r in footprint.rows(footprint.load(path))],
                                 [NEXT] * 3, bad)
        broken = manifest()
        broken["node"][0]["value"] = "14192"
        self.assertEqual(footprint.rows(broken)[0][3], NEXT)


if __name__ == "__main__":
    unittest.main()
