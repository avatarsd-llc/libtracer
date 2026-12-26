# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The lwip-sockets block's own suites (#3258), on the linux platform built on lwIP's Unix port
# (LIBTRACER_LINUX_LWIP): the wait adapter's doorbell and its refusal at attach (#2148, #2147),
# and the chip's socket write on lwIP's own sendmsg, from the tcp, udp and ws links (#3127). Each
# links the library around the modules, whose platform is the block over lwIP;
# libtracer_link_module_tests, at the end, labels them `lwip_sockets` and builds them with
# `libtracer_lwip_sockets_tests`. The shared test helpers are core's, in cpp/core/tests.

# The doorbell: one give per inbound burst, and none for a change made on the driving thread.
# xSemaphoreGive is wrapped to count the gives.
add_executable(wait_lwip_doorbell_test wait_lwip_doorbell_test.cpp)
target_link_libraries(wait_lwip_doorbell_test PRIVATE libtracer)
target_link_options(wait_lwip_doorbell_test PRIVATE "-Wl,--wrap=xSemaphoreGive")
libtracer_test_warnings(wait_lwip_doorbell_test)
add_test(NAME wait_lwip_doorbell COMMAND wait_lwip_doorbell_test)
set_tests_properties(wait_lwip_doorbell PROPERTIES TIMEOUT 60)

# The one refusal at attach: a descriptor outside lwIP's socket array; nobody is evicted.
add_executable(wait_lwip_refusal_test wait_lwip_refusal_test.cpp)
target_link_libraries(wait_lwip_refusal_test PRIVATE libtracer)
libtracer_test_warnings(wait_lwip_refusal_test)
add_test(NAME wait_lwip_refusal COMMAND wait_lwip_refusal_test)
set_tests_properties(wait_lwip_refusal PROPERTIES TIMEOUT 60)

# The chip's socket write: lwIP's two sendmsg rules, then gathered tcp, udp and WebSocket frames.
add_executable(lwip_socket_write_test lwip_socket_write_test.cpp)
target_link_libraries(lwip_socket_write_test PRIVATE libtracer)
libtracer_test_warnings(lwip_socket_write_test)
add_test(NAME lwip_socket_write COMMAND lwip_socket_write_test)
set_tests_properties(lwip_socket_write PROPERTIES TIMEOUT 60)

# All three run on lwIP's sockets.
libtracer_lwip_unix_executable(wait_lwip_doorbell_test wait_lwip_refusal_test lwip_socket_write_test)

libtracer_link_module_tests(lwip_sockets)
