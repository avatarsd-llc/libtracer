#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for the release's consumption manifest (`tools/consumption_manifest.py`, #2892).

* `build` merges the size and stack gates' JSON, and the required-modules nodes' JSON, with
  the counted ledger's per-object RAM. Every
  figure carries its configuration, and the result matches the published schema. Pins and
  verdicts stay out, and a transport row the image does not link, or only reports, is left
  out too.
* The stdlib schema check names a missing field, an unknown field and a wrong constant.
* `render` writes the figures page, or the placeholder when no release has a manifest yet or
  the fetched one is corrupt, so a bad asset never fails the docs build.
  Neither uses the words requirement, limit or minimum.
* The docs' worked example (docs/examples/consumption_budget_check.py) passes a manifest
  within budget, fails one over budget, and fails a budgeted figure the manifest lacks.

Run with ``python3 -m unittest discover -s tools/tests`` (no third-party deps).
"""
import contextlib
import io
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

REPO = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO / "tools"))

import consumption_manifest as cm  # noqa: E402

SCHEMA = json.loads((REPO / "docs/_extra/consumption-manifest.schema.json").read_text())
EXAMPLE = REPO / "docs/examples/consumption_budget_check.py"
NODES = REPO / "tools/tests/fixtures/footprint"
TOOLCHAIN = "riscv32-esp-elf-g++ (crosstool-NG esp-15.3.0_20261030) 15.3.0"

SIZE = {"target": "esp32c6", "toolchain": TOOLCHAIN, "component_archive": "liblibtracer.a",
        "component_flash_bytes": 181504, "component_static_ram_bytes": 87017,
        "component_breakdown": {"Flash Code": 181504, "DIRAM": 87017},
        "app_total_image_bytes": 1, "app_used_by_memory_type": {}, "verdict": "REPORTED",
        "thresholds": {"max_flash_bytes": None, "max_static_ram_bytes": None},
        "transport_rows": [
            {"row": "stream (TCP)", "linked": True, "flash_bytes": 9326, "pin_bytes": 9326,
             "verdict": "PASS"},
            {"row": "CAN", "linked": False, "flash_bytes": 0, "reason": "not in this image"}]}
STACK = {"target": "esp32c6", "toolchain": TOOLCHAIN,
         "rows": [{"row": "owning", "arm": "owning", "stack_bytes": 6592, "pin_bytes": 6592,
                   "missing_anchors": [], "recursion": [], "path": []}]}


class ManifestTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = pathlib.Path(self.tmp.name)
        (self.dir / "size.json").write_text(json.dumps(SIZE))
        (self.dir / "stack.json").write_text(json.dumps(STACK))

    def tearDown(self):
        self.tmp.cleanup()

    def build(self, nodes=(f"cortexm0={NODES / 'footprint-cortexm0.json'}",
                           f"rv32={NODES / 'rv32-footprint.json'}")):
        return cm.build("v9.9.9", "a" * 40, [f"full_node={self.dir / 'size.json'}"],
                        [f"transport_footprint={self.dir / 'stack.json'}"], list(nodes))

    def test_build_merges_the_gates_and_matches_the_schema(self):
        m = self.build()
        self.assertEqual(cm.check(m, SCHEMA), [])
        self.assertEqual([f["value"] for f in m["stack"]], [6592])
        self.assertEqual([f["id"] for f in m["flash"]],
                         ["full_node: libtracer component", "full_node: stream (TCP)"])
        self.assertEqual(m["static_ram"][0]["by_memory_type"]["DIRAM"], 87017)
        self.assertTrue(m["object_ram"], "the ledger's per-object RAM rows are in")
        for section in ("stack", "flash", "static_ram"):
            for fig in m[section]:
                self.assertEqual(fig["config"]["kconfig"]["CONFIG_COMPILER_OPTIMIZATION_SIZE"], "y")
        text = json.dumps(m)
        for gate_word in ('"pin_bytes"', '"verdict"', '"thresholds"'):
            self.assertNotIn(gate_word, text, "the manifest reports figures, not gates")

    def test_build_carries_the_required_modules_nodes(self):
        m = self.build()
        self.assertEqual(cm.check(m, SCHEMA), [])
        self.assertEqual([(f["id"], f["value"]) for f in m["node"]],
                         [("Cortex-M0 node: flash", 14192), ("Cortex-M0 node: static RAM", 7684),
                          ("RV32 node: flash", 38611), ("RV32 node: static RAM", 7268)])
        cfg = m["node"][0]["config"]
        self.assertEqual(cfg["target"], "cortex-m0")
        self.assertIn("13.2.1", cfg["toolchain"])
        self.assertIn("rope", cfg["required_modules"])
        text = json.dumps(m["node"])
        for gate_word in ('"max_flash_bytes"', '"headroom_bytes"', '"verdict"'):
            self.assertNotIn(gate_word, text, "the node figures carry no budget or verdict")

    def test_a_manifest_without_nodes_still_matches_the_schema(self):
        m = self.build(nodes=())
        self.assertEqual(m["node"], [])
        del m["node"]  # a manifest of an earlier release has no node section
        self.assertEqual(cm.check(m, SCHEMA), [])
        self.assertNotIn("Required-modules node", cm.render(m))

    def test_an_unknown_node_is_refused(self):
        with self.assertRaises(SystemExit):
            self.build(nodes=(f"avr={NODES / 'footprint-cortexm0.json'}",))

    def test_check_names_what_does_not_match(self):
        m = self.build()
        del m["stack"][0]["unit"]
        m["flash"][0]["verdict"] = "PASS"
        m["schema_version"] = 2
        problems = cm.check(m, SCHEMA)
        self.assertTrue(any("missing 'unit'" in p for p in problems), problems)
        self.assertTrue(any("unknown 'verdict'" in p for p in problems), problems)
        self.assertTrue(any("schema_version" in p for p in problems), problems)

    def test_cli_writes_the_manifest(self):
        out = self.dir / "m.json"
        with contextlib.redirect_stdout(io.StringIO()):
            rc = cm.main(["build", "--release", "v9.9.9", "--commit", "b" * 40,
                          "--size", f"full_node={self.dir / 'size.json'}",
                          "--stack", f"transport_footprint={self.dir / 'stack.json'}",
                          "--node", f"cortexm0={NODES / 'footprint-cortexm0.json'}",
                          "--out", str(out)])
        self.assertEqual(rc, 0)
        written = json.loads(out.read_text())
        self.assertEqual(written["release"], "v9.9.9")
        self.assertEqual(len(written["node"]), 2)

    def test_render_frames_figures_as_measured_consumption(self):
        page = cm.render(self.build())
        placeholder = cm.render(None)
        self.assertIn("Measured consumption for this release", page)
        self.assertIn("6,592 bytes", page)
        self.assertIn("| Cortex-M0 node: flash | 14,192 bytes | cortex-m0 |", page)
        self.assertIn("next release", placeholder)
        for text in (page, placeholder, cm.FRAMING):
            for word in ("requirement", "limit", "minimum"):
                self.assertNotIn(word, text.lower())

    def test_render_falls_back_to_the_placeholder(self):
        out = self.dir / "page.md"
        for content in ("{not json", "[1, 2]", json.dumps({"release": "v9.9.9"}), None):
            path = self.dir / "fetched.json"
            path.unlink(missing_ok=True)
            if content is not None:
                path.write_text(content)
            with contextlib.redirect_stdout(io.StringIO()):
                rc = cm.main(["render", "--manifest", str(path), "--out", str(out)])
            self.assertEqual(rc, 0, content)
            self.assertEqual(out.read_text(), cm.render(None), content)

    def test_example_budget_check(self):
        manifest = self.dir / "m.json"
        manifest.write_text(json.dumps(self.build()))
        stack_id = "esp_ws_client_link_t::recv_loop, owning delivery"
        for budget, want in (({"stack": {stack_id: 8192}}, 0), ({"stack": {stack_id: 4096}}, 1),
                             ({"flash": {"no such figure": 1}}, 1)):
            budgets = self.dir / "b.json"
            budgets.write_text(json.dumps(budget))
            rc = subprocess.run([sys.executable, str(EXAMPLE), str(manifest), str(budgets)],
                                capture_output=True, text=True, env=dict(os.environ)).returncode
            self.assertEqual(rc, want, budget)


if __name__ == "__main__":
    unittest.main()
