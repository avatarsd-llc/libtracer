# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for tools/check_bench_image.py (#3720): each rule passes the shipped layout and fails its mutant."""

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import check_bench_image as cbi  # noqa: E402

FACTORY = ("factory", 0, 0, 0x10000, 0x1D0000)


def _table(*entries) -> bytes:
    """A built partition table: 32-byte entries, the MD5 entry, then 0xFF padding."""
    blob = b"".join(cbi.ENTRY.pack(cbi.MAGIC, t, s, o, n, name.encode(), 0) for name, t, s, o, n in entries)
    return (blob + b"\xeb\xeb" + b"\xff" * 30).ljust(0xC00, b"\xff")


def _image(root: Path, app_size: int, *entries, sdkconfig=None) -> Path:
    if sdkconfig is not None:
        (root / "sdkconfig").write_text(sdkconfig, encoding="utf-8")
    (root / "partition_table").mkdir(parents=True)
    (root / "partition_table" / "partition-table.bin").write_bytes(_table(*entries))
    (root / "app.bin").write_bytes(b"\0" * app_size)
    manifest = {
        "partition-table": {"offset": "0x8000", "file": "partition_table/partition-table.bin"},
        "app": {"offset": "0x10000", "file": "app.bin"},
    }
    (root / "flasher_args.json").write_text(json.dumps(manifest), encoding="utf-8")
    return root


class CheckTest(unittest.TestCase):
    def run_check(self, app_size, *entries, nm="", sdkconfig=None):
        with tempfile.TemporaryDirectory() as t:
            return cbi.check(_image(Path(t), app_size, *entries, sdkconfig=sdkconfig), nm)

    def assert_one_error(self, errors, needle):
        self.assertEqual(len(errors), 1, errors)
        self.assertIn(needle, errors[0])

    def test_shipped_layout_passes_and_records_fields(self):
        errors, fields = self.run_check(0x8FE10, FACTORY, nm="42000000 T app_main\n         U memcpy\n")
        self.assertEqual(errors, [])
        self.assertEqual(fields["app_end"], "0x9fe10")
        self.assertEqual(fields["nvs"], "none")
        self.assertEqual(fields["partitions"], [{"name": "factory", "type": 0, "offset": "0x10000", "size": "0x1d0000"}])

    def test_app_reaching_the_limit_fails(self):
        self.assertEqual(self.run_check(0x1D0000 - 1, FACTORY)[0], [])
        self.assert_one_error(self.run_check(0x1D0000, FACTORY)[0], "the app ends at 0x1e0000")

    def test_nvs_partition_fails(self):
        errors, _ = self.run_check(0x1000, ("nvs", 1, 2, 0x9000, 0x6000), FACTORY)
        self.assertIn("'nvs' partition", errors[0])
        self.assertIn("overlaps the forbidden range [0x9000, 0xf000)", errors[1])

    def test_phy_init_partition_fails_even_outside_the_forbidden_ranges(self):
        self.assert_one_error(self.run_check(0x1000, ("phy_init", 1, 1, 0x8000, 0x1000), FACTORY)[0], "'phy_init' partition")

    def test_entry_overlapping_the_low_range_fails(self):
        self.assert_one_error(self.run_check(0x1000, ("data", 1, 0x81, 0xE000, 0x2000), FACTORY)[0], "[0x9000, 0xf000)")

    def test_entry_at_or_above_the_limit_fails(self):
        self.assert_one_error(self.run_check(0x1000, FACTORY, ("data", 1, 0x81, 0x1E0000, 0x1000))[0], "[0x1e0000,")

    def test_factory_not_at_the_app_offset_fails(self):
        self.assert_one_error(self.run_check(0x1000, ("factory", 0, 0, 0x20000, 0x1C0000))[0], "one entry at 0x10000")

    def test_factory_past_the_limit_fails(self):
        self.assert_one_error(self.run_check(0x1000, ("factory", 0, 0, 0x10000, 0x1D1000))[0], "[0x1e0000,")

    def test_nvs_symbols_in_the_elf_fail(self):
        nm = "42001234 T nvs_flash_init\n         U nvs_open\n42000000 T nvs::Page::load()\n42000010 T canvs_draw\n"
        errors, _ = self.run_check(0x1000, FACTORY, nm=nm)
        self.assertEqual(len(errors), 3, errors)
        self.assertTrue(all("the image may not touch NVS" in e for e in errors))
        self.assertIn("nvs_flash_init", " ".join(errors))

    def test_phy_init_data_in_a_partition_fails(self):
        self.assertEqual(self.run_check(0x1000, FACTORY, sdkconfig="# CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION is not set\n")[0], [])
        errors, _ = self.run_check(0x1000, FACTORY, sdkconfig="CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION=y\n")
        self.assert_one_error(errors, "CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION=y")


if __name__ == "__main__":
    unittest.main()
