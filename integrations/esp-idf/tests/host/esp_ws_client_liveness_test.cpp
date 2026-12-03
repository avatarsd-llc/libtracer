/**
 * @file
 * @brief #957 — the WS *client* link's PEER-DEATH seam: noticing one, and reporting one.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Same construction as the #900/#901 receive-path and #952 teardown suites: the REAL
 * chip translation unit (`integrations/esp-idf/libtracer/esp_ws_client_link.cpp`) is
 * compiled against the host fake of `tcp_transport` (fake_esp_transport.hpp). What
 * this suite adds to the fake's model is the ONE thing the other two deliberately leave
 * out — the descriptor number `esp_transport_get_socket` answers, opted into per suite
 * (`fake_ws::set_socket_fd`) and paired with a `--wrap=setsockopt` interposition, so the
 * options a dial applies are a measurement rather than a code reading. No socket is
 * opened and no option reaches the kernel; the fake still serves every byte from its own
 * script (#947).
 *
 * The two halves of #957, on this link:
 *
 *   1. NOTICING. `esp_transport_poll_read` reports "no data this turn" forever for a peer
 *      that vanished without a FIN, so `connected_` stayed true and the liveness accessor
 *      answered true for a dead peer indefinitely on an idle link. The dial now arms
 *      `SO_KEEPALIVE` plus the idle/interval/count tunables, which turns a vanished peer into an
 *      ordinary poll/read error. What is pinned here is that the four options are applied
 *      on the dialed socket, with the enable present — the tunables alone are inert.
 *
 *   2. REPORTING. `transport_t::set_link_state_notifier` is the one departure seam a
 *      point-to-point link has (`fwd_router_t::add_child` wires it to the eviction of
 *      that child's subscriber edges). This link used to fire it from
 *      NOWHERE: peer CLOSE, a read error, a poll error and a failed write were all
 *      silent, so after a peer REBOOT the local node kept producing into a session that
 *      no longer existed. It now fires once per connection that was up.
 *
 * The "once per connection that was up" shape is what the four reporting cases pin
 * together, and each is a COUNT COMPARISON rather than an absolute: a peer CLOSE reports,
 * a second CLOSE after the reconnect reports again (so it is per connection, not
 * once-ever), a destructor reports nothing (a local teardown is not a peer departure),
 * and a dial that never lands reports nothing (there was no connection to bury).
 *
 * A later case (#1203) pins the ACCESSOR side of the same event: the two questions "did
 * this link ever come up" (`ok()`, latched) and "is it up now" (`link_up()`, the #1059
 * base contract) must answer differently across a peer death. Before that fix this link
 * answered live state from `ok()` and inherited the base `link_up()`, so it had two
 * liveness answers and no came-up answer.
 *
 * What this suite deliberately does NOT claim: that lwIP's probes actually fail a
 * connection to a peer that pulled its power. That is a property of a real stack on real
 * silicon and belongs on the HIL — what is provable here is that the link asks for it.
 */

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fake_esp_transport.hpp"
#include "libtracer/graph.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_poly_ptr.hpp"
#include "libtracer_esp/esp_ws_client_link.hpp"

