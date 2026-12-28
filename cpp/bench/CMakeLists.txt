# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

cmake_minimum_required(VERSION 3.16)
project(libtracer_bench CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)  # -O3 for both sides; a fair comparison
endif()

# The two link modules are lean-default OFF since v0.17.0 (#1670); benches here measure both
# (peer-named listeners, a CAN link, the engine-managed DIAL), so this build opts in: the TU
# switches here, the matching config members in the preset fragment bound below. Cache
# defaults, not FORCE, so a caller can still turn either off on the command line.
set(LIBTRACER_TRANSPORT_CAN ON CACHE BOOL "Build the CAN transport (bench opts in, #1670)")
set(LIBTRACER_SELF_HEAL_LINKS ON CACHE BOOL "Build the S5 liveness engine (bench opts in, #1670)")

# Build libtracer from ../core (its tests/examples self-gate on PROJECT_IS_TOP_LEVEL).
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../core ${CMAKE_BINARY_DIR}/core)

# graph_t's two instrumentation counters (ancestor_walks, target_canonical_resolves) are compiled
# out by default (config_t::kInstrumentCounters, #1664), and so they are here: the perf gate and
# the symbol ratchet build from this file and must measure the library a node ships. ON binds the
# core test build's instrumented preset fragment for the WHOLE build (one fragment, one graph_t
# layout) and adds bench_target_binding, whose ablation reads the canonical-fallback counter.
option(LIBTRACER_INSTRUMENT_COUNTERS
       "Compile graph_t's instrumentation counters in (instrumented preset; bench_target_binding)"
       OFF)
# Either preset binds the two link-module opt-ins above (#1670); the instrumented one adds the
# counters. Exactly one is on the include path, so every TU resolves the same fragment.
if(LIBTRACER_INSTRUMENT_COUNTERS)
    target_include_directories(libtracer_core BEFORE PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../core/tests/instrumented)
else()
    target_include_directories(libtracer_core BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/preset)
endif()

add_executable(bench_libtracer bench_libtracer.cpp inproc_staged.cpp)
target_link_libraries(bench_libtracer PRIVATE libtracer)
target_compile_options(bench_libtracer PRIVATE -Wall -Wextra)

# Per-vector codec roundtrip bench — the `lang` axis (cpp-core) of the cross-core
# perf matrix (ADR-0032 / #96). Emits the same 12-field RESULT contract as the TS
# / Rust codec benches; defaults to the in-repo v1 conformance vectors.
add_executable(bench_codec bench_codec.cpp)
target_link_libraries(bench_codec PRIVATE libtracer)
target_compile_options(bench_codec PRIVATE -Wall -Wextra)
target_compile_definitions(bench_codec PRIVATE
    LIBTRACER_BENCH_DEFAULT_VECTORS="${CMAKE_CURRENT_SOURCE_DIR}/../../conformance/vectors/v1")

# Two-process network bench (real UDP). pub/sub roles; see run_net.sh.
# bench_libtracer_net (two-process ROUTER-flood bench) was retired with bridge_t
# (ADR-0040 — the net plane is explicit-source-routed FWD only). Two-node FWD delivery
# over a real transport is covered by cpp/core/tests/udp_test.

# COMPOSITION-THROUGHPUT comparison (#568): how many values a SUBSCRIBER PROCESS observes
# per second as the composition width K grows. libtracer ships a K-link rope as one
# sendmsg(iovec); an engine with no composite send needs K messages. Two processes, real
# loopback UDP, deliveries counted at the receiver, and a wire-use audit before any number is
# taken. Orchestrated by run_compose.sh. (Successor to the withdrawn bench_scatter, which was
# one process, egress-only, and published rate x K by arithmetic.)
add_executable(bench_compose_net bench_compose_net.cpp)
target_link_libraries(bench_compose_net PRIVATE libtracer)
target_compile_options(bench_compose_net PRIVATE -Wall -Wextra)

# The RECEIVER-side guards of that comparison, driven with bytes built in-process: the
# per-point nonce (which is what rejects a CONCURRENT run of the harness at the same K) and the
# sample floor under which a point emits no RESULT row. No network, no subprocess, no timing.
# Not named bench_* on purpose — it is a test, not an instrument, and gen_results_page's
# registry joins on the bench_*.cpp glob.
add_executable(test_compose_record test_compose_record.cpp)
target_compile_options(test_compose_record PRIVATE -Wall -Wextra)

# The DELIVERY-FIGURE guard of the in-process rows (#1481): `delivery_count.hpp` driven
# against a path-target topology built to shed, where a counted figure and `pub_s * fanout`
# part company. Needs libtracer (the drop accounting is the graph's), no network and no
# timing. Not named bench_* for the reason test_compose_record gives.
add_executable(test_delivery_count test_delivery_count.cpp)
target_link_libraries(test_delivery_count PRIVATE libtracer)
target_compile_options(test_delivery_count PRIVATE -Wall -Wextra)

# The BATCH-ROW estimator's self-test (#1804): `bench_common.hpp`'s `time_batches` keeps
# picoseconds, clears the 20 µs window floor on every sample and records the clock floor. No
# libtracer, no network. Not named bench_* for the reason test_compose_record gives.
add_executable(test_batch_timing test_batch_timing.cpp)
target_compile_options(test_batch_timing PRIVATE -Wall -Wextra)

