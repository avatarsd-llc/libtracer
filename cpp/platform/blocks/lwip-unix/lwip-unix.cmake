# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# lwIP's Unix port on a Linux host (#3258): the lwIP blocks run against the stack a chip runs,
# in CI, with no board. Included by the linux platform when LIBTRACER_LINUX_LWIP is on.
#
# The source is the lwIP ESP-IDF v6.0.3 builds: its `components/lwip/lwip` submodule, Espressif's
# lwIP 2.2.0 tree at the commit below, which carries the Unix port (contrib/ports/unix). It is
# fetched at configure time from that commit's archive, checked against its SHA-256, and never
# copied into this repository. A change of ESP-IDF's pin moves both lines together.
#
# Two configurations of it, each a static library of lwIP's core and the port's sys_arch.c:
#
#   lwip_unix        NO_SYS 0, as ESP-IDF runs lwIP: the tcpip thread, the core lock taken by
#                    the calling thread, the socket layer on the host's socket types
#                    (sys/lwipopts.h). With the FreeRTOS semaphore the wait adapter names
#                    (include/freertos, src/freertos_semaphore.c). The linux platform links it
#                    under libtracer_platform. The descriptor dispatch that routes a process's
#                    IPv4 socket calls to it (src/socket_dispatch.c, lwip_unix_dispatch, with a
#                    --wrap for each call it routes) goes only into the executables that run on
#                    lwIP (libtracer_lwip_unix_executable).
#   lwip_unix_nosys  NO_SYS 1, as a bare-metal target runs lwIP: the raw API on the
#                    application's main loop, no thread, no lock, lwIP's own static pools
#                    (nosys/lwipopts.h). Built when something links it: a raw-pcb block's suite
#                    (#2149), and this block's own loopback test.
include(FetchContent)
enable_language(C)

# ESP-IDF v6.0.3 (and its release/v6.0 branch), the line the chip builds use:
# components/lwip/lwip -> espressif/esp-lwip at this commit (lwIP 2.2.0).
set(LIBTRACER_LWIP_UNIX_COMMIT c6f2f878e7b0f86033214b85547d579be43351e3)
set(LIBTRACER_LWIP_UNIX_SHA256 a7db02542a98b796d251645beb3c739289b543edf32468db3d0618b10f0a84f3)
FetchContent_Declare(libtracer_lwip_unix_src
    URL "https://github.com/espressif/esp-lwip/archive/${LIBTRACER_LWIP_UNIX_COMMIT}.tar.gz"
    URL_HASH "SHA256=${LIBTRACER_LWIP_UNIX_SHA256}"
    # lwIP's own top-level CMakeLists.txt builds its example application: none is added.
    SOURCE_SUBDIR "no-cmake-project")
FetchContent_MakeAvailable(libtracer_lwip_unix_src)
set(_lwip "${libtracer_lwip_unix_src_SOURCE_DIR}")

file(GLOB _lwip_core "${_lwip}/src/core/*.c" "${_lwip}/src/core/ipv4/*.c")
file(GLOB _lwip_api "${_lwip}/src/api/*.c")
set(_lwip_port "${_lwip}/contrib/ports/unix/port/sys_arch.c")
set(_lwip_includes "${_lwip}/src/include" "${_lwip}/contrib/ports/unix/port/include")

# NO_SYS 0: the stack, its socket layer on the host's socket types and the FreeRTOS semaphore.
add_library(lwip_unix STATIC ${_lwip_core} ${_lwip_api} ${_lwip_port}
    "${CMAKE_CURRENT_LIST_DIR}/src/freertos_semaphore.c")
target_include_directories(lwip_unix SYSTEM PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/sys"
    "${CMAKE_CURRENT_LIST_DIR}/include"
    ${_lwip_includes}
    "${_lwip}/contrib/ports/unix/posixlib/include")
find_package(Threads REQUIRED)
target_link_libraries(lwip_unix PUBLIC Threads::Threads)
set(_lwip_wrapped socket bind listen accept connect shutdown close dup2 recv __recv_chk recvfrom
    __recvfrom_chk recvmsg send sendto sendmsg getsockopt setsockopt getsockname getpeername
    fcntl fcntl64 read __read_chk write poll __poll_chk)
list(TRANSFORM _lwip_wrapped PREPEND "LINKER:--wrap=")
# The descriptor dispatch, with its --wrap link options, is a target of its own that only an
# executable meant to run on lwIP links (libtracer_lwip_unix_executable): every other one of
# the build links lwIP but keeps the C library's sockets, and its own --wrap of a socket call
# meets no second definition. The dispatch is taken from its archive on the linker's first look
# at it, wherever the objects that call into it stand on the link line.
add_library(lwip_unix_dispatch STATIC "${CMAKE_CURRENT_LIST_DIR}/src/socket_dispatch.c")
target_link_libraries(lwip_unix_dispatch PUBLIC lwip_unix)
target_link_options(lwip_unix_dispatch INTERFACE ${_lwip_wrapped}
                    "LINKER:--undefined=__wrap_socket")

# libtracer_lwip_unix_executable(<target>...): route each executable's IPv4 sockets to lwIP.
function(libtracer_lwip_unix_executable)
    foreach(_target IN LISTS ARGN)
        target_link_libraries(${_target} PRIVATE lwip_unix_dispatch)
    endforeach()
endfunction()

# NO_SYS 1: the stack and its raw API alone.
add_library(lwip_unix_nosys STATIC EXCLUDE_FROM_ALL ${_lwip_core} ${_lwip_port})
target_include_directories(lwip_unix_nosys SYSTEM PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/nosys" ${_lwip_includes})
target_link_libraries(lwip_unix_nosys PUBLIC Threads::Threads)

unset(_lwip)
unset(_lwip_core)
unset(_lwip_api)
unset(_lwip_port)
unset(_lwip_includes)
unset(_lwip_wrapped)
