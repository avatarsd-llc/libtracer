# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The quic module (#3257, docs/adr/0043 Phase A): a link over one msquic connection and one
# bidirectional stream, its dialer and its listener, and the app-owned TLS profiles
# (<libtracer/quic/...>). A module of the linux platform: cpp/core/CMakeLists.txt adds this
# folder when LIBTRACER_WITH_QUIC is on and the platform carries it. A host that talks QUIC links
# `libtracer_quic` and registers quic_transport_factory() through register_transport_type; nothing
# in libtracer names msquic. Its source is named here, not in the one core source list: no chip
# build ever compiles it. The msquic-mechanical base the webtransport module shares
# (src/msquic_endpoint.hpp) is never installed.
#
# Lookup is find-first: the msquic CMake package config if installed, else a plain header and
# library search (point CMAKE_PREFIX_PATH at an msquic install prefix).
find_package(msquic CONFIG QUIET)
if(NOT TARGET msquic)
    find_library(MSQUIC_LIBRARY NAMES msquic)
    if(NOT MSQUIC_LIBRARY)
        message(FATAL_ERROR "LIBTRACER_WITH_QUIC=ON but msquic was not found. "
            "Install msquic (https://github.com/microsoft/msquic) and/or set "
            "CMAKE_PREFIX_PATH to its install prefix.")
    endif()
    add_library(msquic SHARED IMPORTED)
    set_target_properties(msquic PROPERTIES IMPORTED_LOCATION "${MSQUIC_LIBRARY}")
endif()
# msquic's exported target (as of v2.4) carries no include-dir usage requirement: locate msquic.h
# ourselves and attach it (PUBLIC: the module's tests include msquic.h for their raw clients).
find_path(MSQUIC_INCLUDE_DIR msquic.h)
if(NOT MSQUIC_INCLUDE_DIR)
    message(FATAL_ERROR "msquic.h not found — set CMAKE_PREFIX_PATH to the msquic install prefix.")
endif()

add_library(libtracer_quic STATIC src/transport_quic.cpp)
add_library(libtracer::quic ALIAS libtracer_quic)
target_include_directories(libtracer_quic PUBLIC include "${MSQUIC_INCLUDE_DIR}")
target_link_libraries(libtracer_quic PUBLIC libtracer_platform msquic)
set_target_properties(libtracer_quic PROPERTIES OUTPUT_NAME tracer_quic EXPORT_NAME quic)
if(MSVC)
    target_compile_options(libtracer_quic PRIVATE /W4 /we4062)
else()
    target_compile_options(libtracer_quic PRIVATE -Wall -Wextra -Werror=switch)
endif()
