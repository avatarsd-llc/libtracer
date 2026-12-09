/**
 * @file
 * @brief ADR-0085 — the ingress DRAIN BUDGET: a peer that never stops sending cannot keep
 *        the httpd task reading past the budget until its core has idled.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Same construction as the other httpd_ws suites: the REAL chip translation unit
 * (`integrations/esp-idf/libtracer/httpd_ws_link.cpp`) compiled against the host fake of
 * `esp_http_server` (fake_httpd.hpp). The seam driven is the highest one the link has on
 * the host: frames are pushed into the registered URI handler exactly as httpd's task
 * would, from a thread that plays that task.
 *
 * The host has no idle task. The fake keeps IDF's idle-hook table; in its sustained-ingress
 * mode it runs the hooks only when a test calls `fake_httpd::run_idle_hooks`, so "the core
 * idled" is a step the test takes.
 * That turns the property under test into plain counting:
 *
 *   - a sustained ingress is read for exactly one budget, then the httpd thread PARKS with
 *     the next frame's payload unread (the bytes stay in the socket for TCP to push back);
 *   - it resumes only after the core idles, and does it again one budget later;
 *   - the byte budget ends a drain of large frames before the frame budget would;
 *   - a core that idles on its own between bursts never makes the link wait;
 *   - a send queued from another task is sent from INSIDE the park, so the httpd task (the
 *     one drain of its own control queue) never holds the link's egress, and a peer that
 *     provokes a send per frame buys no ingress with it: the budget stays spent until idle;
 *   - a session's in-call replies past its bound wait in its own queue, so they never park
 *     the drain and never hold another session's reads or replies (#2942);
 *   - the budget is the link's: one session reading far past what a share would have been
 *     holds no other session back, and the application's next sweep or flush_held ends a
 *     park the idle task cannot (#2958).
 *
 * The executable also has a `bench` mode, which is not a test: it counts the waits and the
 * frames read per wait for 1-16 sessions, interleaved or bursting in turn (see run_bench).
 *
 * What it cannot show is the silicon half: that the idle task really runs once the httpd
 * task parks, and what the pacing costs in throughput. That is the on-silicon plan in
 * ADR-0085.
 */

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "esp_freertos_hooks.h"
#include "fake_httpd.hpp"
#include "libtracer/config.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_poly_ptr.hpp"
#include "libtracer_esp/httpd_ws_link.hpp"

