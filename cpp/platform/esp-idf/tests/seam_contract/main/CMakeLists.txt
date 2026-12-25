# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The suites' own sources, unchanged: each one's `main` is renamed for this TU only, and
# app_main.cpp runs both. test_support.hpp is core's shared test runner.
# The socket suite's BSD calls resolve into lwIP on a chip; the `linux` target's C library has
# them. IDF_TARGET, unlike CONFIG_*, is defined in the early requirement-expansion pass too.
set(_contract "${CMAKE_CURRENT_LIST_DIR}/../../../../blocks/contract/tests")
set(_requires libtracer)
if(NOT IDF_TARGET STREQUAL "linux")
    list(APPEND _requires lwip)
endif()
idf_component_register(
    SRCS "app_main.cpp" "${_contract}/seam_contract_test.cpp" "${_contract}/thread_id_test.cpp"
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../../../core/tests"
    REQUIRES ${_requires}
)
set_source_files_properties("${_contract}/seam_contract_test.cpp"
                            PROPERTIES COMPILE_DEFINITIONS "main=seam_contract_main")
set_source_files_properties("${_contract}/thread_id_test.cpp"
                            PROPERTIES COMPILE_DEFINITIONS "main=thread_id_main")
target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_23)
