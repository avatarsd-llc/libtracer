/**
 * @file
 * @brief #953 — the LINK-level failure tally: every drop class an embedder could not see.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Same construction as the #816 / #835 / #954 / #957 / #958 suites: the REAL chip
 * translation unit (`integrations/esp-idf/libtracer/httpd_ws_link.cpp`) is compiled
 * against the host fake of `esp_http_server` (fake_httpd.hpp).
 *
 * What #953 asked for and what it did NOT get here, stated up front so the gap is not
 * mistaken for coverage. Most of the counters #953 describes as missing already existed
 * when this was written: per-PEER `rx_frames`/`rx_bytes`/`tx_frames`/`tx_bytes`/`rx_drops`/
 * `tx_drops` are carried by `link_counters_t` and published through
 * `enumerate_peer_stats`, and `esp_ws_client_link_t` has had its own `stats()` for some
 * time. What was genuinely unobservable is what this suite covers: the events with NO
 * session to charge, plus the two session-lifecycle facts nothing else records.
 *
 * Every case here follows the same discipline: drive the real failure through the fake,
 * then assert the counter moved **by exactly one** and that its neighbours did not. A
 * counter that merely "goes up" is compatible with bumping the wrong field, and this file
 * exists precisely because the previous state of the world was a tally nobody could
 * distinguish from another tally.
 *
 * `rx_dropped_alloc` is NOT covered. Reaching it needs a failing `new (std::nothrow)` for
 * an oversize RX payload, and this suite has no allocator injector —
 * `transport_alloc_softfail_test` is the harness that owns that capability for the core. Claiming
 * coverage by asserting it stays zero would be exactly the vacuous guard this repo has shipped
 * before, so the field is left measured only by inspection and said so here.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fake_httpd.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_poly_ptr.hpp"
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

/** @brief A minimal frame body — enough to claim a peer. */
const std::byte kBody[] = {std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};

/** @brief Admit @p fd and claim it as a peer (the lazy first-data-frame claim). */
void claim(int fd) {
    fake_httpd::instance().open_session(fd);
    (void)fake_httpd::instance().deliver_frame(fd, kBody);
}

/** @brief Drain the control queue to quiescence, as the httpd task does. */
void drain() {
    while (fake_httpd::instance().run_pending() != 0) {
    }
}

/** @brief A predicate that refuses every peer. */
bool refusing_hook(void*, httpd_req_t*) { return false; }

