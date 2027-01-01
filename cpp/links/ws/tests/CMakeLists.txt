# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The ws link module's own tests (#3254). Each links `libtracer_ws` (and so the http module,
# links/common, the platform and core) and not the library around the modules;
# libtracer_link_module_tests, at the end, labels them `ws` and builds them with
# `libtracer_ws_tests`. The shared test helpers are core's, in cpp/core/tests.

# #54 — transport_ws RFC 6455 protocol layer (handshake key + frame codec; header-only).
add_executable(ws_test ws_test.cpp)
target_link_libraries(ws_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_test)
add_test(NAME ws COMMAND ws_test)

# #2483 — ws_assembler_t, the one RFC 6455 reassembly (header-only), pinned by one table.
add_executable(ws_assembler_test ws_assembler_test.cpp)
target_link_libraries(ws_assembler_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_assembler_test)
add_test(NAME ws_assembler COMMAND ws_assembler_test)

# #2484 — ws_framing_t (header-only), the one set of RFC 6455 receive rules, framing a raw
# stream through frame_ingress_t::feed in pieces cut at every size.
add_executable(ws_framing_test ws_framing_test.cpp)
target_link_libraries(ws_framing_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_framing_test)
add_test(NAME ws_framing COMMAND ws_framing_test)

# #54 — transport_ws server socket layer (TCP accept + RFC6455 handshake + transport_t).
add_executable(ws_transport_test ws_transport_test.cpp)
target_link_libraries(ws_transport_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_transport_test)
add_test(NAME ws_transport COMMAND ws_transport_test)
libtracer_skips_own_thread_links(ws_transport)
# A send that waits on the parked peer hangs rather than fails (#3158 full-window checks),
# so a hang ends here: the test runs about 4 s plain and under 10 s under TSan with three
# processes per CPU.
set_tests_properties(ws_transport PROPERTIES TIMEOUT 60)

# #872 — the WS DATA path is bounded by the injected (backend, max_frame) seam: an over-cap
# declared length is refused off the frame HEADER (measured against the process peak RSS, not
# inferred), fragments cannot sum past the cap, and backend exhaustion is counted backpressure.
add_executable(ws_rx_bound_test ws_rx_bound_test.cpp)
target_link_libraries(ws_rx_bound_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_rx_bound_test)
add_test(NAME ws_rx_bound COMMAND ws_rx_bound_test)
libtracer_skips_own_thread_links(ws_rx_bound)

# #2152: the raw-HTTP seam serves the application's HTTP on the WebSocket port.
add_executable(ws_http_seam_test ws_http_seam_test.cpp)
target_link_libraries(ws_http_seam_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_http_seam_test)
add_test(NAME ws_http_seam COMMAND ws_http_seam_test)

# #3194: the HTTP responder on that seam: limits, streamed bodies, keep-alive. It runs again on
# lwIP's Unix port (LIBTRACER_LINUX_LWIP, #3258), whose sendmsg is the chip's.
add_executable(http_responder_test http_responder_test.cpp)
target_link_libraries(http_responder_test PRIVATE libtracer_ws)
libtracer_test_warnings(http_responder_test)
add_test(NAME http_responder COMMAND http_responder_test)
set_tests_properties(http_responder PROPERTIES TIMEOUT 120)

# RFC-0028 §6.9 / §9 item 6 — the two-frame race on one socket, the guard slice 9 lands
# behind: two threads publish onto ONE WS peer (the client's enqueue-then-write queue, and
# the server's broadcast + directed doors), and every frame must arrive whole, in each
# thread's order, or be dropped and counted. A retained-value queued send is one partial
# write away from a torn frame, and nothing else here races two frames onto one socket.
add_executable(ws_frame_race_test ws_frame_race_test.cpp)
target_link_libraries(ws_frame_race_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_frame_race_test)
add_test(NAME ws_frame_race COMMAND ws_frame_race_test)
set_tests_properties(ws_frame_race PROPERTIES TIMEOUT 240)

# #934 car B — the WS OPENING HANDSHAKE is bounded by an injected PRE-AUTH budget: a
# never-terminated Upgrade request is refused BEFORE it is buffered (measured against the
# process peak RSS, not inferred), the refusal is counted and closes the link, the honored
# budget is the configured tighten-only `max_handshake`, and a legal dribbled request still
# completes — the budget is the whole request, not one read of it.
add_executable(ws_handshake_bound_test ws_handshake_bound_test.cpp)
target_link_libraries(ws_handshake_bound_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_handshake_bound_test)
add_test(NAME ws_handshake_bound COMMAND ws_handshake_bound_test)

