#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Footprint reporter for the ESP-IDF full-node build (esp-idf.yml, full-node job).

Reads the per-archive and whole-image size JSON emitted by esp-idf-size for the
`full_node` example, extracts the libtracer component's contribution (flash =
text+rodata, static RAM = data+bss+iram), writes a markdown table to the GitHub
Actions step summary and dumps a machine-readable JSON artifact.

The footprint is TRACKED, not GATED. No ceiling is set in CI by maintainer
ruling: the library must stay free to serve the thinnest possible client, and
what has to fit is the product image on its own target — a number CI cannot
know. Regressions are caught by reading the tracked numbers, not by a
threshold. `--max-flash-bytes` / `--max-static-ram-bytes` are therefore both
optional and both default to "tracked, no ceiling"; a downstream consumer with
a real budget can pass one to turn this into a gate for its own build.

Accepts BOTH esp-idf-size output generations, so the workflow can fall back:
  * NG (esp-idf-size >= 2.0, IDF v6.0):  `--format json2 [--archives]`
  * legacy (IDF v5.x):                   `--format json [--archives]`

A parse failure ALWAYS prints `::error::` and exits 1 — a silently broken
reporter must not masquerade as a green report.

**Per-transport rows (#2401) are the exception, and they ARE pinned.** With
`--files-json` (the `esp-idf-size --files` output of the same map), each transport's
object files are summed as they sit in the linked image, after `--gc-sections`, and
compared on esp32c6 against the pins in TRANSPORT_ROWS. Growth past a pin is
`::error::` and exit 1, so a transport cannot get fatter unseen; the component total
above stays tracked. A pin holds only for the compiler it was measured with
(PINNED_TOOLCHAIN, passed in as `--toolchain`). On esp32c6 another compiler fails every
pinned row: esp-idf.yml builds these jobs in an image pinned by digest, so a mismatch means
the image moved or a pin went stale, and a compiler upgrade arrives as a deliberate image
bump that re-pins every row (#2830). Another target reports the rows without comparing
them (#1138). A transport the `full_node` image compiles but never links, or never
compiles, says so instead of reading 0 B. Those (CAN, WebSocket) are pinned on a second,
footprint-only image instead (`--image transport_footprint`, #2678), which links them;
there the rows full_node pins are reported only. A pinned row that reads 0 B fails: it is
no longer linked.

Exit 0 = report published (and within any ceiling that was passed), 1 = broken
input, over a ceiling the caller opted into, a transport row over its pin, or an esp32c6
build by a compiler other than PINNED_TOOLCHAIN. Stdlib only.
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import sys
from typing import Any


# Per-transport rows (#2401): (row, object stems in libtracer.a, esp32c6 pin in flash bytes,
# or the reason the full_node image carries no such row). Pins are the linked flash of those
# objects in full_node @ esp32c6, measured in the image esp-idf.yml's full-node job pins by
# digest (espressif/idf release-v6.0, #2830), whose compiler is PINNED_TOOLCHAIN. A row's
# bytes are what its own objects keep after --gc-sections; code they share with the rest of
# the library (rope, frame, the graph) is counted once, in the object that defines it.
PINNED_TARGET = "esp32c6"
PINNED_TOOLCHAIN = "riscv32-esp-elf-g++ (crosstool-NG esp-15.3.0_20261030) 15.3.0"
TRANSPORT_ROWS = (
    # 2,710 -> 2,608 B (#2147): the receive thread body becomes one readiness callback.
    # 2,608 -> 2,468 B (#2830): image-only re-pin on the pinned digest. The image moves no
    # byte here; the 140 B were slack the report-only rows left behind (2,468 on 15.2.0 too).
    # 2,468 -> 2,464 B (#2827): the shut flag sits in the wait registration's tail padding.
    # 2,464 -> 2,450 B (#2813): the endpoint's attach is out of line.
    # 2,450 -> 2,454 B (+4): #2774 per-session READ budget, built off:
    # the off build's cost is accepted. Main's pin plus the measured delta.
    # 2,454 -> 2,472 B (+18): #2911, a reply goes to the session that asked
    # and a send to one session checks its tenancy inside the egress (item 108).
    # 2,472 -> 2,476 B (+4): #2923, a subscription push to a peer-named session checks
    # that session's tenancy (item 108).
    # 2,476 -> 2,480 B (+4): #2910, the session-departure vtable slot (default no-op).
    # 2,480 -> 2,488 B (+8): #3070, the virtuals a link inherits from transport_t:
    # link_epoch, send_on and peer_route (defaults: no epoch, no session).
    # 2,488 -> 2,476 B (-12): #3127, the datagram goes out through the socket write the
    # endpoint row counts (socket_send_lwip), not a sendto/sendmsg pair of its own.
    # 2,476 -> 2,360 B (-116, #2152, ruled): measured on full_node. Static RAM unchanged.
    # 2,360 -> 2,356 B (-4, #2148): posix_endpoint_t holds no fallback pointer on a chip, so the
    # members after it sit 4 B nearer and a few loads encode shorter. Static RAM unchanged.
    # 2,356 -> 2,358 B (+2, #2596): the built-in factory refuses a node with no wait module
    # (TYPE_MISMATCH) before it opens a socket, a test compiled in where kLinkThreads is false,
    # as on every chip: code only, no data.
    ("datagram (UDP)", ("transport_udp", "builtin_transport_udp"), 2358, None),
    # 9,216 -> 9,446 B (#2147): a frame read resumes across readiness turns, so frame ingress is
    # out of line and the connection and listener each gain a callback.
    # 9,446 -> 9,422 B (#2830): image-only re-pin; no byte from the image, 24 B of old slack.
    # 9,422 -> 9,418 B (#2827): the shut flag sits in the wait registration's tail padding.
    # 9,418 -> 9,178 B (#2813): shut_down never waits, and the endpoint's attach is out of line.
    # 9,178 -> 9,194 B (+16): #2774 per-session READ budget, built off:
    # the off build's cost is accepted. Main's pin plus the measured delta.
    # 9,194 -> 9,124 B (-70, #2899): the egress stall verdict is deleted (no strike count,
    # no strike cap, no condemn on a stall).
    # 9,124 -> 9,208 B (+84): #2911, a reply goes to the session that asked
    # and a send to one session checks its tenancy inside the egress (item 108).
    # 9,208 -> 9,326 B (+118): #2923, a subscription push to a peer-named session checks
    # that session's tenancy (item 108).
    # 9,326 -> 9,390 B (+64): #2910, a flat TCP listener reports each session's departure
    # through the facet's departure slot (the override and its vtable slots).
    # 9,390 -> 9,430 B (+40): #2835, a one-peer listener reports its link up at every accept
    # (accept_one returns whether it came up). Static RAM unchanged.
    # 9,430 -> 9,882 B (+452): #3070, a stream link answers its link epoch and a send,
    # reply or delivery carries the epoch it is for (send_on, the retained send_to).
    # Component static RAM +4 B.
    # 9,882 -> 10,054 B (+172): #2857, the dial connects without holding its caller: the
    # connection turn finishes a connect in flight, and the sweep reports an abandoned one.
    # 10,054 -> 10,072 B (+18): #2857 review fixes, measured on the landing build: liveness
    # reads the fd on both sides of the dial state. Accepted by the maintainer.
    # 10,072 -> 7,994 B (-2,078, #2152, ruled): The TCP server's read answers how it
    # ended and its sessions keep no traffic counters. Static RAM unchanged.
    # 7,994 -> 8,186 B (+192, #2152, ruled): a write that finds the socket dead shuts it and
    # stops the drain, in the egress the TCP links instantiate. Static RAM unchanged.
    # 8,186 -> 8,112 B (-74, #2152): the stream read's errno test is the shared classifier,
    # which compiles into the socket endpoint (see that row). Static RAM unchanged.
    # 8,112 -> 8,154 B (+42, #3196): frame ingress offers recvmsg only the entries that hold
    # room, since lwIP refuses an empty one; in both TCP ingress instances. Static RAM
    # unchanged.
    # 8,154 -> 8,316 B (+162, #2152 with #2857): no new code. stream_endpoint_t's inline
    # constructor (162 B) is now linked from the TCP object: the WebSocket client, which
    # opens its own peer since #2857, has it folded into its own constructor and emits no
    # copy, so the TCP object's copy is the one kept. The WebSocket object shrank with it.
    # 8,316 -> 8,266 B (-50, #3208): the TCP server's session is made through the server's
    # session kind, and its make_session override and owning-pointer table code are gone.
    # Static RAM unchanged.
    # 8,266 -> 8,270 B (+4, #3207): the slot_server_t members after the new counter sit 4 B
    # further on, and the TCP server's code reaching them encodes a longer offset. Static RAM
    # unchanged.
    # 8,270 -> 8,322 B (+52, #3210): the TCP server reads a session through the shared
    # read_pass loop (busy gate, two reads per pass), instantiated in this object. Static RAM
    # unchanged.
    # 8,322 -> 7,862 B (-460, #2816): frame ingress has no read-ahead, so the read's feed of the
    # read-ahead scratch is gone from TCP's instantiations. Static RAM unchanged.
    # 7,862 -> 7,856 B (-6, #2148): posix_endpoint_t holds no fallback pointer on a chip, so
    # the members after it sit 4 B nearer and a few loads encode shorter. Static RAM unchanged.
    # 7,856 -> 7,832 B (-24, #3225): no TCP source changes; the object compiles 24 B shorter
    # beside the shared stream write that reads the hold-for-more hint. Static RAM unchanged.
    # 7,832 -> 7,836 B (+4, #2596): the built-in factory refuses a node with no wait module
    # (TYPE_MISMATCH) before it opens a socket, a test compiled in where kLinkThreads is false,
    # as on every chip: code only, no data.
    # 7,836 -> 7,894 B (+58, #2951): a shut link delivers nothing more. The client's and the
    # server's frame hand-up each check the shut mark first and count a frame framed after the
    # shut-down as dropped_rx (frame_ingress_t::read +32 B, tcp_server_transport_t::on_readable
    # +26 B). Code only; static RAM unchanged.
    ("stream (TCP)", ("transport_tcp", "builtin_transport_tcp"), 7894, None),
    # 8,896 -> 9,080 B (#2147): the poll loops give way to turn functions, the write-interest
    # arm and disarm, and the thread-per-link fallback's block.
    # 9,080 -> 9,262 B: #2751 teardown fix; follow-up #2801 buys back
    # ~110 B. Ruled at 9,264; pinned at the 9,262 measured on the rebased batch.
    # 9,262 -> 9,184 B (#2801): one shut-down walk of the sessions, the flat "any session
    # open" read folded into the teardown's own lock, one shut_down override for both servers.
    # 9,184 -> 9,296 B: #2812: the one-peer liveness check owes RX
    # too (a dialer closes a server frozen mid-frame); two atomic flag calls in sweep_one.
    # 9,296 B held by the image-only re-pin (#2830): equal on GCC 15.2.0 and 15.3.0.
    # 9,296 -> 9,292 B (#2827): the shut flag sits in the wait registration's tail padding.
    # 9,292 -> 9,282 B (#2813): shut_down never waits; its join-or-defer branch is deleted, and
    # attach (now out of line) keeps a shut link off the wait.
    # 9,282 -> 9,290 B (+8): #2774 per-session READ budget, built off:
    # the off build's cost is accepted. Main's pin plus the measured delta.
    # 9,290 -> 9,184 B (-106, #2899): the egress stall verdict is deleted.
    # 9,184 -> 9,318 B (+134): #2911, a reply goes to the session that asked
    # and a send to one session checks its tenancy inside the egress (item 108).
    # 9,318 -> 9,322 B (+4): #2923, a subscription push to a peer-named session checks
    # that session's tenancy (item 108).
    # 9,322 -> 9,324 B (+2): #2910, teardown announces every open session's departure.
    # 9,324 -> 9,402 B (+78): #2970, a broadcast counts the sessions it skips, and a
    # session the application closed is no longer listed.
    # 9,402 -> 9,510 B (+108): #2997, the stream listeners publish each session's READ
    # refusals (enumerate_peer_stats; enumerate_peers is the same walk).
    # 9,510 -> 9,562 B (+52): #2888, a flush with nothing waiting returns before its claim
    # (inlined at the endpoint's two writability flushes).
    # 9,562 -> 9,682 B (+120): #2835, a flat server reports its link up with its first open
    # session (decided under peers_m_ at the open) and answers link_up() from its open
    # sessions. Static RAM unchanged.
    # 9,682 -> 9,726 B (+44): #2147, the endpoint orders a link's first attach against a
    # shut-down (seq_cst on the module pointer, a refused attach returns before any disarm),
    # and a session opens only on a link not marked shut, read under peers_m_.
    # 9,726 -> 9,888 B (+162): #3070, the servers' shared retained send (send_delivery) and
    # its session generation.
    # 9,888 -> 9,962 B (+74): #3092 (stack value promoted once), the stream endpoint's queued
    # frame keeps a stack-delivered value through egress_frame_t::make, whose inlined keep
    # shares the block the first keep promoted (one compare-and-swap). Static RAM unchanged.
    # 9,962 -> 9,968 B (+6): #3127, the row now counts socket_send_lwip, the chip's socket
    # write UDP shares too: its send/sendto/sendmsg choice is one out-of-line call, and the
    # malformed-call re-attempt is gone. Component flash -6 B, static RAM unchanged.
    # 9,968 -> 10,440 B (+472): #2857, the endpoint starts a nonblocking connect and finishes
    # it on the wait; the egress holds sends while it is in flight and sheds them once the
    # sweep abandons it. Component flash +1,218 B, static RAM unchanged.
    # 10,440 -> 10,446 B (+6): #2857 review fixes, measured on the landing build: a teardown
    # resets the fd before the dial state. Accepted by the maintainer.
    # 10,446 -> 11,394 B (+948, #2152, ruled): The shared stream server gains the
    # pending session (sweep, open_session), the close that waits for its last word, the
    # idle-egress read and the per-session stats walk. Static RAM unchanged.
    # 11,394 -> 11,376 B (-18, #2152): the session counters are found without a virtual.
    # 11,376 -> 11,764 B (+388, #2152, ruled): paused reads leave the wait, a dead socket ends
    # the session, and a close waits out another thread's write. Static RAM unchanged.
    # 11,764 -> 11,930 B (+166, #2152, ruled with the row above): a sender lifts the read
    # pause and shuts a closed session inside the writer role. Static RAM unchanged.
    # 11,930 -> 11,900 B (-30, #2152): with_role claims once and never loops.
    # 11,900 -> 11,962 B (+62, #2152, ruled): the shared errno classifier for stream reads
    # compiles into this object instead of the TCP object; TCP plus this row is -12 B net.
    # Static RAM unchanged.
    # 11,962 -> 11,996 B (+34, #2152, ruled): the lwIP wait module's run_once, one pass with
    # the caller's timeout, and run() as its loop. Static RAM unchanged.
    # 11,996 -> 12,000 B (+4, #2152, ruled): a slot that does not open at accept starts
    # pending, so the auth window covers its opening request. Static RAM unchanged.
    # 12,000 -> 11,788 B (-212, #3194): no code removed; code moves between objects.
    # full_node links the HTTP responder, whose object now holds the kept copy of the
    # libstdc++ template std::__detail::__to_chars_10<unsigned> (212 B) this object held;
    # the WebSocket row counts that object. Static RAM unchanged. The kept copy follows
    # link order, so a change there can move these 212 B back and trip this pin with no
    # code added.
    # 11,788 -> 11,792 B (+4, #3224): socket_send reads the hold-for-more hint (MSG_MORE)
    # from msg_flags, for the HTTP responder's pulled bodies. Static RAM unchanged.
    # 11,792 -> 11,650 B (-142, #3208): the slot table holds plain pointers and no session keeps
    # a name, so the per-slot name copies and the name-compare walks of peer_route and
    # close_peer give way to one handle lookup. Static RAM unchanged.
    # 11,650 -> 11,718 B (+68, #3199): the stream servers' sweep judges a pending session by
    # the request window while it owes its opening request and by the auth window after it,
    # each session's window chosen in the loop, and a first frame the io source cannot supply
    # is counted in dropped_tx before the session closes. Static RAM unchanged.
    # 11,718 -> 11,736 B (+18, #3207): a connection closed at accept because no slot was free
    # is counted in peers_refused, and the slot_server_t members after the new counter sit 4 B
    # further on, which a few loads encode longer. Static RAM unchanged.
    # 11,736 -> 11,746 B (+10, #3270): the flush's disarm keeps write interest while the egress
    # is busy (writer role held, frame held or waiting in a lane), so it reads the egress's busy
    # state where it read the held frame alone. Static RAM unchanged.
    # 11,746 -> 11,442 B (-304, #2148): a chip runs no link thread (kLinkThreads), so the
    # thread-per-link fallback (its private module, its static_thread_t start and join, and the
    # fallback pointer) is gone from posix_endpoint. Static RAM unchanged.
    # 11,442 -> 11,455 B (+13, #3225): each stream write reads the producer's thread-local
    # hold-for-more hint (more_follows_t) into the call's MSG_MORE flag. Static RAM unchanged;
    # the thread-local segment grows by 4 B per task (.flash.tbss 0x34 -> 0x38).
    # 11,455 -> 11,479 B (+24, #3353): the direct write takes the send's frame builder (by-value,
    # dead with the policy off), which slot_server_t::send_one and egress_t::send pass on;
    # passing it by const reference or pointer instead spilled it to the stack (+32 B here and
    # +32 B on the WebSocket client's rx stack rows). Static RAM unchanged.
    # 11,479 -> 11,743 B (+264, #3396): the livelock fix. A flush that finds the writer role held
    # leaves write interest to the holder (egress_t::waiter_arms, 166 B out of line), and the
    # liveness check's condemn_held takes the link's arm. Host perf flat, stack flat; static
    # RAM unchanged.
    ("socket endpoint (shared by UDP and TCP)", ("posix_endpoint", "socket_send_lwip"), 11743,
     None),
    ("CAN (transport_can + TWAI link)", ("transport_can", "twai_link", "socketcan_link_stub"),
     None, "compiled, not linked: full_node creates no CAN connection, so --gc-sections drops it"),
    ("WebSocket (server + client link)",
     ("transport_ws", "builtin_transport_ws_listen", "builtin_transport_ws_dial", "http_responder"),
     None, "pinned on the transport_footprint image"),
    ("Noise link", (), None,
     "not built: header-only, and full_node leaves LIBTRACER_NOISE_CRYPTO_PSA off"),
)

# Rows pinned on the footprint-only image (#2678): cpp/platform/esp-idf/examples/
# transport_footprint links the two transports full_node drops, so their rows are pinned
# there, measured the same way (esp32c6, the same pinned digest, PINNED_TOOLCHAIN). The
# rows full_node pins stay pinned on full_node only; here they are reported.
FOOTPRINT_IMAGE = "transport_footprint"
FOOTPRINT_PINS = {
    # 14,248 B at this PR's first base; +20 B from #2704 (CAN egress sends through the native
    # gather path), which landed first. Measured on the serial run at 119d76e6.
    # 14,268 -> 14,290 B: #2751 teardown fix; follow-up #2801 buys
    # back ~110 B.
    # 14,290 B held by the image-only re-pin (#2830): equal on GCC 15.2.0 and 15.3.0.
    # 14,290 -> 14,306 B (+16): #2774 per-session READ budget, built off:
    # the off build's cost is accepted. Main's pin plus the measured delta.
    # 14,306 -> 14,376 B (+70): #2737 (subscription RAM cut). No new code: the
    # 70 B is the out-of-line copy of the inline `mem::string_t::assign`. On base the linker
    # kept graph.cpp's copy of that COMDAT; #2737 moves the cold half's caller off `string_t`,
    # so graph.cpp no longer emits one and the kept copy is transport_can.cpp's. The library
    # total falls 183,607 -> 183,201 B on transport_footprint (181,388 -> 180,974 B on
    # full_node).
    # 14,376 -> 14,434 B (+58): #2911, a reply goes to the session that asked
    # and a send to one session checks its tenancy inside the egress (item 108).
    # 14,434 -> 14,510 B (+76): #2923, a subscription push to a peer-named session checks
    # that session's tenancy (item 108).
    # 14,510 -> 14,524 B (+14): #2910, the session-departure vtable slot. RAM unchanged.
    # 14,524 -> 14,628 B (+104): #3070, the virtuals a link inherits from transport_t:
    # link_epoch, send_on and peer_route (defaults: no epoch, no session).
    # 14,628 -> 13,464 B (-1,164, #2152, ruled): measured on this image.
    "CAN (transport_can + TWAI link)": 13464,
    # 33,387 -> 33,513 B: #2751 teardown fix; follow-up #2801 buys
    # back ~110 B.
    # 33,513 -> 33,511 B (#2830): image-only re-pin. GCC 15.3.0 adds 2 B (33,509 on 15.2.0),
    # under the 4 B of slack the report-only row left behind.
    # 33,511 -> 33,463 B (#2813): the client link's shut_down never waits and shuts the
    # connection down; drop() is the one release of a connection.
    # 33,463 -> 33,465 B (+2): #2774 per-session READ budget, built off:
    # the off build's cost is accepted. Main's pin plus the measured delta.
    # 33,465 -> 33,567 B (+102): #2788: the WS client link's kind_stats()
    # and the dropped_tx_cause literal; every other row and the RAM stay at main.
    # 33,567 -> 33,509 B (-58, #2871): the framing's unfragmented message goes through the
    # assembler, one message path instead of two, and the framing's frames merge into the
    # ingress's. Every other row and the RAM stay at main.
    # 33,509 -> 33,423 B (-86, #2899): the egress stall verdict is deleted. Every other row
    # and the RAM stay at main.
    # 33,423 -> 33,465 B (+42, #2891, ruled): each WS frame goes out as one sendmsg and the
    # httpd ingress drain is charged per session with a link-wide ceiling. The image also
    # links lwip_sendmsg (+502 B, outside this row), accepted. Every other row stays at main.
    # 33,465 -> 33,641 B (+176): #2911, a reply goes to the session that asked
    # and a send to one session checks its tenancy inside the egress (item 108).
    # 33,641 -> 33,653 B (+12): #2923, a subscription push to a peer-named session checks
    # that session's tenancy (item 108).
    # 33,653 -> 33,463 B (-190, #2908): the httpd link's stall strikes and the per-peer walk on
    # each refused large draw are deleted; a per-peer cap of one large block replaces them.
    # Every other row and the RAM stay at main.
    # 33,463 -> 33,471 B (+8, #2916): an in-call reply is charged the more of one segment and
    # its bytes, with no round-up. Every other row and the RAM stay at main.
    # 33,471 -> 33,621 B (+150, #2921): a reply that times out is a drop, never a strike; a
    # stalled session's replies are written without waiting (the part-taken finish in send_now
    # and the three-way send outcome), and a frozen stalled session closes with nothing held.
    # Every other row, the RAM and every httpd_ws_link frame's stack stay at main.
    # 33,621 -> 33,661 B (+40, #2942): an in-call reply past its session's per-drain bound goes
    # through that session's own queue instead of parking the drain; a core with no idle hook
    # has no drain and charges no reply. Every other row, the RAM and every httpd_ws_link
    # frame's stack stay at main.
    # 33,661 -> 33,685 B (+24, #2943): a flush submit ESP-IDF refuses is counted
    # (stats_t::work_post_refused). The RAM, sizeof(httpd_ws_link_t) and every httpd_ws_link
    # frame's stack stay at main.
    # 33,685 -> 33,891 B (+206, #2944): IDF's PONG and CLOSE echoes are bracketed in the send
    # override, so a torn echo closes the session and a stalled session's echo does not wait.
    # The RAM and sizeof(session_t) stay at main; send_guarded's frame grows 32 -> 64 B, on
    # IDF's echo path only (maintainer-approved, #2944).
    # 33,891 -> 33,903 B (+12, #2954): a refused auth-sweep submit is counted in
    # stats_t::work_post_refused. The RAM and every httpd_ws_link frame's stack stay at main.
    # 33,903 -> 34,011 B (+108, #2958): the drain has one budget for the whole link, and the
    # application's sweep and flush_held end a parked drain (release_drain). The RAM,
    # sizeof(session_t) (456 B) and sizeof(httpd_ws_link_t) (1,136 B) stay at main; pace_rx's
    # frame grows 32 -> 48 B and flush_held's 0 -> 16 B.
    # 34,011 -> 34,043 B (+32): #2910, a flat httpd link reports each session's departure
    # through the facet's departure slot; the new vtable slot on both links. RAM unchanged.
    # 34,043 -> 34,213 B (+170, #2971): an in-call reply queues behind an earlier in-call reply
    # still queued for its session (a walk of the wire frame and the waiting frames under the
    # session's lock), and the queued reply carries a tag in its lane's free policy bits. No
    # member added; the RAM and every httpd_ws_link frame's stack stay at main.
    # 34,213 -> 34,243 B (+30, #2971 review): the walk runs only while a per-session flag says
    # an in-call reply may still be queued (session_t::reply_queued, in existing padding:
    # sizeof(session_t) stays 456 B). The RAM and every httpd_ws_link frame's stack stay at main.
    # 34,243 -> 34,263 B (+20, #2979): sweep() also posts the flush when a frame is held, so
    # the sweep cadence bounds a refused frame's wait on a quiet link. RAM and every
    # httpd_ws_link frame's stack (sweep 144 B, flush_held 16 B) stay at main.
    # 34,263 -> 34,299 B (+36, #2888): the ESP client's per-turn flush returns before its
    # claim when nothing waits. Static RAM unchanged.
    # 34,299 -> 34,419 B (+120): #2835, the ESP client reports its link up at every reconnect,
    # and a flat httpd link reports it up at its first claimed session and answers link_up()
    # from its open-session count. Static RAM unchanged.
    # 34,419 -> 34,541 B (+122, #3067): a session not yet admitted assembles at most a bounded
    # message; receive drops are counted by cause. Static RAM unchanged (component 50,244 B).
    # 34,541 -> 34,785 B (+244): #3070, a flat httpd link answers its link epoch and its
    # pushes carry it (send_on, the retained send_to). Component static RAM +4 B (50,248 B).
    # 34,785 -> 34,949 B (+164, #3091): a push on the httpd task is flushed in the call, the
    # refused upgrade's close moves to the post-handshake callback, and in-call replies past
    # their session's bound go out as their handler returns. Static RAM unchanged (component
    # 50,248 B).
    # 34,949 -> 35,045 B (+96, #3092): the httpd link's keep of a stack-delivered value
    # (`value_ref_t::keep`, inlined in make_block) shares the block the first keep promoted,
    # through one compare-and-swap. Static RAM unchanged (component 50,248 B).
    # 35,045 -> 35,103 B (+58, #3109): a dial publishes connected only under write_m_ and while
    # stop_ is clear; a late dial drops its pipelined bytes. Static RAM unchanged (component
    # 50,248 B).
    # 35,103 -> 21,625 B (-13,478, #2152, ruled): Core's WebSocket server replaces the
    # httpd link; the row is the core server plus the client link.
    # 21,625 -> 21,611 B (-14, #2152): the session counters are found without a virtual.
    # 21,611 -> 22,083 B (+472, #2152, ruled): the same three review fixes, and the server
    # names each session's counters on the send path. Static RAM unchanged.
    # 22,083 -> 22,081 B (-2, #2152): the handshake read's errno test is the shared classifier.
    # 22,081 -> 22,223 B (+142, #2152, ruled): the busy refusal's close carries a reason, cut
    # at a whole UTF-8 character, from the admission seam's refusal_close_reason. Static RAM
    # unchanged.
    # 22,223 -> 22,245 B (+22, #3196): the WebSocket server's frame ingress offers recvmsg
    # only the entries that hold room, since lwIP refuses an empty one. Static RAM unchanged.
    # 22,245 -> 22,267 B (+22, #2152, ruled): the raw-HTTP hand-off empties its slot under the
    # peer lock. Static RAM unchanged.
    # 22,267 -> 22,183 B (-84, #3194): the row now counts http_responder, which compiles only
    # with the WebSocket sources; this image links no responder, so the row is unchanged by
    # it. The 84 B are slack this image already showed on main (22,183 B measured there).
    # Static RAM unchanged.
    # 22,183 -> 22,297 B (+114, #3224): ws::header_value answers std::optional, so the
    # handshake's three lookups and the server's key lookup unwrap it (+130); the client's
    # Connection token loop is the shared ws::has_token (-16). Static RAM unchanged.
    # 22,297 -> 22,193 B (-104, #3208): the WebSocket server's make_session override goes and its
    # sessions keep no name. Static RAM unchanged.
    # 22,193 -> 22,555 B (+362, #3199): the server's busy answer past max_sockets
    # (answered_busy: the age count over the slots, the read of what the client sent past its
    # request, the response through the session's egress, about 200 B), the constructor
    # storing max_sockets and the busy response and binding the admit-all hook when none is
    # set (about 50 B, plus its 8 B thunk), read_handshake's call into it, the
    # request_expired and busy_refused counters with the close choosing between
    # request_expired and auth_expired, and a closing pending session's messages counted in
    # dropped_rx instead of reaching the auth hook (about 100 B). Static RAM unchanged.
    # 22,555 -> 20,905 B (-1,650, #2816): core's WebSocket client replaces the IDF client link
    # (esp_ws_client_link 9,022 B out; the client half of transport_ws and its ws_dial glue in,
    # with frame ingress's read-ahead deleted). The image also drops tcp_transport, esp-tls and
    # mbedTLS. Static RAM unchanged (component 50,148 B).
    # 20,905 -> 20,891 B (-14, #2148): posix_endpoint_t holds no fallback pointer on a chip, so
    # the WebSocket links' members sit 4 B nearer and a few loads encode shorter. Static RAM
    # of the row unchanged (the component's +58 B is the lwIP wait adapter's per-socket table).
    # 20,891 -> 20,931 B (+40, #3225): the server's accept and the client's dial set
    # TCP_NODELAY on the socket (one setsockopt each). Static RAM unchanged.
    # 20,931 -> 20,955 B (+24, #3353): the direct write takes the send's frame builder (by-value,
    # dead with the policy off), in the WebSocket links' sends and replies; by const reference
    # or pointer it spilled to the stack instead. Static RAM unchanged.
    # 20,955 -> 20,975 B (+20, #3396): the livelock fix; the server's flush and settle hand
    # write interest to the writer role's holder. Host perf flat, stack flat; static RAM
    # unchanged.
    # 20,975 -> 21,031 B (+56, #2951): a shut link delivers nothing more. The client's frame
    # advance and the server's hand_up each check the shut mark first and count a message framed
    # after the shut-down as dropped_rx (+32 B and +24 B). Code only; static RAM unchanged.
    # 21,031 -> 21,035 B (+4, #3093): the WebSocket client always wires its base egress store
    # to `memory.io_or_default()`, and its null-`io` branch is deleted, so the masked copy and
    # the gather temporary share the link I/O source. Static RAM of the row unchanged.
    # 21,035 -> 21,039 B (+4, #3359): the server's constructor sets the base's egress store to
    # its memory.io (one store), so a send's gather draws from the link's own io. Measured by
    # esp-idf run 52628024848. Static RAM unchanged.
    # 21,039 -> 21,203 B (+164, #3501, ruled): the admission hook's answer carries a subject,
    # checked and bound into the slot's handshake buffer before the 101. Measured by esp-idf
    # run 52772768721.
    "WebSocket (server + client link)": 21203,
}


def row_pin(image: str, row: str, pin: int | None, why: str | None) -> tuple[int | None, str | None]:
    """Return the (pin, reason for no pin) of @p row in @p image's build."""
    if image != FOOTPRINT_IMAGE:
        return pin, why
    if row in FOOTPRINT_PINS:
        return FOOTPRINT_PINS[row], None
    return None, ("pinned on full_node, not on this image" if pin is not None
                  else "pinned on neither image")


def transport_rows(files: dict[str, Any]) -> dict[str, int]:
    """Return {row: linked flash bytes} summed over each row's objects in `--files` output.

    Keys look like `esp-idf/libtracer/libtracer.a:transport_udp.cpp.obj`; an object absent
    from the image (dropped by --gc-sections, or never compiled) adds nothing.
    """
    flash_by_stem: dict[str, int] = {}
    for name, info in files.items():
        m = re.search(r"libtracer\.a:([A-Za-z0-9_]+)\.cpp\.obj$", name)
        if m:
            flash_by_stem[m.group(1)] = component_sizes(info)[0]
    if not flash_by_stem:
        raise KeyError("no libtracer.a object in the --files output")
    return {row: sum(flash_by_stem.get(st, 0) for st in stems)
            for row, stems, _pin, _why in TRANSPORT_ROWS}


def _fmt(n: int | None) -> str:
    """Human-friendly byte count for the markdown table."""
    if n is None:
        return "n/a"
    return f"{n:,} B ({n / 1024:.1f} KiB)"


def _load_json(path: str) -> Any:
    with open(path, encoding="utf-8") as f:
        return json.load(f)


# ── component (per-archive) extraction ──────────────────────────────────────


def find_component(archives: dict[str, Any], pattern: str) -> tuple[str, Any]:
    """Locate the component's archive entry by substring/regex on the archive name."""
    rx = re.compile(pattern, re.IGNORECASE)
    matches = {name: info for name, info in archives.items() if rx.search(name)}
    if not matches:
        raise KeyError(f"no archive matching {pattern!r} in {sorted(archives)}")
    if len(matches) > 1:
        raise KeyError(f"archive pattern {pattern!r} is ambiguous: {sorted(matches)}")
    return next(iter(matches.items()))


def component_sizes(info: Any) -> tuple[int, int, dict[str, int]]:
    """Return (flash_bytes, static_ram_bytes, per-memory-type breakdown).

    NG shape:     {"abbrev_name": ..., "size": N, "memory_types":
                   {"Flash Code": {"size": N, "sections": {...}}, "DRAM": ...}}
    legacy shape: {"flash_text": N, "flash_rodata": N, "iram": N, "dram": N,
                   "diram": N, "ram_st_total": N, "flash_total": N, ...}
    """
    if isinstance(info, dict) and "memory_types" in info:  # NG (json2)
        flash = ram = 0
        breakdown: dict[str, int] = {}
        for mt_name, mt_info in info["memory_types"].items():
            size = int(mt_info.get("size", 0))
            if size == 0:
                continue
            breakdown[mt_name] = size
            if "flash" in mt_name.lower():
                flash += size
            else:  # DRAM / IRAM / DIRAM / RTC RAM — static RAM occupancy
                ram += size
        return flash, ram, breakdown
    if isinstance(info, dict) and ("flash_total" in info or "ram_st_total" in info):  # legacy
        flash = int(info.get("flash_total", 0))
        ram = int(info.get("ram_st_total", 0))
        breakdown = {
            k: int(v)
            for k, v in info.items()
            if isinstance(v, (int, float)) and v and k not in ("size", "size_diff")
        }
        return flash, ram, breakdown
    raise ValueError(f"unrecognized archive-entry shape: keys={sorted(info)}")


# ── whole-image totals ───────────────────────────────────────────────────────


def app_totals(summary: Any) -> tuple[int | None, dict[str, int]]:
    """Return (total_image_size, {memory type: used bytes}) from the summary JSON.

    NG shape:     {"version": "1.x", "total_size": N,
                   "layout": [{"name": ..., "total": ..., "used": ...}, ...]}
    legacy shape: {"total_size": N, "used_dram": N, "used_iram": N, ...}
    """
    if not isinstance(summary, dict):
        raise ValueError("summary JSON is not an object")
    total = summary.get("total_size")
    used: dict[str, int] = {}
    if "layout" in summary:  # NG (json2)
        for mem_type in summary["layout"]:
            if int(mem_type.get("used", 0)):
                used[mem_type["name"]] = int(mem_type["used"])
    else:  # legacy
        for key, val in summary.items():
            if key.startswith("used_") and isinstance(val, (int, float)) and val:
                used[key.removeprefix("used_").upper()] = int(val)
    return (int(total) if total is not None else None), used


# ── report + gate ────────────────────────────────────────────────────────────


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--components-json", required=True, help="esp-idf-size --archives JSON")
    ap.add_argument("--summary-json", required=True, help="esp-idf-size summary JSON")
    ap.add_argument("--component-pattern", default=r"libtracer", help="archive-name regex")
    ap.add_argument("--target", default="unknown", help="chip target label (esp32c6, ...)")
    # Both ceilings are OFF by default: the footprint is tracked, not gated (maintainer
    # ruling). A ceiling on libtracer polices the wrong thing — what has to fit is the
    # PRODUCT image on its own target, and an esp32 must stay able to build the thinnest
    # client this library can serve. Every past raise was a feature landing, not a
    # regression. Pass a flag to arm a ceiling for a build that genuinely has one.
    ap.add_argument("--max-flash-bytes", type=int, default=None, help="opt-in ceiling")
    ap.add_argument("--max-static-ram-bytes", type=int, default=None, help="opt-in ceiling")
    ap.add_argument("--out-json", default=None, help="write the numbers as a JSON artifact")
    ap.add_argument("--files-json", default=None,
                    help="esp-idf-size --files JSON of the same map: enables the transport rows")
    ap.add_argument("--image", default="full_node", choices=("full_node", FOOTPRINT_IMAGE),
                    help=f"the example the map came from: full_node or {FOOTPRINT_IMAGE} (#2678)")
    ap.add_argument("--toolchain", default="unknown",
                    help=f"the compiler's --version first line; on {PINNED_TARGET} it must be "
                         "PINNED_TOOLCHAIN, or every pinned row fails")
    args = ap.parse_args()

    try:
        archives = _load_json(args.components_json)
        summary = _load_json(args.summary_json)
        arch_name, arch_info = find_component(archives, args.component_pattern)
        flash, ram, breakdown = component_sizes(arch_info)
        total, used = app_totals(summary)
        rows = transport_rows(_load_json(args.files_json)) if args.files_json else None
    except Exception as exc:  # noqa: BLE001 — tooling breakage must be visible, not a crash
        print(f"::error::footprint reporter could not parse esp-idf-size output: {exc}")
        return 1

    flash_ok = args.max_flash_bytes is None or flash <= args.max_flash_bytes
    ram_ok = args.max_static_ram_bytes is None or ram <= args.max_static_ram_bytes
    gated = args.max_flash_bytes is not None or args.max_static_ram_bytes is not None
    verdict = ("PASS" if (flash_ok and ram_ok) else "FAIL") if gated else "REPORTED"

    lines = [
        f"## libtracer footprint — `{args.image}` @ {args.target}",
        "",
        f"Component archive: `{arch_name}` (from `esp-idf-size --archives`)",
        "",
        "| Scope | Flash (text+rodata) | Static RAM (data+bss+iram) |",
        "| --- | --- | --- |",
        f"| **libtracer component** | {_fmt(flash)} | {_fmt(ram)} |",
        f"| ceiling | "
        f"{'tracked, no ceiling' if args.max_flash_bytes is None else _fmt(args.max_flash_bytes)} | "
        f"{'tracked, no ceiling' if args.max_static_ram_bytes is None else _fmt(args.max_static_ram_bytes)} |",
        f"| whole app image (app + IDF) | {_fmt(total)} (total image) | "
        f"{_fmt(sum(v for k, v in used.items() if 'flash' not in k.lower()))} |",
        "",
        f"**Footprint: {verdict}**"
        + ("" if flash_ok else f" — component flash {_fmt(flash)} > {_fmt(args.max_flash_bytes)}")
        + ("" if ram_ok else f" — component static RAM {_fmt(ram)} > {_fmt(args.max_static_ram_bytes)}"),
        "",
        "<details><summary>libtracer per-memory-type breakdown</summary>",
        "",
        "| Memory type | Bytes |",
        "| --- | --- |",
        *(f"| {k} | {v:,} |" for k, v in sorted(breakdown.items(), key=lambda kv: -kv[1])),
        "",
        "</details>",
        "",
    ]
    # Pins compare on esp32c6 only; another target reports its rows (#1138). On esp32c6 a pin
    # holds for PINNED_TOOLCHAIN only, and the size-gate jobs build in an image pinned by digest
    # that carries it: another compiler there fails each pinned row instead of reporting it,
    # so a moved image cannot leave the pins unread (#2830).
    rows_compared = args.target == PINNED_TARGET
    toolchain_ok = args.toolchain == PINNED_TOOLCHAIN
    rows_over: list[str] = []
    rows_json: list[dict[str, Any]] = []
    if rows is not None:
        lines += [
            "### Per-transport flash rows (linked objects in this image)",
            "",
            f"| Transport | Flash | {PINNED_TARGET} pin | Verdict |",
            "| --- | --- | --- | --- |",
        ]
        for row, _stems, full_node_pin, full_node_why in TRANSPORT_ROWS:
            got = rows[row]
            pin, why = row_pin(args.image, row, full_node_pin, full_node_why)
            if why is not None and args.image == FOOTPRINT_IMAGE:
                # Pinned on full_node: this image only reports it.
                state = f"{_fmt(got)}; {why}" if got else f"not linked; {why}"
                lines.append(f"| {row} | {state} | n/a | not measured here |")
                rows_json.append({"row": row, "linked": got != 0, "flash_bytes": got,
                                  "reason": why})
                continue
            if why is not None:
                # A row with no pin must stay out of the image; if it shows up, it needs one.
                state = why if got == 0 else f"now linked ({_fmt(got)}): pin it"
                lines.append(f"| {row} | {state} | n/a | not measured here |")
                rows_json.append({"row": row, "linked": got != 0, "flash_bytes": got,
                                  "reason": why})
                if got:
                    print(f"::warning::transport row {row!r} is linked now; give it a pin (#2401)")
                continue
            if not rows_compared:
                verdict_row = f"REPORTED (pins hold for {PINNED_TARGET} only)"
            elif not toolchain_ok:
                verdict_row = "FAIL (not the pinned toolchain)"
                rows_over.append(f"{row}: not the pinned toolchain")
            elif got == 0:
                # A pin on a row the image does not link would pass forever on 0 B.
                verdict_row = "FAIL (not linked)"
                rows_over.append(f"{row}: not linked, pin {pin:,} B")
            elif got > pin:
                verdict_row = "FAIL"
                rows_over.append(f"{row}: {got:,} B > pin {pin:,} B")
            else:
                verdict_row = "PASS" if got == pin else f"PASS ({pin - got:,} B under: re-pin down)"
            lines.append(f"| {row} | {_fmt(got)} | {_fmt(pin)} | {verdict_row} |")
            rows_json.append({"row": row, "linked": True, "flash_bytes": got, "pin_bytes": pin,
                              "verdict": verdict_row})
        lines += [f"Toolchain: `{args.toolchain}`; pins measured with `{PINNED_TOOLCHAIN}`.", ""]
    report = "\n".join(lines)
    print(report)
    step_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if step_summary:
        with open(step_summary, "a", encoding="utf-8") as f:
            f.write(report + "\n")

    if args.out_json:
        payload = {
            "target": args.target,
            "component_archive": arch_name,
            "component_flash_bytes": flash,
            "component_static_ram_bytes": ram,
            "component_breakdown": breakdown,
            "app_total_image_bytes": total,
            "app_used_by_memory_type": used,
            # null ⇒ tracked, not gated — the shipped CI configuration for both.
            "thresholds": {
                "max_flash_bytes": args.max_flash_bytes,
                "max_static_ram_bytes": args.max_static_ram_bytes,
            },
            "verdict": verdict,
            "toolchain": args.toolchain,
            "transport_rows": rows_json,
        }
        pathlib.Path(args.out_json).write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")

    if rows_over:
        print(f"::error::libtracer per-transport flash rows failed their {PINNED_TARGET} pins "
              f"(#2401; built with {args.toolchain!r}, pinned with {PINNED_TOOLCHAIN!r}): "
              + "; ".join(rows_over))
        return 1
    if flash_ok and ram_ok:
        return 0
    # Only reachable when the caller opted into a ceiling with an explicit flag.
    print(
        f"::error::libtracer footprint over the ceiling passed for {args.target}: "
        f"flash {_fmt(flash)} "
        f"({'tracked' if args.max_flash_bytes is None else 'max ' + _fmt(args.max_flash_bytes)}), "
        f"static RAM {_fmt(ram)} "
        f"({'tracked' if args.max_static_ram_bytes is None else 'max ' + _fmt(args.max_static_ram_bytes)})"
    )
    return 1


if __name__ == "__main__":
    sys.exit(main())
