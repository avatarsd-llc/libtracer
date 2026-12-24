# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# client_burst: UDP, TCP and WebSocket client links on the application's wait module, each fed
# bursts by a host peer (cpp/bench/burst_peer.py), counting the driving task's wakes per inbound
# burst (#2148).

cmake_minimum_required(VERSION 3.16)

# The in-tree libtracer component, registered as `libtracer` (main/ REQUIRES it).
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../libtracer")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(client_burst)
