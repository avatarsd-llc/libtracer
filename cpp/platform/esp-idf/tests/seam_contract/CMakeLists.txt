# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The seam contract suite (cpp/platform/blocks/contract/tests) on the esp-idf platform (#3256):
# the same two suites the linux platform runs under ctest, compiled against the libtracer
# component. esp-idf.yml builds it for the chip targets and builds and runs it on the `linux`
# target, where the process exits with the suites' verdict.

cmake_minimum_required(VERSION 3.16)

# The in-tree libtracer component (cpp/platform/esp-idf/libtracer/), registered under its basename.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../libtracer")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(seam_contract)
