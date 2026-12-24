# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The ws link module (#3254): the WebSocket client and server, over the http module (the upgrade
# handshake's head and the seam for a request that is not one) and so links/common and the
# platform's `socket` and `wait` seams. cpp/core/CMakeLists.txt adds this folder when
# LIBTRACER_TRANSPORT_WS is on. With the net plane it also compiles the `ws` kind's two factory
# glue halves (#2816), its dial and its listen.
set(_sources ${LIBTRACER_SOURCES_TRANSPORT_WS})
set(_kinds "")
if(LIBTRACER_NET_PLANE)
    list(APPEND _sources ${LIBTRACER_SOURCES_BUILTIN_WS_DIAL} ${LIBTRACER_SOURCES_BUILTIN_WS_LISTEN})
    set(_kinds ws_listen ws_dial)
endif()
libtracer_link_module(ws SOURCES ${_sources} DEPENDS libtracer_http KINDS ${_kinds})
