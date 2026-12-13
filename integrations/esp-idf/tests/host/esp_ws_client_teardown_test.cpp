/**
 * @file
 * @brief #952 + #1058 — the WS *client* link's BOUNDED-BLOCKING discipline: what a send
 *        may cost, what a teardown may cost, and who may still be inside the transport
 *        when the handles are destroyed.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Same construction as the #900/#901 receive-path suite next to it: the REAL chip
 * translation unit (`integrations/esp-idf/libtracer/esp_ws_client_link.cpp`) compiled
 * against a host fake of `tcp_transport` (fake_esp_transport.hpp). That suite scripts
 * the fake's inbound frames; this one scripts its BLOCKING — a dial that hangs, a dial
 * that fails, a write that parks — because every defect here is a wait nobody bounded.
 * No socket is opened at any layer (#947).
 *
 * The three defects, all on one seam (`write_m_` and `stop_` were treated as if the
 * operations under them were prompt):
 *
 *   1. `send()` held `write_m_` across up to 3 x 4000 ms of transport I/O. IDF's
 *      `_ws_write` spends the caller's timeout on a poll, then the header write, then
 *      the payload write, so the literal was a 12 s stall against a 5 s task watchdog —
 *      a panic, not a dropped frame. `write_m_` is also the recv thread's read
 *      serializer, so a stalled link could not even re-dial itself.
 *   2. `stop_` was read once per loop turn and by nothing inside the turn: the 1.5 s
 *      reconnect backoff was a plain `sleep_for`, so the destructor's join waited out
 *      the full backoff of exactly the unreachable peer a re-dial exists for.
 *   3. The destructor destroyed the transport handles with `write_m_` held NOWHERE, on
 *      the premise that the joined recv thread was the only handle user — which the
 *      header's own contract contradicts ("`send()` may be called from ANY task"). A
 *      sender queued behind a stalled write woke up owning a destroyed handle.
 *
 * What makes defect 3 observable rather than a code reading: the fake tracks handle
 * LIVENESS, and its parked write re-checks it on the way out. The real
 * `esp_transport_write` dereferences the handle throughout the call, so a handle
 * destroyed while a writer is inside it is a use-after-free even though the pointer was
 * live on entry — `fake_ws::handle_misuse()` counts exactly that, plus every call made
 * on a null or already-destroyed handle.
 *
 * A fourth case guards the seam the FIX itself has to respect: the transport handles are
 * published by the `connected_` release store, not by the send serializer, because the
 * recv thread rebuilds them on every re-dial holding no lock. A sender that reads a
 * handle ahead of that acquire gate races the rebuild whatever lock it holds — so that
 * case drives sends straight through a failing-dial cycle, for the `tsan` leg to judge.
 *
 * #1058 adds the residual #952 deliberately left standing: a teardown that lands MID-DIAL.
 * `esp_transport_connect` takes no cancellation — that is IDF's documented surface, not a
 * guess — so the dial cannot be stopped, and the ruling is to stop CHARGING the destroying
 * task for it. Four cases hold the resulting contract, all on the fake's now-resolvable
 * hung dial (`fake_ws::release_connects`) and its per-handle liveness registry: the
 * destroying task pays no dial bound and a fresh link is admitted at once while the orphan
 * is still in flight; an orphan that resolves SUCCESS closes and releases; one that
 * resolves FAILURE releases; and neither side of a teardown/resolution race releases twice.
 * `fake_ws::live_handles()` is the release oracle and `fake_ws::handle_misuse()` the
 * double-release one. Every case DRAINS before it returns, which is not tidiness: a
 * condemned dial's recv thread is DETACHED, so one still running at process exit is a
 * crash under ASan/TSan and a leak under LSan.
 *
 * What this suite does NOT claim: that a `send()` STARTING after the destructor has
 * returned is safe, nor that one which entered `send()` but has not yet raised the
 * in-flight tally is. The tally is the boundary the destructor drains, and no barrier
 * inside an object can draw it earlier — the embedder owns the link's lifetime against
 * its own callers.
 */

#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "fake_esp_transport.hpp"
#include "gated_source.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_poly_ptr.hpp"
#include "libtracer/wait.hpp"
#include "libtracer/ws.hpp"
#include "libtracer_esp/esp_ws_client_link.hpp"
#include "link_teardown_table.hpp"