# #2305 — the client's masking-key stream is seeded from one read of the platform's `random`
# seam per dial, never from a clock: two dials from one stack frame get different first masking
# keys. #3442: the link-time wrap of the seam's own source injects a fixed seed and a failed read.
add_executable(ws_mask_seed_test ws_mask_seed_test.cpp)
target_link_libraries(ws_mask_seed_test PRIVATE libtracer_ws)
target_link_options(ws_mask_seed_test PRIVATE "-Wl,--wrap=getrandom")
libtracer_test_warnings(ws_mask_seed_test)
add_test(NAME ws_mask_seed COMMAND ws_mask_seed_test)
libtracer_skips_own_thread_links(ws_mask_seed)

# #3505 — a client's send draws one block, masks each byte once, never writes the bytes it
# masks, and is refused whole. The wrap of the socket writes cuts frames short. Built again over
# the link I/O pool preset in cpp/core/tests (ws_mask_chunk_pool). transport_ws.cpp is compiled in
# with the mask-copy counter, and shadows the archive's.
add_executable(ws_mask_chunk_test ws_mask_chunk_test.cpp
               ${CMAKE_CURRENT_SOURCE_DIR}/../src/transport_ws.cpp)
target_compile_definitions(ws_mask_chunk_test PRIVATE LIBTRACER_COUNT_MASK_COPY=note_mask_copy)
target_include_directories(ws_mask_chunk_test PRIVATE ${LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS})
target_link_libraries(ws_mask_chunk_test PRIVATE libtracer_ws)
target_link_options(ws_mask_chunk_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg")
libtracer_test_warnings(ws_mask_chunk_test)
add_test(NAME ws_mask_chunk COMMAND ws_mask_chunk_test)
libtracer_skips_own_thread_links(ws_mask_chunk)

# #2296 — the dialer's opening request: the configured server name and path reach the server's
# admission hook, the defaults are unchanged, and a value that would break the request is refused.
add_executable(ws_dial_request_test ws_dial_request_test.cpp)
target_link_libraries(ws_dial_request_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_dial_request_test)
add_test(NAME ws_dial_request COMMAND ws_dial_request_test)
libtracer_skips_own_thread_links(ws_dial_request)

# #2781 — a server session's first frame (the 101) that the socket cuts short is finished
# on writability: the link-time wrap of send(2) lets the server's first write move one
# byte, and the raw client still reads the whole 101 rather than waiting for a next send.
add_executable(ws_first_frame_short_test ws_first_frame_short_test.cpp)
target_link_libraries(ws_first_frame_short_test PRIVATE libtracer_ws)
target_link_options(ws_first_frame_short_test PRIVATE "-Wl,--wrap=send")
libtracer_test_warnings(ws_first_frame_short_test)
add_test(NAME ws_first_frame_short COMMAND ws_first_frame_short_test)

# #54 (interop) — standalone ws_server_transport_t harness driven by the TypeScript
# transport-ws interop test (a real TS TransportWs client over a live socket).
# Deliberately NOT an add_test(): it is a helper binary the TS test spawns (see
# typescript/packages/transport-ws/test/interop.test.mjs and the
# ws-interop CI job), so it must not run as part of the C++ ctest suite.
add_executable(ws_more_follows_test ws_more_follows_test.cpp)
target_link_libraries(ws_more_follows_test PRIVATE libtracer_ws)
target_link_options(ws_more_follows_test PRIVATE "-Wl,--wrap=send" "-Wl,--wrap=sendmsg")
libtracer_test_warnings(ws_more_follows_test)
add_test(NAME ws_more_follows COMMAND ws_more_follows_test)

add_executable(ws_interop_server ws_interop_server.cpp)
target_link_libraries(ws_interop_server PRIVATE libtracer_ws)
libtracer_test_warnings(ws_interop_server)

# #60 (hardening) — ws frame-decoder differential-fuzz harness. Reads one hex
# frame per stdin line and prints a canonical decode result (OK/NEED_MORE/ERR),
# byte-identical to the TS twin (transport-ws/fuzz/decode_harness.mjs), so
# conformance/ws_diff_fuzz.py can diff the two decoders. Like
# ws_interop_server it is a helper binary the driver spawns, NOT an add_test().
add_executable(ws_fuzz_harness ws_fuzz_harness.cpp)
target_link_libraries(ws_fuzz_harness PRIVATE libtracer_ws)
libtracer_test_warnings(ws_fuzz_harness)

# #3170 — the server's retained send gathers the head and the value's links once: byte-exact,
# and no block drawn while they fit the stack table.
add_executable(ws_retained_send_test ws_retained_send_test.cpp)
target_link_libraries(ws_retained_send_test PRIVATE libtracer_ws)
libtracer_test_warnings(ws_retained_send_test)
add_test(NAME ws_retained_send COMMAND ws_retained_send_test)

libtracer_link_module_tests(ws)
