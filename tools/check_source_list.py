#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Hold every build of core to the ONE core source list (#1702).

``cpp/core/cmake/libtracer_sources.cmake`` is the only place a ``cpp/core/src/*.cpp``, a link
module's ``cpp/links/<module>/src/*.cpp`` (#3252, #3254), a platform block's ``src/*.cpp``
(#3253), the esp-idf platform's (#3256) the stm32-freertos platform's (#3262) or the
baremetal platform's (#3260) is named. ``cpp/core/CMakeLists.txt`` (with the platform it selects,
``cpp/platform/<platform>/platform.cmake``, and the link modules' ``cpp/links/<module>/CMakeLists.txt``)
and the ESP-IDF component
(``cpp/platform/esp-idf/libtracer/CMakeLists.txt``) ``include()`` it and select
its groups; PlatformIO cannot include CMake, so it compiles the source folders by filter
(``+<*>`` minus the ``DENY_*`` lists in ``cpp/platform/esp-idf/platformio/pio_esp32_can.py``).

This check fails when:

* a source on disk in any of those folders is in no group, a group names a file that is gone,
  or a file is in two groups;
* either CMake consumer names a core source itself instead of using a group, or
  leaves a group unmentioned (every group is a decision each consumer makes; the
  opt-outs are listed in ``CORE_OPT_OUT`` and ``ESP_IDF_OPT_OUT`` below);
* a PlatformIO ``DENY_*`` list does not name exactly the files of the groups it
  stands for (``PIO_DENY`` below), or the script carries a ``-<file.cpp>`` filter
  outside those lists.

Pure file parsing, no build: it runs in seconds wherever Python 3 runs.
"""
from __future__ import annotations

import ast
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CORE_SRC = ROOT / "cpp" / "core" / "src"
# Each source folder the list names, by the CMake variable its entries are spelled with.
SOURCE_DIRS = {
    "_libtracer_src": CORE_SRC,
    "_libtracer_links_common_src": ROOT / "cpp" / "links" / "common" / "src",
    "_libtracer_links_tcp_src": ROOT / "cpp" / "links" / "tcp" / "src",
    "_libtracer_links_udp_src": ROOT / "cpp" / "links" / "udp" / "src",
    "_libtracer_links_http_src": ROOT / "cpp" / "links" / "http" / "src",
    "_libtracer_links_ws_src": ROOT / "cpp" / "links" / "ws" / "src",
    "_libtracer_links_can_src": ROOT / "cpp" / "links" / "can" / "src",
    "_libtracer_posix_sockets_src": ROOT / "cpp" / "platform" / "blocks" / "posix-sockets" / "src",
    "_libtracer_lwip_sockets_src": ROOT / "cpp" / "platform" / "blocks" / "lwip-sockets" / "src",
    "_libtracer_lwip_raw_src": ROOT / "cpp" / "platform" / "blocks" / "lwip-raw" / "src",
    "_libtracer_epoll_src": ROOT / "cpp" / "platform" / "blocks" / "epoll" / "src",
    "_libtracer_socketcan_src": ROOT / "cpp" / "platform" / "blocks" / "socketcan" / "src",
    "_libtracer_std_src": ROOT / "cpp" / "platform" / "blocks" / "std" / "src",
    "_libtracer_freertos_src": ROOT / "cpp" / "platform" / "blocks" / "freertos" / "src",
    "_libtracer_socketcan_stub_src": ROOT / "cpp" / "platform" / "blocks" / "socketcan-stub" / "src",
    "_libtracer_esp_idf_src": ROOT / "cpp" / "platform" / "esp-idf" / "src",
    "_libtracer_esp_idf_twai_src": ROOT / "cpp" / "platform" / "esp-idf" / "twai" / "src",
    # The stm32-freertos platform's own sources, and its CAN module's (#3262).
    "_libtracer_stm32_src": ROOT / "cpp" / "platform" / "stm32-freertos" / "src",
    "_libtracer_stm32_can_src": ROOT / "cpp" / "platform" / "stm32-freertos" / "can" / "src",
    # The baremetal platform's own sources (#3260).
    "_libtracer_baremetal_src": ROOT / "cpp" / "platform" / "baremetal" / "src",
}
SOURCE_LIST = ROOT / "cpp" / "core" / "cmake" / "libtracer_sources.cmake"
CORE_CMAKE = ROOT / "cpp" / "core" / "CMakeLists.txt"
# The platforms core's CMake can select (#3253) and the link modules it adds (#3254): each selects
# groups for it, so together with core's CMakeLists they are the one CMake consumer the check reads.
CORE_PLATFORMS = (ROOT / "cpp" / "platform" / "linux" / "platform.cmake",
                  ROOT / "cpp" / "platform" / "stm32-freertos" / "platform.cmake",
                  ROOT / "cpp" / "platform" / "baremetal" / "platform.cmake",
                  *sorted((ROOT / "cpp" / "links").glob("*/CMakeLists.txt")))