namespace {

using namespace std::chrono_literals;

/** @brief Failed-check counter; main() turns it into the exit status. */
int g_failures = 0;

/** @brief Record one assertion. */
void check(bool ok, std::string_view what) {
    std::printf("  [%s] %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

/** @brief Spin until @p pred holds or @p limit elapses. @return whether it held. */
template <typename pred_t>
bool wait_until(pred_t pred, std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}

/**
 * @brief Assert that the fake holds nothing any more — every case that destroyed a link
 *        ends here (#1456).
 *
 * A teardown that lands mid-dial detaches the link's recv thread, so the orphan releases
 * its transport pair up to a dial bound after the link is gone. Returning from a case (and
 * ultimately from `main`) before that leaves a live thread inside the fake while the fake's
 * static state is being destroyed — the TSan race #1456 reported. A timeout is a real
 * release defect, so it is scored as a failed check rather than skipped.
 */
void check_drained() {
    check(fake_ws::wait_drained(), "the fake drained: no live handle, no parked dialer");
}

/** @brief The descriptor NUMBER the fake hands the link for its dialed connection. It is
 *         not a socket: nothing is opened, and `__wrap_setsockopt` below catches every
 *         option applied to it. Deliberately not a plausible live fd. */
constexpr int kFakeFd = 0x5709;

/** @brief The rx/tx buffer size every case here builds its link with. */
constexpr std::size_t kBufBytes = 64;

/** @brief One recorded `setsockopt` call on @ref kFakeFd. */
struct opt_call_t {
    int level;   /**< @brief Its `level` argument. */
    int optname; /**< @brief Its `optname` argument. */
    int value;   /**< @brief Its first int of option data (0 when shorter). */
};

/** @brief Guards @ref g_opts against the recv thread that fills it. */
std::mutex g_opt_m;
/** @brief Every option the link applied to @ref kFakeFd since @ref reset_opts. */
std::vector<opt_call_t> g_opts;

/** @brief Forget every recorded option (paired with `fake_ws::reset`). */
void reset_opts() {
    const std::lock_guard<std::mutex> lk(g_opt_m);
    g_opts.clear();
}

/** @brief The value the link passed for (@p level, @p optname), or -1 if it never set it.
 *         -1 is unambiguous here: every option this link sets is a positive count, a
 *         positive number of seconds, or the enable 1. */
int opt_value(int level, int optname) {
    const std::lock_guard<std::mutex> lk(g_opt_m);
    for (const opt_call_t& c : g_opts)
        if (c.level == level && c.optname == optname) return c.value;
    return -1;
}

/** @brief Counts the link's departure reports, and reads back as a NUMBER so every
 *         assertion can compare an after against a before. */
class down_counter_t {
   public:
    /** @brief The `transport_t::link_state_fn_t` body — fired on the link's recv thread. */
    static void fire(void* ctx, bool up) {
        static_cast<down_counter_t*>(ctx)->n_.fetch_add(up ? 0 : 1, std::memory_order_relaxed);
    }

    /** @brief How many departures have been reported so far. */
    [[nodiscard]] int count() const { return n_.load(std::memory_order_relaxed); }

   private:
    std::atomic<int> n_{0};
};

/** @brief The link's edges, `U` or `D` each, with `!` after one `link_up()` disagreed with
 *         when it fired (#2835). Fired on the recv thread, read under the mutex. */
class edge_log_t {
   public:
    /** @brief Log the edges of @p link, whose notifier this becomes. */
    explicit edge_log_t(tr::net::transport_t& link) : link_(&link) {
        (void)link.set_link_state_notifier(&edge_log_t::fire, this);
    }
    /** @brief The edges so far. */
    [[nodiscard]] std::string seq() const {
        const std::lock_guard<std::mutex> lk(m_);
        return seq_;
    }

   private:
    static void fire(void* ctx, bool up) {
        auto* const self = static_cast<edge_log_t*>(ctx);
        const bool agrees = self->link_->link_up() == up;
        const std::lock_guard<std::mutex> lk(self->m_);
        self->seq_ += up ? 'U' : 'D';
        if (!agrees) self->seq_ += '!';
    }
    tr::net::transport_t* link_;
    mutable std::mutex m_;
    std::string seq_;
};

/** @brief A CLOSE frame — what a peer that hangs up politely puts on the wire, and the
 *         one death path a test can script through the fake's frame stream. */
fake_ws::frame_t close_frame() {
    return fake_ws::make_frame(tr::net::ws::opcode_t::CLOSE, /*fin=*/true, /*len=*/2,
                               /*seed=*/0x11);
}

/**
 * @brief Build a link, wait for its first dial, and wait for it to be UP.
 *
 * The second wait is not redundant, and its absence was #1118. `connect_count()` is
 * incremented by the fake INSIDE `esp_transport_connect`, whereas `link_up()` reads
 * `connected_`, which the recv thread stores only after `connect_once()` has returned —
 * the socket options and the handle publication happen in between. So "the dial was
 * counted" and "the link is up" are different predicates with a real window between them,
 * and a caller that waited on the first and then sampled the second was sampling a race.
 *
 * It went unnoticed because the window is short at `-O2`: it surfaced under TSAN
 * (`-fsanitize=thread -g -O1`), where everything runs slower and scheduling changes, at
 * roughly 3.8% of runs on a REQUIRED check. Waiting on the predicate the cases actually
 * assert removes the window instead of widening a timeout around it.
 */
tr::mem::poly_ptr_t<tr::net::esp_ws_client_link_t> dialed_link() {
    auto link = tr::mem::make_poly<tr::net::esp_ws_client_link_t>(
        tr::mem::net_source(), "127.0.0.1", 8080,
        tr::net::esp_ws_client_config_t{.rx_bytes = kBufBytes, .tx_bytes = kBufBytes});
    link->start_receiving();
    check(wait_until([] { return fake_ws::connect_count() >= 1; }, 2s), "the link dialed");
    check(wait_until([&] { return link->link_up(); }, 2s), "and came up");
    return link;
}

// ---------------------------------------------------------------------------
// 1 — NOTICING: the dial arms keepalive on the socket it just connected.
// ---------------------------------------------------------------------------
void test_dial_arms_keepalive() {
    std::printf("#957 a dial arms keepalive on its socket:\n");
    fake_ws::reset();
    reset_opts();
    fake_ws::set_socket_fd(kFakeFd);
    {
        auto link = dialed_link();
        // The enable is the load-bearing one: without it the three tunables are inert,
        // which is why the link applies them only behind it.
        check(wait_until([] { return opt_value(SOL_SOCKET, SO_KEEPALIVE) == 1; }, 2s),
              "SO_KEEPALIVE was enabled on the dialed socket");
        check(opt_value(IPPROTO_TCP, TCP_KEEPIDLE) > 0, "an idle period was set");
        check(opt_value(IPPROTO_TCP, TCP_KEEPINTVL) > 0, "a probe interval was set");
        check(opt_value(IPPROTO_TCP, TCP_KEEPCNT) > 0, "a probe count was set");
        // The pre-existing per-socket policy is unchanged by #957 — the keepalive group
        // was ADDED to it, not substituted for it.
        check(opt_value(IPPROTO_TCP, TCP_NODELAY) == 1, "and TCP_NODELAY is still applied");
        // A frame's write never waits (#2787, MSG_DONTWAIT), so no send bound is set.
        check(opt_value(SOL_SOCKET, SO_SNDTIMEO) == -1, "and no send bound: a write never waits");
    }
    check_drained();
}

// ---------------------------------------------------------------------------
// 2 — REPORTING: a peer CLOSE is a departure, and the link re-dials after it.
// ---------------------------------------------------------------------------
void test_peer_close_reports_down() {
    std::printf("#957 a peer CLOSE fires the departure seam:\n");
    fake_ws::reset();
    down_counter_t down;
    {
        auto link = dialed_link();
        link->set_link_state_notifier(&down_counter_t::fire, &down);
        const int before = down.count();
        const int dials_before = fake_ws::connect_count();
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return down.count() > before; }, 5s),
              "the departure was reported (it used to be reported from nowhere)");
        check(fake_ws::sweep_until(
                  *link, [&] { return fake_ws::connect_count() > dials_before; }, 5s),
              "and the link still re-dialed afterwards");
    }
    check_drained();
}

