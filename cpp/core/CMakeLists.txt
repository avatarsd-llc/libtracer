# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

cmake_minimum_required(VERSION 3.16)

# Removed configure options (#1722, ADR-0068 §Erratum 1). Each duplicated a trait of the one
# configuration type, which is set in a libtracer/config_override.hpp fragment as plain C++.
# These two refusals are permanent (#2247): a stale -D would otherwise build a silently
# different ACL policy or LKV slot, so they are a safety net, not a migration shim.
# A value that would have changed the build is refused, naming the trait; a value equal to the
# old default changed nothing, so a build directory that merely cached it is told once and the
# entry is dropped. Checked before project(), so a refused configure costs no compiler probe.
if(DEFINED LIBTRACER_ACL_FULL)
    if(LIBTRACER_ACL_FULL)
        message(FATAL_ERROR "LIBTRACER_ACL_FULL was removed (#1722). Bind the ACL policy in "
                            "your libtracer/config_override.hpp instead: "
                            "`using acl_policy_t = full_acl_policy_t;` in a struct that "
                            "inherits tr::graph::default_config_t (docs/modules/config.md).")
    endif()
    message(WARNING "LIBTRACER_ACL_FULL was removed (#1722) and its default value did nothing; "
                    "dropping it from the cache. The ACL policy is config_t::acl_policy_t.")
    unset(LIBTRACER_ACL_FULL CACHE)
endif()
if(DEFINED LIBTRACER_LKV_SLOT)
    if(NOT LIBTRACER_LKV_SLOT STREQUAL "single_writer_slot_t")
        message(FATAL_ERROR "LIBTRACER_LKV_SLOT was removed (#1722). Bind the LKV slot in your "
                            "libtracer/config_override.hpp instead: "
                            "`using lkv_slot_t = ${LIBTRACER_LKV_SLOT};` in a struct that "
                            "inherits tr::graph::default_config_t (docs/modules/config.md).")
    endif()
    message(WARNING "LIBTRACER_LKV_SLOT was removed (#1722) and its default value did nothing; "
                    "dropping it from the cache. The LKV slot is config_t::lkv_slot_t.")
    unset(LIBTRACER_LKV_SLOT CACHE)
endif()

# Version — one source of truth, no hardcoded literal to drift. Resolution order:
#   1. the release git tag (`vMAJOR.MINOR.PATCH`), when building at a tag, so a
#      tagged release reports its exact version;
#   2. otherwise the repo-root `VERSION` file — the single hand-edited version for
#      the core release axis, mirrored into the package manifests by
#      `tools/sync-version.py` (CI-gated by version-consistency.yml);
#   3. a last-resort literal, reached only by a vendored `cpp/core/` copied away from
#      the repo root (no `VERSION` file present).
# The protocol/wire version is a separate axis, pinned by docs/spec/v1.md.
set(_libtracer_version "")
find_program(GIT_EXECUTABLE git)
if(GIT_EXECUTABLE)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --tags --abbrev=0 --match "v[0-9]*"
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE _libtracer_git_tag
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE _libtracer_git_result)
    if(_libtracer_git_result EQUAL 0 AND _libtracer_git_tag)
        # Strip the leading `v`; project() wants a bare MAJOR.MINOR.PATCH.
        string(REGEX REPLACE "^v" "" _libtracer_version "${_libtracer_git_tag}")
    endif()
endif()
if(NOT _libtracer_version AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../VERSION")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../../VERSION" _libtracer_version_file)
    string(STRIP "${_libtracer_version_file}" _libtracer_version)
endif()
if(NOT _libtracer_version)
    # Last resort: a `cpp/core/` tree vendored away from the repo-root VERSION file.
    set(_libtracer_version 0.3.0)
endif()

