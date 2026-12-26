# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# lwIP's Unix port's own suite (#3258), with the ctest label `lwip_unix`: the NO_SYS 1 build
# carries a TCP write by reference over loopback from a main loop, what a raw-pcb block's suite
# (#2149) builds on; and the NO_SYS 0 build's PSH on a write's last segment. Its NO_SYS 0 build is
# exercised by the lwip-sockets block's suite and the seam contract suite on the platform that
# links it. The shared test helpers are core's.

add_executable(lwip_unix_nosys_loopback_test nosys_loopback_test.cpp)
target_link_libraries(lwip_unix_nosys_loopback_test PRIVATE lwip_unix_nosys)
libtracer_test_warnings(lwip_unix_nosys_loopback_test)
add_test(NAME lwip_unix_nosys_loopback COMMAND lwip_unix_nosys_loopback_test)
set_tests_properties(lwip_unix_nosys_loopback PROPERTIES TIMEOUT 60)

# PSH on the segment that carries a write's last byte, on the NO_SYS 0 build's sockets (ruling
# of 2026-12-25 on #3363). `single`, one send, asserts PSH. `gathered`, one sendmsg of two
# entries with MSG_DONTWAIT, asserts NO PSH: lwip_netconn_do_writemore (src/api/api_msg.c:1791
# at the pin) ORs TCP_WRITE_FLAG_MORE into its local apiflags and never clears it, so the last
# entry goes out with MORE. Upstream master (af676ca4) still does. When the fix reaches the pin,
# the gathered case fails, and its expectation flips to PSH.
add_executable(lwip_unix_psh_test psh_test.cpp)
target_link_libraries(lwip_unix_psh_test PRIVATE lwip_unix_dispatch)
target_link_options(lwip_unix_psh_test PRIVATE "-Wl,--wrap=netif_loop_output")
libtracer_test_warnings(lwip_unix_psh_test)
add_test(NAME lwip_unix_psh_single COMMAND lwip_unix_psh_test single)
add_test(NAME lwip_unix_psh_gathered COMMAND lwip_unix_psh_test gathered)
set_tests_properties(lwip_unix_psh_single lwip_unix_psh_gathered PROPERTIES TIMEOUT 60)

libtracer_link_module_tests(lwip_unix)
