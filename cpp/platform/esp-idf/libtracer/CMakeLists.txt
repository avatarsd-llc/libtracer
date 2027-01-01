# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# ESP-IDF component of the esp-idf platform (#3256).
#
# The sources live in the repo's cpp/core/, cpp/links/ and cpp/platform/; this component pulls
# them in so an ESP-IDF project can depend on libtracer through the component manager. It
# packages the FULL NODE (#183): the wire codec, the L0/L1 substrate, the L4
# graph runtime, AND the net plane — fwd_router / op_resolve /
# transport_vertex (child_registry is header-only) plus the socket transports
# (udp / tcp / ws over lwIP BSD sockets), loopback, and transport_can with the
# ESP TWAI can_link_t (the platform's twai module). See the WS-plane block below.
#
# It selects the esp-idf platform (LIBTRACER_PLATFORM, cpp/platform/esp-idf/platform.cmake),
# which picks every platform TU in the build system, never via in-source #ifdefs (the
# no-feature-macro ruling):
#   * chip targets compile the TWAI can_link_t (needs esp_driver_twai + FreeRTOS headers),
#     the static FreeRTOS task and lwIP's wait and socket write;
#   * the `linux` (POSIX host) target compiles the linux platform's: SocketCAN (glibc has
#     <linux/can.h>), the POSIX thread, epoll and the C library's socket write;
#   * core's WS client and server (transport_ws.cpp) each compile when their option asks for
#     them (#2816, #2152), on every target.
#
# Requires the GCC 13+ toolchain (C++23: std::expected, std::span) shipped with
# ESP-IDF >= 5.3; CI builds with release-v6.0 (GCC 15).

# Where cpp/core/ lives, resolved for BOTH consumption modes:
#   * In-repo: this component dir is cpp/platform/esp-idf/libtracer/, so the cpp/
#     folder (which holds core/) is three levels up. An ESP-IDF project consumes the
#     component in place by pointing `EXTRA_COMPONENT_DIRS` at it (see the bundled
#     examples' top-level CMakeLists.txt).
#   * Published registry component: the release job vendors cpp/core/ (with
#     cpp/links/ and cpp/platform/ beside it, tools/stage_esp_packages.sh) INTO this
#     directory so the archive is self-contained (a consumer only gets the
#     component, not the whole repo). When that vendored copy is present, prefer
#     it. This keeps one CMakeLists correct in both modes.
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/core/cmake/libtracer_sources.cmake")
    set(LIBTRACER_ROOT "${CMAKE_CURRENT_LIST_DIR}")