# NETWORK transport comparison (UDP/TCP/WS over the loopback kernel path) — the
# libtracer side of the transport matrix vs Zenoh (bench_zenoh_net). Two PROCESSES
# (pub|sub role arg), same topology as the Zenoh bench; emits mode `net-<proto>`.
# Orchestrated per protocol by run_net.sh.
add_executable(bench_transports bench_transports.cpp)
target_link_libraries(bench_transports PRIVATE libtracer)
target_compile_options(bench_transports PRIVATE -Wall -Wextra)

# The 16KB-RAM zero-heap forward-path gate (ADR-0038): a global operator-new counter
# measures how many heap allocations one FWD forward hop costs. Report-only now (the
# Stage-1 baseline is non-zero); CI flips it to a hard gate (ZEROHEAP_MAX=0) at Stage-2.
#
# exact_rows.cpp adds #1808's exact-count rows (RAM per edge/link/1 KiB value, blocks per write,
# STREAM stripe-lock sections). `--wrap=pthread_mutex_lock` is that lock counter, the same
# instrument cpp/core/tests/stream_admit_one_lock_test.cpp asserts #1713 with.
add_executable(bench_forward_heap bench_forward_heap.cpp exact_rows.cpp)
target_link_libraries(bench_forward_heap PRIVATE libtracer)
target_link_options(bench_forward_heap PRIVATE "-Wl,--wrap=pthread_mutex_lock")
target_compile_options(bench_forward_heap PRIVATE -Wall -Wextra)

# The forward-demux baseline (ADR-0061's one open acceptance condition): times ONE FWD
# forward hop and separates the size-independent fixed cost (target first) from the
# registry scan's marginal cost (target last), swept over links-per-node. Landed against
# the flat by_name so it needs no strip-K code — it is the yardstick that PR must meet.
add_executable(bench_forward_demux bench_forward_demux.cpp)
target_link_libraries(bench_forward_demux PRIVATE libtracer)
target_compile_options(bench_forward_demux PRIVATE -Wall -Wextra)

# The ROPE forward arm (#668). bench_forward_demux drives the SPAN arm; nothing reached
# on_frame_rope, so changes there could only be argued structurally.
add_executable(bench_forward_rope bench_forward_rope.cpp)
target_link_libraries(bench_forward_rope PRIVATE libtracer)
target_compile_options(bench_forward_rope PRIVATE -Wall -Wextra)

# Steady-state stream delivery over the PAIR chain (#1951): what an established stream costs per
# sample at a terminus and at a forwarding hop, plus the per-link state a hop keeps for it.
add_executable(bench_chain_delivery bench_chain_delivery.cpp)
target_link_libraries(bench_chain_delivery PRIVATE libtracer)
target_compile_options(bench_chain_delivery PRIVATE -Wall -Wextra)

# Chain delivery over the RFC-0029 PAIR chain at 1 and 3 hops, with and without the reply
# relay (#1949). Its COMPACT arm went with COMPACT itself (#1951). A report, not a gate.
add_executable(bench_chain_delivery_pair bench_chain_delivery_pair.cpp)
target_link_libraries(bench_chain_delivery_pair PRIVATE libtracer)
target_compile_options(bench_chain_delivery_pair PRIVATE -Wall -Wextra)

# CAN send + reassembly CPU per frame size, and the receiver's RX-store RAM (#2049).
add_executable(bench_can_reassembly bench_can_reassembly.cpp)
target_link_libraries(bench_can_reassembly PRIVATE libtracer)
target_compile_options(bench_can_reassembly PRIVATE -Wall -Wextra)

# Terminus tier comparison (ADR-0053): the eager arena reader vs the lazy view reader on
# the SAME frame. Replaces argument with measurement on whether the single-link
# short-circuit in on_frame_rope_impl is a fast path or a missed one.
add_executable(bench_terminus_tier bench_terminus_tier.cpp)
target_link_libraries(bench_terminus_tier PRIVATE libtracer)
target_compile_options(bench_terminus_tier PRIVATE -Wall -Wextra)

# #2911: the terminus reply's dispatch onto its link, point-to-point and session-naming (A/B:
# build the same file on a pre-#2911 tree, where both rows reply through `send`).
add_executable(bench_reply_dispatch bench_reply_dispatch.cpp)
target_link_libraries(bench_reply_dispatch PRIVATE libtracer)
target_compile_options(bench_reply_dispatch PRIVATE -Wall -Wextra)

# #1533: what cleared and suspended subscriber slots cost a fan-out write (A/B: build the
# `cleared` arm on a pre-#1533 tree for the old per-entry skip).
add_executable(bench_subscriber_suspend bench_subscriber_suspend.cpp)
target_link_libraries(bench_subscriber_suspend PRIVATE libtracer)
target_compile_options(bench_subscriber_suspend PRIVATE -Wall -Wextra)

# #2024: a subscription-selector switch at fan 1 / 32 / 1024, and a fan-out write with a
# selector's suspended edges standing beside the delivering ones.
add_executable(bench_subscription_selector bench_subscription_selector.cpp)
target_link_libraries(bench_subscription_selector PRIVATE libtracer)
target_compile_options(bench_subscription_selector PRIVATE -Wall -Wextra)

