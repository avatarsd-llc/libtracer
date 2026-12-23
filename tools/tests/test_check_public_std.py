#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for the public-std ratchet (`tools/check_public_std.py`, #1781).

* code is counted, prose is not: comments, string literals, raw strings and digit
  separators never produce or hide a hit;
* views and non-owning std types are not counted;
* the ratchet fails a rise, a new header or type, and a stale (dropped) pin;
* ``repin`` only lowers and removes pins, never adds or raises one;
* core isolation (#3251): a platform, thread or non-core libtracer include in a core file is
  counted, and an unpinned one fails the gate; private headers are walked transitively, and
  a missing or empty core source group fails by name. The fixture tree adds a socket include and a
  link-header include to a core header and a core source, and the gate refuses both.

Run with ``python3 -m unittest discover -s tools/tests -p "test_check_public_std.py"``.
"""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import check_public_std as gate  # noqa: E402


def _types(text: str) -> list:
    return [t for _, t, _ in gate.scan_text(text)]


class ScanTest(unittest.TestCase):
    def test_code_is_counted(self):
        self.assertEqual(_types("std::vector<std::byte> f(std::string s);"), ["vector", "string"])
        self.assertEqual(_types("auto p = std::make_shared<int>(1);"), ["make_shared"])
        self.assertEqual(_types("std::pmr::vector<int> v;"), ["vector"])

    def test_prose_is_not(self):
        text = (
            "// std::vector in a line comment\n"
            "/* std::string in a block\n   comment */ int x;\n"
            'const char* s = "std::function";\n'
            'auto r = R"x(std::unique_ptr)x";\n'
            "char c = 'v';\n"
        )
        self.assertEqual(_types(text), [])

    def test_views_and_non_owning_are_not(self):
        text = ("std::string_view a; std::span<const std::byte> b; std::array<int, 2> c;\n"
                "std::optional<int> d; std::pmr::memory_resource* e; std::function_ref f;\n")
        self.assertEqual(_types(text), [])

    def test_digit_separator_does_not_swallow_the_line(self):
        self.assertEqual(_types("auto n = 1'000; std::vector<int> v;"), ["vector"])

    def test_line_numbers_survive_stripping(self):
        hits = gate.scan_text("/* a\n b\n */\nstd::deque<int> q;\n")
        self.assertEqual([(n, t) for n, t, _ in hits], [(4, "deque")])


PINS = {"cpp/core/include/libtracer/a.hpp": {"owner": "#1", "counts": {"vector": 2}}}


class RatchetTest(unittest.TestCase):
    def test_at_pin_passes(self):
        self.assertEqual(gate.check({"cpp/core/include/libtracer/a.hpp": {"vector": 2}}, PINS), [])

    def test_rise_fails(self):
        errors = gate.check({"cpp/core/include/libtracer/a.hpp": {"vector": 3}}, PINS)
        self.assertTrue(any("rose" in e for e in errors))

    def test_new_type_or_header_fails(self):
        errors = gate.check({"cpp/core/include/libtracer/a.hpp": {"vector": 2, "string": 1},
                             "cpp/core/include/libtracer/b.hpp": {"map": 1}}, PINS)
        self.assertEqual(sum("is new" in e for e in errors), 2)

    def test_drop_is_stale_until_repinned(self):
        measured = {"cpp/core/include/libtracer/a.hpp": {"vector": 1}}
        self.assertTrue(any("dropped" in e for e in gate.check(measured, PINS)))
        lowered = gate.repin(measured, PINS)
        self.assertEqual(lowered["cpp/core/include/libtracer/a.hpp"]["counts"], {"vector": 1})
        self.assertEqual(lowered["cpp/core/include/libtracer/a.hpp"]["owner"], "#1")
        self.assertEqual(gate.check(measured, lowered), [])

    def test_drop_to_zero_removes_the_pin(self):
        self.assertTrue(gate.check({}, PINS))
        self.assertEqual(gate.repin({}, PINS), {})

    def test_repin_never_adds_or_raises(self):
        measured = {"cpp/core/include/libtracer/a.hpp": {"vector": 5},
                    "cpp/core/include/libtracer/b.hpp": {"map": 1}}
        self.assertEqual(gate.repin(measured, PINS), PINS)


def _includes(text: str) -> list:
    return [k for _, k, _ in gate.scan_includes(text)]


class CoreIsolationTest(unittest.TestCase):
    def test_platform_thread_and_link_includes_are_counted(self):
        text = ("#include <sys/socket.h>\n#include <mutex>\n#include \"libtracer/transport_tcp.hpp\"\n"
                "#include <lwip/sockets.h>\n#include <unistd.h>\n")
        self.assertEqual(_includes(text), ["include:sys/socket.h", "include:mutex",
                                           "include:libtracer/transport_tcp.hpp",
                                           "include:lwip/sockets.h", "include:unistd.h"])

    def test_core_std_and_the_override_hook_are_not(self):
        text = ("#include <atomic>\n#include <span>\n#include \"libtracer/core/graph.hpp\"\n"
                "#include <libtracer/config_override.hpp>\n// #include <thread>\n")
        self.assertEqual(_includes(text), [])

    def test_a_new_forbidden_include_in_core_fails_the_gate(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            hdr = root / gate.CORE_HEADERS / "graph.hpp"
            src = root / "cpp" / "core" / "src"
            hdr.parent.mkdir(parents=True)
            src.mkdir(parents=True)
            hdr.write_text("#include <sys/socket.h>\n", encoding="utf-8")
            (src / "graph.cpp").write_text('#include "libtracer/transport_tcp.hpp"\n'
                                           '#include "graph_fields.hpp"\n', encoding="utf-8")
            (src / "graph_fields.hpp").write_text("#include <thread>\n", encoding="utf-8")
            (src / "loopback.cpp").write_text("#include <thread>\n", encoding="utf-8")
            (src / "fwd_router.cpp").write_text("", encoding="utf-8")
            (root / gate.CORE_SOURCE_LIST).parent.mkdir(parents=True)
            (root / gate.CORE_SOURCE_LIST).write_text(
                'set(LIBTRACER_SOURCES_CORE\n    "${_libtracer_src}/graph.cpp"\n)\n'
                'set(LIBTRACER_SOURCES_CORE_NET_PLANE\n    "${_libtracer_src}/fwd_router.cpp"\n)\n'
                'set(LIBTRACER_SOURCES_LINKS_BASE\n    "${_libtracer_src}/loopback.cpp"\n)\n',
                encoding="utf-8")
            measured = gate.counts(gate.scan_core(root))
            self.assertEqual(measured, {
                "cpp/core/include/libtracer/core/graph.hpp": {"include:sys/socket.h": 1},
                "cpp/core/src/graph.cpp": {"include:libtracer/transport_tcp.hpp": 1},
                "cpp/core/src/graph_fields.hpp": {"include:thread": 1},
            })
            errors = gate.check(measured, {})
            self.assertEqual(len(errors), 3)
            self.assertTrue(all("is new" in e for e in errors))


    def _tree(self, d: str, source_list: str) -> Path:
        root = Path(d)
        (root / gate.CORE_HEADERS).mkdir(parents=True)
        (root / "cpp" / "core" / "src").mkdir(parents=True)
        (root / gate.CORE_SOURCE_LIST).parent.mkdir(parents=True)
        (root / gate.CORE_SOURCE_LIST).write_text(source_list, encoding="utf-8")
        return root

    def test_a_missing_or_empty_core_group_fails_by_name(self):
        net = 'set(LIBTRACER_SOURCES_CORE_NET_PLANE\n    "${_libtracer_src}/fwd_router.cpp"\n)\n'
        with tempfile.TemporaryDirectory() as d:
            root = self._tree(d, net)
            (root / "cpp" / "core" / "src" / "fwd_router.cpp").write_text("", encoding="utf-8")
            with self.assertRaisesRegex(gate.SourceListError, r"LIBTRACER_SOURCES_CORE is missing"):
                gate.core_files(root)
        with tempfile.TemporaryDirectory() as d:
            root = self._tree(d, 'set(LIBTRACER_SOURCES_CORE\n    "${_libtracer_src}/graph.cpp"\n)\n'
                                 "set(LIBTRACER_SOURCES_CORE_NET_PLANE\n)\n")
            (root / "cpp" / "core" / "src" / "graph.cpp").write_text("", encoding="utf-8")
            with self.assertRaisesRegex(gate.SourceListError, r"CORE_NET_PLANE is missing or names no"):
                gate.core_files(root)

    def test_private_headers_are_walked_transitively(self):
        with tempfile.TemporaryDirectory() as d:
            root = self._tree(d, 'set(LIBTRACER_SOURCES_CORE\n    "${_libtracer_src}/graph.cpp"\n)\n'
                                 'set(LIBTRACER_SOURCES_CORE_NET_PLANE\n    "${_libtracer_src}/fwd.cpp"\n)\n')
            src = root / "cpp" / "core" / "src"
            (src / "graph.cpp").write_text('#include "a.hpp"\n', encoding="utf-8")
            (src / "fwd.cpp").write_text("", encoding="utf-8")
            (src / "a.hpp").write_text('#include "b.hpp"\n', encoding="utf-8")
            (src / "b.hpp").write_text("#include <mutex>\n", encoding="utf-8")
            self.assertEqual(gate.counts(gate.scan_core(root)),
                             {"cpp/core/src/b.hpp": {"include:mutex": 1}})

if __name__ == "__main__":
    unittest.main()
