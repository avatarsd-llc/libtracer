# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The links/common module's own tests (#3252). Each links `libtracer_links_common` and not the
# library around it, and carries the ctest label `links_common`, so
# `cmake --build <dir> --target libtracer_links_common_tests` builds links/common, core and these
# alone and `ctest -L links_common` runs them: how CI proves links/common builds and passes with
# core as its only dependency. The shared test helpers (test_support.hpp, fake_link.hpp) are
# core's, in cpp/core/tests. cpp/core/CMakeLists.txt adds this directory after cpp/core/tests,
# whose functions (libtracer_test_warnings) it uses.
set(_libtracer_core_tests_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../../core/tests")

function(libtracer_links_common_test name)
    add_executable(${name}_test ${name}_test.cpp)
    target_link_libraries(${name}_test PRIVATE libtracer_links_common ${ARGN})
    target_include_directories(${name}_test PRIVATE ${_libtracer_core_tests_dir})
    libtracer_test_warnings(${name}_test)
    add_test(NAME ${name} COMMAND ${name}_test)
    set_tests_properties(${name} PROPERTIES LABELS links_common)
endfunction()

# u32-length-prefix stream reassembler (length_prefix_framer.hpp) — the extracted
# transport_quic/webtransport RX state machine, tested without a live connection.
libtracer_links_common_test(length_prefix_framer)

if(LIBTRACER_NET_PLANE)
    # #2144 — the shared-frame egress module (ADR-0087 §2): SAMPLE latest-wins, STREAM order
    # and its two pressure arms, part writes, counted stalls, close, a stalled peer delaying no other
    # (over the #2139 fake link), and the writer-role handoff under contention (the TSan leg).
    libtracer_links_common_test(egress)
    set_tests_properties(egress PROPERTIES TIMEOUT 120)
    # #2310 — a peer's lane lock never livelocks a higher-priority sender against a
    # preempted lower-priority holder on one CPU (#1618). SKIPS (77) without SCHED_FIFO.
    libtracer_links_common_test(egress_inversion Threads::Threads)
    set_tests_properties(egress_inversion PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()

add_custom_target(libtracer_links_common_tests DEPENDS length_prefix_framer_test)
if(LIBTRACER_NET_PLANE)
    add_dependencies(libtracer_links_common_tests egress_test egress_inversion_test)
endif()

# The properties a test carries by name (RUN_SERIAL for `egress`, the conformance vectors' path).
libtracer_test_dir_properties()
# #2599: the default TIMEOUT for every test above without its own. Keep this the last line.
libtracer_default_test_timeouts()
