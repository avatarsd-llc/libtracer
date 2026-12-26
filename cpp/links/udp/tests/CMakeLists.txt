# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The udp link module's own tests (#3254). Each links `libtracer_udp` (and so the platform,
# links/common and core) and not the library around the modules; libtracer_link_module_tests, at
# the end, labels them `udp` and builds them with `libtracer_udp_tests`. The udp link's suites
# that drive it through the graph or beside other links stay in cpp/core/tests.

# The module alone: a datagram from a dialling link reaches a listening one over loopback.
add_executable(udp_alone_test udp_alone_test.cpp)
target_link_libraries(udp_alone_test PRIVATE libtracer_udp)
libtracer_test_warnings(udp_alone_test)
add_test(NAME udp_alone COMMAND udp_alone_test)
libtracer_skips_own_thread_links(udp_alone)

libtracer_link_module_tests(udp)