// ---------------------------------------------------------------------------
// 3 — REPORTING: it is per CONNECTION, not once ever.
// ---------------------------------------------------------------------------
void test_second_death_reports_again() {
    std::printf("#957 a second peer CLOSE reports again:\n");
    fake_ws::reset();
    down_counter_t down;
    {
        auto link = dialed_link();
        link->set_link_state_notifier(&down_counter_t::fire, &down);
        // Sampled BEFORE the first death: the report is made on the way to the re-dial,
        // so a sample taken after it has been observed can already include that re-dial.
        const int dials_before = fake_ws::connect_count();
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return down.count() >= 1; }, 5s), "the first departure reported");
        const int after_first = down.count();
        check(fake_ws::sweep_until(
                  *link, [&] { return fake_ws::connect_count() > dials_before; }, 5s),
              "the link re-dialed");
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return down.count() > after_first; }, 5s),
              "the SECOND connection's death reported too");
    }
    check_drained();
}

// ---------------------------------------------------------------------------
// 3a — the ARRIVAL half: every reconnect is one up, between two downs (#2835).
// ---------------------------------------------------------------------------
void test_reconnect_reports_up() {
    std::printf("#2835 every reconnect is one up, never two downs in a row:\n");
    fake_ws::reset();
    {
        auto link = tr::mem::make_poly<tr::net::esp_ws_client_link_t>(
            tr::mem::net_source(), "127.0.0.1", 8080,
            tr::net::esp_ws_client_config_t{.rx_bytes = kBufBytes, .tx_bytes = kBufBytes});
        // Installed before the dial, not after `link_up()`: the recv thread publishes
        // `connected_` before it reports the up, so a log installed on `link_up()` may or
        // may not see the first up (#3045).
        edge_log_t log(*link);
        link->start_receiving();
        check(wait_until([&] { return log.seq() == "U"; }, 2s), "the first connect is one up");
        const int dials_before = fake_ws::connect_count();
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return log.seq() == "UD"; }, 5s), "the peer CLOSE is one down");
        check(fake_ws::sweep_until(
                  *link, [&] { return fake_ws::connect_count() > dials_before; }, 5s),
              "the link re-dialed");
        check(wait_until([&] { return log.seq() == "UDU"; }, 5s),
              "the reconnect is one up, and link_up() agrees");
        const int dials_second = fake_ws::connect_count();
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return log.seq() == "UDUD"; }, 5s),
              "the second connection's death is one down after that up");
        check(fake_ws::sweep_until(
                  *link, [&] { return fake_ws::connect_count() > dials_second; }, 5s),
              "the link re-dialed again");
        check(wait_until([&] { return log.seq() == "UDUDU"; }, 5s), "and came up again: one up");
        std::printf("  edges: %s\n", log.seq().c_str());
        link.reset();  // before the log, which its recv thread reports to
    }
    check_drained();
}

