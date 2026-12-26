# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The webtransport module's own tests (#3257). Each links `libtracer_webtransport` and the library
# around the link modules; libtracer_link_module_tests, at the end, labels them `webtransport` and
# builds them with `libtracer_webtransport_tests`. The shared test helpers are core's, in
# cpp/core/tests, and the msquic TSan suppressions are the quic module's.
set(_libtracer_msquic_supp "${CMAKE_CURRENT_SOURCE_DIR}/../../quic/tests/tsan-msquic.supp")
set(_libtracer_dev_cert "${PROJECT_SOURCE_DIR}/../../tools/gen-dev-cert.sh")

# ADR-0043 Phase B — the WebTransport endpoint harness: the module-private minimal H3/QPACK layer
# pinned against RFC vectors, then self-contained end-to-end coverage (the module's C++
# WebTransport CLIENT half against its server: session establishment, framing over the 0x41 frame
# channel, ADR-0042 owning delivery + backpressure, the FWD READ round-trip — the #92 shape
# without a browser) and a config-created `kind=webtransport`.
add_executable(webtransport_test webtransport_test.cpp)
target_link_libraries(webtransport_test PRIVATE libtracer_webtransport libtracer)
libtracer_test_warnings(webtransport_test)
target_compile_definitions(webtransport_test PRIVATE LIBTRACER_DEV_CERT_SCRIPT="${_libtracer_dev_cert}")
add_test(NAME webtransport COMMAND webtransport_test)
set_tests_properties(webtransport PROPERTIES ENVIRONMENT
    "TSAN_OPTIONS=suppressions=${_libtracer_msquic_supp}")

# ADR-0043 Phase B (interop) — standalone WebTransport echo harness driven by the TS
# transport-webtransport browser interop test (puppeteer/chrome, when available). Like
# ws_interop_server it is a helper binary the TS test spawns, NOT an add_test().
add_executable(wt_interop_server wt_interop_server.cpp)
target_link_libraries(wt_interop_server PRIVATE libtracer_webtransport libtracer)
libtracer_test_warnings(wt_interop_server)

# #1182 — the OUT-OF-PROCESS WebTransport peer. `probe_fail_hook_t::hook` is process-wide, so
# gating the transport's two peer-driven allocations means putting the peer in another process;
# this binary is raw_wt_client.hpp behind a line protocol, and it is spawned by
# webtransport_alloc_gate_test, NOT an add_test() of its own.
add_executable(wt_peer_driver wt_peer_driver.cpp)
target_link_libraries(wt_peer_driver PRIVATE libtracer_webtransport libtracer)
libtracer_test_warnings(wt_peer_driver)

add_executable(webtransport_alloc_gate_test webtransport_alloc_gate_test.cpp)
target_link_libraries(webtransport_alloc_gate_test PRIVATE libtracer_webtransport libtracer)
libtracer_test_warnings(webtransport_alloc_gate_test)
add_dependencies(webtransport_alloc_gate_test wt_peer_driver)
target_compile_definitions(webtransport_alloc_gate_test PRIVATE
    LIBTRACER_DEV_CERT_SCRIPT="${_libtracer_dev_cert}"
    LIBTRACER_WT_PEER_DRIVER="$<TARGET_FILE:wt_peer_driver>")
add_test(NAME webtransport_alloc_gate COMMAND webtransport_alloc_gate_test)
set_tests_properties(webtransport_alloc_gate PROPERTIES ENVIRONMENT
    "TSAN_OPTIONS=suppressions=${_libtracer_msquic_supp}")

libtracer_link_module_tests(webtransport)
