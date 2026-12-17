# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# delivery_bench (#3185): the per-delivery cost of a write on an ESP32-C6 at 160 MHz, read with
# the CPU cycle counter, and where those cycles go. Built for esp32c6; run on a board, it prints
# one Markdown table set on the console. See main/app_main.cpp.

cmake_minimum_required(VERSION 3.16)

# The in-tree libtracer component, registered under its basename as `libtracer`.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../libtracer")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(delivery_bench)
