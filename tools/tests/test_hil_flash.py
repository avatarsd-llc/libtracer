# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for tools/hil/hil_flash.py's `stage` (#1557, #3560). No hardware."""

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "hil"))

import hil_flash  # noqa: E402


def _build(root: Path) -> Path:
    build = root / "build"
    (build / "bootloader").mkdir(parents=True)
    (build / "partition_table").mkdir()
    (build / "bootloader" / "bootloader.bin").write_bytes(b"b")
    (build / "partition_table" / "partition-table.bin").write_bytes(b"p")
    (build / "app.bin").write_bytes(b"a")
    manifest = {
        "flash_files": {
            "0x0": "bootloader/bootloader.bin",
            "0x8000": "partition_table/partition-table.bin",
            "0x10000": "app.bin",
        }
    }
    (build / hil_flash.MANIFEST).write_text(json.dumps(manifest), encoding="utf-8")
    return build


class StageTest(unittest.TestCase):
    def test_stages_payloads_sdkconfig_and_commit(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            build = _build(root)
            cfg = root / "sdkconfig"
            cfg.write_text("CONFIG_IDF_TARGET=\"esp32c6\"\n", encoding="utf-8")
            out = root / "out"
            staged = hil_flash.stage(build, out, {"note": "n"}, cfg, "0123abcd")
            self.assertEqual(len(staged), 3)
            for rel in staged:
                self.assertTrue((out / rel).is_file(), rel)
            self.assertTrue((out / hil_flash.MANIFEST).is_file())
            self.assertIn("esp32c6", (out / "sdkconfig").read_text(encoding="utf-8"))
            self.assertEqual((out / hil_flash.COMMIT_FILE).read_text(encoding="utf-8"), "0123abcd\n")

    def test_without_extras_stages_only_the_image(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            out = root / "out"
            hil_flash.stage(_build(root), out)
            self.assertFalse((out / "sdkconfig").exists())
            self.assertFalse((out / hil_flash.COMMIT_FILE).exists())

    def test_missing_payload_is_an_error(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            build = _build(root)
            (build / "app.bin").unlink()
            with self.assertRaises(SystemExit):
                hil_flash.stage(build, root / "out")

    def test_missing_sdkconfig_is_an_error(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            with self.assertRaises(SystemExit):
                hil_flash.stage(_build(root), root / "out", None, root / "nope")


if __name__ == "__main__":
    unittest.main()