project(libtracer VERSION ${_libtracer_version} LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---------------------------------------------------------------------------
# Per-module build options — the project's own "a node is a chosen set of modules"
# design. Each option toggles whether its module's translation unit(s) are COMPILED
# into libtracer; it is NOT a compile-definition, so a dropped module leaves neither
# code nor a symbol behind. Selection is by which TUs compile (the no-feature-macro
# doctrine, cf. socketcan_link.cpp vs. its stub, picked by CMAKE_SYSTEM_NAME). The
# transports and the net plane default ON. The two LINK MODULES — CAN (a bus by
# construction) and the S5 liveness engine — follow the lean-default ruling (#1670,
# v0.17.0): OFF for a consumer, ON for this project's own test build, which exercises
# them and binds the matching config members through its preset fragment
# (tests/instrumented).
#
#   * The required core (below) ALWAYS compiles: the L2/L3 wire codec (frame +
#     tlv_arena), the L0/L1 substrate (backends + view/rope), path, and the L4 graph
#     runtime. A pure in-process node needs nothing more.
#   * LIBTRACER_NET_PLANE adds the FWD routing plane (op_resolve,
#     fwd_router, transport_vertex) — a node that forwards to other nodes.
#   * LIBTRACER_TRANSPORT_{TCP,UDP,WS,HTTP,CAN} each build their link module (#3254), a
#     folder under cpp/links/ and a target `libtracer_<module>`, plus shared deps
#     (posix_endpoint when any socket link is on; socketcan_link when CAN is on). WS builds
#     on HTTP, the responder for a request that is not an upgrade, which stands alone.
#     udp/tcp/ws are the net-plane builtins auto-registered on the transport vertex;
#     can/quic/webtransport are opt-in external factories.
option(LIBTRACER_NET_PLANE
       "Build the FWD net/routing plane (op_resolve, fwd_router, transport_vertex)"
       ON)
option(LIBTRACER_TRANSPORT_TCP "Build the TCP stream transport (tcp_transport_t)" ON)
option(LIBTRACER_TRANSPORT_UDP "Build the UDP datagram transport (udp_transport_t)" ON)
option(LIBTRACER_TRANSPORT_WS "Build the WebSocket transport (transport_ws_*); needs HTTP" ON)
option(LIBTRACER_TRANSPORT_HTTP "Build the HTTP responder (http_server_t)" ON)
# The link-module default (#1670): ON only for this project's top-level test build. A CAN link
# is peer-named by construction, so it needs `kBusLinks = true` — and `transport_can.cpp`
# refuses to compile without it — which the lean default no longer binds. The test build's
# preset fragment binds it, so the default follows the same condition that installs that
# fragment (below, at add_subdirectory(tests)).
if(BUILD_TESTING AND PROJECT_IS_TOP_LEVEL AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    set(_libtracer_link_modules_default ON)
else()
    set(_libtracer_link_modules_default OFF)
endif()
option(LIBTRACER_TRANSPORT_CAN
       "Build the CAN transport (transport_can + socketcan_link); needs kBusLinks = true"
       ${_libtracer_link_modules_default})
# The RFC-0014 §4 S5 link-liveness engine (self_heal_link_t) — #1470. Its own TU, so its
# own switch. OFF by default since v0.17.0 (#1670, the lean default), which keeps the 4,336 B
# of reachable `self_heal_link_t` symbols the reporter measured on an ESP32-C6 image out of a
# node that does not ask for them (`nm` on the linked ELF; ±0 B of .bss — the engine is code,
# not a static table). ON for this project's own test build, like CAN above.
#
# PAIR IT WITH THE CONFIG MEMBER. This switch decides which TUs compile; whether the engine
# is REACHABLE is `tr::graph::default_config_t::kSelfHealLinks`, bound by an override
# fragment (ADR-0068), exactly as `kBusLinks` governs the ADR-0044 bus tier. To opt in, turn
# this ON AND bind `kSelfHealLinks = true`. Binding the member without the TU is a LINK error
# naming `self_heal_link_t` — deliberately, because the mint site would be compiled in with
# no implementation behind it. The converse mistake is caught earlier and more clearly:
# `self_heal_link.cpp` opens with a `static_assert(kSelfHealLinks, …)`.
option(LIBTRACER_SELF_HEAL_LINKS
       "Build the RFC-0014 S5 link-liveness engine (self_heal_link_t); needs kSelfHealLinks = true"
       ${_libtracer_link_modules_default})

# The core source list lives in ONE file (#1702), shared with the ESP-IDF component and
# checked against the PlatformIO deny-list by tools/check_source_list.py. This file only
# SELECTS groups from it; it never names a cpp/core/src source itself.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/libtracer_sources.cmake)

# The platform (#3253): LIBTRACER_PLATFORM picks cpp/platform/<platform>/platform.cmake, which
# composes the seams core and the links build on (sync, thread_id, random, socket, wait, and optionally
# bus and crypto) from cpp/platform/blocks/. A module that needs a seam the platform lacks fails
# here, at configure time, naming the seam.
include(${CMAKE_CURRENT_SOURCE_DIR}/../platform/platform.cmake)

# The core module (#3251): L2/L3 wire codec + L0/L1 substrate + path + L4 graph runtime,
# and with LIBTRACER_NET_PLANE the FWD routing plane (op_resolve, fwd_router). Its public
# headers are <libtracer/core/...>; it holds no I/O and no platform code, which
# tools/check_public_std.py gates: what it blocks, yields or fences with comes from the
# platform's seam headers, whose folders are on its include path, and it links what the
# platform's sync seam needs (the std threads on linux).
add_library(libtracer_core STATIC ${LIBTRACER_SOURCES_CORE})
if(LIBTRACER_NET_PLANE)
    target_sources(libtracer_core PRIVATE ${LIBTRACER_SOURCES_CORE_NET_PLANE})
endif()
add_library(libtracer::core ALIAS libtracer_core)

# The links/common module (#3252): what every link shares, the connection vertex and the
# self-heal engine (sources, with LIBTRACER_NET_PLANE) and the egress, ingress and framer
# headers. Its public headers are <libtracer/common/...>, in cpp/links/common/include. It
# builds against core alone, which tools/check_public_std.py gates. Without the net plane it
# has no source, so it is a header-only (INTERFACE) target.
set(_libtracer_links_common_dir "${CMAKE_CURRENT_SOURCE_DIR}/../links/common")
if(LIBTRACER_NET_PLANE)
    add_library(libtracer_links_common STATIC ${LIBTRACER_SOURCES_LINKS_COMMON})
    # The S5 liveness engine (#1470) — see the option's own comment above.
    if(LIBTRACER_SELF_HEAL_LINKS)
        target_sources(libtracer_links_common PRIVATE ${LIBTRACER_SOURCES_SELF_HEAL_LINKS})
    endif()
    set(_libtracer_links_common_scope PUBLIC)
else()
    add_library(libtracer_links_common INTERFACE)
    set(_libtracer_links_common_scope INTERFACE)
endif()
add_library(libtracer::links_common ALIAS libtracer_links_common)
target_link_libraries(libtracer_links_common ${_libtracer_links_common_scope} libtracer_core)
target_include_directories(libtracer_links_common ${_libtracer_links_common_scope}
    $<BUILD_INTERFACE:${_libtracer_links_common_dir}/include>
    $<INSTALL_INTERFACE:include>
)

# The platform's adapters (#3253): the wait seam's adapter (epoll on linux) and the sync seam's
# static thread a link runs on (#3256), always, and the socket seam's adapter (the stream endpoint and the
# socket write) when a socket link is on. That one builds on links/common's egress and ingress,
# so the target links links/common (and so core). The bus seam's adapter compiles into the CAN
# link, the one module that names it.
add_library(libtracer_platform STATIC ${LIBTRACER_PLATFORM_WAIT_SOURCES}
                                      ${LIBTRACER_PLATFORM_THREAD_SOURCES})
add_library(libtracer::platform ALIAS libtracer_platform)
target_link_libraries(libtracer_platform PUBLIC libtracer_links_common)
# What the platform's adapters link (lwIP's Unix port on linux with LIBTRACER_LINUX_LWIP): a
# build-tree configuration, which the installed package does not carry.
foreach(_libtracer_platform_lib IN LISTS LIBTRACER_PLATFORM_LINK_LIBRARIES)
    target_link_libraries(libtracer_platform PUBLIC $<BUILD_INTERFACE:${_libtracer_platform_lib}>)
endforeach()
set(_libtracer_socket_link OFF)
foreach(_libtracer_option LIBTRACER_TRANSPORT_TCP LIBTRACER_TRANSPORT_UDP LIBTRACER_TRANSPORT_WS
                          LIBTRACER_TRANSPORT_HTTP)
    if(${_libtracer_option})
        libtracer_require_seams(${_libtracer_option} socket wait)
        set(_libtracer_socket_link ON)
    endif()
endforeach()
# The platform's private headers (the socket write, and the lwip-raw block's descriptor table,
# which its wait adapter reads too), for every adapter it compiles.
target_include_directories(libtracer_platform PRIVATE ${LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS})
if(_libtracer_socket_link)
    target_sources(libtracer_platform PRIVATE ${LIBTRACER_PLATFORM_SOCKET_SOURCES})
endif()

# The link modules (#3254): one folder under cpp/links/ and one target each, over links/common
# and the platform's seams. A module whose seam the platform lacks fails here, naming the seam.
set(LIBTRACER_LINKS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../links")
# Every link module's public include folder, for a test library that compiles their sources
# itself (cpp/core/tests).
set(LIBTRACER_LINKS_INCLUDE_DIRS "${_libtracer_links_common_dir}/include")
foreach(_libtracer_module tcp udp http ws can noise)
    list(APPEND LIBTRACER_LINKS_INCLUDE_DIRS "${LIBTRACER_LINKS_DIR}/${_libtracer_module}/include")
endforeach()

# libtracer_link_module(<module> SOURCES <src>... DEPENDS <target>... [KINDS <kind>...])
#
# Make cpp/links/<module> the static target `libtracer_<module>` (alias and export name
# `libtracer::<module>`, archive `libtracer_<module>.a`) from <src>..., linking <target>...
# PUBLIC. Its headers are <libtracer/<module>/...>. KINDS names the built-in factory kinds its
# glue TUs register (the template's `// builtin:` markers): the library around the modules
# generates its config-string factory from the kinds of the link targets it links.
function(libtracer_link_module module)
    cmake_parse_arguments(PARSE_ARGV 1 _lm "" "" "SOURCES;DEPENDS;KINDS")
    set(_t libtracer_${module})
    add_library(${_t} STATIC ${_lm_SOURCES})
    add_library(libtracer::${module} ALIAS ${_t})
    target_link_libraries(${_t} PUBLIC ${_lm_DEPENDS})
    target_include_directories(${_t} PUBLIC
        $<BUILD_INTERFACE:${LIBTRACER_LINKS_DIR}/${module}/include>
        $<INSTALL_INTERFACE:include>)
    target_include_directories(${_t} PRIVATE ${LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS})
    set_target_properties(${_t} PROPERTIES OUTPUT_NAME tracer_${module} EXPORT_NAME ${module}
                                           LIBTRACER_BUILTIN_KINDS "${_lm_KINDS}")
    set_property(GLOBAL APPEND PROPERTY LIBTRACER_LINK_TARGETS ${_t})
endfunction()

if(LIBTRACER_TRANSPORT_WS AND NOT LIBTRACER_TRANSPORT_HTTP)
    message(FATAL_ERROR "libtracer: LIBTRACER_TRANSPORT_WS builds on the http module; turn "
                        "LIBTRACER_TRANSPORT_HTTP on too.")
endif()
foreach(_libtracer_module TCP UDP HTTP WS CAN)
    if(LIBTRACER_TRANSPORT_${_libtracer_module})
        string(TOLOWER ${_libtracer_module} _libtracer_dir)
        add_subdirectory(${LIBTRACER_LINKS_DIR}/${_libtracer_dir}
                         ${CMAKE_CURRENT_BINARY_DIR}/links_${_libtracer_dir})
    endif()
endforeach()
# noise: a decorator over any byte link, header-only, when LIBTRACER_NOISE_CRYPTO names a backend.
add_subdirectory(${LIBTRACER_LINKS_DIR}/noise ${CMAKE_CURRENT_BINARY_DIR}/links_noise)
# The CWT verifier policy module (#1995): header-only, outside core, when LIBTRACER_CWT_VERIFIER.
# The option lives here, not in the module folder, so a build or a copy of the tree that leaves
# the module out (a testbed image, a vendored archive) never needs cpp/policies.
option(LIBTRACER_CWT_VERIFIER
       "Build the CWT/COSE_Sign1 Ed25519 verifier policy module (needs a Noise crypto backend)" OFF)
if(LIBTRACER_CWT_VERIFIER)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../policies/cwt ${CMAKE_CURRENT_BINARY_DIR}/policies_cwt)
endif()
get_property(LIBTRACER_LINK_TARGETS GLOBAL PROPERTY LIBTRACER_LINK_TARGETS)

# The library around the modules: the in-process loopback link and, with the net plane, the
# config-string link factory. It links links/common, the platform and every link module (and so
# core) PUBLIC, so `libtracer::libtracer` is still the whole node.
add_library(libtracer STATIC ${LIBTRACER_SOURCES_LOOPBACK})
target_link_libraries(libtracer PUBLIC libtracer_links_common libtracer_platform
                                       ${LIBTRACER_LINK_TARGETS})
# Every link module's headers, built or not: the umbrella header (`tracer.hpp`) names the tcp and
# udp links, and a header-only use of a link compiles in any build, as when the headers lived in
# core's folder.
target_include_directories(libtracer PUBLIC "$<BUILD_INTERFACE:${LIBTRACER_LINKS_INCLUDE_DIRS}>")

# The net/routing plane (LIBTRACER_NET_PLANE). The graph runtime above works without it
# for a pure in-process node.
if(LIBTRACER_NET_PLANE)
    # The config-string link factory transport_vertex_t wires up: the dispatcher
    # (register_builtin_transports), generated from the one template,
    # cpp/links/common/src/builtin_transports.cpp.in (#2439), calling exactly the factory kinds
    # of the link targets linked above (#3254), each of which compiles its own glue TU (udp,
    # tcp, and ws as its dial and listen halves, #2816). The ESP-IDF component generates it
    # with the same function, and PlatformIO with its build script. No preprocessor macros: a
    # link not linked contributes neither its glue TU nor a call, so nothing references it.
    set(_libtracer_builtin_kinds "")
    foreach(_libtracer_target IN LISTS LIBTRACER_LINK_TARGETS)
        get_target_property(_libtracer_kinds ${_libtracer_target} LIBTRACER_BUILTIN_KINDS)
        list(APPEND _libtracer_builtin_kinds ${_libtracer_kinds})
    endforeach()
    libtracer_generate_builtin_transports(
        ${CMAKE_CURRENT_BINARY_DIR}/generated/builtin_transports.cpp ${_libtracer_builtin_kinds})
    target_sources(libtracer PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated/builtin_transports.cpp)
endif()

# Namespaced alias so a build-tree consumer (add_subdirectory / FetchContent) links
# the SAME `libtracer::libtracer` name that `find_package(libtracer)` provides from
# the installed package — one target spelling regardless of how libtracer was pulled in.
add_library(libtracer::libtracer ALIAS libtracer)
target_link_libraries(libtracer_core PUBLIC ${LIBTRACER_PLATFORM_CORE_LIBRARIES})
target_include_directories(libtracer_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    "$<BUILD_INTERFACE:${LIBTRACER_PLATFORM_INCLUDE_DIRS}>"
    $<INSTALL_INTERFACE:include>
)
target_compile_features(libtracer_core PUBLIC cxx_std_23)
# The CMake target is `libtracer`, but the artifact ships as `libtracer.a` (not the
# double-prefixed `liblibtracer.a`) so a non-CMake downstream links it with the
# conventional `-ltracer`. CMake consumers use the imported `libtracer::libtracer`
# target and are unaffected by the file name. (The ESP-IDF component archive stays
# `liblibtracer.a` — that name is fixed by the IDF component build, a separate tree.)
set_target_properties(libtracer PROPERTIES OUTPUT_NAME tracer)
# Installed as `libtracer::core`, the same name the build tree's alias gives it.
set_target_properties(libtracer_core PROPERTIES OUTPUT_NAME tracer_core EXPORT_NAME core)
set_target_properties(libtracer_links_common PROPERTIES EXPORT_NAME links_common)
set_target_properties(libtracer_platform PROPERTIES OUTPUT_NAME tracer_platform EXPORT_NAME platform)
if(LIBTRACER_NET_PLANE)
    set_target_properties(libtracer_links_common PROPERTIES OUTPUT_NAME tracer_links_common)
endif()
# -Werror=switch (MSVC C4062) is a HARD error, not a taste warning: the library carries
# hand-written maps out of closed enums — status_t -> wire::err_t at the L4->wire cast point
# (op_resolve_walk.hpp), status_t -> its wire name (status.hpp) — and those switches are the
# only thing keeping a new enumerator from being reported as some OTHER member. None of them
# carries a `default:` label or a fall-through tail, so the enumerator that nobody mapped is a
# red build here rather than a mislabelled error code on the wire at a peer (#876). Promoted
# per switch, not blanket -Werror: a warning that has no wire consequence still must not fail
# a build on a toolchain nobody has tried yet.
set(_libtracer_compiled_targets libtracer_core libtracer_platform libtracer ${LIBTRACER_LINK_TARGETS})
if(LIBTRACER_NET_PLANE)
    list(APPEND _libtracer_compiled_targets libtracer_links_common)
endif()
foreach(_libtracer_target IN LISTS _libtracer_compiled_targets)
    if(MSVC)
        target_compile_options(${_libtracer_target} PRIVATE /W4 /we4062)
    else()
        target_compile_options(${_libtracer_target} PRIVATE -Wall -Wextra -Werror=switch)
    endif()
endforeach()

# ---- libtracer/core/config.hpp — per-target build configuration as plain C++ (ADR-0068) ----
# The defaults are C++ literals in include/libtracer/core/config.hpp and the build system does not
# spell them at all. A target with non-default knobs supplies a `libtracer/config_override.hpp`
# fragment earlier on the include path; config.hpp picks it up and uses the `config_t` it binds.
# One file per build ⇒ every TU agrees ⇒ no per-TU -D ODR hazard, which is the property the
# older generated-header arrangement existed to provide. Deleting the template deleted with it
# the checked-in second copy of the defaults and the configure-time drift gate that guarded the
# two against each other — a class of rot that cannot occur when there is one copy (§Erratum 1).
#
# The ACL policy and the LKV slot are traits like any other: `using acl_policy_t = ...;` and
# `using lkv_slot_t = ...;` in that fragment. Their one-release CMake options
# (-DLIBTRACER_ACL_FULL, -DLIBTRACER_LKV_SLOT) were removed in #1722 and are refused above.

# The platform's own modules (#3257): QUIC and WebTransport, on msquic, are modules of the linux
# platform, each a folder under cpp/platform/linux/ and a target `libtracer_<module>`, and never
# part of `libtracer` itself. LIBTRACER_WITH_QUIC configures both (msquic must be installed; the
# quic CI job builds it from source). A platform that does not carry them refuses the option at
# configure time, naming the module. The ROS 2 package and the GPU backend are the platform's
# too, each its own CMake project that consumes this one (cpp/platform/linux/ros2, .../cuda).
option(LIBTRACER_WITH_QUIC "Configure the quic and webtransport modules (need msquic)" OFF)
if(LIBTRACER_WITH_QUIC)
    libtracer_require_modules(LIBTRACER_WITH_QUIC quic webtransport)
    foreach(_libtracer_module quic webtransport)
        add_subdirectory(${LIBTRACER_PLATFORM_DIR}/${_libtracer_module}
                         ${CMAKE_CURRENT_BINARY_DIR}/platform_${_libtracer_module})
    endforeach()
endif()

# Install / export: make libtracer consumable with `find_package(libtracer)` and
# `target_link_libraries(app PRIVATE libtracer::libtracer)` — the release-hardening
# packaging seam (before this, a downstream could only source-vendor the tree).
# Scope: the default-build module targets. The optional quic and webtransport
# modules are intentionally NOT part of the installed package yet — they link an
# imported msquic target whose provenance (CMake package vs. bare library search)
# can't be faithfully reconstructed in an exported config; packaging them cleanly is
# its own follow-up. Gated on LIBTRACER_INSTALL (default: only when top-level), so
# an embedding parent (cpp/bench/, esp-idf) that add_subdirectory()s core never
# inherits install rules it didn't ask for.
# A build on lwIP's Unix port (LIBTRACER_LINUX_LWIP) is a build-tree test configuration: its
# platform compiles the lwIP wait adapter against an lwIP fetched into the build tree, which no
# installed package carries, so it installs nothing.
if(LIBTRACER_LINUX_LWIP)
    if(LIBTRACER_INSTALL)
        message(FATAL_ERROR "libtracer: LIBTRACER_LINUX_LWIP is a build-tree test configuration "
                            "and installs nothing; leave LIBTRACER_INSTALL off.")
    endif()
    set(LIBTRACER_INSTALL OFF)
endif()
option(LIBTRACER_INSTALL "Generate install/export rules for libtracer" ${PROJECT_IS_TOP_LEVEL})
if(LIBTRACER_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    # Every module target (#3251-#3254), each under its own `libtracer::<module>` name: a
    # consumer links the modules it uses, or `libtracer::libtracer` for the whole node.
    set(_libtracer_installed libtracer_core libtracer_platform libtracer_links_common
        ${LIBTRACER_LINK_TARGETS} libtracer)
    if(TARGET libtracer_noise)
        list(APPEND _libtracer_installed libtracer_noise)
    endif()
    if(TARGET libtracer_monocypher)
        list(APPEND _libtracer_installed libtracer_monocypher)
        install(FILES ${LIBTRACER_PLATFORM_CRYPTO_DIR_psa}/../vendor/monocypher/monocypher.h
                      ${LIBTRACER_PLATFORM_CRYPTO_DIR_psa}/../vendor/monocypher/monocypher-ed25519.h
                DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libtracer/monocypher)
    endif()
    if(TARGET libtracer_cwt)
        list(APPEND _libtracer_installed libtracer_cwt)
        install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/../policies/cwt/include/libtracer
                DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endif()
    install(TARGETS ${_libtracer_installed}
        EXPORT libtracerTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

    install(DIRECTORY include/libtracer DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    # links/common's headers and every link module's (#3254), as `libtracer` carries them.
    foreach(_libtracer_links_dir IN LISTS LIBTRACER_LINKS_INCLUDE_DIRS)
        install(DIRECTORY ${_libtracer_links_dir}/libtracer DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endforeach()
    # The platform's seam headers (#3253), from the block folders it composes.
    foreach(_libtracer_platform_dir IN LISTS LIBTRACER_PLATFORM_INCLUDE_DIRS)
        install(DIRECTORY ${_libtracer_platform_dir}/libtracer DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endforeach()
    # The crypto seam (#3253): the one backend this build names answers
    # libtracer/platform/crypto.hpp, so an installed Noise consumer finds the header
    # security_noise.hpp includes. A `none` build installs no backend.
    if(NOT LIBTRACER_NOISE_CRYPTO STREQUAL "none")
        install(DIRECTORY ${LIBTRACER_PLATFORM_CRYPTO_DIR_${LIBTRACER_NOISE_CRYPTO}}/libtracer
                DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endif()
    # config.hpp itself is the checked-in default the directory copy above brought along. The
    # fragment this build found, if any, goes beside it (ADR-0068, #3436), so an installed
    # non-default package is self-consistent: its consumers bind the same config_t. The build
    # finds a fragment where its compiler does, on the include path CMAKE_CXX_FLAGS gives every
    # target (-I or -isystem), first match first. A consumer whose config_t still differs fails
    # to link, by graph_t's constructor (config_stamp_t). A fragment an embedding parent puts on
    # a target's own include path is that parent's to ship; such a build installs nothing.
    separate_arguments(_libtracer_flags NATIVE_COMMAND "${CMAKE_CXX_FLAGS}")
    set(_libtracer_fragment "")
    set(_libtracer_dir_next FALSE)
    foreach(_libtracer_flag IN LISTS _libtracer_flags)
        set(_libtracer_dir "")
        if(_libtracer_dir_next)
            set(_libtracer_dir "${_libtracer_flag}")
            set(_libtracer_dir_next FALSE)
        elseif(_libtracer_flag STREQUAL "-I" OR _libtracer_flag STREQUAL "-isystem")
            set(_libtracer_dir_next TRUE)
        elseif(_libtracer_flag MATCHES "^-(isystem|I)(.+)$")
            set(_libtracer_dir "${CMAKE_MATCH_2}")
        endif()
        if(NOT _libtracer_fragment AND _libtracer_dir
           AND EXISTS "${_libtracer_dir}/libtracer/config_override.hpp")
            set(_libtracer_fragment "${_libtracer_dir}/libtracer/config_override.hpp")
        endif()
    endforeach()
    if(_libtracer_fragment)
        message(STATUS "libtracer: installing the configuration fragment ${_libtracer_fragment}")
        install(FILES "${_libtracer_fragment}" DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libtracer)
    endif()

    set(LIBTRACER_CMAKE_CONFIG_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/libtracer)

    install(EXPORT libtracerTargets
        FILE libtracerTargets.cmake
        NAMESPACE libtracer::
        DESTINATION ${LIBTRACER_CMAKE_CONFIG_DIR})

    # Dependencies the exported config must re-find. Threads is unconditional; the other is the
    # Noise module's crypto library, when it is an imported target (links/noise). The GPU backend
    # is its own project under cpp/platform/linux/cuda, so core's export carries no vendor usage
    # requirement to reconstruct: that project links its own toolkit.
    set(LIBTRACER_PACKAGE_DEPENDENCIES "find_dependency(Threads)\n${LIBTRACER_NOISE_PACKAGE_DEPENDENCY}")

    configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/libtracerConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/libtracerConfig.cmake
        INSTALL_DESTINATION ${LIBTRACER_CMAKE_CONFIG_DIR})

    # Pre-1.0: a 0.x minor bump may break the C++ API (per CHANGELOG), so match on
    # minor, not major — a consumer that asks for 0.3 won't silently accept 0.4.
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/libtracerConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMinorVersion)

    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/libtracerConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/libtracerConfigVersion.cmake
        DESTINATION ${LIBTRACER_CMAKE_CONFIG_DIR})
endif()

# #2599: every test gets a finite TIMEOUT, so a hung test fails by name instead of stalling
# its ctest run (or, in CI, being cancelled with the job). The default is 120 s, times
# LIBTRACER_TEST_TIMEOUT_SCALE: 3 in a sanitizer build, whose slowest tests run up to ~10x
# their plain time, 1 otherwise. A test that already sets its own TIMEOUT keeps it. Each
# directory that declares tests calls libtracer_default_test_timeouts() as its last line,
# so a test added anywhere above that call picks the default up.
set(LIBTRACER_TEST_TIMEOUT_DEFAULT_SCALE 1)
if(CMAKE_CXX_FLAGS MATCHES "-fsanitize=")
    set(LIBTRACER_TEST_TIMEOUT_DEFAULT_SCALE 3)
endif()
set(LIBTRACER_TEST_TIMEOUT_SCALE "${LIBTRACER_TEST_TIMEOUT_DEFAULT_SCALE}" CACHE STRING
    "Multiplier on the 120 s default ctest TIMEOUT (3 when CMAKE_CXX_FLAGS has -fsanitize=)")
math(EXPR LIBTRACER_TEST_TIMEOUT "120 * ${LIBTRACER_TEST_TIMEOUT_SCALE}")
function(libtracer_default_test_timeouts)
    get_property(_tests DIRECTORY PROPERTY TESTS)
    foreach(_test IN LISTS _tests)
        get_test_property(${_test} TIMEOUT _timeout)
        if(NOT _timeout)
            set_tests_properties(${_test} PROPERTIES TIMEOUT ${LIBTRACER_TEST_TIMEOUT})
        endif()
    endforeach()
endfunction()

if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    enable_testing()
    message(STATUS "libtracer: default ctest TIMEOUT ${LIBTRACER_TEST_TIMEOUT} s (scale ${LIBTRACER_TEST_TIMEOUT_SCALE})")
    # The test preset (#1664, #1670): the test build binds config_t::kInstrumentCounters so the
    # ancestor-walk / canonical-fallback ablations can read their counters, and opts in to the two
    # link modules (kBusLinks, kSelfHealLinks) whose TUs the options above compile. Listed FIRST, so it
    # also sits ahead of a fragment the build supplies — and yields to that one by
    # `#include_next` (see the fragment), never shadowing the configuration a CI leg tests.
    target_include_directories(libtracer_core BEFORE PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/tests/instrumented>)
    # The conformance vectors reach the tests at RUN time (#2990): every test gets
    # LIBTRACER_VECTORS_DIR in its ctest ENVIRONMENT (libtracer_test_dir_properties in
    # tests/CMakeLists.txt), and test_vectors.hpp reads it. A compile definition would put the
    # checkout's absolute path into each object, so a build from another directory could never
    # hit the compiler cache.
    set(LIBTRACER_VECTORS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../conformance/vectors/v1")

    # The platform's seam folders (#3253) as -I flags: a list for a compile a test runs itself, and
    # `|`-joined (LT_PLATFORM_FLAGS) for a script-mode probe, which takes them as one argument.
    list(TRANSFORM LIBTRACER_PLATFORM_INCLUDE_DIRS PREPEND "-I"
         OUTPUT_VARIABLE _lt_platform_include_flags)
    list(JOIN _lt_platform_include_flags "|" LT_PLATFORM_FLAGS)
    # The link modules' include folders (#3254), the same two ways.
    list(TRANSFORM LIBTRACER_LINKS_INCLUDE_DIRS PREPEND "-I"
         OUTPUT_VARIABLE _lt_links_include_flags)
    list(JOIN _lt_links_include_flags "|" LT_LINKS_FLAGS)
    # The quic and webtransport modules' include folders (#3257), on a platform that carries them,
    # for the header-only checks that run whether or not LIBTRACER_WITH_QUIC builds them.
    set(LT_MODULE_FLAGS "")
    get_property(_lt_platform_modules GLOBAL PROPERTY LIBTRACER_PLATFORM_MODULES)
    if("quic" IN_LIST _lt_platform_modules)
        set(LT_MODULE_FLAGS
            "-I${LIBTRACER_PLATFORM_DIR}/quic/include|-I${LIBTRACER_PLATFORM_DIR}/webtransport/include")
    endif()
    add_subdirectory(tests)
    # The links/common module's own tests (#3252), beside its sources, and each link module's
    # (#3254) whose target this build makes. Each declares its tests against its module's target
    # and carries the ctest label of its module.
    add_subdirectory(${_libtracer_links_common_dir}/tests ${CMAKE_CURRENT_BINARY_DIR}/links_common_tests)
    foreach(_libtracer_module tcp udp http ws can noise)
        if(TARGET libtracer_${_libtracer_module})
            add_subdirectory(${LIBTRACER_LINKS_DIR}/${_libtracer_module}/tests
                             ${CMAKE_CURRENT_BINARY_DIR}/links_${_libtracer_module}_tests)
        endif()
    endforeach()
    # The platform's own modules' tests (#3257), likewise, for each this build configures.
    foreach(_libtracer_module quic webtransport)
        if(TARGET libtracer_${_libtracer_module})
            add_subdirectory(${LIBTRACER_PLATFORM_DIR}/${_libtracer_module}/tests
                             ${CMAKE_CURRENT_BINARY_DIR}/platform_${_libtracer_module}_tests)
        endif()
    endforeach()
    if(TARGET libtracer_cwt)
        add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../policies/cwt/tests
                         ${CMAKE_CURRENT_BINARY_DIR}/policies_cwt_tests)
    endif()
    # The seam contract suite (#3253), run on the selected platform.
    add_subdirectory(${LIBTRACER_BLOCKS_DIR}/contract/tests ${CMAKE_CURRENT_BINARY_DIR}/seam_contract_tests)
    # The lwip-sockets block's suites and lwIP's Unix port's own (#3258), where linux runs on it.
    if(LIBTRACER_LINUX_LWIP)
        add_subdirectory(${LIBTRACER_BLOCKS_DIR}/lwip-sockets/tests
                         ${CMAKE_CURRENT_BINARY_DIR}/lwip_sockets_tests)
        add_subdirectory(${LIBTRACER_BLOCKS_DIR}/lwip-unix/tests ${CMAKE_CURRENT_BINARY_DIR}/lwip_unix_tests)
        # The lwip-raw block's TCP write (#3353), on lwIP's own TCP.
        add_subdirectory(${LIBTRACER_BLOCKS_DIR}/lwip-raw/tests ${CMAKE_CURRENT_BINARY_DIR}/lwip_raw_tests)
        # The suites of other folders that run on lwIP's sockets there (the core-ci job
        # build-test-lwip-unix); every other test of this build keeps the C library's.
        libtracer_lwip_unix_executable(seam_contract_test thread_id_test wait_module_test
                                       http_responder_test)
    endif()
    # The lwip-raw block's suites (#2149), where linux runs it on lwIP's Unix port with NO_SYS 1.
    if(LIBTRACER_LINUX_LWIP_RAW)
        add_subdirectory(${LIBTRACER_BLOCKS_DIR}/lwip-raw/tests ${CMAKE_CURRENT_BINARY_DIR}/lwip_raw_tests)
        # The seam contract on the seams the baremetal platform composes (#3260).
        libtracer_lwip_raw_executable(seam_contract_test thread_id_test)
    endif()
    # The esp-idf platform's host suites (#3256): its chip TUs (the static FreeRTOS task, and the
    # twai module's TWAI link) compiled against host fakes of the IDF facilities they rest on.
    add_subdirectory(${LIBTRACER_PLATFORM_ROOT}/esp-idf/tests ${CMAKE_CURRENT_BINARY_DIR}/esp_idf_tests)
    if(TARGET libtracer_can)
        add_subdirectory(${LIBTRACER_PLATFORM_ROOT}/esp-idf/twai/tests
                         ${CMAKE_CURRENT_BINARY_DIR}/esp_idf_twai_tests)
    endif()
endif()

# M3: the in-process pub/sub example (the P0 node end to end). Built by default
# when libtracer is the top-level project; runs as a smoke test under CTest.
option(LIBTRACER_BUILD_EXAMPLES "Build the core examples" ${PROJECT_IS_TOP_LEVEL})
if(LIBTRACER_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/CMakeLists.txt")
    add_subdirectory(examples)
endif()
