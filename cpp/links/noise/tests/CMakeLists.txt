# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The noise link module's own tests (#3254), configured when LIBTRACER_NOISE_CRYPTO names a
# backend. Each links `libtracer_noise` (and so links/common and core); libtracer_link_module_tests,
# at the end, labels them `noise` and builds them with `libtracer_noise_tests`, and the crypto
# legs' `noise_suites` takes them too. The shared test helpers are core's, in cpp/core/tests.

# security_noise_test proves the backend seam, its refusals and its allocation counts (#2072).
add_executable(security_noise_test security_noise_test.cpp)
target_link_libraries(security_noise_test PRIVATE libtracer_noise)
libtracer_test_warnings(security_noise_test)
add_test(NAME security_noise COMMAND security_noise_test)

# verifier_test proves the verifier-policy seam: the subject at the terminus, the refusal
# counter, the held-refused bit and revoke (RFC-0038 §6.6, §6.9, §6.10, #1994).
add_executable(noise_verifier_test verifier_test.cpp)
target_link_libraries(noise_verifier_test PRIVATE libtracer libtracer_noise)
libtracer_test_warnings(noise_verifier_test)
add_test(NAME noise_verifier COMMAND noise_verifier_test)

# ed25519_test: B::ed25519_verify under the shared acceptance policy, against RFC 8032 and every
# Wycheproof Ed25519 vector, on whichever backend this leg builds (maintainer decision 2026-12-25, #1995).
add_executable(ed25519_test ed25519_test.cpp)
target_link_libraries(ed25519_test PRIVATE libtracer_noise)
libtracer_test_warnings(ed25519_test)
add_test(NAME ed25519 COMMAND ed25519_test)

# noise_ws_test: the Noise link over a WebSocket (reference/23 §13, #2296), against the published
# ws-* vectors and §13.12's behaviours, over the loopback.
if(TARGET libtracer_ws)
    add_executable(noise_ws_test noise_ws_test.cpp)
    target_link_libraries(noise_ws_test PRIVATE libtracer_noise libtracer_ws)
    libtracer_test_warnings(noise_ws_test)
    add_test(NAME noise_ws COMMAND noise_ws_test)
    libtracer_skips_own_thread_links(noise_ws)
endif()

libtracer_link_module_tests(noise)