# The ESP-IDF component, with the esp-idf platform composition it includes (#3256).
ESP_CMAKE = ROOT / "cpp" / "platform" / "esp-idf" / "libtracer" / "CMakeLists.txt"
ESP_PLATFORM = (ROOT / "cpp" / "platform" / "esp-idf" / "platform.cmake",)
PIO_SCRIPT = ROOT / "cpp" / "platform" / "esp-idf" / "platformio" / "pio_esp32_can.py"

# Groups core's own CMake deliberately never compiles.
CORE_OPT_OUT = {
    # The esp-idf platform's chip adapters (#3256): core's CMake builds no ESP chip.
    "TWAI",  # the TWAI bus
    "CRITICAL_POOL",  # the interrupt-masked pool policy
}

# Groups the ESP-IDF component deliberately never compiles.
ESP_IDF_OPT_OUT: set[str] = {
    # The lwip-raw block (#2149): built on the host's NO_SYS 1 port until the component runs it
    # under lwIP's core lock (#3354).
    "WAIT_LWIP_RAW",
    "SOCKET_SEND_LWIP_RAW",
    # The stm32-freertos platform's own sources (#3262): core's CMake builds them.
    "STM32_FACTS",
    "STM32_RUNTIME",
    "STM32_CAN",
    "STM32_CAN_FDCAN",
    "STM32_CAN_BXCAN",
    # The baremetal platform's own sources (#3260): core's CMake builds them.
    "BAREMETAL_BSD_CALLS",
    "BAREMETAL_RUNTIME",
}

# Each PlatformIO deny-list and the source groups it must name exactly.
PIO_DENY = {
    # The bus-links opt-in (#1670) is off: no CAN transport.
    "DENY_WITHOUT_BUS_LINKS": {"TRANSPORT_CAN", "SOCKETCAN_STUB"},
    # The self-heal-links opt-in (#1670) is off.
    "DENY_WITHOUT_SELF_HEAL_LINKS": {"SELF_HEAL_LINKS"},
    # espressif32: lwIP's socket write replaces the C library's (#3127).
    "DENY_ESPRESSIF32": {"SOCKET_SEND_POSIX"},
    # espressif32, the esp-idf platform's sources: the component's chip-fact pin stays out
    # (the package binds no kSingleCore).
    "DENY_ESPRESSIF32_PLATFORM": {"CRITICAL_POOL"},
    # Every other platform: the C library's sockets, so neither lwIP's socket write (#3127)
    # nor its wait (#2148).
    "DENY_NOT_ESPRESSIF32": {"SOCKET_SEND_LWIP", "WAIT_LWIP"},
}

_SET_RE = re.compile(r"\bset\(\s*LIBTRACER_SOURCES_(\w+)\s+(.*?)\)", re.S)
_ENTRY_RE = re.compile(r'^"\$\{(' + "|".join(SOURCE_DIRS) + r')\}/([A-Za-z0-9_]+\.cpp)"$')
_DIRECT_RE = re.compile(r"\bsrc/([A-Za-z0-9_]+\.cpp)\b")
_GROUP_REF_RE = re.compile(r"\$\{LIBTRACER_SOURCES_(\w+)\}")
_DENY_ITEM_RE = re.compile(r"^-<([^>]+\.cpp)>$")


