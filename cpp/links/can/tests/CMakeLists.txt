# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The can link module's own tests (#3254). Each links `libtracer_can` (and so links/common and
# core) and not the library around the modules; libtracer_link_module_tests, at the end, labels
# them `can` and builds them with `libtracer_can_tests`. The shared test helpers are core's, in
# cpp/core/tests.

# #55 — transport_can pure framing layer (29-bit ID codec, can_framing,
# can_reassembly, the CAN transport's own advertise codec; no SocketCAN). Links libtracer for heap_alloc.
add_executable(can_frames_test can_frames_test.cpp)
target_link_libraries(can_frames_test PRIVATE libtracer_can)
libtracer_test_warnings(can_frames_test)
add_test(NAME can_frames COMMAND can_frames_test)

# #55 (increment 2) — transport_can SocketCAN binding, exercised over an in-memory
# fake link (no kernel CAN needed; the real vcan path runs in the can-vcan-e2e CI job).
add_executable(transport_can_test transport_can_test.cpp)
target_link_libraries(transport_can_test PRIVATE libtracer_can)
libtracer_test_warnings(transport_can_test)
add_test(NAME transport_can COMMAND transport_can_test)

# #383 — owned in-flight TX storage for asynchronous can_link_t backends (the
# TWAI UAF fix's host-testable half): ownership/exhaustion/reuse invariants,
# the acquirer-vs-tx-done-ISR cross-thread contract (TSan-meaningful), and the
# FULL policy — bounded backpressure loses nothing, zero-wait drops are counted.
add_executable(can_tx_pool_test can_tx_pool_test.cpp)
target_link_libraries(can_tx_pool_test PRIVATE libtracer_can)
libtracer_test_warnings(can_tx_pool_test)
add_test(NAME can_tx_pool COMMAND can_tx_pool_test)

# #55 (increment 2) — real-bus smoke test over a kernel vcan0 device, plus the #931
# can_link_t seam-rule vectors (an injected RTR / 11-bit standard frame must not
# cross ingress; an over-length classic frame must not cross egress). Self-skips
# (clean exit) when vcan0 cannot bind, so it is harmless in the normal suite; the
# dedicated can-vcan-e2e CI job sets vcan0 up so the SocketCAN path runs for real.
# LINUX-ONLY: it speaks <linux/can.h> directly to inject the frames no well-formed
# link would emit — platform selection is a build-system concern, never an in-source
# #ifdef (the same doctrine that picks socketcan_link.cpp over its stub). It also links
# socketcan_link_t itself, so it needs the CAN module as well as the platform (#1293).
# #2523: ctest runs it through vcan_private_ns.sh, which gives each run its OWN vcan0 in
# a fresh unprivileged user + network namespace. The enumeration and bystander checks
# count every node on the bus, so two runs on one host (two sanitizer jobs on the same
# runner host) failed each other on a shared vcan0. Where no namespace can be made (a
# Docker job, no vcan module) the wrapper runs the test as before, unless
# LIBTRACER_VCAN_NS=required (the CI host jobs), which fails the run instead.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(transport_can_vcan_test transport_can_vcan_test.cpp)
    target_link_libraries(transport_can_vcan_test PRIVATE libtracer_can)
    libtracer_test_warnings(transport_can_vcan_test)
    add_test(NAME transport_can_vcan
             COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/vcan_private_ns.sh"
                     $<TARGET_FILE:transport_can_vcan_test>)

    # #2252 — a SocketCAN write never waits: a full socket drops the frame, counted. The calls
    # that open the socket are wrapped to hand the link a socketpair nobody reads, so it runs
    # with no CAN interface.
    add_executable(socketcan_nonblocking_test socketcan_nonblocking_test.cpp)
    target_link_libraries(socketcan_nonblocking_test PRIVATE libtracer_can)
    target_link_options(socketcan_nonblocking_test
                        PRIVATE "-Wl,--wrap=socket,--wrap=ioctl,--wrap=bind")
    libtracer_test_warnings(socketcan_nonblocking_test)
    add_test(NAME socketcan_nonblocking COMMAND socketcan_nonblocking_test)
    set_tests_properties(socketcan_nonblocking PROPERTIES TIMEOUT 60)

    # #3384 — a plane holding a CAN connection is torn down with no CAN thread anywhere: the
    # factory is given the test's wait module, which the test drives itself, and a build
    # without link threads refuses a link given none. Real vcan0, through the same wrapper.
    add_executable(can_plane_teardown_test can_plane_teardown_test.cpp)
    target_link_libraries(can_plane_teardown_test PRIVATE libtracer_can)
    libtracer_test_warnings(can_plane_teardown_test)
    add_test(NAME can_plane_teardown
             COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/vcan_private_ns.sh"
                     $<TARGET_FILE:can_plane_teardown_test>)
endif()

# The other half of the refusal (#375 deliverable 3): `transport_can.cpp`'s
# `static_assert(kBusLinks, ...)`. A rejection is not observable from a compiled binary — by the
# time a test runs, the TU that should have been rejected has already compiled — so the check
# drives the compiler over the REAL TU under both bindings, exactly as the #1158 spin-pool guard
# does. It lives with the CAN module, whose option is the one whose combination with `kBusLinks =
# false` is the contradiction; the bus-closed CI leg turns CAN off and so never reaches it, which
# is precisely why this guard has to exist separately. The ALLOWED arm binds the test preset
# (tests/instrumented, `kBusLinks = true`), the FORBIDDEN arm the fragment written here — both
# explicit, because the stock default has been `false` since #1670.
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/bus-closed/libtracer/config_override.hpp
"/**
 * @file
 * @brief GENERATED test fixture — the ADR-0044 bus module closed out (#375 deliverable 3).
 */
#pragma once

namespace tr::graph {

/** @brief The defaults, with no peer-named links at all (a point-to-point node). */
struct bus_closed_config_t : default_config_t {
    static constexpr bool kBusLinks = false;
};

using config_t = bus_closed_config_t;

}  // namespace tr::graph
")
add_test(NAME bus_can_guard COMMAND ${CMAKE_COMMAND}
         -DLT_CXX=${CMAKE_CXX_COMPILER}
         -DLT_CORE_INCLUDE=${PROJECT_SOURCE_DIR}/include
         "-DLT_PLATFORM_FLAGS=${LT_PLATFORM_FLAGS}"
         "-DLT_LINKS_FLAGS=${LT_LINKS_FLAGS}"
         -DLT_BUS_OPEN_INCLUDE=${PROJECT_SOURCE_DIR}/tests/instrumented
         -DLT_BUS_CLOSED_INCLUDE=${CMAKE_CURRENT_BINARY_DIR}/bus-closed
         -DLT_PROBE=${CMAKE_CURRENT_SOURCE_DIR}/../src/transport_can.cpp
         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/bus_can_guard.cmake)

libtracer_link_module_tests(can)
