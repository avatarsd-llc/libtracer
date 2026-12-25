# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The lwip-raw block's own suites (#2149), on the linux platform built on lwIP's Unix port with
# NO_SYS 1 (LIBTRACER_LINUX_LWIP_RAW, the lwip-raw preset): the wait contract with readiness from
# lwIP's raw callbacks and teardown, and the refusals. Each links the platform, whose socket and
# wait seams are the block over raw pcbs, and makes its socket calls through the seam's names,
# which the host build routes to the block's table. libtracer_link_module_tests, at the end,
# labels them `lwip_raw` and builds them with `libtracer_lwip_raw_tests`. The shared test
# helpers are core's, in cpp/core/tests.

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

libtracer_link_module_tests(lwip_raw)
