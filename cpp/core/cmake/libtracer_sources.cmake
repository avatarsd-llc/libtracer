# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# THE core source list (#1702) — the one place a `cpp/core/src/*.cpp`, a link module's
# `cpp/links/<module>/src/*.cpp` (#3252, #3254), a platform block's
# `cpp/platform/blocks/<block>/src/*.cpp` (#3253) or the esp-idf platform's
# `cpp/platform/esp-idf/{src,twai/src}/*.cpp` (#3256) or the stm32-freertos platform's
# `cpp/platform/stm32-freertos/{src,can/src}/*.cpp` (#3262) or the baremetal platform's
# `cpp/platform/baremetal/src/*.cpp` (#3260) is named.
#
# Every build that compiles core takes its sources from the groups below:
#   * cpp/core/CMakeLists.txt (the CMake build, host + every preset);
#   * cpp/platform/esp-idf/libtracer/CMakeLists.txt (the ESP-IDF component), which
#     `include()`s this file from the repo, or from the copy the release job vendors
#     into the component next to cpp/core/src;
#   * PlatformIO compiles `cpp/core/src` and each `cpp/links/<module>/src` by FILTER (`+<*>` minus
#     deny-lists in cpp/platform/esp-idf/platformio/pio_esp32_can.py), so it cannot include a
#     CMake file.
#     tools/check_source_list.py holds that deny-list to these groups instead.
#
# So adding or removing a core source is ONE edit here; neither CMake consumer keeps a
# copy, and the check above fails if a file on disk is in no group, a group names a file
# that is gone, a consumer names a core source directly, or the PlatformIO deny-list
# disagrees with the groups it is derived from.
#
# The groups are MODULES, not builds: each consumer decides which groups it compiles
# (CMake options, Kconfig bools, the PlatformIO opt-ins), and that selection logic stays
# with the consumer. Paths are absolute, so `include()` from anywhere yields the same list.
#
# tools/check_source_list.py parses this file: keep each group a plain
# `set(LIBTRACER_SOURCES_<GROUP> "${_libtracer_src}/<file>.cpp" ...)`, with
# `${_libtracer_links_<module>_src}` in place of `${_libtracer_src}` for a link module's source,
# `${_libtracer_<block>_src}` for a platform block's (`-` spelled `_`) and `${_libtracer_esp_idf_src}` or
# `${_libtracer_esp_idf_twai_src}` for the esp-idf platform's.

get_filename_component(_libtracer_src "${CMAKE_CURRENT_LIST_DIR}/../src" ABSOLUTE)
get_filename_component(_libtracer_links "${CMAKE_CURRENT_LIST_DIR}/../../links" ABSOLUTE)
set(_libtracer_links_common_src "${_libtracer_links}/common/src")
set(_libtracer_links_tcp_src "${_libtracer_links}/tcp/src")
set(_libtracer_links_udp_src "${_libtracer_links}/udp/src")
set(_libtracer_links_http_src "${_libtracer_links}/http/src")
set(_libtracer_links_ws_src "${_libtracer_links}/ws/src")
set(_libtracer_links_can_src "${_libtracer_links}/can/src")
get_filename_component(_libtracer_blocks "${CMAKE_CURRENT_LIST_DIR}/../../platform/blocks" ABSOLUTE)
set(_libtracer_posix_sockets_src "${_libtracer_blocks}/posix-sockets/src")
set(_libtracer_lwip_sockets_src "${_libtracer_blocks}/lwip-sockets/src")
set(_libtracer_lwip_raw_src "${_libtracer_blocks}/lwip-raw/src")
set(_libtracer_epoll_src "${_libtracer_blocks}/epoll/src")
set(_libtracer_socketcan_src "${_libtracer_blocks}/socketcan/src")
set(_libtracer_std_src "${_libtracer_blocks}/std/src")
set(_libtracer_freertos_src "${_libtracer_blocks}/freertos/src")
set(_libtracer_socketcan_stub_src "${_libtracer_blocks}/socketcan-stub/src")
get_filename_component(_libtracer_esp_idf "${CMAKE_CURRENT_LIST_DIR}/../../platform/esp-idf" ABSOLUTE)
set(_libtracer_esp_idf_src "${_libtracer_esp_idf}/src")
set(_libtracer_esp_idf_twai_src "${_libtracer_esp_idf}/twai/src")
get_filename_component(_libtracer_stm32 "${CMAKE_CURRENT_LIST_DIR}/../../platform/stm32-freertos" ABSOLUTE)
set(_libtracer_stm32_src "${_libtracer_stm32}/src")
set(_libtracer_stm32_can_src "${_libtracer_stm32}/can/src")
get_filename_component(_libtracer_baremetal_src "${CMAKE_CURRENT_LIST_DIR}/../../platform/baremetal/src" ABSOLUTE)

