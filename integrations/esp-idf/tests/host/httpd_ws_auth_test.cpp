/**
 * @file
 * @brief #1184 — the post-handshake authentication frame: an unauthenticated session is
 *        admitted and served NOTHING, and its deadline actually closes it.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Same construction as the #958 admission suite next to it: the REAL chip translation unit
 * (`integrations/esp-idf/libtracer/httpd_ws_link.cpp`) compiled against the host fakes of
 * `esp_http_server` (fake_httpd.hpp). Two seams make this measurable rather than a code
 * reading:
 *   - the fake records every frame the link puts on the wire WITH ITS TYPE AND PAYLOAD, so a
 *     close CODE is an observable — and the code is the entire difference between "your
 *     credential was refused" and "you were too slow";
 *   - the deadline is the application's (#2257): a test calls `sweep(now, deadline)` (#2481)
 *     with numbers it picks, so a deadline test is deterministic instead of a
 *     sleep against a wall clock, and the check runs on the TEST thread — which is the split
 *     the link is written against (the sweep must marshal itself onto the httpd task, and
 *     the fake's control queue is what proves it did).
 *
 * What is pinned here:
 *   1. no hook installed = nothing changes;
 *   2. a session that has not authenticated is invisible to `enumerate_peers`,
 *      unresolvable through `peer_link`, skipped by a broadcast, and its frames reach the
 *      HOOK rather than the graph — the four gates that make "admitted, serving nothing"
 *      true in every direction;
 *   3. ACCEPT turns it into an ordinary peer and binds the subject;
 *   4. CONTINUE keeps it pending and carries the hook's reply back — the multi-round-trip
 *      shape a Noise handshake needs from the carrier;
 *   5. REJECT closes it with `kCloseAuthFailed`, code on the wire BEFORE the shutdown;
 *   6. the deadline closes a squatter with `kCloseAuthTimeout`, and only after it expires;
 *   7. an expired squatter's `max_peers` slot goes to the next peer once the application's
 *      check has reaped it;
 *   8. a session that departs unauthenticated owes the routing plane no departure;
 *   9. installing a hook arms no timer: the link reads no clock for the deadline (#2257);
 *  10. (#1247) a socket that completes the 101 and sends NOTHING is closed at the deadline
 *      with `kCloseAuthTimeout` — the case a sweep of `slots_` could not see, because such a
 *      peer never reaches the lazy claim and therefore holds no session at all — while a link
 *      with no hook leaves such a socket to the HTTP server exactly as before;
 *  11. (#1247) the pending-handshake ledger that makes 10 possible is FIXED-SIZE, and the
 *      handshake that would overflow it is refused BY VALUE rather than aborted. That case is
 *      here precisely because it is ABLATABLE: remove the refusal and this suite reddens,
 *      which an `assert` on a size argued to be unreachable could never do;
 *  12. (#1334) a handshake-authenticated session claims its slot AT THE 101 and never enters
 *      that ledger — so a peer entitled to be silent stays a peer past the deadline (the
 *      regression 10's machinery caused), its `max_peers` slot is charged and refused at the
 *      upgrade rather than one frame later, and the slot is released on close even though the
 *      peer never spoke.
 *  13. (#3067) a session that has not been admitted yet assembles at most
 *      `kWsPendingMaxMessage` bytes as one message, unfragmented or fragmented: up to it the
 *      credential reaches the hook whole, past it the frame is counted in
 *      `rx_dropped_oversize` and the session is given up, while an admitted session is held
 *      to the per-frame cap as before.
 *
 * What this suite deliberately does NOT claim: anything about a particular credential
 * scheme. The payload is opaque to the link by design, so what is provable here is the
 * SESSION behaviour around the hook — never that a token, a cookie or a Noise handshake
 * verifies correctly, which is the hook's business and belongs to whoever writes one.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fake_httpd.hpp"
#include "gated_source.hpp"
#include "libtracer/config.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_poly_ptr.hpp"
#include "libtracer/mem_source_backend.hpp"
#include "libtracer/ws_assembler.hpp"
#include "libtracer_esp/httpd_ws_link.hpp"

namespace {

using tr::net::httpd_ws_link_t;

int g_failures = 0;
void check(bool ok, std::string_view what) {
    std::printf("  [%s] %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

/** @brief The fake server's handle, as the adopting constructor takes it. */
httpd_handle_t handle() { return static_cast<httpd_handle_t>(&fake_httpd::instance()); }

/** @brief A credential blob — opaque to the link, which is the whole point. */
const std::byte kCredential[] = {std::byte{'t'}, std::byte{'o'}, std::byte{'k'}};
/** @brief A graph frame: whatever a served session would send after authenticating. */
const std::byte kBody[] = {std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};
/** @brief What a CONTINUE verdict hands back to the peer. */
const std::byte kChallenge[] = {std::byte{0xAA}, std::byte{0xBB}};

/** @brief Every payload the hook was handed since @ref reset_hook. */
std::vector<std::vector<std::byte>> g_seen;
/** @brief The verdict the hook answers; the LAST entry repeats once exhausted. */
std::vector<httpd_ws_link_t::auth_verdict_t> g_verdicts;
/** @brief Reply payload the hook attaches (empty = none). */
std::span<const std::byte> g_reply;
/** @brief Subject the hook binds on ACCEPT. */
std::string_view g_subject;
/** @brief The ctx the hook was handed, for the registration check. */
void* g_ctx = nullptr;
/** @brief The session descriptor the hook was last handed (#1846). */
int g_hook_fd = -1;

void reset_hook(std::vector<httpd_ws_link_t::auth_verdict_t> verdicts) {
    g_seen.clear();
    g_verdicts = std::move(verdicts);
    g_reply = {};
    g_subject = {};
    g_ctx = nullptr;
    g_hook_fd = -1;
}

/** @brief The hook under test: record the payload, answer the scripted verdict. */
httpd_ws_link_t::auth_result_t recording_auth(void* ctx, int sockfd,
                                              std::span<const std::byte> payload) {
    g_ctx = ctx;
    g_hook_fd = sockfd;
    g_seen.emplace_back(payload.begin(), payload.end());
    httpd_ws_link_t::auth_result_t res;
    const std::size_t at = g_seen.size() - 1;
    res.verdict = g_verdicts.empty()
                      ? httpd_ws_link_t::auth_verdict_t::REJECT
                      : g_verdicts[at < g_verdicts.size() ? at : g_verdicts.size() - 1];
    res.reply = g_reply;
    res.subject = g_subject;
    return res;
}

/** @brief How many peers the link currently exposes through the bus facet. */
std::size_t peer_count(const httpd_ws_link_t& link) {
    std::size_t n = 0;
    link.enumerate_peers([&n](std::string_view) { ++n; });
    return n;
}

/** @brief The frames the fake has recorded for @p fd since the last clear. */
std::vector<fake_httpd::server_t::sent_frame_t> frames_for(int fd) {
    std::vector<fake_httpd::server_t::sent_frame_t> out;
    for (auto& f : fake_httpd::instance().sent_frames())
        if (f.fd == fd) out.push_back(f);
    return out;
}