# Many-core contention microbenchmarks (Wave 0e; the ADR-0032 measurement-first
# answer to the 128-core scaling question). bench_fanout_clone_storm measures
# segment-refcount cacheline contention under wide fan-out; bench_await_wakeup_storm
# measures condvar/await fan-in scaling. DIAGNOSTIC ONLY — thread-contention numbers
# are runner-dependent, so these are NOT wired into perf.yml's regression gate; run
# them on the real many-core host (the nightly row).
add_executable(bench_fanout_clone_storm bench_fanout_clone_storm.cpp)
target_link_libraries(bench_fanout_clone_storm PRIVATE libtracer)
target_compile_options(bench_fanout_clone_storm PRIVATE -Wall -Wextra)

add_executable(bench_await_wakeup_storm bench_await_wakeup_storm.cpp)
target_link_libraries(bench_await_wakeup_storm PRIVATE libtracer)
target_compile_options(bench_await_wakeup_storm PRIVATE -Wall -Wextra)

# The FWD router's RX failable-source topology (ADR-0067 3, #625): shared heap vs one
# shared pool vs one pool per child, swept over T receive threads. Diagnostic, not a perf
# gate — thread-contention numbers are runner-dependent.
add_executable(bench_rx_source_topology bench_rx_source_topology.cpp)
target_link_libraries(bench_rx_source_topology PRIVATE libtracer)
target_compile_options(bench_rx_source_topology PRIVATE -Wall -Wextra)

# The declaration-gated write rows (#2032): a write through an `on_admit` filter and through a
# payload-right table, 64 B .. 16 KiB, with and without re-registration churn at a sibling
# address, plus the table bytes that churn leaves live. Diagnostic, not a perf gate.
add_executable(bench_admission_gate bench_admission_gate.cpp)
target_link_libraries(bench_admission_gate PRIVATE libtracer)
target_compile_options(bench_admission_gate PRIVATE -Wall -Wextra)

# #2845: retire and revive one vertex with no collect(); the cycle rate as the park fills.
# Diagnostic, not a perf gate.
add_executable(bench_retire_park bench_retire_park.cpp)
target_link_libraries(bench_retire_park PRIVATE libtracer)
target_compile_options(bench_retire_park PRIVATE -Wall -Wextra)

# #2846: an exclusive map-lock holder's latency while N threads run subtree walks; a walk
# yields to a waiting writer, so the latency should not grow with N. Diagnostic, not a gate.
add_executable(bench_walk_writer bench_walk_writer.cpp)
target_link_libraries(bench_walk_writer PRIVATE libtracer)
target_compile_options(bench_walk_writer PRIVATE -Wall -Wextra)

# The LKV slot under concurrency (ADR-0064 2, #604): today's atomic<shared_ptr> against a
# no-reclamation ceiling, epoch-based reclamation and hazard pointers, in three shapes, plus
# the same question on the real graph_t::write path. The ADR's own closing consequence names
# this bench as the prerequisite to attempting 2. Diagnostic, not a perf gate.
add_executable(bench_lkv_slot bench_lkv_slot.cpp)
target_link_libraries(bench_lkv_slot PRIVATE libtracer)
target_compile_options(bench_lkv_slot PRIVATE -Wall -Wextra)

# Hazard-slot node ACQUISITION in isolation (#873 phase 2). bench_lkv_slot above measures the
# slot under concurrency, where acquisition is amortized to a free-list hit and a substrate
# change would read as a flat line; this one holds thousands of never-written slots live so
# every publish takes the allocating arm. Instantiates hazard_slot_t DIRECTLY, so it measures
# the same code whichever `lkv_slot_t` the build binds. Diagnostic, not a perf gate.
add_executable(bench_hazard_node bench_hazard_node.cpp)
target_link_libraries(bench_hazard_node PRIVATE libtracer)
target_compile_options(bench_hazard_node PRIVATE -Wall -Wextra)

# What one shared cache line costs, with libtracer entirely out of the picture: nine
# primitives (private counter, read-only share, 1/2/4 contended RMWs, shared_mutex read
# lock, mutex, atomic<shared_ptr> load, shared_ptr copy) swept across thread counts. The
# instrument behind docs/design/concurrency/ — committed so its constants are reproducible
# on the reader's own box, which is the point. Diagnostic, never a perf gate.
add_executable(bench_contention bench_contention.cpp)
target_link_libraries(bench_contention PRIVATE libtracer)
target_compile_options(bench_contention PRIVATE -Wall -Wextra)

# The producer-side publish leg, isolated (#1485/#1495): `assign` (state only) against
# `write` (state then deliver), at 0 and 1 subscribers. The in-tree instrument for the two
# absolutes RFC-0025 §4.6.2's 2026-08-24 erratum demoted to a host-stamped basis. Registered
# and run on demand; not a perf gate — every arm is a subset of the already-gated `inproc`.
add_executable(bench_publish_leg bench_publish_leg.cpp)
target_link_libraries(bench_publish_leg PRIVATE libtracer)
target_compile_options(bench_publish_leg PRIVATE -Wall -Wextra)

# N writers on ONE vertex, plain against STREAM (#1485/#1495): the in-tree instrument for
# §4.6.2's four-writer leg. Reports the same-run stream/lock-free ratio per writer count.
# Diagnostic, never a perf gate — a many-thread aggregate rate is a property of the host.
add_executable(bench_writer_fanin bench_writer_fanin.cpp)
target_link_libraries(bench_writer_fanin PRIVATE libtracer)
target_compile_options(bench_writer_fanin PRIVATE -Wall -Wextra)

