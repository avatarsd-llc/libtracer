/**
 * @file
 * @brief #2971 — the drain budget is the application's admission control: sized to the
 *        depth of the ring its worker task drains, a pipelining client never overflows it.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Same construction as the other httpd_ws suites: the REAL chip translation unit compiled
 * against the host fake of `esp_http_server`, frames pushed into the registered handler
 * from a thread that plays the httpd task, and "the core idled" a step the test takes.
 *
 * The application modelled here is the common split: the handler does not run an operation
 * in the call, it puts it on a small work ring (3 slots) that a worker task drains, and the
 * worker acknowledges each operation through the link from its own task. The worker runs
 * at a lower priority than the httpd task, so it gets the core only when httpd stops
 * reading: on the host, it drains the ring on each idle pass and nowhere else. An operation
 * that finds the ring full is refused with BACKPRESSURE. Poll READs, interleaved by the
 * client between its operations, are answered in the call and take no slot.
 *
 * The library does not hold one session's ingress (ESP-IDF's server selects for read,
 * level-triggered, so a socket left unread is selected again at once); what bounds how
 * many operations reach the ring between two worker turns is the drain budget,
 * `CONFIG_LIBTRACER_WS_SERVER_RX_DRAIN_FRAMES`. The suite is built twice:
 *
 *   - with the budget at 3, the ring's depth: at most 3 operations are admitted per pass and
 *     none is refused;
 *   - with the default budget of 32: one pass admits far more operations than the ring
 *     holds, and the overflow is refused, which is the failure the recipe in
 *     docs/reference/22-backpressure-and-sizing.md prevents.
 *
 * Everything is counted: operations admitted per pass, refusals, acknowledgements on the
 * wire. Nothing is timed.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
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

/** @brief Payloads the link has taken off the socket. */
std::atomic<std::size_t> g_payload_reads{0};

