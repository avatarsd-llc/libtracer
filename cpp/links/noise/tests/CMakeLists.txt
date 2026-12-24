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

libtracer_link_module_tests(noise)