# Zenoh side — built only when the prebuilt is vendored (run cpp/bench/fetch_zenoh.sh).
#
# The zenoh-cpp directory carries its version in its name, so it is DISCOVERED rather than
# written down here. It used to be hardcoded, which silently coupled this file to
# fetch_zenoh.sh's ZVER: bumping the fetcher left this path pointing at a directory that no
# longer existed, the `EXISTS` guard below went false, and the build skipped the Zenoh
# targets with a STATUS message — so the comparison would quietly publish libtracer's
# numbers with no second engine beside them and nothing would have failed. An omitted
# opponent must not be reachable by forgetting to edit a second file.
set(ZC ${CMAKE_CURRENT_SOURCE_DIR}/vendor/zenoh-c)
file(GLOB ZCPP_CANDIDATES ${CMAKE_CURRENT_SOURCE_DIR}/vendor/zenoh-cpp-*)
set(ZCPP "ZCPP-NOTFOUND")
foreach(cand ${ZCPP_CANDIDATES})
    if(EXISTS ${cand}/include/zenoh.hxx)
        set(ZCPP ${cand})
    endif()
endforeach()
if(EXISTS ${ZC}/lib/libzenohc.so AND EXISTS ${ZCPP}/include/zenoh.hxx)
    add_executable(bench_zenoh bench_zenoh.cpp)
    add_executable(bench_zenoh_net bench_zenoh_net.cpp)
    add_executable(bench_zenoh_compose bench_zenoh_compose.cpp)
    add_executable(bench_zenoh_link bench_zenoh_link.cpp malloc_probe.cpp)  # #2065
    foreach(t bench_zenoh bench_zenoh_net bench_zenoh_compose bench_zenoh_link)
        target_include_directories(${t} PRIVATE ${ZC}/include ${ZCPP}/include)
        target_link_libraries(${t} PRIVATE ${ZC}/lib/libzenohc.so)
        target_compile_definitions(${t} PRIVATE ZENOHCXX_ZENOHC)
        set_target_properties(${t} PROPERTIES BUILD_RPATH ${ZC}/lib INSTALL_RPATH ${ZC}/lib)
    endforeach()
else()
    message(STATUS "bench: zenoh not vendored; skipping zenoh benches (run cpp/bench/fetch_zenoh.sh)")
endif()

# The scatter-gather width at which a REAL transport starts allocating — the term
# bench_forward_heap's stub link cannot see (its capture_transport_t never assembles an iovec).
add_executable(bench_transport_iov bench_transport_iov.cpp)
target_link_libraries(bench_transport_iov PRIVATE libtracer)
target_compile_options(bench_transport_iov PRIVATE -Wall -Wextra)

# Per-frame heap allocations on the REAL wire, EGRESS and INGRESS. bench_transport_iov counts
# only the sending thread's gather; nothing has ever counted the receive loop. Thread-local
# counters attribute each side separately.
add_executable(bench_wire_heap bench_wire_heap.cpp)
target_link_libraries(bench_wire_heap PRIVATE libtracer)
target_compile_options(bench_wire_heap PRIVATE -Wall -Wextra)

# Aggregate throughput vs concurrent peer count — prices tcp_server_transport_t's SINGLE poll
# thread (the "MCU-shaped choice, #362") on a many-core host, which nothing else measures.
add_executable(bench_tcp_fanin bench_tcp_fanin.cpp)
target_link_libraries(bench_tcp_fanin PRIVATE libtracer)
target_compile_options(bench_tcp_fanin PRIVATE -Wall -Wextra)

# #3396: one WebSocket session's egress write and role release per frame size (64 B to 16 KiB),
# one publisher or two racing for the session's writer role.
add_executable(bench_stream_egress bench_stream_egress.cpp)
target_link_libraries(bench_stream_egress PRIVATE libtracer)
target_compile_options(bench_stream_egress PRIVATE -Wall -Wextra)

# Resolves what bench_tcp_fanin cannot: its idle-fanout arm holds the work constant and sweeps
# CONNECTED-BUT-SILENT peers, so the O(peers) poll and the locked pollfd rebuild are priced apart
# from the thread's own saturation (ADR-0071).
# The census #617 turns on: which vertices carry an extension block, and how many of those
# hold QoS byte-identical to the default. Counted, never timed.
add_executable(bench_qos_census bench_qos_census.cpp)
target_link_libraries(bench_qos_census PRIVATE libtracer)
target_compile_options(bench_qos_census PRIVATE -Wall -Wextra)

add_executable(bench_tcp_peer_scaling bench_tcp_peer_scaling.cpp)
target_link_libraries(bench_tcp_peer_scaling PRIVATE libtracer)
target_compile_options(bench_tcp_peer_scaling PRIVATE -Wall -Wextra)

# Validates the tail estimator itself against analytically known distributions. Links nothing:
# bench::Latency is header-only, and the point is that a p999 failure here is a defect in the
# instrument and not in libtracer. Exit status is the FAIL count, so it can gate.
add_executable(bench_tail_validate bench_tail_validate.cpp)
target_compile_options(bench_tail_validate PRIVATE -Wall -Wextra)

