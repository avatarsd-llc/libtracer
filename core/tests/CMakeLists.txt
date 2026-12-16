# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The conformance vectors reach the tests at RUN time (#2990): every test below gets
# LIBTRACER_VECTORS_DIR in its ctest ENVIRONMENT (the block above the timeout default at
# the end of this file), and test_vectors.hpp reads it. A compile definition would put the
# checkout's absolute path into each object, so a build from another directory could never
# hit the compiler cache.
set(LIBTRACER_VECTORS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/conformance/vectors/v1")

function(libtracer_test_warnings tgt)
    if(MSVC)
        target_compile_options(${tgt} PRIVATE /W4)
    else()
        target_compile_options(${tgt} PRIVATE -Wall -Wextra)
    endif()
endfunction()

# MODULE GATING (#1293). core/CMakeLists.txt compiles the net/routing plane and each
# transport only when its option is ON, so a test target that NAMES a symbol from one of
# those TUs must be gated on the SAME option — otherwise the minimal module set
# (NET_PLANE=OFF plus every transport OFF) configures and compiles the library and then
# fails to LINK its tests. The guards below are target-level on purpose: a test either
# belongs to a module set or it does not, and an in-source #ifdef would hide which.
#
# The conditions mirror the library's own: `tr::net::stream_endpoint_t` and the rest of
# posix_endpoint.cpp are compiled when ANY socket transport is on, so the few tests that
# exercise that shared scaffold directly (rather than one transport) gate on this.
if(LIBTRACER_TRANSPORT_TCP OR LIBTRACER_TRANSPORT_UDP OR LIBTRACER_TRANSPORT_WS)
    set(LIBTRACER_ANY_SOCKET_TRANSPORT ON)
else()
    set(LIBTRACER_ANY_SOCKET_TRANSPORT OFF)
endif()

# Low-level primitive — little-endian (de)serialization (byteorder.hpp).
add_executable(byteorder_test byteorder_test.cpp)
target_link_libraries(byteorder_test PRIVATE libtracer)
libtracer_test_warnings(byteorder_test)
add_test(NAME byteorder COMMAND byteorder_test)

# The view / caller-storage spellings of the public API (#1781): byte-identical to the std
# spellings they replace, refused by value over a refusing source.
add_executable(public_api_views_test public_api_views_test.cpp)
target_link_libraries(public_api_views_test PRIVATE libtracer)
libtracer_test_warnings(public_api_views_test)
add_test(NAME public_api_views COMMAND public_api_views_test)

# The RFC-0002 protocol error registry (error.hpp) — every code's path, severity and
# disposition against the reference registry table, row by row.
add_executable(error_registry_test error_registry_test.cpp)
target_link_libraries(error_registry_test PRIVATE libtracer)
libtracer_test_warnings(error_registry_test)
add_test(NAME error_registry COMMAND error_registry_test)
# The heap-free stored callable (inline_fn.hpp, #1671): its run-time contract, plus
# two negative-compile entries. Each compiles inline_fn_reject.cpp with one case
# macro and passes only on the matching static_assert text, so an oversized or
# resource-owning callable is proven to fail to compile rather than fall back.
add_executable(inline_fn_test inline_fn_test.cpp)
target_link_libraries(inline_fn_test PRIVATE libtracer)
libtracer_test_warnings(inline_fn_test)
add_test(NAME inline_fn COMMAND inline_fn_test)
foreach(_case OVERSIZE OWNING)
    add_test(NAME inline_fn_reject_${_case}
             COMMAND ${CMAKE_CXX_COMPILER} -std=c++23 -fsyntax-only
                     -I${PROJECT_SOURCE_DIR}/include -DINLINE_FN_REJECT_${_case}
                     ${CMAKE_CURRENT_SOURCE_DIR}/inline_fn_reject.cpp)
endforeach()
set_tests_properties(inline_fn_reject_OVERSIZE PROPERTIES
    PASS_REGULAR_EXPRESSION "inline_fn_t: callable exceeds the inline capacity")
set_tests_properties(inline_fn_reject_OWNING PROPERTIES
    PASS_REGULAR_EXPRESSION "inline_fn_t: callable must be trivially copyable")

# The nothrow control-plane block seam (mem_source.hpp, #551) — its contract, the
# structural "not a memory_resource" assertions the ruling rests on, and the
# appended graph_t parameter's zero-diff promise.
add_executable(mem_source_test mem_source_test.cpp)
target_link_libraries(mem_source_test PRIVATE libtracer)
libtracer_test_warnings(mem_source_test)
add_test(NAME mem_source COMMAND mem_source_test)

# The core container set (#1776, ADR-0083 Decisions 2 and 9): block_array_t, string_t,
# sorted_map_t and function_ref_t, each grown against a source that refuses its Nth request.
# Built WITHOUT exceptions: a refusal must come back as a value, never need a throw. So its
# config binds kCxxExceptions = false (no_exceptions/, ahead of every other include, a CI
# preset's included), and heap_source_t takes the C allocation functions: the one host leg
# where that arm runs. It is header-only and links no libtracer objects, which are built
# with the default `true`, so no heap draw in it can pair with the other arm's free.
add_executable(core_containers_test core_containers_test.cpp)
target_include_directories(core_containers_test BEFORE PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/no_exceptions
    $<TARGET_PROPERTY:libtracer,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_features(core_containers_test PRIVATE cxx_std_23)
target_compile_options(core_containers_test PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-exceptions>)
libtracer_test_warnings(core_containers_test)
add_test(NAME core_containers COMMAND core_containers_test)
# Its heap_source_t case asks for a block no heap can serve and expects a null back; a
# sanitizer's allocator would report that request instead of returning null.
set_tests_properties(core_containers PROPERTIES ENVIRONMENT
    "ASAN_OPTIONS=allocator_may_return_null=1;TSAN_OPTIONS=allocator_may_return_null=1")

# The std::pmr ADAPTER over the block seam (mem_source_pmr.hpp, #873) — the one direction
# ADR-0079 leaves std::pmr alive in: block_source_t -> std::pmr::memory_resource. Pins the
# pass-through, the sized+aligned release round-trip that makes a pool_source_t RECYCLE
# under it, the family-5 consumer (can_reassembly_t, whose refcounted view_t map cannot be
# retyped to block_array_t), and the adapter's throwing boundary.
#
# THE ABLATION, run by hand (deliberately not an add_test — it is a build-flag variant, and
# an add_test that is expected to FAIL is a green nobody reads):
#   g++ -std=c++23 -O2 -DLIBTRACER_ABLATE_PMR_ADAPTER -I core/include -I core/tests \
#       core/tests/mem_source_pmr_test.cpp core/src/mem_source.cpp core/src/mem_heap.cpp \
#       core/src/backend_set.cpp core/src/mem_pool.cpp core/src/rope.cpp -o ablate_pmr
# (Only these TUs — core/src/*.cpp would drag in the msquic-dependent transports.)
# Ablated, the containers sit on std::pmr::new_delete_resource() and sections 2/3/4/5 go
# RED — 6 failures, because the injected source serves nothing (`allocs_ > 0`, the
# alignment witness, and both `pool.used() > 0` claims all fail). Unablated the same binary
# reports ALL PASS.
add_executable(mem_source_pmr_test mem_source_pmr_test.cpp)
target_link_libraries(mem_source_pmr_test PRIVATE libtracer)
libtracer_test_warnings(mem_source_pmr_test)
add_test(NAME mem_source_pmr COMMAND mem_source_pmr_test)

# The bounded RECYCLING source (pool_source_t, #597) — the long-lived-seam gap that
# heap_source (unbounded) and bump_source (never recycles) between them left open.
add_executable(mem_pool_source_test mem_pool_source_test.cpp)
target_link_libraries(mem_pool_source_test PRIVATE libtracer)
libtracer_test_warnings(mem_pool_source_test)
add_test(NAME mem_pool_source COMMAND mem_pool_source_test)

# u32-length-prefix stream reassembler (length_prefix_framer.hpp) — the extracted
# transport_quic/webtransport RX state machine, tested without a live connection.
add_executable(length_prefix_framer_test length_prefix_framer_test.cpp)
target_link_libraries(length_prefix_framer_test PRIVATE libtracer)
libtracer_test_warnings(length_prefix_framer_test)
add_test(NAME length_prefix_framer COMMAND length_prefix_framer_test)

if(LIBTRACER_NET_PLANE)
    # FWD offset-dispatch frame view (fwd_frame_view.hpp) — the extracted fwd_router
    # forward-plane cluster, tested directly over hand-built frames (span + rope
    # cursors): dst-seg / op / control peeks, the shrunk-dst/grown-src head rebuild
    # proved byte-exact vs a reference re-encode, and malformed rejects.
    add_executable(fwd_frame_view_test fwd_frame_view_test.cpp)
    target_link_libraries(fwd_frame_view_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_frame_view_test)
    add_test(NAME fwd_frame_view COMMAND fwd_frame_view_test)
endif()

# The shared SPEC-config SETTINGS walk (config_reader.hpp) — the pair-consuming scan
# every transport config parser funnels through (#927): the value-read-as-a-key hijack
# vectors, the forward-compat tolerance that must SURVIVE the fix (the opposite ruling
# from the ACL parse), and the representative per-kind configs pinned unchanged.
add_executable(config_reader_test config_reader_test.cpp)
target_link_libraries(config_reader_test PRIVATE libtracer)
libtracer_test_warnings(config_reader_test)
add_test(NAME config_reader COMMAND config_reader_test)
# Pins the shared #995 walk-parity vector on the reader.

# Canonical-key NAME navigation (key_view.hpp) — the locus the graph walks funnel through.
add_executable(key_view_test key_view_test.cpp)
target_link_libraries(key_view_test PRIVATE libtracer)
libtracer_test_warnings(key_view_test)
add_test(NAME key_view COMMAND key_view_test)

# Path parsing / validation — reserved chars, limits, field tail (reference/03).
# Reads the shared path/path-reserved-brackets vector (#996).
add_executable(path_test path_test.cpp)
target_link_libraries(path_test PRIVATE libtracer)
libtracer_test_warnings(path_test)
add_test(NAME path COMMAND path_test)

if(LIBTRACER_NET_PLANE)
    # PATH_REF (0x14) codec — the bound-path envelope, element layout, count bound and
    # the structural rejects (RFC-0024 §4), plus the published vectors pinned against
    # the builder.
    # RFC-0024 car 2 — what a PATH_REF MEANS: the node-scoped slot index, the mint exchange,
    # and every way a bound path is refused rather than mis-routed.
    add_executable(bound_path_test bound_path_test.cpp)
    target_link_libraries(bound_path_test PRIVATE libtracer)
    libtracer_test_warnings(bound_path_test)
    add_test(NAME bound_path COMMAND bound_path_test)
endif()

if(LIBTRACER_NET_PLANE)
    # RFC-0024 car 3 — the FORWARDER hop and the origin-side bind, over a three-node
    # loopback chain with production `/net:children[]` wiring.
    add_executable(bound_forward_test bound_forward_test.cpp)
    target_link_libraries(bound_forward_test PRIVATE libtracer)
    libtracer_test_warnings(bound_forward_test)
    add_test(NAME bound_forward COMMAND bound_forward_test)
endif()

add_executable(path_ref_test path_ref_test.cpp)
target_link_libraries(path_ref_test PRIVATE libtracer)
libtracer_test_warnings(path_ref_test)
add_test(NAME path_ref COMMAND path_ref_test)

if(LIBTRACER_NET_PLANE)
    # The shared PAIR header (#1700): sentinels that the vertex slot, the path-ref element and
    # the PAIR element are one type, and that the peer handle stays a distinct one over it.
    add_executable(pair_test pair_test.cpp)
    target_link_libraries(pair_test PRIVATE libtracer)
    libtracer_test_warnings(pair_test)
    add_test(NAME pair COMMAND pair_test)

    # RFC-0029 slice S1 — the PAIR element and the per-hop arm that consumes it, bound against
    # the production `fwd_router_t` + `op_resolver_t` wiring (the harness routes nothing).
    add_executable(path_pair_test path_pair_test.cpp)
    target_link_libraries(path_pair_test PRIVATE libtracer)
    libtracer_test_warnings(path_pair_test)
    add_test(NAME path_pair COMMAND path_pair_test)
endif()

# The wire grammar's total-encoded-size bound (grammar.hpp, #921) — pinned at
# 32-bit-`size_t` width, because the truncation it closes is unreachable at the
# host's 64-bit width and a host-only vector would be a vacuous guard.
add_executable(grammar_bounds_test grammar_bounds_test.cpp)
target_link_libraries(grammar_bounds_test PRIVATE libtracer)
libtracer_test_warnings(grammar_bounds_test)
add_test(NAME grammar_bounds COMMAND grammar_bounds_test)

# Frame codec — nesting depth cap / iterative-parse contract (reference/01).
add_executable(frame_test frame_test.cpp)
target_link_libraries(frame_test PRIVATE libtracer)
libtracer_test_warnings(frame_test)
add_test(NAME frame COMMAND frame_test)

# Both software CRC-32C folds (one table and slice-by-8) against the compile-time Sarwate CRC,
# called directly so the hardware path never stands in for them (#2116).
add_executable(crc_soft_test crc_soft_test.cpp)
target_link_libraries(crc_soft_test PRIVATE libtracer)
libtracer_test_warnings(crc_soft_test)
add_test(NAME crc_soft COMMAND crc_soft_test)

add_executable(rope_test rope_test.cpp)
target_link_libraries(rope_test PRIVATE libtracer)
libtracer_test_warnings(rope_test)
add_test(NAME rope COMMAND rope_test)

# rope_cursor_t bounds preconditions (#916) — the debug-assert parity with
# view_t::subview. The asserts are debug-only, so this TU forces NDEBUG off and
# observes each abort in a forked child; POSIX-only (fork/waitpid).
if(UNIX)
    add_executable(rope_cursor_assert_test rope_cursor_assert_test.cpp)
    target_link_libraries(rope_cursor_assert_test PRIVATE libtracer)
    libtracer_test_warnings(rope_cursor_assert_test)
    add_test(NAME rope_cursor_assert COMMAND rope_cursor_assert_test)
endif()

# The RELEASE half of the same contract (#986): the clamp-and-latch that survives
# NDEBUG, which the assert test above cannot speak for. The TU defines NDEBUG itself
# (before any include) so it holds under every CMAKE_BUILD_TYPE, and this target adds
# it again so the intent is visible in the build graph rather than only in the source.
add_executable(rope_cursor_release_guard_test rope_cursor_release_guard_test.cpp)
target_link_libraries(rope_cursor_release_guard_test PRIVATE libtracer)
target_compile_definitions(rope_cursor_release_guard_test PRIVATE NDEBUG)
libtracer_test_warnings(rope_cursor_release_guard_test)
add_test(NAME rope_cursor_release_guard COMMAND rope_cursor_release_guard_test)

add_executable(rope_decode_test rope_decode_test.cpp)
target_link_libraries(rope_decode_test PRIVATE libtracer)
libtracer_test_warnings(rope_decode_test)
add_test(NAME rope_decode COMMAND rope_decode_test)

add_executable(tlv_view_test tlv_view_test.cpp)
target_link_libraries(tlv_view_test PRIVATE libtracer)
libtracer_test_warnings(tlv_view_test)
add_test(NAME tlv_view COMMAND tlv_view_test)

add_executable(rope_decode_fuzz_test rope_decode_fuzz_test.cpp)
target_link_libraries(rope_decode_fuzz_test PRIVATE libtracer)
libtracer_test_warnings(rope_decode_fuzz_test)
add_test(NAME rope_decode_fuzz COMMAND rope_decode_fuzz_test)

# #54 — transport_ws RFC 6455 protocol layer (handshake key + frame codec; header-only).
add_executable(ws_test ws_test.cpp)
target_link_libraries(ws_test PRIVATE libtracer)
libtracer_test_warnings(ws_test)
add_test(NAME ws COMMAND ws_test)

# #2483 — ws_assembler_t, the one RFC 6455 reassembly (header-only), pinned by one table.
add_executable(ws_assembler_test ws_assembler_test.cpp)
target_link_libraries(ws_assembler_test PRIVATE libtracer)
libtracer_test_warnings(ws_assembler_test)
add_test(NAME ws_assembler COMMAND ws_assembler_test)

# #2484 — ws_framing_t (header-only), the one set of RFC 6455 receive rules, framing a raw
# stream through frame_ingress_t::read_with one single-buffer read at a time, cut at every size.
add_executable(ws_framing_test ws_framing_test.cpp)
target_link_libraries(ws_framing_test PRIVATE libtracer)
libtracer_test_warnings(ws_framing_test)
add_test(NAME ws_framing COMMAND ws_framing_test)

# #55 — transport_can pure framing layer (29-bit ID codec, can_framing,
# can_reassembly, the CAN transport's own advertise codec; no SocketCAN). Links libtracer for heap_alloc.
add_executable(can_frames_test can_frames_test.cpp)
target_link_libraries(can_frames_test PRIVATE libtracer)
libtracer_test_warnings(can_frames_test)
add_test(NAME can_frames COMMAND can_frames_test)

if(LIBTRACER_TRANSPORT_CAN)
    # #55 (increment 2) — transport_can SocketCAN binding, exercised over an in-memory
    # fake link (no kernel CAN needed; the real vcan path runs in the can-vcan-e2e CI job).
    add_executable(transport_can_test transport_can_test.cpp)
    target_link_libraries(transport_can_test PRIVATE libtracer)
    libtracer_test_warnings(transport_can_test)
    add_test(NAME transport_can COMMAND transport_can_test)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_CAN AND LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_UDP AND LIBTRACER_TRANSPORT_WS)
    # #848 — the transport EGRESS framing path soft-fails: a refusing allocator yields a
    # DROPPED FRAME AND A LIVE NODE (never abort()), across ws / tcp / udp / can, plus the
    # RFC 6455 §5.5 control-frame rules that make the PONG unfailable. This TU overrides the
    # global operator new with a fail-the-k-th-allocation injector, so it must stay its OWN
    # executable (the override is process-wide).
    add_executable(transport_alloc_softfail_test transport_alloc_softfail_test.cpp)
    target_link_libraries(transport_alloc_softfail_test PRIVATE libtracer)
    libtracer_test_warnings(transport_alloc_softfail_test)
    add_test(NAME transport_alloc_softfail COMMAND transport_alloc_softfail_test)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_WS)
    # #2156 — the per-link base RAM ratchet: an idle stream server's draw from its injected
    # seam, pinned, so link growth fails a test on every leg instead of a warn-mode bench row.
    add_executable(link_base_ram_test link_base_ram_test.cpp)
    target_link_libraries(link_base_ram_test PRIVATE libtracer)
    libtracer_test_warnings(link_base_ram_test)
    add_test(NAME link_base_ram COMMAND link_base_ram_test)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_UDP AND LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_WS)
    # #2574 — the node-wide link memory default: a SPEC-created udp, tcp or ws link draws its
    # io, state and stack from the default the transport vertex was given, else the net pool.
    add_executable(link_memory_default_test link_memory_default_test.cpp)
    target_link_libraries(link_memory_default_test PRIVATE libtracer)
    libtracer_test_warnings(link_memory_default_test)
    add_test(NAME link_memory_default COMMAND link_memory_default_test)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_UDP AND LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_WS)
    # #2751 — a link's teardown never waits for one of its callbacks while holding a lock that
    # callback can take, and a link removed from its own callback leaves no thread behind.
    add_executable(link_teardown_wait_test link_teardown_wait_test.cpp)
    target_link_libraries(link_teardown_wait_test PRIVATE libtracer)
    libtracer_test_warnings(link_teardown_wait_test)
    add_test(NAME link_teardown_wait COMMAND link_teardown_wait_test)

    # #2813 — the one teardown table (link_teardown_table.hpp) over every host socket link, on
    # its own thread and on a node wait module: shut_down never waits, the destructor joins.
    add_executable(link_teardown_table_test link_teardown_table_test.cpp)
    target_link_libraries(link_teardown_table_test PRIVATE libtracer)
    # Row 5 holds the link's own socket reads and accepts (the test's io_watch_t).
    target_link_options(link_teardown_table_test PRIVATE "-Wl,--wrap=recvmsg" "-Wl,--wrap=recv"
        "-Wl,--wrap=accept")
    libtracer_test_warnings(link_teardown_table_test)
    add_test(NAME link_teardown_table COMMAND link_teardown_table_test)

    # #2147 slice 3 — the node's wait module through the transport vertex: a SPEC-created udp,
    # tcp or ws link puts its sockets on the module the vertex was given and spawns no thread.
    add_executable(node_wait_module_test node_wait_module_test.cpp)
    target_link_libraries(node_wait_module_test PRIVATE libtracer)
    libtracer_test_warnings(node_wait_module_test)
    add_test(NAME node_wait_module COMMAND node_wait_module_test)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_CAN)
    # ADR-0044 — stateless transport-peer enumeration + transparent per-peer FWD over
    # the CAN bus binding: join hellos -> synthesized /net/can0:children[], directed
    # forwarding to an announced peer with the reply routed back, peer expiry, and the
    # per-distinct-node peer-table growth. In-memory fake link, no kernel CAN.
    add_executable(transport_can_peers_test transport_can_peers_test.cpp)
    target_link_libraries(transport_can_peers_test PRIVATE libtracer)
    libtracer_test_warnings(transport_can_peers_test)
    add_test(NAME transport_can_peers COMMAND transport_can_peers_test)
endif()