// ---------------------------------------------------------------------------
// 3b — COUNTING: the send side's drops and their last cause outlive a connection (#2788).
// ---------------------------------------------------------------------------
/** @brief The link's `dropped_tx_cause` noun as its `kind_stats()` publishes it, or `-1` when
 *         that is not its one noun (#2788). */
std::uint64_t cause_noun(const tr::net::transport_t& link) {
    tr::graph::stats_block_t out;
    link.kind_stats(out);
    return out.count == 1 && out.members[0].noun == "dropped_tx_cause" ? out.members[0].value
                                                                       : std::uint64_t(-1);
}

void test_drops_survive_a_reconnect() {
    std::printf("#2788 the drop count and its last cause survive a reconnect:\n");
    fake_ws::reset();
    using tr::net::drop_cause_t;
    {
        auto link = dialed_link();
        const std::vector<std::byte> big(kBufBytes + 1, std::byte{0x22});
        link->send(std::span<const std::byte>(big));
        tr::net::transport_drop_stats_t d = link->drop_stats();
        check(d.dropped_tx == 1 && cause_noun(*link) == std::uint64_t(drop_cause_t::OVERSIZE),
              "a frame past tx_bytes is counted, cause OVERSIZE");
        const int dials_before = fake_ws::connect_count();
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return !link->link_up(); }, 5s), "the peer's CLOSE took it down");
        const std::vector<std::byte> small(8, std::byte{0x11});
        link->send(std::span<const std::byte>(small));
        d = link->drop_stats();
        check(d.dropped_tx == 2 && cause_noun(*link) == std::uint64_t(drop_cause_t::LINK_DOWN),
              "a send to the down link is counted, cause LINK_DOWN");
        check(fake_ws::sweep_until(
                  *link, [&] { return fake_ws::connect_count() > dials_before && link->link_up(); },
                  5s),
              "the link re-dialed and came up");
        d = link->drop_stats();
        check(d.dropped_tx == 2 && cause_noun(*link) == std::uint64_t(drop_cause_t::LINK_DOWN) &&
                  link->stats().c.tx_drops == 2,
              "and the new connection kept both the count and the cause");
    }
    check_drained();
}

