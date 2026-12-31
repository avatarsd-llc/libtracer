# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# PlatformIO build hook (referenced from library.json build.extraScript).
#
# On an espressif32 target it compiles the ESP-IDF TWAI can_link_t
# (cpp/platform/esp-idf/twai/src/twai_link.cpp) and exposes its header, so
# `tr::net::can_transport_t` gets a real on-chip CAN 2.0 bus driver under
# PlatformIO. Construct a `tr::net::twai_link_t{{tx_gpio, rx_gpio, bitrate}}`,
# hand it to a CLASSIC `transport_can`, and register `can_transport_factory()`.
#
# It also owns the package's SOURCE FILTER on EVERY platform (see the SRC_FILTER
# block below): the portable baseline everywhere, with lwIP's socket write on espressif32
# (#3127). It also generates the package's
# register_builtin_transports dispatcher from core's one template (#2439, see the
# BUILTIN DISPATCHER block below). Beyond that, on a non-espressif32 platform the ESP
# glue is a NO-OP: twai_link needs ESP-IDF TWAI + FreeRTOS headers, which only
# exist on espressif32/espidf. The guard keeps it from affecting any non-esp32
# PlatformIO build.
#
# CI-BUILT, NOT BUS-PROVEN: cpp/tests/packaging/pio_esp32_can is a `framework = espidf`
# consumer of the PACKED package that names twai_link_t, a CLASSIC transport_can over
# it, and can_transport_factory(); the `pio-esp32-can` workflow `pio run`s it, so each
# step below — this script running at all, both CPPPATH entries, the BuildSources call
# and its guard — is gated at COMPILE+LINK. So are the `library.json` export entries this
# fixture actually reaches; entries it does not compile against (LICENSE, README.md, and
# any header no translation unit here includes) can be dropped without reddening the job.
# That frames no CAN bit: moving frames on real silicon is still the open on-bus
# sign-off, and nothing in CI energises a pin.
import importlib.util
import os

Import("env", "pio_lib_builder")  # noqa: F821  (injected by PlatformIO/SCons at build time)

# The package's source filter lives HERE, not in library.json's `build.srcFilter`:
# PlatformIOLibBuilder.src_filter gives a manifest srcFilter precedence over the
# SRC_FILTER an extra script sets (piolib.py resets env SRC_FILTER right before
# running the script precisely so the script may own it), and #984's espressif32
# exclusions below are PER-ENVIRONMENT — a static manifest string cannot express
# them. Precedence verified against the pinned platformio==6.1.18 the CI job
# installs; bumping that pin is the act that re-validates this assumption.
#
# This is the portable baseline every platform gets: the whole core. The link modules (#3254)
# live in cpp/links and compile in the LINK MODULES section below, and the platform adapters
# (sockets, waits, the bus) live in cpp/platform/blocks (#3253) and compile in the PLATFORM
# BLOCKS section below. The linux platform's own modules (QUIC and WebTransport on msquic, ROS 2,
# the GPU backend) live in cpp/platform/linux (#3257), which this package never compiles, so
# there is nothing to filter out.
#
# The DENY_* lists below are held to core's one source list
# (cpp/core/cmake/libtracer_sources.cmake, #1702) by tools/check_source_list.py: each one must
# name exactly the files of the source groups it stands for, so a core source added,
# removed or regrouped there without the matching edit here fails CI. Keep them literal
# lists of file names; the check reads them without running this script.
DENY_WITHOUT_BUS_LINKS = [  # LIBTRACER_SOURCES_TRANSPORT_CAN + LIBTRACER_SOURCES_SOCKETCAN_STUB
    "transport_can.cpp",
    "socketcan_link_stub.cpp",
]
DENY_WITHOUT_SELF_HEAL_LINKS = [  # LIBTRACER_SOURCES_SELF_HEAL_LINKS
    "self_heal_link.cpp",
]
DENY_ESPRESSIF32 = [  # SOCKET_SEND_POSIX (#3127)
    "socket_send_posix.cpp",
]
DENY_ESPRESSIF32_PLATFORM = [  # CRITICAL_POOL: the component's chip-fact pin, not this package's
    "critical_pool.cpp",
]
DENY_NOT_ESPRESSIF32 = [  # SOCKET_SEND_LWIP + WAIT_LWIP: lwIP's write and wait are a chip's
    "socket_send_lwip.cpp",  # (#3127)
    "wait_lwip.cpp",  # on lwIP's socket event callbacks and FreeRTOS (#2148)
]


