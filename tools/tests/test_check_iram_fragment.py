#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for the hot-path linker fragment check (`tools/check_iram_fragment.py`, #3288).

The `objdump -h` and map samples are excerpts of real GNU binutils output for libtracer.a (built
for arm-none-eabi and linked through ESP-IDF's own linker-script generator), shortened by hand.
"""
import io
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import check_iram_fragment as cif  # noqa: E402

FAN_OUT = "_ZN2tr5graph7graph_t7fan_outEPNS0_8vertex_tERKNS0_7value_tE"
SEND = "_ZN2tr3net6detail11socket_sendEiRK6msghdr"
WRITE = "_ZN2tr5graph7graph_t10write_implEv"

FRAGMENT = f"""# A comment.
#   not placed: tr::graph::vertex_t::copy_published: inline in a header

[mapping:libtracer_iram_delivery]
archive: libtracer.a
entries:
    # The fan-out.
    graph:{FAN_OUT} (noflash_text)
    graph:{WRITE} (noflash_text)
"""

OBJDUMP = f"""In archive libtracer.a:

graph.cpp.obj:     file format elf32-littleriscv
rw-r--r-- 0/0 1234 Jan  1 00:00 1970 graph.cpp.obj

Sections:
Idx Name          Size      VMA       LMA       File off  Algn
  0 .text         00000000  00000000  00000000  00000034  2**1
                  CONTENTS, ALLOC, LOAD, READONLY, CODE
 41 .text.{FAN_OUT} 0000013c  00000000  00000000  00000050  2**2
                  CONTENTS, ALLOC, LOAD, RELOC, READONLY, CODE
 42 .text.{WRITE} 000001d8  00000000  00000000  00000190  2**2
                  CONTENTS, ALLOC, LOAD, RELOC, READONLY, CODE

socket_send_lwip.cpp.obj:     file format elf32-littleriscv

Sections:
Idx Name          Size      VMA       LMA       File off  Algn
  3 .text.{SEND} 0000004c  00000000  00000000  00000034  2**2
                  CONTENTS, ALLOC, LOAD, RELOC, READONLY, CODE
"""

MAP = f"""Discarded input sections

 .text._ZN2tr5graph7graph_t4nopeEv
                0x00000000       0x10 esp-idf/libtracer/libtracer.a(graph.cpp.obj)

Memory Configuration

Name             Origin             Length             Attributes
*default*        0x00000000         0xffffffff

Linker script and memory map

.iram0.text     0x40800000     0x1234
 *(.iram1 .iram1.*)
 *libtracer.a:graph.*(.literal.{FAN_OUT} .text.{FAN_OUT})
 .literal.{FAN_OUT}
                0x40802b80        0x8 esp-idf/libtracer/libtracer.a(graph.cpp.obj)
 .text.{FAN_OUT}
                0x40802b88      0x13c esp-idf/libtracer/libtracer.a(graph.cpp.obj)
                0x40802b88                {FAN_OUT}
 .iram1.5       0x40802cc4       0x20 esp-idf/freertos/libfreertos.a(tasks.c.obj)

.flash.text     0x42000020    0x20000
 .text.{WRITE}
                0x42000020      0x1d8 esp-idf/libtracer/libtracer.a(graph.cpp.obj)
 .text.main     0x42000200       0x40 esp-idf/main/libmain.a(app_main.cpp.obj)
"""


class ParseTest(unittest.TestCase):
    def test_entries_and_not_placed_lines_are_read(self):
        entries, declined, errors = cif.parse_fragment(FRAGMENT, "delivery.lf")
        self.assertEqual(entries, [("graph", FAN_OUT), ("graph", WRITE)])
        self.assertEqual(declined, {"tr::graph::vertex_t::copy_published": "inline in a header"})
        self.assertEqual(errors, [])

    def test_another_scheme_archive_or_shape_is_refused(self):
        for old, new in (("(noflash_text)", "(noflash)"), ("libtracer.a", "libmain.a"),
                         (f"graph:{WRITE}", "graph")):
            with self.subTest(new=new):
                self.assertTrue(cif.parse_fragment(FRAGMENT.replace(old, new), "x.lf")[2])

    def test_a_fragment_that_names_nothing_is_refused(self):
        text = FRAGMENT.split("    # The fan-out.")[0]
        self.assertEqual(cif.parse_fragment(text, "x.lf")[2], ["x.lf: names no function"])


class SourceTest(unittest.TestCase):
    GROUPS = {"delivery": [("graph", FAN_OUT)]}

    def check(self, ratchet, declined=(), groups=None, sources=("graph",)):
        return cif.check_sources(groups or self.GROUPS, dict.fromkeys(declined, "why"), ratchet,
                                 set(sources))

    def test_mangled_core_drops_return_type_and_arguments(self):
        self.assertEqual(cif.mangled_core("tr::graph::graph_t::fan_out("),
                         "2tr5graph7graph_t7fan_out")
        self.assertEqual(
            cif.mangled_core("std::optional<tr::net::fwd_hdr_t> tr::net::read_fwd_header<tr::x>"),
            "2tr3net15read_fwd_header")

    def test_a_ratchet_symbol_is_placed_or_declined(self):
        self.assertEqual(self.check(["tr::graph::graph_t::fan_out("]), [])
        self.assertEqual(self.check(["tr::graph::vertex_t::copy_published"],
                                    ["tr::graph::vertex_t::copy_published"]), [])
        self.assertIn("no fragment places it", self.check(["tr::graph::graph_t::admit"])[0])

    def test_a_prefix_of_a_placed_name_does_not_count(self):
        slice_ = {"delivery": [("graph", "_ZN2tr5graph7graph_t13fan_out_sliceEv")]}
        self.assertTrue(self.check(["tr::graph::graph_t::fan_out("], groups=slice_))

    def test_a_stale_or_contradicted_not_placed_line_is_refused(self):
        name = "tr::graph::graph_t::fan_out"
        self.assertIn("also marked", self.check([name], [name])[0])
        self.assertIn("does not pin it", self.check([name], ["tr::gone"])[0])

    def test_an_unknown_object_and_a_repeat_are_refused(self):
        self.assertIn("no source file graph.cpp", self.check([], sources=())[0])
        twice = {"a": [("graph", FAN_OUT)], "b": [("graph", FAN_OUT)]}
        self.assertIn("already in a", self.check([], groups=twice)[0])


class ArchiveTest(unittest.TestCase):
    def setUp(self):
        self.sections = cif.archive_sections(OBJDUMP)

    def test_sizes_are_read_per_object(self):
        self.assertEqual(self.sections[("graph", ".text." + FAN_OUT)], 0x13C)
        self.assertEqual(self.sections[("socket_send_lwip", ".text." + SEND)], 0x4C)

    def test_a_missing_symbol_fails(self):
        groups = {"delivery": [("graph", FAN_OUT), ("graph", WRITE + "x")]}
        errors = cif.check_archive(groups, self.sections)
        self.assertEqual(len(errors), 1)
        self.assertIn(WRITE + "x", errors[0])

    def test_a_clone_and_a_moved_function_are_named(self):
        sections = {("graph", f".text.{WRITE}.isra.0"): 8, ("other", ".text." + FAN_OUT): 8}
        errors = cif.check_archive({"g": [("graph", WRITE), ("graph", FAN_OUT)]}, sections)
        self.assertIn(f"split it into .text.{WRITE}.isra.0", errors[0])
        self.assertIn("it is in other", errors[1])

    def test_output_that_is_not_objdump_is_an_input_error(self):
        with self.assertRaises(cif.InputError):
            cif.archive_sections("objdump: libtracer.a: not found\n")


FIND = "_ZNK2tr5graph7graph_t8find_ptrEv"
RESOLVE = "_ZN2tr5graph13op_resolver_t7resolveEv"

RELOCS = f"""In archive libtracer.a:

graph.cpp.obj:     file format elf32-littleriscv

RELOCATION RECORDS FOR [.text.{WRITE}]:
OFFSET   TYPE              VALUE
00000008 R_RISCV_CALL_PLT  {FIND}
0000000c R_RISCV_RELAX     *ABS*
00000010 R_RISCV_CALL_PLT  .text.{FAN_OUT}+0x00000004
00000018 R_RISCV_PCREL_HI20  .LANCHOR0


RELOCATION RECORDS FOR [.debug_info]:
OFFSET   TYPE              VALUE
00000006 R_RISCV_32        {SEND}

op_resolve.cpp.obj:     file format elf32-xtensa-le

RELOCATION RECORDS FOR [.literal.{RESOLVE}]:
OFFSET   TYPE              VALUE
00000000 R_XTENSA_32       {FIND}
"""


class CallTest(unittest.TestCase):
    GROUPS = {"delivery": [("graph", WRITE)], "router": [("op_resolve", RESOLVE), ("graph", FIND)]}

    def test_code_and_literal_references_are_read_per_function(self):
        calls = cif.archive_calls(RELOCS)
        self.assertEqual(calls[("graph", WRITE)], {FIND, FAN_OUT, "*ABS*", ".LANCHOR0"})
        self.assertEqual(calls[("op_resolve", RESOLVE)], {FIND})
        self.assertEqual(len(calls), 2)

    def test_a_call_that_only_a_group_left_off_places_fails(self):
        # The delivery group named graph_t::write, whose first callee find_ptr only the router
        # group placed: with router off, the write ran from IRAM into flash.
        placed = {("graph", WRITE): (".iram0.text", 8), ("graph", FIND): (".flash.text", 8)}
        built = {"delivery": self.GROUPS["delivery"]}
        errors, _ = cif.check_calls(self.GROUPS, built, cif.archive_calls(RELOCS), placed)
        self.assertEqual(len(errors), 1)
        self.assertIn(f"{WRITE} calls {FIND}, which only the group router places", errors[0])
        for suffix in ("", ".part.0"):
            clone = {("graph", WRITE): (".iram0.text", 8), ("graph", FIND + suffix):
                     (".flash.text", 8)}
            calls = {("graph", WRITE): {FIND + suffix}}
            self.assertEqual(len(cif.check_calls(self.GROUPS, built, calls, clone)[0]), 1)

    def test_a_call_into_iram_passes_and_one_into_flash_is_listed(self):
        placed = {("graph", WRITE): (".iram0.text", 8), ("graph", FIND): (".iram0.text", 8),
                  ("graph", FAN_OUT): (".flash.text", 8)}
        errors, report = cif.check_calls(self.GROUPS, self.GROUPS, cif.archive_calls(RELOCS),
                                         placed)
        self.assertEqual(errors, [])
        self.assertEqual(report, ["delivery: 1 called functions of libtracer.a in flash",
                                  f"  {FAN_OUT}",
                                  "router: 0 called functions of libtracer.a in flash"])


class MapTest(unittest.TestCase):
    def test_a_placed_function_counts_its_literals(self):
        errors, report = cif.check_map({"delivery": [("graph", FAN_OUT)]}, cif.map_placements(MAP))
        self.assertEqual(errors, [])
        self.assertEqual(report, [f"delivery: {0x13C + 8} bytes of IRAM, 1 of 1 functions",
                                  f"     {0x13C + 8} graph:{FAN_OUT}"])

    def test_functions_are_listed_largest_first(self):
        placed = {("graph", FAN_OUT): (".iram0.text", 10), ("graph", WRITE): (".iram0.text", 20)}
        _, report = cif.check_map({"g": list(placed)}, placed)
        self.assertEqual(report[1:], [f"      20 graph:{WRITE}", f"      10 graph:{FAN_OUT}"])

    def test_a_clone_left_in_flash_fails_until_an_entry_names_it(self):
        for suffix in (".part.0", ".constprop.0", ".isra.0.part.1"):
            with self.subTest(suffix=suffix):
                clone = ("graph", FAN_OUT + suffix)
                row = (f" .text.{clone[1]}\n                0x42000300       0x90 "
                       "esp-idf/libtracer/libtracer.a(graph.cpp.obj)\n")
                placed = cif.map_placements(MAP + row)
                errors, _ = cif.check_map({"g": [("graph", FAN_OUT)]}, placed)
                self.assertEqual(len(errors), 1)
                self.assertIn(f"{clone[1]}: a clone of {FAN_OUT}, linked into .flash.text",
                              errors[0])
                placed[clone] = (".iram0.text", 0x90)
                entries = [("graph", FAN_OUT), clone]
                self.assertEqual(cif.check_map({"g": entries}, placed)[0], [])

    def test_a_clone_of_a_function_the_link_dropped_still_counts(self):
        placed = {("graph", FAN_OUT + ".constprop.0"): (".flash.text", 8),
                  ("graph", WRITE): (".iram0.text", 8)}
        errors, _ = cif.check_map({"g": [("graph", FAN_OUT), ("graph", WRITE)]}, placed)
        self.assertEqual(len(errors), 1)

    def test_another_objects_or_a_longer_name_is_not_a_clone(self):
        placed = {("graph", FAN_OUT): (".iram0.text", 8), ("other", FAN_OUT + ".part.0"):
                  (".flash.text", 8), ("graph", FAN_OUT + "x"): (".flash.text", 8)}
        self.assertEqual(cif.check_map({"g": [("graph", FAN_OUT)]}, placed)[0], [])

    def test_a_function_left_in_flash_fails(self):
        errors, _ = cif.check_map({"delivery": [("graph", FAN_OUT), ("graph", WRITE)]},
                                  cif.map_placements(MAP))
        self.assertEqual(len(errors), 1)
        self.assertIn("linked into .flash.text", errors[0])

    def test_a_dropped_function_is_listed_and_an_empty_group_fails(self):
        errors, report = cif.check_map({"udp": [("socket_send_lwip", SEND)]},
                                       cif.map_placements(MAP))
        self.assertEqual(errors, ["udp: no function of the group is in IRAM"])
        self.assertIn("unreferenced in this image", report[1])

    def test_a_discarded_section_is_not_a_placement(self):
        self.assertNotIn(("graph", "_ZN2tr5graph7graph_t4nopeEv"), cif.map_placements(MAP))

    def test_text_that_is_not_a_map_is_an_input_error(self):
        for text in ("", "Linker script and memory map\n\n.text 0x0 0x0\n"):
            with self.assertRaises(cif.InputError):
                cif.map_placements(text)


class MainTest(unittest.TestCase):
    def run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            status = cif.main(list(argv))
        return status, out.getvalue() + err.getvalue()

    def test_the_committed_fragments_match_the_sources(self):
        status, text = self.run_main()
        self.assertEqual(status, 0, text)

    def test_the_built_checks_end_to_end(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            (path / "delivery.lf").write_text(FRAGMENT)
            (path / "dump.txt").write_text(OBJDUMP)
            (path / "x.map").write_text(MAP)
            dump = path / "objdump"
            dump.write_text(f"#!/bin/sh\ncat '{path}/dump.txt'\n")
            dump.chmod(0o755)
            common = ("--fragments", folder)
            built = ("--archive", "libtracer.a", "--objdump", str(dump))
            self.assertEqual(self.run_main(*common, *built)[0], 0)
            status, text = self.run_main(*common, "--map", str(path / "x.map"))
            self.assertEqual(status, 1)
            self.assertIn(WRITE, text)
            status, text = self.run_main(*common, "--off-map", str(path / "x.map"))
            self.assertEqual(status, 1)
            self.assertIn("option off", text)
            self.assertEqual(self.run_main(*common, "--groups", "nope")[0], 2)
            self.assertEqual(self.run_main(*common, "--map", str(path / "no.map"))[0], 2)


if __name__ == "__main__":
    unittest.main()