namespace {

using tr::net::httpd_ws_link_t;
using tr::net::peer_handle_t;

int g_failures = 0;
void check(bool ok, std::string_view what) {
    std::printf("  [%s] %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

/** @brief The fake server's handle, as the adopting constructor takes it. */
httpd_handle_t handle() { return static_cast<httpd_handle_t>(&fake_httpd::instance()); }

/** @brief Payload passes the link has made: the bytes it actually took off the socket. */
std::atomic<std::size_t> g_payload_reads{0};

/**
 * @brief Wait (test-side; the library reads no clock) until @p done holds, or 5 s pass.
 * @return Whether it held.
 */
bool wait_until(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

/** @brief True once the httpd thread is parked on the idle gate with @p reads payloads read. */
bool parked_after(std::size_t reads) {
    return fake_httpd::semaphore_waiters() == 1 && g_payload_reads.load() == reads;
}

/**
 * @brief The httpd task, played by a thread: delivers @p frames frames of @p bytes each
 *        to @p fd back to back, as httpd does while the socket stays readable.
 */
class ingress_t {
   public:
    /**
     * @param between What httpd's loop does between two readable frames; the real server
     *                drains its control socket there (one queued item per pass), which is
     *                where a queued send reaches the wire. Default: nothing.
     */
    ingress_t(
        int fd, std::size_t frames, std::size_t bytes, std::function<void()> between = [] {})
        : body_(bytes, std::byte{0x5A}), thread_([this, fd, frames, between] {
              for (std::size_t i = 0; i < frames; ++i) {
                  between();
                  (void)fake_httpd::instance().deliver_frame(fd, std::span<const std::byte>(body_));
                  delivered_.fetch_add(1);
              }
          }) {}
    ingress_t(const ingress_t&) = delete;
    ingress_t& operator=(const ingress_t&) = delete;
    ~ingress_t() {
        if (thread_.joinable()) thread_.join();
    }
    /** @brief Frames whose handler call has returned. */
    [[nodiscard]] std::size_t delivered() const { return delivered_.load(); }

   private:
    std::vector<std::byte> body_;
    std::atomic<std::size_t> delivered_{0};
    std::thread thread_;
};

/** @brief Open @p fd and claim its session with one frame: the drain is counted per session
 *         (#2891), and the claiming frame is the one a session has no tally for yet. */
void claimed_session(int fd) {
    fake_httpd::instance().open_session(fd);
    const std::byte probe[1] = {std::byte{0}};
    (void)fake_httpd::instance().deliver_frame(fd, std::span<const std::byte>(probe));
}

/** @brief A fresh link and a fresh drain: the core idles once before the burst starts. */
tr::mem::poly_ptr_t<httpd_ws_link_t> fresh_link(int fd) {
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    claimed_session(fd);
    (void)fake_httpd::run_idle_hooks();
    g_payload_reads.store(0);
    return link;
}

void finish(tr::mem::poly_ptr_t<httpd_ws_link_t> link) {
    link.reset();
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 1 — a sustained ingress of small frames yields after the FRAME budget, every time.
// ---------------------------------------------------------------------------
void test_sustained_ingress_yields_after_frame_budget() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("a sustained ingress parks after %zu frames until the core idles:\n", kBudget);
    auto link = fresh_link(801);
    check(fake_httpd::run_idle_hooks() >= 1, "the link installed an idle hook on core 0");

    // Three budgets and one frame: small enough that the byte budget never ends a drain.
    const std::size_t total = 3 * kBudget + 1;
    ingress_t in(801, total, 8);

    check(wait_until([&] { return parked_after(kBudget); }),
          "the httpd thread parks with exactly one budget of payloads read");
    check(in.delivered() == kBudget, "and the frame past the budget has not been handled");
    check(link->stats().rx_drain_waits == 1, "the wait is counted once");

    // Nothing moves until the core idles: the unread frame is still the peer's problem.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(g_payload_reads.load() == kBudget, "no payload is read while the core has not idled");

    (void)fake_httpd::run_idle_hooks();
    check(wait_until([&] { return parked_after(2 * kBudget); }),
          "after the core idles it reads exactly one more budget, then parks again");
    check(link->stats().rx_drain_waits == 2, "the second wait is counted");

    (void)fake_httpd::run_idle_hooks();
    check(wait_until([&] { return parked_after(3 * kBudget); }), "and again for the third");

    (void)fake_httpd::run_idle_hooks();
    check(wait_until([&] { return in.delivered() == total; }),
          "the last frame is read after the third idle: nothing was dropped");
    check(g_payload_reads.load() == total, "every payload was read exactly once");
    check(link->stats().rx_drain_waits == 3, "three waits in all");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 2 — large frames: the BYTE budget ends the drain before the frame budget would.
// ---------------------------------------------------------------------------
void test_byte_budget_ends_a_drain_of_large_frames() {
    // One count bounds both (#2891): a frame costs one unit plus one per budget-bytes /
    // budget-frames of payload, so a drain ends no later than either budget alone would.
    constexpr std::size_t kFrame = 4096;
    constexpr std::size_t kByFrames = tr::net::kRxDrainFrames;
    constexpr std::size_t kUnits = 1 + kFrame / (tr::net::kRxDrainBytes / kByFrames);
    constexpr std::size_t kByBytes = (tr::net::kRxDrainBytes + kFrame - 1) / kFrame;
    constexpr std::size_t kExpected = (kByFrames + kUnits - 1) / kUnits;
    std::printf("%zu-byte frames park after %zu frames (the byte budget, %zu B):\n", kFrame,
                kExpected, tr::net::kRxDrainBytes);
    auto link = fresh_link(802);
    ingress_t in(802, kExpected + 1, kFrame);

    check(wait_until([&] { return parked_after(kExpected); }),
          "the drain ends once its bytes reach the budget");
    check(kExpected <= kByBytes && kByBytes < kByFrames,
          "and it was the bytes, no later than the byte budget alone, that ended it");
    check(link->stats().rx_drain_waits == 1, "one wait");

    (void)fake_httpd::run_idle_hooks();
    check(wait_until([&] { return in.delivered() == kExpected + 1; }),
          "the waiting frame is read whole once the core idles");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 3 — a core that idles between bursts never makes the link wait.
// ---------------------------------------------------------------------------
void test_an_idle_core_resets_the_drain() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("bursts shorter than the budget, with the core idling between them, never wait:\n");
    auto link = fresh_link(803);
    std::atomic<bool> done{false};
    std::thread httpd([&] {
        const std::byte body[8] = {};
        for (int burst = 0; burst < 4; ++burst) {
            for (std::size_t i = 0; i + 1 < kBudget; ++i)
                (void)fake_httpd::instance().deliver_frame(803, std::span<const std::byte>(body));
            (void)fake_httpd::run_idle_hooks();  // the socket ran dry; the core idled
        }
        done.store(true);
    });
    const bool finished = wait_until([&] { return done.load(); });
    check(finished, "four bursts of budget-1 frames complete without parking");
    if (!finished) (void)fake_httpd::run_idle_hooks();  // unpark so the join returns
    httpd.join();
    check(link->stats().rx_drain_waits == 0, "and no wait was counted");
    check(g_payload_reads.load() == 4 * (kBudget - 1), "every payload was read");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 4 — a link torn down while its httpd thread is parked: the destructor joins the frame.
// ---------------------------------------------------------------------------
void test_teardown_while_parked_joins_after_idle() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("a destructor racing a parked drain completes once the core idles:\n");
    auto link = fresh_link(804);
    ingress_t in(804, kBudget + 1, 8);
    check(wait_until([&] { return parked_after(kBudget); }), "the drain is parked");

    std::atomic<bool> destroyed{false};
    std::thread app([&] {
        link.reset();
        destroyed.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(!destroyed.load(), "the destructor waits for the in-flight handler frame");
    (void)fake_httpd::run_idle_hooks();
    check(wait_until([&] { return destroyed.load(); }), "and returns once the core idles");
    app.join();
    check(wait_until([&] { return in.delivered() == kBudget + 1; }), "the parked frame finished");
    fake_httpd::instance().close_all();
}

// ---------------------------------------------------------------------------
// 6 — egress work posted from another task wakes a parked drain: the httpd task is the one
//     drain of its own control queue, so a park for idle must not hold the link's sends.
// ---------------------------------------------------------------------------
/** @brief The directed endpoint of the single peer currently open (see peer_tx_test). */
tr::net::transport_t* only_peer(httpd_ws_link_t& link) {
    std::string name;
    link.enumerate_peers([&name](std::string_view p) { name = std::string(p); });
    return name.empty() ? nullptr : link.peer_link(name);
}

void test_egress_work_is_sent_from_inside_the_park() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("a push queued from another task is sent from inside the park, no idle step:\n");
    auto link = fresh_link(806);
    fake_httpd::instance().clear_sent_frames();
    // The httpd loop, as the real one runs: drain the control socket, then the next frame.
    const std::size_t total = 2 * kBudget;
    ingress_t in(806, total, 8, [] { (void)fake_httpd::instance().run_pending(); });
    check(wait_until([&] { return parked_after(kBudget); }), "the drain is parked");
    tr::net::transport_t* const peer = only_peer(*link);
    check(peer != nullptr, "the flooding peer resolved to a directed endpoint");
    if (peer == nullptr) {
        (void)fake_httpd::run_idle_hooks();
        finish(std::move(link));
        return;
    }

    // One push, from this thread (a producer task, never the httpd one): it must reach the
    // wire while the core has NOT idled, and the ingress must not move for it.
    const std::byte body[4] = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    peer->send(std::span<const std::byte>(body));
    check(wait_until([&] { return fake_httpd::instance().sent_frames().size() == 1; }),
          "the push is on the wire with no idle step");
    // The frame is on the wire BEFORE the drain blocks on the gate again, so the re-park is
    // waited for, not sampled: the drain sends from inside its wake, then takes once more.
    check(wait_until([&] { return parked_after(kBudget); }),
          "and the drain is still parked on the same frame: the egress bought no ingress");
    check(link->stats().rx_drain_waits == 1, "one wait, still in progress");
    check(link->stats().enqueue_drops == 0 && link->stats().tx_conflated == 0,
          "nothing was dropped or replaced on the way");

    // The peer-provoked case: a producer that posts a send per inbound frame (a subscriber
    // over another link, an app replying off-task) pushes faster than any idle step. Every
    // one of them goes out, and the ingress still reads NOTHING until the core idles. There
    // is no pool depth to stop at since #2095: each push is the peer's one waiting frame,
    // and the park writes it as soon as it is stored.
    constexpr std::size_t kPushes = 8;
    bool each_sent = true;
    for (std::size_t i = 1; i < kPushes && each_sent; ++i) {
        peer->send(std::span<const std::byte>(body));
        each_sent =
            wait_until([&] { return fake_httpd::instance().sent_frames().size() == i + 1; });
    }
    check(each_sent, "a flood of pushes goes out one by one through the park");
    check(link->stats().enqueue_drops == 0, "and none of them was dropped");
    check(wait_until([&] { return parked_after(kBudget); }),
          "and the ingress has not read one frame for all of them");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(g_payload_reads.load() == kBudget && in.delivered() == kBudget,
          "nothing moves on a quiet gate: the budget stays spent");

    // The core idles: the second budget is read, the loop's flush finds nothing left to
    // write, and no push goes out twice.
    (void)fake_httpd::run_idle_hooks();
    check(wait_until([&] { return in.delivered() == total; }),
          "after the core idles the second budget is read to the end");
    (void)fake_httpd::instance().run_pending();
    check(fake_httpd::instance().sent_frames().size() == kPushes,
          "no push was duplicated by the loop's flush");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 7 — a burst posted before the park waits in order, and the park writes each frame once;
//     a push posted DURING the park goes out from inside it.
// ---------------------------------------------------------------------------
void test_park_sends_each_frame_once() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("a parked drain writes each frame of a burst, once, in order:\n");
    auto link = fresh_link(807);
    // The previous case's link queued its teardown detach and did not wait for it (adopted
    // mode); run whatever is left so the queue below holds this case's items alone.
    (void)fake_httpd::instance().run_pending();
    fake_httpd::instance().clear_sent_frames();
    const std::byte probe[1] = {std::byte{0}};
    (void)fake_httpd::instance().deliver_frame(807, std::span<const std::byte>(probe));
    tr::net::transport_t* const peer = only_peer(*link);
    check(peer != nullptr, "the peer resolved to a directed endpoint");
    if (peer == nullptr) {
        finish(std::move(link));
        return;
    }
    // Four posts with the loop NOT running: all four wait, in order (#2195).
    std::vector<std::byte> tag(1);
    for (std::size_t i = 0; i < 4; ++i) {
        tag[0] = static_cast<std::byte>(0x10 + i);
        peer->send(std::span<const std::byte>(tag));
    }
    check(link->stats().tx_conflated == 0, "none was replaced");

    // Now the flood arrives and the drain parks past one budget; the park writes all four.
    ingress_t in(807, kBudget + 1, 8);
    check(wait_until([&] { return fake_httpd::instance().sent_frames().size() == 4; }),
          "the waiting frames went out from inside the park");
    tag[0] = std::byte{0xA0};
    peer->send(std::span<const std::byte>(tag));
    check(wait_until([&] { return fake_httpd::instance().sent_frames().size() == 5; }),
          "and a push posted during the park follows them");
    check(wait_until([] { return fake_httpd::semaphore_waiters() == 1; }), "which is still parked");
    const auto sent = fake_httpd::instance().sent_frames();
    bool in_order = sent.size() == 5;
    for (std::size_t i = 0; in_order && i < 5; ++i)
        in_order =
            sent[i].payload.size() == 1 &&
            sent[i].payload[0] == (i < 4 ? static_cast<std::byte>(0x10 + i) : std::byte{0xA0});
    check(in_order, "the burst in order, then the later push");

    (void)fake_httpd::run_idle_hooks();
    check(wait_until([&] { return in.delivered() == kBudget + 1; }), "the parked frame finished");
    (void)fake_httpd::instance().run_pending();
    check(fake_httpd::instance().sent_frames().size() == 5, "no frame went out twice");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 8 — the budget is the link's (#2958): a quiet session waits for no flooder's share, only
//     for the budget every session together reads.
// ---------------------------------------------------------------------------
void test_a_quiet_session_never_waits_for_a_flood() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("a quiet session waits only for the link's budget, never for a flooder's share:\n");
    auto link = fresh_link(810);
    claimed_session(811);
    (void)fake_httpd::run_idle_hooks();
    g_payload_reads.store(0);
    const std::byte body[8] = {};
    std::atomic<std::size_t> step{0};
    std::thread httpd([&] {
        // Nearly the whole budget from the flooder: far past any share of two (#2958).
        for (std::size_t i = 0; i < kBudget - 3; ++i)
            (void)fake_httpd::instance().deliver_frame(810, std::span<const std::byte>(body));
        // The quiet session speaks: nothing waits, the link has read less than its budget.
        for (int i = 0; i < 3; ++i)
            (void)fake_httpd::instance().deliver_frame(811, std::span<const std::byte>(body));
        step.store(1);
        // The budget is spent by both together: the next frame waits, whichever session's.
        (void)fake_httpd::instance().deliver_frame(811, std::span<const std::byte>(body));
        step.store(2);
    });
    check(wait_until([&] { return step.load() == 1 && parked_after(kBudget); }),
          "the quiet session's frames were read, then the link's budget parked the next one");
    check(link->stats().rx_drain_waits == 1, "one wait, for the link's budget");
    (void)fake_httpd::run_idle_hooks();
    check(wait_until([&] { return step.load() == 2; }), "and it is read once the core idles");
    httpd.join();
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 10 — sessions that join one after another are stopped by the link's one budget, whatever
//      their old shares would have added up to (#2891, #2958).
// ---------------------------------------------------------------------------

void test_sessions_joining_in_turn_park_at_one_budget() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("sessions bursting one after another park at one budget:\n");
    constexpr int kFds[] = {820, 821, 822, 823, 824, 825, 826};
    auto link = fresh_link(kFds[0]);
    for (std::size_t i = 1; i < std::size(kFds); ++i) claimed_session(kFds[i]);
    (void)fake_httpd::run_idle_hooks();
    g_payload_reads.store(0);
    const std::byte body[8] = {};
    // Session k (1-based) reads ceil(budget / k) frames, what its share let it read before
    // #2958: shares alone let 85 frames through at 32, which main capped at twice the budget.
    std::size_t by_shares = 0;
    for (std::size_t k = 1; k <= std::size(kFds); ++k) by_shares += (kBudget + k - 1) / k;
    std::thread httpd([&] {
        for (std::size_t k = 1; k <= std::size(kFds); ++k)
            for (std::size_t i = 0; i < (kBudget + k - 1) / k; ++i)
                (void)fake_httpd::instance().deliver_frame(kFds[k - 1],
                                                           std::span<const std::byte>(body));
    });
    check(by_shares > 2 * kBudget, "the old shares alone add up to more than twice the budget");
    check(wait_until([&] { return parked_after(kBudget); }),
          "the drain parks after exactly one budget, whichever sessions read it");
    check(link->stats().rx_drain_waits == 1, "one wait");
    // Each further idle releases exactly one more budget of the burst.
    bool each_one_budget = true;
    for (std::size_t read = 2 * kBudget; read < by_shares; read += kBudget) {
        (void)fake_httpd::run_idle_hooks();
        each_one_budget = wait_until([&] { return parked_after(read); }) && each_one_budget;
    }
    check(each_one_budget, "each idle pass lets exactly one more budget through");
    (void)fake_httpd::run_idle_hooks();
    httpd.join();
    check(g_payload_reads.load() == by_shares, "every frame was read in the end");
    check(link->stats().rx_drain_waits == (by_shares - 1) / kBudget, "one wait per budget");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 11 — an in-call reply joins its destination to the current drain, so a tally left from an
//      earlier drain does not drop it (#2891).
// ---------------------------------------------------------------------------
/** @brief The directed endpoint of the peer on @p fd: the last peer enumerated after it was
 *         claimed, so call it right after @ref claimed_session. */
tr::net::transport_t* newest_peer(httpd_ws_link_t& link) {
    std::string name;
    link.enumerate_peers([&name](std::string_view p) { name = std::string(p); });
    return name.empty() ? nullptr : link.peer_link(name);
}

/** @brief Writes on @p fd so far, split by how they were made: in-call, within the send
 *         bound, and by a flush, without waiting (a reply past its session's bound, #2942). */
struct writes_t {
    std::size_t in_call = 0; /**< @brief Writes without `MSG_DONTWAIT`. */
    std::size_t flushed = 0; /**< @brief Writes with it. */
};
writes_t writes_on(int fd) {
    const std::size_t flushed = fake_httpd::instance().nonblocking_writes(fd);
    return {fake_httpd::instance().writes(fd) - flushed, flushed};
}

/** @brief An application that answers every frame in-call to one fixed peer. */
class forwarder_t {
   public:
    void arm(tr::net::transport_t* to) { to_ = to; }
    void operator()(peer_handle_t, std::span<const std::byte>) {
        const std::byte reply[4] = {};
        if (to_ != nullptr) to_->send(std::span<const std::byte>(reply));
    }

   private:
    tr::net::transport_t* to_ = nullptr;
};

void test_an_in_call_reply_counts_for_a_stale_destination() {
    std::printf("replies to a session whose tally is from an earlier drain still count:\n");
    auto link = fresh_link(830);  // A, the sender
    (void)fake_httpd::instance().run_pending();
    forwarder_t app;
    link->set_peer_receiver(app);
    claimed_session(831);  // B, the destination: claimed, then a frame in THIS drain
    tr::net::transport_t* const b = newest_peer(*link);
    check(b != nullptr, "the destination resolved to a directed endpoint");
    const std::byte body[8] = {};
    (void)fake_httpd::instance().deliver_frame(831, std::span<const std::byte>(body));
    // A new drain: B's tally is now an earlier drain's.
    (void)fake_httpd::run_idle_hooks();
    app.arm(b);
    fake_httpd::instance().clear_sent_frames();
    const writes_t before = writes_on(831);
    std::atomic<int> step{0};
    std::thread httpd([&] {
        // A's frames, each answered in-call to B: eight reach B's reply bound, the ninth waits.
        for (std::size_t i = 0; i < 9; ++i)
            (void)fake_httpd::instance().deliver_frame(830, std::span<const std::byte>(body));
        step.store(1);
        app.arm(nullptr);  // B's own frame draws no reply
        (void)fake_httpd::instance().deliver_frame(831, std::span<const std::byte>(body));
        step.store(2);
    });
    check(wait_until([&] { return step.load() == 2; }), "every frame is read, with no idle step");
    httpd.join();
    check(writes_on(831).in_call - before.in_call == 8,
          "eight replies were written in-call: B's tally was joined to this drain and counted");
    check(link->stats().rx_drain_waits == 0, "and nothing parked for them (#2942)");
    check(writes_on(831).flushed - before.flushed == 1 &&
              fake_httpd::instance().sent_frames().size() == 9,
          "the ninth went out through B's own queue as the handler returned");
    app.arm(nullptr);
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 12 — a session closing mid-drain: the link's budget is unchanged by it (#2891, #2958).
// ---------------------------------------------------------------------------
void test_a_session_closing_mid_drain() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("a session that closes mid-drain changes nothing in the link's budget:\n");
    auto link = fresh_link(840);
    g_payload_reads.store(0);
    const std::byte body[8] = {};
    for (std::size_t i = 0; i + 4 < kBudget; ++i)
        (void)fake_httpd::instance().deliver_frame(840, std::span<const std::byte>(body));
    // Gone mid-drain, and a new client on the same descriptor (and slot), same drain.
    fake_httpd::instance().close_session(840);
    (void)fake_httpd::instance().run_pending();
    claimed_session(840);
    const std::size_t before = g_payload_reads.load();
    // The budget is the link's, so a departure neither refunds nor charges it: the new tenant
    // reads what is left of this drain's budget, and its next frame waits for idle (#2958).
    ingress_t in(840, 5, 8);
    check(wait_until([&] { return parked_after(before + 4); }),
          "the new tenant reads the rest of the link's budget, then waits");
    (void)fake_httpd::run_idle_hooks();
    check(wait_until([&] { return in.delivered() == 5; }), "and finishes after idle");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 9 — a session's in-call replies are bounded at a quarter of lwIP's send buffer (ADR-0085
//     §7); past it they wait in the session's own queue, never in a parked drain (#2942).
// ---------------------------------------------------------------------------
/** @brief An application that answers every frame in-call with a fixed reply. */
class replier_t {
   public:
    void arm(tr::net::transport_t* to, std::span<const std::byte> reply) {
        to_ = to;
        reply_ = reply;
    }
    void operator()(peer_handle_t, std::span<const std::byte>) {
        if (to_ != nullptr) to_->send(reply_);
    }

   private:
    tr::net::transport_t* to_ = nullptr;
    std::span<const std::byte> reply_;
};

/** @brief Deliver @p n frames to @p fd on a thread playing the httpd task; true when all were
 *         read with no idle step (a parked drain would need one). */
bool read_without_idle(int fd, std::size_t n) {
    const std::byte body[8] = {};
    std::atomic<bool> done{false};
    std::thread httpd([&] {
        for (std::size_t i = 0; i < n; ++i)
            (void)fake_httpd::instance().deliver_frame(fd, std::span<const std::byte>(body));
        done.store(true);
    });
    const bool ok = wait_until([&] { return done.load(); });
    if (!ok) (void)fake_httpd::run_idle_hooks();  // unpark so the join returns
    httpd.join();
    return ok;
}

void test_in_call_reply_bytes_end_a_drain() {
    // The host binds lwIP's defaults: TCP_SND_BUF 5760, so a session's in-call replies reach
    // their bound at 1440 B. Two 1 KiB replies cross it; the third waits in its queue.
    constexpr std::size_t kReply = 1024;
    constexpr std::size_t kInCall = 2;
    constexpr std::size_t kFrames = 5;
    std::printf("in-call replies of %zu B: %zu written in-call, the rest queued, no park:\n",
                kReply, kInCall);
    auto link = fresh_link(809);
    (void)fake_httpd::instance().run_pending();
    replier_t app;
    link->set_peer_receiver(app);
    const std::byte probe[1] = {std::byte{0}};
    (void)fake_httpd::instance().deliver_frame(809, std::span<const std::byte>(probe));
    (void)fake_httpd::run_idle_hooks();
    tr::net::transport_t* const peer = only_peer(*link);
    check(peer != nullptr, "the peer resolved to a directed endpoint");
    if (peer == nullptr) {
        finish(std::move(link));
        return;
    }
    const std::vector<std::byte> reply(kReply, std::byte{0x7E});
    app.arm(peer, std::span<const std::byte>(reply));
    fake_httpd::instance().clear_sent_frames();
    const writes_t before = writes_on(809);
    check(read_without_idle(809, kFrames), "every frame is read with no idle step");
    check(writes_on(809).in_call - before.in_call == kInCall,
          "two replies were written in-call: the session's bound (ADR-0085 §7)");
    check(link->stats().rx_drain_waits == 0, "the drain did not park for the replies (#2942)");
    check(writes_on(809).flushed - before.flushed == kFrames - kInCall &&
              fake_httpd::instance().sent_frames().size() == kFrames,
          "the rest went out through the session's own queue, without waiting; nothing was "
          "dropped");
    app.arm(nullptr, {});
    finish(std::move(link));
}

/**
 * @brief Where a session's in-call replies start waiting in its queue, by reply size (#2916,
 *        #2942): each reply is charged its bytes in exact units with a one-segment floor, so
 *        the byte half of the bound (a quarter of the send buffer, 1440 B on the host's lwIP
 *        defaults) and the segment half (8 replies) each end the in-call writes where they
 *        would alone. The replies after that go out through the session's queue.
 */
void test_reply_sizes_park_where_the_bound_says() {
    std::printf("in-call replies stop where the segment or byte half of the bound ends:\n");
    struct case_t {
        std::size_t reply;  /**< @brief Bytes per in-call reply. */
        std::size_t frames; /**< @brief Replies written in-call before the rest queue. */
    };
    // 1440 B per drain and 8 segments: a small reply is one segment; from 240 B up the bytes
    // decide. 360 and 479 B fit four times (1440 and 1916 B are both past the bound only at
    // the fourth); 480 B is exactly a third.
    constexpr case_t kCases[] = {{16, 8},  {200, 8},  {360, 4}, {479, 4},
                                 {480, 3}, {1024, 2}, {1440, 1}};
    int fd = 850;
    for (const case_t& c : kCases) {
        auto link = fresh_link(fd);
        (void)fake_httpd::instance().run_pending();
        replier_t app;
        link->set_peer_receiver(app);
        tr::net::transport_t* const peer = only_peer(*link);
        if (peer == nullptr) {
            check(false, "the peer resolved to a directed endpoint");
            finish(std::move(link));
            return;
        }
        const std::vector<std::byte> reply(c.reply, std::byte{0x7E});
        app.arm(peer, std::span<const std::byte>(reply));
        fake_httpd::instance().clear_sent_frames();
        const writes_t before = writes_on(fd);
        const bool read = read_without_idle(fd, c.frames + 2);
        char what[96];
        std::snprintf(what, sizeof(what), "%zu B replies: %zu written in-call, no park", c.reply,
                      c.frames);
        check(read && writes_on(fd).in_call - before.in_call == c.frames &&
                  link->stats().rx_drain_waits == 0,
              what);
        check(writes_on(fd).flushed - before.flushed == 2 &&
                  fake_httpd::instance().sent_frames().size() == c.frames + 2,
              "  then the two past it go out through the session's queue");
        app.arm(nullptr, {});
        finish(std::move(link));
        ++fd;
    }
}

// ---------------------------------------------------------------------------
// 13 — replies past a session's bound wait in that session's own queue (#2942): the drain is
//      not parked for them, and they hold no other session's reply. They go out when the
//      handler that made them returns, in place, with nothing posted (#3091). With A's socket
//      refusing that flush, they stay staged, and B's reply is still written in its own call.
// ---------------------------------------------------------------------------
void test_replies_past_the_bound_do_not_hold_other_sessions() {
    constexpr std::size_t kReply = 480;  // a third of the byte half: three fit in-call
    constexpr std::size_t kAsks = 6;
    for (const bool a_refuses : {false, true}) {
        std::printf("a session whose replies pass its bound holds no other session back%s:\n",
                    a_refuses ? " (its socket refusing the flush)" : "");
        auto link = fresh_link(860);  // A
        (void)fake_httpd::instance().run_pending();
        replier_t app;
        link->set_peer_receiver(app);
        tr::net::transport_t* const a = only_peer(*link);
        claimed_session(861);  // B
        (void)fake_httpd::instance().run_pending();
        tr::net::transport_t* const b = newest_peer(*link);
        check(a != nullptr && b != nullptr, "both sessions resolved to directed endpoints");
        if (a == nullptr || b == nullptr) {
            finish(std::move(link));
            return;
        }
        (void)fake_httpd::run_idle_hooks();
        const std::vector<std::byte> reply(kReply, std::byte{0x7E});
        fake_httpd::instance().clear_sent_frames();
        if (a_refuses) fake_httpd::instance().set_nonblock_refusals(860, 1000);
        const writes_t a_before = writes_on(860);
        const writes_t b_before = writes_on(861);
        const std::size_t posted = fake_httpd::instance().work_posted();
        const std::byte body[8] = {};
        std::array<std::size_t, kAsks> flushed_after{};  // A's flushed writes after each frame
        std::atomic<int> step{0};
        std::thread httpd([&] {
            // A asks six times, each answered in-call with 480 B: twice what its bound holds.
            app.arm(a, std::span<const std::byte>(reply));
            for (std::size_t i = 0; i < kAsks; ++i) {
                (void)fake_httpd::instance().deliver_frame(860, std::span<const std::byte>(body));
                flushed_after[i] = writes_on(860).flushed - a_before.flushed;
            }
            step.store(1);
            // B asks once, in the same drain, and is answered.
            app.arm(b, std::span<const std::byte>(reply));
            (void)fake_httpd::instance().deliver_frame(861, std::span<const std::byte>(body));
            step.store(2);
        });
        const bool read = wait_until([&] { return step.load() == 2; });
        if (!read) (void)fake_httpd::run_idle_hooks();  // unpark so the join returns
        httpd.join();
        check(read, "A's frames and B's frame are all read with no idle step");
        check(link->stats().rx_drain_waits == 0, "the shared task never parked for A's replies");
        check(writes_on(861).in_call - b_before.in_call == 1,
              "B's reply was written in its own handler call, whatever A had staged");
        check(writes_on(860).in_call - a_before.in_call == 3,
              "A's first three replies were written in-call: its bound");
        check(fake_httpd::instance().work_posted() == posted, "nothing was posted for them");
        std::size_t to_a = 0;
        for (const auto& f : fake_httpd::instance().sent_frames()) to_a += f.fd == 860;
        if (!a_refuses) {
            check(flushed_after[2] == 0 && flushed_after[3] == 1 && flushed_after[4] == 2 &&
                      flushed_after[5] == 3 && to_a == kAsks,
                  "each past-bound reply went out through A's queue as its handler returned");
        } else {
            check(to_a == 3, "A's past-bound replies stay staged while its socket refuses");
            fake_httpd::instance().set_nonblock_refusals(860, 0);
            link->flush_held();
            while (fake_httpd::instance().run_pending() != 0) {
            }
            to_a = 0;
            for (const auto& f : fake_httpd::instance().sent_frames()) to_a += f.fd == 860;
            check(to_a == kAsks, "and go out, in order, on the application's flush_held");
        }
        app.arm(nullptr, {});
        finish(std::move(link));
    }
}

// ---------------------------------------------------------------------------
// 5 — the hook could not be installed: the link must NOT pace (it would wait forever).
// ---------------------------------------------------------------------------
/** @brief A hook that only occupies a slot. */
bool occupying_hook() { return true; }

void test_full_hook_table_leaves_the_link_unpaced() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("with core 0's idle-hook table full, the link reads without pausing:\n");
    // Fill IDF's eight per-core slots BEFORE the first link installs its hook (once per
    // process, so this case runs in its own process: `httpd_ws_drain_budget_test unhooked`).
    int filled = 0;
    while (esp_register_freertos_idle_hook_for_cpu(&occupying_hook, 0) == ESP_OK) ++filled;
    check(filled == 8, "the fake's per-core hook table holds eight, as IDF's does");
    auto link = fresh_link(805);
    const std::size_t total = 2 * kBudget + 1;
    ingress_t in(805, total, 8);
    check(wait_until([&] { return in.delivered() == total; }),
          "a sustained ingress past two budgets is read to the end, never parked");
    check(fake_httpd::semaphore_waiters() == 0, "nothing waits on the idle gate");
    check(link->stats().rx_drain_waits == 0,
          "and rx_drain_waits reads 0 — indistinguishable from an unsaturated link");
    finish(std::move(link));
    // Its in-call replies are not bounded either: with no drain to charge them to, none of
    // them is sent to the queue, however many the session draws (#2942).
    constexpr std::size_t kReplies = 8;  // four times the two 1 KiB replies a hooked core bounds
    link = fresh_link(806);
    (void)fake_httpd::instance().run_pending();
    replier_t app;
    link->set_peer_receiver(app);
    const std::byte probe[1] = {std::byte{0}};
    (void)fake_httpd::instance().deliver_frame(806, std::span<const std::byte>(probe));
    tr::net::transport_t* const peer = only_peer(*link);
    check(peer != nullptr, "the peer resolved to a directed endpoint");
    if (peer != nullptr) {
        const std::vector<std::byte> reply(1024, std::byte{0x7E});
        app.arm(peer, std::span<const std::byte>(reply));
        fake_httpd::instance().clear_sent_frames();
        check(read_without_idle(806, kReplies), "every frame is read with no idle step");
        check(fake_httpd::instance().sent_frames().size() == kReplies,
              "every reply was written in-call, none queued past a bound");
        app.arm(nullptr, {});
    }
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 13 — one session past what used to be its share does not hold another session (#2958).
// ---------------------------------------------------------------------------
/** @brief An application that answers every frame in-call, to the session that sent it. */
class responder_t {
   public:
    explicit responder_t(httpd_ws_link_t& link) : link_(link) {}
    void operator()(peer_handle_t from, std::span<const std::byte>) {
        const std::byte reply[4] = {};
        if (tr::net::transport_t* const to = link_.peer_link_of(from); to != nullptr)
            to->send(std::span<const std::byte>(reply));
    }

   private:
    httpd_ws_link_t& link_;
};

/** @brief Frames recorded for @p fd since the last clear. */
std::size_t frames_to(int fd) {
    std::size_t n = 0;
    for (const auto& f : fake_httpd::instance().sent_frames()) n += f.fd == fd ? 1 : 0;
    return n;
}

void test_one_session_past_its_share_does_not_hold_another() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("one session reading past half the budget does not hold another's READ:\n");
    auto link = fresh_link(850);  // A
    claimed_session(851);         // B
    (void)fake_httpd::run_idle_hooks();
    g_payload_reads.store(0);
    responder_t app(*link);
    link->set_peer_receiver(app);
    fake_httpd::instance().clear_sent_frames();
    const std::byte body[8] = {};
    std::atomic<int> step{0};
    // One thread plays the httpd task every session shares; the idle hook never fires.
    std::thread httpd([&] {
        (void)fake_httpd::instance().deliver_frame(851, std::span<const std::byte>(body));
        for (std::size_t i = 0; i < kBudget / 2 + 2; ++i)
            (void)fake_httpd::instance().deliver_frame(850, std::span<const std::byte>(body));
        step.store(1);
        (void)fake_httpd::instance().deliver_frame(851, std::span<const std::byte>(body));
        step.store(2);
    });
    const bool read = wait_until([&] { return step.load() == 2; });
    check(read, "B's READ is read while A is past half the budget, with no idle step");
    for (int i = 0; i < 4 && step.load() != 2; ++i) {  // unpark a drain that waited, so it joins
        (void)fake_httpd::run_idle_hooks();
        (void)wait_until([&] { return step.load() == 2 || fake_httpd::semaphore_waiters() == 1; });
    }
    httpd.join();
    check(read && frames_to(851) == 2, "and both of B's frames were answered in-call");
    check(link->stats().rx_drain_waits == 0, "nothing waited: no session's share parks the task");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 14 — the application's tick also ends the link-wide wait (#2958).
// ---------------------------------------------------------------------------
/**
 * @brief A drain parked at the link-wide ceiling on a core whose idle task never runs is
 *        released by the application's next `sweep` or `flush_held`, and starts a new drain.
 */
void test_the_application_tick_ends_a_park() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("the application's sweep and flush_held end a park the idle task cannot:\n");
    auto link = fresh_link(855);
    const std::byte body[8] = {};
    std::atomic<std::size_t> done{0};
    std::thread httpd([&] {
        for (std::size_t i = 0; i < 2 * kBudget + 2; ++i) {
            (void)fake_httpd::instance().deliver_frame(855, std::span<const std::byte>(body));
            done.fetch_add(1);
        }
    });
    check(wait_until([&] { return parked_after(kBudget); }),
          "the drain parks at the link's budget");
    (void)link->sweep(100, 0);
    check(wait_until([&] { return parked_after(2 * kBudget); }),
          "the application's sweep releases it, and a new drain parks at the budget again");
    link->flush_held();
    check(wait_until([&] { return done.load() == 2 * kBudget + 2; }),
          "flush_held releases it too, with the idle hook never run");
    for (int i = 0; i < 8 && done.load() != 2 * kBudget + 2; ++i) {  // a park nothing ended
        (void)fake_httpd::run_idle_hooks();
        (void)wait_until(
            [&] { return done.load() == 2 * kBudget + 2 || fake_httpd::semaphore_waiters() == 1; });
    }
    httpd.join();
    check(link->stats().rx_drain_waits == 2, "two waits, each ended by the application");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 15 — a release made while no drain waits is dropped (#2958): the httpd task clears the flag
//      as a wait begins, so the next park still waits for idle or a later tick.
// ---------------------------------------------------------------------------
void test_a_release_with_nothing_parked_is_dropped() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("a release made while nothing waits does not shorten the next wait:\n");
    auto link = fresh_link(870);
    (void)link->sweep(100, 0);
    link->flush_held();
    ingress_t in(870, kBudget + 2, 8);
    check(wait_until([&] { return parked_after(kBudget); }),
          "the drain still parks at the budget after two earlier releases");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(parked_after(kBudget), "and stays parked: nothing since the park began has ended it");
    check(link->stats().rx_drain_waits == 1, "one wait, which blocked");
    link->flush_held();
    check(wait_until([&] { return in.delivered() == kBudget + 2; }),
          "the first flush_held after the park began ends it");
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// 16 — a release that lands after the wait cleared the flag and checked it, just before it
//      blocks, still wakes it (#2958): the release side stores the flag, then gives any waiter.
// ---------------------------------------------------------------------------
void test_a_release_just_before_the_block_wakes_it() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    std::printf("a release between the wait's last check and its block wakes it:\n");
    auto link = fresh_link(875);
    // Runs on the httpd thread inside the fake xSemaphoreTake, before it blocks: the
    // window between the loop's check of the flag and the block.
    fake_httpd::set_before_take([&] { link->flush_held(); });
    ingress_t in(875, kBudget + 2, 8);
    check(wait_until([&] { return in.delivered() == kBudget + 2; }),
          "every frame is read, with no idle step and no later tick");
    check(link->stats().rx_drain_waits == 1, "one wait, counted: it reached the block");
    fake_httpd::set_before_take({});
    finish(std::move(link));
}

// ---------------------------------------------------------------------------
// bench: not a test. `httpd_ws_drain_budget_test bench <sessions> <payload> <frames> [run]`:
//      <sessions> sessions (1-16) each send <frames> frames of <payload> bytes on one httpd
//      thread, taking turns of [run] frames each (default 1: interleaved frame by frame; a
//      longer run is sessions bursting one after another), and an idle thread lets the core
//      idle as soon as the drain waits (frames_per_wait reads 0 when nothing waited). What it
//      reports first is COUNTED, the same on any host: the
//      waits, and the frames read per wait, which is how much every session together reads before
//      the shared task waits. The ns per frame is the host fake's cost, for a base-vs-head
//      comparison on one machine only; a wait's real price (the time until an ESP32 core
//      idles) is not in it. Builds against any tree whose link has stats().rx_drain_waits.
// ---------------------------------------------------------------------------
int run_bench(int sessions, std::size_t payload, std::size_t frames, std::size_t run) {
    if (sessions < 1 || sessions > 16 || frames == 0 || run == 0) {
        std::printf("usage: bench <sessions 1-16> <payload bytes> <frames per session> [run]\n");
        return 2;
    }
    constexpr int kFirstFd = 960;
    auto link = fresh_link(kFirstFd);
    for (int i = 1; i < sessions; ++i) claimed_session(kFirstFd + i);
    (void)fake_httpd::run_idle_hooks();
    const std::uint64_t waits_before = link->stats().rx_drain_waits;
    const std::vector<std::byte> body(payload, std::byte{0x5A});
    std::atomic<bool> done{false};
    std::thread idle([&] {
        while (!done.load()) {
            if (fake_httpd::semaphore_waiters() != 0) (void)fake_httpd::run_idle_hooks();
            std::this_thread::yield();
        }
    });
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t f = 0; f < frames; f += run)
        for (int i = 0; i < sessions; ++i)
            for (std::size_t r = f; r < std::min(f + run, frames); ++r)
                (void)fake_httpd::instance().deliver_frame(kFirstFd + i,
                                                           std::span<const std::byte>(body));
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    done.store(true);
    idle.join();
    const std::uint64_t waits = link->stats().rx_drain_waits - waits_before;
    const std::size_t total = frames * static_cast<std::size_t>(sessions);
    std::printf(
        "RESULT httpd-ws-drain sessions=%d payload=%zu run=%zu frames=%zu waits=%llu "
        "frames_per_wait=%.2f ns_per_frame=%.1f\n",
        sessions, payload, run, total, static_cast<unsigned long long>(waits),
        waits == 0 ? 0.0 : static_cast<double>(total) / static_cast<double>(waits),
        static_cast<double>(ns) / static_cast<double>(total));
    finish(std::move(link));
    return 0;
}

}  // namespace

// This suite links with --wrap=setsockopt (the keepalive suite does the same, with its own
// recorder): the fake's descriptors are not sockets, so the link's options are answered with
// success instead of failing with a WARN line each.
extern "C" int __real_setsockopt(int fd, int level, int optname, const void* val, socklen_t len);
extern "C" int __wrap_setsockopt(int fd, int level, int optname, const void* val, socklen_t len) {
    if (!fake_httpd::instance().owns_socket(fd))
        return __real_setsockopt(fd, level, optname, val, len);
    (void)level;
    (void)optname;
    (void)val;
    (void)len;
    return 0;
}

int main(int argc, char** argv) {
    std::printf("httpd_ws_link ingress drain budget (ADR-0085):\n");
    if constexpr (tr::net::kRxDrainFrames == 0 || tr::net::kRxDrainBytes == 0) {
        std::printf("SKIP: this build binds a zero drain budget; the cases assume both are set\n");
        return 0;
    }
    fake_httpd::instance().set_frame_hook([] { g_payload_reads.fetch_add(1); });
    fake_httpd::instance().set_sustained_ingress(true);  // the core idles only when told
    if (argc > 1 && std::string(argv[1]) == "bench") {
        if (argc < 5) {
            std::printf(
                "usage: bench <sessions 1-16> <payload bytes> <frames per session> [run]\n");
            return 2;
        }
        return run_bench(std::atoi(argv[2]), std::strtoul(argv[3], nullptr, 10),
                         std::strtoul(argv[4], nullptr, 10),
                         argc > 5 ? std::strtoul(argv[5], nullptr, 10) : 1);
    }
    if (argc > 1 && std::string(argv[1]) == "unhooked") {
        test_full_hook_table_leaves_the_link_unpaced();
    } else {
        test_sustained_ingress_yields_after_frame_budget();
        test_byte_budget_ends_a_drain_of_large_frames();
        test_an_idle_core_resets_the_drain();
        test_teardown_while_parked_joins_after_idle();
        test_egress_work_is_sent_from_inside_the_park();
        test_park_sends_each_frame_once();
        test_a_quiet_session_never_waits_for_a_flood();
        test_in_call_reply_bytes_end_a_drain();
        test_reply_sizes_park_where_the_bound_says();
        test_sessions_joining_in_turn_park_at_one_budget();
        test_an_in_call_reply_counts_for_a_stale_destination();
        test_a_session_closing_mid_drain();
        test_replies_past_the_bound_do_not_hold_other_sessions();
        test_one_session_past_its_share_does_not_hold_another();
        test_the_application_tick_ends_a_park();
        test_a_release_with_nothing_parked_is_dropped();
        test_a_release_just_before_the_block_wakes_it();
    }
    if (g_failures != 0) {
        std::printf("FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
