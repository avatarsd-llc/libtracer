# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# ws_fan_bench (#3353): an ESP32-C6 serves one ~1 KiB-per-frame strip over its WebSocket server
# on Wi-Fi to followers that dial in from a host (tools/ws_fan_followers.py), and prints per
# payload size what the fan-out costs: heap, the link's egress blocks, the payload bytes lwIP
# holds until ACK, lwIP's copies, and the Wi-Fi driver's output failures. See README.md.

cmake_minimum_required(VERSION 3.16)

# The in-tree libtracer component, registered as `libtracer`.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../libtracer")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ws_fan_bench)
