# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The lwip-raw block on a Linux host (#2149): lwIP's Unix port built NO_SYS 1 (lwip-unix.cmake's
# `lwip_unix_nosys`, included first), with the process's IPv4 socket calls routed to the block's
# descriptor table by the linker's --wrap (lwip_raw_dispatch.cpp), so the links and the stream
# endpoint run on raw pcbs unchanged. Included by the linux platform when LIBTRACER_LINUX_LWIP_RAW
# is on; a bare-metal platform names the calls itself and needs none of this.
#
#   lwip_raw_host                    INTERFACE: lwIP NO_SYS 1 and the --wrap for each call the
#                                    dispatch routes; the linux platform links it under
#                                    libtracer_platform.
#   LIBTRACER_LWIP_RAW_HOST_SOURCES  the dispatch, which the linux platform compiles into
#                                    libtracer_platform with the block's wait sources.
# The dispatch compiles into libtracer_platform, beside the table it calls.
set(LIBTRACER_LWIP_RAW_HOST_SOURCES "${CMAKE_CURRENT_LIST_DIR}/lwip_raw_dispatch.cpp")
add_library(lwip_raw_host INTERFACE)
target_link_libraries(lwip_raw_host INTERFACE lwip_unix_nosys)
set(_lwip_raw_wrapped socket bind listen accept connect shutdown close dup2 recv __recv_chk
    recvfrom __recvfrom_chk recvmsg send sendto sendmsg getsockopt setsockopt getsockname
    getpeername fcntl fcntl64)
list(TRANSFORM _lwip_raw_wrapped PREPEND "LINKER:--wrap=")
# The dispatch is taken from its archive on the linker's first look at it, wherever the objects
# that call into it stand on the link line.
target_link_options(lwip_raw_host INTERFACE ${_lwip_raw_wrapped} "LINKER:--undefined=__wrap_socket")
unset(_lwip_raw_wrapped)