def _strip_cmake_comments(text: str) -> str:
    """Drop `#`-to-end-of-line comments (good enough for the lists parsed here)."""
    return "\n".join(line.split("#", 1)[0] for line in text.splitlines())


def _rel(path: pathlib.Path) -> str:
    return str(path.relative_to(ROOT))


def parse_groups(errors: list[str]) -> dict[str, list[str]]:
    """Return {group: [file, ...]} from the shared source list; each file is its path under
    the repo root, so the two source folders never collide."""
    text = _strip_cmake_comments(SOURCE_LIST.read_text("utf-8"))
    groups: dict[str, list[str]] = {}
    for name, body in _SET_RE.findall(text):
        files = []
        for token in body.split():
            match = _ENTRY_RE.match(token)
            if not match:
                errors.append(f"{_rel(SOURCE_LIST)}: LIBTRACER_SOURCES_{name}: entry {token!r} "
                              'is not of the form "${_libtracer_src}/<file>.cpp" (or one of '
                              f'{", ".join(SOURCE_DIRS)} in place of _libtracer_src)')
                continue
            files.append(_rel(SOURCE_DIRS[match.group(1)] / match.group(2)))
        if name in groups:
            errors.append(f"{_rel(SOURCE_LIST)}: LIBTRACER_SOURCES_{name} is set twice")
        groups[name] = files
    if not groups:
        errors.append(f"{_rel(SOURCE_LIST)}: no LIBTRACER_SOURCES_<GROUP> found")
    return groups


def check_groups(groups: dict[str, list[str]], errors: list[str]) -> None:
    """The groups partition the sources of every folder in SOURCE_DIRS exactly."""
    owner: dict[str, str] = {}
    for group, files in groups.items():
        for name in files:
            if name in owner:
                errors.append(f"{name} is in both LIBTRACER_SOURCES_{owner[name]} and "
                              f"LIBTRACER_SOURCES_{group}")
            owner.setdefault(name, group)
    on_disk = {_rel(p) for d in SOURCE_DIRS.values() for p in d.glob("*.cpp")}
    for name in sorted(on_disk - owner.keys()):
        errors.append(f"{name} is in no group of {_rel(SOURCE_LIST)}: add it to "
                      "the group of the module it belongs to")
    for name in sorted(owner.keys() - on_disk):
        errors.append(f"{_rel(SOURCE_LIST)} names {name}, which does not exist")


def check_cmake_consumer(path: pathlib.Path, groups: dict[str, list[str]],
                         opt_out: set[str], errors: list[str],
                         also: tuple[pathlib.Path, ...] = ()) -> None:
    """A CMake consumer (@p path, with the files in @p also it includes) uses groups only, and
    decides on every group."""
    text = "\n".join(_strip_cmake_comments(p.read_text("utf-8")) for p in (path, *also))
    for name in sorted(set(_DIRECT_RE.findall(text))):
        errors.append(f"{_rel(path)} names src/{name} directly: select its "
                      f"LIBTRACER_SOURCES_* group from {_rel(SOURCE_LIST)} instead")
    referenced = set(_GROUP_REF_RE.findall(text))
    for group in sorted(referenced - groups.keys()):
        errors.append(f"{_rel(path)} uses LIBTRACER_SOURCES_{group}, which "
                      f"{_rel(SOURCE_LIST)} does not define")
    for group in sorted(groups.keys() - referenced - opt_out):
        errors.append(f"{_rel(path)} never uses LIBTRACER_SOURCES_{group}: compile it "
                      "under the right condition, or record the opt-out in "
                      f"{_rel(pathlib.Path(__file__))}")
    for group in sorted(opt_out & referenced):
        errors.append(f"{_rel(path)} uses LIBTRACER_SOURCES_{group}, which is recorded as an "
                      "opt-out: drop the opt-out or the use")