namespace {

using namespace std::chrono_literals;
using tr::net::esp_ws_client_link_t;

/** @brief Failed-check counter; main() turns it into the exit status. */
int g_failures = 0;

/** @brief Record one assertion's verdict. */
void check(bool ok, std::string_view what) {
    std::printf("  [%s] %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

/** @brief Record a verdict that also reports the two numbers that decided it. */
void check_le(long long got, long long ceiling, std::string_view what) {
    const bool ok = got <= ceiling;
    std::printf("  [%s] %.*s (got %lld, ceiling %lld)\n", ok ? "PASS" : "FAIL",
                static_cast<int>(what.size()), what.data(), got, ceiling);
    if (!ok) ++g_failures;
}

/** @brief Record a verdict that reports the millisecond reading behind it. */
void check_under_ms(long long got, long long ceiling, std::string_view what) {
    const bool ok = got < ceiling;
    std::printf("  [%s] %.*s (took %lld ms, ceiling %lld ms)\n", ok ? "PASS" : "FAIL",
                static_cast<int>(what.size()), what.data(), got, ceiling);
    if (!ok) ++g_failures;
}

/** @brief Milliseconds since @p start, as a plain integer. */
long long ms_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 start)
        .count();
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
 * @brief The watchdog window the HOST build derives its bounds from, milliseconds.
 *
 * `esp_ws_client_link.cpp` reads `CONFIG_ESP_TASK_WDT_TIMEOUT_S` when sdkconfig.h
 * defines it and falls back to IDF's own Kconfig default otherwise. There is no
 * sdkconfig on the host, so this build takes the fallback — five seconds. The same
 * fallback `twai_link.cpp` and `httpd_ws_link.cpp` take in their host suites.
 */
constexpr long long kHostWdtMs = 5000;

/** @brief Rx/tx buffer size every case here builds its link with. */
constexpr std::size_t kBufBytes = 256;

/** @brief The opening handshake's ONE esp_transport_write on the TCP parent spends the write
 *         timeout on two legs: the poll and the send (`tcp_write`). A frame never waits
 *         (#2787). */
constexpr long long kIdfWriteLegs = 2;

/** @brief A small outbound frame — the size of the control TLVs this link carries. */
std::vector<std::byte> payload() {
    std::vector<std::byte> f;
    for (int i = 0; i < 8; ++i) f.push_back(static_cast<std::byte>(0xB0 + i));
    return f;
}

/** @brief Build a link on the fake, WITHOUT asserting anything — the quiet half of
 *         @ref dialing_link, for the 50-iteration race case whose per-turn verdicts
 *         would otherwise bury the report. */
tr::mem::poly_ptr_t<esp_ws_client_link_t> quiet_link() {
    auto link = tr::mem::make_poly<esp_ws_client_link_t>(
        tr::mem::net_source(), "127.0.0.1", 8080,
        tr::net::esp_ws_client_config_t{.rx_bytes = kBufBytes, .tx_bytes = kBufBytes});
    link->start_receiving();
    return link;
}

/** @brief Build a link on the fake and wait for its first dial. */
tr::mem::poly_ptr_t<esp_ws_client_link_t> dialing_link() {
    auto link = quiet_link();
    check(wait_until([] { return fake_ws::connect_count() >= 1; }, 2s), "the link dialed");
    return link;
}

/**
 * @brief Wait for the fake to hold NO transport handle and NO parked dialer.
 *
 * Every case that orphans a dial must end here, and not as tidiness: the orphaned recv
 * thread is DETACHED, so a case that returns while it is still inside the transport
 * leaves a running thread at process exit (a crash under ASan/TSan) and an unreleased
 * transport pair (a leak under LSan). It is also the release oracle itself — "the bound
 * was released exactly once" is `live_handles() == 0` with `handle_misuse() == 0`.
 *
 * The wait itself now lives on the fake (`fake_ws::wait_drained`, #1456) so the other
 * client suites — which had the same exposure and none of the drain — share it.
 */
bool drained_fake(std::chrono::milliseconds limit = 5s) { return fake_ws::wait_drained(limit); }

/** @brief Build a link with a @p tx_bytes send ceiling and wait for it to come up. */
tr::mem::poly_ptr_t<esp_ws_client_link_t> up_link_tx(std::size_t tx_bytes) {
    auto link = tr::mem::make_poly<esp_ws_client_link_t>(
        tr::mem::net_source(), "127.0.0.1", 8080,
        tr::net::esp_ws_client_config_t{.rx_bytes = kBufBytes, .tx_bytes = tx_bytes});
    link->start_receiving();
    check(wait_until([&] { return link->link_up(); }, 2s), "the link came up");
    return link;
}

/**
 * @brief The headline (defect 3, #2787): a peer that stopped reading parks no sender, and
 *        teardown neither waits on one nor destroys the handles under it.
 *
 * Two senders against a peer whose TCP window is full. Pre-#952 the destructor destroyed the
 * handles under a sender still inside the transport; until #2787 the first sender sat in the
 * write for a whole write budget and the connection was torn down when it expired. Now each
 * write is one `send()` with `MSG_DONTWAIT`: both senders return at once, the link stays up,
 * and a teardown has nothing to wait out. A writer that IS inside the transport at teardown
 * is the next case's (`fake_ws::pin_writes`).
 */
void test_teardown_does_not_destroy_handles_under_a_sender() {
    std::printf("a full peer window parks no sender, and teardown touches no handle:\n");
    fake_ws::reset();
    fake_ws::hold_writes(true);

    auto link = dialing_link();
    check(wait_until([&] { return link->link_up(); }, 2s), "and came up connected");
    const std::vector<std::byte> frame = payload();

    // The senders hold the LINK, never the owning unique_ptr: `link.reset()` writes that
    // smart pointer's stored address while a `link->` in a sender thread would be reading
    // it, which is a race on the test's own bookkeeping (the #962 suite hit exactly this
    // under TSan). The link object itself is safe to hold — that is the contract staged.
    esp_ws_client_link_t* const under_test = link.get();

    std::atomic<int> returned{0};
    std::thread a([&] {
        under_test->send(frame);
        returned.fetch_add(1);
    });
    std::thread b([&] {
        under_test->send(frame);
        returned.fetch_add(1);
    });
    check(wait_until([&] { return returned.load() == 2; }, 1s),
          "both senders returned with the window full");
    check(fake_ws::writers_inside() == 0, "and neither is inside the transport");
    check(fake_ws::last_send_flags() >= 0 && (fake_ws::last_send_flags() & MSG_DONTWAIT) != 0,
          "every frame write is non-blocking");
    check(under_test->link_up() && fake_ws::connect_count() == 1, "the connection stayed up");

    const auto start = std::chrono::steady_clock::now();
    link.reset();
    const long long elapsed = ms_since(start);
    a.join();
    b.join();

    std::printf("       teardown %lld ms\n", elapsed);
    check(fake_ws::handle_misuse() == 0,
          "and no operation touched a destroyed, foreign or null handle");
    check(fake_ws::frames_written() == 0, "nothing reached a peer that was not reading");
    check_under_ms(elapsed, kHostWdtMs / 4, "and teardown had no write to wait out");
}

/**
 * @brief The drain waits on the tally, and the LAST of several senders is what wakes it
 *        (#2338).
 *
 * One sender is parked inside the transport and three more queue behind it on the send
 * serializer, so the tally is at four when the destructor sets its waiting bit. The
 * destructor runs on its own thread, and every oracle is the fake's, never a sender's own
 * bookkeeping: a sender records nothing between the tally drop that releases the drain and
 * its return from `send()`, so a stamp taken after that return could land after the
 * destructor's for no fault of the link.
 *
 * - While the parked write is still inside the transport, the destructor has not returned.
 *   The fake pins that write until the test releases it (`fake_ws::pin_writes`), so it is
 *   still parked whatever the link's own write bound is and however slow the runner.
 * - When the destructor returns, no write is inside the transport, and the queued three
 *   left without one.
 * - None of the four touches freed state. The fake counts handle misuse; a queued sender
 *   still on the serializer when the destructor returned would lock a destroyed mutex,
 *   which is what this suite's ASan and TSan legs report.
 */
void test_the_drain_wakes_on_the_last_sender_out() {
    std::printf("the drain wakes on the last sender out:\n");
    fake_ws::reset();
    fake_ws::pin_writes(true);  // parked until released below, past the link's bound

    auto link = dialing_link();
    check(wait_until([&] { return link->link_up(); }, 2s), "and came up connected");
    const std::vector<std::byte> frame = payload();
    esp_ws_client_link_t* const under_test = link.get();  // see the headline case

    constexpr int kSenders = 4;
    std::vector<std::thread> senders;
    senders.emplace_back([&] { under_test->send(frame); });
    check(wait_until([] { return fake_ws::writers_inside() >= 1; }, 2s),
          "the first sender is parked inside the transport");
    for (int i = 1; i < kSenders; ++i) senders.emplace_back([&] { under_test->send(frame); });
    // Placed by time, pinned by what the fake did not see (as in the headline case).
    std::this_thread::sleep_for(50ms);
    check(fake_ws::writes_started() == 1, "the other three are queued, not in the transport");

    std::atomic<bool> returned{false};
    std::atomic<int> inside_at_return{-1};
    std::thread destroyer([&] {
        link.reset();
        inside_at_return.store(fake_ws::writers_inside(), std::memory_order_relaxed);
        returned.store(true, std::memory_order_release);
    });
    // The write is pinned, so it is inside the transport for certain; the wait only gives
    // a destructor that wrongly returns the time to do it.
    std::this_thread::sleep_for(100ms);
    check(fake_ws::writers_inside() == 1, "the parked write is still inside the transport");
    check(!returned.load(std::memory_order_acquire),
          "and the destructor has not returned under it");

    fake_ws::pin_writes(false);  // the write gives up, as its bound would have
    destroyer.join();
    for (std::thread& t : senders) t.join();
    check(inside_at_return.load(std::memory_order_relaxed) == 0,
          "at the destructor's return no write was inside the transport");
    check(fake_ws::writes_started() == 1, "the queued three left without writing");
    check(fake_ws::handle_misuse() == 0, "and no operation touched a destroyed handle");
}

/**
 * @brief Defect 2: the reconnect backoff is a bound, not a sentence.
 *
 * With every dial failing, the recv thread spends its life in the backoff. Pre-fix that
 * was `sleep_for(1500)`, which the destructor's join inherited whole — on exactly the
 * unreachable peer a re-dial exists to recover from. Since #2337 the backoff is untimed,
 * so this case is also what shows teardown still ends one at once.
 */
void test_teardown_does_not_wait_out_the_reconnect_backoff() {
    std::printf("teardown does not wait out the reconnect backoff:\n");
    fake_ws::reset();
    fake_ws::fail_connects(true);

    auto link = dialing_link();
    check(!link->link_up(), "the dial failed, so the link is down and backing off");
    check(!link->ok(), "and it never came up (#1203: ok() is the came-up latch)");

    const auto start = std::chrono::steady_clock::now();
    link.reset();
    const long long elapsed = ms_since(start);

    // The recv thread enters the backoff immediately after the failed dial. Since #2337 the
    // backoff has no timeout at all (only the app's clock or a send ends it), so a
    // destructor that did not wake it would never return.
    check_under_ms(elapsed, 500, "the destructor ended the pending backoff at once");
    check(fake_ws::handle_misuse() == 0, "and nothing touched a destroyed handle on the way out");
}

/**
 * @brief #1058 (a): a teardown that lands mid-dial charges the destroying task NOTHING,
 *        and the next link's dial is admitted while the orphan is still in flight.
 *
 * The residual #952 left, and the one this case now denies. `esp_transport_connect` takes
 * no cancellation — that is the documented IDF contract, not a guess — so the dial itself
 * cannot be stopped. What CAN be stopped is charging the destroying task for it: the
 * destructor condemns the in-flight dial and DETACHES the recv thread instead of joining
 * it, and the orphaned dial releases its own transport pair when it eventually resolves.
 *
 * The ceiling is DERIVED from the link's own published policy (`timing().poll_ms`, the
 * knob that genuinely bounds a teardown now) plus slack for a loaded runner — never a
 * literal, and never the dial bound. Against the pre-fix TU this case reads one whole
 * `timing().dial_timeout_ms` (2500 ms at the host's 5 s watchdog fallback) and FAILS.
 *
 * The second half is invariant 2 of the ruling: dial admission is per-link and lives in
 * the link's own slot, so nothing anywhere holds a bound on the orphan's account — a link
 * constructed during the orphan's wait dials AT ONCE (`connect_count()` 1 -> 2 while
 * `dialers_inside()` still counts the orphan).
 */
void test_a_teardown_that_lands_mid_dial_costs_no_dial_bound() {
    std::printf("a teardown that lands mid-dial costs no dial bound:\n");
    fake_ws::reset();
    fake_ws::hang_connects(true);

    auto link = dialing_link();
    const esp_ws_client_link_t::timing_t t = esp_ws_client_link_t::timing();
    std::printf("       the dial asked for %d ms\n", fake_ws::last_connect_timeout_ms());

    const auto start = std::chrono::steady_clock::now();
    link.reset();
    const long long elapsed = ms_since(start);

    // Derived, both of them: the dominant teardown term is now one poll turn (the recv
    // thread's stop-observation cadence), and 50 ms is runner slack, not policy.
    check_under_ms(elapsed, t.poll_ms + 50,
                   "the destroying task paid a poll turn, not a dial bound");
    check_under_ms(elapsed, t.dial_timeout_ms / 4,
                   "not a quarter of the dial bound it used to inherit either");
    check(fake_ws::dialers_inside() >= 1,
          "while the orphaned dial is still inside esp_transport_connect, as it must be");

    // Invariant 2: a NEW link dials immediately — nothing is held on the orphan's account.
    auto second = quiet_link();
    check(wait_until([] { return fake_ws::connect_count() >= 2; }, 2s),
          "a link constructed during the orphan's wait was admitted at once");
    std::printf("       %d dial(s) entered, %d still parked inside the transport\n",
                fake_ws::connect_count(), fake_ws::dialers_inside());
    check(fake_ws::dialers_inside() >= 1, "with the orphan's dial still unresolved");

    // The two numbers this case exists to produce, in the form #183's readiness checklist
    // carries them. Derived from the link's own published policy, so they follow the
    // watchdog rather than a literal written here.
    const long long write_budget = static_cast<long long>(t.write_timeout_ms) * kIdfWriteLegs;
    std::printf(
        "       #183: worst-case teardown %lld ms -> %lld ms (dial+write -> poll+write);"
        " mid-dial %d ms -> %lld ms\n",
        t.dial_timeout_ms + write_budget, t.poll_ms + write_budget, t.dial_timeout_ms, elapsed);

    fake_ws::release_connects(/*succeed=*/true);
    second.reset();
    check(drained_fake(), "and both the orphan and the live link released their pairs");
    check(fake_ws::handle_misuse() == 0, "with no operation on a destroyed or foreign handle");
}

/**
 * @brief #1058 (b): an orphaned dial that resolves SUCCESS closes and releases, once.
 *
 * Invariant 1's first arm. The blocking call still runs to completion — we only fix who
 * pays — so when it comes back holding a connected transport pair belonging to a link
 * that no longer exists, that pair must be CLOSED (there is a socket on the peer's side
 * of it) and destroyed, exactly once. `close_count()` is the "closed, not merely
 * destroyed" oracle; `live_handles()` is the release oracle; `handle_misuse()` is the
 * double-release oracle.
 */
void test_an_orphaned_dial_that_succeeds_closes_and_releases_once() {
    std::printf("an orphaned dial that resolves SUCCESS closes and releases once:\n");
    fake_ws::reset();
    fake_ws::hang_connects(true);

    auto link = dialing_link();
    const int closes_before = fake_ws::close_count();
    link.reset();

    check(fake_ws::dialers_inside() == 1, "the dial outlived its link, still in flight");
    check(fake_ws::live_handles() == 1, "still holding the transport it built");

    fake_ws::release_connects(/*succeed=*/true);
    check(drained_fake(), "and released it the moment the handshake resolved");
    std::printf("       %d close(s) on the way out, %d handle(s) still live\n",
                fake_ws::close_count() - closes_before, fake_ws::live_handles());
    check(fake_ws::close_count() > closes_before, "closing the connection it had just made");
    check(fake_ws::handle_misuse() == 0, "exactly once — nothing was released twice");
}

/**
 * @brief #1058 (c): an orphaned dial that resolves FAILURE releases, once.
 *
 * Invariant 1's second arm, and the common case on silicon: the peer was unreachable all
 * along and the dial comes back with the bound spent. Same release, same oracle.
 */
void test_an_orphaned_dial_that_fails_releases_once() {
    std::printf("an orphaned dial that resolves FAILURE releases once:\n");
    fake_ws::reset();
    fake_ws::hang_connects(true);

    auto link = dialing_link();
    link.reset();
    check(fake_ws::live_handles() == 1, "the orphaned dial holds the transport it built");

    fake_ws::release_connects(/*succeed=*/false);
    check(drained_fake(), "and released it when the dial failed");
    check(fake_ws::handle_misuse() == 0, "exactly once — nothing was released twice");
}

/**
 * @brief #1058 (d): teardown RACING the dial's resolution releases exactly once, always.
 *
 * The two sides decide the same thing — who owns the transport pair — from two threads,
 * so the case that matters is the one where they decide it at the same instant. Either
 * the condemn wins (the orphan releases the pair) or the resolve wins (the link adopts it
 * and the ordinary destructor releases it), and there is no interleaving in which both do
 * or neither does. `handle_misuse()` counts the "both" (a second destroy on a dead
 * handle); the drain catches the "neither".
 *
 * Fifty turns, and BOTH arms are covered on purpose rather than left to the scheduler:
 * a free-running race is won by the condemn essentially every time (the destructor needs
 * two uncontended mutex acquires; the resolve needs a parked thread to be woken first), so
 * the odd turns settle the resolution FIRST — waited for on an observable, never slept
 * for — and tear down a link that adopted its pair the ordinary way. The even turns are the
 * genuine race. The outcome the dial resolves to alternates too, since success and failure
 * release along different paths.
 */
void test_teardown_racing_the_dials_resolution_releases_once() {
    std::printf("teardown racing the dial's resolution releases exactly once:\n");
    int no_dial = 0, not_drained = 0, misused = 0, adopted = 0, raced = 0;
    constexpr int kTurns = 50;
    for (int i = 0; i < kTurns; ++i) {
        fake_ws::reset();
        fake_ws::hang_connects(true);
        auto link = quiet_link();
        if (!wait_until([] { return fake_ws::connect_count() >= 1; }, 2s)) ++no_dial;
        if (i % 2 == 0) {
            // The resolution is issued from a FOREIGN thread while the destructor runs, so
            // the interleaving is the scheduler's, not the test's.
            std::thread resolver([i] { fake_ws::release_connects(i % 4 == 0); });
            link.reset();
            resolver.join();
            ++raced;
        } else {
            // The other arm: the dial resolves BEFORE the teardown, so the link adopts the
            // pair and the ordinary destructor releases it. Waited for on the link's own
            // came-up latch — the fact that says the resolve landed — because a sleep here
            // would be a guess at the same thing.
            fake_ws::release_connects(/*succeed=*/true);
            if (wait_until([&] { return link->ok(); }, 2s)) ++adopted;
            link.reset();
        }
        if (!drained_fake()) ++not_drained;
        if (fake_ws::handle_misuse() != 0) ++misused;
    }
    std::printf(
        "       %d turns (%d raced, %d resolved-then-torn-down): %d without a dial, %d that"
        " did not drain, %d with misuse\n",
        kTurns, raced, adopted, no_dial, not_drained, misused);
    check(no_dial == 0, "every turn got its dial in flight before the teardown");
    check(adopted == kTurns / 2, "every resolve-first turn was adopted by its link");
    check(not_drained == 0, "every turn released the transport pair");
    check(misused == 0, "and no turn released one twice, on either side of the race");
}

/**
 * @brief The handle read is behind the `connected_` GATE, not merely behind the mutex.
 *
 * With every dial failing, the recv thread lives in `connect_once()`: it destroys and
 * rewrites `ws_`/`tcp_` on every turn holding NO lock, and `connected_` stays false the
 * whole time — so no release/acquire edge ever forms between that rewrite and a sender.
 * A `send()` that reads the handle AHEAD of the `connected_` acquire gate is therefore an
 * unsynchronised read of a live rewrite no matter what it holds `write_m_` for, because
 * the rewriting thread does not take `write_m_`. That is the same unsynchronised handle
 * read #952 is about, seen from the sender's side.
 *
 * This case drives exactly the interleaving a subscription push produces against an
 * unreachable peer: senders on foreign tasks calling into a link that is cycling failed
 * dials. TSan is the oracle for the ordering itself (this suite is in the ctest set the
 * `tsan` leg runs, and the read is reported against `connect_once`'s previous write even
 * when the two do not overlap in time — there is no edge either way). What the case pins
 * WITHOUT a sanitizer: the gate turns every sender back, so a down link admits nothing to
 * the transport at all, and nothing reaches a null or destroyed handle.
 */
void test_send_during_a_redial_reads_no_handle() {
    std::printf("a send during a re-dial reads no handle:\n");
    fake_ws::reset();
    fake_ws::fail_connects(true);  // the recv thread cycles connect_once() + backoff

    auto link = dialing_link();
    check(!link->link_up(), "the link is down and re-dialing");
    const int dials_before = fake_ws::connect_count();

    // Two foreign tasks pushing at a link that is rebuilding its handles underneath them.
    std::atomic<bool> run{true};
    std::atomic<int> sent{0};
    const std::vector<std::byte> frame = payload();
    esp_ws_client_link_t* const under_test = link.get();
    std::vector<std::thread> senders;
    for (int i = 0; i < 2; ++i) {
        senders.emplace_back([&] {
            while (run.load(std::memory_order_acquire)) {
                under_test->send(frame);
                sent.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::sleep_for(1ms);
            }
        });
    }
    // Run until the recv thread has rebuilt the handles at least twice MORE, so the
    // senders straddle real rewrites rather than a single quiet window. With no app clock,
    // each send ends the backoff (#2337), so this is quick; the ceiling only stops a wedged
    // run.
    const bool redialed =
        wait_until([&] { return fake_ws::connect_count() >= dials_before + 2; }, 12s);
    run.store(false, std::memory_order_release);
    for (std::thread& s : senders) s.join();

    const int dials = fake_ws::connect_count() - dials_before;
    std::printf("       %d sends across %d further dials\n", sent.load(std::memory_order_relaxed),
                dials);
    check(redialed && dials >= 2, "the handles were rebuilt under the senders, repeatedly");
    check(sent.load(std::memory_order_relaxed) > 0, "and the senders actually called send()");
    check(fake_ws::writes_started() == 0,
          "no send reached the transport while the link was down — the gate turned them back");
    check(fake_ws::handle_misuse() == 0, "and none touched a null or destroyed handle");
    link.reset();
}

/**
 * @brief Defect 1: both blocking bounds are derived from the task-watchdog period, and a
 *        frame's write has none at all (#2787).
 *
 * The numbers the link hands IDF are the whole observable — no wait has to be spent to
 * read them. Pre-fix they were bare literals: 4000 ms per write leg (12 s of stall on a
 * closed TCP window) and 5000 ms per dial, against a 5 s watchdog. The one bounded write
 * left is the opening handshake's; a frame is one `send()` with `MSG_DONTWAIT`.
 *
 * The ordinary send is the control: the re-check after the lock (`stop_`, then the
 * `connected_` gate) must not swallow a frame on a live link.
 */
void test_the_blocking_bounds_are_derived_from_the_watchdog() {
    std::printf("the blocking bounds are derived from the watchdog period:\n");
    fake_ws::reset();

    auto link = dialing_link();
    check(wait_until([&] { return link->link_up(); }, 2s), "and came up connected");

    const std::vector<std::byte> frame = payload();
    link->send(frame);

    const long long write_ms = fake_ws::last_write_timeout_ms();
    const long long dial_ms = fake_ws::last_connect_timeout_ms();
    std::printf("       handshake write %lld ms x %lld legs, dial %lld ms, watchdog %lld ms\n",
                write_ms, kIdfWriteLegs, dial_ms, kHostWdtMs);

    check(write_ms > 0 && dial_ms > 0, "both bounds are real waits, not zero");
    check_le(write_ms * kIdfWriteLegs, kHostWdtMs / 2,
             "the handshake's TOTAL write bound is at most half a watchdog window");
    check_le(dial_ms, kHostWdtMs / 2, "one dial is at most half a watchdog window");
    check_le(dial_ms + write_ms * kIdfWriteLegs, kHostWdtMs,
             "and a dial with its handshake write fits in one");
    check((fake_ws::last_send_flags() & MSG_DONTWAIT) != 0, "a frame's write never waits");

    check(fake_ws::last_write_payload() == frame,
          "the ordinary send still reached the transport, byte for byte");
    check(fake_ws::handle_misuse() == 0, "with no handle misuse anywhere in the case");
}

/**
 * @brief RFC 0028 slice 2 (#1619), #2787: a full peer window costs neither sender a wait,
 *        and what it held leaves, in order, once the peer reads again.
 *
 * Sender A's frame finds the window full: the socket takes nothing, the frame stays on the
 * wire and A returns. Sender B's turn tries A's frame first, finds the window still full and
 * leaves its own frame in its lane. Nobody waited, and the connection is up. The peer opens
 * its window and nothing more is sent: the recv thread's next poll turn writes A's frame and
 * then B's.
 */
void test_a_second_sender_does_not_wait_on_a_parked_write() {
    std::printf("a full peer window costs no sender a wait, and the frames leave later:\n");
    fake_ws::reset();
    fake_ws::hold_writes(true);

    auto link = dialing_link();
    check(wait_until([&] { return link->link_up(); }, 2s), "and came up connected");
    esp_ws_client_link_t* const under_test = link.get();

    const std::vector<std::byte> first = payload();
    std::vector<std::byte> second = payload();
    second[0] = std::byte{0x5A};

    const auto start = std::chrono::steady_clock::now();
    under_test->send(first);
    under_test->send(second);
    const long long took = ms_since(start);
    std::printf("       two sends took %lld ms\n", took);
    check_under_ms(took, 50, "both senders returned at once");
    check(fake_ws::writes_started() >= 2, "each tried the held frame, and B's frame queued");
    check(fake_ws::frames_written() == 0, "nothing reached the peer yet");
    check(under_test->stats().c.tx_drops == 0, "and nothing was lost");
    check(under_test->link_up() && fake_ws::connect_count() == 1, "the connection stayed up");

    // The peer reads again; nothing else is sent, so the recv thread's turn drains them.
    fake_ws::hold_writes(false);
    check(wait_until([] { return fake_ws::frames_written() == 2; }, 2s),
          "the held frame, then the queued one, left on the recv thread's turn");
    check(fake_ws::last_write_payload() == second, "byte for byte, and in admission order");
    check(fake_ws::handle_misuse() == 0, "with no handle misuse anywhere in the case");
    link.reset();
    check(drained_fake(), "and the link drained");
}

/**
 * @brief #2787, the ticket's acceptance: with the peer's window held full, the dialler's sends
 *        are counted drops and the link stays up; once the peer reads, it carries on.
 *
 * Until #2787 a write that overran its bound tore the connection down, losing every wire on
 * it (2-3 teardowns per 20 s under four busy followers). Now the frames past the lane's
 * depth are shed by its arm, counted in `tx_drops`, and nothing else happens.
 */
void test_a_full_window_is_counted_drops_not_a_teardown() {
    std::printf("#2787 a full window is counted drops, never a teardown:\n");
    fake_ws::reset();
    fake_ws::hold_writes(true);
    auto link = up_link_tx(16384);
    constexpr int kSends = 64;
    for (int i = 0; i < kSends; ++i) {
        std::vector<std::byte> f = payload();
        f[0] = static_cast<std::byte>(i);
        link->send(f);
    }
    const std::uint32_t drops = link->stats().c.tx_drops;
    std::printf("       %d sends, %u counted drops\n", kSends, static_cast<unsigned>(drops));
    check(drops > 0 && drops < static_cast<std::uint32_t>(kSends),
          "the sends past the lane's depth are counted drops");
    check(link->link_up() && fake_ws::connect_count() == 1, "and the link stayed up");
    check(fake_ws::frames_written() == 0, "nothing went out while the window was full");
    fake_ws::hold_writes(false);
    check(wait_until([&] { return fake_ws::frames_written() == kSends - static_cast<int>(drops); },
                     2s),
          "every frame not counted as a drop went out once the peer read again");
    std::vector<std::byte> last = payload();
    last[0] = static_cast<std::byte>(kSends - 1);
    check(fake_ws::last_write_payload() == last, "the newest frame last (drop-oldest)");
    check(fake_ws::connect_count() == 1 && fake_ws::handle_misuse() == 0,
          "on the same connection, with no handle misuse");
    link.reset();
    check(drained_fake(), "and the link drained");
}

/**
 * @brief #2787: a window with room for part of a frame never desyncs the stream, and a
 *        frame cut short on a connection that dies does not finish on the next one.
 */
void test_a_frame_cut_short_resumes_and_never_crosses_a_redial() {
    std::printf("#2787 a frame cut short resumes whole, and never on the next connection:\n");
    fake_ws::reset();
    auto link = up_link_tx(kBufBytes);
    std::vector<std::byte> big(100);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::byte>(i * 3 + 1);
    fake_ws::cap_writes(40);  // the window takes 40 bytes per send
    link->send(big);
    check(fake_ws::frames_written() == 0, "the window took only part of the frame");
    check(wait_until([] { return fake_ws::frames_written() == 1; }, 5s),
          "the rest left over the recv thread's next turns");
    check(fake_ws::last_write_payload() == big, "and the peer read ONE whole frame");
    check(fake_ws::handle_misuse() == 0, "with no desync and no handle misuse");

    // Cut a frame short, then lose the connection before the rest goes.
    const int dials = fake_ws::connect_count();
    fake_ws::cap_writes(7);
    link->send(big);  // 7 bytes out, the rest held
    fake_ws::hold_writes(true);
    fake_ws::cap_writes(0);
    check(fake_ws::frames_written() == 1, "the second frame is cut short");
    fake_ws::push_frames({fake_ws::make_frame(tr::net::ws::opcode_t::CLOSE, true, 2, 0x03)});
    check(wait_until([&] { return !link->link_up(); }, 2s), "the peer closed the connection");
    fake_ws::hold_writes(false);
    check(fake_ws::sweep_until(
              *link, [&] { return fake_ws::connect_count() > dials && link->link_up(); }, 5s),
          "and the link re-dialed");
    std::vector<std::byte> after = payload();
    after[0] = std::byte{0x77};
    link->send(after);
    check(wait_until([&] { return fake_ws::last_write_payload() == after; }, 2s),
          "the new connection's first frame arrives whole");
    check(fake_ws::frames_written() == 2, "and nothing else of the old one arrived");
    check(fake_ws::handle_misuse() == 0, "nothing of the old frame reached the new stream");
    link.reset();
    check(drained_fake(), "and the link drained");
}

/**
 * @brief #2277: the frames waiting behind a held write are charged to `tx_bytes`.
 *
 * Sender A's frame finds the peer's window full and stays on the wire. Every later send
 * builds a frame that has to wait, and each waiting frame is a private masked copy, so a peer
 * that never drains could pin one per lane slot. The budget caps their total at `tx_bytes`: a
 * frame that would pass it is dropped and counted in `tx_drops`, never held. Released, A's
 * frame and then exactly the frames that were admitted leave, in order, and the budget is
 * empty. The queue's peaks (#2464) still read what waited, in frames and in bytes.
 */
void test_waiting_frames_are_bounded_by_tx_bytes() {
    std::printf("#2277 frames waiting behind a held write never exceed tx_bytes:\n");
    fake_ws::reset();
    fake_ws::hold_writes(true);
    auto link = dialing_link();
    check(wait_until([&] { return link->link_up(); }, 2s), "and came up connected");
    esp_ws_client_link_t* const under_test = link.get();

    under_test->send(payload());
    check(fake_ws::writes_started() >= 1 && fake_ws::frames_written() == 0,
          "sender A's frame is held on the wire");

    // One waiting frame's block: the egress header, then the masked frame.
    const std::size_t block =
        sizeof(tr::net::egress_frame_t) + tr::net::ws::detail::client_frame_bytes(payload().size());
    const std::size_t fit = kBufBytes / block;
    check(fit >= 1 && fit < tr::net::kEgressControlDepth,
          "the case is sized so the budget, not the lane depth, binds");
    constexpr std::size_t kSends = 12;
    const std::size_t drops_before = under_test->stats().c.tx_drops;
    std::size_t peak = 0;
    std::vector<std::byte> last;
    for (std::size_t i = 0; i < kSends; ++i) {
        std::vector<std::byte> f = payload();
        f[0] = static_cast<std::byte>(0x40 + i);
        under_test->send(f);
        if (i < fit) last = f;
        peak = std::max(peak, under_test->tx_held_bytes());
        check(under_test->tx_held_bytes() <= under_test->tx_bytes(),
              "the waiting frames never total more than tx_bytes");
    }
    std::printf("       %zu B held at peak of a %zu B budget, %zu frame(s) admitted\n", peak,
                under_test->tx_bytes(), fit);
    check(peak == fit * block, "the budget filled with whole frames");
    check(under_test->stats().c.tx_drops - drops_before == kSends - fit,
          "every frame past the budget is a counted drop");
    check(fake_ws::frames_written() == 0, "no frame reached the full window");

    fake_ws::hold_writes(false);
    check(wait_until([&] { return fake_ws::frames_written() == static_cast<int>(1 + fit); }, 2s),
          "the held frame left, then every admitted one");
    check(fake_ws::last_write_payload() == last, "the admitted frames left in order");
    check(under_test->tx_held_bytes() == 0, "and the budget is empty once they are written");
    // The queue peaks (#2464) keep the high-water mark after the queue drained.
    const esp_ws_client_link_t::stats_t st = under_test->stats();
    check(st.c.tx_queue_peak == fit, "the frame peak reads the frames that waited");
    check(st.tx_queue_peak_bytes == peak, "and the byte peak the most bytes that waited");
    link.reset();
    check(drained_fake(), "and the link drained");
}
/**
 * @brief #1880: the dial slot and the read scratch come from `memory.state`, and each is
 *        returned by EXACTLY the party that last holds it.
 *
 * Two arms. A link torn down with no dial in flight returns both from its destructor. A
 * link torn down MID-DIAL cannot: the condemned dial still reads the host, URI and headers
 * out of the slot, so the destructor leaves it (and the strings in it) and the dial returns
 * it as it resolves. The
 * store's live count is the oracle for both — nothing kept, nothing returned twice.
 */
void test_the_dial_slot_returns_to_its_store_on_both_arms() {
    std::printf("#1880 the dial slot returns to memory.state, from whoever holds it last:\n");
    gated_source_t state;
    const tr::net::esp_ws_client_config_t cfg{
        .rx_bytes = kBufBytes, .tx_bytes = kBufBytes, .memory = {.rx = nullptr, .state = &state}};

    fake_ws::reset();
    {
        auto link =
            tr::mem::make_poly<esp_ws_client_link_t>(tr::mem::net_source(), "127.0.0.1", 8080, cfg);
        link->start_receiving();
        check(wait_until([&] { return link->ok(); }, 2s), "a link on the store came up");
        check(state.live > 0, "its dial slot and read scratch were drawn from the store");
    }
    check(drained_fake(), "it drained");
    check(state.live == 0, "and its destructor returned everything it drew");

    fake_ws::reset();
    fake_ws::hang_connects(true);
    {
        auto link =
            tr::mem::make_poly<esp_ws_client_link_t>(tr::mem::net_source(), "127.0.0.1", 8080, cfg);
        link->start_receiving();
        check(wait_until([] { return fake_ws::connect_count() >= 1; }, 2s), "a link dialed");
    }
    check(state.live > 0, "torn down mid-dial, the slot the dial still reads is held");
    fake_ws::release_connects(/*succeed=*/false);
    check(drained_fake(), "the orphaned dial resolved");
    check(wait_until([&] { return state.live == 0; }, 2s), "and returned the slot itself");
}

/**
 * @brief #1606, #2484 — nothing connection-sized: a link holds its transport only while a
 *        connection stands, and no read buffer at all.
 *
 * The stores' live counts are the oracle. Dialling an unreachable peer, the link holds its
 * dial slot and nothing else from `memory.state`, nothing from `memory.io` (an egress ring is
 * drawn only when a frame has to wait, #2277), and no transport across the backoff. A standing
 * connection holds nothing more from either store: its handshake block went back once its first
 * bytes were framed, there is no read buffer (#2484), and each send draws its own frame (#2265);
 * when the peer closes, the transport goes back before the re-dial — the link is back to what a
 * never-connected one holds.
 */
void test_an_unconnected_link_holds_no_connection_memory() {
    std::printf("#1606 an unconnected link holds no scratch and no transport pair:\n");
    gated_source_t state;
    gated_source_t io;
    const tr::net::esp_ws_client_config_t cfg{
        .rx_bytes = kBufBytes,
        .tx_bytes = kBufBytes,
        .memory = {.rx = nullptr, .io = &io, .state = &state}};

    fake_ws::reset();
    fake_ws::fail_connects(true);
    {
        auto link =
            tr::mem::make_poly<esp_ws_client_link_t>(tr::mem::net_source(), "127.0.0.1", 8080, cfg);
        link->start_receiving();
        const int slot = state.live.load();  // the slot and its string copies
        check(io.live == 0, "an idle link draws nothing from memory.io");
        check(fake_ws::sweep_until(
                  *link, [] { return fake_ws::connect_count() >= 2; }, 5s),
              "the link dialed an unreachable peer twice");
        check(wait_until([] { return fake_ws::live_handles() == 0; }, 2s),
              "and holds no transport pair across the backoff");
        check(state.live == slot, "from memory.state it holds the dial slot only");
        check(io.live == 0, "and from memory.io nothing at all");

        fake_ws::fail_connects(false);
        check(
            fake_ws::sweep_until(*link, [&] { return link->link_up(); }, 5s), "the peer came back");
        check(wait_until([&] { return state.live == slot; }, 2s),
              "a standing connection holds no read buffer and no handshake block (#2484)");
        check(io.live == 0, "and no write scratch: a send draws its own frame (#2265)");

        fake_ws::fail_connects(true);
        fake_ws::push_frames({fake_ws::make_frame(tr::net::ws::opcode_t::CLOSE, /*fin=*/true,
                                                  /*len=*/2, /*seed=*/0x11)});
        check(wait_until([&] { return !link->link_up(); }, 5s), "the peer closed");
        check(wait_until([&] { return state.live == slot && io.live == 0; }, 2s),
              "nothing came back with the connection, because it held nothing more");
        check(wait_until([] { return fake_ws::live_handles() == 0; }, 2s),
              "and so did its transport pair, ahead of the re-dial");
        // End CONNECTED, so the teardown joins the recv thread: a failing dial still in
        // flight would be orphaned and return its slot to `state` after this scope.
        fake_ws::fail_connects(false);
        check(fake_ws::sweep_until(
                  *link, [&] { return link->link_up(); }, 5s),
              "and it came back up");
    }
    check(drained_fake(), "it drained");
    check(state.live == 0 && io.live == 0, "and its destructor returned everything else");
}

/**
 * @brief #1606 — a store that refuses a scratch when the handshake lands is backpressure:
 *        the fresh connection is released like a failed dial, and the link comes up on a
 *        later attempt once the store has room. Never a sizing abort at runtime.
 */
void test_a_refused_scratch_is_a_failed_dial() {
    std::printf("#1606 a refused scratch fails the dial, and the next one succeeds:\n");
    gated_source_t state;
    gated_source_t io;
    const tr::net::esp_ws_client_config_t cfg{
        .rx_bytes = kBufBytes,
        .tx_bytes = kBufBytes,
        .memory = {.rx = nullptr, .io = &io, .state = &state}};

    fake_ws::reset();
    {
        auto link =
            tr::mem::make_poly<esp_ws_client_link_t>(tr::mem::net_source(), "127.0.0.1", 8080, cfg);
        state.refusing.store(true);
        link->start_receiving();
        check(wait_until([] { return fake_ws::connect_count() >= 1; }, 2s), "the link dialed");
        check(wait_until([] { return fake_ws::live_handles() == 0; }, 2s),
              "the refused connection's pair was released");
        check(!link->ok(), "and the link did not come up");
        state.refusing.store(false);
        check(fake_ws::sweep_until(
                  *link, [&] { return link->link_up(); }, 5s),
              "the next dial came up once the store had room");
    }
    check(drained_fake(), "it drained");
    check(state.live == 0 && io.live == 0, "and returned everything it drew");
}

/**
 * @brief #1606 — shut_down() stops the link now and the destructor frees it later ("shut
 *        down now, free at collect()").
 *
 * After shut_down() the link reports down and a send is shed without reaching the transport or
 * counting a drop. shut_down() waits for no thread (#2813) but shuts the connection down before
 * it returns, so the peer sees the close then, not at the destructor; the receive thread
 * releases the connection (closes the socket, frees the transport pair) as it ends. The dial
 * slot stays held until the destructor, the one join, which then returns everything.
 *
 * What stays drawn is sampled once the link has settled, not at link_up(): the dial publishes
 * the connection BEFORE the recv thread frames the bytes pipelined behind the 101 and returns
 * the handshake block (a delivery there may reply, and a reply needs the link up). A sample
 * taken in that window counted a block that was already on its way back (#2752).
 */
void test_shut_down_stops_now_and_the_destructor_frees() {
    std::printf("#1606 shut_down() stops now, the destructor frees:\n");
    gated_source_t state;
    const tr::net::esp_ws_client_config_t cfg{
        .rx_bytes = kBufBytes, .tx_bytes = kBufBytes, .memory = {.rx = nullptr, .state = &state}};

    fake_ws::reset();
    {
        auto link =
            tr::mem::make_poly<esp_ws_client_link_t>(tr::mem::net_source(), "127.0.0.1", 8080, cfg);
        const int slot = state.live.load();  // the dial slot and its string copies
        link->start_receiving();
        check(wait_until([&] { return link->link_up(); }, 2s), "a link came up");
        check(wait_until([&] { return state.live == slot; }, 2s),
              "and returned its handshake block once the first bytes were framed");
        const int closes = fake_ws::close_count();
        const auto start = std::chrono::steady_clock::now();
        link->shut_down();
        check_under_ms(ms_since(start), 1500, "shut_down() is bounded");
        check(fake_ws::shutdown_count() == 1,
              "the connection was shut down before shut_down() returned: the peer sees the close");
        check(!link->link_up(), "it reports down");
        check(wait_until([&] { return fake_ws::close_count() > closes; }, 2s),
              "and the receive thread closed the socket, before the destructor");
        check(wait_until([] { return fake_ws::live_handles() == 0; }, 2s),
              "and freed its transport pair, before the destructor");
        const int writes = fake_ws::writes_started();
        link->send(payload());
        check(fake_ws::writes_started() == writes, "a later send never reaches the transport");
        check(link->stats().c.tx_drops == 0, "and is not counted as a loss toward the peer");
        check(state.live == slot, "the dial slot stays drawn until the destructor");
        link->shut_down();  // idempotent
    }
    check(drained_fake(), "it drained");
    check(state.live == 0, "and the destructor returned everything it drew");
}

/**
 * @brief #1606 review: shut_down() racing a dial that has RESOLVED but not yet published
 *        `connected_ = true` must still leave the link down.
 *
 * The dial is held inside `esp_transport_get_socket` (`fake_ws::park_get_socket`), where it
 * applies the socket policy — past the resolve, so it is not in flight and shut_down() cannot
 * condemn it — while shut_down() runs its `connected_` clear and returns (it waits for nothing,
 * #2813). Released, the dial sees `stop_` under `write_m_` and never publishes `connected_`
 * (#3109), and the thread exits on `stop_` without a departure arm. The receive loop releases
 * the connection as it ends (drop()), which the fake observes as drained. link_up() reads
 * false at every point after shut_down() returned. Run under TSan as well.
 */
void test_shut_down_racing_a_resolved_dial_leaves_the_link_down() {
    std::printf("#1606 shut_down() racing a resolved dial leaves the link down:\n");
    const tr::net::esp_ws_client_config_t cfg{.rx_bytes = kBufBytes, .tx_bytes = kBufBytes};
    fake_ws::reset();
    {
        auto link =
            tr::mem::make_poly<esp_ws_client_link_t>(tr::mem::net_source(), "127.0.0.1", 8080, cfg);
        fake_ws::park_get_socket(true);
        link->start_receiving();
        check(wait_until([] { return fake_ws::get_socket_parked(); }, 2s),
              "the dial resolved and is held applying its socket policy");
        link->shut_down();
        check(!link->link_up(), "link_up() is false once shut_down() returns");
        fake_ws::park_get_socket(false);
        // Sampled until the receive loop has released the connection: the window this case
        // pins is between the dial's resume and that release.
        bool ever_up = false;
        const bool ended = wait_until(
            [&] {
                ever_up = ever_up || link->link_up() || link->stats().up;
                return fake_ws::live_handles() == 0;
            },
            2s);
        check(ended, "the stopped receive loop released the connection");
        check(!ever_up, "and link_up() and stats().up read false throughout");
        check(!link->link_up() && !link->stats().up, "and still do after it");
    }
    check(drained_fake(), "the transport was released");
}
/**
 * @brief #2265: a reader parked inside `esp_transport_read` does not hold a send.
 *
 * The recv thread used to take `write_m_` around every read, so a sender queued behind a
 * read for up to its timeout and a read queued behind a write for up to a write budget.
 * The fake's read park ignores the timeout, so on the old code the send below waits until
 * the test releases the reader; now it completes while the reader is still inside.
 */
void test_a_parked_read_does_not_hold_a_send() {
    std::printf("a reader parked in a read does not hold a send:\n");
    fake_ws::reset();
    auto link = dialing_link();
    check(wait_until([&] { return link->link_up(); }, 2s), "and came up connected");
    esp_ws_client_link_t* const under_test = link.get();

    fake_ws::hold_reads(true);
    fake_ws::push_frames({fake_ws::make_frame(tr::net::ws::opcode_t::BINARY, true, 8, 1)});
    check(wait_until([] { return fake_ws::readers_inside() == 1; }, 2s),
          "the recv thread is parked INSIDE esp_transport_read");

    const std::vector<std::byte> frame = payload();
    std::atomic<bool> sent{false};
    std::thread sender([&] {
        under_test->send(frame);
        sent.store(true);
    });
    const bool done = wait_until([&] { return sent.load(); }, 1s);
    const bool reader_still_inside = fake_ws::readers_inside() == 1;
    check(done, "the send completed without waiting for the read");
    check(reader_still_inside, "and completed while the reader was still inside");
    fake_ws::hold_reads(false);
    sender.join();
    check(fake_ws::last_write_payload() == frame, "the frame reached the peer, byte for byte");
    check(fake_ws::handle_misuse() == 0, "with no handle misuse anywhere in the case");
    link.reset();
    check(drained_fake(), "and the link drained");
}

/**
 * @brief #2265: what one send costs at the transport, at 64 B, 1 KiB, 4 KiB and 16 KiB.
 *
 * The counts come from the fake's model of the IDF transport (see
 * `fake_ws::lwip_calls`). Before #2265, a frame was one `esp_transport_write` on the WS
 * handle: 5 lwIP calls, and IDF masked the payload in place and unmasked it back. Now the
 * link builds the frame (header plus the payload gathered and masked in one pass) and
 * writes it once on the TCP transport: 2 lwIP calls, and the transport touches no payload
 * byte (since #2484 there is no WS transport at all). The caller's bytes are only read.
 */
void test_one_send_costs_one_write_and_one_mask_pass() {
    std::printf("one send is one write on the TCP parent, masked once:\n");
    for (const std::size_t len :
         {std::size_t{64}, std::size_t{1024}, std::size_t{4096}, std::size_t{16384}}) {
        fake_ws::reset();
        auto link = tr::mem::make_poly<esp_ws_client_link_t>(
            tr::mem::net_source(), "127.0.0.1", 8080,
            tr::net::esp_ws_client_config_t{.rx_bytes = kBufBytes, .tx_bytes = len});
        link->start_receiving();
        check(wait_until([&] { return link->link_up(); }, 2s), "the link came up");
        std::vector<std::byte> frame(len);
        for (std::size_t i = 0; i < len; ++i) frame[i] = static_cast<std::byte>(i * 7 + 3);
        const std::vector<std::byte> original = frame;
        // Two spans, so the gather is exercised: a head and the rest.
        const std::span<const std::byte> parts[2] = {std::span<const std::byte>(frame).first(5),
                                                     std::span<const std::byte>(frame).subspan(5)};
        link->send(std::span<const std::span<const std::byte>>(parts));

        const int calls = fake_ws::lwip_calls();
        const std::size_t wire = fake_ws::wire_bytes();
        const std::size_t want_wire = len + (len < 126 ? 2 : len <= 0xFFFF ? 4 : 10) + 4;
        std::printf("       %5zu B: %d lwIP calls, %zu B on the wire\n", len, calls, wire);
        check(calls == 1, "1 lwIP call per send: one non-blocking send (#2787)");
        check(wire == want_wire, "the wire carries exactly one frame: header, key, payload");
        check(fake_ws::last_write_masked() && fake_ws::last_write_op() == 0x2,
              "a masked BINARY frame");
        check(fake_ws::last_write_payload() == original, "that unmasks to the payload");
        check(frame == original, "and the caller's bytes were never written");
        link.reset();
        check(drained_fake(), "and the link drained");
    }
}

/**
 * @brief #2265: a PING is answered with a PONG, and a CLOSE with a CLOSE, through the
 *        write path — IDF no longer writes from inside a read.
 */
void test_control_frames_are_answered_through_the_write_path() {
    std::printf("PING and CLOSE are answered through the write path:\n");
    fake_ws::reset();
    auto link = dialing_link();
    check(wait_until([&] { return link->link_up(); }, 2s), "and came up connected");

    fake_ws::push_frames({fake_ws::make_frame(tr::net::ws::opcode_t::PING, true, 4, 0x40)});
    check(wait_until([] { return fake_ws::last_write_op() == 0xA; }, 2s), "a PONG went out");
    const fake_ws::frame_t ping = fake_ws::make_frame(tr::net::ws::opcode_t::PING, true, 4, 0x40);
    check(fake_ws::last_write_masked() && fake_ws::last_write_payload() == ping.payload,
          "masked, echoing the PING's payload");
    check(fake_ws::lwip_calls() == 1, "as one write on the TCP parent");

    fake_ws::push_frames({fake_ws::make_frame(tr::net::ws::opcode_t::PING, true, 0, 0)});
    check(wait_until([] { return fake_ws::lwip_calls() == 2; }, 2s),
          "an empty PING, which reads as 0 bytes, is answered too");
    check(fake_ws::last_write_op() == 0xA && fake_ws::last_write_payload().empty(),
          "with an empty PONG");

    const int dials = fake_ws::connect_count();
    fake_ws::push_frames({fake_ws::make_frame(tr::net::ws::opcode_t::CLOSE, true, 2, 0x03)});
    check(wait_until([] { return fake_ws::last_write_op() == 0x8; }, 2s), "a CLOSE went out");
    check(fake_ws::sweep_until(
              *link, [&] { return fake_ws::connect_count() > dials; }, 4s),
          "and the link dropped the connection and re-dialed");
    check(fake_ws::handle_misuse() == 0, "with no handle misuse anywhere in the case");
    link.reset();
    check(drained_fake(), "and the link drained");
}
/** @brief Build a link with a small read ceiling, wait for it to come up. */
tr::mem::poly_ptr_t<esp_ws_client_link_t> up_link(std::size_t rx_bytes) {
    auto link = tr::mem::make_poly<esp_ws_client_link_t>(
        tr::mem::net_source(), "127.0.0.1", 8080,
        tr::net::esp_ws_client_config_t{.rx_bytes = rx_bytes, .tx_bytes = kBufBytes});
    link->start_receiving();
    check(wait_until([&] { return link->link_up(); }, 2s), "the link came up");
    return link;
}

/** @brief #2265 — a PING between two fragments is answered whole and the message survives. */
void test_a_ping_mid_fragment_is_answered_whole() {
    std::printf("a PING between fragments gets its whole PONG:\n");
    fake_ws::reset();
    auto link = up_link(kBufBytes);
    const int dials = fake_ws::connect_count();
    const fake_ws::frame_t ping = fake_ws::make_frame(tr::net::ws::opcode_t::PING, true, 100, 0x31);
    fake_ws::push_frames({fake_ws::make_frame(tr::net::ws::opcode_t::BINARY, false, 10, 0x01), ping,
                          fake_ws::make_frame(tr::net::ws::opcode_t::CONT, true, 6, 0x02)});
    check(wait_until([] { return fake_ws::last_write_op() == 0xA; }, 2s), "a PONG went out");
    check(fake_ws::last_write_payload() == ping.payload, "echoing all 100 B");
    check(wait_until([] { return fake_ws::drained(); }, 2s), "every frame was read");
    check(link->drop_stats().dropped_rx == 0, "the message around it was not dropped");
    check(link->link_up() && fake_ws::connect_count() == dials, "and the link did not re-dial");
    link.reset();
    check(drained_fake(), "and the link drained");
}

}  // namespace

namespace {

/** @brief The teardown table's ESP-IDF WebSocket client rig (#2813): the link under test on the
 *         fake transport, whose server side pushes it frames. */
struct esp_ws_rig_t {
    static constexpr const char* name = "esp ws client";
    esp_ws_rig_t() {
        fake_ws::reset();
        link_ = tr::mem::make_poly<esp_ws_client_link_t>(
            tr::mem::net_source(), "127.0.0.1", 8080,
            tr::net::esp_ws_client_config_t{.rx_bytes = kBufBytes, .tx_bytes = kBufBytes});
    }
    ~esp_ws_rig_t() { link_.reset(); }
    esp_ws_rig_t(const esp_ws_rig_t&) = delete;
    esp_ws_rig_t& operator=(const esp_ws_rig_t&) = delete;
    bool ok() { return true; }
    tr::net::transport_t& link() { return *link_; }
    /** @brief A frame from the server, once the link has come up (not into its handshake). */
    void poke() {
        up_ = up_ || (link_ && link_->link_up());
        if (up_)
            fake_ws::push_frames(
                {fake_ws::make_frame(tr::net::ws::opcode_t::BINARY, true, 8, 0x11)});
    }
    void destroy_link() { link_.reset(); }
    /** @brief The link shut its connection down: what the server sees as the close. */
    bool peer_saw_close() { return fake_ws::shutdown_count() > 0; }
    tr::mem::poly_ptr_t<esp_ws_client_link_t> link_;
    bool up_ = false;
};

/** @brief #2751, #2813: the ESP-IDF WebSocket client against the one teardown table. */
void test_teardown_table() {
    tr::testing::teardown::run_table<esp_ws_rig_t>(check);
    check(drained_fake(), "the table's destructors released everything");
    check(fake_ws::handle_misuse() == 0, "with no handle misuse");
}

}  // namespace

int main() {
    std::printf("esp_ws_client_link bounded-blocking host suite (#952, #1058):\n");
    test_teardown_does_not_destroy_handles_under_a_sender();
    test_the_drain_wakes_on_the_last_sender_out();
    test_teardown_does_not_wait_out_the_reconnect_backoff();
    test_a_teardown_that_lands_mid_dial_costs_no_dial_bound();
    test_an_orphaned_dial_that_succeeds_closes_and_releases_once();
    test_an_orphaned_dial_that_fails_releases_once();
    test_teardown_racing_the_dials_resolution_releases_once();
    test_send_during_a_redial_reads_no_handle();
    test_the_blocking_bounds_are_derived_from_the_watchdog();
    test_a_second_sender_does_not_wait_on_a_parked_write();
    test_waiting_frames_are_bounded_by_tx_bytes();
    test_a_full_window_is_counted_drops_not_a_teardown();
    test_a_frame_cut_short_resumes_and_never_crosses_a_redial();
    test_the_dial_slot_returns_to_its_store_on_both_arms();
    test_an_unconnected_link_holds_no_connection_memory();
    test_a_refused_scratch_is_a_failed_dial();
    test_shut_down_stops_now_and_the_destructor_frees();
    test_shut_down_racing_a_resolved_dial_leaves_the_link_down();
    test_a_parked_read_does_not_hold_a_send();
    test_one_send_costs_one_write_and_one_mask_pass();
    test_control_frames_are_answered_through_the_write_path();
    test_a_ping_mid_fragment_is_answered_whole();
    test_teardown_table();
    // Nothing detached may still be running here: a condemned dial's recv thread outlives
    // its link by design, and one still inside the transport at process exit is a crash
    // under ASan/TSan and a leak under LSan. Every case drains, and this is the backstop.
    check(drained_fake(), "no orphaned dial or transport handle outlived the suite");
    std::printf(g_failures == 0 ? "\nALL PASS\n" : "\n%d FAILURE(S)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