// ---------------------------------------------------------------------------
// 4 — REPORTING: a LOCAL teardown is not a peer departure.
// ---------------------------------------------------------------------------
void test_destructor_reports_nothing() {
    std::printf("#957 a local teardown reports no departure:\n");
    fake_ws::reset();
    down_counter_t down;
    {
        auto link = dialed_link();
        link->set_link_state_notifier(&down_counter_t::fire, &down);
        check(link->link_up(), "the link is up before the teardown");
    }
    // Destroyed while CONNECTED: the destructor clears `connected_`, which is the same
    // state a dead peer leaves behind — the recv loop must tell them apart by `stop_`.
    check(down.count() == 0, "the destructor fired no departure (core's stop_ rule)");
    check_drained();
}

// ---------------------------------------------------------------------------
// 5 — REPORTING: a dial that never lands buries nothing.
// ---------------------------------------------------------------------------
void test_failed_dials_report_nothing() {
    std::printf("#957 a dial that never lands reports no departure:\n");
    fake_ws::reset();
    down_counter_t down;
    {
        fake_ws::fail_connects(true);
        auto link = tr::mem::make_poly<tr::net::esp_ws_client_link_t>(
            tr::mem::net_source(), "127.0.0.1", 8080,
            tr::net::esp_ws_client_config_t{.rx_bytes = kBufBytes, .tx_bytes = kBufBytes});
        link->set_link_state_notifier(&down_counter_t::fire, &down);
        link->start_receiving();
        check(fake_ws::sweep_until(
                  *link, [] { return fake_ws::connect_count() >= 2; }, 6s),
              "the link retried its dial at least twice");
        check(!link->ok(), "and never came up");
        check(!link->link_up(), "so neither answer is true — not even the liveness one (#1203)");
        check(down.count() == 0, "no departure was reported for a link that was never up");
    }
    fake_ws::fail_connects(false);
    check_drained();
}

// ---------------------------------------------------------------------------
// 6 — BACKOFF: a connection that produced nothing is a failed attempt (#1128).
// ---------------------------------------------------------------------------
/**
 * @brief A post-101 refusal must spend the reconnect backoff, not spin, and the backoff
 *        runs on the application's clock (#1128, #2337).
 *
 * The shipped failure: a server that accepts the upgrade and then closes — an admission
 * refusal, which can only be expressed after `101 Switching Protocols` — looked like a
 * successful connection that later dropped, so the loop re-dialed with NO delay. On a LAN
 * that is a dial every few milliseconds; on a single-core target it starved the idle task
 * and the board panic-rebooted, resuming the dial on the next boot.
 *
 * Since #2337 the link reads no clock: the backoff ends when the `now` passed to `sweep`
 * reaches one backoff past the first call that found it. So this case drives a fake clock
 * and pins the three edges: no re-dial before the deadline, however much wall time passes;
 * one re-dial at it; and `sweep` answering the deadline while it waits.
 */
