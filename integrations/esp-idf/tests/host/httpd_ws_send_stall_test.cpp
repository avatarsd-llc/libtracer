/**
 * @file
 * @brief #835 — the bounded WebSocket send and the AIM of the brokenness detector, on
 *        the host.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Same construction as the #816 teardown suite: the REAL chip translation unit
 * (`integrations/esp-idf/libtracer/httpd_ws_link.cpp`) is compiled against the host fake
 * of `esp_http_server` (fake_httpd.hpp). What this suite adds to the fake's model is the
 * socket write itself — a session's send function, its RAW return value, and httpd's own
 * "any non-negative return is a delivered frame" rule.
 *
 * The three shipped behaviours pinned here, each of which #835 found aimed wrong:
 *   1. a jammed CONTROL QUEUE is evidence about the server, not about the peer whose
 *      frame happened to be enqueued next — it must strike nobody (the misattribution
 *      that closed HEALTHY sessions on silicon while the stalled peer never accrued a
 *      strike);
 *   2. a SEND that fails IS evidence about its destination — a hard socket error tears
 *      that peer's session down at once, and only that peer's (#2921: until then three
 *      consecutive failures did, and a reply that merely times out is now a drop, pinned
 *      in httpd_ws_in_call_reply_test);
 *   3. a frame cut off part-way is not a drop. Half a frame is on the wire, so a hard
 *      error before the rest lands desynchronises the stream and the session closes at
 *      once — the one case where "drop the frame, keep the socket"
 *      (#481) is unsound.
 *
 * #2095 changed what counts as a failure on the PUSH path. A held frame's flush writes
 * without waiting, so a full socket (EAGAIN) or room for only part of a frame is not a
 * failure at all: the frame is held, resumed on the session's next flush, and the peer is
 * never struck for being slow (httpd_ws_peer_tx_test pins that). What condemns here is a
 * HARD socket error, staged with the fake's `FAIL` outcome.
 *
 * #951 widened the third: "half a frame is on the wire" is not only a partial buffer.
 * `esp_http_server` writes one frame as a header call and a payload call, so a payload
 * write that puts NOTHING on the wire truncates a frame the header already announced —
 * indistinguishable, at the caller, from a frame that never started. The precondition the
 * drop response rests on is now measured per frame rather than assumed, and the two are
 * pinned as the pair they are (cases 9 and 10).
 *
 * #2944 applies both rules to the frames IDF writes itself, its PONG and CLOSE echoes (case
 * 12). A stalled session's echo is offered the socket without waiting and is skipped whole,
 * an echo that waits out the bound marks the session stalled, and an echo cut after its
 * header closes the session as any truncated frame does.
 *
 * The fourth was added after the first on-silicon gate, which passed 1-3 and still failed:
 *   4. deciding to close a session is not closing it. The decision must take effect in the
 *      link's OWN state at the instant it is reached — refusing new frames to that fd and
 *      skipping the ones already queued — because everything that would carry the close
 *      itself (`httpd_sess_trigger_close`) rides the one control socket the backlog is
 *      starving, and can be delayed behind that backlog or dropped by lwIP with success
 *      reported. The bench measured the fd failing every 2 s for two minutes after the
 *      close was logged; that is what cases 6 and 7 pin.
 *
 * What this suite deliberately does NOT claim: the starvation itself. That the httpd
 * task stops blocking for seconds per frame is a property of `SO_SNDTIMEO` on a real
 * lwIP socket under a real fan-out, and the watchdog trip that motivated #835 is only
 * observable on silicon. It is handed to the HIL bench, not faked here.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "fake_httpd.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_poly_ptr.hpp"
#include "libtracer/path.hpp"
#include "libtracer/value.hpp"
#include "libtracer_esp/httpd_ws_link.hpp"

namespace {

using fake_httpd::send_result_t;
using tr::net::httpd_ws_link_t;

int g_failures = 0;
void check(bool ok, std::string_view what) {
    std::printf("  [%s] %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

/** @brief The fake server's handle, as the adopting constructor takes it. */
httpd_handle_t handle() { return static_cast<httpd_handle_t>(&fake_httpd::instance()); }

/** @brief A minimal frame body — the link only has to accept and route it. */
const std::byte kBody[] = {std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};

/**
 * @brief Drain the control queue to quiescence, as the httpd task does.
 *
 * The TEST thread is the server task in this suite: every claim, send, drain and
 * teardown happens on it, so the whole suite is deterministic and the destructor takes
 * its documented on-the-server-task path.
 */