/** @brief Decode an RFC 6455 close payload's 2-byte status code (0 when there is none). */
std::uint16_t close_code(const fake_httpd::server_t::sent_frame_t& f) {
    if (f.payload.size() < 2) return 0;
    return static_cast<std::uint16_t>((static_cast<unsigned>(f.payload[0]) << 8) |
                                      static_cast<unsigned>(f.payload[1]));
}

/** @brief `peer_down_fn_t` thunk: count the routing plane's eviction calls. */
void count_peer_down(void* ctx, tr::net::peer_handle_t, std::string_view) {
    ++*static_cast<int*>(ctx);
}

/** @brief Drain the fake's control queue — the httpd task's own loop. */
void run_server() {
    while (fake_httpd::instance().run_pending() != 0) {
    }
}

/** @brief The application's first liveness check: stamps every unseen auth record with `now`
 *         = 100 and closes nothing, since no record is older than a `deadline` of 0.
 * @return The next-due time: @ref kStampedDue when it stamped a record, else 0. */
std::uint64_t check_inside(httpd_ws_link_t& link) { return link.sweep(100, 0); }

/** @brief What @ref check_inside answers for a record it stamped: the stamp (100) plus one
 *         window (`now - deadline` = 100), plus one. */
constexpr std::uint64_t kStampedDue = 201;

/** @brief A later check whose `deadline` (200) is past the first check's stamp (100). What it
 *         finds is closed by the sweep it posts, so nothing is left due: it answers 0. */
std::uint64_t check_past(httpd_ws_link_t& link) { return link.sweep(300, 200); }

/** @brief Start every test from a known-empty fake. */
void reset_server() {
    fake_httpd::instance().close_all();
    run_server();
    fake_httpd::instance().clear_sent_frames();
}

/** @brief With no hook, the link behaves exactly as it did before this feature existed. */
void test_no_hook_serves_immediately() {
    std::printf("#1184 an unconfigured link is unchanged:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    check(link->ok(), "the adopting link registered its URI");
    constexpr int kFd = 610;
    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    check(fake_httpd::instance().deliver_frame(kFd, kBody) == ESP_OK, "its first frame dispatched");
    check(peer_count(*link) == 1, "and it was served at once — no credential asked for");
    check(check_inside(*link) == 0 && check_past(*link) == 0,
          "and no liveness check expires it on a link with no hook");
    check(peer_count(*link) == 1, "it is still a peer");
    fake_httpd::instance().close_session(kFd);
    run_server();
}

/** @brief The four gates: an unauthenticated session is admitted and served NOTHING. */
void test_pending_session_is_served_nothing() {
    std::printf("#1184 an unauthenticated session gets nothing:\n");
    reset_server();
    int ctx_object = 0;
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, &ctx_object);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    constexpr int kFd = 620;

    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    // A pending session is listed nowhere, so its name is found from the draws around its claim.
    const std::uint32_t before = tr::net::draw_generation();
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK,
          "the first frame dispatched");
    check(tr::net::draw_generation() == before + 2, "the claim drew exactly one generation");
    const std::string pending = "p0~" + std::to_string(before + 1);
    // Gate 1: the frame went to the HOOK, not the graph.
    check(g_seen.size() == 1, "the hook was handed the first frame");
    if (g_seen.size() == 1)
        check(g_seen[0].size() == sizeof(kCredential) &&
                  std::memcmp(g_seen[0].data(), kCredential, sizeof(kCredential)) == 0,
              "with the credential bytes verbatim — opaque, undecoded");
    check(g_ctx == &ctx_object, "and the ctx registered alongside it");
    // Gates 2-4: invisible, unresolvable, and skipped by a broadcast.
    check(peer_count(*link) == 0, "it appears in NO peer census");
    check(link->peer_link(pending) == nullptr, "it cannot be resolved to a sending endpoint");
    fake_httpd::instance().clear_sent_frames();
    link->send(kBody);
    run_server();
    check(frames_for(kFd).empty(), "and a broadcast — a subscription push — skips it entirely");

    fake_httpd::instance().close_session(kFd);
    run_server();
}

/** @brief ACCEPT promotes the session and binds its subject. */
void test_accept_promotes_and_binds_subject() {
    std::printf("#1184 ACCEPT turns the session into a peer:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::ACCEPT});
    g_subject = "ed25519:abcdef";
    constexpr int kFd = 630;

    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK,
          "the credential frame dispatched");
    check(peer_count(*link) == 1, "the session is now an enumerable peer");
    check(link->peer_link(fake_httpd::session_in_slot(*link, 0)) != nullptr,
          "and resolvable to a sending endpoint");

    std::string bound;
    link->enumerate_peer_stats(
        [&bound](const httpd_ws_link_t::peer_stats_t& s) { bound = std::string(s.subject); });
    check(bound == "ed25519:abcdef", "with the subject the hook bound published on it");

    // A SECOND frame is graph traffic now, not another credential.
    const std::size_t seen_before = g_seen.size();
    check(fake_httpd::instance().deliver_frame(kFd, kBody) == ESP_OK, "a later frame dispatched");
    check(g_seen.size() == seen_before, "and it went to the graph, never back to the hook");

    fake_httpd::instance().close_session(kFd);
    run_server();
}

/** @brief CONTINUE keeps the session pending and carries the hook's reply to the peer —
 *         the multi-round-trip shape the frame exists to be a carrier for. */
void test_continue_carries_a_reply() {
    std::printf("#1184 CONTINUE is a round trip, not a verdict:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook(
        {httpd_ws_link_t::auth_verdict_t::CONTINUE, httpd_ws_link_t::auth_verdict_t::ACCEPT});
    g_reply = std::span<const std::byte>(kChallenge);
    constexpr int kFd = 640;

    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    fake_httpd::instance().clear_sent_frames();
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK,
          "the first handshake frame dispatched");
    const auto after_first = frames_for(kFd);
    check(after_first.size() == 1 && after_first[0].type == HTTPD_WS_TYPE_BINARY,
          "the hook's reply went back as one BINARY frame");
    if (after_first.size() == 1)
        check(after_first[0].payload.size() == sizeof(kChallenge) &&
                  std::memcmp(after_first[0].payload.data(), kChallenge, sizeof(kChallenge)) == 0,
              "carrying the challenge bytes verbatim");
    check(peer_count(*link) == 0, "and the session is STILL unauthenticated");

    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK,
          "the second handshake frame dispatched");
    check(g_seen.size() == 2, "the hook saw both frames of the exchange");
    check(peer_count(*link) == 1, "and the ACCEPT on the second one promoted the session");

    fake_httpd::instance().close_session(kFd);
    run_server();
}

