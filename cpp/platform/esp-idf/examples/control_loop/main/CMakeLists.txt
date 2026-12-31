# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The loop is the core example's own header, unchanged; this directory adds only the tasks.

idf_component_register(
    SRCS "app_main.cpp"
    INCLUDE_DIRS "." "${CMAKE_CURRENT_LIST_DIR}/../../../../../core/examples"
    REQUIRES libtracer)
target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_23)
