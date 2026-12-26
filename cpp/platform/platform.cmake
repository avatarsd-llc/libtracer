# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The platform selection (#3253): one setting, LIBTRACER_PLATFORM, picks the folder under
# cpp/platform/ whose platform.cmake composes the build's seams from cpp/platform/blocks/:
# `linux` (core's CMake build) or `esp-idf` (built through ESP-IDF, whose component
# cpp/platform/esp-idf/libtracer selects it, #3256).
#
# The seam contract: every platform provides the same seams, by the same header names under
# `libtracer/platform/`, all in the `tr::` namespace:
#
#   sync       blocking primitives, yield, nap, single-thread probe, reclamation fence, the
#              static thread a link runs on (header; the platform compiles the thread)
#   thread_id  the running context's identity (header)
#   socket     the BSD socket calls and types (header)
#   wait       the socket wait module (header; the platform compiles its adapter)
#   bus        a CAN bus driver (optional; the platform compiles its adapter)
#   crypto     a Noise crypto backend (optional; header, picked by LIBTRACER_NOISE_CRYPTO)
#
# There is no clock seam: libtracer reads no clock. Core and the link modules include only
# these header names, never a platform or thread header (tools/check_public_std.py). A
# platform's platform.cmake sets:
#
#   LIBTRACER_PLATFORM_SEAMS         the seams it provides;
#   LIBTRACER_PLATFORM_INCLUDE_DIRS  the block include folders that answer its header seams;
#   LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS  the block folders of its private declarations, which
#                                    the targets compiling the links take privately;
#   LIBTRACER_PLATFORM_THREAD_SOURCES, LIBTRACER_PLATFORM_WAIT_SOURCES,
#   LIBTRACER_PLATFORM_SOCKET_SOURCES, LIBTRACER_PLATFORM_BUS_SOURCES
#                                    the adapter sources of the sync (its static thread), wait,
#                                    socket and bus seams;
#   LIBTRACER_PLATFORM_LINK_LIBRARIES  the targets its adapters link (lwIP's Unix port, for
#                                    linux with LIBTRACER_LINUX_LWIP), in the build tree only;
#   LIBTRACER_PLATFORM_CRYPTO_DIR_<backend>  each crypto backend's include folder.
#
# A module that needs a seam the platform does not provide asks libtracer_require_seams, which
# fails the configure naming the seam, so a missing seam is never a link error.

# libtracer_require_seams(<what> <seam>...): fail the configure when the platform lacks one of
# the seams <what> (an option or module name) needs.
function(libtracer_require_seams what)
    foreach(_seam IN LISTS ARGN)
        if(NOT _seam IN_LIST LIBTRACER_PLATFORM_SEAMS)
            list(JOIN LIBTRACER_PLATFORM_SEAMS ", " _provided)
            message(FATAL_ERROR "libtracer: ${what} needs the `${_seam}` seam, which platform "
                                "'${LIBTRACER_PLATFORM}' does not provide (it provides: "
                                "${_provided}).")
        endif()
    endforeach()
endfunction()

# A script-mode caller (the seam contract suite's refusal check) takes the function alone.
if(NOT CMAKE_SCRIPT_MODE_FILE)
    set(LIBTRACER_PLATFORM "linux" CACHE STRING "The platform libtracer is built for (linux, esp-idf)")
    set_property(CACHE LIBTRACER_PLATFORM PROPERTY STRINGS linux esp-idf)
    get_filename_component(LIBTRACER_PLATFORM_ROOT "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
    set(LIBTRACER_BLOCKS_DIR "${LIBTRACER_PLATFORM_ROOT}/blocks")
    if(NOT EXISTS "${LIBTRACER_PLATFORM_ROOT}/${LIBTRACER_PLATFORM}/platform.cmake")
        message(FATAL_ERROR "libtracer: LIBTRACER_PLATFORM='${LIBTRACER_PLATFORM}' names no "
                            "platform (expected one of: linux, esp-idf).")
    endif()
    include("${LIBTRACER_PLATFORM_ROOT}/${LIBTRACER_PLATFORM}/platform.cmake")
endif()