/** @brief REJECT closes the session, and the peer is TOLD which failure it was. */
void test_reject_closes_with_its_own_code() {
    std::printf("#1184 REJECT closes with kCloseAuthFailed:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::REJECT});
    constexpr int kFd = 650;

    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    fake_httpd::instance().clear_sent_frames();
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK,
          "the credential frame dispatched");

    const auto sent = frames_for(kFd);
    check(sent.size() == 1 && sent[0].type == HTTPD_WS_TYPE_CLOSE,
          "a CLOSE frame was written to the peer");
    if (sent.size() == 1)
        check(close_code(sent[0]) == httpd_ws_link_t::kCloseAuthFailed,
              "carrying kCloseAuthFailed — 'your credential was refused', not 'you were slow'");
    // The teeth: the code has to reach the wire BEFORE the shutdown, because after it every
    // write on the socket fails at once and the peer would learn nothing.
    check(fake_httpd::instance().is_shut(kFd), "and only then was the socket shut down");
    check(link->stats().auth_rejected == 1, "the refusal is counted as a REJECT, not a timeout");
    check(link->stats().auth_expired == 0, "and not as an expiry");
    check(peer_count(*link) == 0, "the session never became a peer");
    run_server();
}

/** @brief The deadline closes a squatter — and not before it expires. */
void test_deadline_closes_a_squatter() {
    std::printf("#1184 the auth deadline closes a silent session:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    constexpr int kFd = 660;

    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK,
          "and the session claimed its slot, unauthenticated");
    fake_httpd::instance().clear_sent_frames();

    // A check that stamps the session must do nothing else.
    check(check_inside(*link) == kStampedDue,
          "the first check stamps the session, finds nothing, and is due one window on");
    run_server();
    check(frames_for(kFd).empty(), "a check inside the window closes nothing");
    check(link->stats().auth_expired == 0, "and counts nothing");

    // Past the deadline it must close, with its own code.
    check(check_past(*link) == 0, "a check whose deadline is past the stamp finds it");
    // ONE queued item — the sweep the check posted — and no reap, so the socket's shut state
    // is still observable. run_pending() would close and drop the session in the same call,
    // which is httpd's own select arm doing its job and would hide the evidence.
    check(fake_httpd::instance().run_one(), "the check marshalled a sweep onto the httpd task");
    const auto sent = frames_for(kFd);
    check(sent.size() == 1 && sent[0].type == HTTPD_WS_TYPE_CLOSE,
          "the expired session was sent a CLOSE");
    if (sent.size() == 1)
        check(close_code(sent[0]) == httpd_ws_link_t::kCloseAuthTimeout,
              "carrying kCloseAuthTimeout — distinguishable from a refused credential");
    check(fake_httpd::instance().is_shut(kFd), "and the socket was shut down");
    check(link->stats().auth_expired == 1, "counted as an expiry");
    check(link->stats().auth_rejected == 0, "and not as a refusal");
    run_server();
}

/** @brief A refused auth-sweep submit is counted with the refused work submits (#2954), and
 *         loses nothing: the next check finds the same session expired and closes it. */
void test_refused_auth_sweep_submit_is_counted() {
    std::printf("#2954 a refused auth-sweep submit is counted, and the next check closes it:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    constexpr int kFd = 668;
    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK,
          "and the session claimed its slot, unauthenticated");
    check(check_inside(*link) == kStampedDue, "the first check stamps it");
    run_server();
    const std::uint32_t before = link->stats().work_post_refused;

    fake_httpd::instance().set_queue_refusing(true);
    (void)check_past(*link);
    fake_httpd::instance().set_queue_refusing(false);
    check(link->stats().work_post_refused == before + 1, "the refused submit is counted once");
    run_server();
    check(link->stats().auth_expired == 0 && fake_httpd::instance().has_session(kFd),
          "and nothing ran: the session is still open");

    (void)check_past(*link);
    run_server();
    check(link->stats().auth_expired == 1, "the next check posts the sweep, which closes it");
    check(link->stats().work_post_refused == before + 1, "an accepted submit counts nothing");
    run_server();
}

/** @brief An expired squatter must not be able to deny a real peer its slot for longer than
 *         the application's deadline — the whole reason the deadline exists. */