# The core module (#3251), always compiled into `libtracer_core`: the L2/L3 wire codec
# (frame + tlv_arena), the L0/L1 substrate (backends + view/rope), path and the L4 graph
# runtime. No I/O, no platform code; a connection is a vertex behind the door seam.
set(LIBTRACER_SOURCES_CORE
    "${_libtracer_src}/frame.cpp"
    "${_libtracer_src}/tlv_arena.cpp"
    "${_libtracer_src}/backend_set.cpp"
    "${_libtracer_src}/device_backend.cpp"
    "${_libtracer_src}/mem_heap.cpp"
    "${_libtracer_src}/mem_source.cpp"
    "${_libtracer_src}/mem_source_backend.cpp"
    "${_libtracer_src}/mem_pool.cpp"
    "${_libtracer_src}/lkv_node_pool.cpp"
    "${_libtracer_src}/rope.cpp"
    "${_libtracer_src}/rope_decode.cpp"
    "${_libtracer_src}/tlv_view.cpp"
    "${_libtracer_src}/path.cpp"
    "${_libtracer_src}/graph.cpp"
    "${_libtracer_src}/qsbr.cpp"
    "${_libtracer_src}/graph_fields.cpp"
    "${_libtracer_src}/path_object.cpp"
    "${_libtracer_src}/link_index.cpp"
)

# The core module's FWD routing plane: op_resolve and fwd_router (the router walk).
set(LIBTRACER_SOURCES_CORE_NET_PLANE
    "${_libtracer_src}/fwd_reply.cpp"
    "${_libtracer_src}/op_resolve.cpp"
    "${_libtracer_src}/op_resolve_view.cpp"
    "${_libtracer_src}/fwd_router.cpp"
    "${_libtracer_src}/fwd_originate.cpp"
)

# Always compiled beside core, outside it: the in-process loopback link, in the library around
# the modules, and the static thread a link runs on (the `sync` seam's), with the platform's
# adapters (the socket endpoint starts one): the std block's POSIX thread on a hosted platform,
# the FreeRTOS block's static task on a chip (#3256, #3262).
set(LIBTRACER_SOURCES_LOOPBACK
    "${_libtracer_src}/loopback.cpp"
)
set(LIBTRACER_SOURCES_STATIC_THREAD
    "${_libtracer_std_src}/static_thread.cpp"
)
set(LIBTRACER_SOURCES_STATIC_THREAD_FREERTOS
    "${_libtracer_freertos_src}/static_thread.cpp"
)

# The links/common module (#3252), compiled into `libtracer_links_common` with the net plane:
# the connection vertex every net-plane link sits behind. Its egress, ingress and framer
# headers need no source. It builds against core alone.
set(LIBTRACER_SOURCES_LINKS_COMMON
    "${_libtracer_links_common_src}/transport_vertex.cpp"
)

# The RFC-0014 S5 link-liveness engine (self_heal_link_t), in links/common beside the vertex.
set(LIBTRACER_SOURCES_SELF_HEAL_LINKS
    "${_libtracer_links_common_src}/self_heal_link.cpp"
)

# The register_builtin_transports dispatcher has ONE source, this template (#2439). Every
# build generates its copy from it: the two CMake consumers through the function below,
# PlatformIO through cpp/platform/esp-idf/platformio/libtracer_builtin_transports.py.
set(LIBTRACER_BUILTIN_DISPATCHER_TEMPLATE "${_libtracer_links_common_src}/builtin_transports.cpp.in")