def _deny(names):
    return [f"-<{name}>" for name in names]


env.Replace(SRC_FILTER=["+<*>"])  # noqa: F821

# The two LINK MODULES (#1670): the ADR-0044 bus tier and the RFC-0014 S5 liveness engine.
# Both are OFF by default since v0.17.0 — `default_config_t::kBusLinks` and `kSelfHealLinks`
# are `false` — and each pairs a config member with translation units that refuse to compile
# without it (`transport_can.cpp`: a CAN link is a bus by construction; `self_heal_link.cpp`:
# the engine itself). A consumer opts in from platformio.ini, ONE switch per module, and this
# script derives BOTH halves from it, the way the ESP-IDF component derives them from Kconfig:
#
#   [env:...]
#   custom_libtracer_bus_links = yes        ; CAN (+ TWAI on espressif32), peer-named listeners
#   custom_libtracer_self_heal_links = yes  ; engine-managed udp/tcp/ws DIAL connections
#
# The wait module's adapter is not a switch: this package never compiles the epoll one (it
# builds no epoll block), so it always compiles wait_lwip.cpp, on lwIP's socket event callbacks
# (#2148), and the fragment always binds `kListedWaitSources = true`, the link that adapter
# keeps in each source (#2147, as the ESP-IDF component binds it for a chip target). Such a
# build runs no link thread: every socket link waits on the application's wait module.
#
# The member half is a generated `libtracer/config_override.hpp`, put FIRST on the include
# path. It YIELDS to a fragment the consumer supplies later on the path (the pattern
# cpp/core/tests/instrumented uses): it includes that one instead and static_asserts that it binds
# the two members the way these switches say, so a hand-written fragment can carry other knobs
# without the two halves ever disagreeing silently. It also binds `kCxxExceptions` from the
# compiler's own `__cpp_exceptions`, so a build without C++ exceptions has heap_source_t draw
# from the C allocation functions (#3059).
def _libtracer_opt_in(name):
    value = str(env.GetProjectOption(name, "no")).strip().lower()  # noqa: F821
    return value in ("1", "y", "yes", "true", "on")


_bus_links = _libtracer_opt_in("custom_libtracer_bus_links")
_self_heal_links = _libtracer_opt_in("custom_libtracer_self_heal_links")
if not _bus_links:
    env.Append(SRC_FILTER=_deny(DENY_WITHOUT_BUS_LINKS))  # noqa: F821
# self_heal_link.cpp is a links/common source (#3252), compiled with that module's sources
# in the LINKS/COMMON block below, so its deny-list filters that build, not this one.

_cfg_dir = env.subst(os.path.join("$BUILD_DIR", "libtracer_config"))  # noqa: F821
_cfg_path = os.path.join(_cfg_dir, "libtracer", "config_override.hpp")
_bus = "true" if _bus_links else "false"
_heal = "true" if _self_heal_links else "false"
_cfg_text = f"""/**
 * @file
 * @brief GENERATED by cpp/platform/esp-idf/platformio/pio_esp32_can.py — this build's link modules
 *        (#1670) from `custom_libtracer_bus_links` / `custom_libtracer_self_heal_links`, and
 *        `kCxxExceptions` from the compiler's flags (#3059).
 */
#pragma once

#if defined(__has_include_next)
#if __has_include_next(<libtracer/config_override.hpp>)
#define LIBTRACER_PIO_FRAGMENT_YIELDS 1
#endif
#endif

// kCxxExceptions follows this build's flags: the nothrow operator new only where the runtime
// can catch its own throw, the C allocation functions otherwise (#3059).
#if defined(__cpp_exceptions) && __cpp_exceptions
#define LIBTRACER_PIO_CXX_EXCEPTIONS true
#else
#define LIBTRACER_PIO_CXX_EXCEPTIONS false
#endif

#if defined(LIBTRACER_PIO_FRAGMENT_YIELDS)
#include_next <libtracer/config_override.hpp>
static_assert(tr::graph::config_t::kBusLinks == {_bus},
              "libtracer: your config_override.hpp binds kBusLinks differently from "
              "platformio.ini's custom_libtracer_bus_links; make the two agree.");
static_assert(tr::graph::config_t::kSelfHealLinks == {_heal},
              "libtracer: your config_override.hpp binds kSelfHealLinks differently from "
              "platformio.ini's custom_libtracer_self_heal_links; make the two agree.");
static_assert(tr::graph::config_t::kListedWaitSources,
              "libtracer: this package's wait module is the lwIP adapter (wait_lwip.cpp), "
              "which needs kListedWaitSources = true in your config_override.hpp.");
static_assert(!tr::graph::config_t::kCxxExceptions || LIBTRACER_PIO_CXX_EXCEPTIONS,
              "libtracer: this build has no C++ exceptions; bind "
              "`static constexpr bool kCxxExceptions = false;` in your config_override.hpp.");
#else
namespace tr::graph {{

/** @brief The defaults, with the link modules platformio.ini opted in to. */
struct pio_config_t : default_config_t {{
    static constexpr bool kBusLinks = {_bus};
    static constexpr bool kSelfHealLinks = {_heal};
    static constexpr bool kListedWaitSources = true;  // wait_lwip.cpp, the lwIP adapter (#2148)
    static constexpr bool kCxxExceptions = LIBTRACER_PIO_CXX_EXCEPTIONS;  // #3059
}};

using config_t = pio_config_t;

}}  // namespace tr::graph
#endif
"""
os.makedirs(os.path.dirname(_cfg_path), exist_ok=True)
_cfg_prev = None
if os.path.isfile(_cfg_path):
    with open(_cfg_path, encoding="utf-8") as _f:
        _cfg_prev = _f.read()
