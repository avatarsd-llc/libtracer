# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The CWT verifier policy module's own tests (#1995), configured when LIBTRACER_CWT_VERIFIER is
# on. libtracer_link_module_tests, at the end, labels them `cwt` and builds them with
# `libtracer_cwt_tests`. The shared test helpers are core's, in cpp/core/tests.

# cwt_verifier_test: a valid credential yields its role; each check refuses what it must. It
# signs its credentials with libsodium, so it runs on the sodium backend; the Ed25519 verify every
# backend shares is proven per backend by the noise module's ed25519_test.
if(LIBTRACER_NOISE_CRYPTO STREQUAL "sodium")
    add_executable(cwt_verifier_test cwt_verifier_test.cpp)
    target_link_libraries(cwt_verifier_test PRIVATE libtracer_cwt)
    libtracer_test_warnings(cwt_verifier_test)
    add_test(NAME cwt_verifier COMMAND cwt_verifier_test)

    # A laptop claims two boards and issues their credentials (#1996), signed with libsodium too.
    # Recipe: docs/examples/enrol-two-boards.md.
    add_executable(enrol_two_boards ../examples/enrol_two_boards.cpp)
    target_link_libraries(enrol_two_boards PRIVATE libtracer_cwt libtracer_udp)
    libtracer_test_warnings(enrol_two_boards)
    add_test(NAME example_enrol_two_boards COMMAND enrol_two_boards)
    set_tests_properties(example_enrol_two_boards PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
endif()

libtracer_link_module_tests(cwt)
