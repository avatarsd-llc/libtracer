# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The lwip-raw block's own tests (#3353), on the host and against no lwIP: its TCP write runs
# over a fake raw TCP API (fake_lwip/), so ACK-order release, the per-session cap and both
# teardowns are checked before the block's wait side (#2149) and the lwIP Unix port job (#3258)
# exist. Label `lwip_raw`. cpp/core/CMakeLists.txt adds this directory after cpp/core/tests,
# whose functions (libtracer_test_warnings) it uses.
set(_libtracer_core_tests_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../../../core/tests")
set(_libtracer_lwip_raw_includes
    "${CMAKE_CURRENT_SOURCE_DIR}/fake_lwip"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../posix-sockets/src")

# The TCP write with the by-reference policy on and lwIP configured for it.
add_executable(lwip_raw_tcp_send_test tcp_send_test.cpp)
target_include_directories(lwip_raw_tcp_send_test PRIVATE ${_libtracer_lwip_raw_includes}
                           ${_libtracer_core_tests_dir})
target_compile_definitions(lwip_raw_tcp_send_test PRIVATE LIBTRACER_SEND_BY_REF_MIN=1024)
target_link_libraries(lwip_raw_tcp_send_test PRIVATE libtracer_core)
libtracer_test_warnings(lwip_raw_tcp_send_test)
add_test(NAME lwip_raw_tcp_send COMMAND lwip_raw_tcp_send_test)
set_tests_properties(lwip_raw_tcp_send PROPERTIES LABELS lwip_raw)

# The build refusal (maintainer ruling of 2026-12-25 on #3353): the policy on while lwIP's
# options force every write to copy must not compile. Passes only on the refusal's text.
list(TRANSFORM _libtracer_lwip_raw_includes PREPEND "-I" OUTPUT_VARIABLE _libtracer_lwip_raw_flags)
add_test(NAME lwip_raw_send_by_ref_refusal
         COMMAND ${CMAKE_CXX_COMPILER} -std=c++23 -fsyntax-only ${_libtracer_lwip_raw_flags}
                 -DLIBTRACER_SEND_BY_REF_MIN=1024 -DLWIP_NETIF_TX_SINGLE_PBUF=1
                 ${CMAKE_CURRENT_SOURCE_DIR}/send_by_ref_refusal.cpp)
set_tests_properties(lwip_raw_send_by_ref_refusal PROPERTIES LABELS lwip_raw
    PASS_REGULAR_EXPRESSION "LIBTRACER_SEND_BY_REF_MIN needs LWIP_NETIF_TX_SINGLE_PBUF=0")

# The same write on lwIP itself, where the build has lwIP's Unix port built NO_SYS 1 (#3258):
# two loopback connections share a 4 KiB and a 16 KiB frame, written by reference in pieces from
# the sent callback.
if(TARGET lwip_unix_nosys)
    add_executable(lwip_raw_tcp_send_unix_test tcp_send_unix_test.cpp)
    target_include_directories(lwip_raw_tcp_send_unix_test PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../src" "${CMAKE_CURRENT_SOURCE_DIR}/../../posix-sockets/src"
        ${_libtracer_core_tests_dir})
    target_compile_definitions(lwip_raw_tcp_send_unix_test PRIVATE LIBTRACER_SEND_BY_REF_MIN=1024)
    target_link_libraries(lwip_raw_tcp_send_unix_test PRIVATE lwip_unix_nosys libtracer_core)
    libtracer_test_warnings(lwip_raw_tcp_send_unix_test)
    add_test(NAME lwip_raw_tcp_send_unix COMMAND lwip_raw_tcp_send_unix_test)
    set_tests_properties(lwip_raw_tcp_send_unix PROPERTIES LABELS lwip_raw TIMEOUT 60)
endif()

# The block's suites over the platform (#2149), on the linux platform built on lwIP's Unix port with
# NO_SYS 1 (LIBTRACER_LINUX_LWIP_RAW, the lwip-raw preset): the wait contract with readiness from
# lwIP's raw callbacks and teardown, and the refusals. Each links the platform, whose socket and
# wait seams are the block over raw pcbs, and makes its socket calls through the seam's names,
# which the host build routes to the block's table.
if(LIBTRACER_LINUX_LWIP_RAW)
    foreach(_lwip_raw_suite wait refusal)
        add_executable(lwip_raw_${_lwip_raw_suite}_test lwip_raw_${_lwip_raw_suite}_test.cpp)
        target_link_libraries(lwip_raw_${_lwip_raw_suite}_test PRIVATE libtracer_platform)
        target_include_directories(lwip_raw_${_lwip_raw_suite}_test PRIVATE
                                   "${CMAKE_CURRENT_SOURCE_DIR}/../src")
        libtracer_test_warnings(lwip_raw_${_lwip_raw_suite}_test)
        add_test(NAME lwip_raw_${_lwip_raw_suite} COMMAND lwip_raw_${_lwip_raw_suite}_test)
        set_tests_properties(lwip_raw_${_lwip_raw_suite} PROPERTIES TIMEOUT 60)
    endforeach()
    unset(_lwip_raw_suite)
endif()

# Every executable here takes core's shared test helpers, every test carries the label `lwip_raw`
# and joins `libtracer_lwip_raw_tests`, with the default TIMEOUT (#2599). Keep this the last line.
libtracer_link_module_tests(lwip_raw)