if _cfg_prev != _cfg_text:  # write only on change, so an unchanged build rebuilds nothing
    with open(_cfg_path, "w", encoding="utf-8") as _f:
        _f.write(_cfg_text)
# Library env AND the consumer's: every TU of the image must resolve the same fragment.
env.PrependUnique(CPPPATH=[_cfg_dir])  # noqa: F821
DefaultEnvironment().PrependUnique(CPPPATH=[_cfg_dir])  # noqa: F821

# PlatformIO exec()s a library extraScript as an SCons SConscript, and SCons runs it
# against SConscript globals where `__file__` is NOT defined — deriving the package root
# from it raises NameError and fails the whole build. The exported library builder
# carries that root directly (LibBuilderBase.path, which piolib.py builds with
# os.path.abspath — absolute, but NOT symlink-resolved; do not rely on it being
# canonical), so take it from there and do no dirname arithmetic at all.
_pkg = pio_lib_builder.path  # noqa: F821
_espressif32 = env.get("PIOPLATFORM", "") == "espressif32"  # noqa: F821

# BUILTIN DISPATCHER (#2439). register_builtin_transports is generated from core's one
# template, cpp/links/common/src/builtin_transports.cpp.in, by the same rule the CMake builds apply
# (libtracer_builtin_transports.py; tools/check_builtin_transports.py holds the two
# generators byte-identical). This package compiles every built-in transport's glue TU, so
# the dispatcher lists every kind.
_gen_spec = importlib.util.spec_from_file_location(
    "libtracer_builtin_transports",
    os.path.join(_pkg, "libtracer_builtin_transports.py"))
_gen = importlib.util.module_from_spec(_gen_spec)
_gen_spec.loader.exec_module(_gen)
with open(os.path.join(_pkg, "cpp", "links", "common", "src", "builtin_transports.cpp.in"),
          encoding="utf-8") as _f:
    _template = _f.read()
_builtin_kinds = ["udp", "tcp", "ws_listen", "ws_dial"]
_disp_dir = env.subst(os.path.join("$BUILD_DIR", "libtracer_generated"))  # noqa: F821
_disp_path = os.path.join(_disp_dir, "builtin_transports.cpp")
_disp_text = _gen.render(_template, _builtin_kinds)
_disp_prev = None
if os.path.isfile(_disp_path):
    with open(_disp_path, encoding="utf-8") as _f:
        _disp_prev = _f.read()
if _disp_prev != _disp_text:  # write only on change, so an unchanged build rebuilds nothing
    os.makedirs(_disp_dir, exist_ok=True)
    with open(_disp_path, "w", encoding="utf-8") as _f:
        _f.write(_disp_text)
# ONCE per `pio run`, with the marker on the shared DefaultEnvironment: the espidf
# framework builder constructs library builders twice, so an unguarded BuildSources
# double-links every symbol in the TU (the twai_link guard below explains it in full).
_shared = DefaultEnvironment()  # noqa: F821  (an SCons SConscript global)
if not _shared.get("LIBTRACER_PIO_DISPATCHER_ADDED"):
    _shared["LIBTRACER_PIO_DISPATCHER_ADDED"] = True
    env.BuildSources(  # noqa: F821
        os.path.join("$BUILD_DIR", "libtracer_pio_glue"),
        _disp_dir,
        src_filter=["-<*>", "+<builtin_transports.cpp>"],
    )

