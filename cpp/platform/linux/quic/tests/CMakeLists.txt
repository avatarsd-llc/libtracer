# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The quic module's own tests (#3257). The test links `libtracer_quic` and the library around the
# link modules (its nodes compose the whole graph); libtracer_link_module_tests, at the end, labels
# it `quic` and builds it with `libtracer_quic_tests`. The shared test helpers are core's, in
# cpp/core/tests.

# ADR-0043 Phase A — raw duplex, split/coalesced chunk reassembly + big-frame chunking,
# oversize-prefix rejection + teardown, ADR-0042 owning delivery + backpressure drain, two-node
# FWD end-to-end over localhost QUIC, and a config-created `kind=quic` connection via the
# register_transport_type extension seam. The test generates its own self-signed dev cert via
# tools/gen-dev-cert.sh at startup.
add_executable(quic_test quic_test.cpp)
target_link_libraries(quic_test PRIVATE libtracer_quic libtracer)
libtracer_test_warnings(quic_test)
target_compile_definitions(quic_test PRIVATE
    LIBTRACER_DEV_CERT_SCRIPT="${PROJECT_SOURCE_DIR}/../../tools/gen-dev-cert.sh")
add_test(NAME quic COMMAND quic_test)
# libmsquic.so is not TSan-instrumented — suppress races INSIDE the library (TSan cannot see its
# internal synchronization); libtracer's own code stays fully gated (see tsan-msquic.supp). The
# webtransport module's tests take the same file. Harmless for non-TSan builds.
set_tests_properties(quic PROPERTIES ENVIRONMENT
    "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tsan-msquic.supp")

libtracer_link_module_tests(quic)
