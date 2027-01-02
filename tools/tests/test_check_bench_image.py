# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for tools/check_bench_image.py (#3720): each rule passes the shipped layout and fails its mutant."""

import hashlib
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import check_bench_image as cbi  # noqa: E402

FACTORY = ("factory", 0, 0, 0x10000, 0x1D0000)
NM = "42000000 T app_main\n         U memcpy\n"
SDKCONFIG = "CONFIG_PARTITION_TABLE_OFFSET=0x8000\n# CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION is not set\n"


def _entries(*entries) -> bytes:
    return b"".join(cbi.ENTRY.pack(cbi.MAGIC, t, s, o, n, name.encode(), 0) for name, t, s, o, n in entries)


def _table(*entries) -> bytes:
    """A built partition table as gen_esp32part.py writes it: entries, the MD5 record, 0xFF fill."""
    blob = _entries(*entries)
    return (blob + cbi.MD5_RECORD + hashlib.md5(blob).digest()).ljust(0xC00, b"\xff")


def _image(root: Path, app_size: int, table: bytes, table_at="0x8000", extra=None) -> Path:
    (root / "bootloader").mkdir(parents=True)
    (root / "bootloader" / "bootloader.bin").write_bytes(b"\0" * 0x5000)
    (root / "partition_table").mkdir()
    (root / "partition_table" / "partition-table.bin").write_bytes(table)
    (root / "app.bin").write_bytes(b"\0" * app_size)
    files = {"0x0": "bootloader/bootloader.bin", table_at: "partition_table/partition-table.bin", "0x10000": "app.bin"}
    for offset, (rel, size) in (extra or {}).items():
        (root / rel).write_bytes(b"\0" * size)
        files[offset] = rel
    manifest = {
        "flash_files": files,
        "partition-table": {"offset": table_at, "file": "partition_table/partition-table.bin"},
        "app": {"offset": "0x10000", "file": "app.bin"},
    }
    (root / "flasher_args.json").write_text(json.dumps(manifest), encoding="utf-8")
    return root


class _Image(unittest.TestCase):
    def run_table(self, table, nm=NM, sdkconfig=SDKCONFIG, app_size=0x1000, **image):
        with tempfile.TemporaryDirectory() as t:
            return cbi.check(_image(Path(t), app_size, table, **image), nm, sdkconfig)

    def run_check(self, app_size, *entries, **kw):
        return self.run_table(_table(*entries), app_size=app_size, **kw)

    def assert_one_error(self, errors, needle):
        self.assertEqual(len(errors), 1, errors)
        self.assertIn(needle, errors[0])


class CheckTest(_Image):
    def test_shipped_layout_passes_and_records_fields(self):
        errors, fields = self.run_check(0x8FE10, FACTORY)
        self.assertEqual(errors, [])
        self.assertEqual(fields["app_end"], "0x9fe10")
        self.assertEqual(fields["nvs"], "none")
        self.assertEqual(fields["partitions"], [{"name": "factory", "type": 0, "offset": "0x10000", "size": "0x1d0000"}])

    def test_app_reaching_the_limit_fails(self):
        self.assertEqual(self.run_check(0x1D0000 - 1, FACTORY)[0], [])
        self.assert_one_error(self.run_check(0x1D0000, FACTORY)[0], "the app ends at 0x1e0000, at or past the limit 0x1e0000")
        errors, _ = self.run_check(0x1D0001, FACTORY)
        self.assertIn("flashing app.bin writes [0x10000, 0x1e0001)", errors[1])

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
        nm = NM + "42001234 T nvs_flash_init\n         U nvs_open\n42000000 T nvs::Page::load()\n42000010 T canvs_draw\n"
        errors, _ = self.run_check(0x1000, FACTORY, nm=nm)
        self.assertEqual(len(errors), 3, errors)
        self.assertTrue(all("the image may not touch NVS" in e for e in errors))
        self.assertIn("nvs_flash_init", " ".join(errors))

    def test_empty_nm_output_fails(self):
        self.assert_one_error(self.run_check(0x1000, FACTORY, nm="\n")[0], "nm listed no symbols")

    def test_phy_init_data_in_a_partition_fails(self):
        sdkconfig = "CONFIG_PARTITION_TABLE_OFFSET=0x8000\nCONFIG_ESP_PHY_INIT_DATA_IN_PARTITION=y\n"
        self.assert_one_error(self.run_check(0x1000, FACTORY, sdkconfig=sdkconfig)[0], "CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION=y")

    def test_table_offset_missing_from_the_sdkconfig_fails(self):
        self.assert_one_error(self.run_check(0x1000, FACTORY, sdkconfig="")[0], "does not set CONFIG_PARTITION_TABLE_OFFSET=0x8000")

    def test_table_at_0x9000_fails(self):
        sdkconfig = "CONFIG_PARTITION_TABLE_OFFSET=0x9000\n"
        errors, _ = self.run_check(0x1000, FACTORY, table_at="0x9000", sdkconfig=sdkconfig)
        self.assertEqual(len(errors), 3, errors)
        self.assertIn("the partition-table is at 0x9000, not 0x8000", errors[0])
        self.assertIn("flashing partition_table/partition-table.bin writes [0x9000, 0x9c00)", errors[1])
        self.assertIn("does not set CONFIG_PARTITION_TABLE_OFFSET=0x8000", errors[2])

    def test_extra_flashed_file_at_the_limit_fails(self):
        errors, _ = self.run_check(0x1000, FACTORY, extra={"0x1e0000": ("extra.bin", 0x100)})
        self.assert_one_error(errors, "flashing extra.bin writes [0x1e0000, 0x1e0100)")

    def test_extra_flashed_file_in_the_low_range_fails(self):
        errors, _ = self.run_check(0x1000, FACTORY, extra={"0xe000": ("extra.bin", 0x100)})
        self.assert_one_error(errors, "overlaps the forbidden range [0x9000, 0xf000)")


class MalformedTableTest(_Image):
    def assert_malformed(self, table, needle):
        errors, fields = self.run_table(table)
        self.assertIn("malformed partition table", errors[0])
        self.assertIn(needle, errors[0])
        self.assertEqual(fields["partitions"], [])

    def test_the_shipped_table_format_parses(self):
        self.assertEqual(self.run_table(_table(FACTORY))[0], [])

    def test_table_cut_after_a_valid_entry_fails(self):
        self.assert_malformed(_entries(FACTORY), "not the MD5 record")

    def test_wrong_md5_fails(self):
        blob = _entries(FACTORY)
        self.assert_malformed((blob + cbi.MD5_RECORD + b"\0" * 16).ljust(0xC00, b"\xff"), "not the MD5 record")

    def test_entries_after_a_garbage_record_fail(self):
        blob = _entries(FACTORY)
        garbage = b"\x12\x34" + b"\0" * 30
        self.assert_malformed((blob + garbage + _table(("nvs", 1, 2, 0x9000, 0x6000))).ljust(0xC00, b"\xff"), "not the MD5 record")

    def test_data_after_the_md5_record_fails(self):
        self.assert_malformed(_table(FACTORY)[:0x40] + _entries(("nvs", 1, 2, 0x9000, 0x6000)) + b"\xff" * (0xC00 - 0x60), "data after its MD5 record")

    def test_partial_record_fails(self):
        self.assert_malformed(_table(FACTORY)[:-1], "not a whole number")


if __name__ == "__main__":
    unittest.main()