# LINKS/COMMON (#3252). The links/common module sits beside core, in cpp/links/common: its
# headers go on the include path of the library and of the consumer (they are public, as
# core's includeDir is), and its sources compile here, the self-heal engine only on its
# opt-in. ONCE per `pio run`, for the reason the dispatcher above is guarded.
_links_common = os.path.join(_pkg, "cpp", "links", "common")
env.PrependUnique(CPPPATH=[os.path.join(_links_common, "include")])  # noqa: F821
DefaultEnvironment().PrependUnique(CPPPATH=[os.path.join(_links_common, "include")])  # noqa: F821
if not _shared.get("LIBTRACER_PIO_LINKS_COMMON_ADDED"):
    _shared["LIBTRACER_PIO_LINKS_COMMON_ADDED"] = True
    env.BuildSources(  # noqa: F821
        os.path.join("$BUILD_DIR", "libtracer_links_common"),
        os.path.join(_links_common, "src"),
        src_filter=["+<*>"] + ([] if _self_heal_links else _deny(DENY_WITHOUT_SELF_HEAL_LINKS)),
    )

# LINK MODULES (#3254). Each link sits in its own folder, cpp/links/<module>, beside
# links/common: every module's headers go on the library's and the consumer's include path, and
# the sources of tcp, udp, http and ws compile here, can's only on the bus opt-in (its deny-list,
# as for core's sources above). noise is header-only. ONCE per `pio run`, for the reason the
# dispatcher above is guarded.
_links = os.path.join(_pkg, "cpp", "links")
_link_modules = ("tcp", "udp", "http", "ws", "can", "noise")
_link_dirs = [os.path.join(_links, m, "include") for m in _link_modules]
env.PrependUnique(CPPPATH=_link_dirs)  # noqa: F821
DefaultEnvironment().PrependUnique(CPPPATH=_link_dirs)  # noqa: F821
if not _shared.get("LIBTRACER_PIO_LINK_MODULES_ADDED"):
    _shared["LIBTRACER_PIO_LINK_MODULES_ADDED"] = True
    for _module in ("tcp", "udp", "http", "ws", "can"):
        env.BuildSources(  # noqa: F821
            os.path.join("$BUILD_DIR", f"libtracer_{_module}"),
            os.path.join(_links, _module, "src"),
            src_filter=["+<*>"] + ([] if _bus_links else _deny(DENY_WITHOUT_BUS_LINKS)),
        )

# PLATFORM BLOCKS (#3253, #3256). The seams core and links/common include come from
# cpp/platform/blocks, as the ESP-IDF component composes them: on espressif32 the FreeRTOS
# block's sync and thread_id, elsewhere the std block's sync with the linux platform's std
# thread_id; and everywhere the posix-sockets block's socket and wait, plus the inline block's
# single-executor policy for an override fragment to bind (#2596). Their headers go on the
# library's and the consumer's include path; the static thread (the FreeRTOS block's static
# task on espressif32, the std block's POSIX thread elsewhere), the socket endpoint
# (posix-sockets) and the select wait (lwip-sockets) compile here. Core's WS server and client
# run on lwIP (#2152, #2816), and lwIP's socket write takes no flag it refuses (#3127), so
# espressif32 compiles lwIP's socket write and every other platform the C library's: selection by
# which TU compiles, the no-feature-macro doctrine, the same as the component's CMake. ONCE per
# `pio run`, for the reason the dispatcher above is guarded.
_blocks = os.path.join(_pkg, "cpp", "platform", "blocks")
_esp_idf = os.path.join(_pkg, "cpp", "platform", "esp-idf")
_execution_dirs = ([os.path.join(_blocks, "freertos", "include")] if _espressif32 else
                   [os.path.join(_blocks, "std", "include"),
                    os.path.join(_pkg, "cpp", "platform", "linux", "include")])
_seam_dirs = _execution_dirs + [os.path.join(_blocks, "posix-sockets", "include"),
                               os.path.join(_blocks, "inline", "include")]
