# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The tcp link module's own tests (#3254). Each links `libtracer_tcp` (and so links/common, the
# platform and core) and not the library around the modules; libtracer_link_module_tests, at the
# end, labels them `tcp` and builds them with `libtracer_tcp_tests`. The shared test helpers are
# core's, in cpp/core/tests.

# #838 — the host twin of #835: a stream send into a peer that stopped reading is BOUNDED
# (the write mutex is held across it, so an unbounded one froze every sender on the link),
# the shed frame is counted, and a peer that keeps stalling — or half-takes one record — is
# closed with attribution instead of blocked on forever. The helper-level arms run over a
# socketpair whose buffers are full; the last arm drives a real tcp_transport_t against a
# peer that never reads, which HANGS on the pre-fix code.
add_executable(send_stall_test send_stall_test.cpp)
target_link_libraries(send_stall_test PRIVATE libtracer_tcp)
libtracer_test_warnings(send_stall_test)
add_test(NAME send_stall COMMAND send_stall_test)
# 77: a build with no bus module (kBusLinks) has no peer names to resolve.
set_tests_properties(send_stall PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

# #3210 — a TCP server session's own replies are never shed while its reader stalls: reads
# start on an idle egress and complete at most two records each (the WebSocket shape).
add_executable(tcp_reply_backpressure_test tcp_reply_backpressure_test.cpp)
target_link_libraries(tcp_reply_backpressure_test PRIVATE libtracer_tcp)
libtracer_test_warnings(tcp_reply_backpressure_test)
add_test(NAME tcp_reply_backpressure COMMAND tcp_reply_backpressure_test)
set_tests_properties(tcp_reply_backpressure PROPERTIES TIMEOUT 120)

# #3130 — on a real tcp link: a write refused partway through a record fails the
# connection (the peer reads the cut, then EOF, and nothing after it); one refused before
# the record's first byte costs only that record.
add_executable(stream_partial_fault_test stream_partial_fault_test.cpp)
target_link_libraries(stream_partial_fault_test PRIVATE libtracer_tcp)
libtracer_test_warnings(stream_partial_fault_test)
add_test(NAME stream_partial_fault COMMAND stream_partial_fault_test)
libtracer_skips_own_thread_links(stream_partial_fault)
set_tests_properties(stream_partial_fault PROPERTIES TIMEOUT 60)

if(LIBTRACER_NET_PLANE)
    # #2857 — a tcp dial never blocks its caller: the connect completes on the wait, a silent
    # server is ended by the application's liveness check or a teardown, a refusal is a
    # link-down, and a send before the connect is a counted drop. `shutdown` is wrapped so one case
    # refuses it as lwIP does for a connect in flight.
    add_executable(tcp_dial_nonblocking_test tcp_dial_nonblocking_test.cpp)
    target_link_libraries(tcp_dial_nonblocking_test PRIVATE libtracer_tcp)
    target_link_options(tcp_dial_nonblocking_test PRIVATE "-Wl,--wrap=shutdown")
    libtracer_test_warnings(tcp_dial_nonblocking_test)
    add_test(NAME tcp_dial_nonblocking COMMAND tcp_dial_nonblocking_test)
    libtracer_skips_own_thread_links(tcp_dial_nonblocking)
    set_tests_properties(tcp_dial_nonblocking PROPERTIES TIMEOUT 60)

    # #2252 — a SAMPLE shed for want of a block is owed: the vertex's current value is sent once
    # the peer's socket takes bytes again, on every shape of link, and no write waits.
    add_executable(latest_value_owed_test latest_value_owed_test.cpp)
    target_link_libraries(latest_value_owed_test PRIVATE libtracer_tcp)
    libtracer_test_warnings(latest_value_owed_test)
    add_test(NAME latest_value_owed COMMAND latest_value_owed_test)
    set_tests_properties(latest_value_owed PROPERTIES TIMEOUT 120)

    # #1294 — the peer-receiver seam carries an opaque per-peer HANDLE, not a name string:
    # the POD contract (8 B, reserved-zero generation, no null arm), `peer_name` as the one
    # bridge back to the routing plane's name, the minted-handle round trip through delivery,
    # and the generation bump that keeps a recycled slot from inheriting a session identity.
    add_executable(peer_handle_seam_test peer_handle_seam_test.cpp)
    target_link_libraries(peer_handle_seam_test PRIVATE libtracer_tcp)
    libtracer_test_warnings(peer_handle_seam_test)
    add_test(NAME peer_handle_seam COMMAND peer_handle_seam_test)
    libtracer_skips_own_thread_links(peer_handle_seam)

    # #1223 step 2 — an accepted slot_server_t session's identity anchor: a real
    # tcp_server_transport_t, real dialled sockets, and the two hazards the shape had to clear
    # (unaddressable below the mount; :children[] untouched). Real threads ⇒ built under TSan.
    add_executable(session_anchor_test session_anchor_test.cpp)
    target_link_libraries(session_anchor_test PRIVATE libtracer_tcp)
    libtracer_test_warnings(session_anchor_test)
    add_test(NAME session_anchor COMMAND session_anchor_test)
    libtracer_skips_own_thread_links(session_anchor)
    # A reused session slot gets a fresh name, so a forwarded subscription the previous session
    # made is refused and reaped instead of reaching the new occupant. Real sockets on A.
    add_executable(slot_reuse_reaps_forwarded_sub_test slot_reuse_reaps_forwarded_sub_test.cpp)
    target_link_libraries(slot_reuse_reaps_forwarded_sub_test PRIVATE libtracer_tcp)
    libtracer_test_warnings(slot_reuse_reaps_forwarded_sub_test)
    add_test(NAME slot_reuse_reaps_forwarded_sub COMMAND slot_reuse_reaps_forwarded_sub_test)
    libtracer_skips_own_thread_links(slot_reuse_reaps_forwarded_sub)
endif()

libtracer_link_module_tests(tcp)
