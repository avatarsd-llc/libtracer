#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for the esp32c6 per-transport flash rows (`tools/esp_size_gate.py`, #2401) and the
pin data file both esp gates read (`tools/esp_pins.py`, `tools/esp_pins.jsonl`, #3474).

* the data file is sorted, one row per line with a blank line between rows, and its text is
  what `esp_pins.dump` writes, so a re-pin moves only its own line;
* every flash pin names a row the size gate measures, on an image it builds;
* `esp_pins.py set` re-pins or removes a row and rewrites the file in sorted order;
* a flash row up to +64 B over its pin passes with a `::warning::`, past that it fails; a row
  under its pin passes and says "re-pin down" (#3474); another compiler on esp32c6 fails.

Run with ``python3 -m unittest discover -s tools/tests`` (no third-party deps).
"""
import contextlib
import io
import json
import os
import pathlib
import sys
import tempfile
import unittest
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tools"))

import esp_pins  # noqa: E402
import esp_size_gate as gate  # noqa: E402

STEMS = {row: stems for row, stems, _why in gate.TRANSPORT_ROWS}


def gate_main(image, flash_by_row, toolchain=gate.PINNED_TOOLCHAIN):
    """@brief Run the size gate's `main` on @p image with each row's objects at the given bytes.

    A row's bytes sit on its first object stem. @return (exit code, output).
    """
    files = {f"esp-idf/libtracer/libtracer.a:{STEMS[row][0]}.cpp.obj":
             {"memory_types": {"Flash Code": {"size": n}}} for row, n in flash_by_row.items()}
    archives = {"libtracer.a": {"memory_types": {"Flash Code": {"size": 1000},
                                                 "DRAM": {"size": 100}}}}
    summary = {"total_size": 1, "layout": []}
    with tempfile.TemporaryDirectory() as d:
        paths = {}
        for name, doc in (("files", files), ("components", archives), ("summary", summary)):
            paths[name] = pathlib.Path(d, f"{name}.json")
            paths[name].write_text(json.dumps(doc))
        argv = ["esp_size_gate.py", "--image", image, "--target", "esp32c6",
                "--toolchain", toolchain, "--components-json", str(paths["components"]),
                "--summary-json", str(paths["summary"]), "--files-json", str(paths["files"])]
        out = io.StringIO()
        with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, clear=False) as env, \
                contextlib.redirect_stdout(out):
            env.pop("GITHUB_STEP_SUMMARY", None)
            rc = gate.main()
        return rc, out.getvalue()


class PinFileTest(unittest.TestCase):

    def test_the_file_is_sorted_and_blank_separated(self):
        text = esp_pins.PINS_FILE.read_text(encoding="utf-8")
        self.assertEqual(text, esp_pins.dump(esp_pins.load()))
        lines = text.splitlines()
        self.assertTrue(all(line.strip() == "" for line in lines[1::2]))

    def test_every_flash_pin_names_a_measured_row_on_a_built_image(self):
        images = {"full_node", gate.FOOTPRINT_IMAGE}
        for gate_name, image, row in esp_pins.load():
            if gate_name == "flash":
                self.assertIn(image, images)
                self.assertIn(row, STEMS)

    def test_set_rewrites_sorted_and_removes(self):
        with tempfile.TemporaryDirectory() as d:
            f = pathlib.Path(d, "pins.jsonl")
            f.write_text(esp_pins.dump({("stack", "img", "b"): 2, ("flash", "img", "z"): 1}))
            self.assertEqual(esp_pins.main(["set", "flash", "img", "a", "9", "--file", str(f)]), 0)
            self.assertEqual(esp_pins.main(["set", "stack", "img", "b", "3", "--file", str(f)]), 0)
            self.assertEqual(list(esp_pins.load(f).items()),
                             [(("flash", "img", "a"), 9), (("flash", "img", "z"), 1),
                              (("stack", "img", "b"), 3)])
            self.assertEqual(esp_pins.main(["set", "flash", "img", "z", "-", "--file", str(f)]), 0)
            self.assertNotIn(("flash", "img", "z"), esp_pins.load(f))
            self.assertEqual(f.read_text(), esp_pins.dump(esp_pins.load(f)))

    def test_a_duplicate_row_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            f = pathlib.Path(d, "pins.jsonl")
            row = '{"gate": "flash", "image": "i", "row": "r", "pin": 1}'
            f.write_text(f"{row}\n\n{row}\n")
            with self.assertRaises(ValueError):
                esp_pins.load(f)


class FlashBandTest(unittest.TestCase):

    def setUp(self):
        self.full = esp_pins.pins_for("flash", "full_node")
        self.udp = "datagram (UDP)"

    def test_at_the_pins_passes(self):
        rc, out = gate_main("full_node", self.full)
        self.assertEqual(rc, 0, out)
        self.assertNotIn("::warning::", out)

    def test_within_the_band_warns_and_past_it_fails(self):
        rc, out = gate_main("full_node", dict(self.full, **{self.udp: self.full[self.udp] + 64}))
        self.assertEqual(rc, 0, out)
        self.assertIn("::warning::", out)
        self.assertIn("+64 B within the +64 B band", out)
        rc, out = gate_main("full_node", dict(self.full, **{self.udp: self.full[self.udp] + 65}))
        self.assertEqual(rc, 1, out)
        self.assertIn("past the +64 B band", out)

    def test_a_shrink_passes_and_says_re_pin_down(self):
        rc, out = gate_main("full_node", dict(self.full, **{self.udp: self.full[self.udp] - 10}))
        self.assertEqual(rc, 0, out)
        self.assertIn("10 B under: re-pin down", out)

    def test_the_footprint_image_compares_its_own_rows(self):
        fp = esp_pins.pins_for("flash", gate.FOOTPRINT_IMAGE)
        can = "CAN (transport_can + TWAI link)"
        rc, out = gate_main(gate.FOOTPRINT_IMAGE, dict(fp, **{can: fp[can] + 65}))
        self.assertEqual(rc, 1, out)
        rc, out = gate_main(gate.FOOTPRINT_IMAGE, fp)
        self.assertEqual(rc, 0, out)
        self.assertIn("pinned on full_node, not on this image", out)

    def test_another_toolchain_fails(self):
        rc, out = gate_main("full_node", self.full, toolchain="g++ 99")
        self.assertEqual(rc, 1, out)
        self.assertIn("not the pinned toolchain", out)


if __name__ == "__main__":
    unittest.main()