env.PrependUnique(CPPPATH=_seam_dirs)  # noqa: F821
DefaultEnvironment().PrependUnique(CPPPATH=_seam_dirs)  # noqa: F821
# socket_send.hpp, the posix-sockets block's private socket write the links and both socket
# writes include: the library's path only.
env.Append(CPPPATH=[os.path.join(_blocks, "posix-sockets", "src")])  # noqa: F821
# espressif32: the esp-idf platform's public header, the chip's generator as the random seam
# (libtracer/platform/random.hpp), for the library and the consumer.
if _espressif32:
    env.PrependUnique(CPPPATH=[os.path.join(_esp_idf, "include")])  # noqa: F821
    DefaultEnvironment().PrependUnique(CPPPATH=[os.path.join(_esp_idf, "include")])  # noqa: F821
if not _shared.get("LIBTRACER_PIO_BLOCKS_ADDED"):
    _shared["LIBTRACER_PIO_BLOCKS_ADDED"] = True
    if _espressif32:
        env.BuildSources(  # noqa: F821
            os.path.join("$BUILD_DIR", "libtracer_esp_idf"),
            os.path.join(_esp_idf, "src"),
            src_filter=["+<*>"] + _deny(DENY_ESPRESSIF32_PLATFORM),
        )
        env.BuildSources(  # noqa: F821
            os.path.join("$BUILD_DIR", "libtracer_freertos"),
            os.path.join(_blocks, "freertos", "src"),
            src_filter=["+<*>"],
        )
    else:
        env.BuildSources(  # noqa: F821
            os.path.join("$BUILD_DIR", "libtracer_std"),
            os.path.join(_blocks, "std", "src"),
            src_filter=["+<*>"],
        )
    # The always-off SocketCAN link (the socketcan-stub block): no PlatformIO platform has
    # SocketCAN, and the CAN module's config factory names socketcan_link_t, so every platform
    # compiles it on the bus opt-in, as transport_can.cpp.
    env.BuildSources(  # noqa: F821
        os.path.join("$BUILD_DIR", "libtracer_socketcan_stub"),
        os.path.join(_blocks, "socketcan-stub", "src"),
        src_filter=["+<*>"] + ([] if _bus_links else _deny(DENY_WITHOUT_BUS_LINKS)),
    )
    env.BuildSources(  # noqa: F821
        os.path.join("$BUILD_DIR", "libtracer_posix_sockets"),
        os.path.join(_blocks, "posix-sockets", "src"),
        src_filter=["+<*>"] + (_deny(DENY_ESPRESSIF32) if _espressif32 else []),
    )
    env.BuildSources(  # noqa: F821
        os.path.join("$BUILD_DIR", "libtracer_lwip_sockets"),
        os.path.join(_blocks, "lwip-sockets", "src"),
        src_filter=["+<*>"] + ([] if _espressif32 else _deny(DENY_NOT_ESPRESSIF32)),
    )

# Only the Espressif 32 platform ships the TWAI + FreeRTOS headers twai_link needs.
if _espressif32:
    # twai_link is the esp-idf platform's twai module (#3256), not cpp/core/.
    _twai_dir = os.path.join(_esp_idf, "twai")
    _twai_src = os.path.join(_twai_dir, "src", "twai_link.cpp")

    # TWAI is a CAN link, so it rides the bus opt-in with transport_can.cpp (#1670).
    if _bus_links and os.path.isfile(_twai_src):
        # Expose libtracer/twai/twai_link.hpp and compile the one glue TU.
        env.Append(CPPPATH=[os.path.join(_twai_dir, "include")])
        # ONCE per `pio run`, not once per execution of this script. The espidf
        # framework builder constructs the library builders TWICE — once to collect
        # include dirs (after which it clears the __PIO_LIB_BUILDERS cache) and again
        # from BuildProgram — so PlatformIO runs a library extraScript twice on that
        # framework. env.BuildSources appends the compiled node to the SHARED
        # DefaultEnvironment PIOBUILDFILES list, so the second, unguarded call put
        # twai_link.o in the link line twice and every symbol in it came back as
        # "multiple definition". The marker has to live on that same DefaultEnvironment:
        # `env` here is a per-builder clone that does not survive to the second pass.
        _shared = DefaultEnvironment()  # noqa: F821  (an SCons SConscript global)
        if not _shared.get("LIBTRACER_TWAI_SOURCES_ADDED"):
            _shared["LIBTRACER_TWAI_SOURCES_ADDED"] = True
            env.BuildSources(
                os.path.join("$BUILD_DIR", "libtracer_twai"),
                os.path.join(_twai_dir, "src"),
                src_filter=["+<*>"],
            )
