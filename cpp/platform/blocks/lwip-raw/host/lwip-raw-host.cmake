# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The lwip-raw block on a Linux host (#2149): lwIP's Unix port built NO_SYS 1 (lwip-unix.cmake's
# `lwip_unix_nosys`, included first), the stack the linux platform links when
# LIBTRACER_LINUX_LWIP_RAW is on. A bare-metal platform names the BSD calls itself and needs none
# of what follows.
#
# The descriptor dispatch (lwip_raw_dispatch.cpp), with the linker's --wrap for each call it
# routes, is a target of its own that only an executable meant to run on the block links
# (libtracer_lwip_raw_executable), as lwip-unix.cmake does for NO_SYS 0, so another executable's
# own --wrap of a socket call meets no second definition. The build tree serves the block's
# suites: another executable's BSD calls stay the C library's, but its stream writes
# (socket_send) and its waits are still the block's, which answer only table descriptors. The dispatch calls the block's table in libtracer_platform, which it links, and is
# taken from its archive on the linker's first look at it.
add_library(lwip_raw_dispatch STATIC "${CMAKE_CURRENT_LIST_DIR}/lwip_raw_dispatch.cpp")
target_include_directories(lwip_raw_dispatch PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../src")
target_link_libraries(lwip_raw_dispatch PUBLIC libtracer_platform)
set(_lwip_raw_wrapped socket bind listen accept connect shutdown close dup2 recv __recv_chk
    recvfrom __recvfrom_chk recvmsg send sendto sendmsg getsockopt setsockopt getsockname
    getpeername fcntl fcntl64)
list(TRANSFORM _lwip_raw_wrapped PREPEND "LINKER:--wrap=")
target_link_options(lwip_raw_dispatch INTERFACE ${_lwip_raw_wrapped}
                    "LINKER:--undefined=__wrap_socket")
unset(_lwip_raw_wrapped)

# libtracer_lwip_raw_executable(<target>...): route each executable's IPv4 sockets to the block.
function(libtracer_lwip_raw_executable)
    foreach(_target IN LISTS ARGN)
        target_link_libraries(${_target} PRIVATE lwip_raw_dispatch)
    endforeach()
endfunction()