void test_expired_squatter_cannot_consume_the_cap() {
    std::printf("#1184 an expired squatter does not hold the peer cap:\n");
    reset_server();
    // max_peers = 1: the squatter below is the ONLY slot, so a second peer gets in exactly
    // when the reap has freed it.
    auto link = tr::mem::make_poly<httpd_ws_link_t>(
        tr::mem::net_source(), handle(), "/ws",
        tr::net::httpd_ws_config_t{.max_peers = 1, .peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    constexpr int kSquatter = 670;
    constexpr int kReal = 671;

    check(fake_httpd::instance().open_session(kSquatter), "the squatter's handshake was answered");
    check(fake_httpd::instance().deliver_frame(kSquatter, kCredential) == ESP_OK,
          "and it claimed the only slot without authenticating");

    // Before the deadline the cap is genuinely spent — a real peer IS refused. That is the
    // exposure this feature introduces, and it is bounded rather than absent.
    check(fake_httpd::instance().open_session(kReal), "a real peer's handshake was answered");
    check(fake_httpd::instance().deliver_frame(kReal, kCredential) == ESP_FAIL,
          "but it is refused while the squatter's window is still open");

    // The application's check is the one event that reaps it: the link reads no clock, so a
    // squatter past its deadline holds the slot until the next check (#2257).
    check(check_inside(*link) == kStampedDue, "the first check stamps the squatter");
    check(check_past(*link) == 0, "the next one finds it past the deadline");
    check(fake_httpd::instance().run_one(), "and posted the sweep to the httpd task");
    run_server();
    check(fake_httpd::instance().open_session(kReal + 1), "a later peer's handshake was answered");
    check(fake_httpd::instance().deliver_frame(kReal + 1, kCredential) == ESP_OK,
          "and it is admitted to the slot the sweep freed");
    check(link->stats().auth_expired == 1, "the squatter was reaped and counted");
    run_server();
}

/** @brief A session that leaves unauthenticated owes the routing plane no departure: it was
 *         never announced to it. */
void test_pending_departure_notifies_nobody() {
    std::printf("#1184 an unauthenticated departure notifies nobody:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    int downs = 0;
    link->set_peer_down_notifier(&count_peer_down, &downs);
    constexpr int kFd = 680;

    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK,
          "the session claimed a slot, unauthenticated");
    fake_httpd::instance().close_session(kFd);
    run_server();
    check(downs == 0, "its departure fired no eviction — the plane held no edge to evict");
}

/** @brief The two-valued predicate, for the overload-exclusivity check. */
bool admit_all(void*, httpd_req_t*) { return true; }

/** @brief The verdict @ref preauth_admission answers, and the ctx it was handed. */
httpd_ws_link_t::admission_verdict_t g_admission_verdict =
    httpd_ws_link_t::admission_verdict_t::ADMIT;
int g_admission_calls = 0;
/** @brief The session key the admission predicate last read from its request (#1846). */
int g_admission_fd = -1;

/** @brief A three-valued admission predicate answering whatever the case scripted. */
httpd_ws_link_t::admission_verdict_t preauth_admission(void*, httpd_req_t* req) {
    ++g_admission_calls;
    g_admission_fd = httpd_req_to_sockfd(req);
    return g_admission_verdict;
}

/**
 * @brief #1846 — the credential hook is told WHICH session it is judging: the same key the
 *        admission predicate read at the handshake, so an embedder can re-tag that session.
 */
void test_hook_sees_the_admission_key() {
    std::printf("#1846 the auth hook's session argument is the admission predicate's key:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_admission_verdict_cb(&preauth_admission, nullptr);
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook(
        {httpd_ws_link_t::auth_verdict_t::CONTINUE, httpd_ws_link_t::auth_verdict_t::ACCEPT});
    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::ADMIT;  // provisional
    g_admission_fd = -1;
    constexpr int kA = 695;
    constexpr int kB = 696;

    check(fake_httpd::instance().open_session(kA), "session A's handshake was answered");
    const int admitted_a = g_admission_fd;
    check(fake_httpd::instance().open_session(kB), "session B's handshake was answered");
    const int admitted_b = g_admission_fd;
    check(admitted_a == kA && admitted_b == kB, "the predicate keyed each handshake by its socket");

    check(fake_httpd::instance().deliver_frame(kB, kCredential) == ESP_OK, "B's first frame");
    check(g_hook_fd == admitted_b, "the hook judging B was handed B's admission key");
    check(fake_httpd::instance().deliver_frame(kA, kCredential) == ESP_OK, "A's first frame");
    check(g_hook_fd == admitted_a, "and the hook judging A was handed A's, not B's");
    check(fake_httpd::instance().deliver_frame(kA, kCredential) == ESP_OK, "A's second frame");
    check(g_hook_fd == admitted_a && peer_count(*link) == 1,
          "the ACCEPT that promoted A named A's key as well");

    fake_httpd::instance().close_session(kA);
    fake_httpd::instance().close_session(kB);
    run_server();
}

/** @brief The subject @p link answers for the session at slot @p index, generation @p gen. */
std::string subject_of(const httpd_ws_link_t& link, std::uint32_t index, std::uint32_t gen) {
    char scratch[tr::net::kPeerNameChars] = {};
    return std::string(link.peer_subject(tr::net::peer_handle_t{index, gen}, scratch));
}

/** @brief The generation of the listed session in slot 0, or 0 when none is listed. */
std::uint32_t listed_generation(const httpd_ws_link_t& link) {
    std::uint32_t gen = 0;
    link.enumerate_peer_stats([&gen](const httpd_ws_link_t::peer_stats_t& p) {
        if (p.slot == 0) gen = p.gen;
    });
    return gen;
}

/**
 * @brief #1846 — a subject is bound ONLY by an ACCEPT. A CONTINUE or a REJECT that carries one
 *        binds nothing, and neither does a pending session's own traffic.
 */
void test_subject_is_bound_only_by_accept() {
    std::printf("#1846 only an ACCEPT binds a caller subject:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook(
        {httpd_ws_link_t::auth_verdict_t::CONTINUE, httpd_ws_link_t::auth_verdict_t::REJECT});
    g_subject = "role:operator";
    constexpr int kFd = 697;

    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    // A pending session is listed nowhere: its generation is the one draw its claim makes.
    const std::uint32_t before = tr::net::draw_generation();
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK, "a CONTINUE frame");
    const std::uint32_t pending = tr::net::draw_generation() - 1;
    check(pending == before + 1, "a fresh link claims slot 0 with one draw");
    check(subject_of(*link, 0, pending).empty(), "a CONTINUE carrying a subject binds none");
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK, "a REJECT frame");
    run_server();
    check(subject_of(*link, 0, pending).empty(), "nor does a REJECT carrying one");

    // An ACCEPT with an EMPTY subject promotes the session and binds nothing either: it keeps
    // the link-name caller.
    reset_hook({httpd_ws_link_t::auth_verdict_t::ACCEPT});
    check(fake_httpd::instance().open_session(kFd), "a second session's handshake");
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK, "an ACCEPT frame");
    check(peer_count(*link) == 1, "the ACCEPT promoted it");
    const std::uint32_t promoted = listed_generation(*link);
    check(promoted != 0 && promoted != pending, "as a session of its own");
    check(subject_of(*link, 0, promoted).empty(), "an empty subject binds no caller");

    fake_httpd::instance().close_session(kFd);
    run_server();
}

/**
 * @brief #1846 — the bound subject never survives slot reuse: the handle of the departed
 *        session reads nothing, even once the slot's next session has signed in itself.
 */
void test_subject_does_not_survive_slot_reuse() {
    std::printf("#1846 a bound subject dies with its session:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::ACCEPT});
    g_subject = "role:operator";
    constexpr int kFd = 698;

    check(fake_httpd::instance().open_session(kFd), "the first session's handshake");
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK, "it signs in");
    const std::uint32_t first = listed_generation(*link);
    check(subject_of(*link, 0, first) == "role:operator",
          "its own handle reads the subject its ACCEPT bound");
    fake_httpd::instance().close_session(kFd);
    run_server();
    check(subject_of(*link, 0, first).empty(), "after the close its handle reads nothing");

    // The same descriptor and the same slot, a new session that has not signed in yet.
    check(fake_httpd::instance().open_session(kFd), "a new session reuses descriptor and slot");
    reset_hook(
        {httpd_ws_link_t::auth_verdict_t::CONTINUE, httpd_ws_link_t::auth_verdict_t::ACCEPT});
    g_subject = "role:viewer";
    const std::uint32_t before = tr::net::draw_generation();
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK, "it claims slot 0");
    const std::uint32_t second = before + 1;
    check(subject_of(*link, 0, second).empty(),
          "the new session inherits no subject while pending");
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK, "it signs in");
    check(subject_of(*link, 0, second) == "role:viewer", "and then reads only its OWN subject");
    check(subject_of(*link, 0, first).empty(),
          "while the departed session's handle still reads nothing: the generation is the tag");

    fake_httpd::instance().close_session(kFd);
    run_server();
}

/**
 * @brief #1245 — a handshake that authenticated its peer must not then be asked for a
 *        credential frame, because the peers that can present a header (a native dialer)
 *        are exactly the ones that cannot send a frame.
 */
