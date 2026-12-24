# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The configure-time module refusal (#3257), run by ctest in script mode (`cmake -P`): an option
# that selects a platform-only module (quic, webtransport, ros2, cuda: the linux platform's) must
# fail the configure on a platform that does not carry it, naming the module. It drives the real
# check, libtracer_require_modules from cpp/platform/platform.cmake, for a microcontroller platform
# that carries none of them: a selection of no module passes, and the quic module is refused by
# name. The test passes on the refusal's text (PASS_REGULAR_EXPRESSION), so failing for any other
# reason does not count.
#
# Required -D argument: LT_PLATFORM_CMAKE (cpp/platform/platform.cmake).

cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED LT_PLATFORM_CMAKE)
    message(FATAL_ERROR "module_refusal.cmake: -DLT_PLATFORM_CMAKE=... is required")
endif()
include("${LT_PLATFORM_CMAKE}")
set(LIBTRACER_PLATFORM "mcu")
set_property(GLOBAL PROPERTY LIBTRACER_PLATFORM_MODULES "")
libtracer_require_modules(LIBTRACER_WITH_NOTHING)
message(STATUS "module_refusal: a selection of no platform-only module passes")
libtracer_require_modules(LIBTRACER_WITH_QUIC quic webtransport)
message(FATAL_ERROR "module_refusal: the quic module was NOT refused on a platform without it")