# libtracer_generate_builtin_transports(<out_file> [<kind>...])
#
# Write the dispatcher for the built-in transports <kind>... (udp, tcp, ws_dial, ws_listen: the glue TUs
# the caller compiles) to <out_file>. Each template call carries a `// builtin: <kind>`
# marker: the call of a listed kind is kept with its marker dropped, every other marked
# line is deleted. A kind the template does not know is a configure error. The file is
# rewritten only when its content changes, so a reconfigure recompiles nothing.
# tools/check_builtin_transports.py holds this and the PlatformIO generator byte-identical.
function(libtracer_generate_builtin_transports out_file)
    file(READ "${LIBTRACER_BUILTIN_DISPATCHER_TEMPLATE}" _text)
    string(REGEX MATCHALL "  // builtin: [a-z0-9_]+\n" _markers "${_text}")
    set(_known "")
    foreach(_marker IN LISTS _markers)
        string(REGEX REPLACE "^  // builtin: ([a-z0-9_]+)\n$" "\\1" _kind "${_marker}")
        list(APPEND _known "${_kind}")
    endforeach()
    foreach(_kind IN LISTS ARGN)
        if(NOT _kind IN_LIST _known)
            message(FATAL_ERROR "libtracer: no built-in transport '${_kind}' in "
                                "${LIBTRACER_BUILTIN_DISPATCHER_TEMPLATE} (known: ${_known})")
        endif()
    endforeach()
    foreach(_kind IN LISTS _known)
        if(_kind IN_LIST ARGN)
            string(REPLACE "  // builtin: ${_kind}\n" "\n" _text "${_text}")
        else()
            string(REGEX REPLACE "\n[^\n]*  // builtin: ${_kind}\n" "\n" _text "${_text}")
        endif()
    endforeach()
    set(_old "")
    if(EXISTS "${out_file}")
        file(READ "${out_file}" _old)
    endif()
    if(NOT _old STREQUAL _text)
        file(WRITE "${out_file}" "${_text}")
    endif()
    if(NOT CMAKE_SCRIPT_MODE_FILE)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                     "${LIBTRACER_BUILTIN_DISPATCHER_TEMPLATE}")
    endif()
endfunction()

# The link modules (#3254), one folder and one target each. The socket links: each link's own
# TU, and separately its factory glue TU (register_<kind>_transport), which only a net-plane
# build compiles. The HTTP responder is a module of its own, which the WebSocket link builds on.
set(LIBTRACER_SOURCES_TRANSPORT_UDP
    "${_libtracer_links_udp_src}/transport_udp.cpp"
)
set(LIBTRACER_SOURCES_TRANSPORT_TCP
    "${_libtracer_links_tcp_src}/transport_tcp.cpp"
)
set(LIBTRACER_SOURCES_TRANSPORT_WS
    "${_libtracer_links_ws_src}/transport_ws.cpp"
)
set(LIBTRACER_SOURCES_TRANSPORT_HTTP
    "${_libtracer_links_http_src}/http_responder.cpp"
)
set(LIBTRACER_SOURCES_BUILTIN_UDP
    "${_libtracer_links_udp_src}/builtin_transport_udp.cpp"
)
set(LIBTRACER_SOURCES_BUILTIN_TCP
    "${_libtracer_links_tcp_src}/builtin_transport_tcp.cpp"
)
# The `ws` kind is two glue TUs (#2816): its DIAL half, which registers the kind, and its LISTEN
# half, which a build lists only where the core WS server is its WebSocket server.
set(LIBTRACER_SOURCES_BUILTIN_WS_DIAL
    "${_libtracer_links_ws_src}/builtin_transport_ws_dial.cpp"
)
set(LIBTRACER_SOURCES_BUILTIN_WS_LISTEN
    "${_libtracer_links_ws_src}/builtin_transport_ws_listen.cpp"
)

# posix_endpoint_t, the recv-thread/endpoint scaffold every socket-owning transport shares
# (the posix-sockets block, #3253).
set(LIBTRACER_SOURCES_POSIX_ENDPOINT
    "${_libtracer_posix_sockets_src}/posix_endpoint.cpp"
)

# The wait module's two adapters (ADR-0087 §3, #2147), one per target, picked by which TU
# compiles: one epoll set on a Linux host (the epoll block), lwIP's own socket event callbacks
# on a chip (the lwip-sockets block, #2148).
set(LIBTRACER_SOURCES_WAIT_EPOLL
    "${_libtracer_epoll_src}/wait_epoll.cpp"
)
set(LIBTRACER_SOURCES_WAIT_LWIP
    "${_libtracer_lwip_sockets_src}/wait_lwip.cpp"
)

# The socket write's two layers (#3127), one per target, picked by which TU compiles: the C
# library's sockets on a host (with MSG_NOSIGNAL; posix-sockets), lwIP's on a chip (whose
# sendmsg refuses it; lwip-sockets).
set(LIBTRACER_SOURCES_SOCKET_SEND_POSIX
    "${_libtracer_posix_sockets_src}/socket_send_posix.cpp"
)
set(LIBTRACER_SOURCES_SOCKET_SEND_LWIP
    "${_libtracer_lwip_sockets_src}/socket_send_lwip.cpp"
)