void test_refused_connection_backs_off() {
    std::printf("#1128/#2337 a connection that delivered nothing backs off on the app's now:\n");
    fake_ws::reset();
    {
        auto link = dialed_link();
        const std::uint64_t backoff = static_cast<std::uint64_t>(
            tr::net::esp_ws_client_link_t::timing().reconnect_backoff_ms);
        const int dials_before = fake_ws::connect_count();
        // The refusal: the peer closes without ever having sent a message.
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return !link->link_up() && fake_ws::live_handles() == 0; }, 5s),
              "the peer's close took the link down");
        // Let the recv thread reach the backoff; sweeping before it does stamps nothing.
        std::this_thread::sleep_for(100ms);
        constexpr std::uint64_t t0 = 1000;
        check(link->sweep(t0, t0) == t0 + backoff,
              "the first sweep stamps the backoff's end and answers it");
        check(link->sweep(t0 + backoff - 1, t0) == t0 + backoff,
              "a sweep short of it answers the same end");
        std::this_thread::sleep_for(300ms);
        check(fake_ws::connect_count() == dials_before,
              "no re-dial before the app's clock passes the backoff, whatever the wall clock");
        (void)link->sweep(t0 + backoff, t0);
        check(wait_until([&] { return fake_ws::connect_count() > dials_before; }, 5s),
              "a sweep at the backoff's end starts the re-dial");
        check(wait_until([&] { return link->link_up(); }, 5s), "and the link came back up");
        check(link->sweep(t0 + backoff + 1, t0) == 0, "an up link answers 0");
    }
    check_drained();
}

/**
 * @brief With no app clock, a backed-off link re-dials on its next send, and on nothing
 *        else: it never spins (#2337).
 */
void test_unclocked_backoff_ends_on_a_send() {
    std::printf("#2337 without sweep, a send ends the backoff, and nothing else does:\n");
    fake_ws::reset();
    {
        auto link = dialed_link();
        const int dials_before = fake_ws::connect_count();
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return !link->link_up() && fake_ws::live_handles() == 0; }, 5s),
              "the peer's close took the link down");
        std::this_thread::sleep_for(500ms);
        check(fake_ws::connect_count() == dials_before,
              "with no sweep and no send it stays parked: no re-dial, no spin");
        const std::byte frame[1] = {std::byte{1}};
        link->send(std::span<const std::byte>(frame));
        check(wait_until([&] { return fake_ws::connect_count() > dials_before; }, 5s),
              "a send on the down link starts one re-dial");
    }
    check_drained();
}

/**
 * @brief The other side of the same condition: a WORKING link still re-dials at once.
 *
 * Without this case the suite would pass just as happily for "back off unconditionally on
 * every re-dial", which is the crude fix #1128 explicitly ranks last — it would add 1.5 s
 * of blackout to every transient network blip on a healthy link. What makes the backoff
 * correct is that it is CONDITIONAL, so the condition is what gets measured.
 */
void test_productive_connection_redials_at_once() {
    std::printf("#1128 a connection that delivered a message re-dials immediately:\n");
    fake_ws::reset();
    {
        auto link = dialed_link();
        // One complete inbound message: this connection is now proven admitted.
        fake_ws::push_frames(
            {fake_ws::make_frame(tr::net::ws::opcode_t::BINARY, /*fin=*/true, /*len=*/8,
                                 /*seed=*/0x42)});
        const int dials_before = fake_ws::connect_count();
        const auto closed_at = std::chrono::steady_clock::now();
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return fake_ws::connect_count() > dials_before; }, 5s),
              "the link re-dialed after the drop");
        const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - closed_at)
                             .count();
        std::printf("       re-dial gap: %lld ms\n", static_cast<long long>(gap));
        check(gap < 1000, "and it did NOT pay the backoff — the retry is still immediate");
    }
    check_drained();
}