void test_handshake_authentication_skips_the_frame() {
    std::printf("#1245 ADMIT_AUTHENTICATED serves a session with no credential frame:\n");
    reset_server();
    // A SHORT deadline, so "no deadline is armed for this session" is proven by a sweep the
    // session outlives rather than by reading a flag.
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_admission_verdict_cb(&preauth_admission, nullptr);
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::REJECT});
    g_admission_calls = 0;
    constexpr int kHeader = 690;  // authenticated at the handshake
    constexpr int kFramed = 691;  // admitted, must present a credential

    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::ADMIT_AUTHENTICATED;
    check(fake_httpd::instance().open_session(kHeader), "the handshake was answered");
    check(g_admission_calls == 1, "the three-valued predicate was consulted once");
    // #1334: the slot is claimed AT THE 101 for this verdict, so the session exists before it
    // has said anything. It used to be 0 here — claimed lazily, like every other session.
    check(peer_count(*link) == 1, "and the session was a peer BEFORE its first frame");
    check(fake_httpd::instance().deliver_frame(kHeader, kBody) == ESP_OK,
          "its first frame dispatched");
    check(g_seen.empty(), "and went to the GRAPH, not to the credential hook");
    check(peer_count(*link) == 1, "the session was served from its first frame");

    // The other verdict on the SAME link, so this is a per-session property and not a
    // link-wide off switch for the hook.
    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::ADMIT;
    check(fake_httpd::instance().open_session(kFramed), "a plain ADMIT handshake was answered");
    check(fake_httpd::instance().deliver_frame(kFramed, kCredential) == ESP_OK,
          "its first frame dispatched");
    check(g_seen.size() == 1, "and went to the credential hook");
    check(link->stats().auth_rejected == 1, "which refused it");
    check(peer_count(*link) == 1, "leaving only the handshake-authenticated session served");

    // The deadline must not reach the pre-authenticated session. NOTE what this arm does and
    // does NOT prove: the session above has already SPOKEN, so before #1334 it survived here
    // because its ledger row had been retired by the claim, not because no deadline existed —
    // the comment that used to sit on the line below ("no deadline was armed for it") was
    // untrue of the code it described, and the case that would have caught it (a
    // pre-authenticated peer that never speaks) is
    // @ref test_preauthenticated_silence_outlives_the_deadline. Under #1334 the claim happens
    // at the 101 and no deadline is armed, so the statement is now literally true; this arm is
    // kept as the "and it still holds for a peer that DID speak" half.
    check(check_inside(*link) == 0 && check_past(*link) == 0,
          "a check past the deadline finds nothing");
    run_server();
    check(link->stats().auth_expired == 0, "and expires nothing — no deadline was armed for it");
    check(peer_count(*link) == 1, "the handshake-authenticated session is still a peer");
    fake_httpd::instance().close_session(kHeader);
    run_server();
}

/**
 * @brief #1334 — the case #1245 left uncovered: a handshake-authenticated peer that says
 *        NOTHING must still be a peer past the auth deadline.
 *
 * This is the deployment the report is about — a link established ahead of demand, a
 * subscriber that only ever receives, an idle control channel. Before #1334 such a session's
 * only record was a pending-handshake row, whose ONLY retirement paths are the first-frame
 * claim (which never comes) and the deadline sweep (which closes it with `kCloseAuthTimeout`).
 * The peer reconnects, takes a fresh row with a fresh deadline, and the loop runs forever.
 *
 * The ablation is exact: put the pre-authenticated session back in the ledger and this reddens
 * on `auth_expired`, while every other case in this file stays green — which is what made the
 * defect survivable in the first place.
 */
void test_preauthenticated_silence_outlives_the_deadline() {
    std::printf("#1334 a pre-authenticated peer that says NOTHING outlives the deadline:\n");
    reset_server();
    // A short deadline, so the silence below is measured against a sweep that really fires.
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_admission_verdict_cb(&preauth_admission, nullptr);
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::REJECT});
    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::ADMIT_AUTHENTICATED;
    constexpr int kSilent = 730;

    check(fake_httpd::instance().open_session(kSilent), "the handshake was answered");
    check(peer_count(*link) == 1, "and it claimed its slot at the 101, with no frame sent");
    // NO deliver_frame, ever. That is the whole case.
    check(check_inside(*link) == 0 && check_past(*link) == 0,
          "a check past the deadline finds nothing");
    run_server();
    check(link->stats().auth_expired == 0, "nothing expired — no deadline was armed for it");
    check(frames_for(kSilent).empty(), "no CLOSE was written to it");
    check(!fake_httpd::instance().is_shut(kSilent), "and the socket was never shut down");
    check(peer_count(*link) == 1, "it is still a peer");

    // A second window, because the reported symptom is a LOOP: the first sweep is the one that
    // used to kill it, and a row re-armed by a reconnect would kill it again on the next.
    check(link->sweep(500, 400) == 0, "a later check finds nothing either");
    run_server();
    check(link->stats().auth_expired == 0, "and still expires nothing");
    check(peer_count(*link) == 1, "the idle authenticated link is simply idle");

    // And it may speak whenever it likes — the session it holds is a SERVED one, not a
    // pending one waiting to be promoted.
    check(fake_httpd::instance().deliver_frame(kSilent, kBody) == ESP_OK,
          "its eventual first frame dispatched");
    check(g_seen.empty(), "and went to the GRAPH, never to the credential hook");
    fake_httpd::instance().close_session(kSilent);
    run_server();
}

/**
 * @brief #1334 — charging the peer slot at the 101 means REFUSING at the 101, once, and
 *        giving the slot back when the silent peer leaves.
 *
 * Two properties in one case because they are the same property from both ends. The refusal is
 * the cost the ruling accepted: `max_peers` is the scarcer resource (~4 on IDF defaults) and it
 * is now charged one step earlier for this verdict. It must be a CLEAN refusal — the upgrade
 * abandoned, counted exactly once, never counted twice by the two stages that can now both
 * decline. And the slot must come back: `on_session_closed` is the only path that reclaims one,
 * so if the pre-handshake claim failed to arm it, a peer that upgraded, stayed silent and
 * disconnected would leak its slot for the life of the link.
 */
void test_preauthenticated_cap_is_charged_at_the_handshake() {
    std::printf("#1334 max_peers is charged, and released, at the 101:\n");
    reset_server();
    // max_peers = 1: the first pre-authenticated handshake takes the only slot.
    auto link = tr::mem::make_poly<httpd_ws_link_t>(
        tr::mem::net_source(), handle(), "/ws",
        tr::net::httpd_ws_config_t{.max_peers = 1, .peer_named = true});
    link->set_admission_verdict_cb(&preauth_admission, nullptr);
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::REJECT});
    int downs = 0;
    link->set_peer_down_notifier(&count_peer_down, &downs);
    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::ADMIT_AUTHENTICATED;
    constexpr int kFirst = 740;
    constexpr int kSecond = 741;

    check(fake_httpd::instance().open_session(kFirst), "the first handshake was answered");
    check(peer_count(*link) == 1, "and spent the only slot");
    check(!fake_httpd::instance().open_session(kSecond),
          "the second is refused AT THE UPGRADE, not admitted and killed 10 s later");
    check(!fake_httpd::instance().has_session(kSecond), "no session was admitted for it");
    check(link->stats().peers_refused == 1,
          "and the refusal is counted exactly ONCE — not by both stages that declined it");

    // The slot comes back, though its peer never sent a single frame: the free_ctx armed at
    // the 101 is what reclaims it.
    fake_httpd::instance().close_session(kFirst);
    run_server();
    check(peer_count(*link) == 0, "the silent peer's slot was reclaimed on close");
    check(downs == 1, "and its departure reached the routing plane, as its arrival did");
    check(fake_httpd::instance().open_session(kSecond),
          "so the next handshake is admitted on the freed slot");
    check(link->stats().peers_refused == 1, "with no further refusal");
    fake_httpd::instance().close_session(kSecond);
    run_server();
}