# The lwip-raw block (#2149): the socket and wait seams over lwIP's raw pcbs, driven from the
# application's main loop with NO_SYS 1. Its wait adapter and the descriptor table both seams
# read compile together, as the wait module needs the table with no socket link; its socket
# write answers socket_send.hpp in place of the two above.
set(LIBTRACER_SOURCES_WAIT_LWIP_RAW
    "${_libtracer_lwip_raw_src}/wait_lwip_raw.cpp"
    "${_libtracer_lwip_raw_src}/raw_socket.cpp"
)
set(LIBTRACER_SOURCES_SOCKET_SEND_LWIP_RAW
    "${_libtracer_lwip_raw_src}/socket_send_raw.cpp"
)

# The CAN link module (portable framing/reassembly), plus its `bus` seam adapters: the
# SocketCAN link (Linux only; the socketcan block), and on an ESP-IDF chip the TWAI link (the
# esp-idf platform's twai module, #3256). Every platform without SocketCAN also compiles the
# always-off SocketCAN stub (the socketcan-stub block), which the module's config-string factory
# links against there.
set(LIBTRACER_SOURCES_TRANSPORT_CAN
    "${_libtracer_links_can_src}/transport_can.cpp"
)
set(LIBTRACER_SOURCES_SOCKETCAN_LINUX
    "${_libtracer_socketcan_src}/socketcan_link.cpp"
)
set(LIBTRACER_SOURCES_TWAI
    "${_libtracer_esp_idf_twai_src}/twai_link.cpp"
)
set(LIBTRACER_SOURCES_SOCKETCAN_STUB
    "${_libtracer_socketcan_stub_src}/socketcan_link_stub.cpp"
)

# The esp-idf platform's interrupt-masked pool policy (#770, ADR-0060 §2): a chip's, compiled
# only to type-check the policy against the portMUX macros (and pin the chip facts).
set(LIBTRACER_SOURCES_CRITICAL_POOL
    "${_libtracer_esp_idf_src}/critical_pool.cpp"
)

# The stm32-freertos platform's own sources (#3262): the compile gate that pins its configuration to
# the chip's facts; the two runtime calls the bare toolchain leaves out (the thread pointer and
# 64-bit atomics), which core itself links; and its CAN module, one link over the HAL functions of
# the controller the build selects (FDCAN or bxCAN).
set(LIBTRACER_SOURCES_STM32_FACTS
    "${_libtracer_stm32_src}/platform_facts.cpp"
)
set(LIBTRACER_SOURCES_STM32_RUNTIME
    "${_libtracer_stm32_src}/atomic64.cpp"
    "${_libtracer_stm32_src}/tls.cpp"
)
set(LIBTRACER_SOURCES_STM32_CAN
    "${_libtracer_stm32_can_src}/stm32_can_link.cpp"
)
set(LIBTRACER_SOURCES_STM32_CAN_FDCAN
    "${_libtracer_stm32_can_src}/hal_can_fdcan.cpp"
)
set(LIBTRACER_SOURCES_STM32_CAN_BXCAN
    "${_libtracer_stm32_can_src}/hal_can_bxcan.cpp"
)

# The baremetal platform's own sources (#3260): the BSD socket calls by name over the lwip-raw
# block, and the runtime calls the bare toolchain leaves out, which core itself links.
set(LIBTRACER_SOURCES_BAREMETAL_BSD_CALLS
    "${_libtracer_baremetal_src}/bsd_calls.cpp"
)
set(LIBTRACER_SOURCES_BAREMETAL_RUNTIME
    "${_libtracer_baremetal_src}/runtime.cpp"
)

unset(_libtracer_src)
unset(_libtracer_links)
unset(_libtracer_links_common_src)
unset(_libtracer_links_tcp_src)
unset(_libtracer_links_udp_src)
unset(_libtracer_links_http_src)
unset(_libtracer_links_ws_src)
unset(_libtracer_links_can_src)
unset(_libtracer_blocks)
unset(_libtracer_posix_sockets_src)
unset(_libtracer_lwip_sockets_src)
unset(_libtracer_lwip_raw_src)
unset(_libtracer_epoll_src)
unset(_libtracer_socketcan_src)
unset(_libtracer_std_src)
unset(_libtracer_freertos_src)
unset(_libtracer_socketcan_stub_src)
unset(_libtracer_esp_idf)
unset(_libtracer_esp_idf_src)
unset(_libtracer_esp_idf_twai_src)
unset(_libtracer_stm32)
unset(_libtracer_stm32_src)
unset(_libtracer_stm32_can_src)
unset(_libtracer_baremetal_src)