else()
    set(LIBTRACER_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../..")
endif()

# The core source list is the ONE shared file cpp/core/CMakeLists.txt also includes (#1702):
# this component selects groups from it and never names a cpp/core/src source itself, so
# adding or removing a core source cannot leave the chip build behind.
include("${LIBTRACER_ROOT}/core/cmake/libtracer_sources.cmake")
# This component IS the esp-idf platform's build (#3256): one selection, the same setting core's
# CMake reads, so a link whose seam the platform lacks fails the configure naming the seam. The
# early requirement-expansion pass runs this file in script mode, where there is no cache and
# nothing is compiled; platform.cmake then defines its function alone.
if(NOT CMAKE_SCRIPT_MODE_FILE)
    set(LIBTRACER_PLATFORM "esp-idf" CACHE STRING "The platform libtracer is built for" FORCE)
endif()
include("${LIBTRACER_ROOT}/platform/platform.cmake")

set(LIBTRACER_SRCS
    # L2/L3 wire codec + L0/L1 substrate + L4 graph runtime + loopback (the P0 profile).
    # It includes device_backend.cpp, the DEVICE-space backend registry backend_set.cpp's
    # multi-member transfer dispatches through (#1381): an ESP node registers nothing, so
    # the table stays empty, but the multi-member fold is what this component builds.
    # The core module (#3251) with the loopback link and the static thread beside it, then
    # core's FWD routing plane and links/common's connection vertex (#3252, ADR-0038/0040).
    # The order keeps the archive's member order, and so the image layout, the same as one
    # library had.
    ${LIBTRACER_SOURCES_CORE}
    ${LIBTRACER_SOURCES_LOOPBACK} ${LIBTRACER_PLATFORM_THREAD_SOURCES}
    ${LIBTRACER_SOURCES_CORE_NET_PLANE}
    ${LIBTRACER_SOURCES_LINKS_COMMON}
)

# The RFC-0014 S5 link-liveness engine (#1470) — its own TU, so its own Kconfig bool, and the
# TU list and the config member below are driven by the SAME symbol, so the two can never
# disagree on this component the way a hand-paired core build can. OFF by default since
# v0.17.0 (#1670): a node that does not opt in keeps 4,336 B of reachable self_heal_link_t
# symbols out of its image (measured on a C6 image; 0 B of .dram0.bss), and its config-created
# udp/tcp/ws DIALs dial eagerly. A node staging its links with provide_link never reaches the
# engine either way — that path bypasses the factory catalog.
if(CONFIG_LIBTRACER_SELF_HEAL_LINKS)
    list(APPEND LIBTRACER_SRCS ${LIBTRACER_SOURCES_SELF_HEAL_LINKS})
endif()

# --- Built-in transport modules (#393) — per-module gating, mirroring the core CMake
# options LIBTRACER_TRANSPORT_{UDP,TCP}, plus WebSocket's client and server. Each transport's
# glue factory + socket TU compile ONLY when its Kconfig bool is on. Turning one off sheds its
# TUs from libtracer.a and makes a SPEC of that `kind` resolve to SCHEMA_NOT_FOUND — the
# RAM-audit "compose the C6 for its role" lever, with NO in-source feature macros (selection
# is which TUs compile).
#
# NB the two-pass model: CONFIG_* is UNDEFINED in IDF's early requirement-expansion
# pass, so these guards read as OFF there. That is harmless — SRCS are consumed only in
# the second (build) pass, where sdkconfig (default y) is loaded. The transport
# PRIV_REQUIRES below therefore stay UNCONDITIONAL, for the same reason a Kconfig-gated
# REQUIRES never propagates (it evaluates false in the early pass).

# --- Which WS PLANE this target gets (#2816, #2152) -------------------------------------------
# A target dials WebSocket with core's client (ws_client_transport_t) when
# CONFIG_LIBTRACER_WS_CLIENT is on, registered as the built-in `ws_dial` kind, on the stream
# endpoint over its sockets: lwIP's on a chip, as TCP is built. It runs on the node's wait
# module, or on its own thread where the node has none. It serves WebSocket with core's server
# on the same sockets (#2152) when CONFIG_LIBTRACER_WS_SERVER is on, as the built-in
# `ws_listen` kind. A chip target once had IDF-native WS links only (#947), because lwIP refused
# `sendmsg` with MSG_NOSIGNAL (#948). That is fixed: a chip compiles the socket write that never
# passes the flag (#3127), so the reason no longer holds and core's pair is the one WS plane.
set(LIBTRACER_BUILTIN_KINDS "")
if(CONFIG_LIBTRACER_TRANSPORT_UDP)
    list(APPEND LIBTRACER_SRCS ${LIBTRACER_SOURCES_BUILTIN_UDP} ${LIBTRACER_SOURCES_TRANSPORT_UDP})
    list(APPEND LIBTRACER_BUILTIN_KINDS udp)
endif()
if(CONFIG_LIBTRACER_TRANSPORT_TCP)
    list(APPEND LIBTRACER_SRCS ${LIBTRACER_SOURCES_BUILTIN_TCP} ${LIBTRACER_SOURCES_TRANSPORT_TCP})
    list(APPEND LIBTRACER_BUILTIN_KINDS tcp)
endif()
# The WS plane (see above): each half with its option, the shared transport TU with either.
if(CONFIG_LIBTRACER_WS_CLIENT)
    list(APPEND LIBTRACER_SRCS ${LIBTRACER_SOURCES_BUILTIN_WS_DIAL})
    list(APPEND LIBTRACER_BUILTIN_KINDS ws_dial)
endif()
if(CONFIG_LIBTRACER_WS_SERVER)
    list(APPEND LIBTRACER_SRCS ${LIBTRACER_SOURCES_BUILTIN_WS_LISTEN})
    list(APPEND LIBTRACER_BUILTIN_KINDS ws_listen)
endif()
# The ws link module builds on the http module (#3254), which a chip compiles with it.
if(CONFIG_LIBTRACER_WS_CLIENT OR CONFIG_LIBTRACER_WS_SERVER)
    list(APPEND LIBTRACER_SRCS ${LIBTRACER_SOURCES_TRANSPORT_WS} ${LIBTRACER_SOURCES_TRANSPORT_HTTP})
endif()

# posix_endpoint_t — the wait/endpoint scaffold shared by every socket transport, WebSocket
# included.
set(LIBTRACER_LISTED_WAIT_SOURCES false)
if(CONFIG_LIBTRACER_TRANSPORT_UDP OR CONFIG_LIBTRACER_TRANSPORT_TCP OR CONFIG_LIBTRACER_WS_CLIENT
   OR CONFIG_LIBTRACER_WS_SERVER)
    libtracer_require_seams("the socket links" socket wait)
    # The endpoint, the wait module's adapter (#2147) and the socket write (#3127), as the
    # platform composes them: epoll and the C library's sockets on the `linux` target, lwIP's
    # socket event callbacks (#2148) and lwIP's sockets on a chip, whose sendmsg refuses
    # MSG_NOSIGNAL, so a chip compiles the write that never passes it. TU choices, as the WS
    # plane's is.
    list(APPEND LIBTRACER_SRCS ${LIBTRACER_PLATFORM_ENDPOINT_SOURCES}
         ${LIBTRACER_PLATFORM_WAIT_SOURCES} ${LIBTRACER_PLATFORM_SEND_SOURCES})
    if(NOT IDF_TARGET STREQUAL "linux")
        # Its sources are linked through their own records (#2147, receiver pays), and no link
        # runs a thread of its own (#2148): the fragment below binds kListedWaitSources, and
        # wait_lwip.cpp refuses to compile without.
        set(LIBTRACER_LISTED_WAIT_SOURCES true)
    endif()
endif()

# register_builtin_transports dispatcher, generated from the one template
# (cpp/links/common/src/builtin_transports.cpp.in, #2439) by the function cpp/core/CMakeLists.txt
# uses, so it calls ONLY the enabled register_*_transport and passes the same arguments a core
# build does.
libtracer_generate_builtin_transports(
    "${CMAKE_CURRENT_BINARY_DIR}/generated/builtin_transports.cpp" ${LIBTRACER_BUILTIN_KINDS})
list(APPEND LIBTRACER_SRCS "${CMAKE_CURRENT_BINARY_DIR}/generated/builtin_transports.cpp")

# lwip is a PRIVATE requirement of the socket transports' .cpp files only
# (<sys/socket.h> etc. resolve into lwIP on chip targets); the public headers
# expose no lwIP types. On the `linux` target the same includes resolve into
# glibc, so no lwip component is needed (and IDF does not provide one there).
set(LIBTRACER_PRIV_REQUIRES pthread)
# The posix-sockets block's private socket-write declaration (socket_send.hpp), which the
# links and both socket-write layers include (#3253).
set(LIBTRACER_PRIV_INCLUDE_DIRS ${LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS})

# CAN transport (#393-gated): portable framing/reassembly (transport_can.cpp) + the platform's
# `bus` seam — the SocketCAN link on the linux host (glibc ships <linux/can.h>), the TWAI-backed
# can_link_t on chip targets. Which link compiles is a TU choice, never an in-source #ifdef.
# Off => the whole CAN plane (and the TWAI driver glue) is dropped from the archive.
if(CONFIG_LIBTRACER_TRANSPORT_CAN)
    libtracer_require_seams("CONFIG_LIBTRACER_TRANSPORT_CAN" bus)
    list(APPEND LIBTRACER_SRCS ${LIBTRACER_SOURCES_TRANSPORT_CAN} ${LIBTRACER_PLATFORM_BUS_SOURCES})
    if(IDF_TARGET STREQUAL "linux")
        # The SocketCAN link waits on the node's wait module (#3384), so it needs the epoll
        # adapter even in a build with no socket link (which adds it above otherwise). A chip's
        # TWAI link and SocketCAN stub call no wait module.
        list(APPEND LIBTRACER_SRCS ${LIBTRACER_PLATFORM_WAIT_SOURCES})
        list(REMOVE_DUPLICATES LIBTRACER_SRCS)
    endif()
endif()

# Chip targets: the interrupt-disable critical-section pool policy (#770, ADR-0060 §2)
# — the single-core-MCU synchronisation variant of mem::synchronized_pool_t. The
# adapter is a header; this TU exists purely to instantiate it, so every chip build
# type-checks the policy against the portMUX macros. Not composed on `linux` (no
# portMUX there); the host proves the SEAM instead (cpp/core/tests/mem_sync_policy_test).
# Nothing links against it by default — it is opt-in construction, so an application
# that never names critical_pool_t leaves the symbols for --gc-sections to drop.
list(APPEND LIBTRACER_SRCS ${LIBTRACER_PLATFORM_POLICY_SOURCES})

if(NOT IDF_TARGET STREQUAL "linux")
    # esp_driver_gpio (twai_link.cpp names its pins via <driver/gpio.h>) and esp_driver_twai
    # (the TWAI peripheral) MUST be UNCONDITIONAL requirements — NOT gated on the transport
    # bools.
    # IDF resolves component requirements in an early-expansion pass where CONFIG_* symbols
    # are not yet defined, so a Kconfig-gated REQUIRES silently evaluates false there and
    # never propagates the component's include dir; the TU (correctly gated on the same
    # config in the second pass) then compiles WITHOUT its header and dies with "No such
    # file" on any node that enables it (the origin firmware's prod build hit exactly this).
    # These headers are base IDF components present on every chip target, so requiring them
    # always is safe and free when their TU is absent — nothing references the symbols, so
    # --gc-sections drops the link dep and libtracer.a is byte-identical (no footprint change
    # to a transport-trimmed build the sentinel measures). lwip stays unconditional for the
    # same reason (the socket transports' <sys/socket.h> resolves into it).
    # PUBLIC vs PRIVATE, and the split is decided by ONE test: does a header under
    # the platform's public headers (the twai module's) name that component's header?
    # PRIV_REQUIRES does not
    # propagate include dirs, so a dependent that includes one of ours and does not
    # independently require the base component dies with "esp_twai.h: No such file or
    # directory" and no hint that libtracer is the cause (#963).
    #
    # One does, and it is REQUIRES:
    #   esp_driver_twai   <- cpp/platform/esp-idf/twai/include/libtracer/twai/twai_link.hpp
    # Two do not, and stay private: lwip (the socket transports' <sys/socket.h> resolves
    # into it, from .cpp only) and esp_driver_gpio (twai_link.cpp names its pins).
    #
    # Unconditional for the reason above this line — a Kconfig-gated REQUIRES evaluates
    # false in the early expansion pass — and free when the TU is absent: nothing
    # references the symbols, so --gc-sections drops the link dep.
    list(APPEND LIBTRACER_REQUIRES esp_driver_twai)
    list(APPEND LIBTRACER_PRIV_REQUIRES lwip esp_driver_gpio)
endif()

# libtracer/config_override.hpp — this component's per-target compile-time knobs, delivered
# as plain C++ (ADR-0068 §Erratum 1). The DEFAULTS are not spelled here at all: they are C++
# literals in the checked-in cpp/core/include/libtracer/core/config.hpp, which discovers this fragment
# with __has_include and uses the `tr::graph::config_t` it binds. The fragment INHERITS
# `tr::graph::default_config_t` and states only the knobs an ESP target changes, so a knob
# added to config.hpp later reaches this build at its new default — which is why no drift gate
# has to hold the two files in step.
# The generated directory is listed BEFORE cpp/core/include in INCLUDE_DIRS below, so the fragment
# is found from the component's own sources AND from every dependent (`REQUIRES libtracer`) —
# one file per build means every TU agrees, which is what the old PUBLIC compile definition
# existed to guarantee.
# Copy-or-share (RFC-0022 Amendment 4, #3563) is one class test on every link, the same on every
# build: a received value shares only when its receive block is within the class ceiling of a
# copy of its own bytes, so it is usually copied once (the block also holds the envelope; a UDP
# block is max_frame plus one), and SHARE keeps it zero-copy. CONFIG_LIBTRACER_DEFAULT_SHARE_HINT (#2226) binds
# `kDefaultShareHint`, the hint a vertex that declares none answers; a vertex whose value is
# long-lived and should not hold its receive block declares `share_hint_t::COPY` in its
# `vertex_policy_t`, or the build chooses COPY for every such vertex.
# What this component deliberately does NOT state, because core's default is already the right
# answer here: the ACL profile (`allow_only_policy_t`, the MCU profile — no full-ACL Kconfig
# yet) and the hazard reader slots (unused on a chip, which binds the single-writer slot below).
# CONFIG_* is defined only in the SECOND (build) CMake pass; in the early
# requirement-expansion pass the fallback writes the stock default (16), which the
# second pass then overwrites with the real value before anything compiles.
if(CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES)
    set(LIBTRACER_VERTEX_LOCK_STRIPES ${CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES})
else()
    set(LIBTRACER_VERTEX_LOCK_STRIPES 16)
endif()
# The per-session READ budget (#2865, binding #2774's kReadBudget), the same two-pass
# fallback (core's default, 0 = off). A 0 knob is CMake-false and lands on the same 0.
if(CONFIG_LIBTRACER_READ_BUDGET)
    set(LIBTRACER_READ_BUDGET ${CONFIG_LIBTRACER_READ_BUDGET})
else()
    set(LIBTRACER_READ_BUDGET 0)
endif()
# The park table's stripe count (#2454), core's default (8) where the Kconfig pass has not run.
# `DEFINED`, not truth: 0 is a valid count under LIBTRACER_INLINE_SYNC (#2596).
if(DEFINED CONFIG_LIBTRACER_PARK_STRIPES)
    set(LIBTRACER_PARK_STRIPES ${CONFIG_LIBTRACER_PARK_STRIPES})
else()
    set(LIBTRACER_PARK_STRIPES 8)
endif()
# The default root's static arena (#1783, ADR-0083 Decision 4): `kSlabPool = false` below makes
# the default root a static arena of this many bytes, so nothing the library draws by default
# comes from the heap. Same two-pass fallback as the stripe count above. The heap-rooted
# opt-out (#2090) binds 0: no arena is compiled and the default root is the system heap.
if(CONFIG_LIBTRACER_DEFAULT_ROOT_HEAP)
    set(LIBTRACER_ARENA_BYTES 0)
elseif(CONFIG_LIBTRACER_ARENA_BYTES)
    set(LIBTRACER_ARENA_BYTES ${CONFIG_LIBTRACER_ARENA_BYTES})
else()
    set(LIBTRACER_ARENA_BYTES 32768)
endif()
# The heap root's receive-source capacity (kRxMaxSegment): the largest receive segment the
# default rx backend draws when the default root is the system heap. Read only there; the same
# two-pass fallback, to the Kconfig default.
if(CONFIG_LIBTRACER_RX_MAX_SEGMENT)
    set(LIBTRACER_RX_MAX_SEGMENT ${CONFIG_LIBTRACER_RX_MAX_SEGMENT})
else()
    set(LIBTRACER_RX_MAX_SEGMENT 32768)
endif()
# How heap_source_t draws (kCxxExceptions): the nothrow operator new only where the runtime
# can catch its own throw. With C++ exceptions off (the IDF default) the nothrow operator new
# is not reliable there, so the C allocation functions serve it. The early pass binds false:
# always safe.
if(CONFIG_COMPILER_CXX_EXCEPTIONS)
    set(LIBTRACER_CXX_EXCEPTIONS true)
else()
    set(LIBTRACER_CXX_EXCEPTIONS false)
endif()
# The retire park's bound (kParkEntries): the same two-pass fallback, to the Kconfig default.
if(CONFIG_LIBTRACER_PARK_ENTRIES)
    set(LIBTRACER_PARK_ENTRIES ${CONFIG_LIBTRACER_PARK_ENTRIES})
else()
    set(LIBTRACER_PARK_ENTRIES 64)
endif()
# The thread-stack region (#2288): THREAD_STACKS default-sized stacks plus each one's task
# block (640 B covers the record, StaticTask_t and the done semaphore on every chip), apart from
# the arena above. Same two-pass fallback, to the Kconfig default (#3309): one stack when the
# TWAI link compiles, else none; the heap-rooted opt-out and the linux target bind 0.
if(DEFINED CONFIG_LIBTRACER_THREAD_STACKS)
    set(LIBTRACER_THREAD_STACKS ${CONFIG_LIBTRACER_THREAD_STACKS})
elseif(CONFIG_LIBTRACER_TRANSPORT_CAN AND NOT CONFIG_LIBTRACER_DEFAULT_ROOT_HEAP
       AND NOT IDF_TARGET STREQUAL "linux")
    set(LIBTRACER_THREAD_STACKS 1)
else()
    set(LIBTRACER_THREAD_STACKS 0)
endif()
if(CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT)
    set(LIBTRACER_THREAD_STACK_BYTES ${CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT})
else()
    set(LIBTRACER_THREAD_STACK_BYTES 3072)
endif()
math(EXPR LIBTRACER_THREAD_STACK_ARENA_BYTES
     "${LIBTRACER_THREAD_STACKS} * (${LIBTRACER_THREAD_STACK_BYTES} + 640)")
# The link I/O pool (#3093): bytes carved off the front of the arena above, behind
# tr::mem::io_source(). Off by default; the early pass binds the Kconfig default, 0.
if(DEFINED CONFIG_LIBTRACER_LINK_IO_BYTES)
    set(LIBTRACER_LINK_IO_BYTES ${CONFIG_LIBTRACER_LINK_IO_BYTES})
else()
    set(LIBTRACER_LINK_IO_BYTES 0)
endif()
# The build-wide copy-or-share hint (#2226). The early pass falls back to the Kconfig default,
# DEFAULT (follow the block source), like the link modules below.
if(CONFIG_LIBTRACER_DEFAULT_SHARE_HINT_COPY)
    set(LIBTRACER_DEFAULT_SHARE_HINT COPY)
elseif(CONFIG_LIBTRACER_DEFAULT_SHARE_HINT_SHARE)
    set(LIBTRACER_DEFAULT_SHARE_HINT SHARE)
else()
    set(LIBTRACER_DEFAULT_SHARE_HINT DEFAULT)
endif()
# Edge-pin announcements (#635) — one index per task that may PUBLISH concurrently. Unlike the
# hazard domain this one is ALWAYS emitted, so it is real static RAM: N * max(padding,
# sizeof(cell_t)) bytes. A cell is the announced pointer PLUS its claimed flag, so it is 8 B on
# rv32 at padding 0 (not 4) — i.e. 64 B at the 8 chosen here, matching the +256 B .bss the
# 32-slot host default costs. A node's publishers are its
# transport-receive tasks plus the app's own; eight covers that with room and stays a rounding
# error against the 896 B the stripe padding costs. Undersizing it is not a correctness problem
# — a task past the bound copies the edge array under the stripe mutex instead, which is what
# every task did before #635.
set(LIBTRACER_EDGE_PIN_SLOTS 8)
# False-sharing padding: DERIVED, not a Kconfig option. A unicore chip (C2/C3/C6/H2, or a
# dual-core built with CONFIG_FREERTOS_UNICORE) has no second core to false-share with, so
# the padding is pure static RAM loss — measured 896 B of .bss for 16 stripes on rv32 -Os.
# Asking the integrator would only invite the wrong answer: the chip already knows.
if(CONFIG_FREERTOS_UNICORE)
    set(LIBTRACER_CACHE_LINE_BYTES 0)
else()
    set(LIBTRACER_CACHE_LINE_BYTES 64)
endif()
# One hart (#2126, ADR-0080 Amendment 1 §2) — DERIVED, like the padding above, but a CORRECTNESS
# fact rather than a RAM one: true makes the QSBR bracket's fences compiler barriers, which is a
# use-after-free on a second core. So it is true only where the build knows there is none, a chip
# built with CONFIG_FREERTOS_UNICORE, and it fails safe to false: in the early expansion pass
# (CONFIG_* undefined) and on the `linux` host target, whose tasks are host threads on however
# many cores the host has. critical_pool.cpp pins the value against sdkconfig.h.
if(CONFIG_FREERTOS_UNICORE AND NOT IDF_TARGET STREQUAL "linux")
    set(LIBTRACER_SINGLE_CORE true)
else()
    set(LIBTRACER_SINGLE_CORE false)
endif()
# Spin-wait safety (#1158, #963.3) — DERIVED from the target, like the padding above, and for
# the same reason: the chip already knows and asking would only invite the wrong answer. FALSE
# on every chip target, because the hazard is priority-preemptive scheduling and not core
# count: a spinner that outranks the lock holder never yields the CPU the holder needs, so on
# an SMP chip whose spinner and holder happen to share a core the wedge is identical to a C6's.
# With this false, mem_pool.hpp refuses to instantiate a synchronized_pool_t over any guard
# declaring `may_spin` and points at tr::mem::critical_pool_t instead — the mistake
# becomes a compile error rather than a task_wdt reset found under load. TRUE on the `linux`
# host target, which has a real preemptive multi-core scheduler. Read from IDF_TARGET, which
# unlike CONFIG_* is defined in BOTH CMake passes, so the early expansion pass renders the same
# value the build pass does.
if(IDF_TARGET STREQUAL "linux")
    set(LIBTRACER_SPIN_WAIT_SAFE true)
else()
    set(LIBTRACER_SPIN_WAIT_SAFE false)
endif()
# The LKV slot (#1618, RFC 0028 §5.5) — DERIVED with the spin-wait fact above, because it is
# the same fact. core refuses any slot that can spin where kSpinWaitSafe is false, so every chip
# target binds `single_writer_slot_t`, whose one wait is an interrupt-masked critical section
# (`tr::critical_guard_t`). The single-writer trait it used to state was removed (#1718).
# The `linux` host target keeps core's default (the same slot over the host mutex guard). The
# guard header includes only FreeRTOS, so including it from the fragment is not a cycle.
if(LIBTRACER_SPIN_WAIT_SAFE)
    set(LIBTRACER_SLOT_INCLUDE "")
    set(LIBTRACER_SLOT_BINDING "")
else()
    set(LIBTRACER_SLOT_INCLUDE "#include \"libtracer/platform/critical_guard.hpp\"\n")
    set(LIBTRACER_SLOT_BINDING
"    using guard_t = tr::critical_guard_t;
    using lkv_slot_t = single_writer_slot_t;
")
endif()
# The blocking primitives (#2454). On a chip target `std::mutex`, `std::condition_variable` and
# `std::shared_mutex` are IDF pthread objects, and the pthread layer takes each one's record and
# FreeRTOS semaphore from the platform heap inside its own code, where the no-heap census of
# libtracer.a cannot see a malloc. Every chip target binds tr::static_sync_t instead, whose
# primitives hold their semaphore inline; check_no_heap.py refuses the pthread entry points by
# name. The `linux` host target keeps core's std_sync_t, as it keeps the host guard. The header
# includes only FreeRTOS and the standard library, so including it from the fragment is not a
# cycle. A single-executor build (CONFIG_LIBTRACER_INLINE_SYNC, #2596) binds the inline block's
# tr::inline_sync_t on any target: no-op locks, which include only the standard library too.
if(CONFIG_LIBTRACER_INLINE_SYNC)
    set(LIBTRACER_SYNC_INCLUDE "#include \"libtracer/platform/inline_sync.hpp\"\n")
    set(LIBTRACER_SYNC_BINDING "    using sync_t = ::tr::inline_sync_t;\n")
elseif(IDF_TARGET STREQUAL "linux")
    set(LIBTRACER_SYNC_INCLUDE "")
    set(LIBTRACER_SYNC_BINDING "")
else()
    set(LIBTRACER_SYNC_INCLUDE "#include \"libtracer/platform/sync.hpp\"\n")
    set(LIBTRACER_SYNC_BINDING "    using sync_t = tr::static_sync_t;\n")
endif()
# Inline fan-out width (#1708) — DERIVED from the target, like the two facts above. Every
# publish reserves `kInlineFanout * sizeof(edge_view_t)` bytes of the publishing task's stack
# for its subscriber snapshot (28 B a view on rv32), whatever the vertex's fan-out. A chip node's
# vertices carry one or two subscribers, so 2 keeps every such publish off the allocator and
# gives the other six slots back: graph_t::fan_out's frame measures 2,128 B at 8 and 608 B at
# 2 (rv32 -Os, GCC 15.2, -fstack-usage, after #1885's wide frame of 8 x kInlineFanout views) on
# every publishing task; a wider fan-out still delivers to every subscriber, from one block of
# the graph's table source past that frame. The `linux` host target keeps
# core's default (8), as it does the slot.
if(IDF_TARGET STREQUAL "linux")
    set(LIBTRACER_INLINE_FANOUT 8)
else()
    set(LIBTRACER_INLINE_FANOUT 2)
endif()
# The two link modules (#1470, #1670). CONFIG_* is undefined in the early requirement-expansion
# pass, so each fallback is its Kconfig DEFAULT — `n` for both since v0.17.0 — and the second
# pass then writes the real value before anything compiles. The TU lists that pair with them
# (self_heal_link.cpp; transport_can.cpp, which `depends on` the bus bool in Kconfig) are
# CONFIG_-gated and read only in that second pass too, so the fragment and the TU list agree
# whenever anything is compiled; `self_heal_link.cpp` and `transport_can.cpp` each
# static_assert their member if they ever did not.
if(CONFIG_LIBTRACER_SELF_HEAL_LINKS)
    set(LIBTRACER_SELF_HEAL_LINKS true)
else()
    set(LIBTRACER_SELF_HEAL_LINKS false)
endif()
if(CONFIG_LIBTRACER_BUS_LINKS)
    set(LIBTRACER_BUS_LINKS true)
else()
    set(LIBTRACER_BUS_LINKS false)
endif()
# Creation hooks (RFC-0030 §7.2, #2000): off by default (§18 Q5), and the early pass falls
# back to that default like the two link modules above.
if(CONFIG_LIBTRACER_CREATION_HOOKS)
    set(LIBTRACER_CREATION_HOOKS true)
else()
    set(LIBTRACER_CREATION_HOOKS false)
endif()
# The bench instrumentation counters (#1664, #3185): off by default, the same early-pass
# fallback. Only a bench image such as examples/delivery_bench turns them on.
if(CONFIG_LIBTRACER_INSTRUMENT_COUNTERS)
    set(LIBTRACER_INSTRUMENT_COUNTERS true)
else()
    set(LIBTRACER_INSTRUMENT_COUNTERS false)
endif()
# The session-admission seam (#1841): off by default, the same early-pass fallback.
if(CONFIG_LIBTRACER_SESSION_ADMISSION)
    set(LIBTRACER_SESSION_ADMISSION true)
else()
    set(LIBTRACER_SESSION_ADMISSION false)
endif()
# How many lasting names a listener keeps (#3513): 0, closed out, on the early pass.
if(DEFINED CONFIG_LIBTRACER_LASTING_NAMES)
    set(LIBTRACER_LASTING_NAMES ${CONFIG_LIBTRACER_LASTING_NAMES})
else()
    set(LIBTRACER_LASTING_NAMES 0)
endif()
# What a WebSocket server session that has not been admitted yet may assemble as one message.
# Absent — the early pass, or a build without the WS server — binds the core default.
if(DEFINED CONFIG_LIBTRACER_WS_SERVER_PENDING_MAX_MESSAGE)
    set(LIBTRACER_WS_PENDING_MAX_MESSAGE ${CONFIG_LIBTRACER_WS_SERVER_PENDING_MAX_MESSAGE})
    set(LIBTRACER_WS_AUTH_WINDOW_MS ${CONFIG_LIBTRACER_WS_SERVER_AUTH_WINDOW_MS})
    set(LIBTRACER_WS_REQUEST_WINDOW_MS ${CONFIG_LIBTRACER_WS_SERVER_REQUEST_WINDOW_MS})
else()
    set(LIBTRACER_WS_PENDING_MAX_MESSAGE 4096)
    set(LIBTRACER_WS_AUTH_WINDOW_MS 10000)
    set(LIBTRACER_WS_REQUEST_WINDOW_MS 5000)
endif()
# A close code for an upgrade refused past max_sockets (#3414): off by default, the same
# early-pass fallback.
if(CONFIG_LIBTRACER_WS_SERVER_BUSY_UPGRADE)
    set(LIBTRACER_WS_BUSY_UPGRADE true)
else()
    set(LIBTRACER_WS_BUSY_UPGRADE false)
endif()
# The Noise link over a WebSocket (#2296): off by default, the same early-pass fallback.
if(CONFIG_LIBTRACER_WS_SEAL)
    set(LIBTRACER_WS_SEAL true)
else()
    set(LIBTRACER_WS_SEAL false)
endif()
# The router's per-frame observer (#2595, completing #2580). It is an APPLICATION type, so it
# is not a Kconfig option: the application names the header that defines it and the type,
# as two plain CMake variables set in its project CMakeLists.txt before project() (or with
# `idf.py -D`). The fragment includes the header by its ABSOLUTE path (a relative one is taken
# from the project directory), so no include directory has to be added for it: every TU that
# includes config.hpp, the component's fwd_router.cpp among them, reaches the header through
# the fragment, and the header's own quoted includes resolve from its own directory. Unset,
# both strings stay empty and the fragment is byte-for-byte what it was before the knob:
# no include and the no-op default. fwd_router.hpp still checks the bound type against the
# `tr::net::frame_observer` concept.
set(LIBTRACER_FRAME_OBSERVER_INCLUDE "")
set(LIBTRACER_FRAME_OBSERVER_BINDING "")
if(LIBTRACER_FRAME_OBSERVER_HEADER OR LIBTRACER_FRAME_OBSERVER_TYPE)
    if(NOT LIBTRACER_FRAME_OBSERVER_HEADER OR NOT LIBTRACER_FRAME_OBSERVER_TYPE)
        message(FATAL_ERROR "libtracer: set both LIBTRACER_FRAME_OBSERVER_HEADER and "
                            "LIBTRACER_FRAME_OBSERVER_TYPE, or neither (#2595).")
    endif()
    get_filename_component(LIBTRACER_FRAME_OBSERVER_PATH "${LIBTRACER_FRAME_OBSERVER_HEADER}"
                           ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    set(LIBTRACER_FRAME_OBSERVER_INCLUDE "#include \"${LIBTRACER_FRAME_OBSERVER_PATH}\"\n")
    set(LIBTRACER_FRAME_OBSERVER_BINDING
        "    using frame_observer_t = ${LIBTRACER_FRAME_OBSERVER_TYPE};\n")
endif()
# The hot path in IRAM (#3288): one linker fragment per group the build places, and the knob that
# gives the QSBR entry the one definition a fragment needs. All off by default: no fragment is
# registered and the generated configuration is byte for byte the one without the option.
set(LIBTRACER_IRAM_BINDING "")
set(LIBTRACER_LDFRAGMENTS "")
if(CONFIG_LIBTRACER_IRAM_DELIVERY)
    list(APPEND LIBTRACER_LDFRAGMENTS "iram/delivery.lf")
    set(LIBTRACER_IRAM_BINDING "    static constexpr bool kHotPathIram = true;\n")
endif()
if(CONFIG_LIBTRACER_IRAM_ROUTER)
    list(APPEND LIBTRACER_LDFRAGMENTS "iram/router.lf")
endif()
if(CONFIG_LIBTRACER_IRAM_UDP)
    list(APPEND LIBTRACER_LDFRAGMENTS "iram/udp.lf")
endif()
set(LIBTRACER_CONFIG_OVERRIDE_PATH
    "${CMAKE_CURRENT_BINARY_DIR}/generated/include/libtracer/config_override.hpp")
set(LIBTRACER_CONFIG_OVERRIDE_TEXT
"/**
 * @file
 * @brief GENERATED — this ESP-IDF build's configuration as an override fragment (ADR-0068).
 *
 * Written by cpp/platform/esp-idf/libtracer/CMakeLists.txt from the component's Kconfig
 * values and the chip facts above it. Do not edit; do not add a knob here that is not also
 * a tr::graph::default_config_t member in cpp/core/include/libtracer/core/config.hpp.
 */
#pragma once

#include <cstddef>
#include <cstdint>
${LIBTRACER_SLOT_INCLUDE}${LIBTRACER_SYNC_INCLUDE}${LIBTRACER_FRAME_OBSERVER_INCLUDE}
namespace tr::graph {

/** @brief Core's defaults with this component's Kconfig and chip-derived knobs applied. */
struct esp_config_t : default_config_t {
    static constexpr std::size_t kVertexLockStripes = ${LIBTRACER_VERTEX_LOCK_STRIPES};
    static constexpr std::size_t kParkStripes = ${LIBTRACER_PARK_STRIPES};
    static constexpr std::size_t kCacheLineBytes = ${LIBTRACER_CACHE_LINE_BYTES};
    static constexpr std::size_t kEdgePinSlots = ${LIBTRACER_EDGE_PIN_SLOTS};
    static constexpr std::size_t kInlineFanout = ${LIBTRACER_INLINE_FANOUT};
    static constexpr bool kSpinWaitSafe = ${LIBTRACER_SPIN_WAIT_SAFE};
    static constexpr bool kSingleCore = ${LIBTRACER_SINGLE_CORE};
    static constexpr bool kBusLinks = ${LIBTRACER_BUS_LINKS};
    static constexpr bool kSelfHealLinks = ${LIBTRACER_SELF_HEAL_LINKS};
    static constexpr bool kCreationHooks = ${LIBTRACER_CREATION_HOOKS};
    static constexpr bool kInstrumentCounters = ${LIBTRACER_INSTRUMENT_COUNTERS};
    static constexpr bool kSessionAdmission = ${LIBTRACER_SESSION_ADMISSION};
    static constexpr std::size_t kLastingNames = ${LIBTRACER_LASTING_NAMES};
    static constexpr std::uint8_t kReadBudget = ${LIBTRACER_READ_BUDGET};
    static constexpr bool kListedWaitSources = ${LIBTRACER_LISTED_WAIT_SOURCES};
    static constexpr std::size_t kWsPendingMaxMessage = ${LIBTRACER_WS_PENDING_MAX_MESSAGE};
    static constexpr std::uint64_t kWsAuthWindow = ${LIBTRACER_WS_AUTH_WINDOW_MS};
    static constexpr std::uint64_t kWsRequestWindow = ${LIBTRACER_WS_REQUEST_WINDOW_MS};
    static constexpr bool kWsBusyUpgrade = ${LIBTRACER_WS_BUSY_UPGRADE};
    static constexpr bool kWsSeal = ${LIBTRACER_WS_SEAL};
    static constexpr bool kSlabPool = false;
    static constexpr std::size_t kArenaBytes = ${LIBTRACER_ARENA_BYTES};
    static constexpr std::size_t kRxMaxSegment = ${LIBTRACER_RX_MAX_SEGMENT};
    static constexpr bool kCxxExceptions = ${LIBTRACER_CXX_EXCEPTIONS};
    static constexpr std::size_t kParkEntries = ${LIBTRACER_PARK_ENTRIES};
    static constexpr std::size_t kThreadStackArenaBytes = ${LIBTRACER_THREAD_STACK_ARENA_BYTES};
    static constexpr std::size_t kLinkIoBytes = ${LIBTRACER_LINK_IO_BYTES};
    static constexpr share_hint_t kDefaultShareHint = share_hint_t::${LIBTRACER_DEFAULT_SHARE_HINT};
${LIBTRACER_IRAM_BINDING}${LIBTRACER_SLOT_BINDING}${LIBTRACER_SYNC_BINDING}${LIBTRACER_FRAME_OBSERVER_BINDING}};

using config_t = esp_config_t;

}  // namespace tr::graph
")
# Write only when the bytes actually change. `configure_file` gave that for free and this
# component reconfigures often (menuconfig, and the two-pass component expansion runs this
# block twice per configure); an unconditional file(WRITE) would touch the header every time
# and rebuild every TU that includes it, which is all of them.
set(LIBTRACER_CONFIG_OVERRIDE_PREV "")
if(EXISTS "${LIBTRACER_CONFIG_OVERRIDE_PATH}")
    file(READ "${LIBTRACER_CONFIG_OVERRIDE_PATH}" LIBTRACER_CONFIG_OVERRIDE_PREV)
endif()
if(NOT LIBTRACER_CONFIG_OVERRIDE_PREV STREQUAL LIBTRACER_CONFIG_OVERRIDE_TEXT)
    file(WRITE "${LIBTRACER_CONFIG_OVERRIDE_PATH}" "${LIBTRACER_CONFIG_OVERRIDE_TEXT}")
endif()

# Ed25519 verify on the psa backend: the psa-crypto block's vendored Monocypher 4.0.2, since
# mbedTLS has none (maintainer decision 2026-12-25, #1995). Kept for #1995's verify; nothing in
# the Noise link calls it. The linker keeps only what an app calls.
if(CONFIG_LIBTRACER_NOISE_CRYPTO_PSA)
    list(APPEND LIBTRACER_SRCS
        "${LIBTRACER_ROOT}/platform/blocks/psa-crypto/vendor/monocypher/monocypher.c"
        "${LIBTRACER_ROOT}/platform/blocks/psa-crypto/vendor/monocypher/monocypher-ed25519.c")
    # Vendored and unmodified: its warnings are upstream's, not an error of this build.
    set_source_files_properties(
        "${LIBTRACER_ROOT}/platform/blocks/psa-crypto/vendor/monocypher/monocypher.c"
        "${LIBTRACER_ROOT}/platform/blocks/psa-crypto/vendor/monocypher/monocypher-ed25519.c"
        PROPERTIES COMPILE_OPTIONS "-Wno-error")
endif()

idf_component_register(
    SRCS ${LIBTRACER_SRCS}
    INCLUDE_DIRS
        "${CMAKE_CURRENT_BINARY_DIR}/generated/include"
        "${LIBTRACER_ROOT}/core/include"
        "${LIBTRACER_ROOT}/links/common/include"
        # The link modules (#3254), each its own folder; a module this component does not
        # compile is only a header folder nobody includes.
        "${LIBTRACER_ROOT}/links/tcp/include"
        "${LIBTRACER_ROOT}/links/udp/include"
        "${LIBTRACER_ROOT}/links/http/include"
        "${LIBTRACER_ROOT}/links/ws/include"
        "${LIBTRACER_ROOT}/links/can/include"
        "${LIBTRACER_ROOT}/links/noise/include"
        # The CWT verifier policy module (#1995), header-only, over the Noise crypto backend.
        "${LIBTRACER_ROOT}/policies/cwt/include"
        # The seams core and the links include (#3253), as the esp-idf platform composes them
        # (#3256): on a chip the FreeRTOS block's sync and thread_id, the posix-sockets block's
        # socket and wait, which lwIP answers, and the platform's own critical guard and pool
        # and twai module; on `linux` the linux platform's execution seams.
        ${LIBTRACER_PLATFORM_INCLUDE_DIRS}
    PRIV_INCLUDE_DIRS ${LIBTRACER_PRIV_INCLUDE_DIRS}
    REQUIRES ${LIBTRACER_REQUIRES}
    PRIV_REQUIRES ${LIBTRACER_PRIV_REQUIRES}
    LDFRAGMENTS ${LIBTRACER_LDFRAGMENTS}
)

# pthread is a PRIVATE requirement, not a public (REQUIRES) one. CORE's public
# headers expose only libstdc++ headers (<atomic>, <mutex>, <shared_mutex>,
# <thread>) — never ESP-IDF's <pthread.h> — so the component does not propagate a
# pthread dependency to its dependents. (Scoped to `cpp/core/` deliberately: the
# platform's twai header DOES expose IDF types, which is why esp_driver_twai is
# a REQUIRES above — #963. The pthread claim is unaffected by that.) The pthread symbols
# (pthread_create, etc.) are pulled in by libstdc++'s gthread threading, which
# the *.cpp objects need at link time; that's exactly what PRIV_REQUIRES models.
# (The old `REQUIRES pthread` over-declared it as a public dependency.)

# libtracer's core is C++23. ESP-IDF compiles component sources with the project's
# C++ standard; pin it here so the component is correct regardless of project default.
target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_23)
# The Noise link's crypto backend (#2072). Header-only, so the option adds no source: it
# defines the backend for every includer and passes mbedtls on as a public requirement. A
# requirement cannot depend on Kconfig in IDF's early expansion pass, so this is an OPTIONAL
# one: it applies when mbedtls is in the build, and an app whose build has no other user of
# mbedtls adds `REQUIRES mbedtls` itself.
if(CONFIG_LIBTRACER_NOISE_CRYPTO_PSA)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC LIBTRACER_NOISE_CRYPTO_PSA=1)
    # The psa-crypto block answers the crypto seam, libtracer/platform/crypto.hpp (#3253).
    target_include_directories(${COMPONENT_LIB} PUBLIC "${LIBTRACER_PLATFORM_CRYPTO_DIR_psa}")
    target_include_directories(${COMPONENT_LIB} SYSTEM PUBLIC
        "${LIBTRACER_ROOT}/platform/blocks/psa-crypto/vendor/monocypher")
    idf_component_optional_requires(PUBLIC mbedtls)
endif()

# -Werror=switch, mirroring cpp/core/CMakeLists.txt — the SAME core sources compile here, and the
# hand-written maps out of closed enums (status_t -> wire::err_t at the L4->wire cast point,
# status_t -> its wire name) have no `default:` label and no fall-through tail, so an unmapped
# enumerator must be a red build wherever those TUs are compiled (#876). Set explicitly rather
# than inherited: a project's warning level is the project's business, and IDF promotes
# warnings to errors only under CONFIG_COMPILER_WARN_WRITE_STRINGS-style opt-ins and its own CI
# flag — this guarantee cannot be left to the consumer's build settings. PRIVATE, so a
# dependent component's switches are untouched.
target_compile_options(${COMPONENT_LIB} PRIVATE -Werror=switch)

# The vertex lock-stripe count (CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES, see Kconfig) now
# rides the generated config.hpp above — it reaches every TU as the ordinary constexpr
# `tr::graph::kVertexLockStripes` through ONE shared header, so the old PUBLIC compile
# definition (and the ODR essay that justified it) is gone (ADR-0068).

# Ship the component archive as `libtracer.a`, not the double-prefixed
# `liblibtracer.a` that ESP-IDF's `lib${COMPONENT_NAME}.a` convention produces for
# a component literally named `libtracer`. This only renames the output file; the
# component NAME stays `libtracer` (so `REQUIRES libtracer`, the idf_component.yml
# registry entry, and the docs are all unchanged) and IDF links by CMake target,
# not by archive file name, so nothing in the link graph is affected. The
# esp-idf-size footprint report matches the archive by the substring `libtracer`
# (tools/esp_size_gate.py --component-pattern), which still hits `libtracer.a`.
set_target_properties(${COMPONENT_LIB} PROPERTIES OUTPUT_NAME tracer)