# The mount descent's k=W..1 width loop vs one full-table scan — the headroom a single-pass
# descent could win, measured at W>3 where the shipped cap makes it invisible.
# The A/B the width lift is gated on (#523). Deliberately written to compile UNCHANGED
# against the pre-lift tree, so the two binaries can be interleaved on one machine.
# The PRODUCER fan-out's reply leg (#504): a write to a vertex with N remote subscribers runs
# deliver_remote N times, and each opens with a by_name registry scan. Prices that scan per
# delivery — swept over fan-out, registry width and scan position — with an exact resolution
# count taken through the bus-peer tier.
add_executable(bench_reply_leg bench_reply_leg.cpp)
target_link_libraries(bench_reply_leg PRIVATE libtracer)
target_compile_options(bench_reply_leg PRIVATE -Wall -Wextra)

# #3186 — one remote write, canonical path vs the learned PAIR element (RFC-0029 §6.2).
add_executable(bench_write_spelling bench_write_spelling.cpp)
target_link_libraries(bench_write_spelling PRIVATE libtracer)
target_compile_options(bench_write_spelling PRIVATE -Wall -Wextra)

# #3286 — a plain VALUE's payload read from a span: the accessor against tlv_node_t::over.
add_executable(bench_plain_value bench_plain_value.cpp)
target_link_libraries(bench_plain_value PRIVATE libtracer)
target_compile_options(bench_plain_value PRIVATE -Wall -Wextra)

# #3284 — one acknowledged field write, request in and ack out; run_resolve_profile.sh splits
# its terminus cost by phase under callgrind.
add_executable(bench_field_write bench_field_write.cpp)
target_link_libraries(bench_field_write PRIVATE libtracer)
target_compile_options(bench_field_write PRIVATE -Wall -Wextra)

# What target_binding_t buys the LOCAL target edge (#830, shipped in #1174): the depth A/B
# between `deref_vertex_slot` and the `find_ptr` fallback, its A/A null, and the
# target_canonical_resolves() ablation — all in ONE binary, because both arms are the same
# shipped `dispatch_edge_target` selected by the shipped mint rule in `admit_subscriber`.
#
# Its ablation READS graph_t::target_canonical_resolves(), an instrumentation counter a lean build
# compiles out (config_t::kInstrumentCounters, #1664), so it is built only when the bench build
# opts in to the instrumented preset below.
if(LIBTRACER_INSTRUMENT_COUNTERS)
    add_executable(bench_target_binding bench_target_binding.cpp)
    target_link_libraries(bench_target_binding PRIVATE libtracer)
    target_compile_options(bench_target_binding PRIVATE -Wall -Wextra)
endif()

add_executable(bench_mount_resolve bench_mount_resolve.cpp)
target_link_libraries(bench_mount_resolve PRIVATE libtracer)
target_compile_options(bench_mount_resolve PRIVATE -Wall -Wextra)

# The TCP server's END-TO-END baseline (throughput AND the p50/p99/p999/max latency
# distribution) swept over concurrent peers — the join of bench_tcp_fanin's fan-in topology
# with bench_transports' timestamped payload. Diagnostic, not a perf gate.
add_executable(bench_tcp_baseline bench_tcp_baseline.cpp)
target_link_libraries(bench_tcp_baseline PRIVATE libtracer)
target_compile_options(bench_tcp_baseline PRIVATE -Wall -Wextra)

# The Noise link harness (#2065), measured before the binding lands (RFC-0033 #2063, #2064).
# Diagnostic, not a perf gate. Three binaries share link_harness.hpp / malloc_probe.cpp:
#  - bench_noise_link: libtracer's LINK arms — the plain UDP link now, the Noise link behind
#    LIBTRACER_BENCH_NOISE_LINK (needs #2064's link kind in the tree);
#  - bench_noise_crypto: the CRYPTO arm — per-frame ChaCha20-Poly1305 and the NNpsk0 handshake
#    on every backend found here (libsodium, OpenSSL, mbedTLS PSA); a backend that is not found
#    is left out, never fetched;
#  - bench_zenoh_link (in the Zenoh block below): Zenoh over UDP, TLS and QUIC, the same rows.
# malloc_probe.cpp interposes malloc for the whole executable, so it is linked only here.
option(LIBTRACER_BENCH_NOISE_LINK
    "Compile bench_noise_link's Noise arm (#2073; needs LIBTRACER_NOISE_CRYPTO set)" OFF)
add_executable(bench_noise_link bench_noise_link.cpp malloc_probe.cpp)
target_link_libraries(bench_noise_link PRIVATE libtracer)
target_compile_options(bench_noise_link PRIVATE -Wall -Wextra)
if(LIBTRACER_BENCH_NOISE_LINK)
    if(NOT TARGET libtracer_noise)
        message(FATAL_ERROR "LIBTRACER_BENCH_NOISE_LINK needs a crypto backend: "
                            "-DLIBTRACER_NOISE_CRYPTO=openssl|sodium|psa")
    endif()
    target_link_libraries(bench_noise_link PRIVATE libtracer_noise)
    target_compile_definitions(bench_noise_link PRIVATE LIBTRACER_BENCH_NOISE_LINK=1)
endif()

