# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The configure-time seam refusal (#3253), run by ctest in script mode (`cmake -P`): a link whose
# seam the platform lacks must fail the configure with a message naming the seam, never build on
# into a link error. It drives the real check, libtracer_require_seams from
# cpp/platform/platform.cmake, for a platform that provides every seam but `bus`: a socket link
# passes, and the CAN link is refused by name. The test passes on the refusal's text
# (PASS_REGULAR_EXPRESSION), so failing for any other reason does not count.
#
# Required -D argument: LT_PLATFORM_CMAKE (cpp/platform/platform.cmake).

cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED LT_PLATFORM_CMAKE)
    message(FATAL_ERROR "seam_refusal.cmake: -DLT_PLATFORM_CMAKE=... is required")
endif()
include("${LT_PLATFORM_CMAKE}")
set(LIBTRACER_PLATFORM "busless")
set(LIBTRACER_PLATFORM_SEAMS sync thread_id socket wait crypto)
libtracer_require_seams(LIBTRACER_TRANSPORT_TCP socket wait)
message(STATUS "seam_refusal: a link whose seams the platform provides passes")
libtracer_require_seams(LIBTRACER_TRANSPORT_CAN bus)
message(FATAL_ERROR "seam_refusal: the CAN link was NOT refused on a platform without `bus`")
