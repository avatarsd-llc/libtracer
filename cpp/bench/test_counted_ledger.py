#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Decision-rule tests for the counted-metrics ledger (#2137).

Both directions of every rule are pinned: a raise fails AND a clean run passes; a fall
fails with a re-pin AND a fall inside the band passes; a missing row fails in warn mode
too; a pin that rises in a PR fails AND one with a new waiver passes; a moved pin with an
unchanged `moved_by` fails. They run in `counted-ledger.yml` before anything is built.

    python3 cpp/bench/test_counted_ledger.py
"""
from __future__ import annotations

import contextlib
import copy
import io
import json
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import counted_ledger as cl  # noqa: E402

TOOLCHAIN = "c++ 13.3.0"

COPIES = {
    "family": "copies", "title": "copies", "unit": "bytes", "per_payload": True,
    "instrument": "bench_peer_counts", "toolchain": TOOLCHAIN, "band_abs": 0, "band_pct": 0,
    "rows": [
        {"id": "ws @1024", "target": "WIDE", "source": "measured", "arm": "ws-relay-srv",
         "metric": "copy_bytes@1024", "payload": 1024, "value": 3150, "goal": 1024, "moved_by": "#1"},
        {"id": "httpd rx @1024", "target": "MID", "source": "static", "payload": 1024, "value": 2048,
         "goal": 1024, "moved_by": "#1", "basis": "read from the code"},
    ],
}
WAKE = {
    "family": "idle_wakeups", "title": "wakeups", "unit": "wakeups/s", "per_payload": False,
    "instrument": "bench_peer_counts", "toolchain": TOOLCHAIN, "band_abs": 5, "band_pct": 10,
    "rows": [{"id": "tcp-idle-32", "target": "WIDE", "source": "measured", "arm": "tcp-idle-32",
              "metric": "wakeups_per_s", "value": 330, "goal": 0, "moved_by": "#1"}],
}
RAM_FAM = {
    "family": "ram_per_peer", "title": "ram", "unit": "bytes", "per_payload": False,
    "instrument": "bench_conn_ram", "band_abs": 0, "band_pct": 0,
    "rows": [{"id": "tcp per peer", "target": "WIDE", "source": "ram_census", "arm": "tcp-server",
              "metric": "per_conn", "goal": 160, "moved_by": "#2134"}],
}
RAM_MEASURED = {
    "family": "ram_per_peer", "title": "ram", "unit": "bytes", "per_payload": False,
    "instrument": "bench_conn_ram", "band_abs": 0, "band_pct": 0,
    "rows": [{"id": "tcp remote subscription, blocks", "target": "WIDE", "source": "measured",
              "arm": "tcp-remote-sub", "metric": "sub_blocks", "unit": "blocks", "value": 6, "goal": 2,
              "moved_by": "#2171"}],
}
SWITCHES = {
    "family": "switches", "title": "switches", "unit": "switches", "per_payload": False,
    "instrument": "bench_peer_counts", "toolchain": TOOLCHAIN, "band_abs": 0.1, "band_pct": 0,
    "falls": "note",
    "rows": [{"id": "ws-relay-srv @4096", "target": "WIDE", "source": "measured", "arm": "ws-relay-srv",
              "metric": "vcsw@4096", "payload": 4096, "value": 0.99, "goal": None, "moved_by": "#1"}],
}
RAM = {"band_bytes": 8, "band_pct": 0.5, "activation": {"mode": "warn"},
       "pins": [{"arm": "tcp-server", "metric": "per_conn", "value": 280}]}


def ledger(*fams: dict, ram: dict = RAM) -> list[dict]:
    """@brief A loaded ledger built from in-memory family dicts."""
    return cl.load_texts({f["family"]: json.dumps(f) for f in fams}, json.dumps(ram))


def peer(**values: float) -> dict:
    """@brief A parsed transcript: arm__metric=value (dots and @ spelled _ and AT)."""
    out = {}
    for k, v in values.items():
        arm, metric = k.split("__")
        out[(arm.replace("_", "-"), metric.replace("AT", "@"))] = {"n": 3, "median": v, "min": v, "max": v}
    return out


def run_gate(led, peer_rows, conn_rows=None, toolchain=TOOLCHAIN, mode="fail", ram=RAM):
    with contextlib.redirect_stdout(io.StringIO()):
        return cl.gate_rows(led, peer_rows, conn_rows or {}, ram, toolchain, mode)


class transcript_tests(unittest.TestCase):
    def test_parses_floats_and_padded_columns(self):
        rows = cl.parse_rows("RESULT arm=ws-relay-srv metric=vcsw@64 n=3 median=0.97 min=0.94 max=1.00\n"
                             "RESULT arm=tcp-server   metric=per_conn    n=3 median=280 min=280 max=280\n"
                             "# comment\n")
        self.assertEqual(rows[("ws-relay-srv", "vcsw@64")]["median"], 0.97)
        self.assertEqual(rows[("tcp-server", "per_conn")]["max"], 280.0)


class gate_tests(unittest.TestCase):
    def test_exact_count_passes(self):
        _, fails, warns = run_gate(ledger(COPIES), peer(ws_relay_srv__copy_bytesAT1024=3150))
        self.assertEqual((fails, warns), ([], []))

    def test_one_byte_more_fails(self):
        _, fails, _ = run_gate(ledger(COPIES), peer(ws_relay_srv__copy_bytesAT1024=3151))
        self.assertEqual(len(fails), 1)
        self.assertIn("rose", fails[0])

    def test_a_fall_fails_with_a_repin(self):
        _, fails, _ = run_gate(ledger(COPIES), peer(ws_relay_srv__copy_bytesAT1024=1024))
        self.assertEqual(len(fails), 1)
        self.assertIn("RE-PIN", fails[0])

    def test_a_switches_fall_is_a_note_not_a_failure(self):
        # #3388: nightly 51893121639 read 0.83 on the 0.99 pin, from load alone.
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            _, fails, warns = cl.gate_rows(ledger(SWITCHES), peer(ws_relay_srv__vcswAT4096=0.83), {}, RAM,
                                           TOOLCHAIN, "fail")
        self.assertEqual((fails, warns), ([], []))
        self.assertIn("a fall is a note", out.getvalue())

    def test_a_switches_rise_past_the_band_fails_by_name(self):
        _, fails, _ = run_gate(ledger(SWITCHES), peer(ws_relay_srv__vcswAT4096=1.10))
        self.assertEqual(len(fails), 1)
        self.assertIn("switches/ws-relay-srv @4096 rose", fails[0])
        _, fails, _ = run_gate(ledger(SWITCHES), peer(ws_relay_srv__vcswAT4096=1.09))
        self.assertEqual(fails, [])

    def test_the_checked_in_switches_family_is_rise_only(self):
        raw = json.loads((pathlib.Path(__file__).parent / "ledger" / "switches.json").read_text())
        self.assertEqual(raw.get("falls"), "note")
        for name in ("copies", "syscalls", "ram_per_peer", "idle_wakeups"):
            other = json.loads((pathlib.Path(__file__).parent / "ledger" / f"{name}.json").read_text())
            self.assertNotIn("falls", other, f"{name} keeps the two-sided rule")

    def test_inside_the_band_passes(self):
        _, fails, _ = run_gate(ledger(WAKE), peer(tcp_idle_32__wakeups_per_s=360))
        self.assertEqual(fails, [])
        _, fails, _ = run_gate(ledger(WAKE), peer(tcp_idle_32__wakeups_per_s=364))
        self.assertEqual(len(fails), 1)

    def test_static_rows_are_not_measured(self):
        _, fails, _ = run_gate(ledger(COPIES), peer(ws_relay_srv__copy_bytesAT1024=3150))
        self.assertFalse(any("httpd" in f for f in fails))

    def test_missing_row_fails_even_in_warn_mode(self):
        _, fails, _ = run_gate(ledger(COPIES), peer(other__x=1), mode="warn")
        self.assertEqual(len(fails), 1)
        self.assertIn("absent", fails[0])

    def test_warn_mode_downgrades_drift(self):
        _, fails, warns = run_gate(ledger(COPIES), peer(ws_relay_srv__copy_bytesAT1024=4000), mode="warn")
        self.assertEqual(fails, [])
        self.assertEqual(len(warns), 1)

    def test_other_toolchain_only_warns(self):
        _, fails, warns = run_gate(ledger(COPIES), peer(ws_relay_srv__copy_bytesAT1024=4000),
                                   toolchain="c++ 15.1.0")
        self.assertEqual(fails, [])
        self.assertEqual(len(warns), 1)

    def test_ram_rows_read_the_ram_pins_and_their_mode(self):
        led = ledger(RAM_FAM)
        self.assertEqual(led[0]["rows"][0]["value"], 280)
        _, fails, warns = run_gate(led, peer(x__y=1), peer(tcp_server__per_conn=300))
        self.assertEqual(fails, [])  # a census file in warn mode: its rows' drift only warns
        self.assertEqual(len(warns), 1)
        _, fails, warns = run_gate(led, peer(x__y=1), peer(tcp_server__per_conn=286))
        self.assertEqual((fails, warns), ([], []))  # inside ram_census's own 8 B band

    def test_census_rows_fail_when_the_census_file_fails(self):
        ram = {**RAM, "activation": {"mode": "fail"}}
        led = ledger({**RAM_FAM, "toolchain": TOOLCHAIN}, ram=ram)  # as ram_per_peer.json is
        _, fails, warns = run_gate(led, peer(x__y=1), peer(tcp_server__per_conn=296), ram=ram)
        self.assertEqual((len(fails), warns), (1, []))  # one 16 B class over its pin (#2827)
        _, fails, warns = run_gate(led, peer(x__y=1), peer(tcp_server__per_conn=280), ram=ram)
        self.assertEqual((fails, warns), ([], []))  # at its pin
        _, fails, warns = run_gate(led, peer(x__y=1), peer(tcp_server__per_conn=264), ram=ram)
        self.assertEqual((len(fails), warns), (1, []))  # below its pin: re-pin it
        _, fails, warns = run_gate(led, peer(x__y=1), peer(tcp_server__per_conn=296), ram=ram,
                                   mode="warn")
        self.assertEqual((fails, len(warns)), ([], 1))  # the gate's own warn mode still caps it
        _, fails, warns = run_gate(led, peer(x__y=1), peer(tcp_server__per_conn=296), ram=ram,
                                   toolchain="other 1.0")
        self.assertEqual((fails, len(warns)), ([], 1))  # and so does another toolchain

    def test_the_checked_in_census_pins_fail(self):
        ram = json.loads(cl.RAM_PINS.read_text())
        self.assertEqual(ram["activation"]["mode"], "fail")  # #2827

    def test_measured_ram_rows_read_the_conn_transcript_and_fail(self):
        led = ledger(RAM_MEASURED)
        _, fails, _ = run_gate(led, peer(tcp_remote_sub__sub_blocks=6), peer(tcp_remote_sub__sub_blocks=7))
        self.assertEqual(len(fails), 1)  # read from conn, not peer; a ledger pin, so it fails
        _, fails, warns = run_gate(led, peer(x__y=1), peer(tcp_remote_sub__sub_blocks=6))
        self.assertEqual((fails, warns), ([], []))
        _, fails, _ = run_gate(led, peer(x__y=1), peer(other__sub_blocks=6))
        self.assertEqual(len(fails), 1)  # a conn transcript without the row: not measured

    def test_ram_rows_without_a_transcript_are_skipped(self):
        table, fails, _ = run_gate(ledger(RAM_FAM), peer(x__y=1))
        self.assertEqual(fails, [])
        self.assertTrue(any("not measured" in t for t in table))


class diff_tests(unittest.TestCase):
    def moved(self, value, moved_by="#2", waiver=None):
        head = copy.deepcopy(COPIES)
        row = head["rows"][1]
        row["value"], row["moved_by"] = value, moved_by
        if waiver:
            row["waiver"] = waiver
        return cl.diff_rows(ledger(COPIES), ledger(head))

    def test_unchanged_passes(self):
        self.assertEqual(cl.diff_rows(ledger(COPIES), ledger(COPIES)), [])

    def test_a_lowered_pin_naming_its_change_passes(self):
        self.assertEqual(self.moved(1024), [])

    def test_a_moved_pin_must_name_its_change(self):
        problems = self.moved(1024, moved_by="#1")
        self.assertEqual(len(problems), 1)
        self.assertIn("moved_by", problems[0])

    def test_a_raised_static_count_fails(self):
        problems = self.moved(4096)
        self.assertEqual(len(problems), 1)
        self.assertIn("rose", problems[0])

    def test_a_raise_with_a_new_waiver_passes(self):
        self.assertEqual(self.moved(4096, waiver="#9999 accepted"), [])

    def test_a_removed_row_fails(self):
        head = copy.deepcopy(COPIES)
        head["rows"].pop()
        self.assertEqual(len(cl.diff_rows(ledger(COPIES), ledger(head))), 1)

    def test_a_raised_ram_pin_fails_without_a_moved_by(self):
        raised = copy.deepcopy(RAM)
        raised["pins"][0]["value"] = 300
        problems = cl.diff_rows(ledger(RAM_FAM), ledger(RAM_FAM, ram=raised))
        self.assertEqual(len(problems), 1)
        lowered = copy.deepcopy(RAM)
        lowered["pins"][0]["value"] = 200
        self.assertEqual(cl.diff_rows(ledger(RAM_FAM), ledger(RAM_FAM, ram=lowered)), [])


class schema_tests(unittest.TestCase):
    def test_static_row_needs_its_basis(self):
        bad = copy.deepcopy(COPIES)
        del bad["rows"][1]["basis"]
        with self.assertRaises(SystemExit):
            ledger(bad)

    def test_ram_row_may_not_carry_its_own_value(self):
        bad = copy.deepcopy(RAM_FAM)
        bad["rows"][0]["value"] = 1
        with self.assertRaises(SystemExit):
            ledger(bad)

    def test_unknown_family_is_refused(self):
        with self.assertRaises(SystemExit):
            cl.load_texts({"latency": json.dumps(COPIES)}, None)

    def test_the_checked_in_ledger_loads(self):
        led = cl.load_ledger()
        self.assertEqual([f["family"] for f in led], list(cl.FAMILIES))
        for fam in led:
            targets = {r["target"] for r in fam["rows"]}
            self.assertEqual(targets, {"WIDE", "MID"}, fam["family"])


class render_tests(unittest.TestCase):
    def test_copies_render_as_a_multiple_and_history_is_read(self):
        history = {"entries": {"s": [
            {"commit": {"id": "aaaaaaaa1111"}, "benches": [
                {"name": cl.series_name("copies", "ws-relay-srv", "copy_bytes@1024"), "value": 3266}]},
            {"commit": {"id": "bbbbbbbb2222"}, "benches": [
                {"name": cl.series_name("copies", "ws-relay-srv", "copy_bytes@1024"), "value": 3150}]},
        ]}}
        page = cl.render_markdown(ledger(COPIES, RAM_FAM), history)
        self.assertIn("3.08× (3150 B)", page)
        self.assertIn("`aaaaaaaa` → 3.08× (3150 B), 2 point(s)", page)
        self.assertIn("| tcp per peer | WIDE | measured (`ram_census_pins.json`) | 280 | 160 |", page)

    def test_a_row_unit_overrides_the_family_unit(self):
        page = cl.render_markdown(ledger(RAM_MEASURED), None)
        self.assertIn("| 6 blocks | 2 blocks |", page)


if __name__ == "__main__":
    unittest.main(verbosity=2)
