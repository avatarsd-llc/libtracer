# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The tcp link module (#3254): the length-prefixed stream link, its dialer and its server, over
# links/common and the platform's `socket` and `wait` seams (whose adapters `libtracer_platform`
# compiles). cpp/core/CMakeLists.txt adds this folder when LIBTRACER_TRANSPORT_TCP is on. With
# the net plane it also compiles the `tcp` kind's factory glue.
set(_sources ${LIBTRACER_SOURCES_TRANSPORT_TCP})
set(_kinds "")
if(LIBTRACER_NET_PLANE)
    list(APPEND _sources ${LIBTRACER_SOURCES_BUILTIN_TCP})
    set(_kinds tcp)
endif()
libtracer_link_module(tcp SOURCES ${_sources} DEPENDS libtracer_platform KINDS ${_kinds})