/** @brief Wait (test-side; the library reads no clock) until @p done holds, or 5 s pass. */
bool wait_until(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

/** @brief The first byte of a client frame: an operation, or a poll READ. */
constexpr std::byte kOp{'O'};
constexpr std::byte kPoll{'P'};

/** @brief Slots in the application's work ring. */
constexpr std::size_t kRingSlots = 3;

/**
 * @brief The application: a handler that rings operations for its worker and answers polls
 *        in the call, and a worker that drains the ring and acknowledges from its own task.
 */
class app_t {
   public:
    void arm(tr::net::transport_t* peer) { peer_ = peer; }

    /** @brief The handler, on the httpd task. */
    void operator()(peer_handle_t, std::span<const std::byte> frame) {
        if (frame.empty() || peer_ == nullptr) return;
        if (frame[0] == kPoll) {
            const std::byte value[2] = {kPoll, std::byte{0}};
            peer_->send(std::span<const std::byte>(value));  // answered in the call
            return;
        }
        const std::lock_guard lock(m_);
        ++ops_seen_;
        if (ring_ < kRingSlots) {
            ++ring_;
            return;
        }
        ++refused_;  // the ring is full: BACKPRESSURE, answered in the call
        const std::byte busy[2] = {kOp, std::byte{0xBB}};
        peer_->send(std::span<const std::byte>(busy));
    }

    /** @brief The worker's turn, on its own (lower-priority) task: run and ack what it holds. */
    void worker_turn() {
        std::size_t n = 0;
        {
            const std::lock_guard lock(m_);
            n = std::exchange(ring_, 0);
            done_ += n;
        }
        const std::byte ack[2] = {kOp, std::byte{0xAC}};
        for (std::size_t i = 0; i < n; ++i) peer_->send(std::span<const std::byte>(ack));
    }

    [[nodiscard]] std::size_t ops_seen() const {
        const std::lock_guard lock(m_);
        return ops_seen_;
    }
    [[nodiscard]] std::size_t refused() const {
        const std::lock_guard lock(m_);
        return refused_;
    }
    [[nodiscard]] std::size_t done() const {
        const std::lock_guard lock(m_);
        return done_;
    }

   private:
    mutable std::mutex m_;
    tr::net::transport_t* peer_ = nullptr;
    std::size_t ring_ = 0;
    std::size_t ops_seen_ = 0;
    std::size_t refused_ = 0;
    std::size_t done_ = 0;
};

/** @brief The only peer of @p link, as a directed endpoint. */
tr::net::transport_t* only_peer(httpd_ws_link_t& link) {
    std::string name;
    link.enumerate_peers([&name](std::string_view p) { name = std::string(p); });
    return name.empty() ? nullptr : link.peer_link(name);
}

/** @brief What one pipelined run counted. */
struct run_t {
    std::size_t ops = 0;          /**< @brief Operations the client sent. */
    std::size_t passes = 0;       /**< @brief Worker turns (idle passes) the run took. */
    std::size_t max_per_pass = 0; /**< @brief Most operations admitted between two turns. */
    std::size_t refused = 0;      /**< @brief Operations refused with BACKPRESSURE. */
    std::size_t done = 0;         /**< @brief Operations the worker ran and acknowledged. */
    std::size_t on_wire = 0;      /**< @brief Frames the client received. */
    std::size_t polls = 0;        /**< @brief Poll READs the client sent. */
};

/**
 * @brief A client pipelining @p ops operations, a poll READ after every second one, on one
 *        session, while the httpd task reads at the build's drain budget and the worker gets
 *        a turn only on an idle pass.
 */
run_t pipelined_run(int fd, std::size_t ops) {
    auto link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                    tr::net::httpd_ws_config_t{.peer_named = true});
    fake_httpd::instance().open_session(fd);
    const std::byte claim[1] = {kPoll};
    (void)fake_httpd::instance().deliver_frame(fd, std::span<const std::byte>(claim));
    (void)fake_httpd::run_idle_hooks();  // a fresh drain
    (void)fake_httpd::instance().run_pending();
    app_t app;
    link->set_peer_receiver(app);
    tr::net::transport_t* const peer = only_peer(*link);
    run_t r;
    check(peer != nullptr, "the client resolved to a directed endpoint");
    if (peer == nullptr) {
        link.reset();
        fake_httpd::instance().close_all();
        return r;
    }
    app.arm(peer);
    fake_httpd::instance().clear_sent_frames();
    std::vector<std::vector<std::byte>> frames;
    for (std::size_t i = 0; i < ops; ++i) {
        frames.push_back({kOp, std::byte{static_cast<unsigned char>(i)}});
        if (i % 2 == 1) frames.push_back({kPoll, std::byte{0}});
    }
    r.ops = ops;
    r.polls = frames.size() - ops;
    g_payload_reads.store(0);
    // The httpd task: drain the control queue (the worker's acks), then the next readable
    // frame, as long as the client keeps the socket readable.
    std::atomic<bool> finished{false};
    std::thread httpd([&] {
        for (const auto& f : frames) {
            (void)fake_httpd::instance().run_pending();
            (void)fake_httpd::instance().deliver_frame(fd, std::span<const std::byte>(f));
        }
        (void)fake_httpd::instance().run_pending();
        finished.store(true);
    });
    // Each time httpd stops reading (parked on the drain budget), the core idles: the worker
    // takes its turn, then the idle hook releases the drain.
    std::size_t seen_at_turn = 0;
    std::size_t reads_at_turn = 0;
    bool stuck = false;
    while (!finished.load()) {
        const bool stopped = wait_until([&] {
            return finished.load() ||
                   (fake_httpd::semaphore_waiters() == 1 && g_payload_reads.load() > reads_at_turn);
        });
        if (!stopped) {
            stuck = true;
            (void)fake_httpd::run_idle_hooks();
            break;
        }
        const std::size_t seen = app.ops_seen();
        r.max_per_pass = std::max(r.max_per_pass, seen - seen_at_turn);
        seen_at_turn = seen;
        reads_at_turn = g_payload_reads.load();
        app.worker_turn();
        ++r.passes;
        if (!finished.load()) (void)fake_httpd::run_idle_hooks();
    }
    httpd.join();
    check(!stuck, "the httpd task either parked or finished at every step");
    r.max_per_pass = std::max(r.max_per_pass, app.ops_seen() - seen_at_turn);
    app.worker_turn();  // the last turn, after the client stopped sending
    (void)fake_httpd::instance().run_pending();
    while (fake_httpd::instance().run_pending() != 0) {
    }
    r.refused = app.refused();
    r.done = app.done();
    for (const auto& f : fake_httpd::instance().sent_frames()) r.on_wire += f.fd == fd;
    app.arm(nullptr);
    link.reset();
    fake_httpd::instance().close_all();
    return r;
}

void test_budget_sizes_admission() {
    constexpr std::size_t kBudget = tr::net::kRxDrainFrames;
    constexpr std::size_t kOps = 48;
    std::printf("a pipelining client against a %zu-slot work ring, drain budget %zu:\n", kRingSlots,
                kBudget);
    const run_t r = pipelined_run(990, kOps);
    std::printf(
        "  RESULT ingress-admission budget=%zu ops=%zu passes=%zu max_per_pass=%zu refused=%zu "
        "done=%zu\n",
        kBudget, r.ops, r.passes, r.max_per_pass, r.refused, r.done);
    check(r.done + r.refused == r.ops, "every operation was either run or refused");
    check(r.on_wire == r.ops + r.polls, "every operation and poll got exactly one answer");
    if constexpr (kBudget <= kRingSlots) {
        check(r.max_per_pass <= kRingSlots, "no pass admits more operations than the ring holds");
        check(r.refused == 0, "no operation is refused with BACKPRESSURE");
    } else {
        check(r.max_per_pass > kRingSlots,
              "one pass admits more operations than the ring holds: the worker never ran");
        check(r.refused > 0, "and the overflow is refused with BACKPRESSURE");
    }
}

}  // namespace

int main() {
    std::printf("httpd_ws_link ingress admission against an application work ring (#2971):\n");
    if constexpr (tr::net::kRxDrainFrames == 0) {
        std::printf("SKIP: this build binds no frame budget\n");
        return 0;
    }
    fake_httpd::instance().set_frame_hook([] { g_payload_reads.fetch_add(1); });
    fake_httpd::instance().set_sustained_ingress(true);  // the core idles only when told
    test_budget_sizes_admission();
    if (g_failures != 0) {
        std::printf("FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
