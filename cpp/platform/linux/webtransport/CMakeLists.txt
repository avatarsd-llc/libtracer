# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The webtransport module (#3257, docs/adr/0043 Phase B): the WebTransport-over-HTTP/3 endpoint
# (<libtracer/webtransport/...>) with its module-private minimal H3/QPACK layer (src/wt_h3.hpp,
# never installed). A module of the linux platform, built on the quic module: it takes quic's TLS
# profiles and its msquic-mechanical base (quic's src/msquic_endpoint.hpp, privately), so
# cpp/core/CMakeLists.txt adds it with quic when LIBTRACER_WITH_QUIC is on. Its source is named
# here, not in the one core source list: no chip build ever compiles it.
add_library(libtracer_webtransport STATIC src/transport_webtransport.cpp)
add_library(libtracer::webtransport ALIAS libtracer_webtransport)
target_include_directories(libtracer_webtransport PUBLIC include)
target_include_directories(libtracer_webtransport PRIVATE ../quic/src)
target_link_libraries(libtracer_webtransport PUBLIC libtracer_quic)
set_target_properties(libtracer_webtransport PROPERTIES OUTPUT_NAME tracer_webtransport
                                                        EXPORT_NAME webtransport)
if(MSVC)
    target_compile_options(libtracer_webtransport PRIVATE /W4 /we4062)
else()
    target_compile_options(libtracer_webtransport PRIVATE -Wall -Wextra -Werror=switch)
endif()
