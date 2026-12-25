# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The can link module (#3254): the portable CAN framing, reassembly and peer table, over
# links/common, plus the platform's `bus` seam adapter (SocketCAN on linux), which this module
# alone names. cpp/core/CMakeLists.txt adds this folder when LIBTRACER_TRANSPORT_CAN is on; it
# needs `kBusLinks = true` (transport_can.cpp refuses to compile without it).
libtracer_require_seams(LIBTRACER_TRANSPORT_CAN bus)
# The bus adapter receives on the sync seam's static thread, which libtracer_platform compiles.
libtracer_link_module(can SOURCES ${LIBTRACER_SOURCES_TRANSPORT_CAN} ${LIBTRACER_PLATFORM_BUS_SOURCES}
                      DEPENDS libtracer_links_common libtracer_platform)