add_executable(bench_noise_crypto bench_noise_crypto.cpp malloc_probe.cpp)
target_compile_options(bench_noise_crypto PRIVATE -Wall -Wextra)
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(BENCH_SODIUM QUIET IMPORTED_TARGET libsodium)
endif()
if(BENCH_SODIUM_FOUND)
    target_link_libraries(bench_noise_crypto PRIVATE PkgConfig::BENCH_SODIUM)
    target_compile_definitions(bench_noise_crypto PRIVATE LIBTRACER_BENCH_HAVE_SODIUM=1)
endif()
find_package(OpenSSL QUIET COMPONENTS Crypto)
if(OPENSSL_FOUND AND OPENSSL_VERSION VERSION_GREATER_EQUAL 3.0)
    target_link_libraries(bench_noise_crypto PRIVATE OpenSSL::Crypto)
    target_compile_definitions(bench_noise_crypto PRIVATE LIBTRACER_BENCH_HAVE_OPENSSL=1)
endif()
# mbedTLS has no system package worth measuring (Ubuntu ships 2.28, no PSA ChaCha20-Poly1305),
# and the one that matters is the copy ESP-IDF builds. Point this at an mbedTLS 3.6 or 4.x
# source tree — e.g. $IDF_PATH/components/mbedtls/mbedtls — and it is built from that tree,
# offline, with its default configuration plus the one ESP-IDF option that changes a frame's
# cost: MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS (IDF's esp_config.h sets it; without it every PSA
# call copies its buffers through the heap). ESP-IDF's 4.x fork includes two public headers its
# port directory supplies; noise_crypto_shim/ stands in for them on the host.
set(LIBTRACER_BENCH_MBEDTLS_SOURCE "" CACHE PATH
    "mbedTLS 3.6/4.x source tree for bench_noise_crypto's PSA backend (empty = skip)")
if(LIBTRACER_BENCH_MBEDTLS_SOURCE)
    include(ExternalProject)
    set(BENCH_MBEDTLS_BIN ${CMAKE_BINARY_DIR}/mbedtls-build)
    ExternalProject_Add(bench_mbedtls
        SOURCE_DIR ${LIBTRACER_BENCH_MBEDTLS_SOURCE}
        BINARY_DIR ${BENCH_MBEDTLS_BIN}
        CMAKE_ARGS -DCMAKE_BUILD_TYPE=Release -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF
                   -DGEN_FILES=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON
                   "-DCMAKE_C_FLAGS=-I${CMAKE_CURRENT_SOURCE_DIR}/noise_crypto_shim -DMBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS"
                   -DCMAKE_C_COMPILER_LAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}
        INSTALL_COMMAND ""
        BUILD_BYPRODUCTS ${BENCH_MBEDTLS_BIN}/library/libmbedcrypto.a)
    add_dependencies(bench_noise_crypto bench_mbedtls)
    target_include_directories(bench_noise_crypto SYSTEM PRIVATE
        ${LIBTRACER_BENCH_MBEDTLS_SOURCE}/include
        ${LIBTRACER_BENCH_MBEDTLS_SOURCE}/tf-psa-crypto/include
        ${LIBTRACER_BENCH_MBEDTLS_SOURCE}/tf-psa-crypto/drivers/builtin/include
        ${BENCH_MBEDTLS_BIN}/include ${BENCH_MBEDTLS_BIN}/tf-psa-crypto/include)
    target_link_libraries(bench_noise_crypto PRIVATE ${BENCH_MBEDTLS_BIN}/library/libmbedcrypto.a)
    target_compile_definitions(bench_noise_crypto PRIVATE LIBTRACER_BENCH_HAVE_PSA=1)
endif()
message(STATUS "bench_noise_crypto backends: sodium=${BENCH_SODIUM_FOUND} "
               "openssl=${OPENSSL_FOUND} mbedtls-psa=${LIBTRACER_BENCH_MBEDTLS_SOURCE}")

# Per-connection RAM census (the transport plane's half of the ADR-0038 memory gate):
# a counting operator-new measures the LIVE heap a real established connection holds,
# across accept -> established -> big frame -> teardown -> reconnect, for tcp / ws /
# udp / can. Diagnostic, not a perf gate — it stands up real loopback sockets.
add_executable(bench_conn_ram bench_conn_ram.cpp)
target_link_libraries(bench_conn_ram PRIVATE libtracer)
target_compile_options(bench_conn_ram PRIVATE -Wall -Wextra)

# The peer-path counted metrics (#2137): copies, socket syscalls and voluntary switches per
# relayed frame, and idle wakeups per second. COUNTS, not times — the WIDE rows of the
# counted-metrics ledger (cpp/bench/ledger/, gated by cpp/bench/counted_ledger.py on every PR).
# The executable compiles its own transport_ws.cpp, built so that the client's masking pass
# reports its size (the copy a memcpy interposer cannot see, #2145). Every symbol of that TU
# is then defined here, so the archive's transport_ws.cpp.o is never pulled; if it were, the
# link would fail on a duplicate definition rather than count the wrong copy.
# That holds only while transport_ws.cpp is the one library file that includes ws.hpp: a second
# includer would instantiate mask_copy without the hook (an ODR split, and uncounted copies).
# ws_assembler.hpp includes ws.hpp for the opcode (#2483), and ws_framing.hpp includes both for
# the receive rules (#2484), so each counts as ws.hpp here: no library file but transport_ws.cpp
# may include any of them.
# Checked here, at configure time, so the bench cannot build on a tree that breaks it.
file(GLOB_RECURSE _ws_includers_candidates
     "${CMAKE_CURRENT_SOURCE_DIR}/../core/src/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../core/src/*.hpp"
     "${CMAKE_CURRENT_SOURCE_DIR}/../core/include/*.hpp"
     "${CMAKE_CURRENT_SOURCE_DIR}/../links/*/src/*.cpp"
     "${CMAKE_CURRENT_SOURCE_DIR}/../links/*/include/*.hpp"
     "${CMAKE_CURRENT_SOURCE_DIR}/../platform/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../platform/*.hpp")