void drain() {
    while (fake_httpd::instance().run_pending() != 0) {
    }
}

/** @brief Admit @p fd and claim it as a peer (the lazy first-data-frame claim). */
void claim(int fd) {
    fake_httpd::instance().open_session(fd);
    (void)fake_httpd::instance().deliver_frame(fd, kBody);
}

/** @brief Broadcast one frame to every open peer and let the httpd task drain it. */
void broadcast(httpd_ws_link_t& link) {
    link.send(std::span<const std::byte>(kBody));
    drain();
}

// ---------------------------------------------------------------------------
// 1 — a jammed control queue must strike NOBODY.
// ---------------------------------------------------------------------------
void test_queue_jam_strikes_nobody() {
    std::printf("control-queue jam, two live peers:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    check(link->ok(), "the adopting link registered its URI");
    claim(300);
    claim(301);

    // The jam: httpd_queue_work refuses every enqueue. On silicon this is what a stalled
    // peer's multi-second sends DO to the shared queue — the culprit is the peer that is
    // blocking the task, never the peer whose frame is being enqueued at that instant.
    fake_httpd::instance().set_queue_refusing(true);
    for (int i = 0; i < 6; ++i) broadcast(*link);
    fake_httpd::instance().set_queue_refusing(false);
    drain();

    check(fake_httpd::instance().has_session(300), "the jam did not close peer 300");
    check(fake_httpd::instance().has_session(301), "the jam did not close peer 301");
    check(link->enqueue_drops() == 12, "the jam is counted at the LINK (6 frames x 2 peers)");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 2 — a hard-failing SEND condemns its destination at once, and only its destination.
// ---------------------------------------------------------------------------
void test_hard_error_condemns_the_failing_peer() {
    std::printf("one failing peer under fan-out:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(400);
    claim(401);
    // 400's socket errors on every write; 401 drains normally.
    fake_httpd::instance().set_send_script(400, {send_result_t::FAIL});
    fake_httpd::instance().set_send_script(401, {send_result_t::FULL});

    broadcast(*link);
    drain();

    check(!fake_httpd::instance().has_session(400),
          "one hard send error tears the FAILING peer down (#2921)");
    check(fake_httpd::instance().has_session(401), "the healthy peer is untouched");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 4 — a SHORT write is held; a hard error before the rest lands closes at once.
// ---------------------------------------------------------------------------
void test_short_write_closes_immediately() {
    std::printf("a write that expires MID-frame:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(600);
    // The frame half-written — where a write runs out of window mid-buffer on silicon.
    // Since #2095 that is not a fault on the push path: the frame is held part-written and
    // the session's next flush writes the rest. Here the rest meets a hard error, which
    // leaves the peer holding a frame that never ends.
    fake_httpd::instance().set_send_script(600, {send_result_t::SHORT, send_result_t::FAIL});

    const std::size_t sent_before = fake_httpd::instance().frames_sent();
    broadcast(*link);
    check(fake_httpd::instance().has_session(600),
          "a short write alone is held for the next flush, not a desync");
    broadcast(*link);  // the next post resumes the part-written frame

    check(fake_httpd::instance().frames_sent() == sent_before,
          "a half-written frame is NOT reported as delivered");
    check(!fake_httpd::instance().has_session(600),
          "a cut-off frame closes the session — framing is destroyed, not a lost frame");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 5 — the send bound is derived, injectable, and clamped.
// ---------------------------------------------------------------------------
void test_send_bound_derivation() {
    std::printf("the per-socket send bound:\n");
    // 5000 ms / (4 peers * 3 send bounds per stalled peer * 2 write legs). The 3 is what a
    // stopped peer may still spend before its writes stop waiting (kSendBoundsPerPeer,
    // #2921; it was the strike cap until then, #840, and the bound did not move); the write
    // legs are there because SO_SNDTIMEO is a per-`send` property and IDF writes its own
    // frames as a header call plus a payload call (#956, httpd_ws.c:447 and :455).
    const httpd_ws_link_t derived(handle(), "/ws", {.max_peers = 4, .peer_named = true});
    check(derived.send_timeout_ms() == 208,
          "default = watchdog / (peer cap * bounds per peer * write legs) (5000 / (4*3*2))");
    const httpd_ws_link_t capless(handle(), "/ws", {.peer_named = true});
    check(capless.send_timeout_ms() == 208, "an unbounded cap derives from the socket budget");
    // THE property, and the reason the shape is what it is: one peer set, fully stalled,
    // cannot hold the httpd task for a whole watchdog window before every one of them is
    // condemned. Every divisor above has to appear here or the guard does not mean it.
    check(4u * 3u * 2u * derived.send_timeout_ms() <= 5000u,
          "worst-case pre-verdict occupancy fits inside one watchdog window");
    // #956 defect 3: the division has no natural floor, and SO_SNDTIMEO = 0 means BLOCK
    // FOREVER — the exact failure this derivation exists to remove, reachable by a
    // large-but-legal cap. 5000 / (2000*3*2) truncates to 0 without the clamp.
    const httpd_ws_link_t huge(handle(), "/ws", {.max_peers = 2000, .peer_named = true});
    check(huge.send_timeout_ms() != 0,
          "a cap large enough to divide the window to zero still yields a BOUNDED send");
    const httpd_ws_link_t injected(handle(), "/ws",
                                   {.max_peers = 4, .peer_named = true, .send_timeout_ms = 200});
    check(injected.send_timeout_ms() == 200, "an injected bound is honoured verbatim");
    const httpd_ws_link_t clamped(handle(), "/ws",
                                  {.max_peers = 4, .peer_named = true, .send_timeout_ms = 60000});
    check(clamped.send_timeout_ms() == 5000,
          "an injected bound is clamped to the server's own send_wait_timeout");
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 6 — the close must take effect while the control queue is jammed.
// ---------------------------------------------------------------------------
/**
 * @brief The shape the on-silicon gate failed on: a peer is found broken while frames to
 *        it are ALREADY queued, and the control queue is full.
 *
 * Three facts about `esp_http_server` make the obvious close a no-op here, and all three
 * are in release/v5.5's own sources:
 *   - `httpd_sess_trigger_close` IS `httpd_queue_work(httpd_sess_close, sd)`
 *     (httpd_sess.c:476-481), so the close is strictly FIFO behind the very backlog it
 *     exists to clear, on the one task that drains it;
 *   - each backlog item ahead of it spends the full derived send bound on a stalled
 *     socket, so "behind the backlog" is seconds per entry, not microseconds;
 *   - `httpd_queue_work` posts to that socket's mbox (`CONFIG_LWIP_UDP_RECVMBOX_SIZE`
 *     entries), and a full mbox refuses the enqueue — so asking it for a close when it is
 *     full does not queue one.
 *
 * So the close cannot be something the link ASKS the jammed queue for. What this pins is
 * the alternative: the fd is marked dead in the link's own state at the moment of the
 * decision, the queued backlog to it drains at queue speed instead of at socket speed,
 * new frames to it are refused, and the socket is shut so httpd's select arm — the one
 * arm with no control message on it — reaps the session.
 *
 * Since #2095 a link's whole backlog is ONE flush item in the control queue, whatever the
 * number of frames behind it, so the control queue is capped to one, which is what makes
 * it full.
 */
void test_jammed_queue_still_closes_the_doomed_fd() {
    std::printf("a peer found broken with its backlog already queued, control queue full:\n");
    // The links of the previous case each queued their gate check at teardown (#2202), and
    // no task drains this suite's queue: run them, so this case counts the queue from empty.
    drain();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(700);
    claim(701);
    // A link's whole backlog is one flush item (#2095).
    const std::size_t kCtrlDepth = 1;
    fake_httpd::instance().set_queue_capacity(kCtrlDepth);
    fake_httpd::instance().set_send_script(700, {send_result_t::SHORT, send_result_t::FAIL});
    fake_httpd::instance().set_send_script(701, {send_result_t::FULL});

    // Fill the control queue with frames for the peer that is about to be found
    // desynchronised — the fan-out backlog, undrained.
    // `p0~<gen>` — the routable session name (#994). This used to spell the `fd<n>` fallback, which
    // was the peer's name only because a fake fd has no `getpeername` to decode.
    auto* const doomed = link->peer_link(fake_httpd::session_in_slot(*link, 0));
    check(doomed != nullptr, "the doomed peer resolves through the bus facet");
    for (int i = 0; i < 4; ++i) doomed->send(std::span<const std::byte>(kBody));
    // The first flush puts HALF the oldest frame on the socket (a frame is one write since
    // #2891) and holds the rest; the application's own work fills the control queue again.
    check(fake_httpd::instance().run_one(), "the first flush ran");
    fake_httpd::instance().post([] {});
    check(fake_httpd::instance().queue_depth() == kCtrlDepth, "the control queue is full");

    // From here the control socket takes NOTHING. That is not a contrived extreme: the
    // backlog regenerates from the delivery plane as fast as the one httpd task drains
    // it, so every close message the link asks for is offered to a socket that is full,
    // and a full one either reports the refusal or — worse, and invisibly — lets lwIP bin
    // the datagram while reporting success. Either way the close cannot be something the
    // link REQUESTS of this queue.
    fake_httpd::instance().set_queue_refusing(true);

    // ONE step: the next frame from the healthy peer offers the held frame its socket, the
    // write of its rest meets a hard error, and the link decides to close.
    check(fake_httpd::instance().deliver_frame(701, kBody) == ESP_OK,
          "an inbound frame on the link resumed the held frame");
    check(fake_httpd::instance().writes(700) == 2, "it reached the socket and was cut off");

    // (a) a NEW frame to that fd must be refused AT THE LINK, before the control socket
    // is ever asked. An enqueue that reaches the socket and is refused there is counted
    // as a link-level enqueue drop, so that counter tells the two apart.
    const std::uint32_t offered_before = link->enqueue_drops();
    doomed->send(std::span<const std::byte>(kBody));
    check(link->enqueue_drops() == offered_before,
          "queue_send refuses the frame at the link: the control socket is never asked");

    // (b) the frames already queued must drain WITHOUT touching the socket — each one
    // would otherwise spend the whole send bound on a peer that is already doomed, which
    // is exactly the two-minute stall the on-silicon gate measured.
    drain();
    check(fake_httpd::instance().writes(700) == 2,
          "only the send that PROVED the peer broken reaches the socket; nothing follows it");

    // (c) and the session is actually gone, with no control message anywhere in the path.
    check(!fake_httpd::instance().has_session(700),
          "the doomed session is closed although the control queue never took a thing");
    check(fake_httpd::instance().has_session(701), "the healthy peer is untouched");

    fake_httpd::instance().set_queue_refusing(false);
    fake_httpd::instance().set_queue_capacity(0);
    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 7 — the dead mark is keyed to the SESSION, not to the descriptor number.
// ---------------------------------------------------------------------------
/**
 * @brief A dead-marked fd number, recycled onto a fresh session, must send normally.
 *
 * The hazard the whole file already documents for the teardown snapshot, now applying to
 * the dead mark: `httpd_sess_get` resolves by fd alone and lwIP hands the descriptor
 * straight back, so a mark that outlived its session would mute an unrelated peer for as
 * long as it held that number. The mark is cleared where the slot is recycled, on the
 * httpd task, before any new session can claim the number.
 */
void test_dead_mark_does_not_outlive_its_session() {
    std::printf("the same fd number, reused by a new peer:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(800);
    fake_httpd::instance().set_send_script(800, {send_result_t::FAIL});
    broadcast(*link);
    drain();
    check(!fake_httpd::instance().has_session(800), "the struck peer is torn down");

    // The same descriptor number comes back as an unrelated, healthy client.
    claim(800);
    fake_httpd::instance().set_send_script(800, {send_result_t::FULL});
    const std::size_t before = fake_httpd::instance().writes(800);
    broadcast(*link);
    check(fake_httpd::instance().writes(800) == before + 1,
          "the recycled fd is not muted by the previous session's dead mark");
    check(fake_httpd::instance().has_session(800), "and the new session survives");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 8 — the peer's ADDRESS, over a real AF_INET6 socket (and the routable name beside it).
// ---------------------------------------------------------------------------
/**
 * @brief A peer on an IPv6 socket must have its address decoded, not read as zeroes.
 *
 * Since #994 the address is no longer the peer's graph NAME — that is `p<slot>`, asserted
 * here too so the two cannot drift apart — but the decode this case exists for still has
 * to work, because the address is what the strike log and `enumerate_peer_stats` report.
 * Moving the subject from `enumerate_peers` to `peer_stats_t::endpoint_str` is the whole
 * of the change: the sockaddr_in6 misdecode below is the regression this still guards.
 *
 * With `CONFIG_LWIP_IPV6` on (the default here) `esp_http_server` binds `PF_INET6`, so
 * every accepted WS socket is AF_INET6 and `getpeername` returns a `sockaddr_in6`.
 * Decoding that as a `sockaddr_in` reads `sin6_flowinfo` — always zero — as the address,
 * which is why the on-silicon strike log named its peer `0.0.0.0`: the one line that had
 * to identify the stalled peer identified nothing. This is the only case in the suite
 * that needs a REAL socket, because the defect is entirely in what the kernel writes.
 *
 * Skipped (not failed) where the host has no IPv6 loopback — that is an absent
 * instrument, not a finding.
 */
void test_peer_name_on_an_ipv6_socket() {
    std::printf("naming a peer on an AF_INET6 socket:\n");
    const int listener = ::socket(AF_INET6, SOCK_STREAM, 0);
    if (listener < 0) {
        std::printf("  [SKIP] no AF_INET6 socket on this host\n");
        return;
    }
    sockaddr_in6 addr = {};
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_loopback;
    socklen_t addr_len = sizeof(addr);
    if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listener, 1) != 0 ||
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::close(listener);
        std::printf("  [SKIP] no IPv6 loopback on this host\n");
        return;
    }
    const int client = ::socket(AF_INET6, SOCK_STREAM, 0);
    if (client < 0 || ::connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (client >= 0) ::close(client);
        ::close(listener);
        std::printf("  [SKIP] no IPv6 loopback on this host\n");
        return;
    }
    const int peer_fd = ::accept(listener, nullptr, nullptr);
    if (peer_fd < 0) {
        ::close(client);
        ::close(listener);
        std::printf("  [SKIP] no IPv6 loopback on this host\n");
        return;
    }

    // Admit that REAL descriptor as the peer's socket: the link names it at admission,
    // through the same getpeername the strike log's name comes from.
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(peer_fd);
    std::string named;
    link->enumerate_peers([&named](std::string_view p) { named = std::string(p); });
    std::string endpoint;
    link->enumerate_peer_stats([&endpoint](const httpd_ws_link_t::peer_stats_t& s) {
        endpoint = std::string(s.endpoint_str);
    });
    std::printf("       peer named \"%s\", address \"%s\"\n", named.c_str(), endpoint.c_str());
    check(endpoint.rfind("0.0.0.0", 0) != 0, "an IPv6 peer's address is NOT 0.0.0.0");
    check(endpoint.rfind("fd", 0) != 0 && !endpoint.empty(),
          "getpeername was decoded, not given up on");
    check(endpoint.rfind("::1:", 0) == 0, "the address carries the loopback it connected from");
    // #994: the NAME is the routable slot index, and it must be spellable as a path
    // segment — the whole point of moving the address off it.
    check(named.starts_with("p0~"), "the peer's graph name is its session, p0~<gen>");
    // Asserted through THE predicate (ADR-0073 §1), not a hand-rolled character list: this
    // is the exact function the wire boundary and the path parser call, so the test cannot
    // pass while a real `dst` would still be rejected. The old `<ip>:<port>` name fails it.
    check(tr::graph::valid_segment(named), "and it passes valid_segment, so a dst can spell it");
    check(!tr::graph::valid_segment(endpoint), "while the address it replaced could never be one");

    link.reset();
    fake_httpd::instance().close_all();
    ::close(peer_fd);
    ::close(client);
    ::close(listener);
}

// ---------------------------------------------------------------------------
// 9 — a frame ANNOUNCED on the wire and then abandoned is not a droppable frame.
// ---------------------------------------------------------------------------
/**
 * @brief Part of the frame lands, the rest does not: the peer's stream is gone.
 *
 * A frame is one write since #2891, and a write that finds room for only part of it puts
 * that part on the wire. The shape staged here: half the frame leaves, the frame is held,
 * and the write of its rest meets a hard socket error. (A rest that merely finds no room is
 * held and resumed since #2095; a bounded IN-CALL write still meets this shape on a full
 * window, and the verdict is the same one.)
 *
 * What the peer is left holding is a header promising N bytes that will never arrive, so it
 * consumes every LATER frame as this one's payload — an open socket that delivers nothing,
 * with no close event at either end. Treating that as the #481 whole-frame loss keeps a
 * session that cannot carry another message (#951); the response has to be the short-write
 * one, and on the FIRST occurrence, because one is already proof.
 */
void test_truncated_frame_closes_the_session() {
    std::printf("a frame part of which went out and the rest of which did not:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(900);
    fake_httpd::instance().set_send_script(900, {send_result_t::SHORT, send_result_t::FAIL});

    const std::size_t sent_before = fake_httpd::instance().frames_sent();
    broadcast(*link);
    link->flush_held();  // the application's tick resumes the held rest
    drain();

    check(fake_httpd::instance().writes(900) == 2,
          "both writes were attempted: half the frame landed, the rest did not");
    check(fake_httpd::instance().frames_sent() == sent_before,
          "a truncated frame is NOT reported as delivered");
    check(!fake_httpd::instance().has_session(900),
          "ONE truncated frame closes the session — the peer can no longer parse the stream");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 10 — and a frame that never STARTED is not fatal: nothing of it is on the wire.
// ---------------------------------------------------------------------------
/**
 * @brief The guard against the fix above being applied to everything.
 *
 * Case 9 is satisfied by a link that condemns on any unfinished frame at all. The
 * precondition "ZERO bytes of this frame reached the wire" is what separates them, so it is
 * measured here on the same socket: the frame's FIRST write takes nothing, nothing was
 * announced, and the session must still be there to carry the frame. Since #2921 the
 * zero-byte case that keeps the session is the write the socket had no room for; a hard
 * socket error condemns whatever reached the wire (case 2).
 */
void test_a_frame_that_never_started_is_still_only_dropped() {
    std::printf("a frame whose very first write takes nothing:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(901);
    fake_httpd::instance().set_send_script(901, {send_result_t::TIMEOUT});

    broadcast(*link);
    drain();
    check(fake_httpd::instance().writes(901) == 1,
          "the frame's one write took nothing, and nothing more was tried");
    check(fake_httpd::instance().has_session(901),
          "nothing of the frame reached the wire, so the session is kept (#481)");

    // And it is kept in working order, not merely alive: once the socket drains, the held
    // frame goes out on the application's tick.
    fake_httpd::instance().set_send_script(901, {send_result_t::FULL});
    const std::size_t sent_before = fake_httpd::instance().frames_sent();
    link->flush_held();
    drain();
    check(fake_httpd::instance().frames_sent() == sent_before + 1,
          "the same socket delivers the frame once it has room");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 11 — the retained send (RFC-0028 §6.9): the frame is written whole, or the session closes.
// ---------------------------------------------------------------------------
/** @brief A published value of @p n patterned bytes (the payload a delivery retains). */
tr::graph::value_ref_t retained_value(std::size_t n) {
    std::vector<std::byte> b(n);
    for (std::size_t i = 0; i < n; ++i) b[i] = std::byte(static_cast<std::uint8_t>(i * 5u + 1u));
    return tr::graph::value_ref_t::adopt(tr::graph::value_t::make_copy(b, tr::mem::heap_source()));
}

/** @brief The head spans a delivery would pass: two short parts and an empty one. */
const std::byte kHead0[] = {std::byte{0x0F}, std::byte{0x84}, std::byte{0x23}};
const std::byte kHead1[] = {std::byte{0x14}, std::byte{0x00}};

/** @brief Send @p v retained to every peer, the way a delivery does, and drain. */
void send_retained(httpd_ws_link_t& link, const tr::graph::value_t& v) {
    const std::span<const std::byte> head[3] = {
        std::span<const std::byte>(kHead0), std::span<const std::byte>(kHead1), {}};
    link.send(std::span<const std::span<const std::byte>>(head), v, tr::graph::delivery_lane_t{});
    drain();
}

/** @brief The exact bytes a peer must parse for one retained frame of @p v. */
std::vector<std::byte> retained_wire(const tr::graph::value_t& v) {
    const std::size_t len = sizeof(kHead0) + sizeof(kHead1) + v.total_length();
    std::vector<std::byte> w{std::byte{0x82}};
    if (len < 126) {
        w.push_back(static_cast<std::byte>(len));
    } else if (len <= 0xFFFF) {
        w.push_back(std::byte{126});
        w.push_back(static_cast<std::byte>(len >> 8));
        w.push_back(static_cast<std::byte>(len & 0xFF));
    } else {
        w.push_back(std::byte{127});
        for (int i = 7; i >= 0; --i)
            w.push_back(
                static_cast<std::byte>((static_cast<std::uint64_t>(len) >> (8 * i)) & 0xFF));
    }
    w.insert(w.end(), std::begin(kHead0), std::end(kHead0));
    w.insert(w.end(), std::begin(kHead1), std::end(kHead1));
    for (const auto& l : v.links()) w.insert(w.end(), l.bytes().begin(), l.bytes().end());
    return w;
}

/**
 * @brief A retained frame goes out as the slot's bytes (WebSocket header + head) followed by
 *        the value's links from the published block, byte-exact, and the queue lets go of
 *        the value once the frame is written.
 */
void test_retained_frame_is_whole() {
    std::printf("a retained frame (RFC-0028 §6.9) on a healthy socket:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(910);
    fake_httpd::instance().clear_wire(910);
    const std::size_t writes_before = fake_httpd::instance().writes(910);

    for (const std::size_t n : {std::size_t{40}, std::size_t{9000}, std::size_t{70000}}) {
        const tr::graph::value_ref_t v = retained_value(n);
        fake_httpd::instance().clear_wire(910);
        send_retained(*link, *v);
        check(fake_httpd::instance().wire(910) == retained_wire(*v),
              "the peer reads ONE well-formed frame: header, head, then the value, byte-exact");
        check(v->use_count() == 1, "the written frame released its reference to the value");
    }
    check(fake_httpd::instance().writes(910) == writes_before + 3,
          "each frame is ONE write: the slot's bytes and the link, gathered in place");
    check(fake_httpd::instance().has_session(910), "the session is healthy");

    link.reset();
    fake_httpd::instance().close_all();
}

/**
 * @brief The partial-write rule for the retained frame: once its first byte is on the wire,
 *        a hard error on ANY later part closes the session, and nothing of any other frame
 *        follows the partial one. (A short or EAGAIN write is held and resumed, #2095.)
 */
void test_retained_frame_cut_off_closes() {
    std::printf("a retained frame cut off after its head:\n");
    for (const send_result_t cut : {send_result_t::FAIL}) {
        auto link = tr::mem::make_poly<httpd_ws_link_t>(
            tr::mem::net_source(), handle(), "/ws", tr::net::httpd_ws_config_t{.peer_named = true});
        claim(911);
        fake_httpd::instance().clear_wire(911);
        const tr::graph::value_ref_t v = retained_value(9000);
        const std::vector<std::byte> whole = retained_wire(*v);
        const std::size_t slot_bytes = whole.size() - v->total_length();
        fake_httpd::instance().set_send_script(911, {send_result_t::SHORT, cut});

        send_retained(*link, *v);
        link->flush_held();  // the application's tick resumes the held rest
        drain();
        const std::vector<std::byte> seen = fake_httpd::instance().wire(911);
        check(!fake_httpd::instance().has_session(911),
              "the announced, unfinished frame closes the session (#951)");
        check(seen.size() < whole.size() && seen.size() >= slot_bytes &&
                  std::equal(seen.begin(), seen.end(), whole.begin()),
              "what reached the wire is a PREFIX of this frame and nothing else");
        check(v->use_count() == 1, "the failed frame still released the value");

        // A later frame to the condemned session never lands behind the partial one.
        send_retained(*link, *v);
        check(fake_httpd::instance().wire(911) == seen, "no bytes follow the partial frame");

        link.reset();
        fake_httpd::instance().close_all();
    }
}

/** @brief A retained frame whose FIRST write takes nothing is kept, as any other: no byte of it
 *         is on the wire, so the session stays (#481, #2921). */
void test_retained_frame_never_started_is_dropped() {
    std::printf("a retained frame whose first write takes nothing:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(912);
    const tr::graph::value_ref_t v = retained_value(9000);
    fake_httpd::instance().set_send_script(912, {send_result_t::TIMEOUT});
    send_retained(*link, *v);
    check(fake_httpd::instance().has_session(912), "nothing reached the wire: the session stays");

    fake_httpd::instance().set_send_script(912, {send_result_t::FULL});
    fake_httpd::instance().clear_wire(912);
    link->flush_held();
    drain();
    check(fake_httpd::instance().wire(912) == retained_wire(*v),
          "the held retained frame arrives whole on the same socket once it has room");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 12 — IDF's own PONG and CLOSE echoes (#2944).
// ---------------------------------------------------------------------------
/**
 * @brief An echo exactly as `httpd_ws_send_frame_async` writes it through the session's send
 *        function: a 2-byte header, then the payload in a second call only if there is one,
 *        and only if the header call succeeded.
 * @return True when IDF would report the echo sent.
 */
bool idf_echo(int fd, std::uint8_t opcode, std::size_t payload_len) {
    const char header[2] = {static_cast<char>(0x80u | opcode), static_cast<char>(payload_len)};
    if (fake_httpd::instance().socket_send(fd, header, sizeof(header), 0) < 0) return false;
    if (payload_len == 0) return true;
    const std::vector<char> payload(payload_len, 'p');
    return fake_httpd::instance().socket_send(fd, payload.data(), payload.size(), 0) >= 0;
}
constexpr std::uint8_t kPong = 0x0A;
constexpr std::uint8_t kClose = 0x08;

/**
 * @brief A peer that stopped reading and keeps sending PINGs costs the httpd task one send
 *        bound in all: the first echo that waits it out marks the session stalled, every echo
 *        after it is offered the socket without waiting and skipped whole, and once the
 *        socket takes an echo again the stall ends.
 */
void test_a_stalled_peer_pinging_costs_one_bound() {
    std::printf("a peer that stopped reading and keeps sending PINGs:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(920);
    fake_httpd::instance().clear_wire(920);
    fake_httpd::instance().set_send_script(920, {send_result_t::TIMEOUT});
    const std::size_t waited = fake_httpd::instance().waited_writes(920);
    bool any_sent = false;
    for (int i = 0; i < 6; ++i) any_sent |= idf_echo(920, kPong, 4);
    any_sent |= idf_echo(920, kClose, 0);
    drain();
    check(fake_httpd::instance().waited_writes(920) == waited + 1,
          "seven echoes cost the httpd task one send bound in all");
    check(!any_sent && fake_httpd::instance().wire(920).empty(),
          "every echo was skipped whole: no byte of any of them is on the wire");
    check(fake_httpd::instance().has_session(920),
          "skipping an echo closes nothing; a peer that stays stopped closes through sweep");

    // The socket takes bytes again: the next echo goes out whole, without waiting, and ends
    // the stall, so a later full socket is met with the bound again rather than skipped.
    fake_httpd::instance().set_send_script(920, {send_result_t::FULL});
    check(idf_echo(920, kPong, 4), "an echo the socket has room for goes out");
    check(fake_httpd::instance().wire(920).size() == 6, "header and payload, whole");
    check(fake_httpd::instance().waited_writes(920) == waited + 1, "without waiting");
    fake_httpd::instance().set_send_script(920, {send_result_t::TIMEOUT});
    (void)idf_echo(920, kPong, 4);
    check(fake_httpd::instance().waited_writes(920) == waited + 2,
          "and it ended the stall: the next full socket is given the bound once more");

    link.reset();
    fake_httpd::instance().close_all();
}

/**
 * @brief An echo whose header went out and whose payload the socket then refused leaves a
 *        header on the wire promising bytes that never come. With no stall involved, that
 *        torn stream closes the session as any truncated frame does (#951).
 */
void test_an_echo_cut_after_its_header_closes() {
    std::printf("an echo whose header went out and whose payload did not:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(921);
    fake_httpd::instance().clear_wire(921);
    fake_httpd::instance().set_send_script(921, {send_result_t::FULL, send_result_t::TIMEOUT});
    check(!idf_echo(921, kPong, 4), "IDF sees the echo fail");
    drain();
    check(fake_httpd::instance().wire(921).size() == 2, "its header alone is on the wire");
    check(!fake_httpd::instance().has_session(921),
          "the torn stream closes the session; the peer cannot parse past it");

    link.reset();
    fake_httpd::instance().close_all();
}

/**
 * @brief On a stalled session the same tear closes it too, and an echo header the socket
 *        takes only part of is a short write that closes it at once: skipping an echo never
 *        leaves part of one on the wire.
 */
void test_a_stalled_echo_is_whole_or_closes() {
    std::printf("a stalled session's echo, taken in part:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(922);
    claim(923);
    for (int fd : {922, 923}) {
        fake_httpd::instance().set_send_script(fd, {send_result_t::TIMEOUT});
        (void)idf_echo(fd, kPong, 4);  // waits the bound once: the session is stalled
    }
    fake_httpd::instance().set_send_script(922, {send_result_t::FULL, send_result_t::TIMEOUT});
    check(!idf_echo(922, kPong, 4), "header taken, payload refused: IDF sees the echo fail");
    fake_httpd::instance().set_send_script(923, {send_result_t::SHORT});
    check(!idf_echo(923, kClose, 0), "half a header taken: IDF sees the echo fail");
    drain();
    check(!fake_httpd::instance().has_session(922), "the torn echo closes its session");
    check(!fake_httpd::instance().has_session(923), "the short header closes its session");

    link.reset();
    fake_httpd::instance().close_all();
}

}  // namespace

int main() {
    std::printf("httpd_ws_link bounded-send host suite (#835):\n");
    test_queue_jam_strikes_nobody();
    test_hard_error_condemns_the_failing_peer();
    test_short_write_closes_immediately();
    test_send_bound_derivation();
    test_jammed_queue_still_closes_the_doomed_fd();
    test_dead_mark_does_not_outlive_its_session();
    test_peer_name_on_an_ipv6_socket();
    test_truncated_frame_closes_the_session();
    test_a_frame_that_never_started_is_still_only_dropped();
    test_retained_frame_is_whole();
    test_retained_frame_cut_off_closes();
    test_retained_frame_never_started_is_dropped();
    test_a_stalled_peer_pinging_costs_one_bound();
    test_an_echo_cut_after_its_header_closes();
    test_a_stalled_echo_is_whole_or_closes();
    if (g_failures != 0) {
        std::printf("FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
