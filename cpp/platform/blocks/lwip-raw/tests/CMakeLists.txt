# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The lwip-raw block's own suite (#3353), on lwIP itself: lwIP's Unix port (#3258), which the
# linux platform builds with LIBTRACER_LINUX_LWIP. Label `lwip_raw`. cpp/core/CMakeLists.txt adds
# this directory there, after cpp/core/tests, whose functions (libtracer_test_warnings) it uses.
set(_libtracer_core_tests_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../../../core/tests")
set(_libtracer_lwip_raw_src "${CMAKE_CURRENT_SOURCE_DIR}/../src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../posix-sockets/src")

# The TCP write with the by-reference policy on, over lwIP built NO_SYS 1: loopback connections
# from one main loop, every case on lwIP's own TCP.
add_executable(lwip_raw_tcp_send_test tcp_send_test.cpp)
target_include_directories(lwip_raw_tcp_send_test PRIVATE ${_libtracer_lwip_raw_src}
                           ${_libtracer_core_tests_dir})
target_compile_definitions(lwip_raw_tcp_send_test PRIVATE LIBTRACER_SEND_BY_REF_MIN=1024)
target_link_libraries(lwip_raw_tcp_send_test PRIVATE lwip_unix_nosys libtracer_core)
libtracer_test_warnings(lwip_raw_tcp_send_test)
add_test(NAME lwip_raw_tcp_send COMMAND lwip_raw_tcp_send_test)
set_tests_properties(lwip_raw_tcp_send PROPERTIES LABELS lwip_raw TIMEOUT 120)

# The build refusal (maintainer ruling of 2026-12-25 on #3353): the policy on with lwIP's NO_SYS 0
# configuration, which copies every TCP write into one pbuf (LWIP_NETIF_TX_SINGLE_PBUF 1, as
# ESP-IDF does), must not compile. Passes only on the refusal's text.
list(TRANSFORM _libtracer_lwip_raw_src PREPEND "-I" OUTPUT_VARIABLE _libtracer_lwip_raw_flags)
add_test(NAME lwip_raw_send_by_ref_refusal
         COMMAND ${CMAKE_CXX_COMPILER} -std=c++23 -fsyntax-only ${_libtracer_lwip_raw_flags}
                 "-I$<JOIN:$<TARGET_PROPERTY:lwip_unix,INTERFACE_INCLUDE_DIRECTORIES>,;-I>"
                 -DLIBTRACER_SEND_BY_REF_MIN=1024 ${CMAKE_CURRENT_SOURCE_DIR}/send_by_ref_refusal.cpp
         COMMAND_EXPAND_LISTS)
set_tests_properties(lwip_raw_send_by_ref_refusal PROPERTIES LABELS lwip_raw
    PASS_REGULAR_EXPRESSION "LIBTRACER_SEND_BY_REF_MIN needs LWIP_NETIF_TX_SINGLE_PBUF=0")

add_custom_target(libtracer_lwip_raw_tests DEPENDS lwip_raw_tcp_send_test)

# #2599: the default TIMEOUT for every test above without its own. Keep this the last line.
libtracer_default_test_timeouts()
