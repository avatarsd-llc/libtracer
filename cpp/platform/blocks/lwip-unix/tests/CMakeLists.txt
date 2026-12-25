# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# lwIP's Unix port's own suite (#3258), with the ctest label `lwip_unix`: the NO_SYS 1 build
# carries a TCP write by reference over loopback from a main loop, what a raw-pcb block's suite
# (#2149) builds on. Its NO_SYS 0 build is exercised by the lwip-sockets block's suite and the
# seam contract suite on the platform that links it. The shared test helpers are core's.

add_executable(lwip_unix_nosys_loopback_test nosys_loopback_test.cpp)
target_link_libraries(lwip_unix_nosys_loopback_test PRIVATE lwip_unix_nosys)
libtracer_test_warnings(lwip_unix_nosys_loopback_test)
add_test(NAME lwip_unix_nosys_loopback COMMAND lwip_unix_nosys_loopback_test)
set_tests_properties(lwip_unix_nosys_loopback PROPERTIES TIMEOUT 60)

libtracer_link_module_tests(lwip_unix)
