# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The can link module (#3254): the portable CAN framing, reassembly and peer table, over
# links/common, plus the platform's `bus` seam adapter (SocketCAN on linux), which this module
# alone names. cpp/core/CMakeLists.txt adds this folder when LIBTRACER_TRANSPORT_CAN is on; it
# needs `kBusLinks = true` (transport_can.cpp refuses to compile without it). The SocketCAN link
# waits on the platform's `wait` seam, the node's wait module (#3384), or receives on the sync
# seam's static thread; libtracer_platform compiles both.
libtracer_require_seams(LIBTRACER_TRANSPORT_CAN bus wait)
libtracer_link_module(can SOURCES ${LIBTRACER_SOURCES_TRANSPORT_CAN} ${LIBTRACER_PLATFORM_BUS_SOURCES}
                      DEPENDS libtracer_platform)
