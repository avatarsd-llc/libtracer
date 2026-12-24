# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The http module (#3254): the HTTP/1.1 responder (`http_server_t`) and the raw-HTTP seam a
# WebSocket server hands a request that is not an upgrade to, over the platform's `socket` and
# `wait` seams. It stands alone: an application serves HTTP with it and no WebSocket, and the ws
# module builds on it. cpp/core/CMakeLists.txt adds this folder when LIBTRACER_TRANSPORT_HTTP is
# on.
libtracer_link_module(http SOURCES ${LIBTRACER_SOURCES_TRANSPORT_HTTP} DEPENDS libtracer_platform)
