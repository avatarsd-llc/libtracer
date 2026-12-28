# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The program is the core example source itself, unchanged; this directory adds only the entry.

set(LIBTRACER_LADDER_STEP "first" CACHE STRING "Which ladder program to build")
idf_component_register(
    SRCS "app_main.cpp" "${CMAKE_CURRENT_LIST_DIR}/../../../../../core/examples/${LIBTRACER_LADDER_STEP}.cpp"
    INCLUDE_DIRS "."
    REQUIRES libtracer)
target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_23)