# #55 (increment 2) — real-bus smoke test over a kernel vcan0 device, plus the #931
# can_link_t seam-rule vectors (an injected RTR / 11-bit standard frame must not
# cross ingress; an over-length classic frame must not cross egress). Self-skips
# (clean exit) when vcan0 cannot bind, so it is harmless in the normal suite; the
# dedicated can-vcan-e2e CI job sets vcan0 up so the SocketCAN path runs for real.
# LINUX-ONLY: it speaks <linux/can.h> directly to inject the frames no well-formed
# link would emit — platform selection is a build-system concern, never an in-source
# #ifdef (the same doctrine that picks socketcan_link.cpp over its stub). It also links
# socketcan_link_t itself, so it needs the CAN module as well as the platform (#1293).
# #2523: ctest runs it through vcan_private_ns.sh, which gives each run its OWN vcan0 in
# a fresh unprivileged user + network namespace. The enumeration and bystander checks
# count every node on the bus, so two runs on one host (two sanitizer jobs on the same
# runner host) failed each other on a shared vcan0. Where no namespace can be made (a
# Docker job, no vcan module) the wrapper runs the test as before, unless
# LIBTRACER_VCAN_NS=required (the CI host jobs), which fails the run instead.
if(LIBTRACER_TRANSPORT_CAN AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(transport_can_vcan_test transport_can_vcan_test.cpp)
  target_link_libraries(transport_can_vcan_test PRIVATE libtracer)
  libtracer_test_warnings(transport_can_vcan_test)
  add_test(NAME transport_can_vcan
           COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/vcan_private_ns.sh"
                   $<TARGET_FILE:transport_can_vcan_test>)
endif()

# #383 — owned in-flight TX storage for asynchronous can_link_t backends (the
# TWAI UAF fix's host-testable half): ownership/exhaustion/reuse invariants,
# the acquirer-vs-tx-done-ISR cross-thread contract (TSan-meaningful), and the
# FULL policy — bounded backpressure loses nothing, zero-wait drops are counted.
add_executable(can_tx_pool_test can_tx_pool_test.cpp)
target_link_libraries(can_tx_pool_test PRIVATE libtracer)
libtracer_test_warnings(can_tx_pool_test)
add_test(NAME can_tx_pool COMMAND can_tx_pool_test)

# #816 — the ESP-IDF httpd WS link's ADOPTED-MODE TEARDOWN. The real chip TU
# (integrations/esp-idf/libtracer/httpd_ws_link.cpp) is compiled here against a host
# fake of the one IDF facility the teardown contract rests on: the session table
# (free_ctx stored by the server, run later, on the server's task) and the control work
# queue. That is what turns "the destructor left a callback pointing into freed memory"
# into something a host sanitizer can catch. The rest of the link (sockets, framing) is
# still proved only by the on-silicon esp-idf workflow build.
#
# This is the ONE target in core/ whose sources live outside core/, so it is guarded on
# their presence: core/ must still configure as a standalone tree (the mesh-testbed image
# copies core/ and nothing else, and any consumer may do the same). Without the guard the
# file list resolves to nothing and CMake aborts with "No SOURCES given to target".
#
# The httpd_ws family additionally needs the BUS TIER in this build: `httpd_ws_link.cpp`
# static_asserts `kBusLinks`, because the link is a bus by construction (#1670). CMake cannot
# read that C++ binding, so a build that binds `kBusLinks = false` (the bus-closed CI leg)
# turns the family off with this switch — the same pairing `LIBTRACER_TRANSPORT_CAN=OFF` is
# for `transport_can.cpp`. The WS client and TWAI suites further down are flat and always build.
set(LIBTRACER_ESP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../integrations/esp-idf")
option(LIBTRACER_TEST_ESP_WS_SERVER
       "Build the httpd_ws_link host suites (needs kBusLinks = true in this build)" ON)
if(LIBTRACER_TEST_ESP_WS_SERVER AND EXISTS "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    add_executable(httpd_ws_teardown_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_teardown_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_teardown_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_teardown_test PRIVATE libtracer)
    # The fake's socket layer interposes the ONE ::send the link's send override does
    # (see the send-stall target below); every target that links fake_httpd.cpp needs it.
    target_link_options(httpd_ws_teardown_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_teardown_test)
    add_test(NAME httpd_ws_teardown COMMAND httpd_ws_teardown_test)
    # Several cases here PROVE a deliberate leak (a teardown that cannot retire the
    # server's callbacks must leak the session shells and the handler gate rather than
    # free them under a live callback — the #815 precedent), so LeakSanitizer would flag
    # the very behaviour under test. An adopted link still keeps its gate whenever the
    # server lists a WebSocket client at teardown, or the check cannot run on the server's
    # task (#2202); with no client left it returns it, which httpd_ws_departure_cost pins
    # by counting the state source rather than by LeakSanitizer. ASan's use-after-free detection, which is the point
    # of running this suite under sanitizers, stays on.
    set_tests_properties(httpd_ws_teardown PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #835 — the BOUNDED send and the aim of the brokenness detector, on the same fake:
    # a jammed control queue must strike nobody, a failing send strikes its destination,
    # and a SHORT write closes the session instead of being reported as delivered. The
    # starvation itself (SO_SNDTIMEO under fan-out) is silicon-only and stays on the HIL.
    add_executable(httpd_ws_send_stall_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_send_stall_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_send_stall_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_send_stall_test PRIVATE libtracer)
    # The link's send override does a plain BSD ::send on the peer's fd (esp_http_server
    # keeps its own default send private, and routing back through httpd_socket_send would
    # re-enter the override). Interposing that ONE call is what lets the fake script a
    # FULL / timed-out / SHORT write; descriptors the fake did not hand out fall through
    # to the real syscall, so nothing else in the binary changes behaviour. `shutdown` is
    # interposed on the same rule: it is the link's forced close, and the only close path
    # that does not ride the control socket a jammed queue starves.
    target_link_options(httpd_ws_send_stall_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_send_stall_test)
    add_test(NAME httpd_ws_send_stall COMMAND httpd_ws_send_stall_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent the
    # teardown suite pins); every case here constructs an adopting link, so LeakSanitizer
    # would flag that deliberate leak. ASan's use-after-free detection stays on.
    set_tests_properties(httpd_ws_send_stall PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #954 — SESSION IDENTITY on the TX path, on the same fake. The event neither suite
    # above stages is a DESCRIPTOR being reused: the fake hands one socket number to two
    # unrelated sessions in turn, while the first one's frames are still in the control
    # queue. That is what makes "the send resolved its destination by bare fd" observable
    # as a cross-session misdelivery rather than a code reading.
    add_executable(httpd_ws_session_identity_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_session_identity_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_session_identity_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_session_identity_test PRIVATE libtracer)
    target_link_options(httpd_ws_session_identity_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_session_identity_test)
    add_test(NAME httpd_ws_session_identity COMMAND httpd_ws_session_identity_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # every case here constructs an adopting link — same exemption as the two suites above.
    set_tests_properties(httpd_ws_session_identity
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    if(LIBTRACER_NET_PLANE)
        # #1071 — the DEPARTURE's cost, on the same fake but with a real graph_t + fwd_router_t
        # behind the link: the subject is what a peer hanging up charges the httpd task, which is
        # paid inside graph_t::evict_link_edges. Needs core/tests on the include path for the
        # frame/value builders the wire-subscribe door takes.
        add_executable(httpd_ws_departure_cost_test
            "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_departure_cost_test.cpp"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
            "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
        target_include_directories(httpd_ws_departure_cost_test PRIVATE
            "${LIBTRACER_ESP_DIR}/tests/host"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
            "${LIBTRACER_ESP_DIR}/libtracer/include"
            "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(httpd_ws_departure_cost_test PRIVATE libtracer)
        target_link_options(httpd_ws_departure_cost_test PRIVATE
            "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
        libtracer_test_warnings(httpd_ws_departure_cost_test)
        add_test(NAME httpd_ws_departure_cost COMMAND httpd_ws_departure_cost_test)
        # An adopted link keeps its handler gate BY DESIGN while the server lists a WebSocket
        # client (the #815 precedent, #2202), and one case here proves exactly that. The
        # other proves it is returned once no client is left, by counting the state source,
        # so the pin holds on every leg and not only under LeakSanitizer.
        set_tests_properties(httpd_ws_departure_cost
            PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

        # #2959 — the per-session READ budget (#2774, #2865) charged per SESSION over the httpd
        # link, with two sessions. The budget is a config constant, so this suite needs a core
        # built with kReadBudget = 3 (the test preset binds 254): a second, minimal library from
        # the same source groups under its own generated fragment, ahead of the preset on the
        # include path. The two never link into one binary.
        file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/read-budget-3/libtracer/config_override.hpp
"/**
 * @file
 * @brief GENERATED test fixture: the peer-named tier on and the READ budget at 3 (#2959).
 */
#pragma once

#include <cstdint>

namespace tr::graph {

/** @brief The defaults, with the peer-named tier and a READ budget of 3. */
struct read_budget_3_config_t : default_config_t {
    static constexpr bool kBusLinks = true;
    static constexpr std::uint8_t kReadBudget = 3;
};

using config_t = read_budget_3_config_t;

}  // namespace tr::graph
")
        libtracer_generate_builtin_transports(
            ${CMAKE_CURRENT_BINARY_DIR}/read-budget-3/builtin_transports.cpp)
        add_library(libtracer_read_budget_3 STATIC ${LIBTRACER_SOURCES_REQUIRED}
            ${LIBTRACER_SOURCES_NET_PLANE}
            ${CMAKE_CURRENT_BINARY_DIR}/read-budget-3/builtin_transports.cpp)
        target_include_directories(libtracer_read_budget_3 BEFORE PUBLIC
            ${CMAKE_CURRENT_BINARY_DIR}/read-budget-3)
        target_include_directories(libtracer_read_budget_3 PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/../include)
        target_link_libraries(libtracer_read_budget_3 PUBLIC Threads::Threads)
        target_compile_features(libtracer_read_budget_3 PUBLIC cxx_std_23)
        add_executable(httpd_ws_read_budget_test
            "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_read_budget_test.cpp"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
            "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
        target_include_directories(httpd_ws_read_budget_test PRIVATE
            "${LIBTRACER_ESP_DIR}/tests/host"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
            "${LIBTRACER_ESP_DIR}/libtracer/include"
            "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(httpd_ws_read_budget_test PRIVATE libtracer_read_budget_3)
        target_link_options(httpd_ws_read_budget_test PRIVATE
            "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
        libtracer_test_warnings(httpd_ws_read_budget_test)
        add_test(NAME httpd_ws_read_budget COMMAND httpd_ws_read_budget_test)
        # An adopted link keeps its handler gate BY DESIGN (the #815 precedent).
        set_tests_properties(httpd_ws_read_budget
            PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

        # #2971 — the drain budget as the application's admission control: a pipelining
        # client against a 3-slot work ring drained only on idle passes. Built twice from one
        # source: against the default budget (32), where the ring overflows, and against a core
        # whose budget is the ring's depth (3), where nothing is refused. The budget is a config
        # constant, so the second build needs its own minimal library, as above.
        file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/drain-frames-3/libtracer/config_override.hpp
"/**
 * @file
 * @brief GENERATED test fixture: the peer-named tier on and the drain frame budget at 3
 *        (#2971).
 */
#pragma once

#include <cstddef>

namespace tr::graph {

/** @brief The defaults, with the peer-named tier and a drain frame budget of 3. */
struct drain_frames_3_config_t : default_config_t {
    static constexpr bool kBusLinks = true;
    static constexpr std::size_t kRxDrainFrames = 3;
};

using config_t = drain_frames_3_config_t;

}  // namespace tr::graph
")
        libtracer_generate_builtin_transports(
            ${CMAKE_CURRENT_BINARY_DIR}/drain-frames-3/builtin_transports.cpp)
        add_library(libtracer_drain_frames_3 STATIC ${LIBTRACER_SOURCES_REQUIRED}
            ${LIBTRACER_SOURCES_NET_PLANE}
            ${CMAKE_CURRENT_BINARY_DIR}/drain-frames-3/builtin_transports.cpp)
        target_include_directories(libtracer_drain_frames_3 BEFORE PUBLIC
            ${CMAKE_CURRENT_BINARY_DIR}/drain-frames-3)
        target_include_directories(libtracer_drain_frames_3 PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/../include)
        target_link_libraries(libtracer_drain_frames_3 PUBLIC Threads::Threads)
        target_compile_features(libtracer_drain_frames_3 PUBLIC cxx_std_23)
        foreach(variant IN ITEMS default drain3)
            set(exe httpd_ws_ingress_admission_${variant}_test)
            add_executable(${exe}
                "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_ingress_admission_test.cpp"
                "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
                "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
            target_include_directories(${exe} PRIVATE
                "${LIBTRACER_ESP_DIR}/tests/host"
                "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
                "${LIBTRACER_ESP_DIR}/libtracer/include")
            libtracer_test_warnings(${exe})
            target_link_options(${exe} PRIVATE
                "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
            add_test(NAME httpd_ws_ingress_admission_${variant} COMMAND ${exe})
            # An adopted link keeps its handler gate BY DESIGN (the #815 precedent).
            set_tests_properties(httpd_ws_ingress_admission_${variant}
                PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")
        endforeach()
        target_link_libraries(httpd_ws_ingress_admission_default_test PRIVATE libtracer)
        target_link_libraries(httpd_ws_ingress_admission_drain3_test PRIVATE
            libtracer_drain_frames_3)

        # #1846 — the JOIN: the subject an in-band ACCEPT binds is the ACL caller context of
        # the session's later frames. A real graph_t + fwd_router_t, because the gate is the
        # graph's; the link only answers which subject a frame writes under.
        add_executable(httpd_ws_session_subject_test
            "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_session_subject_test.cpp"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
            "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
        target_include_directories(httpd_ws_session_subject_test PRIVATE
            "${LIBTRACER_ESP_DIR}/tests/host"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
            "${LIBTRACER_ESP_DIR}/libtracer/include"
            "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(httpd_ws_session_subject_test PRIVATE libtracer)
        target_link_options(httpd_ws_session_subject_test PRIVATE
            "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
        libtracer_test_warnings(httpd_ws_session_subject_test)
        add_test(NAME httpd_ws_session_subject COMMAND httpd_ws_session_subject_test)
        set_tests_properties(httpd_ws_session_subject
            PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")
    endif()

    # #3091 — a push on the server task is staged, then flushed in the call: no control-queue
    # post, the same lanes as a push from any other task, and a held frame resumed by the
    # link's own events. The fake is the server task only inside its server entry points.
    add_executable(httpd_ws_push_in_place_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_push_in_place_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_push_in_place_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_push_in_place_test PRIVATE libtracer)
    target_link_options(httpd_ws_push_in_place_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_push_in_place_test)
    add_test(NAME httpd_ws_push_in_place COMMAND httpd_ws_push_in_place_test)
    set_tests_properties(httpd_ws_push_in_place
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #3091 — the link's build requirements: a build outside the supported ESP-IDF versions,
    # or with the blocking work queue, is refused by name (cmake/httpd_ws_build_guard.cmake).
    string(REPLACE " " "|" _lt_guard_flags "${CMAKE_CXX_FLAGS}")
    add_test(NAME httpd_ws_build_guard
        COMMAND "${CMAKE_COMMAND}"
            "-DLT_CXX=${CMAKE_CXX_COMPILER}"
            "-DLT_INCLUDES=${LIBTRACER_ESP_DIR}/tests/host|${LIBTRACER_ESP_DIR}/tests/host/fake_idf|${LIBTRACER_ESP_DIR}/libtracer/include|${CMAKE_CURRENT_SOURCE_DIR}/../include|${CMAKE_CURRENT_SOURCE_DIR}/instrumented"
            "-DLT_FLAGS=${_lt_guard_flags}"
            "-DLT_PROBE=${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/httpd_ws_build_guard.cmake")

    # #1146 — close_peer: the administrative teardown of ONE inbound session, on the same
    # fake. The subject here is the CONTROL QUEUE rather than the socket: the close must be
    # marshalled onto the httpd task (the task that owns the descriptor's lifetime), so the
    # return value is only as honest as httpd_queue_work's verdict — which is why the suite
    # stages a FULL mbox and a refusing control socket, the two refusal routes the
    # component's ESP-IDF floor makes visible.
    add_executable(httpd_ws_close_peer_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_close_peer_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_close_peer_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_close_peer_test PRIVATE libtracer)
    target_link_options(httpd_ws_close_peer_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_close_peer_test)
    add_test(NAME httpd_ws_close_peer COMMAND httpd_ws_close_peer_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # every case here constructs an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_close_peer
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #2095 — the PER-PEER CONFLATING TX SLOT, on the same fake. It replaces the #949 pool,
    # #1187 wait and #1218 width suites: one slow peer must not set any other peer's rate.
    # A stalled peer and a healthy one share a link; the healthy one gets every frame, the
    # stalled one's waiting frame is replaced (latest wins, counted), a part-written frame
    # is finished before anything else reaches its socket, and the link keeps ONE flush in
    # the control queue however many frames it holds.
    add_executable(httpd_ws_peer_tx_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_peer_tx_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_peer_tx_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_peer_tx_test PRIVATE libtracer)
    target_link_options(httpd_ws_peer_tx_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_peer_tx_test)
    add_test(NAME httpd_ws_peer_tx COMMAND httpd_ws_peer_tx_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # every case here constructs an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_peer_tx
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #1566 — the BOUNDED LARGE TX SIZE CLASS, on the same fake. It borrows the fan-out
    # suite's instrument (the WHOLE global operator new/delete family, replaced) because the
    # claim is an allocation count: a declared class must take the routine multi-KB frame
    # off the per-frame heap arm entirely, the inline band must not move, the heap arm must
    # survive as the exceptional tail past the class, and an exhausted class must drop and
    # count rather than fall back to the heap it exists to bound.
    add_executable(httpd_ws_tx_large_class_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_tx_large_class_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_tx_large_class_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_tx_large_class_test PRIVATE libtracer)
    target_link_options(httpd_ws_tx_large_class_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_tx_large_class_test)
    add_test(NAME httpd_ws_tx_large_class COMMAND httpd_ws_tx_large_class_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # every case here constructs an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_tx_large_class
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #1880 — the ALLOCATION SEAM's runtime growth sites, on the same fake: a refusal from
    # the injected `memory.state` / `memory.io` store sheds one peer (the session table) or
    # one frame (reassembly, a receive buffer past the scratch, a TX payload past the inline
    # capacity), counted, and a refused resolution is "no such peer". The stores balance at
    # an owning link's teardown.
    add_executable(httpd_ws_alloc_softfail_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_alloc_softfail_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_alloc_softfail_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_alloc_softfail_test PRIVATE libtracer)
    target_link_options(httpd_ws_alloc_softfail_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_alloc_softfail_test)
    add_test(NAME httpd_ws_alloc_softfail COMMAND httpd_ws_alloc_softfail_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and most
    # cases here construct an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_alloc_softfail
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #1565 — OPT-IN OWNING RX delivery from a bounded, INJECTED pool, on the same fake and
    # the same allocation-counting instrument. Four subjects: the borrowed default must stay
    # zero-alloc (the dispatch-inline cliff, #1223/#1250), a named backend must hand the sink
    # a rope it can KEEP, an exhausted pool must be a named drop with no heap fallback and no
    # torn-down session, and a fragmented message must reach the owning sink too.
    add_executable(httpd_ws_rx_owned_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_rx_owned_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_rx_owned_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_rx_owned_test PRIVATE libtracer)
    target_link_options(httpd_ws_rx_owned_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_rx_owned_test)
    add_test(NAME httpd_ws_rx_owned COMMAND httpd_ws_rx_owned_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # every case here constructs an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_rx_owned
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #1494 — the IN-CALL REPLY leaves by the socket, not by the control queue. The pool
    # suite above pins what a QUEUED send costs; this one pins that a reply serviced inside
    # the handler frame pays none of it, and survives the full pool + refusing queue that
    # used to silence the session permanently.
    add_executable(httpd_ws_in_call_reply_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_in_call_reply_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_in_call_reply_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_in_call_reply_test PRIVATE libtracer)
    target_link_options(httpd_ws_in_call_reply_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_in_call_reply_test)
    add_test(NAME httpd_ws_in_call_reply COMMAND httpd_ws_in_call_reply_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # every case here constructs an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_in_call_reply
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # The router behind the link is the net plane's.
    if(LIBTRACER_NET_PLANE)
        # #2911 — on a FLAT link, a reply goes to the WebSocket session that asked: a READ in the
        # handler frame, a deferred AWAIT from the application's thread, and none to a session
        # that took a departed one's slot. A real graph_t + fwd_router_t behind the link.
        add_executable(httpd_ws_flat_reply_test
            "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_flat_reply_test.cpp"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
            "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
        target_include_directories(httpd_ws_flat_reply_test PRIVATE
            "${LIBTRACER_ESP_DIR}/tests/host"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
            "${LIBTRACER_ESP_DIR}/libtracer/include"
            "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(httpd_ws_flat_reply_test PRIVATE libtracer)
        target_link_options(httpd_ws_flat_reply_test PRIVATE
            "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
        libtracer_test_warnings(httpd_ws_flat_reply_test)
        add_test(NAME httpd_ws_flat_reply COMMAND httpd_ws_flat_reply_test)
        set_tests_properties(httpd_ws_flat_reply
            PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")
        # #2971 — sequential request/reply on one link: each reply goes out on the pass that
        # read its request, so the next request waits for no idle pass or application tick.
        add_executable(httpd_ws_sequential_ops_test
            "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_sequential_ops_test.cpp"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
            "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
        target_include_directories(httpd_ws_sequential_ops_test PRIVATE
            "${LIBTRACER_ESP_DIR}/tests/host"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
            "${LIBTRACER_ESP_DIR}/libtracer/include"
            "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(httpd_ws_sequential_ops_test PRIVATE libtracer)
        target_link_options(httpd_ws_sequential_ops_test PRIVATE
            "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
        libtracer_test_warnings(httpd_ws_sequential_ops_test)
        add_test(NAME httpd_ws_sequential_ops COMMAND httpd_ws_sequential_ops_test)
        set_tests_properties(httpd_ws_sequential_ops
            PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")
        # #2963 — after a multi-session load stops, every block the link held returns to its
        # one bounded pool and every session goes back to idle.
        add_executable(httpd_ws_load_settles_test
            "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_load_settles_test.cpp"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
            "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
        target_include_directories(httpd_ws_load_settles_test PRIVATE
            "${LIBTRACER_ESP_DIR}/tests/host"
            "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
            "${LIBTRACER_ESP_DIR}/libtracer/include"
            "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(httpd_ws_load_settles_test PRIVATE libtracer)
        target_link_options(httpd_ws_load_settles_test PRIVATE
            "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
        libtracer_test_warnings(httpd_ws_load_settles_test)
        add_test(NAME httpd_ws_load_settles COMMAND httpd_ws_load_settles_test)
        set_tests_properties(httpd_ws_load_settles
            PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")
    endif()

    # #961 — the FAN-OUT path's allocation, on the same fake. The instrument is what is
    # new: the suite replaces the WHOLE global operator new/delete family (whole because a
    # subset makes ASan abort on a mismatched pair), so "a broadcast allocates" is a number
    # rather than a code reading. The destination snapshot used to be a std::vector, whose
    # throwing allocator put an abort() ahead of every nothrow fallback on the push path.
    add_executable(httpd_ws_fanout_alloc_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_fanout_alloc_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_fanout_alloc_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_fanout_alloc_test PRIVATE libtracer)
    target_link_options(httpd_ws_fanout_alloc_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_fanout_alloc_test)
    add_test(NAME httpd_ws_fanout_alloc COMMAND httpd_ws_fanout_alloc_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # every case here constructs an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_fanout_alloc
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #960 — the peer-departure eviction notifier's LOCK DISCIPLINE, on the same fake. The
    # event none of the suites above stages is a departure notification held OPEN: the
    # notifier parks the server task while another task tries to acquire the handler gate.
    # That is what turns "an unbounded foreign callback runs under gate_t::m" into a number
    # instead of a code reading, and it pins the other half at the same time — the
    # destructor must still join a notification in flight, now through the gate's barrier
    # rather than its mutex.
    add_executable(httpd_ws_eviction_lock_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_eviction_lock_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_eviction_lock_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_eviction_lock_test PRIVATE libtracer)
    target_link_options(httpd_ws_eviction_lock_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_eviction_lock_test)
    add_test(NAME httpd_ws_eviction_lock COMMAND httpd_ws_eviction_lock_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # every case here constructs an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_eviction_lock
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #957 — the httpd WS link NOTICES a peer that vanished without a FIN. The seam none
    # of the suites above reaches is the SOCKET OPTION one: `setsockopt` is interposed
    # here for the descriptors the fake hands out, so what admission applies to a peer's
    # socket is a measurement. Nothing else in the binary is affected — descriptors the
    # fake did not hand out fall through to the real syscall, the `--wrap=send` rule.
    add_executable(httpd_ws_keepalive_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_keepalive_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_keepalive_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_keepalive_test PRIVATE libtracer)
    target_link_options(httpd_ws_keepalive_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown" "-Wl,--wrap=setsockopt")
    libtracer_test_warnings(httpd_ws_keepalive_test)
    add_test(NAME httpd_ws_keepalive COMMAND httpd_ws_keepalive_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # every case here constructs an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_keepalive
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #958 — the admission predicate decides the opening HANDSHAKE. The seam none of the
    # suites above reaches is the pre-handshake one: the fake runs the registration's
    # ws_pre_handshake_cb before it admits a socket and latches the WS route, the order
    # httpd_uri.c uses, so whether a refusal actually stops the upgrade is a measurement.
    # No extra interposition — this suite asks nothing of the socket layer.
    add_executable(httpd_ws_admission_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_admission_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_admission_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_admission_test PRIVATE libtracer)
    # The fake's socket layer interposes the ONE ::send the link's send override does;
    # every target that links fake_httpd.cpp needs it.
    target_link_options(httpd_ws_admission_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_admission_test)
    add_test(NAME httpd_ws_admission COMMAND httpd_ws_admission_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and
    # three of the four cases here construct an adopting link — same exemption as above.
    set_tests_properties(httpd_ws_admission
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #1184 — the post-handshake AUTH frame, which is the seam after the one above: the
    # predicate decides the handshake, this decides the session. Two fakes carry it — the
    # http server's, plus the esp_timer whose periodic sweep bounds how long a session may
    # stay unauthenticated. The timer fake never fires on its own, so the deadline is a
    # decision the test makes rather than a wall-clock race it has to win.
    add_executable(httpd_ws_auth_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_auth_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_auth_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_auth_test PRIVATE libtracer)
    # The close path writes a CLOSE frame and then shuts the socket down, so this suite needs
    # both interpositions the fake's socket layer provides.
    target_link_options(httpd_ws_auth_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_auth_test)
    add_test(NAME httpd_ws_auth COMMAND httpd_ws_auth_test)
    # Every case constructs an adopting link, whose teardown leaks the handler gate BY
    # DESIGN (the #815 precedent) — same exemption as the suites above.
    set_tests_properties(httpd_ws_auth
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #953 — the LINK-level failure tally: the drop classes with no session to charge,
    # plus the two session-lifecycle facts nothing else records.
    add_executable(httpd_ws_counters_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_counters_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_counters_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_counters_test PRIVATE libtracer)
    target_link_options(httpd_ws_counters_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_counters_test)
    add_test(NAME httpd_ws_counters COMMAND httpd_ws_counters_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent); every
    # case here constructs an adopting link.
    set_tests_properties(httpd_ws_counters
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")
    # #1663 — the same suite with CONFIG_LIBTRACER_LINK_TRAFFIC_STATS on. The option changes
    # link_counters_t's layout and the success paths, so it needs its own build of the chip
    # TU. The target above is the default (off) image.
    add_executable(httpd_ws_counters_traffic_stats_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_counters_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_counters_traffic_stats_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_compile_definitions(httpd_ws_counters_traffic_stats_test PRIVATE
        CONFIG_LIBTRACER_LINK_TRAFFIC_STATS=1)
    target_link_libraries(httpd_ws_counters_traffic_stats_test PRIVATE libtracer)
    target_link_options(httpd_ws_counters_traffic_stats_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_counters_traffic_stats_test)
    add_test(NAME httpd_ws_counters_traffic_stats COMMAND httpd_ws_counters_traffic_stats_test)
    set_tests_properties(httpd_ws_counters_traffic_stats
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # ADR-0085 — the ingress DRAIN BUDGET. A sustained ingress is read for one budget, then
    # the httpd thread parks on the idle gate with the next payload unread until the fake's
    # idle hooks run; the test steps "the core idled" by hand, so the bound is counted, not
    # timed.
    add_executable(httpd_ws_drain_budget_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_drain_budget_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_drain_budget_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_drain_budget_test PRIVATE libtracer)
    target_link_options(httpd_ws_drain_budget_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown"
                        "-Wl,--wrap=setsockopt")
    libtracer_test_warnings(httpd_ws_drain_budget_test)
    add_test(NAME httpd_ws_drain_budget COMMAND httpd_ws_drain_budget_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent).
    set_tests_properties(httpd_ws_drain_budget
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")
    # The install-failure fallback: a full idle-hook table must leave the link UNPACED, never
    # parked on a hook that will not run. Its own process, because the hook installs once.
    add_test(NAME httpd_ws_drain_budget_unhooked COMMAND httpd_ws_drain_budget_test unhooked)
    set_tests_properties(httpd_ws_drain_budget_unhooked
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")

    # #955 — what the link owes an ADOPTED server. The facts none of the suites above can
    # see are server-level: the `httpd_config_t` a `httpd_start` was given (the real server
    # keeps it private, which is precisely why the adopting ctor cannot check it) and each
    # session's LRU counter, which IDF advances from inbound processing only. Both are
    # modelled in the fake here, so "the owning ctor applies the public stack figure" and
    # "a pushed-to subscriber stops being the purge victim" are measurements.
    add_executable(httpd_ws_adopted_host_test
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_adopted_host_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_httpd.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    target_include_directories(httpd_ws_adopted_host_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(httpd_ws_adopted_host_test PRIVATE libtracer)
    target_link_options(httpd_ws_adopted_host_test PRIVATE
        "-Wl,--wrap=send" "-Wl,--wrap=sendmsg" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(httpd_ws_adopted_host_test)
    add_test(NAME httpd_ws_adopted_host COMMAND httpd_ws_adopted_host_test)
    # Adopted-mode teardown leaks the handler gate BY DESIGN (the #815 precedent), and most
    # cases here construct an adopting link — same exemption as the suites above.
    set_tests_properties(httpd_ws_adopted_host
        PROPERTIES ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")
endif()

# The flat ESP host suites (WS client, TWAI): no bus tier needed, so only the tree guard.
if(EXISTS "${LIBTRACER_ESP_DIR}/libtracer/httpd_ws_link.cpp")
    # #900 + #901 — the WS *CLIENT* link's receive path, on the same construction: the
    # chip TU (integrations/esp-idf/libtracer/esp_ws_client_link.cpp) compiled against a
    # host fake of tcp_transport's byte stream (a WS server's end of it, #2484) and the stack seam.
    # Those are the two IDF facilities the contracts rest on — a `recv_stack` that never
    # reaches esp_pthread_set_cfg never reaches the FreeRTOS task, and a read capped at
    # the offered buffer is what splits ONE oversized frame across reads that each report
    # the same fin. NO socket is opened here: the fake's esp_transport_get_socket answers -1,
    # and a frame's one non-blocking send() (#2787) is wrapped into the fake (--wrap=send on
    # every client target), which writes it to the connection whose socket the link resolved;
    # so is shut_down()'s shutdown() of that connection (--wrap=shutdown, #2813).
    add_executable(esp_ws_client_recv_test
        "${LIBTRACER_ESP_DIR}/tests/host/esp_ws_client_recv_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_esp_transport.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/esp_ws_client_link.cpp")
    target_include_directories(esp_ws_client_recv_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(esp_ws_client_recv_test PRIVATE libtracer)
    target_link_options(esp_ws_client_recv_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(esp_ws_client_recv_test)
    add_test(NAME esp_ws_client_recv COMMAND esp_ws_client_recv_test)

    # #952 — the WS CLIENT link's BOUNDED-BLOCKING discipline, on the same TU and the
    # same fake: what a send may cost with the send serializer held, what a teardown may
    # cost, and who may still be inside the transport when the handles are destroyed.
    # The receive-path suite above scripts the fake's inbound frames; this one scripts
    # its BLOCKING (a dial that hangs, a dial that fails, a write that parks), because
    # every defect here is a wait nobody bounded. The use-after-free observable is the
    # fake's handle LIVENESS: its parked write re-checks it on the way out, which is what
    # makes "the handles were destroyed under a sender" a measurement rather than a code
    # reading. Still no socket anywhere (#947). Its last case has a second oracle: it
    # sends straight through a failing-dial cycle, where the recv thread rewrites the
    # transport handles with no lock held, so the `tsan` leg judges whether the sender's
    # handle read is behind the `connected_` acquire gate that publishes them.
    add_executable(esp_ws_client_teardown_test
        "${LIBTRACER_ESP_DIR}/tests/host/esp_ws_client_teardown_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_esp_transport.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/esp_ws_client_link.cpp")
    target_include_directories(esp_ws_client_teardown_test PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(esp_ws_client_teardown_test PRIVATE libtracer)
    target_link_options(esp_ws_client_teardown_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(esp_ws_client_teardown_test)
    add_test(NAME esp_ws_client_teardown COMMAND esp_ws_client_teardown_test)
    # Three cases spend a real wait on purpose (a 600 ms held write, a 2.5 s hung dial,
    # and two 1.5 s reconnect backoffs to straddle a pair of handle rebuilds).
    # Generous against a loaded runner, and still far under CTest's default.
    set_tests_properties(esp_ws_client_teardown PROPERTIES TIMEOUT 60)

    # #957 — the WS CLIENT link's PEER-DEATH seam, on the same TU and the same fake:
    # whether a dial asks the stack to notice a peer that vanished without a FIN, and
    # whether the link REPORTS a departure to the router at all (it used to fire
    # notify_down from nowhere, so a peer reboot left this node producing into a session
    # that no longer existed). Unlike the two client suites above, this one opts the fake
    # into answering a descriptor NUMBER from esp_transport_get_socket and interposes
    # `setsockopt`, which is what makes the link's best-effort option block observable.
    # Still no socket: nothing is opened and no option reaches the kernel (#947).
    add_executable(esp_ws_client_liveness_test
        "${LIBTRACER_ESP_DIR}/tests/host/esp_ws_client_liveness_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_esp_transport.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/esp_ws_client_link.cpp")
    target_include_directories(esp_ws_client_liveness_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(esp_ws_client_liveness_test PRIVATE libtracer)
    target_link_options(esp_ws_client_liveness_test PRIVATE "-Wl,--wrap=setsockopt"
        "-Wl,--wrap=send" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(esp_ws_client_liveness_test)
    add_test(NAME esp_ws_client_liveness COMMAND esp_ws_client_liveness_test)
    # Two cases spend real reconnect backoffs on purpose (1.5 s each, twice over for the
    # failed-dial case). Generous against a loaded runner, still far under CTest's default.
    set_tests_properties(esp_ws_client_liveness PROPERTIES TIMEOUT 60)

    # #959 — the WS CLIENT link's DIAL/CONFIG surface, on the same TU and the same fake.
    # The seam none of the client suites above reaches is ORDERING at construction: the
    # ctor spawns the thread that dials, so anything a caller supplied afterwards raced that
    # dial — for a token, leaving UNDEFINED whether dial ONE carried what admission gates on.
    # The fake's observable is therefore PER DIAL (fake_ws::dial_headers), because "the
    # LAST dial carried the token" is exactly what the broken surface would also report. No
    # socket and no setsockopt interposition here (#947), unlike the liveness target above:
    # this suite is about what the handshake requested, not the socket it went out on.
    # Registered after the three suites it shares a TU with so their ctest indices do not
    # move — #1118 tracks a known flake by index as well as by name.
    add_executable(esp_ws_client_dial_test
        "${LIBTRACER_ESP_DIR}/tests/host/esp_ws_client_dial_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_esp_transport.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/esp_ws_client_link.cpp")
    target_include_directories(esp_ws_client_dial_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(esp_ws_client_dial_test PRIVATE libtracer)
    target_link_options(esp_ws_client_dial_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=shutdown")
    libtracer_test_warnings(esp_ws_client_dial_test)
    add_test(NAME esp_ws_client_dial COMMAND esp_ws_client_dial_test)
    # One case spends a real reconnect backoff on purpose (1.5 s), to make the second dial
    # a genuine handle rebuild rather than a re-use. Generous against a loaded runner,
    # still far under CTest's default.
    set_tests_properties(esp_ws_client_dial PROPERTIES TIMEOUT 60)
    # #1662 — the same dial suite, built with CONFIG_LIBTRACER_WS_CLIENT_DIAL_STATS on.
    # The option changes the link's layout and its failure arm, so each setting needs
    # its own build of the chip TU. The target above is the default (off) image.
    add_executable(esp_ws_client_dial_stats_test
        "${LIBTRACER_ESP_DIR}/tests/host/esp_ws_client_dial_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_esp_transport.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/esp_ws_client_link.cpp")
    target_include_directories(esp_ws_client_dial_stats_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_compile_definitions(esp_ws_client_dial_stats_test PRIVATE
        CONFIG_LIBTRACER_WS_CLIENT_DIAL_STATS=1)
    target_link_libraries(esp_ws_client_dial_stats_test PRIVATE libtracer)
    target_link_options(esp_ws_client_dial_stats_test PRIVATE "-Wl,--wrap=send"
        "-Wl,--wrap=shutdown")
    libtracer_test_warnings(esp_ws_client_dial_stats_test)
    add_test(NAME esp_ws_client_dial_stats COMMAND esp_ws_client_dial_stats_test)
    set_tests_properties(esp_ws_client_dial_stats PROPERTIES TIMEOUT 60)
    # #1663 — and once more with CONFIG_LIBTRACER_LINK_TRAFFIC_STATS on, which brings back
    # the client's counter mutex and the per-frame tx/rx bumps.
    add_executable(esp_ws_client_traffic_stats_test
        "${LIBTRACER_ESP_DIR}/tests/host/esp_ws_client_dial_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_esp_transport.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/esp_ws_client_link.cpp")
    target_include_directories(esp_ws_client_traffic_stats_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_compile_definitions(esp_ws_client_traffic_stats_test PRIVATE
        CONFIG_LIBTRACER_LINK_TRAFFIC_STATS=1)
    target_link_libraries(esp_ws_client_traffic_stats_test PRIVATE libtracer)
    target_link_options(esp_ws_client_traffic_stats_test PRIVATE "-Wl,--wrap=send"
        "-Wl,--wrap=shutdown")
    libtracer_test_warnings(esp_ws_client_traffic_stats_test)
    add_test(NAME esp_ws_client_traffic_stats COMMAND esp_ws_client_traffic_stats_test)
    set_tests_properties(esp_ws_client_traffic_stats PROPERTIES TIMEOUT 60)

    # #962 — the TWAI link's TX BACKPRESSURE window, on the same construction: the chip
    # TU (integrations/esp-idf/libtracer/twai_link.cpp) compiled against a host fake of
    # esp_driver_twai's node API plus the FreeRTOS counting semaphore and queue it is
    # built on (fake_twai.hpp). This is the first host target to compile that TU at all,
    # leaving the TWAI link's own FULL policy untested on any host until now. It is NOT
    # the first host coverage of the CAN plane: transport_can_vcan_test drives real
    # socketcan_link_t instances over kernel vcan0 and has its own CI leg
    # (.github/workflows/can-vcan-e2e.yml). The gap this closes is the TWAI link, not CAN.
    #
    # The fake's semaphore counts callers parked in xSemaphoreTake AT ONCE, which is what
    # makes "the wait was serialized behind the write lock" observable rather than a code
    # reading. No socket is interposed and none is opened: the TWAI plane has none.
    add_executable(twai_backpressure_test
        "${LIBTRACER_ESP_DIR}/tests/host/twai_backpressure_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_twai.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/twai_link.cpp")
    target_include_directories(twai_backpressure_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(twai_backpressure_test PRIVATE libtracer)
    libtracer_test_warnings(twai_backpressure_test)
    add_test(NAME twai_backpressure COMMAND twai_backpressure_test)
    # Wall-clock separations of 3-5x, on a suite that also parks threads on purpose.
    # Generous against a loaded runner, and still far under CTest's default.
    set_tests_properties(twai_backpressure PROPERTIES TIMEOUT 60)

    # #1029 — the same chip TU and the same fake, driven from the OTHER direction. The
    # fake modelled TX only: twai_node_receive_from_isr failed unconditionally and the
    # registered rx-done callback was never invoked, so twai_link_t::on_rx_done_isr ran
    # only on silicon. With script_rx/deliver_one_rx (the mirror of complete_one_tx) this
    # pins what that body decides: the seam's shared ingress rule (can_rx_admissible, #931
    # — the rule the two platform links diverged on once), the DLC decode capped at the
    # classic width, and the ISR->dispatch handoff DROPPING rather than blocking when
    # rx_queue_ is full. Production behaviour is unchanged by that issue; this is coverage.
    add_executable(twai_rx_ingress_test
        "${LIBTRACER_ESP_DIR}/tests/host/twai_rx_ingress_test.cpp"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_twai.cpp"
        "${LIBTRACER_ESP_DIR}/libtracer/twai_link.cpp")
    target_include_directories(twai_rx_ingress_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        "${LIBTRACER_ESP_DIR}/libtracer"
        "${LIBTRACER_ESP_DIR}/libtracer/include")
    target_link_libraries(twai_rx_ingress_test PRIVATE libtracer)
    libtracer_test_warnings(twai_rx_ingress_test)
    add_test(NAME twai_rx_ingress COMMAND twai_rx_ingress_test)
    # One case parks the dispatch thread on purpose and then waits out a stragglers'
    # window; the rest are sub-second. Generous against a loaded runner.
    set_tests_properties(twai_rx_ingress PROPERTIES TIMEOUT 60)

    # #2416 — static_thread_t's ESP-IDF branch: the REAL core/src/static_thread.cpp compiled
    # with ESP_PLATFORM against fake_idf's FreeRTOS declarations and an empty sdkconfig.h, so
    # the static-task spawn (one block from the source, xTaskCreateStaticPinnedToCore) runs on
    # a host. It links NO libtracer: with ESP_PLATFORM set, static_thread_t has its FreeRTOS
    # layout, which the library's POSIX objects do not share. It takes the library's include
    # directories and definitions only.
    add_executable(static_thread_freertos_test
        "${LIBTRACER_ESP_DIR}/tests/host/static_thread_freertos_test.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/../src/static_thread.cpp")
    target_include_directories(static_thread_freertos_test PRIVATE
        "${LIBTRACER_ESP_DIR}/tests/host/fake_sdkconfig"
        "${LIBTRACER_ESP_DIR}/tests/host/fake_idf"
        $<TARGET_PROPERTY:libtracer,INTERFACE_INCLUDE_DIRECTORIES>)
    target_compile_definitions(static_thread_freertos_test PRIVATE ESP_PLATFORM=1
        $<TARGET_PROPERTY:libtracer,INTERFACE_COMPILE_DEFINITIONS>)
    target_link_libraries(static_thread_freertos_test PRIVATE Threads::Threads)
    libtracer_test_warnings(static_thread_freertos_test)
    add_test(NAME static_thread_freertos COMMAND static_thread_freertos_test)
    set_tests_properties(static_thread_freertos PROPERTIES TIMEOUT 60)
else()
    message(STATUS "httpd_ws_teardown_test skipped: integrations/esp-idf is not in this tree")
endif()

# ADR-0050 — the pure ACL policy seam: both adapters + typed parse/build, no graph.
add_executable(security_acl_test security_acl_test.cpp)
target_link_libraries(security_acl_test PRIVATE libtracer)
libtracer_test_warnings(security_acl_test)
# RFC-0026 (#993) — the typed-builder-vs-vector byte-compare needs the vector bytes.
add_test(NAME security_acl COMMAND security_acl_test)
# Pins the shared acl/ace-duplicate-key #995 vector on parse_acl.

# ADR-0050 — the effective-ACL merge semantics (effective_acl_t, pure, synthetic ACE
# lists) + the graph's cached merge: subtree-precise invalidation (ADR-0057 child
# links) and the ADR-0078 stamp protocol under concurrent :acl rewrites (a TSan target).
add_executable(effective_acl_test effective_acl_test.cpp)
target_link_libraries(effective_acl_test PRIVATE libtracer)
libtracer_test_warnings(effective_acl_test)
add_test(NAME effective_acl COMMAND effective_acl_test)

# ADR-0078 (#880) — the ACL cache's published-generation stamp under a LOCK-FREE subtree
# invalidation: an ancestor :acl rewriter racing a descendant's gated eval. A TSan target.
add_executable(acl_cache_race_test acl_cache_race_test.cpp)
target_link_libraries(acl_cache_race_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(acl_cache_race_test)
add_test(NAME acl_cache_race COMMAND acl_cache_race_test)
# The race ends on counts, not a clock (#2769), so this deadline only names a wedge: a TSan
# build takes ~1.5 s idle and ~30 s on one CPU shared with 16 busy threads.
set_tests_properties(acl_cache_race PROPERTIES TIMEOUT 300)

# #895 — RFC-0008 sweep-set exclusion under a concurrent `set_policy` delivery-mode flip: the flip must
# not leave one vertex in BOTH `pending_` and `unconditional_` (a sweep would deliver it
# twice). Also a TSan target — the marker's lock-free `delivery_mode()` read against the
# flipper's store is what made the plain byte a data race.
add_executable(delivery_mode_race_test delivery_mode_race_test.cpp)
target_link_libraries(delivery_mode_race_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(delivery_mode_race_test)
add_test(NAME delivery_mode_race COMMAND delivery_mode_race_test)

# #2423: delivery order across two concurrent writers to one vertex (reference/15 O3).
add_executable(writer_order_race_test writer_order_race_test.cpp)
target_link_libraries(writer_order_race_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(writer_order_race_test)
add_test(NAME writer_order_race COMMAND writer_order_race_test)

# #1884 — `retire` against a registration under the retired prefix: the newcomer's sweep-set
# entries must survive the retire's cleanup. Also a TSan target.
add_executable(retire_sweep_race_test retire_sweep_race_test.cpp)
target_link_libraries(retire_sweep_race_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(retire_sweep_race_test)
add_test(NAME retire_sweep_race COMMAND retire_sweep_race_test)

# #1919 — subscribe/unsubscribe against retire of the same vertex: the mutator's scan of parked
# edge arrays reads the slot table's source outside the stripe lock. A TSan target.
add_executable(subscribe_retire_race_test subscribe_retire_race_test.cpp)
target_link_libraries(subscribe_retire_race_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(subscribe_retire_race_test)
add_test(NAME subscribe_retire_race COMMAND subscribe_retire_race_test)

# #2836 — clear and admit change the subscriber count and the slot under one hold, so the count
# equals the live edges across clear/admit/retire, and a retired vertex carries no edges into a
# later registration.
add_executable(edge_count_lifecycle_test edge_count_lifecycle_test.cpp)
target_link_libraries(edge_count_lifecycle_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(edge_count_lifecycle_test)
add_test(NAME edge_count_lifecycle COMMAND edge_count_lifecycle_test)

# #1712: the per-vertex pending-mark hint — an unmarked observed write skips the key render and
# the sweep lock (global-new counter difference), plus the mark/clear race the tsan lane runs.
add_executable(pending_mark_test pending_mark_test.cpp)
target_link_libraries(pending_mark_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(pending_mark_test)
add_test(NAME pending_mark COMMAND pending_mark_test)

if(LIBTRACER_NET_PLANE)
    # #81-A — per-endpoint :acl structural storage (store/serve raw ACL TLV; no enforcement).
    add_executable(acl_test acl_test.cpp)
    target_link_libraries(acl_test PRIVATE libtracer)
    libtracer_test_warnings(acl_test)
    # RFC-0036 §6: binds acl/ace-retired-bit and acl/ace-duplicate-key at the `:acl` door.
    add_test(NAME acl COMMAND acl_test)

    # #1665 — acl_allows reads the ACE-expiry clock only once an ACL will be evaluated.
    # Counts libstdc++'s system_clock::now() by interposition; exit 77 = not observable here.
    add_executable(acl_clock_read_test acl_clock_read_test.cpp)
    target_link_libraries(acl_clock_read_test PRIVATE libtracer)
    libtracer_test_warnings(acl_clock_read_test)
    add_test(NAME acl_clock_read COMMAND acl_clock_read_test)
    set_tests_properties(acl_clock_read PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(LIBTRACER_NET_PLANE)
    # #407 — graph_t::retire() vertex retirement (RFC-0009 §B/§C/§E.6).
    add_executable(mount_routing_test mount_routing_test.cpp)
    target_link_libraries(mount_routing_test PRIVATE libtracer)
    libtracer_test_warnings(mount_routing_test)
    add_test(NAME mount_routing COMMAND mount_routing_test)
endif()

if(LIBTRACER_NET_PLANE)
    # #882 — a reconnect rebind that FLIPS a mount's shape (point-to-point <-> bus) must never
    # let a forward pair one publication's shape with another's link: that routes a bus link
    # point-to-point and its send() BROADCASTS (the #409 one-request/N-replies misroute).
    add_executable(mount_shape_flip_test mount_shape_flip_test.cpp)
    target_link_libraries(mount_shape_flip_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(mount_shape_flip_test)
    add_test(NAME mount_shape_flip COMMAND mount_shape_flip_test)
    set_tests_properties(mount_shape_flip PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)
endif()

if(LIBTRACER_NET_PLANE)
    # The net plane's own state on the seam (#1779): each growth site refuses by value,
    # registers nothing, and returns every block.
    add_executable(net_plane_refusal_test net_plane_refusal_test.cpp)
    target_link_libraries(net_plane_refusal_test PRIVATE libtracer)
    libtracer_test_warnings(net_plane_refusal_test)
    add_test(NAME net_plane_refusal COMMAND net_plane_refusal_test)
    # `add_child` under a REFUSING allocator (#523): the registry chunk is the one soft-failing
    # allocation on the control path, and it is driven by replacing the global NOTHROW
    # `operator new` — a whole-program decision, hence its own binary.
    add_executable(mount_add_oom_test mount_add_oom_test.cpp)
    target_link_libraries(mount_add_oom_test PRIVATE libtracer)
    libtracer_test_warnings(mount_add_oom_test)
    add_test(NAME mount_add_oom COMMAND mount_add_oom_test)
endif()

if(LIBTRACER_NET_PLANE)
    # `make_connection` under the same REFUSING allocator (#930): a connection whose link cannot
    # be wired into the router is rolled back rather than published as a live-looking dead
    # connection. Its own binary for the same whole-program reason as mount_add_oom_test.
    add_executable(conn_add_oom_test conn_add_oom_test.cpp)
    target_link_libraries(conn_add_oom_test PRIVATE libtracer)
    libtracer_test_warnings(conn_add_oom_test)
    add_test(NAME conn_add_oom COMMAND conn_add_oom_test)
endif()

if(LIBTRACER_NET_PLANE)
    add_executable(mount_width_test mount_width_test.cpp)
    target_link_libraries(mount_width_test PRIVATE libtracer)
    libtracer_test_warnings(mount_width_test)
    add_test(NAME mount_width COMMAND mount_width_test)
endif()

if(LIBTRACER_NET_PLANE)
    # ADR-0063 §3: control-plane create/remove churn against a live forward reader. Its value is
    # under `-fsanitize=thread` (the tsan CI lane runs the whole suite), where it reports the
    # writer-vs-writer and rebind-vs-reader races; without TSan it still catches a lost or
    # duplicated child. RUN_SERIAL so a loaded CI machine does not starve its four threads.
    add_executable(net_control_plane_race_test net_control_plane_race_test.cpp)
    target_link_libraries(net_control_plane_race_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(net_control_plane_race_test)
    add_test(NAME net_control_plane_race COMMAND net_control_plane_race_test)
    set_tests_properties(net_control_plane_race PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)
    # A transport vertex retires its connection handler and drains in-flight calls on
    # destruction, while an app-owned listener keeps dialling it. Read by the asan and tsan
    # lanes; without a sanitizer it still checks the endpoint is gone afterwards.
    add_executable(transport_vertex_teardown_test transport_vertex_teardown_test.cpp)
    target_link_libraries(transport_vertex_teardown_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(transport_vertex_teardown_test)
    add_test(NAME transport_vertex_teardown COMMAND transport_vertex_teardown_test)
    set_tests_properties(transport_vertex_teardown PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)
endif()

# The published edge array + its edge pin (#635): a snapshot sees the old or the new edge
# set and never a torn mixture, an unsubscribe stops delivering at once, the pin is never
# held across a dispatch, and the retire list is flushed at teardown. Read by the TSan leg
# (the announce/validate protocol) and the ASan/LSan leg (nothing freed under a reader,
# nothing parked forever). RUN_SERIAL: it saturates every core on purpose.
add_executable(edge_publish_test edge_publish_test.cpp)
target_link_libraries(edge_publish_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(edge_publish_test)
add_test(NAME edge_publish COMMAND edge_publish_test)
set_tests_properties(edge_publish PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)

# #1442 — the republish SHARES each pre-existing edge's cold half instead of deep-copying it.
# Its own binary because it REPLACES global operator new/delete to count allocations, which no
# other test in this file may inherit. The assertion is a shape (an admission's allocation
# count is flat in the edge count), so restoring the deep copy reddens it by ~3 allocations per
# pre-existing edge.
# #1505 — a HANDLER write allocates exactly one block fewer per write than a retaining one,
# at every link count. Its own binary because it owns a global `operator new` counter.
# #1532: the ownership-stamp identity primitive. Header-only and platform-branching, so the
# host arm is unit-tested here and the FreeRTOS arm is compiled by the esp-idf full_node gate.
add_executable(thread_id_test thread_id_test.cpp)
target_link_libraries(thread_id_test PRIVATE libtracer)
libtracer_test_warnings(thread_id_test)
add_test(NAME thread_id COMMAND thread_id_test)

add_executable(batch_compose_alloc_test batch_compose_alloc_test.cpp)
target_link_libraries(batch_compose_alloc_test PRIVATE libtracer)
libtracer_test_warnings(batch_compose_alloc_test)
add_test(NAME batch_compose_alloc COMMAND batch_compose_alloc_test)

add_executable(handler_write_alloc_test handler_write_alloc_test.cpp)
target_link_libraries(handler_write_alloc_test PRIVATE libtracer)
libtracer_test_warnings(handler_write_alloc_test)
add_test(NAME handler_write_alloc COMMAND handler_write_alloc_test)

# RFC-0028 slice 7: one callback idiom (hook_t), one read type (history into a span), and the
# HANDLER target that adopts the published block. Owns a counting operator new, so its own TU.
add_executable(one_idiom_test one_idiom_test.cpp)
target_link_libraries(one_idiom_test PRIVATE libtracer)
libtracer_test_warnings(one_idiom_test)
add_test(NAME one_idiom COMMAND one_idiom_test)

add_executable(edge_cold_half_share_test edge_cold_half_share_test.cpp)
target_link_libraries(edge_cold_half_share_test PRIVATE libtracer)
libtracer_test_warnings(edge_cold_half_share_test)
add_test(NAME edge_cold_half_share COMMAND edge_cold_half_share_test)

if(LIBTRACER_NET_PLANE)
    add_executable(registry_teardown_test registry_teardown_test.cpp)
    target_link_libraries(registry_teardown_test PRIVATE libtracer)
    libtracer_test_warnings(registry_teardown_test)
    add_test(NAME registry_teardown COMMAND registry_teardown_test)
endif()

if(LIBTRACER_NET_PLANE)
    # #884 — the router's OWN per-child table under create/remove churn: the twin of the
    # registry teardown contract above, one layer out. Every pointer involved stays live, so the
    # failures this pins are wrong-tenancy resolutions and unbounded growth, NOT memory errors —
    # which is why it is an ordinary host test and its ASan value is the report it does NOT make.
    add_executable(child_rx_churn_test child_rx_churn_test.cpp)
    target_link_libraries(child_rx_churn_test PRIVATE libtracer)
    libtracer_test_warnings(child_rx_churn_test)
    add_test(NAME child_rx_churn COMMAND child_rx_churn_test)
    # #2302 — a frame from a REMOVED child, through its still-installed receiver or by its
    # tombstoned name, is dropped at the ingress: never forwarded, never applied.
    add_executable(removed_child_ingress_test removed_child_ingress_test.cpp)
    target_link_libraries(removed_child_ingress_test PRIVATE libtracer)
    libtracer_test_warnings(removed_child_ingress_test)
    add_test(NAME removed_child_ingress COMMAND removed_child_ingress_test)
    # #2560 — `hop_mint` refuses a removed child itself (ctx_by_name skip + retired re-check),
    # called through a test-only friend door, since the #2302 ingress drop hides it end to end.
    add_executable(hop_mint_tombstone_test hop_mint_tombstone_test.cpp)
    target_link_libraries(hop_mint_tombstone_test PRIVATE libtracer)
    libtracer_test_warnings(hop_mint_tombstone_test)
    add_test(NAME hop_mint_tombstone COMMAND hop_mint_tombstone_test)
endif()

add_executable(retire_test retire_test.cpp)
target_link_libraries(retire_test PRIVATE libtracer)
libtracer_test_warnings(retire_test)
add_test(NAME retire COMMAND retire_test)

if(LIBTRACER_NET_PLANE)
    # #576 — graph_t::collect() / parked_seam_count(): the explicit end of retirement's
    # value-seam park. The load-bearing case is that the free runs OUTSIDE every graph lock
    # (a seam destructor that re-enters the graph must not deadlock), so this test carries a
    # watchdog and reports rather than hanging. It also pins the two contract properties an
    # embedder acts on: the park is keyed on handler PRESENCE (not role_t), and only a BUS
    # link's connection teardown parks anything (point-to-point parks zero).
    add_executable(collect_test collect_test.cpp)
    target_link_libraries(collect_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(collect_test)
    add_test(NAME collect COMMAND collect_test)

    # #2117: every reclaim refusal is answered and counted, and a link teardown is never
    # refused its park (its entry is reserved when the connection is created).
    add_executable(reclaim_refusal_test reclaim_refusal_test.cpp)
    target_link_libraries(reclaim_refusal_test PRIVATE libtracer)
    libtracer_test_warnings(reclaim_refusal_test)
    add_test(NAME reclaim_refusal COMMAND reclaim_refusal_test)
    add_executable(qsbr_epoch_wrap_test qsbr_epoch_wrap_test.cpp)
    target_link_libraries(qsbr_epoch_wrap_test PRIVATE libtracer)
    libtracer_test_warnings(qsbr_epoch_wrap_test)
    add_test(NAME qsbr_epoch_wrap COMMAND qsbr_epoch_wrap_test)
    # drain_ripe judges the pair it claimed: readers hold the published object across a
    # bracket while a writer retires and the shared table is drained and refilled concurrently.
    # A stress test (a few seconds), and a TSan target.
    add_executable(qsbr_drain_claim_test qsbr_drain_claim_test.cpp)
    target_link_libraries(qsbr_drain_claim_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(qsbr_drain_claim_test)
    add_test(NAME qsbr_drain_claim COMMAND qsbr_drain_claim_test)
    # #2123: a bracket and an edge pin opened from a thread_local destructor that runs after
    # the thread gave its cells back. No free gets through; a TSan and ASan target.
    add_executable(qsbr_exit_order_test qsbr_exit_order_test.cpp)
    target_link_libraries(qsbr_exit_order_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(qsbr_exit_order_test)
    add_test(NAME qsbr_exit_order COMMAND qsbr_exit_order_test)
endif()

# #82 — in-band :children[] SPEC vertex creation (ADR-0017). Reads the shared `spec/`
# conformance vectors (#877).
add_executable(children_test children_test.cpp)
target_link_libraries(children_test PRIVATE libtracer)
libtracer_test_warnings(children_test)
add_test(NAME children COMMAND children_test)

# L4 fold, Slice 0 — folded :children projection is byte-identical to the materialized
# serialize and is a genuine scatter-gather rope the tlv_view cursor walks.
add_executable(child_prefix_test child_prefix_test.cpp)
target_link_libraries(child_prefix_test PRIVATE libtracer)
libtracer_test_warnings(child_prefix_test)
add_test(NAME child_prefix COMMAND child_prefix_test)

add_executable(folded_children_test folded_children_test.cpp)
target_link_libraries(folded_children_test PRIVATE libtracer)
libtracer_test_warnings(folded_children_test)
add_test(NAME folded_children COMMAND folded_children_test)

# RFC-0005 — subtree subscriptions (vertical bubbling), branch-write (POINT)
# decomposition, and write-creates (mkdir-p, CREATE-gated).
add_executable(subtree_test subtree_test.cpp)
target_link_libraries(subtree_test PRIVATE libtracer)
libtracer_test_warnings(subtree_test)
add_test(NAME subtree COMMAND subtree_test)

# RFC-0005 §C follow-on — the composed subtree-snapshot read: a plain READ of a
# branch serves the folded POINT tree (per-node stored TLVs verbatim, ACL-pruned,
# zero flatten). Differential over randomized shapes, branch-write round-trip,
# ACL prune, leaf/handler regression, and zero-copy link accounting.
add_executable(subtree_read_test subtree_read_test.cpp)
target_link_libraries(subtree_read_test PRIVATE libtracer)
libtracer_test_warnings(subtree_read_test)
add_test(NAME subtree_snapshot COMMAND subtree_read_test)
# #2846: a subtree walk yields to a thread waiting for the map lock exclusively. Parked by a
# hook, released by events, never a clock; a TSan target.
add_executable(walk_yield_test walk_yield_test.cpp)
target_link_libraries(walk_yield_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(walk_yield_test)
add_test(NAME walk_yield COMMAND walk_yield_test)
set_tests_properties(walk_yield PROPERTIES TIMEOUT 300)

# #2872 — a subtree walk's tables draw from the receiving link's source: the composed read and
# the `:children[]` listing given a source draw only from it, a refusing one answers
# BACKPRESSURE with no fallback, and the resolver passes `inbound_ref_t::walk` through.
# Net-plane only: its resolver case links `op_resolver_t::resolve` (MODULE GATING, above).
if(LIBTRACER_NET_PLANE)
    add_executable(walk_source_test walk_source_test.cpp)
    target_link_libraries(walk_source_test PRIVATE libtracer)
    libtracer_test_warnings(walk_source_test)
    add_test(NAME walk_source COMMAND walk_source_test)
endif()

# RFC-0025 §4.1.2 (Amendment 3, clause 5) — propagate's FOLD emission mode: ONE
# RFC-0005 §B branch-write frame per swept subtree instead of RFC-0008 §D's one
# FWD{WRITE} per selected vertex. Asserts the default does not move, the fold-vs-
# default per-leaf differential is byte-identical, the root carries its leading
# NAME, trailer-carrying nodes are rejected (not stripped), a selected STREAM is
# refused, and disjoint subtrees are SEVERAL frames (the retired-LIST ban).
add_executable(propagate_fold_test propagate_fold_test.cpp)
target_link_libraries(propagate_fold_test PRIVATE libtracer)
# Pins stream/fold-carries-composed-batch byte-exactly against the emitted frame (#1468).
libtracer_test_warnings(propagate_fold_test)
add_test(NAME propagate_fold COMMAND propagate_fold_test)

# ADR-0041 — terminus arena decoder: decode<->decode_into equivalence over every
# conformance vector + the span/canonical/zero-spill contract.
add_executable(tlv_arena_test tlv_arena_test.cpp)
target_link_libraries(tlv_arena_test PRIVATE libtracer)
libtracer_test_warnings(tlv_arena_test)
add_test(NAME tlv_arena COMMAND tlv_arena_test)

# #1648 — the in-place TLV walker (tlv_node_t / tlv_children_t): its surface and the
# zero-allocation property, measured by this binary's own global operator-new counter.
add_executable(tlv_children_test tlv_children_test.cpp)
target_link_libraries(tlv_children_test PRIVATE libtracer)
libtracer_test_warnings(tlv_children_test)
add_test(NAME tlv_children COMMAND tlv_children_test)

if(LIBTRACER_NET_PLANE)
    # #739 — subscribe_toward: a local producer bound toward a mount-path target through
    # the shared strip-K descent (no caller-side link/route hand-split).
    add_executable(subscribe_toward_test subscribe_toward_test.cpp)
    target_link_libraries(subscribe_toward_test PRIVATE libtracer)
    libtracer_test_warnings(subscribe_toward_test)
    add_test(NAME subscribe_toward COMMAND subscribe_toward_test)
endif()

if(LIBTRACER_NET_PLANE)
    # #684 — the rebind-vs-forward race on the published mount run (a TSan vehicle that is
    # also a functional misroute detector on every build).
    add_executable(registry_rebind_race_test registry_rebind_race_test.cpp)
    target_link_libraries(registry_rebind_race_test PRIVATE libtracer)
    libtracer_test_warnings(registry_rebind_race_test)
    add_test(NAME registry_rebind_race COMMAND registry_rebind_race_test)
    # A terminus op made inside a retire is refused, by PAIR and by NAME: the access check
    # tests the vertex's registration again after reading its ACEs (a TSan vehicle too).
    add_executable(terminus_retire_race_test terminus_retire_race_test.cpp)
    target_link_libraries(terminus_retire_race_test PRIVATE libtracer)
    libtracer_test_warnings(terminus_retire_race_test)
    add_test(NAME terminus_retire_race COMMAND terminus_retire_race_test)
endif()

if(LIBTRACER_NET_PLANE)
    # #914 — the router's five sink pairs are published as a unit: a setter racing the frame
    # path can no longer hand a new `fn` the previous sink's `ctx` (TSan vehicle + a functional
    # wrong-context detector on every build).
    add_executable(fwd_sink_race_test fwd_sink_race_test.cpp)
    target_link_libraries(fwd_sink_race_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(fwd_sink_race_test)
    add_test(NAME fwd_sink_race COMMAND fwd_sink_race_test)
endif()

# #1049 — the L4 analogue: graph_t's five configuration seams under a setter storm. The
# three callback seams carry the same wrong-context detector as #914's; the child-type
# catalog and the identity record (served ABOVE the READ gate, to an unauthenticated peer)
# assert their legal-outcome sets instead, and are TSan/ASan vehicles.
add_executable(graph_config_race_test graph_config_race_test.cpp)
target_link_libraries(graph_config_race_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(graph_config_race_test)
add_test(NAME graph_config_race COMMAND graph_config_race_test)
# A bound, not a budget: the scenario takes about 25 s under TSan on a workstation. A storm
# whose work scales with the table again (the 200000-filler catalog on a sorted table ran past
# the TSan job's 35-minute limit) fails here, naming the test, instead of wedging the job.
set_tests_properties(graph_config_race PROPERTIES TIMEOUT 300)

if(LIBTRACER_NET_PLANE)
    # #419 — the two-mount route: one dst crossing TWO net/<module>/<name> mounts, driven
    # through three in-process routers chained by loopback link pairs. The behavioural binding
    # for the fwd/fwd-routed-two-mount conformance vector (HARNESS.md: a vector gates the codec
    # only), and the first FWD test in the tree with more than one forwarder.
    add_executable(fwd_two_mount_test fwd_two_mount_test.cpp)
    target_link_libraries(fwd_two_mount_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_two_mount_test)
    add_test(NAME fwd_two_mount COMMAND fwd_two_mount_test)

    # #1650: the admission context's LINK claim — a filter sees the transport-catalog
    # (kind, role) of the link a write arrived on, so the same FWD{WRITE} can be admitted from
    # a dialled peer link and refused from a session a ws listener accepted.
    add_executable(admission_link_kind_test admission_link_kind_test.cpp)
    target_link_libraries(admission_link_kind_test PRIVATE libtracer)
    libtracer_test_warnings(admission_link_kind_test)
    add_test(NAME admission_link_kind COMMAND admission_link_kind_test)

    # #1841: the session-admission seam — an embedder holds each session to a subscription
    # budget (refused BACKPRESSURE before the edge exists) and refunds it at the session's
    # departure. Skips in a build that binds kSessionAdmission = false.
    add_executable(session_admission_test session_admission_test.cpp)
    target_link_libraries(session_admission_test PRIVATE libtracer)
    libtracer_test_warnings(session_admission_test)
    add_test(NAME session_admission COMMAND session_admission_test)

    # #2814: an edge's admission charges (listener count, link hold, session charge, index
    # entry) are one record — a refusal at any step leaves nothing charged, and a replace is
    # net zero on every charge. Skips in a build that binds kSessionAdmission = false.
    add_executable(admission_record_test admission_record_test.cpp)
    target_link_libraries(admission_record_test PRIVATE libtracer)
    libtracer_test_warnings(admission_record_test)
    add_test(NAME admission_record COMMAND admission_record_test)

    # #1878: the app-field on-demand read seam — a declared field's read answers the owner's
    # live value, locally and over a link, and a refused client write never reads back.
    add_executable(app_field_read_hook_test app_field_read_hook_test.cpp)
    target_link_libraries(app_field_read_hook_test PRIVATE libtracer)
    libtracer_test_warnings(app_field_read_hook_test)
    add_test(NAME app_field_read_hook COMMAND app_field_read_hook_test)
endif()

# M1 — conformance harness (links the built library).
add_executable(conformance_runner conformance_runner.cpp)
target_link_libraries(conformance_runner PRIVATE libtracer)
libtracer_test_warnings(conformance_runner)
add_test(NAME conformance COMMAND conformance_runner)

# The Noise link's crypto backend (#2072), only when LIBTRACER_NOISE_CRYPTO names one: the
# runner then also replays the noise/ transcripts (RFC-0033 Appendix A) on that backend, and
# security_noise_test proves the backend seam, its refusals and its allocation counts.
if(TARGET libtracer_noise)
    target_link_libraries(conformance_runner PRIVATE libtracer_noise)
    add_executable(security_noise_test security_noise_test.cpp)
    target_link_libraries(security_noise_test PRIVATE libtracer_noise)
    libtracer_test_warnings(security_noise_test)
    add_test(NAME security_noise COMMAND security_noise_test)
endif()

# M2 — substrate harness (links the built library; atomic refcounts).
add_executable(substrate_test substrate_test.cpp)
target_link_libraries(substrate_test PRIVATE libtracer)
libtracer_test_warnings(substrate_test)
add_test(NAME substrate COMMAND substrate_test)

# The source-backed mem_backend_t wrapper's block contract (#873 phase 3): ONE block per
# segment, sized reclaim, aligned payload, null-on-refusal.
add_executable(mem_source_backend_test mem_source_backend_test.cpp)
target_link_libraries(mem_source_backend_test PRIVATE libtracer)
libtracer_test_warnings(mem_source_backend_test)
add_test(NAME mem_source_backend COMMAND mem_source_backend_test)

# The placement module's request sizes (#1768, #1775): a counting allocator and a counting
# source pin the bytes each segment asks for, either side of every size-class boundary.
add_executable(placement_request_size_test placement_request_size_test.cpp)
target_link_libraries(placement_request_size_test PRIVATE libtracer)
libtracer_test_warnings(placement_request_size_test)
add_test(NAME placement_request_size COMMAND placement_request_size_test)

# #1777: the size-classed slab pool and the host default root — classes, cap release, trim,
# the refusal census, whole-slab-only platform requests, and concurrent writers (tsan lane).
add_executable(slab_pool_test slab_pool_test.cpp)
target_link_libraries(slab_pool_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(slab_pool_test)
add_test(NAME slab_pool COMMAND slab_pool_test)

# The MCU default root (#1783): the static arena and its size-classed sub-pools, over a local
# region (a host build's default root is the slab pool, so the arena is tested directly).
add_executable(mem_arena_test mem_arena_test.cpp)
target_link_libraries(mem_arena_test PRIVATE libtracer)
libtracer_test_warnings(mem_arena_test)
add_test(NAME mem_arena COMMAND mem_arena_test)

# vertex_t verb interface — a BARE vertex (no graph_t): store/LKV, STREAM ring trim +
# drain cursor, await wake, edge snapshot under concurrent add, ACL verbs.
add_executable(vertex_test vertex_test.cpp)
target_link_libraries(vertex_test PRIVATE libtracer)
libtracer_test_warnings(vertex_test)
add_test(NAME vertex COMMAND vertex_test)

# M3 — L4 graph-runtime harness (single-threaded checks + multithreaded stress).
# The vertex RAM-diet regression gate (#361): compile-time sizeof(vertex_t) ceilings
# plus runtime probes of the lazy cold-extension allocation. static_asserts fire at
# build time; the runtime half runs as an ordinary ctest.
add_executable(vertex_size_test vertex_size_test.cpp)
target_link_libraries(vertex_size_test PRIVATE libtracer)
libtracer_test_warnings(vertex_size_test)
add_test(NAME vertex_size COMMAND vertex_size_test)

# #652 — the leaf/branch fork of graph_t::read, now answered from a bit on the vertex
# instead of a map-lock-guarded child walk. Setting the bit was already covered; CLEARING
# it was not (nothing in the suite retired a vertex and then read its parent), and that
# transition is the whole risk: a stuck bit sends a leaf read down the composed path or
# drops every descendant from a branch read. Ends on a reader/registrar race for TSan.
add_executable(read_fork_test read_fork_test.cpp)
target_link_libraries(read_fork_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(read_fork_test)
add_test(NAME read_fork COMMAND read_fork_test)

# ADR-0069 — both LKV slot policies, named explicitly rather than through the
# `lkv_slot_t` alias, so ONE leg covers the binding this build did not choose. The
# hazard slot is lock-free reclamation, so the legs that matter are the sanitizer
# ones: contract, ownership across a replace, reclamation, concurrent read/write,
# the parked-set bound ADR-0069 §2 chose hazard for, and the exhausted registry.
add_executable(lkv_slot_test lkv_slot_test.cpp)
target_link_libraries(lkv_slot_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(lkv_slot_test)
add_test(NAME lkv_slot COMMAND lkv_slot_test)
# #1782 — the hazard node class and its slab source survive static destruction: nodes returned
# after the library's statics are torn down still release slabs through a live source. The test
# compiles its OWN copy of the node-class TU at -O0, which shadows the archive member: an
# optimized build drops the destructor's vptr store, so a call into a destroyed source would
# still "work" there, and the defect this pins (a source outside the never-destroyed storage)
# reads as a pass. At -O0 it is a pure virtual call.
add_executable(lkv_node_class_exit_test lkv_node_class_exit_test.cpp
                                        ${CMAKE_CURRENT_SOURCE_DIR}/../src/lkv_node_pool.cpp)
target_compile_options(lkv_node_class_exit_test PRIVATE -O0 -fno-lifetime-dse)
target_link_libraries(lkv_node_class_exit_test PRIVATE libtracer)
libtracer_test_warnings(lkv_node_class_exit_test)
add_test(NAME lkv_node_class_exit COMMAND lkv_node_class_exit_test)
set_property(TEST lkv_node_class_exit PROPERTY PASS_REGULAR_EXPRESSION
             "returned the held nodes after static destruction: ok")

# RFC-0028 slice 3 — `value_t`: one intrusive refcounted block per publish, drawn from the
# vertex's injected source; the slot is one word. Pins the block and vertex shapes, the
# handle's reference discipline, one-draw-per-write, and refusal-as-BACKPRESSURE.
add_executable(value_test value_test.cpp)
target_link_libraries(value_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(value_test)
add_test(NAME value COMMAND value_test)

# RFC-0028 slice 4 — target adopt: a subscription's target leg takes a reference on the
# published block instead of minting its own, so K stored targets cost one block per publish.
# Pins identity, the admission filter on the shared block, a STREAM target's ring, and the two
# shapes that still clone (caller-owned storage, a HANDLER target).
add_executable(target_adopt_test target_adopt_test.cpp)
target_link_libraries(target_adopt_test PRIVATE libtracer)
libtracer_test_warnings(target_adopt_test)
add_test(NAME target_adopt COMMAND target_adopt_test)

# RFC-0028 slice 6 — retention_t { NONE, LAST, N } per vertex and per app field (D4): a `wo`
# field stores nothing (its write reaches the seam, `values` is never allocated); a NONE value
# vertex relays from the stack and reads NOT_FOUND after a delivered write; the STREAM ring's
# entries live in their own reservations on the injected source, not on the global heap.
add_executable(retention_test retention_test.cpp)
target_link_libraries(retention_test PRIVATE libtracer)
libtracer_test_warnings(retention_test)
add_test(NAME retention COMMAND retention_test)

# #1621/#2655: await waking on every role, and both rmw_counter_t bindings counting exactly.
add_executable(await_wake_test await_wake_test.cpp)
target_link_libraries(await_wake_test PRIVATE libtracer)
libtracer_test_warnings(await_wake_test)
add_test(NAME await_wake COMMAND await_wake_test)

# #2669: set_policy refuses a vertex that is no longer registered.
add_executable(retired_policy_test retired_policy_test.cpp)
target_link_libraries(retired_policy_test PRIVATE libtracer)
libtracer_test_warnings(retired_policy_test)
add_test(NAME retired_policy COMMAND retired_policy_test)

# #1708: kInlineFanout. The same graph-API test at the host default (8, the test build's
# libtracer) and at the ESP chip value (2, a second copy of the required core over
# tests/narrow_fanout): fan-out below, at and past the inline width all deliver, and the
# overflow path truncates nothing.
add_executable(inline_fanout_test inline_fanout_test.cpp)
target_link_libraries(inline_fanout_test PRIVATE libtracer)
target_compile_definitions(inline_fanout_test PRIVATE EXPECT_INLINE_FANOUT=8)
libtracer_test_warnings(inline_fanout_test)
add_test(NAME inline_fanout COMMAND inline_fanout_test)

add_library(libtracer_narrow_fanout STATIC ${LIBTRACER_SOURCES_REQUIRED})
target_include_directories(libtracer_narrow_fanout BEFORE PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/narrow_fanout)
target_include_directories(libtracer_narrow_fanout PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(libtracer_narrow_fanout PUBLIC Threads::Threads)
target_compile_features(libtracer_narrow_fanout PUBLIC cxx_std_23)

add_executable(inline_fanout_narrow_test inline_fanout_test.cpp)
target_link_libraries(inline_fanout_narrow_test PRIVATE libtracer_narrow_fanout)
target_compile_definitions(inline_fanout_narrow_test PRIVATE EXPECT_INLINE_FANOUT=2)
libtracer_test_warnings(inline_fanout_narrow_test)
add_test(NAME inline_fanout_narrow COMMAND inline_fanout_narrow_test)

# #361 §5 / ADR-0039 §1 — graph_t's injected memory_resource: per-write LKV
# allocations route through it (counting pass-through), released in full at
# graph destruction; a default graph never touches a foreign resource.
add_executable(graph_pmr_test graph_pmr_test.cpp)
target_link_libraries(graph_pmr_test PRIVATE libtracer)
libtracer_test_warnings(graph_pmr_test)
add_test(NAME graph_pmr COMMAND graph_pmr_test)

# RFC-0030 §5 — the path object: element 0, the canonical fallback, the inline chain cache.
add_executable(path_object_test path_object_test.cpp)
target_link_libraries(path_object_test PRIVATE libtracer)
libtracer_test_warnings(path_object_test)
add_test(NAME path_object COMMAND path_object_test)

add_executable(graph_value_backend_test graph_value_backend_test.cpp)
target_link_libraries(graph_value_backend_test PRIVATE libtracer)
libtracer_test_warnings(graph_value_backend_test)
add_test(NAME graph_value_backend COMMAND graph_value_backend_test)

# #831 — the composed-root folded READ's per-node POINT headers draw from the ADR-0060 value
# seam, not view::heap_alloc's global heap; exhaustion answered by value.
add_executable(folded_read_backend_test folded_read_backend_test.cpp)
target_link_libraries(folded_read_backend_test PRIVATE libtracer)
libtracer_test_warnings(folded_read_backend_test)
add_test(NAME folded_read_backend COMMAND folded_read_backend_test)

if(LIBTRACER_NET_PLANE)
    # #981 — the two try_* sites that migrated off the -fno-exceptions probe window
    # (read_subtree_folded's collect stack, deliver_remote's egress iov table) really draw from
    # the injected block_source_t, and answer its exhaustion by value. The injector refuses ONE
    # exact block shape so the refusal is attributable, and every armed case asserts a positive
    # "the seam was asked" instrument first — revert either migration and both halves redden.
    # (Links fwd_router_t::deliver_remote, so the target needs the net plane.)
    add_executable(try_probe_window_test try_probe_window_test.cpp)
    target_link_libraries(try_probe_window_test PRIVATE libtracer)
    libtracer_test_warnings(try_probe_window_test)
    add_test(NAME try_probe_window COMMAND try_probe_window_test)

    # #477 — the store/delivery path's nothrow soft-fail discipline: OOM injected through
    # tr::detail::probe_fail_hook_t::hook (store => BACKPRESSURE, delivery => drop/defer, never abort).
    add_executable(graph_oom_softfail_test graph_oom_softfail_test.cpp)
    target_link_libraries(graph_oom_softfail_test PRIVATE libtracer)
    libtracer_test_warnings(graph_oom_softfail_test)
    add_test(NAME graph_oom_softfail COMMAND graph_oom_softfail_test)
endif()

# #1778: every growth site of the graph core driven to exhaustion of its table source, and the
# setup-time exhaustion message (ADR-0056 amendment, ADR-0083).
add_executable(graph_seam_refusal_test graph_seam_refusal_test.cpp)
target_link_libraries(graph_seam_refusal_test PRIVATE libtracer)
libtracer_test_warnings(graph_seam_refusal_test)
add_test(NAME graph_seam_refusal COMMAND graph_seam_refusal_test)

# ADR-0060 §2 thread-safe pool value_backend: concurrent alloc + cross-thread reclaim
# (the tsan job in core-ci.yml builds this with -fsanitize=thread and runs it).
add_executable(mem_sync_pool_test mem_sync_pool_test.cpp)
target_link_libraries(mem_sync_pool_test PRIVATE libtracer)
libtracer_test_warnings(mem_sync_pool_test)
add_test(NAME mem_sync_pool COMMAND mem_sync_pool_test)

# #770 — the synchronisation POLICY seam of mem::synchronized_pool_t: the injected
# critical section is taken on every alloc/destroy, no slot is handed to two live
# segments, and the free list survives the storm. Sanitizer-independent (it counts and
# compares), so it fires in the ordinary ctest run as well as under the tsan job.
#
# THE ABLATION, run by hand (deliberately not an add_test — "the race manifests" is a
# probabilistic pass condition, and a flaky green is worse than none):
#   g++ -std=c++23 -O2 -pthread -DLIBTRACER_ABLATE_POOL_SYNC -I core/include \
#       core/tests/mem_sync_policy_test.cpp core/src/mem_pool.cpp core/src/mem_heap.cpp \
#       core/src/backend_set.cpp core/src/mem_source.cpp -o ablate
# (Only these TUs — core/src/*.cpp would drag in the msquic-dependent transports.)
# The ablated build dies on the corruption (typically SIGSEGV in the mangled free list
# before the counters even print); the unablated build reports OK.
add_executable(mem_sync_policy_test mem_sync_policy_test.cpp)
target_link_libraries(mem_sync_policy_test PRIVATE libtracer)
libtracer_test_warnings(mem_sync_policy_test)
add_test(NAME mem_sync_policy COMMAND mem_sync_policy_test)

# RFC-0008 Amendment 2 (#1506) — the non-retaining-vertex contract: `await` serves the
# role-dispatched read, and `assign` / `propagate` refuse by value at a vertex that retains
# no last-known-value. Five vectors, each with a positive control.
add_executable(admission_seam_test admission_seam_test.cpp)
target_link_libraries(admission_seam_test PRIVATE libtracer)
libtracer_test_warnings(admission_seam_test)
add_test(NAME admission_seam COMMAND admission_seam_test)

# #2032 — re-registering at one vertex address reuses its admission and payload-right
# declaration nodes: N register/retire cycles hold the table source flat after the first, and
# every cycle is served its own hooks, rows and catalog, never a previous occupant's.
add_executable(declaration_churn_test declaration_churn_test.cpp)
target_link_libraries(declaration_churn_test PRIVATE libtracer)
libtracer_test_warnings(declaration_churn_test)
add_test(NAME declaration_churn COMMAND declaration_churn_test)

# #2032 — the two-sided sequence latch the declaration nodes publish through, under a tight
# publish/read hammer, with an unlatched control arm that proves the hammer can see a tear.
add_executable(seq_latch_test seq_latch_test.cpp)
target_link_libraries(seq_latch_test PRIVATE libtracer)
libtracer_test_warnings(seq_latch_test)
add_test(NAME seq_latch COMMAND seq_latch_test)

add_executable(nonretaining_contract_test nonretaining_contract_test.cpp)
target_link_libraries(nonretaining_contract_test PRIVATE libtracer)
libtracer_test_warnings(nonretaining_contract_test)
add_test(NAME nonretaining_contract COMMAND nonretaining_contract_test)

# RFC-0028 slice 9 (#1626): the ingress loan. alloc_rx reserves a value header in a large
# receive block, value_t::make places the stored value there once (no source draw), and a
# graph write of a loaned frame stores it that way end to end.
add_executable(rx_loan_test rx_loan_test.cpp)
target_link_libraries(rx_loan_test PRIVATE libtracer)
libtracer_test_warnings(rx_loan_test)
add_test(NAME rx_loan COMMAND rx_loan_test)

add_executable(graph_test graph_test.cpp)
target_link_libraries(graph_test PRIVATE libtracer)
libtracer_test_warnings(graph_test)
add_test(NAME graph COMMAND graph_test)

# RFC-0010 - owner app fields: the field descriptor table, `:settings.app.*` gating,
# the two-part `:schema`, container reads, and the announce-write convention.
# #406 / RFC-0011 — the node identity facet: the byte-exact 60-byte ed25519 record,
# served identically at EVERY vertex (the node-scoped cross-path key), PRE-AUTH through
# a closed ACL (the key is what an unauthenticated peer needs to pin), and absent —
# SCHEMA_NOT_FOUND — on a keyless node. No crypto: the record is a claim.
add_executable(identity_test identity_test.cpp)
target_link_libraries(identity_test PRIVATE libtracer)
libtracer_test_warnings(identity_test)
add_test(NAME identity COMMAND identity_test)

# #1503 step 5 / RFC-0010 Amendment 1 — the node-scoped `:stats` seam census: one READ is
# one seam is the whole counter block in ONE SETTINGS TLV, node-scoped like `:identity` but
# with the gating INVERTED (the VALUE sits BELOW the READ gate; only NAME validity resolves
# above it), read-only, and never awaitable.
add_executable(stats_field_test stats_field_test.cpp)
target_link_libraries(stats_field_test PRIVATE libtracer)
libtracer_test_warnings(stats_field_test)
add_test(NAME stats_field COMMAND stats_field_test)

add_executable(app_fields_test app_fields_test.cpp)
target_link_libraries(app_fields_test PRIVATE libtracer)
libtracer_test_warnings(app_fields_test)
add_test(NAME app_fields COMMAND app_fields_test)

# #2107 — RFC-0010 Amendment 5: the borrowed intent document on `:schema` (four document x
# table cases, the two schema/owner-intent-document vectors, a shared span, and a replace or
# clear racing a read, which the tsan lane runs).
add_executable(intent_document_test intent_document_test.cpp)
target_link_libraries(intent_document_test PRIVATE libtracer)
libtracer_test_warnings(intent_document_test)
add_test(NAME intent_document COMMAND intent_document_test)

# #869 — the field surface's READ/WRITE dispatch parity. The full field x selector matrix
# through both doors (the characterization net behind the shared shape classifiers), the
# three-door subscriber admission parity, and the pinned read/write divergences
# (:subscribers[*], :acl[0], :settings[0].app.<name>) that need an RFC to close.
add_executable(field_dispatch_test field_dispatch_test.cpp)
target_link_libraries(field_dispatch_test PRIVATE libtracer)
libtracer_test_warnings(field_dispatch_test)
add_test(NAME field_dispatch COMMAND field_dispatch_test)

if(LIBTRACER_NET_PLANE)
    # RFC-0022 (as amended) — the per-subscription delivery policy, the removed vertex knobs,
    # and §3.F: the two surviving storage declarations are owner-side and inherited by NOBODY.
    add_executable(qos_policy_test qos_policy_test.cpp)
    target_link_libraries(qos_policy_test PRIVATE libtracer)
    libtracer_test_warnings(qos_policy_test)
    add_test(NAME qos_policy COMMAND qos_policy_test)
endif()

if(LIBTRACER_NET_PLANE)
    # RFC-0004 / ADR-0035 slice 2 — local FWD operation resolution + zero-copy FWD{REPLY}.
    add_executable(op_resolve_test op_resolve_test.cpp)
    target_link_libraries(op_resolve_test PRIVATE libtracer)
    libtracer_test_warnings(op_resolve_test)
    add_test(NAME op_resolve COMMAND op_resolve_test)

    # #2226: config_t::kDefaultShareHint. The same COPY-build-wide test over three copies of
    # the core (tests/copy_default), one per default root: slab pool, static arena, heap root.
    # The default build's half (an undeclared vertex follows the trait) is op_resolve_test's.
    foreach(_root IN ITEMS 0 1 2)
        add_library(libtracer_copy_default_${_root} STATIC
            ${LIBTRACER_SOURCES_REQUIRED} ${LIBTRACER_SOURCES_NET_PLANE})
        target_include_directories(libtracer_copy_default_${_root} BEFORE PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/copy_default)
        target_include_directories(libtracer_copy_default_${_root} PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/../include)
        target_compile_definitions(libtracer_copy_default_${_root} PUBLIC
            LT_COPY_DEFAULT_ROOT=${_root})
        target_link_libraries(libtracer_copy_default_${_root} PUBLIC Threads::Threads)
        target_compile_features(libtracer_copy_default_${_root} PUBLIC cxx_std_23)

        add_executable(share_hint_default_${_root}_test share_hint_default_test.cpp)
        target_link_libraries(share_hint_default_${_root}_test PRIVATE
            libtracer_copy_default_${_root})
        libtracer_test_warnings(share_hint_default_${_root}_test)
        add_test(NAME share_hint_default_${_root} COMMAND share_hint_default_${_root}_test)
    endforeach()
endif()

if(LIBTRACER_NET_PLANE)
    # ADR-0053 §7 (3c-ii) — differential oracle: the owning rope-tier resolver
    # (resolve(tlv_view_t)) must produce byte-identical replies to the span-tier
    # arena resolver for the same request under every rope fragmentation.
    add_executable(op_resolve_view_test op_resolve_view_test.cpp)
    target_link_libraries(op_resolve_view_test PRIVATE libtracer)
    libtracer_test_warnings(op_resolve_view_test)
    add_test(NAME op_resolve_view COMMAND op_resolve_view_test)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_WS)
    # RFC-0004 / ADR-0035 slice 3 — multi-hop FWD forwarding + zero-copy src
    # accumulation over LIVE transport_ws (client -> A forwarder -> B terminus).
    add_executable(fwd_multihop_test fwd_multihop_test.cpp)
    target_link_libraries(fwd_multihop_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_multihop_test)
    # RFC-0025 §4.2.1 clause 4: it binds `stream/tf1-reserved`'s relay arm — a TF=1 root
    # crossing live hops verbatim.
    add_test(NAME fwd_multihop COMMAND fwd_multihop_test)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_WS)
    # #491 / RFC-0021 — third-party orchestration end-to-end over LIVE production wiring
    # (three full nodes, config-constructed ws sockets): orchestrator C creates B's link
    # toward A through the creator surface, writes the subscription with the offline-composed
    # B-rooted target, departs; delivery B -> A must continue.
    add_executable(orchestrate_depart_test orchestrate_depart_test.cpp)
    target_link_libraries(orchestrate_depart_test PRIVATE libtracer)
    libtracer_test_warnings(orchestrate_depart_test)
    add_test(NAME orchestrate_depart COMMAND orchestrate_depart_test)
endif()

if(LIBTRACER_NET_PLANE)
    # #375 — a HANDLER's on_write receives the writer's SUBJECT (tr::graph::write_ctx_t). Pins the
    # empty-token OWNER sentinel on both local doors, two links reaching one handler as two
    # distinct subjects, TWO PEERS ON ONE LINK staying distinguishable (the collapse #375
    # reported), and a delivered subscription presenting the EDGE's fan-in context.
    add_executable(write_ctx_test write_ctx_test.cpp)
    target_link_libraries(write_ctx_test PRIVATE libtracer)
    libtracer_test_warnings(write_ctx_test)
    add_test(NAME write_ctx COMMAND write_ctx_test)
endif()

if(LIBTRACER_NET_PLANE)
    # RFC-0004 / ADR-0035 slice 4 (#136) — the PRODUCER auto fan-out: a plain graph.write to a
    # vertex with a remote subscriber delivers a full-route FWD{WRITE} with no explicit send.
    # Covers the transient-local latch, and an older peer's retired COMPACT opt-in and
    # ADVERTISE / COMPACT / HANDLE_NACK frames meeting the unknown-member treatment (#1951).
    add_executable(fwd_fanout_test fwd_fanout_test.cpp)
    target_link_libraries(fwd_fanout_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_fanout_test)
    # Feeds the RFC-0032 retired-code and retired-key vectors' own bytes to the router.
    add_test(NAME fwd_fanout COMMAND fwd_fanout_test)

    # RFC-0030 §9.7 (#1932): a `:subscribers[]` append answers its entry's slot and generation, a
    # duplicate append is idempotent (a lost-reply retry and two racing appenders), and an
    # address that carries a generation names that entry for a read, a replace and a clear.
    add_executable(subscriber_identity_test subscriber_identity_test.cpp)
    target_link_libraries(subscriber_identity_test PRIVATE libtracer)
    libtracer_test_warnings(subscriber_identity_test)
    add_test(NAME subscriber_identity COMMAND subscriber_identity_test)
endif()

# RFC-0009 §D extended to peer departure — subscriber-edge eviction on link teardown:
# evict_link_edges scoping + RFC-0005 counter unwind, §D.2 slot reuse/index stability,
# fwd_router link_down (evict), the add_child departure-notifier seam
# (p2p down / bus peer-down), and a concurrent writer x evict race (the TSan gate).
# Per-cause delivery-drop counters: a path-target edge whose delivery cannot happen drops
# it (specified) and now says so (graph_t::delivery_drops).
add_executable(delivery_drops_test delivery_drops_test.cpp)
target_link_libraries(delivery_drops_test PRIVATE libtracer)
libtracer_test_warnings(delivery_drops_test)
add_test(NAME delivery_drops COMMAND delivery_drops_test)

if(LIBTRACER_NET_PLANE)
    add_executable(edge_eviction_test edge_eviction_test.cpp)
    target_link_libraries(edge_eviction_test PRIVATE libtracer)
    libtracer_test_warnings(edge_eviction_test)
    add_test(NAME edge_eviction COMMAND edge_eviction_test)

    # #1266 / #1417 — the CARRIED link token. The parts of the carry whose failure mode is a
    # leaked subscriber edge rather than a slow one: node-scoped identity, same-NAME redial,
    # slot reuse, a wrong token refused, the seam's laziness, and the census-bus lazy mint.
    # Deliberately its own file: edge_eviction_test.cpp stays UNMODIFIED by the carry, and
    # that it does is half the evidence that the name doors did not move.
    add_executable(link_token_carry_test link_token_carry_test.cpp)
    target_link_libraries(link_token_carry_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(link_token_carry_test)
    add_test(NAME link_token_carry COMMAND link_token_carry_test)

    # The application's door that clears the subscription edges whose holder no longer has
    # READ (graph_t::expire_subscriptions): a leased grant that has passed, an :acl write that
    # withdrew it, what the door reads from the subject hook's answer, and what it leaves alone.
    add_executable(subscription_expiry_test subscription_expiry_test.cpp)
    target_link_libraries(subscription_expiry_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(subscription_expiry_test)
    add_test(NAME subscription_expiry COMMAND subscription_expiry_test)
endif()

if(LIBTRACER_NET_PLANE)
    # ADR-0053 ④b — the FWD forward hop over a MULTI-LINK rope, without flattening: an oracle
    # equality that every adversarial split routes byte-identically to the contiguous path,
    # plus the terminus flatten fallback.
    add_executable(fwd_terminus_reject_test fwd_terminus_reject_test.cpp)
    target_link_libraries(fwd_terminus_reject_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_terminus_reject_test)
    add_test(NAME fwd_terminus_reject COMMAND fwd_terminus_reject_test)
endif()

if(LIBTRACER_NET_PLANE)
    # #730 — the router's flatten seam: every materialize() draws from the injected
    # mem_backend_t, and a refused flatten is answered by value (never stored empty).
    add_executable(fwd_flatten_backend_test fwd_flatten_backend_test.cpp)
    target_link_libraries(fwd_flatten_backend_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_flatten_backend_test)
    add_test(NAME fwd_flatten_backend COMMAND fwd_flatten_backend_test)

    # #1648 review: the in-place ingress read on a bus-name rejection spills a deep walk
    # into the receiving link's own source, never the process heap (receiver pays).
    add_executable(fwd_ingress_walk_source_test fwd_ingress_walk_source_test.cpp)
    target_link_libraries(fwd_ingress_walk_source_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_ingress_walk_source_test)
    add_test(NAME fwd_ingress_walk_source COMMAND fwd_ingress_walk_source_test)
    # Its one case is the bus-NAME rejection; a bus-closed build answers a skip (exit 77).
    set_tests_properties(fwd_ingress_walk_source PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(LIBTRACER_NET_PLANE)
    # #1503 step 3 — the router's four seam accessors and its COUNTED cold drops: every
    # per-cause counter moves only on its own failure arm, and never on a success.
    add_executable(router_drop_stats_test router_drop_stats_test.cpp)
    target_link_libraries(router_drop_stats_test PRIVATE libtracer)
    libtracer_test_warnings(router_drop_stats_test)
    add_test(NAME router_drop_stats COMMAND router_drop_stats_test)

    add_executable(fwd_terminus_refusal_reply_test fwd_terminus_refusal_reply_test.cpp)
    target_link_libraries(fwd_terminus_refusal_reply_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_terminus_refusal_reply_test)
    add_test(NAME fwd_terminus_refusal_reply COMMAND fwd_terminus_refusal_reply_test)

    # #1709 — a terminus reply leaves through the inbound link with no by-name lookup when
    # that link is point-to-point; a bus keeps its peer resolution.
    add_executable(fwd_terminus_reply_link_test fwd_terminus_reply_link_test.cpp)
    target_link_libraries(fwd_terminus_reply_link_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_terminus_reply_link_test)
    add_test(NAME fwd_terminus_reply_link COMMAND fwd_terminus_reply_link_test)
    # #2580 — the compile-time frame observer: once per inbound frame per link, with its name,
    # before dispatch. A leg with its own fragment binds no counting observer and exits 77.
    add_executable(fwd_frame_observer_test fwd_frame_observer_test.cpp)
    target_link_libraries(fwd_frame_observer_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_frame_observer_test)
    add_test(NAME fwd_frame_observer COMMAND fwd_frame_observer_test)
    set_property(TEST fwd_frame_observer PROPERTY SKIP_RETURN_CODE 77)
    # #2774 — the per-session READ budget: refused only past N while two sessions read in the
    # run, never a WRITE/SUBSCRIBE/REPLY/forward; a TCP listener's slots are its sessions. A
    # leg with its own fragment has the budget off and exits 77.
    if(LIBTRACER_TRANSPORT_TCP)
        add_executable(fwd_read_budget_test fwd_read_budget_test.cpp)
        target_link_libraries(fwd_read_budget_test PRIVATE libtracer)
        libtracer_test_warnings(fwd_read_budget_test)
        add_test(NAME fwd_read_budget COMMAND fwd_read_budget_test)
        set_property(TEST fwd_read_budget PROPERTY SKIP_RETURN_CODE 77)
    endif()

    # ADR-0084 — a remote AWAIT is answered from a one-shot receiver-side waiter charged to
    # the receiving link's rx source, and never holds that link's receive context.
    add_executable(fwd_await_defer_test fwd_await_defer_test.cpp)
    target_link_libraries(fwd_await_defer_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_await_defer_test)
    add_test(NAME fwd_await_defer COMMAND fwd_await_defer_test)
endif()

if(LIBTRACER_NET_PLANE)
    # #2239 — each graph seam is installed on its own and cleared by the party that installed
    # it (a write after the router is destroyed calls nothing), and set_policy changes only the
    # members it names.
    add_executable(hook_ownership_test hook_ownership_test.cpp)
    target_link_libraries(hook_ownership_test PRIVATE libtracer)
    libtracer_test_warnings(hook_ownership_test)
    add_test(NAME hook_ownership COMMAND hook_ownership_test)
endif()

if(LIBTRACER_NET_PLANE)
    # RFC-0010 Amendment 2 (#1503 residual) — the NET-PLANE `:stats` seams: the router
    # registers a sampler UP into the graph, so `router` / `labels` / `link.<child>` are
    # wire-readable; with no router every one of them stays SCHEMA_NOT_FOUND.
    add_executable(stats_net_seam_test stats_net_seam_test.cpp)
    target_link_libraries(stats_net_seam_test PRIVATE libtracer)
    libtracer_test_warnings(stats_net_seam_test)
    add_test(NAME stats_net_seam COMMAND stats_net_seam_test)
endif()

if(LIBTRACER_NET_PLANE)
    # #766 — the TERMINUS half of that seam: the rope-tier flattens one call below
    # resolve_terminus_rope draw from the same injection, and a refusal is answered by
    # value (drop, or an addressed BACKPRESSURE) instead of read as a short span.
    add_executable(terminus_flatten_backend_test terminus_flatten_backend_test.cpp)
    target_link_libraries(terminus_flatten_backend_test PRIVATE libtracer)
    libtracer_test_warnings(terminus_flatten_backend_test)
    add_test(NAME terminus_flatten_backend COMMAND terminus_flatten_backend_test)
endif()

if(LIBTRACER_NET_PLANE)
    # #795 — the terminus reply's EGRESS-construction seam (ADR-0074): the FWD{REPLY}
    # head and the RFC-0024 mint draw from the injected `egress` backend, not the global
    # heap, and a refusal degrades by value (drop, or an addressed BACKPRESSURE).
    add_executable(terminus_egress_backend_test terminus_egress_backend_test.cpp)
    target_link_libraries(terminus_egress_backend_test PRIVATE libtracer)
    libtracer_test_warnings(terminus_egress_backend_test)
    add_test(NAME terminus_egress_backend COMMAND terminus_egress_backend_test)
    add_executable(terminus_rx_draws_test terminus_rx_draws_test.cpp)
    target_link_libraries(terminus_rx_draws_test PRIVATE libtracer)
    libtracer_test_warnings(terminus_rx_draws_test)
    add_test(NAME terminus_rx_draws COMMAND terminus_rx_draws_test)
endif()

if(LIBTRACER_NET_PLANE)
    add_executable(fwd_rope_forward_test fwd_rope_forward_test.cpp)
    target_link_libraries(fwd_rope_forward_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_rope_forward_test)
    add_test(NAME fwd_rope_forward COMMAND fwd_rope_forward_test)
endif()

if(LIBTRACER_NET_PLANE)
    # RFC-0014 §4 S5 (#492) — the link-liveness engine over a scripted transport kind:
    # dormant creation, demand dial, self-heal, refcount gating. Threaded by design;
    # runs under the sanitizer set like the other net-plane tests.
    add_executable(link_liveness_test link_liveness_test.cpp)
    target_link_libraries(link_liveness_test PRIVATE libtracer)
    libtracer_test_warnings(link_liveness_test)
    # RFC-0014 S7-B: it binds the `conn/liveness-enum` vector to the live connection
    # vertex.
    add_test(NAME link_liveness COMMAND link_liveness_test)

    # RFC-0014 S6 (#492) — the control-plane lock-order invariant: `ctl_m_` is never held
    # across a call that can re-enter transport_vertex_t (a subscriber fan-out, an engine
    # or socket thread join). The regressions are DEADLOCKS, so each exercise runs on its
    # own thread behind a watchdog and reports [FAIL] rather than hanging out to the ctest
    # timeout; the TIMEOUT below is only the backstop for the backstop.
    add_executable(net_lock_order_test net_lock_order_test.cpp)
    target_link_libraries(net_lock_order_test PRIVATE libtracer)
    libtracer_test_warnings(net_lock_order_test)
    add_test(NAME net_lock_order COMMAND net_lock_order_test)
    set_tests_properties(net_lock_order PROPERTIES TIMEOUT 180)
endif()

if(LIBTRACER_NET_PLANE)
    # The creator endpoint: SPEC and NAME both gate on WRITE (RFC-0036 §12 Q4, which deleted
    # the RFC-0014 Amendment 2 payload-right table), and its Amendment 3 `conn:schema` catalog.
    add_executable(creator_endpoint_test creator_endpoint_test.cpp)
    target_link_libraries(creator_endpoint_test PRIVATE libtracer)
    libtracer_test_warnings(creator_endpoint_test)
    add_test(NAME creator_endpoint COMMAND creator_endpoint_test)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_UDP AND LIBTRACER_TRANSPORT_WS)
    # #83 Stage-1 — transport/connection as a / vertex (shell over the live fwd path).
    add_executable(transport_vertex_test transport_vertex_test.cpp)
    target_link_libraries(transport_vertex_test PRIVATE libtracer)
    libtracer_test_warnings(transport_vertex_test)
    # RFC-0014 S7-A: it binds the seven `conn/` control-plane vectors to the running
    # creator endpoint.
    add_test(NAME transport_vertex COMMAND transport_vertex_test)
endif()


if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_UDP)
    # M5 — UDP transport harness (raw frame + two-node end-to-end over localhost UDP).
    add_executable(udp_test udp_test.cpp)
    target_link_libraries(udp_test PRIVATE libtracer)
    libtracer_test_warnings(udp_test)
    add_test(NAME udp COMMAND udp_test)
    # The Noise link (#2073): one request and reply over a Noise session, in memory and over
    # UDP between two graph nodes, on the backend LIBTRACER_NOISE_CRYPTO names.
    if(TARGET libtracer_noise)
        add_executable(noise_link_test noise_link_test.cpp)
        target_link_libraries(noise_link_test PRIVATE libtracer libtracer_noise)
        libtracer_test_warnings(noise_link_test)
        add_test(NAME noise_link COMMAND noise_link_test)
    endif()
endif()

if(LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_UDP)
    # #2147 — the wait module's conformance suite and the links on it, run against BOTH
    # adapters (ADR-0071's two-implementations rule): the build's own, and the lwIP adapter in
    # a library of its own (below).
    add_executable(wait_module_test wait_module_test.cpp)
    target_link_libraries(wait_module_test PRIVATE libtracer)
    libtracer_test_warnings(wait_module_test)
    add_test(NAME wait_module COMMAND wait_module_test)
    # The lwIP adapter links its sources through their own records, so it needs a library built
    # with kListedWaitSources bound (#2147): the socket links over the required core, compiled
    # with that adapter and a fragment that binds the knob, as the ESP-IDF component does.
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/listed-wait/libtracer/config_override.hpp
"/**
 * @file
 * @brief GENERATED test fixture: the defaults with the lwIP wait adapter's list link (#2147).
 */
#pragma once

#include <cstddef>

namespace tr::graph {

/** @brief The defaults, with every wait source linked into the lwIP adapter's list. */
struct listed_wait_config_t : default_config_t {
    static constexpr bool kListedWaitSources = true;
    /** @brief A POSIX host receives a borrowed UDP datagram on the stack (#2142). */
    static constexpr std::size_t kUdpStackScratchBytes = 16384;
};

using config_t = listed_wait_config_t;

}  // namespace tr::graph
")
    add_library(libtracer_listed_wait STATIC ${LIBTRACER_SOURCES_REQUIRED}
        ${LIBTRACER_SOURCES_POSIX_ENDPOINT} ${LIBTRACER_SOURCES_TRANSPORT_TCP}
        ${LIBTRACER_SOURCES_TRANSPORT_UDP} ${LIBTRACER_SOURCES_WAIT_POLL}
        ${LIBTRACER_SOURCES_SOCKET_SEND_POSIX})
    target_include_directories(libtracer_listed_wait BEFORE PUBLIC
        ${CMAKE_CURRENT_BINARY_DIR}/listed-wait)
    target_include_directories(libtracer_listed_wait PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
    target_link_libraries(libtracer_listed_wait PUBLIC Threads::Threads)
    target_compile_features(libtracer_listed_wait PUBLIC cxx_std_23)
    add_executable(wait_module_poll_test wait_module_test.cpp)
    target_link_libraries(wait_module_poll_test PRIVATE libtracer_listed_wait)
    libtracer_test_warnings(wait_module_poll_test)
    add_test(NAME wait_module_poll COMMAND wait_module_poll_test)
    # The lwIP adapter's one refusal at attach: a socket past FD_SETSIZE is closed, nobody is
    # evicted.
    add_executable(wait_poll_refusal_test wait_poll_refusal_test.cpp)
    target_link_libraries(wait_poll_refusal_test PRIVATE libtracer_listed_wait)
    libtracer_test_warnings(wait_poll_refusal_test)
    add_test(NAME wait_poll_refusal COMMAND wait_poll_refusal_test)
    set_tests_properties(wait_poll_refusal PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_TCP)
    # M6 — TCP stream transport harness (length-prefix framing: split/coalesced writes,
    # oversize-prefix rejection, ADR-0042 owning delivery + backpressure drain, two-node
    # FWD end-to-end, and a config-created `kind=tcp` connection).
    add_executable(tcp_test tcp_test.cpp)
    target_link_libraries(tcp_test PRIVATE libtracer)
    libtracer_test_warnings(tcp_test)
    add_test(NAME tcp COMMAND tcp_test)
    # #2857 — a tcp dial never blocks its caller: the connect completes on the wait, a silent
    # server is ended by the application's liveness check or a teardown, a refusal is a
    # link-down, and a send before the connect is a counted drop. `shutdown` is wrapped so one case
    # refuses it as lwIP does for a connect in flight.
    add_executable(tcp_dial_nonblocking_test tcp_dial_nonblocking_test.cpp)
    target_link_libraries(tcp_dial_nonblocking_test PRIVATE libtracer)
    target_link_options(tcp_dial_nonblocking_test PRIVATE "-Wl,--wrap=shutdown")
    libtracer_test_warnings(tcp_dial_nonblocking_test)
    add_test(NAME tcp_dial_nonblocking COMMAND tcp_dial_nonblocking_test)
    set_tests_properties(tcp_dial_nonblocking PROPERTIES TIMEOUT 60)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_TCP)
    # RFC-0028 slice 9 (#1620): the retained send. The base lowering is head ++ links
    # byte-exact, and two senders race retained frames onto
    # one TCP dial link (whole, ordered, accounted, every value released once drained).
    add_executable(retained_send_test retained_send_test.cpp)
    target_link_libraries(retained_send_test PRIVATE libtracer)
    libtracer_test_warnings(retained_send_test)
    add_test(NAME retained_send COMMAND retained_send_test)
    set_tests_properties(retained_send PROPERTIES TIMEOUT 240)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_TCP)
    # #1294 — the peer-receiver seam carries an opaque per-peer HANDLE, not a name string:
    # the POD contract (8 B, reserved-zero generation, no null arm), `peer_name` as the one
    # bridge back to the routing plane's name, the minted-handle round trip through delivery,
    # and the generation bump that keeps a recycled slot from inheriting a session identity.
    add_executable(peer_handle_seam_test peer_handle_seam_test.cpp)
    target_link_libraries(peer_handle_seam_test PRIVATE libtracer)
    libtracer_test_warnings(peer_handle_seam_test)
    add_test(NAME peer_handle_seam COMMAND peer_handle_seam_test)
endif()

if(LIBTRACER_TRANSPORT_TCP)
    # #838 — the host twin of #835: a stream send into a peer that stopped reading is BOUNDED
    # (the write mutex is held across it, so an unbounded one froze every sender on the link),
    # the shed frame is counted, and a peer that keeps stalling — or half-takes one record — is
    # closed with attribution instead of blocked on forever. The helper-level arms run over a
    # socketpair whose buffers are full; the last arm drives a real tcp_transport_t against a
    # peer that never reads, which HANGS on the pre-fix code.
    add_executable(send_stall_test send_stall_test.cpp)
    target_link_libraries(send_stall_test PRIVATE libtracer)
    libtracer_test_warnings(send_stall_test)
    add_test(NAME send_stall COMMAND send_stall_test)
    set_tests_properties(send_stall PROPERTIES TIMEOUT 60)
endif()

if(LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_UDP)
    # #3127 — the socket write a chip compiles (socket_send_lwip.cpp), linked AHEAD of the
    # libtracer archive so the archive's C-library write is never pulled in, under lwIP's
    # sendmsg flag rule (-Wl,--wrap=sendmsg): the real tcp and udp transports' gathered frames
    # must reach a loopback peer whole.
    add_executable(lwip_send_flags_test lwip_send_flags_test.cpp
        "${PROJECT_SOURCE_DIR}/src/socket_send_lwip.cpp")
    target_include_directories(lwip_send_flags_test PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(lwip_send_flags_test PRIVATE libtracer)
    target_link_options(lwip_send_flags_test PRIVATE "-Wl,--wrap=sendmsg")
    libtracer_test_warnings(lwip_send_flags_test)
    add_test(NAME lwip_send_flags COMMAND lwip_send_flags_test)
    set_tests_properties(lwip_send_flags PROPERTIES TIMEOUT 60)
endif()

if(LIBTRACER_TRANSPORT_TCP)
    # #2263 — a stream server's broadcast holds no lock across its writes: with one write
    # parked by the link-time wrap, name resolution, a second broadcast, a directed send, an
    # accept and a departure all complete. Run under TSan with `setarch $(uname -m) -R`.
    add_executable(server_broadcast_unlocked_test server_broadcast_unlocked_test.cpp)
    target_link_libraries(server_broadcast_unlocked_test PRIVATE libtracer)
    target_link_options(server_broadcast_unlocked_test PRIVATE "-Wl,--wrap=sendmsg"
        "-Wl,--wrap=send")
    libtracer_test_warnings(server_broadcast_unlocked_test)
    add_test(NAME server_broadcast_unlocked COMMAND server_broadcast_unlocked_test)
    set_tests_properties(server_broadcast_unlocked PROPERTIES TIMEOUT 60)
endif()

if(LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_WS)
    # #2198 — the application's liveness check: on every stream transport vertex a peer
    # that owes the wire progress and makes none past the app's deadline is closed and
    # counted, and a draining or idle peer is kept.
    add_executable(frozen_peer_test frozen_peer_test.cpp)
    target_link_libraries(frozen_peer_test PRIVATE libtracer)
    libtracer_test_warnings(frozen_peer_test)
    add_test(NAME frozen_peer COMMAND frozen_peer_test)
    set_tests_properties(frozen_peer PROPERTIES TIMEOUT 60)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_TCP)
    # #2481 — the node's one door for the application's clock: transport_vertex_t::sweep
    # drives a TCP dialer, a TCP server, a CAN stand-in and (with a Noise backend) a Noise
    # initiator from a fake clock, and answers the earliest next-due time.
    add_executable(now_door_test now_door_test.cpp)
    target_link_libraries(now_door_test PRIVATE libtracer)
    if(TARGET libtracer_noise)
        target_link_libraries(now_door_test PRIVATE libtracer_noise)
        target_compile_definitions(now_door_test PRIVATE LIBTRACER_NOW_DOOR_NOISE=1)
    endif()
    libtracer_test_warnings(now_door_test)
    add_test(NAME now_door COMMAND now_door_test)
    set_tests_properties(now_door PROPERTIES TIMEOUT 60)
endif()

if(LIBTRACER_ANY_SOCKET_TRANSPORT)
    # #948 — the write-fault classification: a malformed send/sendmsg call (EOPNOTSUPP,
    # EINVAL) is OUR defect, not a dead socket, so it is counted and costs only its record
    # (#3127: never re-attempted), rather than being swallowed as a disconnect. Driven through the
    # tr::detail::write_fault_inject_hook_t::hook seam, since a host kernel emits none of those
    # errnos here — a real-socket-only test would classify nothing.
    add_executable(write_fault_class_test write_fault_class_test.cpp)
    target_link_libraries(write_fault_class_test PRIVATE libtracer)
    libtracer_test_warnings(write_fault_class_test)
    add_test(NAME write_fault_class COMMAND write_fault_class_test)
    # #3130 — on a real tcp link: a write refused partway through a record fails the
    # connection (the peer reads the cut, then EOF, and nothing after it); one refused before
    # the record's first byte costs only that record.
    if(LIBTRACER_TRANSPORT_TCP)
        add_executable(stream_partial_fault_test stream_partial_fault_test.cpp)
        target_link_libraries(stream_partial_fault_test PRIVATE libtracer)
        libtracer_test_warnings(stream_partial_fault_test)
        add_test(NAME stream_partial_fault COMMAND stream_partial_fault_test)
        set_tests_properties(stream_partial_fault PROPERTIES TIMEOUT 60)
    endif()
endif()

if(LIBTRACER_TRANSPORT_WS)
    # #54 — transport_ws server socket layer (TCP accept + RFC6455 handshake + transport_t).
    add_executable(ws_transport_test ws_transport_test.cpp)
    target_link_libraries(ws_transport_test PRIVATE libtracer)
    libtracer_test_warnings(ws_transport_test)
    add_test(NAME ws_transport COMMAND ws_transport_test)
    # A send that waits on the parked peer hangs rather than fails (#3158 full-window checks),
    # so a hang ends here: the test runs about 4 s plain and under 10 s under TSan with three
    # processes per CPU.
    set_tests_properties(ws_transport PROPERTIES TIMEOUT 60)
endif()

if(LIBTRACER_TRANSPORT_WS)
    # #872 — the WS DATA path is bounded by the injected (backend, max_frame) seam: an over-cap
    # declared length is refused off the frame HEADER (measured against the process peak RSS, not
    # inferred), fragments cannot sum past the cap, and backend exhaustion is counted backpressure.
    add_executable(ws_rx_bound_test ws_rx_bound_test.cpp)
    target_link_libraries(ws_rx_bound_test PRIVATE libtracer)
    libtracer_test_warnings(ws_rx_bound_test)
    add_test(NAME ws_rx_bound COMMAND ws_rx_bound_test)
endif()

if(LIBTRACER_TRANSPORT_WS)
    # RFC-0028 §6.9 / §9 item 6 — the two-frame race on one socket, the guard slice 9 lands
    # behind: two threads publish onto ONE WS peer (the client's enqueue-then-write queue, and
    # the server's broadcast + directed doors), and every frame must arrive whole, in each
    # thread's order, or be dropped and counted. A retained-value queued send is one partial
    # write away from a torn frame, and nothing else here races two frames onto one socket.
    add_executable(ws_frame_race_test ws_frame_race_test.cpp)
    target_link_libraries(ws_frame_race_test PRIVATE libtracer)
    libtracer_test_warnings(ws_frame_race_test)
    add_test(NAME ws_frame_race COMMAND ws_frame_race_test)
    set_tests_properties(ws_frame_race PROPERTIES TIMEOUT 240)
endif()

if(LIBTRACER_TRANSPORT_WS)
    # #934 car B — the WS OPENING HANDSHAKE is bounded by an injected PRE-AUTH budget: a
    # never-terminated Upgrade request is refused BEFORE it is buffered (measured against the
    # process peak RSS, not inferred), the refusal is counted and closes the link, the honored
    # budget is the configured tighten-only `max_handshake`, and a legal dribbled request still
    # completes — the budget is the whole request, not one read of it.
    add_executable(ws_handshake_bound_test ws_handshake_bound_test.cpp)
    target_link_libraries(ws_handshake_bound_test PRIVATE libtracer)
    libtracer_test_warnings(ws_handshake_bound_test)
    add_test(NAME ws_handshake_bound COMMAND ws_handshake_bound_test)

    # #2857 — a ws dial never blocks its caller: the Upgrade request is the connection's first
    # frame, a send before the 101 is a counted drop, a server that never answers is ended by
    # the application's liveness check, and every rejection of the handshake is a link-down.
    add_executable(ws_dial_nonblocking_test ws_dial_nonblocking_test.cpp)
    target_link_libraries(ws_dial_nonblocking_test PRIVATE libtracer)
    libtracer_test_warnings(ws_dial_nonblocking_test)
    add_test(NAME ws_dial_nonblocking COMMAND ws_dial_nonblocking_test)
    set_tests_properties(ws_dial_nonblocking PROPERTIES TIMEOUT 60)

    # #2305 — the client's masking-key stream is seeded from one getrandom read per dial, never
    # from a clock: two dials from one stack frame get different first masking keys.
    add_executable(ws_mask_seed_test ws_mask_seed_test.cpp)
    target_link_libraries(ws_mask_seed_test PRIVATE libtracer)
    libtracer_test_warnings(ws_mask_seed_test)
    add_test(NAME ws_mask_seed COMMAND ws_mask_seed_test)

    # #2781 — a server session's first frame (the 101) that the socket cuts short is finished
    # on writability: the link-time wrap of send(2) lets the server's first write move one
    # byte, and the raw client still reads the whole 101 rather than waiting for a next send.
    add_executable(ws_first_frame_short_test ws_first_frame_short_test.cpp)
    target_link_libraries(ws_first_frame_short_test PRIVATE libtracer)
    target_link_options(ws_first_frame_short_test PRIVATE "-Wl,--wrap=send")
    libtracer_test_warnings(ws_first_frame_short_test)
    add_test(NAME ws_first_frame_short COMMAND ws_first_frame_short_test)
endif()

if(LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_UDP AND LIBTRACER_TRANSPORT_WS)
    # transport_t seam conformance — ONE parameterized contract (send/receive, byte-identity,
    # scatter-gather, bidirectional, multi-frame, ADR-0042 owning view) over every
    # point-to-point adapter: in-process loopback + real localhost udp / tcp / ws.
    add_executable(transport_conformance_test transport_conformance_test.cpp)
    target_link_libraries(transport_conformance_test PRIVATE libtracer)
    libtracer_test_warnings(transport_conformance_test)
    add_test(NAME transport_conformance COMMAND transport_conformance_test)
endif()

# #2510 — park.hpp on its own (#2507): a store + wake wakes, no lost wake when they race the
# park, a spurious or same-stripe wake re-sleeps, colliding words wake apart, and a wake after
# the word is freed (the TSan leg of the teardown drain).
add_executable(park_test park_test.cpp)
target_link_libraries(park_test PRIVATE libtracer)
libtracer_test_warnings(park_test)
add_test(NAME park COMMAND park_test)
set_tests_properties(park PROPERTIES TIMEOUT 120)

if(LIBTRACER_NET_PLANE)
    # #2144 — the shared-frame egress module (ADR-0087 §2): SAMPLE latest-wins, STREAM order
    # and its two pressure arms, part writes, counted stalls, close, a stalled peer delaying no other
    # (over the #2139 fake link), and the writer-role handoff under contention (the TSan leg).
    add_executable(egress_test egress_test.cpp)
    target_link_libraries(egress_test PRIVATE libtracer)
    libtracer_test_warnings(egress_test)
    add_test(NAME egress COMMAND egress_test)
    set_tests_properties(egress PROPERTIES TIMEOUT 120)
    # #2310 — a peer's lane lock never livelocks a higher-priority sender against a
    # preempted lower-priority holder on one CPU (#1618). SKIPS (77) without SCHED_FIFO.
    add_executable(egress_inversion_test egress_inversion_test.cpp)
    target_link_libraries(egress_inversion_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(egress_inversion_test)
    add_test(NAME egress_inversion COMMAND egress_inversion_test)
    set_tests_properties(egress_inversion PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()

if(LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_WS)
    # #2145 / #2310 — a dialer send takes no mutex: none to an idle peer, and none when the
    # record waits (the lane lock is a bit of the peer's own role byte). Counted by interposing pthread_mutex_lock; skips (77) under
    # a sanitizer or wherever the interposer is not reached.
    add_executable(egress_lock_count_test egress_lock_count_test.cpp)
    target_link_libraries(egress_lock_count_test PRIVATE libtracer ${CMAKE_DL_LIBS})
    libtracer_test_warnings(egress_lock_count_test)
    add_test(NAME egress_lock_count COMMAND egress_lock_count_test)
    set_tests_properties(egress_lock_count PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()

if(LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_WS)
    # #2139 — the shared link case suite (partial frame, several frames per read, oversize
    # length, fragmented message, stalled peer, peer leaving mid-send), written against the
    # router's receive and send seams only, over the socket-free fake link adapter and the
    # real dialled tcp / ws links. The test surface for the frame-ingress and egress modules
    # (ADR-0087 §7).
    add_executable(link_seam_test link_seam_test.cpp)
    target_link_libraries(link_seam_test PRIVATE libtracer)
    libtracer_test_warnings(link_seam_test)
    add_test(NAME link_seam COMMAND link_seam_test)
    set_tests_properties(link_seam PROPERTIES TIMEOUT 120)
endif()

if(LIBTRACER_TRANSPORT_WS)
    # #54 (interop) — standalone ws_server_transport_t harness driven by the TypeScript
    # transport-ws interop test (a real TS TransportWs client over a live socket).
    # Deliberately NOT an add_test(): it is a helper binary the TS test spawns (see
    # bindings/typescript/packages/transport-ws/test/interop.test.mjs and the
    # ws-interop CI job), so it must not run as part of the C++ ctest suite.
    add_executable(ws_interop_server ws_interop_server.cpp)
    target_link_libraries(ws_interop_server PRIVATE libtracer)
    libtracer_test_warnings(ws_interop_server)
endif()

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_WS)
    # #56 / RFC-0004 (interop) — standalone FWD-serving node harness driven by the
    # TypeScript client SDK interop test (the web-UI<->device consumer proof). A
    # graph_t seeded with /sensor/temp behind a fwd_router_t + op_resolver_t, served
    # over a live ws_server_transport_t. Like ws_interop_server it is a helper binary
    # the TS test spawns, NOT an add_test() (it would otherwise block on its deadline).
    add_executable(fwd_node_server fwd_node_server.cpp)
    target_link_libraries(fwd_node_server PRIVATE libtracer)
    libtracer_test_warnings(fwd_node_server)
endif()

if(LIBTRACER_NET_PLANE)
    # #408 — one node of the containerized decentralized mesh testbed: a real host
    # node (graph_t + fwd_router_t + transport_vertex_t with the built-in socket
    # factories) that creates only its own LISTENERS in band and waits, while the TS
    # driver DIALS every inter-node link by writing a SPEC into its /net:children[]
    # remotely (tests/testbed/ + the mesh-testbed CI job). Like the two helpers above
    # it is a binary the driver spawns via docker compose, NOT an add_test() — it
    # would otherwise block the ctest suite on its deadline.
    add_executable(mesh_node mesh_node.cpp)
    target_link_libraries(mesh_node PRIVATE libtracer)
    libtracer_test_warnings(mesh_node)
endif()

# #60 (hardening) — ws frame-decoder differential-fuzz harness. Reads one hex
# frame per stdin line and prints a canonical decode result (OK/NEED_MORE/ERR),
# byte-identical to the TS twin (transport-ws/fuzz/decode_harness.mjs), so
# tests/conformance/ws_diff_fuzz.py can diff the two decoders. Like
# ws_interop_server it is a helper binary the driver spawns, NOT an add_test().
add_executable(ws_fuzz_harness ws_fuzz_harness.cpp)
target_link_libraries(ws_fuzz_harness PRIVATE libtracer)
libtracer_test_warnings(ws_fuzz_harness)

# M2 — the substrate harness's second build (`substrate_no_atomic`) is gone with the
# LIBTRACER_NO_ATOMIC macro (#1722): the refcount's guarded binding is a template parameter
# substrate_test names directly, so one build covers both bindings.

# #922 — the SINGLE-MEMBER module-set dispatch (LIBTRACER_BACKEND_SET_POOL_ONLY, the MCU
# profile). Nothing else in the suite compiles that fold, which is how its destroy leg
# shipped with an unconditional static_cast<pool_t*> while the `transfer` two lines below
# it checked the tag. Like the old substrate_no_atomic build this compiles the (few) library
# sources it needs directly rather than linking libtracer.a — the library's own
# backend_set.o carries the MULTI-member dispatch, so linking both would be a duplicate
# definition of destroy_dispatch/transfer.
add_executable(pool_only_dispatch_test
    pool_only_dispatch_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/backend_set.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/mem_pool.cpp
    # A borrowed segment's control block comes from the default value source (#2283).
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/mem_heap.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/mem_source.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/mem_source_backend.cpp
)
target_include_directories(pool_only_dispatch_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_compile_features(pool_only_dispatch_test PRIVATE cxx_std_23)
libtracer_test_warnings(pool_only_dispatch_test)
target_compile_definitions(pool_only_dispatch_test PRIVATE LIBTRACER_BACKEND_SET_POOL_ONLY)
add_test(NAME pool_only_dispatch COMMAND pool_only_dispatch_test)

# #923 — the nothrow try_* growth helpers must never let an allocation failure cross their
# `noexcept` boundary. This TU OWNS global operator new (it must refuse specific
# allocations, which `probe_fail_hook_t::hook` cannot do — the hook gates the probe, not the
# vector's own reserve), so it links the library like any other consumer but its
# replacement operators bind process-wide. Threads: the race leg.
add_executable(try_grow_race_test try_grow_race_test.cpp)
target_link_libraries(try_grow_race_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(try_grow_race_test)
add_test(NAME try_grow_race COMMAND try_grow_race_test)

# ADR-0043 Phase A — the libtracer_quic MODULE harness (a consumer that talks QUIC
# links the module target; nothing quic-related exists in a default configure):
# raw duplex, split/coalesced chunk reassembly + big-frame chunking, oversize-prefix
# rejection + teardown, ADR-0042 owning delivery + backpressure drain, two-node FWD
# end-to-end over localhost QUIC, and a config-created `kind=quic` connection via the
# register_transport_type extension seam. Only with LIBTRACER_WITH_QUIC (the dedicated
# quic CI job); the test generates its own self-signed dev cert via
# tools/gen-dev-cert.sh at startup.
if(LIBTRACER_WITH_QUIC)
    add_executable(quic_test quic_test.cpp)
    target_link_libraries(quic_test PRIVATE libtracer_quic)
    libtracer_test_warnings(quic_test)
    target_compile_definitions(quic_test PRIVATE
        LIBTRACER_DEV_CERT_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/../../tools/gen-dev-cert.sh")
    add_test(NAME quic COMMAND quic_test)
    # libmsquic.so is not TSan-instrumented — suppress races INSIDE the library
    # (TSan cannot see its internal synchronization); libtracer's own code stays
    # fully gated (see tsan-msquic.supp). Harmless for non-TSan builds.
    set_tests_properties(quic PROPERTIES ENVIRONMENT
        "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tsan-msquic.supp")

    # ADR-0043 Phase B — the WebTransport endpoint harness: the module-private
    # minimal H3/QPACK layer pinned against RFC vectors, then self-contained
    # end-to-end coverage (the module's C++ WebTransport CLIENT half against
    # its server: session establishment, framing over the 0x41 frame channel,
    # ADR-0042 owning delivery + backpressure, the FWD READ round-trip — the
    # #92 shape without a browser) and a config-created `kind=webtransport`.
    add_executable(webtransport_test webtransport_test.cpp)
    target_link_libraries(webtransport_test PRIVATE libtracer_quic)
    libtracer_test_warnings(webtransport_test)
    target_compile_definitions(webtransport_test PRIVATE
        LIBTRACER_DEV_CERT_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/../../tools/gen-dev-cert.sh")
    add_test(NAME webtransport COMMAND webtransport_test)
    set_tests_properties(webtransport PROPERTIES ENVIRONMENT
        "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tsan-msquic.supp")

    # ADR-0043 Phase B (interop) — standalone WebTransport echo harness driven
    # by the TS transport-webtransport browser interop test (puppeteer/chrome,
    # when available). Like ws_interop_server it is a helper binary the TS test
    # spawns, NOT an add_test().
    add_executable(wt_interop_server wt_interop_server.cpp)
    target_link_libraries(wt_interop_server PRIVATE libtracer_quic)
    libtracer_test_warnings(wt_interop_server)

    # #1182 — the OUT-OF-PROCESS WebTransport peer. `probe_fail_hook_t::hook` is process-wide,
    # so gating the transport's two peer-driven allocations means putting the peer in
    # another process; this binary is raw_wt_client.hpp behind a line protocol, and it
    # is spawned by webtransport_alloc_gate_test, NOT an add_test() of its own.
    add_executable(wt_peer_driver wt_peer_driver.cpp)
    target_link_libraries(wt_peer_driver PRIVATE libtracer_quic)
    libtracer_test_warnings(wt_peer_driver)

    add_executable(webtransport_alloc_gate_test webtransport_alloc_gate_test.cpp)
    target_link_libraries(webtransport_alloc_gate_test PRIVATE libtracer_quic)
    libtracer_test_warnings(webtransport_alloc_gate_test)
    add_dependencies(webtransport_alloc_gate_test wt_peer_driver)
    target_compile_definitions(webtransport_alloc_gate_test PRIVATE
        LIBTRACER_DEV_CERT_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/../../tools/gen-dev-cert.sh"
        LIBTRACER_WT_PEER_DRIVER="$<TARGET_FILE:wt_peer_driver>")
    add_test(NAME webtransport_alloc_gate COMMAND webtransport_alloc_gate_test)
    set_tests_properties(webtransport_alloc_gate PROPERTIES ENVIRONMENT
        "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tsan-msquic.supp")
endif()

# The GPU backend's test moved out with the backend itself (#1381): it is
# `backends/cuda/tests/cuda_test.cpp`, built and run by the tier's own CMake project
# (tools/test-cuda.sh), never in CI. What core keeps under test is the SEAM the tier
# plugs into — the device-backend registry properties in substrate_test, which need no GPU.

# #874 — the shared runner (test_support.hpp), under test by itself. Every other harness
# here reports its verdict THROUGH that header, so a runner that stopped counting would
# turn the whole suite green at once and no other target could see it.
add_executable(test_support_test test_support_test.cpp)
target_link_libraries(test_support_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(test_support_test)
add_test(NAME test_support COMMAND test_support_test)

# #1158 — the spin-pool guard. Not an executable: what is under test is that a build is
# REJECTED, so the check (cmake/spin_pool_guard.cmake) drives the compiler over one probe TU
# under two configurations and asserts BOTH arms — the allowed one compiles, the forbidden one
# fails AND names critical_pool_t. The forbidden arm is an ORDINARY override fragment (ADR-0068
# §Erratum 1): three lines that inherit the defaults and flip the one knob, so it cannot drift
# from them the way a second full copy of config.hpp could.
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/spin-forbidden/libtracer/config_override.hpp
"/**
 * @file
 * @brief GENERATED test fixture — the spin-forbidden configuration for the #1158 guard.
 */
#pragma once

namespace tr::graph {

/** @brief The defaults with spin-waiting refused, as an RTOS target declares it. */
struct spin_forbidden_config_t : default_config_t {
    static constexpr bool kSpinWaitSafe = false;
};

using config_t = spin_forbidden_config_t;

}  // namespace tr::graph
")
add_test(NAME spin_pool_guard COMMAND ${CMAKE_COMMAND}
         -DLT_CXX=${CMAKE_CXX_COMPILER}
         -DLT_CORE_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/../include
         -DLT_FORBIDDEN_INCLUDE=${CMAKE_CURRENT_BINARY_DIR}/spin-forbidden
         -DLT_PROBE=${CMAKE_CURRENT_SOURCE_DIR}/spin_pool_guard_probe.cpp
         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/spin_pool_guard.cmake)

if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_TCP)
    # #1223 step 2 — an accepted slot_server_t session's identity anchor: a real
    # tcp_server_transport_t, real dialled sockets, and the two hazards the shape had to clear
    # (unaddressable below the mount; :children[] untouched). Real threads ⇒ built under TSan.
    add_executable(session_anchor_test session_anchor_test.cpp)
    target_link_libraries(session_anchor_test PRIVATE libtracer)
    libtracer_test_warnings(session_anchor_test)
    add_test(NAME session_anchor COMMAND session_anchor_test)
    # A reused session slot gets a fresh name, so a forwarded subscription the previous session
    # made is refused and reaped instead of reaching the new occupant. Real sockets on A.
    add_executable(slot_reuse_reaps_forwarded_sub_test slot_reuse_reaps_forwarded_sub_test.cpp)
    target_link_libraries(slot_reuse_reaps_forwarded_sub_test PRIVATE libtracer)
    libtracer_test_warnings(slot_reuse_reaps_forwarded_sub_test)
    add_test(NAME slot_reuse_reaps_forwarded_sub COMMAND slot_reuse_reaps_forwarded_sub_test)
    # A forwarded WRITE through a mount — bus or point-to-point — is authorized at the mount's
    # connection vertex: real TCP sessions under a restrictive `:acl`, each refusal paired with
    # the identical admitted frame.
    add_executable(mount_hop_acl_test mount_hop_acl_test.cpp)
    target_link_libraries(mount_hop_acl_test PRIVATE libtracer)
    libtracer_test_warnings(mount_hop_acl_test)
    add_test(NAME mount_hop_acl COMMAND mount_hop_acl_test)
    # RFC-0029 S1: a PAIR-spelled hop or session delivery is authorized at the mount it
    # crosses, as the NAME spelling is — in-memory links, one call stack.
    add_executable(pair_hop_acl_test pair_hop_acl_test.cpp)
    target_link_libraries(pair_hop_acl_test PRIVATE libtracer)
    libtracer_test_warnings(pair_hop_acl_test)
    add_test(NAME pair_hop_acl COMMAND pair_hop_acl_test)
    # #1939: the PAIR arm takes no graph lock — a hop forwards while a registration holds the
    # map lock, and stays correct (and race-free under TSan) while the vertex index grows.
    add_executable(pair_hop_lock_free_test pair_hop_lock_free_test.cpp)
    target_link_libraries(pair_hop_lock_free_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(pair_hop_lock_free_test)
    add_test(NAME pair_hop_lock_free COMMAND pair_hop_lock_free_test)
endif()

# The #830 ablation: target_canonical_resolves() proves WHICH of dispatch_edge_target's two
# resolve spellings a local target edge took. The bound and canonical legs deliver identically
# by design, so a delivery assertion measures nothing here — the counter, together with the two
# control arms that make it MOVE (an edge admitted before its target existed; a retired-then-
# revived target), is the whole instrument.
add_executable(target_binding_ablation_test target_binding_ablation_test.cpp)
target_link_libraries(target_binding_ablation_test PRIVATE libtracer)
libtracer_test_warnings(target_binding_ablation_test)
add_test(NAME target_binding_ablation COMMAND target_binding_ablation_test)

# #894 / #1376 / ADR-0080 — the reclamation seam. Runs under whatever `reclaim_policy_t` this
# build bound: the re-entrant cases compile out under `reclaim_strict_t`, which forbids them, and
# the cross-thread case compiles out unless the bound policy's grace point spans threads. So ONE
# executable serves all three bindings and the CI matrix needs no second target. `Threads::Threads`
# is what property (g) needs — it parks a real second thread inside a delivery.
add_executable(reclaim_test reclaim_test.cpp)
target_link_libraries(reclaim_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(reclaim_test)
add_test(NAME reclaim COMMAND reclaim_test)

# #375 deliverable 3 / ADR-0044 + ADR-0047 §1 — the BUS MODULE as a build-time-closed seam.
# Runs under whatever `kBusLinks` this build bound: the present arm asserts the module works,
# the closed arm asserts it is absent AND that asking for it is refused rather than quietly
# demoted. ONE executable serves both bindings by `if constexpr`, exactly as reclaim_test does
# for ADR-0080, so the CI matrix needs no second target. It is deliberately NOT labelled `bus`
# below: it is the one test that must run in BOTH legs.
if(LIBTRACER_NET_PLANE AND LIBTRACER_TRANSPORT_TCP AND LIBTRACER_TRANSPORT_WS)
    add_executable(bus_module_test bus_module_test.cpp)
    target_link_libraries(bus_module_test PRIVATE libtracer Threads::Threads)
    libtracer_test_warnings(bus_module_test)
    add_test(NAME bus_module COMMAND bus_module_test)
endif()

# #2911 — a terminus reply on a link that carries several sessions (a flat TCP or WS
# listener, a UDP listener) goes to the session that sent the request.
if(LIBTRACER_NET_PLANE AND (LIBTRACER_TRANSPORT_TCP OR LIBTRACER_TRANSPORT_WS OR
                             LIBTRACER_TRANSPORT_UDP))
    add_executable(flat_server_reply_test flat_server_reply_test.cpp)
    target_link_libraries(flat_server_reply_test PRIVATE libtracer)
    libtracer_test_warnings(flat_server_reply_test)
    if(LIBTRACER_TRANSPORT_TCP)
        target_compile_definitions(flat_server_reply_test PRIVATE LIBTRACER_TEST_HAS_TCP=1)
    endif()
    if(LIBTRACER_TRANSPORT_WS)
        target_compile_definitions(flat_server_reply_test PRIVATE LIBTRACER_TEST_HAS_WS=1)
    endif()
    if(LIBTRACER_TRANSPORT_UDP)
        target_compile_definitions(flat_server_reply_test PRIVATE LIBTRACER_TEST_HAS_UDP=1)
    endif()
    add_test(NAME flat_server_reply COMMAND flat_server_reply_test)
    set_tests_properties(flat_server_reply PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
endif()

# #2923 — a subscription push to a peer-named session is checked against that session's
# generation: a slot another connection took meanwhile receives nothing, and the drop counts.
if(LIBTRACER_NET_PLANE AND (LIBTRACER_TRANSPORT_TCP OR LIBTRACER_TRANSPORT_WS))
    add_executable(peer_push_tenancy_test peer_push_tenancy_test.cpp)
    target_link_libraries(peer_push_tenancy_test PRIVATE libtracer)
    libtracer_test_warnings(peer_push_tenancy_test)
    if(LIBTRACER_TRANSPORT_TCP)
        target_compile_definitions(peer_push_tenancy_test PRIVATE LIBTRACER_TEST_HAS_TCP=1)
    endif()
    if(LIBTRACER_TRANSPORT_WS)
        target_compile_definitions(peer_push_tenancy_test PRIVATE LIBTRACER_TEST_HAS_WS=1)
    endif()
    add_test(NAME peer_push_tenancy COMMAND peer_push_tenancy_test)
    set_tests_properties(peer_push_tenancy PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
endif()

# The `bus` CTest LABEL — the tests that need the ADR-0044 bus module PRESENT (#375
# deliverable 3), so a `kBusLinks = false` build can deselect them with `ctest -LE bus`.
#
# It is a label rather than a set of in-test `if constexpr` skips because the fact it records
# is a property of the TARGET, not of a case: each executable below either constructs a
# peer-named listener, wires a multi-peer link into the routing plane, or (the httpd_ws_*
# family) exercises a link that is a bus by construction and therefore never comes up on a
# bus-less build. Stating it here keeps it in ONE diffable place and makes it self-correcting:
# a new bus-dependent test that forgets the label reds the bus-closed leg rather than passing
# silently — which is the failure direction a deselection list is allowed to have.
#
# The converse is deliberate and belongs here so it is not "fixed" by a later reader:
# `link_token_carry` is NOT on this list even though one of its eight cases drives a census bus.
# There the bus dependence really is a property of a CASE — the other seven are tier-blind and one
# of them IS the FLAT tier, the shape a bus-closed node actually runs — so that one case gates
# itself on `tr::net::kBusLinks` in the test's `main` and PRINTS its skip. Labelling the target
# instead would deselect the carry from the only configuration that ships without a bus.
#
# `if(TEST ...)` because the set is module-gated above: a build without CAN, without the net
# plane, or without integrations/esp-idf/ present registers only a subset.
set(LIBTRACER_BUS_TESTS
    child_rx_churn
    collect
    edge_eviction
    fwd_flatten_backend
    mount_hop_acl
    mount_routing
    mount_shape_flip
    orchestrate_depart
    pair_hop_acl
    peer_handle_seam
    send_stall
    server_broadcast_unlocked
    session_anchor
    slot_reuse_reaps_forwarded_sub
    tcp
    transport_can
    transport_can_peers
    transport_vertex
    write_ctx
    ws_transport
    httpd_ws_admission
    httpd_ws_adopted_host
    httpd_ws_alloc_softfail
    httpd_ws_auth
    httpd_ws_close_peer
    httpd_ws_push_in_place
    httpd_ws_build_guard
    httpd_ws_departure_cost
    httpd_ws_read_budget
    httpd_ws_drain_budget
    httpd_ws_drain_budget_unhooked
    httpd_ws_eviction_lock
    httpd_ws_fanout_alloc
    httpd_ws_in_call_reply
    httpd_ws_flat_reply
    httpd_ws_sequential_ops
    httpd_ws_load_settles
    httpd_ws_keepalive
    httpd_ws_rx_owned
    httpd_ws_send_stall
    httpd_ws_peer_tx
    httpd_ws_session_identity
    httpd_ws_session_subject
    httpd_ws_teardown
    httpd_ws_tx_large_class
    # Was the one exemption below until #1670: `httpd_ws_link.cpp` now static_asserts
    # `kBusLinks`, so no httpd_ws suite can exist on a bus-less build at all.
    httpd_ws_counters)
foreach(_libtracer_bus_test IN LISTS LIBTRACER_BUS_TESTS)
    if(TEST ${_libtracer_bus_test})
        set_property(TEST ${_libtracer_bus_test} APPEND PROPERTY LABELS bus)
    endif()
endforeach()

# The guard on the hand-maintained list above (#1592). The `httpd_ws_*` family is the one
# part of it that is derivable: a link that IS a bus by construction never comes up on a
# bus-less build, so every suite under `${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_*_test.cpp`
# either carries the label or is named below as a deliberate exception. Forgetting to enrol
# one used to pass locally and fail only in `build-test-bus-closed`, one CI wave later —
# which cost Car M exactly that.
#
# It is a CONFIGURE-time assertion rather than a derivation because the label is a claim
# about the SUITE, and asserting makes the author of the next one state which it is, in one
# diffable place, at `cmake` time rather than in CI. (Since #1670 the whole family is also
# gated on LIBTRACER_TEST_ESP_WS_SERVER, because `httpd_ws_link.cpp` static_asserts
# `kBusLinks`; the label stays so a full-configuration run can still deselect them.)
#
# `LIBTRACER_BUS_TESTS_EXEMPT` is the opt-out and takes the same shape as the
# `link_token_carry` note above: not on the list, and the reason written down.
# Empty since #1670 (httpd_ws_counters moved into the list above); kept as the mechanism.
set(LIBTRACER_BUS_TESTS_EXEMPT "")
if(EXISTS "${LIBTRACER_ESP_DIR}/tests/host")
    file(GLOB _libtracer_ws_host_sources
        "${LIBTRACER_ESP_DIR}/tests/host/httpd_ws_*_test.cpp")
    set(_libtracer_bus_unenrolled "")
    foreach(_src IN LISTS _libtracer_ws_host_sources)
        get_filename_component(_name "${_src}" NAME_WE)
        string(REGEX REPLACE "_test$" "" _name "${_name}")
        # Only a suite this build actually registered can be labelled; the family is
        # module-gated above, so an un-built one is not a missing label.
        if(NOT TEST ${_name})
            continue()
        endif()
        if(NOT _name IN_LIST LIBTRACER_BUS_TESTS AND NOT _name IN_LIST LIBTRACER_BUS_TESTS_EXEMPT)
            list(APPEND _libtracer_bus_unenrolled "${_name}")
        endif()
    endforeach()
    if(_libtracer_bus_unenrolled)
        string(REPLACE ";" ", " _libtracer_bus_unenrolled_pretty "${_libtracer_bus_unenrolled}")
        message(FATAL_ERROR
            "httpd_ws host suite(s) in neither LIBTRACER_BUS_TESTS nor "
            "LIBTRACER_BUS_TESTS_EXEMPT: ${_libtracer_bus_unenrolled_pretty}.\n"
            "A suite over a link that is a bus by construction must carry the `bus` label, or "
            "`ctest -LE bus` runs it on a kBusLinks=false build and it fails there (#1592). "
            "Add it to LIBTRACER_BUS_TESTS in this file — or, if it really is tier-blind, to "
            "LIBTRACER_BUS_TESTS_EXEMPT with the reason.")
    endif()
endif()

# The suites above that SEGFAULTED rather than failed under `kBusLinks = false` (#1438). The
# label already deselects them; this is about what happens to someone who runs the closed build
# WITHOUT the label filter, which used to be five crashes. Each of these now states a skip from
# its own `main` (tr::testing::skipped) and exits 77, which this property is what makes CTest
# read as `Skipped` rather than as a failure. 77 is the autotools convention CTest documents and
# `tr::testing::kSkipExitCode` is the single spelling of it on the C++ side — change both
# together. Only these five: the remaining `bus` suites already fail CLEANLY on that build,
# which is an acceptable answer for a test whose subject was compiled out, and converting all of
# them would be a much larger diff for no additional safety.
set(LIBTRACER_BUS_SKIPPABLE_TESTS edge_eviction send_stall session_anchor tcp ws_transport
    mount_hop_acl pair_hop_acl slot_reuse_reaps_forwarded_sub server_broadcast_unlocked)
foreach(_libtracer_bus_test IN LISTS LIBTRACER_BUS_SKIPPABLE_TESTS)
    if(TEST ${_libtracer_bus_test})
        set_property(TEST ${_libtracer_bus_test} PROPERTY SKIP_RETURN_CODE 77)
    endif()
endforeach()

# The suites whose SUBJECT is the RFC-0014 S5 link-liveness engine (#1470). On a
# `kSelfHealLinks = false` build the engine is not in the image and
# `register_transport_type` refuses their `self_heal_dial` kind, so neither can do anything
# but crash or fail about a module the binary was never built with. Both state a skip from
# their own `main` (tr::testing::skipped) and exit 77; the label is the primary deselection
# (`ctest -LE selfheal`) and the property is what makes CTest read the exit as `Skipped` for
# anyone who runs them anyway. Same two-part shape as the `bus` block above, and 77 must stay
# in step with `tr::testing::kSkipExitCode`.
set(LIBTRACER_SELF_HEAL_TESTS link_liveness net_lock_order)
foreach(_libtracer_sh_test IN LISTS LIBTRACER_SELF_HEAL_TESTS)
    if(TEST ${_libtracer_sh_test})
        set_property(TEST ${_libtracer_sh_test} APPEND PROPERTY LABELS selfheal)
        set_property(TEST ${_libtracer_sh_test} PROPERTY SKIP_RETURN_CODE 77)
    endif()
endforeach()

# The other half of the refusal (#375 deliverable 3): `transport_can.cpp`'s
# `static_assert(kBusLinks, ...)`. A rejection is not observable from a compiled binary — by the
# time a test runs, the TU that should have been rejected has already compiled — so the check
# drives the compiler over the REAL TU under both bindings, exactly as the #1158 spin-pool guard
# does. Gated on the CAN module because that is the option whose combination with `kBusLinks =
# false` is the contradiction; the bus-closed CI leg turns CAN off and so never reaches it, which
# is precisely why this guard has to exist separately. The ALLOWED arm binds the test preset
# (tests/instrumented, `kBusLinks = true`), the FORBIDDEN arm the fragment written here — both
# explicit, because the stock default has been `false` since #1670.
if(LIBTRACER_TRANSPORT_CAN)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/bus-closed/libtracer/config_override.hpp
"/**
 * @file
 * @brief GENERATED test fixture — the ADR-0044 bus module closed out (#375 deliverable 3).
 */
#pragma once

namespace tr::graph {

/** @brief The defaults, with no peer-named links at all (a point-to-point node). */
struct bus_closed_config_t : default_config_t {
    static constexpr bool kBusLinks = false;
};

using config_t = bus_closed_config_t;

}  // namespace tr::graph
")
    add_test(NAME bus_can_guard COMMAND ${CMAKE_COMMAND}
             -DLT_CXX=${CMAKE_CXX_COMPILER}
             -DLT_CORE_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/../include
             -DLT_BUS_OPEN_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/instrumented
             -DLT_BUS_CLOSED_INCLUDE=${CMAKE_CURRENT_BINARY_DIR}/bus-closed
             -DLT_PROBE=${CMAKE_CURRENT_SOURCE_DIR}/../src/transport_can.cpp
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/bus_can_guard.cmake)
endif()

# #1720 — the transport headers (CAN, QUIC, WebTransport, the self-heal engine) name their
# factory through the transport_factory.hpp leaf and must not parse graph.hpp or vertex.hpp.
# Header-only, so it runs whether or not those modules are built here.
add_test(NAME transport_include_guard COMMAND ${CMAKE_COMMAND}
         -DLT_CXX=${CMAKE_CXX_COMPILER}
         -DLT_CORE_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/../include
         -DLT_WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/transport-include-guard
         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/transport_include_guard.cmake)

# #1460 phase (b) / RFC-0025 §7 vector 12 `stream/receiver-ring-flood` — the PLANE-ISOLATION
# arm: a flood that exhausts the net-plane store (the #603 / fe6adcd6 injected block_source_t
# seam) must leave the graph plane still allocating. Carries its own ablation as a control arm
# (both planes folded onto one source), so the suite proves its own instrument is reachable.
# Net-plane guarded: it drives a real fwd_router_t.
if(LIBTRACER_NET_PLANE)
    add_executable(plane_isolation_test plane_isolation_test.cpp)
    target_link_libraries(plane_isolation_test PRIVATE libtracer)
    libtracer_test_warnings(plane_isolation_test)
    add_test(NAME plane_isolation COMMAND plane_isolation_test)
endif()

# #1460 phases (a)+(c) / RFC-0025 §7 vector 12 `stream/receiver-ring-flood` — the RING-PRESSURE
# and RECOVERY arms: at exhaustion the RECEIVER's ring declines under §4.4 (best-effort sheds the
# oldest and accounts it on both faces; reliable refuses and answers BACKPRESSURE), and once the
# pressure clears it resumes, stops counting, and leaks no reservation. Not net-plane guarded —
# unlike its phase (b) sibling it drives no router, only the graph's own store verb.
add_executable(ring_pressure_test ring_pressure_test.cpp)
target_link_libraries(ring_pressure_test PRIVATE libtracer)
libtracer_test_warnings(ring_pressure_test)
add_test(NAME ring_pressure COMMAND ring_pressure_test)

# RFC-0025 §4.1 delivery classes, HONOURED (#1204 phase 3): what each class selects once
# Amendments 2/3/4 moved the machinery — the receiving vertex's ROLE and the source's role at
# flush, never a bit consulted in the fan-out loop. Every case carries its own ablation.
add_executable(delivery_class_honour_test delivery_class_honour_test.cpp)
target_link_libraries(delivery_class_honour_test PRIVATE libtracer)
libtracer_test_warnings(delivery_class_honour_test)
add_test(NAME delivery_class_honour COMMAND delivery_class_honour_test)

# RFC-0025 §4.2.1 / §4.1.2 — the BATCH record (batch.hpp): the fold, the sample clock DERIVED
# from the descriptor's rate at 0 bytes/sample, the non-uniform packed i32 offset array, and
# the reader refusals the codec does NOT make. Pins the `stream/batch-time-roundtrip` vector
# byte-exactly against the emitter. Not module-gated: the
# record is an L2/L3 codec concern and links no net-plane TU.
add_executable(batch_test batch_test.cpp)
target_link_libraries(batch_test PRIVATE libtracer)
libtracer_test_warnings(batch_test)
add_test(NAME batch COMMAND batch_test)

# #2393 — the obvious caller of `batch_view_t::sample_time_ns` (test the optional view, then
# dereference it behind the same short-circuit) compiles cleanly under -Werror. The gate is
# the build: optimization is forced on because -Wmaybe-uninitialized only runs with it, so a
# Debug configuration still exercises the warning. Not module-gated, like batch_test.
add_executable(batch_caller_warnings_test batch_caller_warnings_test.cpp)
target_link_libraries(batch_caller_warnings_test PRIVATE libtracer)
libtracer_test_warnings(batch_caller_warnings_test)
if(NOT MSVC)
    target_compile_options(batch_caller_warnings_test PRIVATE -O2 -Werror)
endif()
add_test(NAME batch_caller_warnings COMMAND batch_caller_warnings_test)

# #1583 — the #873 phase-3 READ-BACK encoders. `folded_read_backend_test` pins the `:children`
# FOLD and `graph_value_backend_test` the write-path flatten; the other ten `view::over_bytes`
# migrations in graph.cpp were unpinned, so reverting one to the one-argument (global-heap)
# spelling stayed green. One family per migrated site, three arms each: measure the record's
# width, assert exactly ONE draw of that block at the injected source, and assert a REFUSED
# draw degrades to BACKPRESSURE by value — the arm that rules out a silent heap fallback.
add_executable(read_back_backend_test read_back_backend_test.cpp)
target_link_libraries(read_back_backend_test PRIVATE libtracer)
libtracer_test_warnings(read_back_backend_test)
add_test(NAME read_back_backend COMMAND read_back_backend_test)

if(LIBTRACER_NET_PLANE)
    # RFC-0004 Amendment 2 (#1502) — the six empty-src conformance vectors: a zero-length
    # `src` is "no reply requested", so the terminus applies the WRITE and emits nothing,
    # and an empty-src READ/AWAIT/mint-flagged frame is malformed and dropped.
    add_executable(empty_src_unacked_test empty_src_unacked_test.cpp)
    target_link_libraries(empty_src_unacked_test PRIVATE libtracer)
    libtracer_test_warnings(empty_src_unacked_test)
    add_test(NAME empty_src_unacked COMMAND empty_src_unacked_test)

    # #2042 — a forwarded write's RESULT reaches the originator behind node 0's link: a REPLY
    # whose `dst` names a point-to-point mount exactly egresses over it, at H = 1 and 3.
    add_executable(fwd_reply_home_test fwd_reply_home_test.cpp)
    target_link_libraries(fwd_reply_home_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_reply_home_test)
    add_test(NAME fwd_reply_home COMMAND fwd_reply_home_test)

    # #1645 — a node originates READ / WRITE / append through `fwd_router_t::originate`: no
    # caller-built wire bytes, no fake inbound link, the reply paired to a caller-owned record.
    add_executable(fwd_originate_test fwd_originate_test.cpp)
    target_link_libraries(fwd_originate_test PRIVATE libtracer)
    libtracer_test_warnings(fwd_originate_test)
    add_test(NAME fwd_originate COMMAND fwd_originate_test)
endif()

# The SUBSCRIPTION-RETAINED seam (#1610): a remote SUBSCRIBE's two life-of-the-subscription
# allocations can be taken from a backend the host chooses, so a size-classed `flat` front is
# not filled by a set that never returns.
#
# Net-plane only. The seam is a parameter of `fwd_router_t` and `op_resolver_t`, both of which
# live in src/op_resolve*.cpp behind LIBTRACER_NET_PLANE — so with the plane off this test has
# no `op_resolver_t::resolve` to link against, which is what the minimal module set found.
if(LIBTRACER_NET_PLANE)
    add_executable(retained_subscription_seam_test retained_subscription_seam_test.cpp)
    target_link_libraries(retained_subscription_seam_test PRIVATE libtracer)
    libtracer_test_warnings(retained_subscription_seam_test)
    add_test(NAME retained_subscription_seam COMMAND retained_subscription_seam_test)
endif()

# #1582 — the router's peer-reachable `view::over_bytes` ownership copies (the host-local
# subscribe door's route + SUBSCRIBER TLVs) draw from the injected `flat` seam; a refusal is a
# counted drop / BACKPRESSURE, never a heap fallback. The COMPACT payload copies went with
# COMPACT (#1951).
if(LIBTRACER_NET_PLANE)
    add_executable(router_flat_seam_test router_flat_seam_test.cpp)
    target_link_libraries(router_flat_seam_test PRIVATE libtracer)
    libtracer_test_warnings(router_flat_seam_test)
    add_test(NAME router_flat_seam COMMAND router_flat_seam_test)
endif()

# #1618 — no slot policy may livelock a high-priority reader against a low-priority writer on
# one CPU: two SCHED_FIFO threads pinned together, the RTOS hazard reproduced on the host. Needs
# CAP_SYS_NICE and two CPUs; without them it exits 77 and ctest reports it SKIPPED, never passed.
add_executable(lkv_slot_inversion_test lkv_slot_inversion_test.cpp)
target_link_libraries(lkv_slot_inversion_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(lkv_slot_inversion_test)
add_test(NAME lkv_slot_inversion COMMAND lkv_slot_inversion_test)
set_property(TEST lkv_slot_inversion PROPERTY SKIP_RETURN_CODE 77)

# #1618 — the slot twin of the spin_pool_guard check. Every LKV slot policy declares
# `may_spin`, and vertex.hpp refuses a spinning one where kSpinWaitSafe is false (and one that
# declares nothing). The fixtures are checked-in override fragments, one directory per arm.
add_test(NAME spin_slot_guard COMMAND ${CMAKE_COMMAND}
         -DLT_CXX=${CMAKE_CXX_COMPILER}
         -DLT_CORE_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/../include
         -DLT_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/spin_slot_guard
         -DLT_PROBE=${CMAKE_CURRENT_SOURCE_DIR}/spin_slot_guard_probe.cpp
         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/spin_slot_guard.cmake)

# Removed-spelling tripwires, all on one harness (cmake/expect_rejected.cmake): a build that
# still uses a spelling libtracer no longer reads must FAIL, by the tripwire's own message,
# instead of building on as if it had been honoured.
#
# libtracer_compile_tripwire(<name> <regex> <flag>...): the spin_slot_guard probe compiles as
# shipped, and fails with <regex> when <flag>... come first on its command line.
function(libtracer_compile_tripwire name want)
    set(_cc "${CMAKE_CXX_COMPILER}|-std=c++23|-fsyntax-only")
    set(_probe "-I${CMAKE_CURRENT_SOURCE_DIR}/../include|${CMAKE_CURRENT_SOURCE_DIR}/spin_slot_guard_probe.cpp")
    list(JOIN ARGN "|" _flags)
    add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} -DLT_NAME=${name} "-DLT_WANT=${want}"
             "-DLT_ACCEPT_CMD=${_cc}|${_probe}" "-DLT_REJECT_CMD=${_cc}|${_flags}|${_probe}"
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_rejected.cmake)
endfunction()
# libtracer_configure_tripwire(<name> <regex> <arg>...): configuring core with <arg>... fails
# with <regex>. The check sits before project(), so the arm costs no compiler detection; the
# accept arm is this very build, which configured without the argument.
function(libtracer_configure_tripwire name want)
    list(JOIN ARGN "|" _args)
    add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} -DLT_NAME=${name} "-DLT_WANT=${want}"
             "-DLT_REJECT_CMD=${CMAKE_COMMAND}|-S|${CMAKE_CURRENT_SOURCE_DIR}/..|-B|${CMAKE_CURRENT_BINARY_DIR}/${name}|${_args}"
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_rejected.cmake)
endfunction()

# #1703 — a fragment that still binds the pre-rename member `reader_guard_t` would silently
# keep the host mutex guard.
libtracer_compile_tripwire(guard_rename "renamed to guard_t"
                           -I${CMAKE_CURRENT_SOURCE_DIR}/guard_rename/stale)
# #1722 — the two configure options that chose a policy. Each message names the trait to
# set instead; the refusals are permanent (#2247).
libtracer_configure_tripwire(acl_full_removed
                             "LIBTRACER_ACL_FULL[ \n]+was[ \n]+removed.*acl_policy_t"
                             -DLIBTRACER_ACL_FULL=ON)
libtracer_configure_tripwire(lkv_slot_removed
                             "LIBTRACER_LKV_SLOT[ \n]+was[ \n]+removed.*lkv_slot_t"
                             -DLIBTRACER_LKV_SLOT=hazard_slot_t)

# #1716: the host guard sized from kCacheLineBytes and kGuardStripes — the default keeps the
# 4 KB table, a smaller config shrinks it, and packed stripes still exclude under contention.
add_executable(guard_sizing_test guard_sizing_test.cpp)
target_link_libraries(guard_sizing_test PRIVATE libtracer)
libtracer_test_warnings(guard_sizing_test)
add_test(NAME guard_sizing COMMAND guard_sizing_test)

# #830's ablation reads a counter a lean build compiles out (#1664): under a CI leg's own
# fragment it exits 77, reported SKIPPED rather than passed.
set_property(TEST target_binding_ablation PROPERTY SKIP_RETURN_CODE 77)

# #1664 — graph_t's instrumentation counters are config_t::kInstrumentCounters, lean by default.
# The core test build binds the instrumented preset (core/tests/instrumented); a leg with its own
# fragment runs the lean arm of the same executable.
add_executable(instrument_counters_test instrument_counters_test.cpp)
target_link_libraries(instrument_counters_test PRIVATE libtracer)
libtracer_test_warnings(instrument_counters_test)
add_test(NAME instrument_counters COMMAND instrument_counters_test)

# #1670 — kBusLinks / kSelfHealLinks are lean by default; the test build opts in through its
# preset, and this pins the default itself (it fails on any build whose default carries either).
add_executable(lean_link_defaults_test lean_link_defaults_test.cpp)
target_link_libraries(lean_link_defaults_test PRIVATE libtracer)
libtracer_test_warnings(lean_link_defaults_test)
add_test(NAME lean_link_defaults COMMAND lean_link_defaults_test)

# #1810 — each core-ci leg states the LKV slot, reclamation policy and ACL policy its name
# carries (LT_EXPECT_* in the environment); this fails a leg whose fragment bound anything else.
add_executable(config_binding_test config_binding_test.cpp)
target_link_libraries(config_binding_test PRIVATE libtracer)
libtracer_test_warnings(config_binding_test)
add_test(NAME config_binding COMMAND config_binding_test)

# #2127 — `reclaim_local_t` is withdrawn: a fragment that still binds it must be refused, and
# refused with the migration note rather than with whatever error a missing definition causes.
# The fragment's `-I` comes first, so it shadows any preset a leg passes in CMAKE_CXX_FLAGS.
add_test(NAME reclaim_local_refused
         COMMAND ${CMAKE_CXX_COMPILER} -std=c++23 -fsyntax-only
                 -I${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reclaim-local-refused
                 -I${PROJECT_SOURCE_DIR}/include
                 ${CMAKE_CURRENT_SOURCE_DIR}/reclaim_local_refused.cpp)
set_tests_properties(reclaim_local_refused PROPERTIES
                     PASS_REGULAR_EXPRESSION "reclaim_local_t is withdrawn \\(#2127")

# #1713 — a STREAM write is ONE stripe-lock section and zero heap allocations in the common
# case. `--wrap=pthread_mutex_lock` is the lock counter (the httpd suites' `--wrap=send`
# precedent); the test counts only the watched stripe's acquisitions.
add_executable(stream_admit_one_lock_test stream_admit_one_lock_test.cpp)
target_link_libraries(stream_admit_one_lock_test PRIVATE libtracer)
target_link_options(stream_admit_one_lock_test PRIVATE "-Wl,--wrap=pthread_mutex_lock")
libtracer_test_warnings(stream_admit_one_lock_test)
add_test(NAME stream_admit_one_lock COMMAND stream_admit_one_lock_test)
# #1719 — the test-only fault-injection hooks are config_t::kFaultInjection, lean by default; the
# test build opts in through its preset, and this exercises whichever arm the build binds. It also
# pins rmw_counter_t's preset behind its test door.
add_executable(fault_injection_trait_test fault_injection_trait_test.cpp)
target_link_libraries(fault_injection_trait_test PRIVATE libtracer)
libtracer_test_warnings(fault_injection_trait_test)
add_test(NAME fault_injection_trait COMMAND fault_injection_trait_test)

# #1912 — a path-target edge's key lives on the graph's table source.
add_executable(target_key_seam_test target_key_seam_test.cpp)
target_link_libraries(target_key_seam_test PRIVATE libtracer)
libtracer_test_warnings(target_key_seam_test)
add_test(NAME target_key_seam COMMAND target_key_seam_test)
# #1640: what a value-less HANDLER vertex draws from the injected source at registration.
add_executable(handler_vertex_heap_test handler_vertex_heap_test.cpp)
target_link_libraries(handler_vertex_heap_test PRIVATE libtracer)
libtracer_test_warnings(handler_vertex_heap_test)
add_test(NAME handler_vertex_heap COMMAND handler_vertex_heap_test)
# #2001: a retention-only vertex (NONE, no fields) draws nothing beyond a plain leaf.
add_executable(retention_only_vertex_heap_test retention_only_vertex_heap_test.cpp)
target_link_libraries(retention_only_vertex_heap_test PRIVATE libtracer)
libtracer_test_warnings(retention_only_vertex_heap_test)
add_test(NAME retention_only_vertex_heap COMMAND retention_only_vertex_heap_test)
# #1991, #2672 — a vertex name is drawn from the graph's injected source into its name block.
add_executable(name_block_seam_test name_block_seam_test.cpp)
target_link_libraries(name_block_seam_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(name_block_seam_test)
add_test(NAME name_block_seam COMMAND name_block_seam_test)

# #1533: suspend/resume a subscription in place; a suspended edge is not published.
add_executable(subscriber_suspend_test subscriber_suspend_test.cpp)
target_link_libraries(subscriber_suspend_test PRIVATE libtracer Threads::Threads)
libtracer_test_warnings(subscriber_suspend_test)
add_test(NAME subscriber_suspend COMMAND subscriber_suspend_test)
# #2052 — with every source injected, a long vertex name and a bus link's :children[]
# listing draw nothing from the default root (the MCU arena).
if(LIBTRACER_NET_PLANE)
    add_executable(injected_scratch_test injected_scratch_test.cpp)
    target_link_libraries(injected_scratch_test PRIVATE libtracer)
    libtracer_test_warnings(injected_scratch_test)
    add_test(NAME injected_scratch COMMAND injected_scratch_test)
endif()

# #2024 — the subscription selector (an adapter header beside the core): switching, the field
# surface, refused switches under memory pressure, dangling refs, teardown, the creator door.
add_executable(subscription_selector_test subscription_selector_test.cpp)
target_link_libraries(subscription_selector_test PRIVATE libtracer)
libtracer_test_warnings(subscription_selector_test)
add_test(NAME subscription_selector COMMAND subscription_selector_test)

# #2114: the reference/06 self-describing record (user-range type, opt.PL=1) round-trips as
# one value; the POINT shape the page used to show stays refused as a branch write.
add_executable(structured_record_test structured_record_test.cpp)
target_link_libraries(structured_record_test PRIVATE libtracer)
libtracer_test_warnings(structured_record_test)
add_test(NAME structured_record COMMAND structured_record_test)

# #1622 (L7): the subscriber table is stored once: the published edge array carries the
# dispatch fields and the slot table the cold remainder; a refused replace changes nothing.
add_executable(edge_slot_table_test edge_slot_table_test.cpp)
target_link_libraries(edge_slot_table_test PRIVATE libtracer)
libtracer_test_warnings(edge_slot_table_test)
add_test(NAME edge_slot_table COMMAND edge_slot_table_test)

# #2448 — the timing-sensitive suites run alone under `ctest -j`. CI's PR and landing legs
# run ctest in parallel (core-ci.yml, CTEST_PARALLEL_LEVEL); these suites spend real
# sleeps, poll loops or socket timeouts (the CI time audit's sleep/poll list) or have
# failed timeout-shaped under load before (ws_frame_race, #2027), so a crowded runner would
# stretch the waits they measure. RUN_SERIAL keeps them off a loaded machine; every other
# test still runs beside its neighbours. Appended here, not beside each add_test, so the
# list is one place; `if(TEST)` skips a suite a configuration does not build.
foreach(_serial IN ITEMS
        send_stall                  # SO_SNDTIMEO send bounds, 200 ms sleeps, 10 ms poll loop
        transport_alloc_softfail    # 15 real sleeps (200 ms and 150 ms)
        tcp                         # 16 real sleeps, 2 s receive budgets
        ws_transport                # 50 / 20 ms sleeps, deadline waits
        udp                         # 150 ms sleep, 3 s drop-count deadlines
        ws_frame_race               # failed at ~92 s under TSan three times in Oct (#2027)
        esp_ws_client_recv          # real dial waits; 200 ms "did not dial" windows
        esp_ws_client_teardown      # 600 ms held write, 2.5 s hung dial, 1.5 s backoffs
        esp_ws_client_liveness      # 1.5 s reconnect backoffs; flaked under TSan (#1118)
        esp_ws_client_dial          # 1.5 s reconnect backoff
        esp_ws_client_dial_stats    # the dial suite, dial stats on
        esp_ws_client_traffic_stats # the dial suite, traffic stats on
        egress                      # wall-clock bound: two sends past a stuck writer < 50 ms
        frozen_peer                 # 200 ms sleeps, then asserts the poll thread kept up
        server_broadcast_unlocked   # client reads under a 300 ms SO_RCVTIMEO
)
    if(TEST ${_serial})
        set_tests_properties(${_serial} PROPERTIES RUN_SERIAL TRUE)
    endif()
endforeach()

# #2990: every test above can find the conformance vectors (test_vectors.hpp). APPEND, so a
# test's own ENVIRONMENT (the LSAN_OPTIONS above) is kept.
get_property(_lt_tests DIRECTORY PROPERTY TESTS)
set_property(TEST ${_lt_tests} APPEND PROPERTY ENVIRONMENT
    "LIBTRACER_VECTORS_DIR=${LIBTRACER_VECTORS_DIR}")

# #3024: the Noise suites, derived rather than listed. Every test executable in this directory
# that links `libtracer_noise` joins the `noise_suites` build target and its test gets the
# `noise` ctest label, so the crypto legs (core-ci `build-test-noise`) build and run exactly
# these with `--target noise_suites` and `ctest -L '^noise$'`. A suite that gains a Noise
# variant is covered by its link line alone. Its test is found by name, `<test>_test` or
# `<test>_runner`; a Noise-linked executable with no such test stops the configure.
if(TARGET libtracer_noise)
    add_custom_target(noise_suites)
    get_property(_libtracer_tests DIRECTORY PROPERTY TESTS)
    get_property(_libtracer_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _libtracer_targets)
        get_target_property(_type ${_target} TYPE)
        if(NOT _type STREQUAL "EXECUTABLE")
            continue()
        endif()
        get_target_property(_libs ${_target} LINK_LIBRARIES)
        if(NOT "libtracer_noise" IN_LIST _libs)
            continue()
        endif()
        add_dependencies(noise_suites ${_target})
        set(_labelled FALSE)
        foreach(_test IN LISTS _libtracer_tests)
            if(_target STREQUAL "${_test}_test" OR _target STREQUAL "${_test}_runner")
                set_property(TEST ${_test} APPEND PROPERTY LABELS noise)
                set(_labelled TRUE)
            endif()
        endforeach()
        if(NOT _labelled)
            message(FATAL_ERROR "${_target} links libtracer_noise but no test runs it as "
                                "<test>_test or <test>_runner, so the crypto legs would skip it")
        endif()
    endforeach()
endif()

# #2599: every test above without its own TIMEOUT gets the default (core/CMakeLists.txt). Keep
# this the last line, so a test added later picks it up.
libtracer_default_test_timeouts()