// ---------------------------------------------------------------------------
// 7 — THE CONTRACT: ok() is the came-up latch, link_up() is the liveness (#1203).
// ---------------------------------------------------------------------------
/**
 * @brief A peer death must move `link_up()` and leave `ok()` alone.
 *
 * The shipped defect: this link answered live state from `ok()` and inherited the base
 * `link_up()` (`true`, the connectionless/multi-peer default), so it had TWO liveness
 * answers — one of them permanently wrong — and NO came-up answer. That is the exact
 * inverse of the tree-wide ruling #1059 made for the core transports, and the mirror of
 * the core client's own regression case (`core/tests/ws_transport_test.cpp`,
 * `test_client_link_up_clears_on_peer_close`).
 *
 * Driven through a REAL teardown — the peer sends an RFC 6455 CLOSE and the recv loop's
 * one drop path runs — rather than by poking state, and the down window is the #1128
 * backoff (this connection delivered nothing), so the observation is not a race against
 * an immediate re-dial. Non-vacuous in both directions: pre-fix the `link_up()` line
 * fails (the base default never goes false) and the `ok()` line fails too (it tracked
 * `connected_`).
 */
void test_ok_latches_while_link_up_flips() {
    std::printf("#1203 a peer death moves link_up(), not ok():\n");
    fake_ws::reset();
    {
        auto link = dialed_link();
        check(link->ok(), "ok() reports the handshake landed");
        check(link->link_up(), "and link_up() reports the connection standing");
        check(link->stats().up, "the stats snapshot agrees the link is up");
        fake_ws::push_frames({close_frame()});
        check(wait_until([&] { return !link->link_up(); }, 5s),
              "after the peer CLOSE, link_up() reports the link DOWN");
        check(link->ok(), "while ok() keeps the came-up fact — it never reverts");
        check(!link->stats().up, "and the stats snapshot is liveness, so it went down too");
        // The latch survives the recovery too: coming back up cannot make a latched fact
        // any truer, and the two must not re-converge into one answer.
        check(fake_ws::sweep_until(
                  *link, [&] { return link->link_up(); }, 5s),
              "the link re-dialed on the app's clock and came back");
        check(link->ok(), "and ok() is still true across the whole cycle");
    }
    check_drained();
}

}  // namespace

/**
 * @brief The link's socket-option seam, interposed (`-Wl,--wrap=setsockopt` on this
 *        target).
 *
 * Only the descriptor NUMBER the fake handed out is this suite's business; anything else
 * in the binary goes to the real syscall, on the same rule the httpd suites' `__wrap_send`
 * follows. Nothing is opened here and nothing reaches the kernel for @ref kFakeFd — the
 * call is recorded and answered 0, which is exactly what a stack that accepts the option
 * does.
 */
extern "C" int __real_setsockopt(int fd, int level, int optname, const void* val, socklen_t len);
extern "C" int __wrap_setsockopt(int fd, int level, int optname, const void* val, socklen_t len) {
    if (fd != kFakeFd) return __real_setsockopt(fd, level, optname, val, len);
    int value = 0;
    if (val != nullptr && len >= static_cast<socklen_t>(sizeof(int)))
        std::memcpy(&value, val, sizeof(int));
    const std::lock_guard<std::mutex> lk(g_opt_m);
    g_opts.push_back(opt_call_t{level, optname, value});
    return 0;
}

int main() {
    std::printf("esp_ws_client_link peer-death suite (#957):\n");
    test_dial_arms_keepalive();
    test_peer_close_reports_down();
    test_second_death_reports_again();
    test_reconnect_reports_up();
    test_drops_survive_a_reconnect();
    test_destructor_reports_nothing();
    test_failed_dials_report_nothing();
    test_refused_connection_backs_off();
    test_unclocked_backoff_ends_on_a_send();
    test_productive_connection_redials_at_once();
    test_ok_latches_while_link_up_flips();
    // Defensive: `main` must never return under a detached orphan still inside the fake,
    // whose static state is destroyed on the way out (#1456).
    check_drained();
    if (g_failures != 0) {
        std::printf("FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
