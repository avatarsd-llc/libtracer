# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The ESP-IDF entry of the ladder programs (#3419): see docs/examples/first.md. One project for
# every step; pick the program with `-D LIBTRACER_LADDER_STEP=<name>` (first, ladder_pubsub,
# ladder_handler, ladder_memory), each in its own build directory (`-B build/<name>`).

cmake_minimum_required(VERSION 3.16)

# The in-tree libtracer component, registered as `libtracer` (main/ REQUIRES it).
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../libtracer")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ladder)