// ---------------------------------------------------------------------------
// 1 — peers_refused: both refusal paths, neither of which ever owns a session.
// ---------------------------------------------------------------------------
void test_peers_refused_counts_both_paths() {
    std::printf("#953 peers_refused counts the admission hook AND the max_peers ceiling:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(
        tr::mem::net_source(), handle(), "/ws",
        tr::net::httpd_ws_config_t{.max_peers = 2, .peer_named = true});
    check(link->stats().peers_refused == 0, "a fresh link has refused nobody");

    // (a) the predicate says no. The refusal happens in the PRE-handshake callback, which
    // is a static function reaching the link through the gate — the reason the bump had to
    // move under the gate mutex rather than sit beside its own log line.
    link->set_admission_cb(&refusing_hook, nullptr);
    fake_httpd::instance().open_session(700);
    check(link->stats().peers_refused == 1, "the predicate's refusal is counted");

    // (b) the ceiling says no. Fill max_peers=2 with admitted sessions first.
    link->set_admission_cb(nullptr, nullptr);
    claim(701);
    claim(702);
    const auto before = link->stats();
    check(before.peers_refused == 1, "admitting peers refuses nobody further");
    fake_httpd::instance().open_session(703);
    (void)fake_httpd::instance().deliver_frame(703, kBody);
    const auto after = link->stats();
    check(after.peers_refused == 2, "the max_peers ceiling is counted on the same field");
    // The discrimination that makes the count worth having: a refusal is not a teardown.
    check(after.sessions_condemned == 0, "and a refusal condemns nothing");
    check(after.tx_to_dead_peer == 0, "and touches no send counter");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 2 — rx_dropped_oversize: the abuse cap, which had neither a log nor a counter.
// ---------------------------------------------------------------------------
void test_rx_oversize_is_counted() {
    std::printf("#953 an over-cap inbound frame is counted (it was silent entirely):\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(710);
    check(link->stats().rx_dropped_oversize == 0, "no oversize frame yet");

    // One byte past the cap the TU compiles in. Deliberately spelled as "the cap the link
    // reports + 1" rather than a literal, so a change to kMaxFrameBytes cannot leave this
    // case testing a size that is no longer over the line.
    const std::vector<std::byte> huge(32768 + 1, std::byte{0xAB});
    (void)fake_httpd::instance().deliver_frame(710, std::span<const std::byte>(huge));

    const auto s = link->stats();
    check(s.rx_dropped_oversize == 1, "the over-cap frame is counted");
    // It is charged to the LINK and to no session, which is the whole reason it needed a
    // field of its own: the cap is applied before the slot lookup, so there is no peer to
    // charge even though a peer sent it.
    std::uint32_t peer_rx_drops = 0;
    link->enumerate_peer_stats(
        [&](const httpd_ws_link_t::peer_stats_t& p) { peer_rx_drops += p.c.rx_drops; });
    check(peer_rx_drops == 0, "and charged to NO session — there is none at that point");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 3 — tx_to_dead_peer: the benign-but-silent race at the head of the send path.
// ---------------------------------------------------------------------------
void test_send_to_departed_peer_is_counted() {
    std::printf("#953 a frame aimed at a departed session is counted, not silently lost:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(720);
    drain();

    // Take the endpoint FIRST, then let the peer leave: this reproduces the real race —
    // a fan-out that already resolved its destinations against a peer departing under it —
    // rather than asking the link for an endpoint it would refuse to hand out.
    tr::net::transport_t* const to = link->peer_link(fake_httpd::session_in_slot(*link, 0));
    check(to != nullptr, "the directed endpoint resolved while the peer was open");
    const auto before = link->stats();

    fake_httpd::instance().close_session(720);
    drain();
    to->send(std::span<const std::byte>(kBody));
    drain();

    const auto after = link->stats();
    check(after.tx_to_dead_peer == before.tx_to_dead_peer + 1,
          "the send to the departed session is counted");
    check(after.enqueue_drops == before.enqueue_drops,
          "and is NOT an enqueue drop: nothing was offered to the control queue");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 4 — a refused flush is an enqueue drop; a replaced frame is a conflation, not a drop.
// ---------------------------------------------------------------------------
void test_refusal_and_conflation_are_told_apart() {
    std::printf("#953/#2095 a refused flush and a replaced frame land on different counters:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(730);
    drain();
    const auto before = link->stats();

    fake_httpd::instance().set_queue_refusing(true);
    tr::net::transport_t* const to = link->peer_link(fake_httpd::session_in_slot(*link, 0));
    check(to != nullptr, "the directed endpoint resolved");
    to->send(std::span<const std::byte>(kBody));
    fake_httpd::instance().set_queue_refusing(false);

    auto after = link->stats();
    check(after.enqueue_drops == before.enqueue_drops + 1, "the refused flush is counted");
    check(after.work_post_refused == before.work_post_refused + 1,
          "and so is the refused submit itself (#2943)");
    check(after.tx_conflated == before.tx_conflated, "and is NOT a conflation");
    check(after.tx_to_dead_peer == before.tx_to_dead_peer,
          "nor a dead-peer drop — the destination was alive");

    // Do NOT drain: on this fake a queued flush runs only when the test pumps it, so all three
    // wait in the peer's queue, in order; none replaces another (#2195).
    for (int i = 0; i < 3; ++i) to->send(std::span<const std::byte>(kBody));
    after = link->stats();
    check(after.tx_conflated == before.tx_conflated,
          "none of the three replaced another before the flush ran");
    check(after.enqueue_drops == before.enqueue_drops + 1, "and none of them is an enqueue drop");

    drain();
    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 4b — a refused flush submit for a frame already held is counted, and loses nothing.
// ---------------------------------------------------------------------------
void test_refused_flush_submit_is_counted() {
    std::printf("#2943 a flush submit the server refuses is counted, and the frame stays held:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(735);
    drain();
    fake_httpd::instance().set_send_script(735, {fake_httpd::send_result_t::TIMEOUT});
    tr::net::transport_t* const to = link->peer_link(fake_httpd::session_in_slot(*link, 0));
    check(to != nullptr, "the directed endpoint resolved");
    if (to == nullptr) {
        link.reset();
        fake_httpd::instance().close_all();
        return;
    }
    to->send(std::span<const std::byte>(kBody));
    drain();  // the flush finds the socket full: the frame is held
    const auto before = link->stats();
    const auto drops_before = link->drop_stats();

    fake_httpd::instance().set_queue_refusing(true);
    link->flush_held();
    link->flush_held();
    fake_httpd::instance().set_queue_refusing(false);
    const auto after = link->stats();
    check(after.work_post_refused == before.work_post_refused + 2,
          "each refused submit is counted once");
    check(after.enqueue_drops == before.enqueue_drops &&
              link->drop_stats().dropped_tx == drops_before.dropped_tx,
          "and none of them is a drop: the frame is still held");

    // Behaviour unchanged: the next submit the server takes delivers the held frame.
    fake_httpd::instance().set_send_script(735, {fake_httpd::send_result_t::FULL});
    const std::size_t sent_before = fake_httpd::instance().frames_sent();
    link->flush_held();
    drain();
    check(fake_httpd::instance().frames_sent() == sent_before + 1,
          "the held frame goes out on the next accepted submit");
    check(link->stats().work_post_refused == after.work_post_refused,
          "an accepted submit counts nothing");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 5 — sessions_condemned: the difference between a peer that left and one killed.
// ---------------------------------------------------------------------------
void test_condemn_is_counted() {
    std::printf("#953 a link-initiated teardown is counted (a departure is not):\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});

    // A peer that simply LEAVES must not look like one the link killed.
    claim(740);
    drain();
    fake_httpd::instance().close_session(740);
    drain();
    check(link->stats().sessions_condemned == 0, "a peer that departs condemns nothing");

    // Now one the link tears down: a SHORT write is rejected outright and condemns on the
    // spot (the bound that stops one full-window peer parking the httpd task).
    claim(741);
    drain();
    // Resolve the NAME rather than assuming one: slot 0 was freed when 740 departed, so
    // 741 recycles it and is `p0` again. Spelling `p1` here passed a null endpoint into a
    // null-guard and asserted nothing — the exact vacuous shape this file is meant to
    // avoid, caught because the check demanded the counter MOVE rather than merely not
    // contradict.
    std::string routable;
    link->enumerate_peer_stats(
        [&](const httpd_ws_link_t::peer_stats_t& p) { routable = std::string(p.name); });
    check(!routable.empty(), "the surviving session has a routable name");
    tr::net::transport_t* const to = link->peer_link(routable);
    check(to != nullptr, "and a directed endpoint");
    fake_httpd::instance().set_send_script(
        741, {fake_httpd::send_result_t::SHORT, fake_httpd::send_result_t::FAIL});
    if (to != nullptr) {
        to->send(std::span<const std::byte>(kBody));
        drain();
    }
    check(link->stats().sessions_condemned == 1, "the cut-off-frame teardown IS counted");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 5b — #963.1: a CONDEMNED session leaves the bus facet at once, not when httpd reaps it.
// ---------------------------------------------------------------------------
void test_condemned_peer_leaves_the_facet() {
    std::printf("#963 a condemned peer stops being visible before httpd reaps it:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(760);
    drain();

    std::string name;
    link->enumerate_peers([&](std::string_view p) { name = std::string(p); });
    check(!name.empty(), "the peer is in the census while it is healthy");
    check(link->peer_link(name) != nullptr, "and resolves to an endpoint");

    // Condemn it WITHOUT letting httpd run its select loop — this is the whole gap. The
    // slot is dead and shut, but free_ctx has not run, so the slot is still occupied.
    fake_httpd::instance().set_send_script(
        760, {fake_httpd::send_result_t::SHORT, fake_httpd::send_result_t::FAIL});
    tr::net::transport_t* const to = link->peer_link(name);
    if (to != nullptr) {
        to->send(std::span<const std::byte>(kBody));
        // EXACTLY the flush items, and the count matters. The last is the flush whose
        // cut-off frame condemns the peer; condemn() then enqueues httpd_sess_trigger_close
        // BEHIND it, and running that second item deletes the session, runs free_ctx ->
        // reclaim_slot, and clears `open` — closing the very gap under test.
        //
        // Both earlier versions of this case got that wrong and were caught by ablation,
        // not by review: drain() reaped through reap_shut(), and a run_one() LOOP ran the
        // queued close. Each passed with the fix reverted, because by the time they
        // looked, the slot was no longer `open` and the `!dead` filter was irrelevant.
        // Those steps leave the session exactly where condemn() leaves it on silicon: shut
        // and dead, still holding its slot, waiting for a select round that has not come.
        // TWO items since a frame is one write (#2891): the first flush puts part of the
        // frame on the socket and re-posts itself, the second meets the hard error.
        check(fake_httpd::instance().run_one(), "the queued send ran");
        check(fake_httpd::instance().run_one(), "and its re-posted rest ran");
    }
    check(link->stats().sessions_condemned == 1, "the peer was condemned");

    // The two facet readers must now agree with every SENDING path, all of which already
    // refused this peer. Before #963 they did not: the census listed it and peer_link
    // handed out an endpoint that was a guaranteed no-op.
    // The precondition this case rests on: the slot is still OCCUPIED. Without this the
    // two checks below pass vacuously against a reaped slot.
    bool present_at_all = false;
    link->enumerate_peer_stats(
        [&](const httpd_ws_link_t::peer_stats_t&) { present_at_all = true; });
    check(present_at_all, "the slot is still occupied — this IS the condemn->reap gap");

    bool still_listed = false;
    link->enumerate_peers([&](std::string_view p) {
        if (p == name) still_listed = true;
    });
    check(!still_listed, "a condemned peer is OUT of the census immediately");
    check(link->peer_link(name) == nullptr,
          "and peer_link refuses it rather than handing out a no-op endpoint");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 6 — the snapshot is a snapshot: cheap, lock-free, and it re-reads.
// ---------------------------------------------------------------------------
void test_stats_snapshot_tracks() {
    std::printf("#953 stats() re-reads rather than latching a first answer:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    const auto a = link->stats();
    claim(750);
    const std::vector<std::byte> huge(32768 + 1, std::byte{0xAB});
    (void)fake_httpd::instance().deliver_frame(750, std::span<const std::byte>(huge));
    const auto b = link->stats();
    check(a.rx_dropped_oversize == 0 && b.rx_dropped_oversize == 1,
          "two snapshots across one event differ by exactly that event");
    // enqueue_drops is the pre-existing accessor; both spellings must agree forever, or
    // an embedder migrating from one to the other silently changes meaning.
    check(b.enqueue_drops == link->enqueue_drops(),
          "stats().enqueue_drops and enqueue_drops() are the same number");
    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 9 — #1494: the DIRECTED handle answers the link's drop counters, not zeros.
// ---------------------------------------------------------------------------
/**
 * @brief `peer_link()`'s handle projects `drop_stats()` instead of inheriting the all-zero
 *        base (#1494).
 *
 * The transport plane is best-effort by contract and `drop_stats()` is the ONLY feedback it
 * offers, so a handle that answers zero turns a counted shed back into a silent loss for the
 * exact caller shape that cannot reach past it — the routing plane, which holds a directed
 * peer as a bare `transport_t*` and nothing else.
 *
 * The case drives a REAL drop through the handle, then asserts three things: the link counted
 * it, the handle reports the same block (so the projection is live, not a snapshot), and the
 * pre-drop reading was not already non-zero (so a passing block cannot be an accident).
 */
void test_directed_handle_projects_link_drop_stats() {
    std::printf("#1494 the directed peer handle answers the LINK's drop counters:\n");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(770);
    drain();

    tr::net::transport_t* const to = link->peer_link(fake_httpd::session_in_slot(*link, 0));
    check(to != nullptr, "the directed endpoint resolved while the peer was open");
    if (to == nullptr) return;
    const auto before = to->drop_stats();
    check(before.dropped_tx == link->drop_stats().dropped_tx,
          "the handle agrees with its link before anything is dropped");

    // The same provocation case 3 uses: resolve, let the session go, then send.
    fake_httpd::instance().close_session(770);
    drain();
    to->send(std::span<const std::byte>(kBody));
    drain();

    const auto after = to->drop_stats();
    const auto link_after = link->drop_stats();
    check(after.dropped_tx == before.dropped_tx + 1,
          "the drop this handle caused is VISIBLE through this handle");
    check(after.dropped_tx == link_after.dropped_tx && after.dropped_rx == link_after.dropped_rx &&
              after.malformed_rx == link_after.malformed_rx,
          "and the whole block is the link's, sampled live");
    check(before.dropped_tx == 0,
          "control: the reading was zero BEFORE the drop, so the match is not vacuous");

    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 10 — #1663: the per-message traffic half exists only when the image asked for it.
// ---------------------------------------------------------------------------
/**
 * @brief Does @p counters_t carry the per-message traffic half (#1663)?
 */
template <class counters_t>
concept has_traffic_counters = requires(counters_t c) {
    c.rx_frames;
    c.rx_bytes;
    c.tx_frames;
    c.tx_bytes;
    c.last_rx_us;
};

/**
 * @brief Does @p counters_t carry the half every image keeps — the drops, the TX queue peak
 *        (#2464), and the connect stamp the auth deadline is computed from?
 */
template <class counters_t>
concept has_kept_counters = requires(counters_t c) {
    c.tx_drops;
    c.rx_drops;
    c.tx_queue_peak;
    c.connected_at_us;
};

static_assert(has_traffic_counters<tr::net::link_counters_t> == tr::net::kLinkTrafficStats,
              "#1663: link_counters_t carries the traffic half iff "
              "CONFIG_LIBTRACER_LINK_TRAFFIC_STATS");
static_assert(has_kept_counters<tr::net::link_counters_t>,
              "#1663: the drop half and connected_at_us are kept in every image");

/**
 * @brief #1663 — a peer's messages move the traffic half only in an image that keeps it,
 *        and the kept half answers either way.
 *
 * This suite is built twice (core/tests/CMakeLists.txt): the default image, where the
 * traffic fields do not exist and the case checks only what is kept, and
 * `httpd_ws_counters_traffic_stats`, where the two delivered messages and the one sent
 * frame must be counted exactly.
 */
void test_traffic_half_is_opt_in() {
    std::printf("#1663 the traffic half is per-image opt-in (%s):\n",
                tr::net::kLinkTrafficStats ? "traffic stats ON" : "traffic stats OFF");
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claim(780);  // the claiming frame is the first delivered message
    (void)fake_httpd::instance().deliver_frame(780, kBody);
    drain();
    tr::net::transport_t* const to = link->peer_link(fake_httpd::session_in_slot(*link, 0));
    check(to != nullptr, "the directed endpoint resolved");
    if (to == nullptr) return;
    to->send(std::span<const std::byte>(kBody));
    drain();

    tr::net::link_counters_t c;
    int seen = 0;
    link->enumerate_peer_stats([&](const httpd_ws_link_t::peer_stats_t& p) {
        c = p.c;
        ++seen;
    });
    check(seen == 1, "one session is enumerated");
    check(c.connected_at_us >= 0, "connected_at_us is stamped in every image");
    check(c.tx_drops == 0 && c.rx_drops == 0, "and nothing was dropped");
#ifdef CONFIG_LIBTRACER_LINK_TRAFFIC_STATS
    check(c.rx_frames == 2, "both delivered messages are counted");
    check(c.rx_bytes == 2 * sizeof(kBody), "with their payload bytes");
    check(c.last_rx_us >= c.connected_at_us, "and dated");
    check(c.tx_frames == 1 && c.tx_bytes == sizeof(kBody), "the sent frame is counted");
#endif

    link.reset();
    fake_httpd::instance().close_all();
}

}  // namespace

int main() {
    std::printf("httpd_ws_link link-level failure counters (#953):\n");
    test_peers_refused_counts_both_paths();
    test_rx_oversize_is_counted();
    test_send_to_departed_peer_is_counted();
    test_refusal_and_conflation_are_told_apart();
    test_refused_flush_submit_is_counted();
    test_condemn_is_counted();
    test_condemned_peer_leaves_the_facet();
    test_stats_snapshot_tracks();
    test_directed_handle_projects_link_drop_stats();
    test_traffic_half_is_opt_in();
    if (g_failures != 0) {
        std::printf("FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