foreach(_f IN LISTS _ws_includers_candidates)
    get_filename_component(_name "${_f}" NAME)
    if(_name STREQUAL "transport_ws.cpp" OR _name STREQUAL "ws.hpp" OR _name STREQUAL "ws_assembler.hpp"
       OR _name STREQUAL "ws_framing.hpp")
        continue()
    endif()
    file(STRINGS "${_f}" _hit
         REGEX "#[ \t]*include[ \t]*[<\"]libtracer/ws/ws(_assembler|_framing)?\\.hpp[>\"]")
    if(_hit)
        message(FATAL_ERROR "bench_peer_counts: ${_f} includes libtracer/ws/ws.hpp, ws_assembler.hpp or ws_framing.hpp; "
                            "only cpp/links/ws/src/transport_ws.cpp may (see the note above bench_peer_counts)")
    endif()
endforeach()
add_executable(bench_peer_counts bench_peer_counts.cpp
               ${CMAKE_CURRENT_SOURCE_DIR}/../links/ws/src/transport_ws.cpp)
target_compile_definitions(bench_peer_counts PRIVATE LIBTRACER_COUNT_MASK_COPY=bench_note_mask_copy)
target_link_libraries(bench_peer_counts PRIVATE libtracer ${CMAKE_DL_LIBS})
# transport_ws.cpp sets its sockets' options through the posix-sockets block's private
# `socket_send.hpp` (#3225), as the ws module's own build does.
target_include_directories(bench_peer_counts PRIVATE
                           ${CMAKE_CURRENT_SOURCE_DIR}/../platform/blocks/posix-sockets/src)
# The interposed memcpy/memmove are byte loops; without this flag GCC recognizes the loop
# idiom and compiles it back into a call to memcpy, which then recurses into itself.
target_compile_options(bench_peer_counts PRIVATE -Wall -Wextra -fno-tree-loop-distribute-patterns)

# WHOLE-NODE RAM census: what a 100-vertex graph (values 4..64 B, mixed int / array /
# STREAM shapes) costs in heap bytes, staged from an empty graph_t through the
# SPEC-created TCP listener to steady state under a real remote peer PROCESS. Where
# bench_conn_ram prices ONE CONNECTION, this prices the node around it. Diagnostic,
# not a perf gate — it forks a peer and stands up a real loopback socket.
add_executable(bench_ram_census_tcp bench_ram_census_tcp.cpp)
target_link_libraries(bench_ram_census_tcp PRIVATE libtracer)
target_compile_options(bench_ram_census_tcp PRIVATE -Wall -Wextra)

# What the transport iovec spill COSTS and how often it is reached. bench_transport_iov found
# WHERE the boundary sits (17 caller spans); this one measures the egress span count a real
# rope forward hop produces, the latency of one spill (isolated and behind a real sendmsg),
# and prices it against transport_t::send(iov)'s always-allocating default. Diagnostic.
add_executable(bench_iov_spill_cost bench_iov_spill_cost.cpp)
target_link_libraries(bench_iov_spill_cost PRIVATE libtracer)
target_compile_options(bench_iov_spill_cost PRIVATE -Wall -Wextra)

# Costs the ADR-0065 `block_source_t` migration (#603 defect 1): a deterministic BLOCK census
# of the peer-driven route-handle control path (which blocks go through the injected seam and
# which escape to the global heap), plus an interleaved A/B of the two guard shapes — the
# `std::vector` + `detail::try_push_back` probe pattern the 29 call sites use today against
# `block_array_t` over an injected `block_source_t`, with an unguarded `push_back` control arm.
# Diagnostic, not a perf gate.
add_executable(bench_failable_census bench_failable_census.cpp)
target_link_libraries(bench_failable_census PRIVATE libtracer)
target_compile_options(bench_failable_census PRIVATE -Wall -Wextra)

# RFC-0022 §6's implementation gate: does turning §3.D's pin predicate on by default buy
# latency, and at what K? Two halves, because §6 demands both halves of the dual target.
#
#   bench_pin_ratio — the WRITE store leg over a (payload x segment) grid, every arm rotating
#     inside ONE process (the recorded 2.8x sequential swing is what that defends against).
#   bench_pin_net   — two PROCESSES over real UDP with a delivery-COUNTING receiver and a
#     bounded RX pool, so the throughput claim is a receiver's count and the RAM claim is a
#     measured free-slot floor rather than arithmetic.
#
# The decision site's pin/copy counters are armed by `kInstrumentCounters`, so they come with
# LIBTRACER_INSTRUMENT_COUNTERS=ON above (the old LIBTRACER_PIN_INSTRUMENT switch was folded
# into that trait in #1722, and defining the macro is now a compile error). Both benches ALSO
# carry an instrument that needs no configuration — segment-pointer identity between the stored
# value and the frame — which is what lets this exact source build as the untouched-main
# control arm.

