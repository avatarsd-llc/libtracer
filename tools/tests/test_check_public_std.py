#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for the public-std ratchet (`tools/check_public_std.py`, #1781).

* code is counted, prose is not: comments, string literals, raw strings and digit
  separators never produce or hide a hit;
* views and non-owning std types are not counted;
* the ratchet fails a rise, a new header or type, and a stale (dropped) pin;
* ``repin`` only lowers and removes pins, never adds or raises one;
* link module isolation (#3254): each link module may include only core, links/common, the
  seams, its declared dependencies and itself, and its groups must exist;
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


CORE, LINKS_COMMON = gate.MODULES[:2]


def _includes(text: str) -> list:
    return [k for _, k, _ in gate.scan_includes(text)]


class CoreIsolationTest(unittest.TestCase):
    def test_platform_thread_and_link_includes_are_counted(self):
        text = ("#include <sys/socket.h>\n#include <mutex>\n#include \"libtracer/tcp/transport_tcp.hpp\"\n"
                "#include <lwip/sockets.h>\n#include <unistd.h>\n")
        self.assertEqual(_includes(text), ["include:sys/socket.h", "include:mutex",
                                           "include:libtracer/tcp/transport_tcp.hpp",
                                           "include:lwip/sockets.h", "include:unistd.h"])

    def test_core_std_and_the_override_hook_are_not(self):
        text = ("#include <atomic>\n#include <span>\n#include \"libtracer/core/graph.hpp\"\n"
                "#include <libtracer/config_override.hpp>\n// #include <thread>\n")
        self.assertEqual(_includes(text), [])

    def test_the_seam_headers_are_allowed_and_nothing_else_under_platform(self):
        # The seam contract (#3253): core and the links include the platform's seams by these
        # header names; a block's own header, or a system header, stays forbidden.
        seams = "".join(f'#include "libtracer/platform/{s}.hpp"\n' for s in gate.SEAMS)
        self.assertEqual(_includes(seams), [])
        self.assertEqual(_includes('#include "libtracer/platform/posix_endpoint.hpp"\n'
                                   '#include <libtracer/platform/sync_extra.hpp>\n'),
                         ["include:libtracer/platform/posix_endpoint.hpp",
                          "include:libtracer/platform/sync_extra.hpp"])

    def test_a_new_forbidden_include_in_core_fails_the_gate(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            hdr = root / CORE.headers / "graph.hpp"
            src = root / "cpp" / "core" / "src"
            hdr.parent.mkdir(parents=True)
            src.mkdir(parents=True)
            hdr.write_text("#include <sys/socket.h>\n", encoding="utf-8")
            (src / "graph.cpp").write_text('#include "libtracer/tcp/transport_tcp.hpp"\n'
                                           '#include "graph_fields.hpp"\n', encoding="utf-8")
            (src / "graph_fields.hpp").write_text("#include <thread>\n", encoding="utf-8")
            (src / "loopback.cpp").write_text("#include <thread>\n", encoding="utf-8")
            (src / "fwd_router.cpp").write_text("", encoding="utf-8")
            (root / gate.SOURCE_LIST).parent.mkdir(parents=True)
            (root / gate.SOURCE_LIST).write_text(
                'set(LIBTRACER_SOURCES_CORE\n    "${_libtracer_src}/graph.cpp"\n)\n'
                'set(LIBTRACER_SOURCES_CORE_NET_PLANE\n    "${_libtracer_src}/fwd_router.cpp"\n)\n'
                'set(LIBTRACER_SOURCES_LOOPBACK\n    "${_libtracer_src}/loopback.cpp"\n)\n',
                encoding="utf-8")
            measured = gate.counts(gate.scan_modules(root, (CORE,)))
            self.assertEqual(measured, {
                "cpp/core/include/libtracer/core/graph.hpp": {"include:sys/socket.h": 1},
                "cpp/core/src/graph.cpp": {"include:libtracer/tcp/transport_tcp.hpp": 1},
                "cpp/core/src/graph_fields.hpp": {"include:thread": 1},
            })
            errors = gate.check(measured, {})
            self.assertEqual(len(errors), 3)
            self.assertTrue(all("is new" in e for e in errors))


    def _tree(self, d: str, source_list: str) -> Path:
        root = Path(d)
        (root / CORE.headers).mkdir(parents=True)
        (root / "cpp" / "core" / "src").mkdir(parents=True)
        (root / gate.SOURCE_LIST).parent.mkdir(parents=True)
        (root / gate.SOURCE_LIST).write_text(source_list, encoding="utf-8")
        return root

    def test_a_missing_or_empty_core_group_fails_by_name(self):
        net = 'set(LIBTRACER_SOURCES_CORE_NET_PLANE\n    "${_libtracer_src}/fwd_router.cpp"\n)\n'
        with tempfile.TemporaryDirectory() as d:
            root = self._tree(d, net)
            (root / "cpp" / "core" / "src" / "fwd_router.cpp").write_text("", encoding="utf-8")
            with self.assertRaisesRegex(gate.SourceListError, r"LIBTRACER_SOURCES_CORE is missing"):
                gate.module_files(CORE, root)
        with tempfile.TemporaryDirectory() as d:
            root = self._tree(d, 'set(LIBTRACER_SOURCES_CORE\n    "${_libtracer_src}/graph.cpp"\n)\n'
                                 "set(LIBTRACER_SOURCES_CORE_NET_PLANE\n)\n")
            (root / "cpp" / "core" / "src" / "graph.cpp").write_text("", encoding="utf-8")
            with self.assertRaisesRegex(gate.SourceListError, r"CORE_NET_PLANE is missing or names no"):
                gate.module_files(CORE, root)

    def test_private_headers_are_walked_transitively(self):
        with tempfile.TemporaryDirectory() as d:
            root = self._tree(d, 'set(LIBTRACER_SOURCES_CORE\n    "${_libtracer_src}/graph.cpp"\n)\n'
                                 'set(LIBTRACER_SOURCES_CORE_NET_PLANE\n    "${_libtracer_src}/fwd.cpp"\n)\n')
            src = root / "cpp" / "core" / "src"
            (src / "graph.cpp").write_text('#include "a.hpp"\n', encoding="utf-8")
            (src / "fwd.cpp").write_text("", encoding="utf-8")
            (src / "a.hpp").write_text('#include "b.hpp"\n', encoding="utf-8")
            (src / "b.hpp").write_text("#include <mutex>\n", encoding="utf-8")
            self.assertEqual(gate.counts(gate.scan_modules(root, (CORE,))),
                             {"cpp/core/src/b.hpp": {"include:mutex": 1}})

class LinksCommonIsolationTest(unittest.TestCase):
    """links/common (#3252) may include core and itself, and no platform, thread or link header."""

    def _tree(self, d: str, source_list: str) -> Path:
        root = Path(d)
        (root / LINKS_COMMON.headers).mkdir(parents=True)
        (root / LINKS_COMMON.src).mkdir(parents=True)
        (root / gate.SOURCE_LIST).parent.mkdir(parents=True)
        (root / gate.SOURCE_LIST).write_text(source_list, encoding="utf-8")
        return root

    GROUPS = ('set(LIBTRACER_SOURCES_LINKS_COMMON\n    "${_libtracer_links_common_src}/tv.cpp"\n)\n'
              'set(LIBTRACER_SOURCES_SELF_HEAL_LINKS\n    "${_libtracer_links_common_src}/sh.cpp"\n)\n')

    def test_core_and_own_headers_pass_a_link_or_socket_header_fails(self):
        with tempfile.TemporaryDirectory() as d:
            root = self._tree(d, self.GROUPS)
            (root / LINKS_COMMON.headers / "egress.hpp").write_text(
                '#include "libtracer/core/graph.hpp"\n#include "libtracer/common/conn_spec.hpp"\n'
                "#include <sys/socket.h>\n", encoding="utf-8")
            src = root / LINKS_COMMON.src
            (src / "tv.cpp").write_text('#include "libtracer/tcp/transport_tcp.hpp"\n#include "p.hpp"\n',
                                        encoding="utf-8")
            (src / "p.hpp").write_text("#include <thread>\n", encoding="utf-8")
            (src / "sh.cpp").write_text("", encoding="utf-8")
            measured = gate.counts(gate.scan_modules(root, (LINKS_COMMON,)))
            self.assertEqual(measured, {
                "cpp/links/common/include/libtracer/common/egress.hpp": {"include:sys/socket.h": 1},
                "cpp/links/common/src/tv.cpp": {"include:libtracer/tcp/transport_tcp.hpp": 1},
                "cpp/links/common/src/p.hpp": {"include:thread": 1},
            })
            self.assertEqual(len(gate.check(measured, {})), 3)

    def test_core_may_not_include_links_common(self):
        self.assertEqual(_includes('#include "libtracer/common/transport_vertex.hpp"\n'),
                         ["include:libtracer/common/transport_vertex.hpp"])

    def test_a_missing_links_common_group_fails_by_name(self):
        with tempfile.TemporaryDirectory() as d:
            root = self._tree(d, self.GROUPS.split("set(LIBTRACER_SOURCES_SELF_HEAL_LINKS")[0])
            (root / LINKS_COMMON.src / "tv.cpp").write_text("", encoding="utf-8")
            with self.assertRaisesRegex(gate.SourceListError, r"SELF_HEAL_LINKS is missing"):
                gate.module_files(LINKS_COMMON, root)


class LinkModuleIsolationTest(unittest.TestCase):
    """A link module (#3254) may include core, links/common, the seams, its declared dependencies
    and itself; a socket link may also name the stream endpoint. Another link module, a platform
    or thread header, or a missing group fails."""

    WS = next(m for m in gate.MODULES if m.name == "links/ws")
    UDP = next(m for m in gate.MODULES if m.name == "links/udp")
    HTTP = next(m for m in gate.MODULES if m.name == "links/http")

    def _includes(self, module, text):
        return [t for _, t, _ in gate.scan_includes(text, gate.forbidden(module))]

    def test_every_link_module_is_guarded(self):
        self.assertEqual(sorted(m.name for m in gate.MODULES if m.name.startswith("links/")),
                         ["links/can", "links/common", "links/http", "links/noise", "links/tcp",
                          "links/udp", "links/ws"])

    def test_declared_dependencies_pass_and_others_fail(self):
        allowed = ('#include "libtracer/core/graph.hpp"\n#include "libtracer/common/egress.hpp"\n'
                   '#include "libtracer/http/ws_http.hpp"\n#include "libtracer/ws/ws.hpp"\n'
                   '#include "libtracer/platform/socket.hpp"\n'
                   '#include "libtracer/platform/posix_endpoint.hpp"\n')
        self.assertEqual(self._includes(self.WS, allowed), [])
        self.assertEqual(self._includes(self.UDP, '#include "libtracer/http/ws_http.hpp"\n'
                                                  '#include "libtracer/tcp/transport_tcp.hpp"\n'
                                                  "#include <sys/socket.h>\n#include <mutex>\n"),
                         ["include:libtracer/http/ws_http.hpp",
                          "include:libtracer/tcp/transport_tcp.hpp", "include:sys/socket.h",
                          "include:mutex"])

    def test_http_stands_alone(self):
        # The http module takes neither the ws module nor the stream endpoint (#3254).
        self.assertEqual(self._includes(self.HTTP, '#include "libtracer/ws/transport_ws.hpp"\n'
                                                   '#include "libtracer/platform/posix_endpoint.hpp"\n'),
                         ["include:libtracer/ws/transport_ws.hpp",
                          "include:libtracer/platform/posix_endpoint.hpp"])

    def test_a_missing_link_module_group_fails_by_name(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / self.UDP.headers).mkdir(parents=True)
            (root / self.UDP.src).mkdir(parents=True)
            (root / gate.SOURCE_LIST).parent.mkdir(parents=True)
            (root / gate.SOURCE_LIST).write_text(
                'set(LIBTRACER_SOURCES_TRANSPORT_UDP\n    "${_libtracer_links_udp_src}/u.cpp"\n)\n',
                encoding="utf-8")
            (root / self.UDP.src / "u.cpp").write_text("", encoding="utf-8")
            with self.assertRaisesRegex(gate.SourceListError, r"BUILTIN_UDP is missing"):
                gate.module_files(self.UDP, root)


if __name__ == "__main__":
    unittest.main()