/** @brief A REFUSE verdict is the `false` of the two-valued predicate, and the two forms of
 *         the predicate are alternatives rather than a pair. */
void test_verdict_refuse_and_overload_exclusivity() {
    std::printf("#1245 REFUSE refuses, and the two predicate forms are exclusive:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_admission_verdict_cb(&preauth_admission, nullptr);
    g_admission_calls = 0;
    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::REFUSE;
    constexpr int kRefused = 692;
    check(!fake_httpd::instance().open_session(kRefused), "REFUSE abandoned the handshake");
    check(!fake_httpd::instance().has_session(kRefused), "no session was admitted");
    check(link->stats().peers_refused == 1, "and the refusal was counted");

    // Installing the two-valued form must CLEAR the three-valued one, or the link would
    // hold two predicates with no rule about which wins.
    link->set_admission_cb(&admit_all, nullptr);
    g_admission_calls = 0;
    constexpr int kAdmitted = 693;
    check(fake_httpd::instance().open_session(kAdmitted), "the bool predicate now decides");
    check(g_admission_calls == 0, "and the verdict predicate was not consulted at all");
    fake_httpd::instance().close_session(kAdmitted);
    run_server();
}

/**
 * @brief #1247 — the case the deadline was DOCUMENTED to stop and did not: a peer that
 *        completes the 101 and then sends nothing at all.
 *
 * It never reaches the lazy claim, so it has no `session_t`, `auth_pending` is never set and
 * a sweep of `slots_` has literally nothing to walk. Measured on the reference at 8 s against
 * a 2000 ms deadline: still open, no close code. The socket is the scarce resource on an
 * embedded node and this one was bounded by nothing this link owns.
 */
void test_silent_upgrade_is_closed_at_the_deadline() {
    std::printf("#1247 a socket that upgrades and says NOTHING is closed at the deadline:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    constexpr int kSilent = 700;

    check(fake_httpd::instance().open_session(kSilent), "the handshake was answered");
    // NO deliver_frame. That is the whole case.
    check(peer_count(*link) == 0, "it holds no session — nothing claimed it");

    check(check_inside(*link) == kStampedDue,
          "the first check stamps the socket, finds nothing, and is due one window on");
    run_server();
    check(frames_for(kSilent).empty(), "a check inside the window closes nothing");
    check(link->stats().auth_expired == 0, "and counts nothing");

    check(check_past(*link) == 0, "a check whose deadline is past the stamp finds it");
    check(fake_httpd::instance().run_one(), "the check marshalled a sweep onto the httpd task");
    const auto sent = frames_for(kSilent);
    check(sent.size() == 1 && sent[0].type == HTTPD_WS_TYPE_CLOSE,
          "the silent socket was sent a CLOSE — the fourth row of the issue's table");
    if (sent.size() == 1)
        check(close_code(sent[0]) == httpd_ws_link_t::kCloseAuthTimeout,
              "carrying kCloseAuthTimeout, exactly as a stalled SESSION gets");
    check(fake_httpd::instance().is_shut(kSilent), "and the socket was shut down");
    check(link->stats().auth_expired == 1, "counted as an expiry");
    check(link->stats().auth_rejected == 0, "and not as a refusal");

    // Once only: the row is retired before its close runs, so a second check has nothing left.
    fake_httpd::instance().clear_sent_frames();
    check(link->sweep(500, 400) == 0, "a later check finds nothing left");
    run_server();
    check(link->stats().auth_expired == 1, "and the same socket is not expired twice");
    run_server();
}

/** @brief A link with NO auth hook is unaffected: a silent upgraded socket is the HTTP
 *         server's business, exactly as before #1247. */
void test_no_hook_leaves_a_silent_socket_alone() {
    std::printf("#1247 with no hook a silent socket is nobody's business but httpd's:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    constexpr int kSilent = 710;
    check(fake_httpd::instance().open_session(kSilent), "the handshake was answered");
    check(check_inside(*link) == 0 && check_past(*link) == 0,
          "a check past the deadline finds nothing");
    run_server();
    check(!fake_httpd::instance().is_shut(kSilent), "past the deadline it is still open");
    check(link->stats().auth_expired == 0, "and nothing was expired");
    fake_httpd::instance().close_session(kSilent);
    run_server();
}

/**
 * @brief #1247 (the 2026-08-15 ruling) — the acquisition that would overflow the pending
 *        ledger is REFUSED BY VALUE, not asserted away.
 *
 * The ledger is fixed-size and now carries each un-spoken socket's deadline, so a row that
 * went missing would be a socket nothing could ever close. The two candidates were sizing it
 * "so overflow is unreachable" plus an `assert` — an invariant checked by reasoning, and an
 * `abort()` in the field on an MCU — or refusing the handshake. This case is the one the
 * refusal arm buys: it can be exercised, and it reddens if the refusal is removed.
 */
void test_full_ledger_refuses_the_handshake() {
    std::printf("#1247 a full pending-handshake ledger refuses the next 101:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    constexpr int kBase = 720;
    constexpr std::size_t kBound = httpd_ws_link_t::kMaxPendingHandshakes;

    // Drive it to the bound: every one of these upgrades and then says nothing, which is
    // exactly what a row costs.
    bool all_admitted = true;
    for (std::size_t i = 0; i < kBound; ++i)
        all_admitted &= fake_httpd::instance().open_session(kBase + static_cast<int>(i));
    check(all_admitted, "every handshake up to the bound was answered");
    check(link->stats().peers_refused == 0, "and none of them was refused");

    // The one that overflows it.
    const int over = kBase + static_cast<int>(kBound);
    check(!fake_httpd::instance().open_session(over), "the overflowing handshake is REFUSED");
    check(!fake_httpd::instance().has_session(over), "no session was admitted for it");
    check(link->stats().peers_refused == 1, "and the refusal is counted, not aborted");

    // Self-clearing: the rows are freed by the sweep the application's check posts, and the
    // link takes handshakes again. A bound that never recovered would be a denial of service
    // of its own.
    check(check_inside(*link) == kStampedDue, "the first check stamps every row");
    check(check_past(*link) == 0, "the next one finds every row past the deadline");
    check(fake_httpd::instance().run_one(), "and marshalled a sweep onto the httpd task");
    check(link->stats().auth_expired == kBound, "every silent socket was expired");
    check(fake_httpd::instance().open_session(over + 1),
          "and with the ledger drained a handshake is admitted again");
    check(link->stats().peers_refused == 1, "with no further refusal");
    run_server();
}

/** @brief True when @p f is a CLOSE carrying @p code and then @p reason (RFC 6455 §5.5.1). */
bool is_close(const fake_httpd::server_t::sent_frame_t& f, std::uint16_t code,
              std::string_view reason) {
    if (f.type != HTTPD_WS_TYPE_CLOSE || f.payload.size() != 2 + reason.size()) return false;
    const auto got = static_cast<std::uint16_t>((std::to_integer<unsigned>(f.payload[0]) << 8) |
                                                std::to_integer<unsigned>(f.payload[1]));
    return got == code && std::memcmp(f.payload.data() + 2, reason.data(), reason.size()) == 0;
}

/**
 * @brief #1857 — REFUSE_AFTER_UPGRADE completes the upgrade, then closes with 1013 and the
 *        reason, and leaves the link holding nothing for that socket.
 *
 * The auth hook is installed and `max_peers` is 1 so that every piece of state a refusal must
 * NOT take exists to be taken: a peer slot, a pending-handshake row, a deadline.
 */
void test_refusal_after_upgrade_closes_with_a_code() {
    std::printf("#1857 REFUSE_AFTER_UPGRADE answers the 101, then closes 1013:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(
        tr::mem::net_source(), handle(), "/ws",
        tr::net::httpd_ws_config_t{
            .max_peers = 1, .peer_named = true, .refusal_close_reason = "busy"});
    link->set_admission_verdict_cb(&preauth_admission, nullptr);
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::ACCEPT});
    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::REFUSE_AFTER_UPGRADE;
    constexpr int kBusy = 750;

    check(fake_httpd::instance().open_session(kBusy), "the handshake was answered with a 101");
    check(httpd_ws_get_fd_info(handle(), kBusy) == HTTPD_WS_CLIENT_WEBSOCKET,
          "and the socket is upgraded");
    check(frames_for(kBusy).empty(), "nothing was written before the upgrade completed");
    check(peer_count(*link) == 0, "no peer slot was claimed");
    check(link->stats().peers_refused == 1, "the refusal was counted");
    run_server();
    const auto frames = frames_for(kBusy);
    check(frames.size() == 1 && is_close(frames[0], httpd_ws_link_t::kCloseTryAgainLater, "busy"),
          "then the queued close went out: code 1013, reason \"busy\"");
    check(!fake_httpd::instance().has_session(kBusy), "and the socket was shut and reaped");

    // A peer that speaks before its close is written gets the same close, and its frame is
    // handled no further: neither the auth hook nor the graph sees it.
    constexpr int kEager = 751;
    check(fake_httpd::instance().open_session(kEager), "an eager peer's 101 was answered");
    check(fake_httpd::instance().deliver_frame(kEager, kCredential) == ESP_OK,
          "its first frame was drained");
    check(g_seen.empty(), "and handed to nobody");
    check(frames_for(kEager).size() == 1 &&
              is_close(frames_for(kEager)[0], httpd_ws_link_t::kCloseTryAgainLater, "busy"),
          "it was closed 1013 on that frame");
    run_server();
    check(frames_for(kEager).size() == 1, "and the queued close found nothing left to do");
    check(!fake_httpd::instance().has_session(kEager), "the socket was reaped");

    // No ledger row: fill more than the whole ledger with refusals that have not been closed
    // yet, and an ordinary handshake still finds room.
    constexpr int kBase = 760;
    for (std::size_t i = 0; i <= httpd_ws_link_t::kMaxPendingHandshakes; ++i)
        (void)fake_httpd::instance().open_session(kBase + static_cast<int>(i));
    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::ADMIT;
    constexpr int kPlain = 790;
    check(fake_httpd::instance().open_session(kPlain),
          "past a ledger's worth of refusals a plain handshake is admitted — they took no row");
    run_server();
    // No slot: the only `max_peers` slot is still free for the plain peer's claim.
    check(fake_httpd::instance().deliver_frame(kPlain, kCredential) == ESP_OK,
          "its credential frame dispatched");
    check(peer_count(*link) == 1, "and it claimed the only max_peers slot");
    // No deadline: past it, the check expires nothing.
    check(check_inside(*link) == 0 && check_past(*link) == 0,
          "a check past the deadline finds nothing");
    run_server();
    check(link->stats().auth_expired == 0, "and expires nothing — no refusal armed a deadline");

    // REFUSE on the same link still turns the upgrade away.
    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::REFUSE;
    constexpr int kRefused = 795;
    check(!fake_httpd::instance().open_session(kRefused), "REFUSE still abandons the upgrade");
    check(!fake_httpd::instance().has_session(kRefused), "with no session admitted");
    check(frames_for(kRefused).empty(), "and no close frame, since there was no upgrade");
    fake_httpd::instance().close_session(kPlain);
    run_server();
}

/** @brief #1857 — the embedder's own close code, and a reason longer than a close frame. */
void test_refusal_after_upgrade_custom_code_and_long_reason() {
    std::printf("#1857 the refusal sends the configured code and a cut reason:\n");
    reset_server();
    const std::string long_reason(200, 'x');
    auto link = tr::mem::make_poly<httpd_ws_link_t>(
        tr::mem::net_source(), handle(), "/ws",
        tr::net::httpd_ws_config_t{.refusal_close_code = 4503,
                                   .refusal_close_reason = long_reason});
    link->set_admission_verdict_cb(&preauth_admission, nullptr);
    g_admission_verdict = httpd_ws_link_t::admission_verdict_t::REFUSE_AFTER_UPGRADE;
    constexpr int kFd = 800;
    check(fake_httpd::instance().open_session(kFd), "the 101 was answered");
    run_server();
    const auto frames = frames_for(kFd);
    check(frames.size() == 1 &&
              is_close(
                  frames[0], 4503,
                  std::string_view(long_reason).substr(0, httpd_ws_link_t::kMaxCloseReasonBytes)),
          "the close carried code 4503 and the reason cut to 123 bytes");
    check(!fake_httpd::instance().has_session(kFd), "and the socket was reaped");
}

/** @brief Installing a hook arms no timer: the deadline is the application's (#2257). */
void test_hook_arms_no_timer() {
    std::printf("#2257 installing a hook arms no timer:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    constexpr int kFd = 900;
    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    check(fake_httpd::instance().deliver_frame(kFd, kCredential) == ESP_OK,
          "the session claimed its slot, unauthenticated");
    check(fake_httpd::instance().queue_depth() == 0,
          "and nothing was queued to the httpd task: no sweep runs without a check");
    fake_httpd::instance().close_session(kFd);
    run_server();
}

/** @brief A session that has not been admitted yet assembles at most a bounded message
 *         (#3067): a session before admission carries only its credential. */
void test_pending_session_message_is_bounded() {
    std::printf("#3067 a session not yet admitted assembles at most kWsPendingMaxMessage:\n");
    reset_server();
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    constexpr std::size_t kCap = tr::net::kWsPendingMaxMessage;
    constexpr std::size_t kCost = tr::net::ws_assembler_t::kFragmentCost;
    const std::vector<std::byte> at_cap(kCap, std::byte{0x41});
    const std::vector<std::byte> over_cap(kCap + 1, std::byte{0x42});
    const std::vector<std::byte> half(kCap / 2, std::byte{0x43});

    // An unfragmented frame up to the cap is a credential like any other.
    constexpr int kFd = 910;
    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    check(fake_httpd::instance().deliver_frame(kFd, at_cap) == ESP_OK,
          "a frame of exactly the cap dispatched");
    check(g_seen.size() == 1 && g_seen[0].size() == kCap, "and reached the hook whole");

    // A fragmented credential under the cap still reassembles: a handshake message may need it.
    check(fake_httpd::instance().deliver_frame(kFd, kCredential, /*final=*/false) == ESP_OK &&
              fake_httpd::instance().deliver_frame(kFd, kChallenge, /*final=*/true,
                                                   HTTPD_WS_TYPE_CONTINUE) == ESP_OK,
          "a fragmented credential under the cap dispatched");
    check(g_seen.size() == 2 && g_seen[1].size() == sizeof(kCredential) + sizeof(kChallenge),
          "and reached the hook joined");

    // Fragments whose charged cost passes the cap: the second half plus two chain slots.
    static_assert(2 * (kCap / 2 + kCost) > kCap);
    const auto before = link->stats();
    check(fake_httpd::instance().deliver_frame(kFd, half, /*final=*/false) == ESP_OK,
          "the first half of a message dispatched");
    check(fake_httpd::instance().deliver_frame(kFd, half, /*final=*/false,
                                               HTTPD_WS_TYPE_CONTINUE) == ESP_FAIL,
          "the fragment that passes the cap gives the session up");
    check(link->stats().rx_dropped_oversize == before.rx_dropped_oversize + 1,
          "counted in rx_dropped_oversize");
    check(link->stats().rx_dropped_alloc == before.rx_dropped_alloc &&
              link->stats().rx_dropped_pool == before.rx_dropped_pool,
          "and in no other drop counter");
    check(g_seen.size() == 2, "the hook was handed nothing of it");
    fake_httpd::instance().close_session(kFd);
    run_server();

    // One unfragmented frame past the cap, as a session's first frame.
    constexpr int kFd2 = 911;
    const auto before2 = link->stats();
    check(fake_httpd::instance().open_session(kFd2), "a second handshake was answered");
    check(fake_httpd::instance().deliver_frame(kFd2, over_cap) == ESP_FAIL,
          "a first frame one byte past the cap gives the session up");
    check(link->stats().rx_dropped_oversize == before2.rx_dropped_oversize + 1,
          "counted in rx_dropped_oversize");
    check(g_seen.size() == 2, "and the hook was handed nothing of it");
    fake_httpd::instance().close_session(kFd2);
    run_server();

    // Once admitted, a session is held to the per-frame cap instead.
    reset_hook({httpd_ws_link_t::auth_verdict_t::ACCEPT});
    constexpr int kFd3 = 912;
    check(fake_httpd::instance().open_session(kFd3), "a third handshake was answered");
    check(
        fake_httpd::instance().deliver_frame(kFd3, kCredential) == ESP_OK && peer_count(*link) == 1,
        "its credential admitted it");
    const auto before3 = link->stats();
    check(fake_httpd::instance().deliver_frame(kFd3, over_cap) == ESP_OK,
          "an admitted session's frame past the pending cap dispatched");
    check(fake_httpd::instance().deliver_frame(kFd3, half, /*final=*/false) == ESP_OK &&
              fake_httpd::instance().deliver_frame(kFd3, half, /*final=*/true,
                                                   HTTPD_WS_TYPE_CONTINUE) == ESP_OK,
          "and so did a fragmented message past it");
    check(link->stats().rx_dropped_oversize == before3.rx_dropped_oversize,
          "with nothing counted in rx_dropped_oversize");
    check(g_seen.size() == 1, "and neither went to the hook");
    fake_httpd::instance().close_session(kFd3);
    run_server();
}

/** @brief A session's over-cap frame before admission is judged before anything is drawn for
 *         it (#3067): on an owning link, the injected receive source serves no draw. */
void test_pending_over_cap_frame_draws_nothing() {
    std::printf("#3067 an over-cap frame before admission draws nothing from the rx source:\n");
    reset_server();
    gated_source_t rx_src;  // counts every block it serves
    tr::mem::source_backend_t rx(rx_src);
    auto link = tr::mem::make_poly<httpd_ws_link_t>(
        tr::mem::net_source(), handle(), "/ws",
        tr::net::httpd_ws_config_t{.peer_named = true, .memory = {.rx = &rx}});
    link->set_auth_cb(&recording_auth, nullptr);
    reset_hook({httpd_ws_link_t::auth_verdict_t::CONTINUE});
    const std::vector<std::byte> over_cap(tr::net::kWsPendingMaxMessage + 1, std::byte{0x44});
    constexpr int kFd = 913;
    check(fake_httpd::instance().open_session(kFd), "the handshake was answered");
    const std::size_t served = rx_src.served.load();
    const auto before = link->stats();
    check(fake_httpd::instance().deliver_frame(kFd, over_cap) == ESP_FAIL,
          "a first frame past the cap gives the session up");
    check(link->stats().rx_dropped_oversize == before.rx_dropped_oversize + 1,
          "counted in rx_dropped_oversize");
    check(rx_src.served.load() == served, "and the rx source served no draw for it");
    check(g_seen.empty(), "the hook was handed nothing of it");
    fake_httpd::instance().close_session(kFd);
    run_server();
}

}  // namespace

int main() {
    std::printf("httpd_ws_link post-handshake auth suite (#1184):\n");
    test_no_hook_serves_immediately();
    test_pending_session_is_served_nothing();
    test_accept_promotes_and_binds_subject();
    test_continue_carries_a_reply();
    test_reject_closes_with_its_own_code();
    test_deadline_closes_a_squatter();
    test_refused_auth_sweep_submit_is_counted();
    test_expired_squatter_cannot_consume_the_cap();
    test_pending_departure_notifies_nobody();
    test_hook_arms_no_timer();
    test_handshake_authentication_skips_the_frame();
    test_preauthenticated_silence_outlives_the_deadline();
    test_preauthenticated_cap_is_charged_at_the_handshake();
    test_verdict_refuse_and_overload_exclusivity();
    test_silent_upgrade_is_closed_at_the_deadline();
    test_no_hook_leaves_a_silent_socket_alone();
    test_full_ledger_refuses_the_handshake();
    test_refusal_after_upgrade_closes_with_a_code();
    test_refusal_after_upgrade_custom_code_and_long_reason();
    test_hook_sees_the_admission_key();
    test_subject_is_bound_only_by_accept();
    test_subject_does_not_survive_slot_reuse();
    test_pending_session_message_is_bounded();
    test_pending_over_cap_frame_draws_nothing();
    if (g_failures != 0) {
        std::printf("FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
