# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# Downstream-consumer fixture for the install/export regression guard (core-ci
# `install-consume` job). This is NOT part of the core build — it is configured
# SEPARATELY against an installed libtracer prefix (CMAKE_PREFIX_PATH), so it
# proves the real thing a downstream does: find_package + link the imported
# target + include a public header + call a compiled symbol. If the install
# rules, package config, or exported target ever break, this fails to configure
# or link.
cmake_minimum_required(VERSION 3.16)
project(libtracer_packaging_consumer LANGUAGES CXX)

# Request the repo's own MAJOR.MINOR (the export ships SameMinorVersion
# compatibility), read from VERSION so a release bump never breaks this fixture.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../../../VERSION" _libtracer_version)
string(STRIP "${_libtracer_version}" _libtracer_version)
string(REGEX MATCH "^[0-9]+\\.[0-9]+" _libtracer_find_version "${_libtracer_version}")
find_package(libtracer ${_libtracer_find_version} REQUIRED)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE libtracer::libtracer)

# The same program against the core module alone (#3251): main.cpp needs only core, so it
# links `libtracer::core` and nothing else. This is what proves the exported name.
add_executable(core_app main.cpp)
target_link_libraries(core_app PRIVATE libtracer::core)

# The links/common module alone (#3252): the connection vertex links `libtracer::links_common`,
# which brings core with it, and nothing of the library around them.
add_executable(links_common_app links_common_main.cpp)
target_link_libraries(links_common_app PRIVATE libtracer::links_common)

add_executable(platform_app platform_main.cpp)
target_link_libraries(platform_app PRIVATE libtracer::platform)

# The http module alone (#3254): the responder serves a request handed over the raw-HTTP seam,
# linked against `libtracer::http` (and so the platform, links/common and core) and no WebSocket
# link. The program is the module's own test, cpp/links/http/tests/http_alone_test.cpp.
add_executable(http_app ${CMAKE_CURRENT_SOURCE_DIR}/../../links/http/tests/http_alone_test.cpp)
target_link_libraries(http_app PRIVATE libtracer::http)

# The udp and noise modules alone (#3254), when the package was configured with a Noise crypto
# backend (LIBTRACER_NOISE_CRYPTO): two Noise links over UDP handshake and carry a frame.
if(TARGET libtracer::noise)
    add_executable(udp_noise_app udp_noise_main.cpp)
    target_link_libraries(udp_noise_app PRIVATE libtracer::udp libtracer::noise)
endif()
