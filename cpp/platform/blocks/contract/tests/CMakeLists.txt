# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The seam contract suite (#3253): what core and the links rely on from the platform's seams
# (sync, thread_id, random, socket, wait), checked on the platform LIBTRACER_PLATFORM selects. Each test
# links core and the platform's own adapters (`libtracer_platform`), never a link, and carries
# the ctest label `seam_contract`, so `cmake --build <dir> --target libtracer_seam_contract_tests`
# builds the platform, core and these alone and `ctest -L seam_contract` runs them. A platform
# is done when they pass on it. The shared test helpers (test_support.hpp) are core's, in
# cpp/core/tests, whose functions (libtracer_test_warnings) this directory uses.
set(_libtracer_core_tests_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../../../core/tests")

function(libtracer_seam_contract_test name)
    add_executable(${name}_test ${name}_test.cpp)
    target_link_libraries(${name}_test PRIVATE libtracer_platform)
    target_include_directories(${name}_test PRIVATE ${_libtracer_core_tests_dir})
    libtracer_test_warnings(${name}_test)
    add_test(NAME ${name} COMMAND ${name}_test)
    # `threads`: both suites run the platform's primitives from threads of their own, which the
    # sync=inline leg, whose locks are no-ops, deselects (#3261).
    set_tests_properties(${name} PROPERTIES LABELS "seam_contract;threads")
endfunction()

# sync, random, socket and wait: the primitives, the execution helpers, the generator, a datagram round trip and the
# wait module over the platform's adapter.
libtracer_seam_contract_test(seam_contract)
# thread_id (#1532): an identity distinguishes contexts and is never the unowned sentinel.
libtracer_seam_contract_test(thread_id)

# The configure-time refusal: a link whose seam the platform lacks fails naming the seam, here
# the CAN link on a platform without `bus`. Script mode, so it builds nothing.
add_test(NAME seam_refusal COMMAND ${CMAKE_COMMAND}
         -DLT_PLATFORM_CMAKE=${CMAKE_CURRENT_SOURCE_DIR}/../../../platform.cmake
         -P ${CMAKE_CURRENT_SOURCE_DIR}/seam_refusal.cmake)
set_tests_properties(seam_refusal PROPERTIES LABELS seam_contract
    PASS_REGULAR_EXPRESSION "LIBTRACER_TRANSPORT_CAN needs the `bus` seam")

# The same for a platform-only module (#3257): an option that selects one fails on a platform that
# does not carry it, naming the module, here the quic module on a microcontroller platform.
add_test(NAME module_refusal COMMAND ${CMAKE_COMMAND}
         -DLT_PLATFORM_CMAKE=${CMAKE_CURRENT_SOURCE_DIR}/../../../platform.cmake
         -P ${CMAKE_CURRENT_SOURCE_DIR}/module_refusal.cmake)
set_tests_properties(module_refusal PROPERTIES LABELS seam_contract
    PASS_REGULAR_EXPRESSION "LIBTRACER_WITH_QUIC selects the `quic` module")

add_custom_target(libtracer_seam_contract_tests DEPENDS seam_contract_test thread_id_test)

# #2599: the default TIMEOUT for every test above without its own. Keep this the last line.
libtracer_default_test_timeouts()
