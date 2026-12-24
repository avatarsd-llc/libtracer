# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The udp link module (#3254): the datagram link over links/common and the platform's `socket`
# and `wait` seams (whose adapters `libtracer_platform` compiles). cpp/core/CMakeLists.txt adds
# this folder when LIBTRACER_TRANSPORT_UDP is on. With the net plane it also compiles the `udp`
# kind's factory glue.
set(_sources ${LIBTRACER_SOURCES_TRANSPORT_UDP})
set(_kinds "")
if(LIBTRACER_NET_PLANE)
    list(APPEND _sources ${LIBTRACER_SOURCES_BUILTIN_UDP})
    set(_kinds udp)
endif()
libtracer_link_module(udp SOURCES ${_sources} DEPENDS libtracer_platform KINDS ${_kinds})