add_executable(bench_pin_ratio bench_pin_ratio.cpp)
target_link_libraries(bench_pin_ratio PRIVATE libtracer)
target_compile_options(bench_pin_ratio PRIVATE -Wall -Wextra)

add_executable(bench_pin_net bench_pin_net.cpp)
target_link_libraries(bench_pin_net PRIVATE libtracer)
target_compile_options(bench_pin_net PRIVATE -Wall -Wextra)

# #1266 — the subscriber-index interning A/B. Four index arms in ONE binary (sentinel /
# string-keyed / token-keyed / graph-only re-key) plus the live subscribe_wire path, swept over
# 4/8/16/32/65 links at two vertex populations, with a counting pmr resource reporting bytes at
# rest on the same axis. In-binary because this host's cross-build layout sensitivity is up to
# +9.8% on an untouched leg (cpp/bench/README.md) — larger than part of the effect being hunted.
# Driven by run_subscribe_index.sh, collated by collate_subscribe_index.py.
add_executable(bench_subscribe_index bench_subscribe_index.cpp)
target_link_libraries(bench_subscribe_index PRIVATE libtracer)
target_compile_options(bench_subscribe_index PRIVATE -Wall -Wextra)

# #941 / ADR-0079 §Verification — the PER-CONFIGURATION allocation-store sweep. Four arms
# (H-baseline / WIDE / MID / NARROW) over ONE workload that draws all four ADR-0079 channels,
# reporting latency, fan-out throughput across T={1,2,4,8,16,24} and store high-water. The arms
# rotate inside ONE process because this host's cross-build layout sensitivity is up to +9.8% on
# an untouched leg (cpp/bench/README.md) — larger than part of the effect being measured.
# Driven by run_store_sweep.sh, collated by collate_store_sweep.py.
# #1485 — the vertex-count scaling sweep. Sweeps registered-vertex population over
# 1e3/1e4/1e5/1e6 and DECOMPOSES the topic-count growth #1480 measured into legs that can each
# be attributed: bound-handle delivery (residency), find() alone (resolution), a fixed-shape
# probe address (ADR-0057 descent flatness), and a working-set control that keeps N resident
# while touching one. Plus register_vertex_key descent, the O(N) vertex_slot reverse scan,
# for_each_vertex enumeration and a MEASURED bytes-per-vertex census (mallinfo2 + RSS).
# All arms rotate inside ONE process because this host's cross-build layout sensitivity is up to
# +9.8% on an untouched leg (cpp/bench/README.md) — larger than the effect being decomposed.
# Diagnostic, never a perf gate. Driven by run_scale_sweep.sh.
add_executable(bench_scale_sweep bench_scale_sweep.cpp)
target_link_libraries(bench_scale_sweep PRIVATE libtracer)
target_compile_options(bench_scale_sweep PRIVATE -Wall -Wextra)

add_executable(bench_store_sweep bench_store_sweep.cpp)
target_link_libraries(bench_store_sweep PRIVATE libtracer)
target_compile_options(bench_store_sweep PRIVATE -Wall -Wextra)

# The memory half of the same sweep, in its OWN binary: a global operator new/delete override
# counting what ESCAPES each composition to the process heap. Separate because that override
# costs a relaxed atomic load per allocation, on arms that allocate at different rates.
# Driven by run_store_sweep.sh, collated by collate_store_sweep.py.
add_executable(bench_store_escape bench_store_escape.cpp)
target_link_libraries(bench_store_escape PRIVATE libtracer)
target_compile_options(bench_store_escape PRIVATE -Wall -Wextra)

# The RETENTION-ROLE write asymmetry (#1505): the same write at a vertex that retains an LKV
# versus one that retains nothing. Nothing else in the suite sweeps the role of the WRITTEN
# vertex — inproc-target-* sweeps the role of the delivery TARGET — so the notify clone a
# HANDLER paid before every store was priced nowhere. #1505 removed that clone on the strength
# of these rows; they stay as the standing role-axis instrument. Diagnostic, never a perf gate.
add_executable(bench_source_role bench_source_role.cpp)
target_link_libraries(bench_source_role PRIVATE libtracer)
target_compile_options(bench_source_role PRIVATE -Wall -Wextra)

# The heap half of that question, in its OWN binary for the reason bench_store_escape gives:
# the counting operator-new override costs a relaxed atomic load per allocation, charged to
# whichever arm allocates more — which is the retaining arm under comparison.
add_executable(bench_source_role_alloc bench_source_role_alloc.cpp)
target_link_libraries(bench_source_role_alloc PRIVATE libtracer)
target_compile_options(bench_source_role_alloc PRIVATE -Wall -Wextra)

# RFC-0028's per-publish allocation census: allocs / bytes / copies per stage of the value
# path (local callback fan-out, local target, producer-own, egress, ingress). The `local-cb`
# row is slice 3's gate (one block per publish, <= 40 B on the host).
add_executable(bench_lean_value_path bench_lean_value_path.cpp)
target_link_libraries(bench_lean_value_path PRIVATE libtracer)
target_compile_options(bench_lean_value_path PRIVATE -Wall -Wextra)