def check_platformio(groups: dict[str, list[str]], errors: list[str]) -> None:
    """Each DENY_* list names exactly its groups' files, and nothing else denies a file."""
    tree = ast.parse(PIO_SCRIPT.read_text("utf-8"), filename=str(PIO_SCRIPT))
    found: dict[str, list[str]] = {}
    inside_lists: set[int] = set()
    for node in tree.body:
        if (isinstance(node, ast.Assign) and len(node.targets) == 1
                and isinstance(node.targets[0], ast.Name)
                and node.targets[0].id.startswith("DENY_")):
            name = node.targets[0].id
            if not isinstance(node.value, ast.List) or not all(
                    isinstance(e, ast.Constant) and isinstance(e.value, str)
                    for e in node.value.elts):
                errors.append(f"{_rel(PIO_SCRIPT)}: {name} must be a literal list of file names")
                continue
            found[name] = [e.value for e in node.value.elts]
            inside_lists.update(id(e) for e in node.value.elts)

    for node in ast.walk(tree):
        if (isinstance(node, ast.Constant) and isinstance(node.value, str)
                and id(node) not in inside_lists and _DENY_ITEM_RE.match(node.value)):
            errors.append(f"{_rel(PIO_SCRIPT)}:{node.lineno}: {node.value!r} denies a source "
                          "outside the DENY_* lists; add it to the list it belongs to")

    for name in sorted(found.keys() - PIO_DENY.keys()):
        errors.append(f"{_rel(PIO_SCRIPT)}: {name} is not mapped to source groups in "
                      f"{_rel(pathlib.Path(__file__))} (PIO_DENY)")
    for name, want_groups in sorted(PIO_DENY.items()):
        if name not in found:
            errors.append(f"{_rel(PIO_SCRIPT)}: {name} is missing")
            continue
        unknown = sorted(want_groups - groups.keys())
        if unknown:
            errors.append(f"PIO_DENY[{name}] names undefined group(s): {', '.join(unknown)}")
            continue
        want = {pathlib.PurePosixPath(f).name for g in want_groups for f in groups[g]}
        have = found[name]
        if len(have) != len(set(have)):
            errors.append(f"{_rel(PIO_SCRIPT)}: {name} lists a file twice")
        group_names = " + ".join(f"LIBTRACER_SOURCES_{g}" for g in sorted(want_groups))
        for extra in sorted(set(have) - want):
            errors.append(f"{_rel(PIO_SCRIPT)}: {name} denies {extra}, which is not in "
                          f"{group_names}")
        for missing in sorted(want - set(have)):
            errors.append(f"{_rel(PIO_SCRIPT)}: {name} must deny {missing} "
                          f"(it is in {group_names})")


def main() -> int:
    for path in (CORE_SRC, SOURCE_LIST, CORE_CMAKE, ESP_CMAKE, PIO_SCRIPT):
        if not path.exists():
            print(f"error: expected {path} to exist", file=sys.stderr)
            return 2

    errors: list[str] = []
    groups = parse_groups(errors)
    check_groups(groups, errors)
    check_cmake_consumer(CORE_CMAKE, groups, CORE_OPT_OUT, errors, CORE_PLATFORMS)
    check_cmake_consumer(ESP_CMAKE, groups, ESP_IDF_OPT_OUT, errors, ESP_PLATFORM)
    check_platformio(groups, errors)

    if errors:
        print(f"ERROR: the core source list and its consumers disagree ({len(errors)}):",
              file=sys.stderr)
        for line in errors:
            print(f"  - {line}", file=sys.stderr)
        return 1
    total = sum(len(files) for files in groups.values())
    print(f"ok: {total} core sources in {len(groups)} groups; core CMake, ESP-IDF and the "
          f"{len(PIO_DENY)} PlatformIO deny-lists agree with them.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
