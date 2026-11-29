/**
 * @file
 * @brief #2963 — after a multi-session load on the httpd WS link stops, every block it held
 *        returns to its source and every session goes back to idle.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The REAL chip translation unit (`integrations/esp-idf/libtracer/httpd_ws_link.cpp`) against
 * the host fake of `esp_http_server`, behind a real `graph_t` and `fwd_router_t`. The link's
 * three stores (`memory.rx`, `memory.state`, `memory.io`) draw from ONE bounded
 * `pool_source_t`, through a counting source that records what is handed out and not yet
 * returned, so a block any of them still holds after the load shows up as one number
 * against its baseline. (The pool's own `in_use` cannot be that number: it counts bytes
 * carved from the slab, recycled blocks included, so it only grows.) The counter also
 * checks every release against its allocation, as the seam's sized reclaim requires.
 *
 * The load: a busy session with five READs in flight per round, a second busy session whose
 * socket refuses its first writes (so its replies wait in its own queue and its frames are
 * held on a full socket), and a quiet session reading now and then. Small and large (above
 * 1 KiB) values are read, while the application writes the small one and calls
 * `flush_held` from its own thread. Then the load stops and the application does what an
 * application does: `sweep` and `flush_held` on its tick, with the core idling. Pinned:
 *
 *   1. the bytes and blocks held are back at the baseline taken after the sessions were
 *      claimed, every release matched its allocation, and the pool refused nothing;
 *   2. every session is idle: `sweep` reports no session owing anything, every slot of the
 *      large class the 3,000 B replies went through is free (the link's own count: the
 *      class's storage is one block drawn at construction, so the pool cannot see a slot),
 *      nothing is queued to the httpd task and no drain is parked;
 *   3. every session was answered, none was condemned, and no reply was refused;
 *   4. an idle session holds nothing but its entry in the session table, which grows on
 *      demand from `memory.state`, is recycled in place and is returned by the destructor:
 *      closing the sessions changes nothing, and a second round of sessions on the same link
 *      under the same load reuses the table and settles to exactly the same level.
 */

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "fake_httpd.hpp"
#include "fwd_frame_builder.hpp"
#include "libtracer/byteorder.hpp"
#include "libtracer/fwd_router.hpp"
#include "libtracer/graph.hpp"
#include "libtracer/mem_poly_ptr.hpp"
#include "libtracer/mem_source.hpp"
#include "libtracer/tlv_emit.hpp"
#include "libtracer_esp/httpd_ws_link.hpp"
#include "test_values.hpp"

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::net::httpd_ws_link_t;
using tr::testing::b_fwd;
using tr::testing::b_path;
using tr::testing::make_value;
using tr::wire::opt_t;
using tr::wire::type_t;

int g_failures = 0;
void check(bool ok, std::string_view what) {
    std::printf("  [%s] %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

/** @brief The fake server's handle, as the adopting constructor takes it. */
httpd_handle_t handle() { return static_cast<httpd_handle_t>(&fake_httpd::instance()); }

/** @brief Run the httpd task's own loop until its control queue is empty. */
std::size_t run_server() {
    std::size_t ran = 0;
    for (std::size_t n = fake_httpd::instance().run_pending(); n != 0;
         n = fake_httpd::instance().run_pending())
        ran += n;
    return ran;
}

/** @brief Frames @p fd was sent: in the handler call, or by a queued send. */
std::size_t frames_to(int fd) {
    std::size_t n = 0;
    for (const fake_httpd::server_t::sent_frame_t& f : fake_httpd::instance().sent_frames())
        if (f.fd == fd) ++n;
    return n + (fake_httpd::instance().wire(fd).empty() ? 0 : 1);
}

/** @brief A `VALUE` TLV of @p n bytes, its first four the little-endian @p tag. */
std::vector<std::byte> b_value(std::size_t n, std::uint32_t tag) {
    std::vector<std::byte> raw(n, std::byte{0x5A});
    tr::detail::store_le<std::uint32_t>(std::span<std::byte>(raw).first(4), tag);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/**
 * @brief A source in front of the pool that counts what is held: every block handed out and
 *        not yet returned, by address, so a release that does not match its allocation (an
 *        unknown block, or another size or alignment) is counted too.
 */
class held_source_t final : public tr::mem::block_source_t {
   public:
    explicit held_source_t(tr::mem::block_source_t& to) noexcept
        : block_source_t("held"), to_(to) {}

    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        void* p = to_.try_alloc(bytes, align);
        if (p != nullptr) {
            const std::lock_guard lock(m_);
            live_[p] = {bytes, align};
            bytes_ += bytes;
        }
        return p;
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        {
            const std::lock_guard lock(m_);
            const auto it = live_.find(p);
            if (it == live_.end() || it->second.bytes != bytes || it->second.align != align) {
                ++mismatched_;
            } else {
                bytes_ -= bytes;
                live_.erase(it);
            }
        }
        to_.release(p, bytes, align);
    }

    /** @brief Bytes handed out and not yet returned. */
    [[nodiscard]] std::size_t bytes() {
        const std::lock_guard lock(m_);
        return bytes_;
    }
    /** @brief Blocks handed out and not yet returned. */
    [[nodiscard]] std::size_t blocks() {
        const std::lock_guard lock(m_);
        return live_.size();
    }
    /** @brief Releases that matched no allocation, or not its size and alignment. */
    [[nodiscard]] std::size_t mismatched() {
        const std::lock_guard lock(m_);
        return mismatched_;
    }

   private:
    struct block_t {
        std::size_t bytes = 0;
        std::size_t align = 0;
    };
    tr::mem::block_source_t& to_;
    std::mutex m_;
    std::map<void*, block_t> live_;
    std::size_t bytes_ = 0;
    std::size_t mismatched_ = 0;
};

/**
 * @brief One bounded pool for all three of the link's stores, as an integrator injects it,
 *        with the counter in front of it.
 */
struct pool_t {
    std::vector<std::byte> slab = std::vector<std::byte>(512 * 1024);
    std::array<tr::mem::size_class_t, 32> classes{};
    tr::mem::pool_source_t<> source{{slab.data(), slab.size()}, {classes.data(), classes.size()}};
    held_source_t held{source};
    tr::mem::source_backend_t backend{held};

    /** @brief What is held, in bytes and blocks. */
    struct level_t {
        std::size_t bytes = 0;
        std::size_t blocks = 0;
        bool operator==(const level_t&) const = default;
    };
    [[nodiscard]] level_t level() { return {held.bytes(), held.blocks()}; }
};

/** @brief The send bound the link is built with: short, so a refused write costs little. */
constexpr std::uint32_t kSendBoundMs = 20;

/** @brief One round's sessions: their descriptors. */
struct fds_t {
    int busy = 0;  /**< @brief Five READs in flight per round. */
    int held = 0;  /**< @brief The same, on a socket that refuses its first writes. */
    int quiet = 0; /**< @brief A READ now and then. */
    [[nodiscard]] std::array<int, 3> all() const { return {busy, held, quiet}; }
};
/** @brief The held session's socket refuses this many writes, then takes everything. */
constexpr std::size_t kRefusedWrites = 8;

/** @brief Open and claim every session (a session is claimed by its first frame). */
void claim_sessions(httpd_ws_link_t& link, const fds_t& fds, const std::vector<std::byte>& read) {
    for (const int fd : fds.all()) {
        (void)fake_httpd::instance().open_session(fd);
        (void)fake_httpd::instance().deliver_frame(fd, read);
    }
    (void)run_server();
    (void)fake_httpd::run_idle_hooks();
    (void)link.sweep(1, 0);
    (void)run_server();
}

/**
 * @brief The load, then the application's settling. The busy, held and quiet sessions read
 *        small and large values on the httpd thread while the application writes the small
 *        one and calls `flush_held` from its own thread; then the application's tick, with
 *        the core idling, until no session owes anything.
 * @return The last `sweep` result: 0 once no session owes anything.
 */
template <class Write>
std::uint64_t run_load_and_settle(httpd_ws_link_t& link, const fds_t& fds, const Write& write_small,
                                  std::uint64_t& now) {
    const std::vector<std::byte> read_small =
        b_fwd(fwd_op_t::READ, b_path({"small"}), b_path({"cli"}));
    const std::vector<std::byte> read_large =
        b_fwd(fwd_op_t::READ, b_path({"large"}), b_path({"cli"}));
    std::vector<fake_httpd::send_result_t> script(kRefusedWrites,
                                                  fake_httpd::send_result_t::TIMEOUT);
    script.push_back(fake_httpd::send_result_t::FULL);
    fake_httpd::instance().set_send_script(fds.held, script);

    std::atomic<bool> stop{false};
    std::thread app([&] {
        for (std::uint32_t i = 1; !stop.load(); ++i) {
            write_small(i);
            link.flush_held();
            std::this_thread::yield();
        }
    });
    std::thread httpd([&] {
        constexpr int kRounds = 120;
        constexpr int kInFlight = 5;
        for (int round = 0; round < kRounds; ++round) {
            for (int i = 0; i < kInFlight; ++i) {
                const std::vector<std::byte>& read = (i % 2 == 0) ? read_small : read_large;
                (void)fake_httpd::instance().deliver_frame(fds.busy, read);
                (void)fake_httpd::instance().deliver_frame(fds.held, read);
            }
            if (round % 5 == 0) (void)fake_httpd::instance().deliver_frame(fds.quiet, read_large);
            (void)run_server();
        }
    });
    httpd.join();
    stop.store(true);
    app.join();

    std::uint64_t owed = 1;
    for (int tick = 0; tick < 50 && owed != 0; ++tick) {
        link.flush_held();
        (void)run_server();
        (void)fake_httpd::run_idle_hooks();
        owed = link.sweep(now, 0);
        (void)run_server();
        now += 100;
    }
    return owed;
}

/** @brief Print @p got against @p want when they differ. */
void report(const char* what, const pool_t::level_t& got, const pool_t::level_t& want) {
    if (got != want)
        std::printf("    %s: held %zu B in %zu blocks, want %zu B in %zu blocks\n", what, got.bytes,
                    got.blocks, want.bytes, want.blocks);
}

/** @brief Close every session and let the link and the application see it. */
void close_sessions(httpd_ws_link_t& link, std::uint64_t now) {
    fake_httpd::instance().close_all();
    (void)run_server();
    (void)link.sweep(now, 0);
    (void)run_server();
}

void load_stops_and_everything_returns() {
    std::printf("#2963 httpd WS: after the load stops, every block returns and sessions idle:\n");
    fake_httpd::instance().close_all();
    (void)run_server();
    fake_httpd::instance().clear_sent_frames();

    pool_t pool;
    graph_t g;
    const auto small = g.register_vertex(*path_t::parse("/small"), role_t::STORED_VALUE);
    const auto large = g.register_vertex(*path_t::parse("/large"), role_t::STORED_VALUE);
    (void)g.write(small, make_value(b_value(32, 0)));
    (void)g.write(large, make_value(b_value(3000, 0)));
    const auto write_small = [&](std::uint32_t i) {
        (void)g.write(small, make_value(b_value(32, i)));
    };
    fwd_router_t router(g);
    auto link = tr::mem::make_poly<httpd_ws_link_t>(
        tr::mem::net_source(), handle(), "/ws",
        tr::net::httpd_ws_config_t{
            .peer_named = false,
            .send_timeout_ms = kSendBoundMs,
            // The 3,000 B replies go through the large class (#2963 review): its storage is
            // one block drawn at construction, so a slot never given back shows only in the
            // link's own count, which the test reads.
            .tx_large = {.bytes = 4096, .slots = 2},
            .memory = {.rx = &pool.backend, .io = &pool.held, .state = &pool.held}});
    check(router.attach_link("cli", *link), "the link is a routed child");
    (void)run_server();
    const std::vector<std::byte> read_small =
        b_fwd(fwd_op_t::READ, b_path({"small"}), b_path({"cli"}));

    // Round 1.
    const pool_t::level_t before_sessions = pool.level();
    constexpr fds_t kRound1{.busy = 940, .held = 941, .quiet = 942};
    claim_sessions(*link, kRound1, read_small);
    const pool_t::level_t baseline = pool.level();
    check(baseline.bytes > before_sessions.bytes, "the sessions draw from the pool");
    fake_httpd::instance().clear_sent_frames();
    std::uint64_t now = 100;
    const std::uint64_t owed = run_load_and_settle(*link, kRound1, write_small, now);

    const httpd_ws_link_t::stats_t st = link->stats();
    const pool_t::level_t settled = pool.level();
    check(settled == baseline, "every block the load drew is back in the pool");
    report("after the load", settled, baseline);
    check(pool.held.mismatched() == 0, "every release matched its allocation");
    check(pool.source.overflowed() == 0 && pool.source.refused() == 0,
          "no class slot overflowed and the pool refused nothing");
    check(owed == 0, "sweep reports no session owing anything");
    check(st.tx_large_peak != 0, "the large replies went through the large class");
    check(link->tx_large_in_use() == 0, "and every large slot is free again");
    check(run_server() == 0, "nothing is queued to the httpd task");
    check(fake_httpd::semaphore_waiters() == 0, "no drain is parked");
    for (const int fd : kRound1.all()) check(frames_to(fd) != 0, "every session was answered");
    check(st.sessions_condemned == 0, "no session was condemned");
    check(st.enqueue_drops == 0 && st.tx_large_dropped == 0, "and no reply was refused");
    check(fake_httpd::instance().writes(kRound1.held) > kRefusedWrites,
          "the held session's socket refused writes and then took the rest");

    close_sessions(*link, now);
    const pool_t::level_t closed = pool.level();
    check(closed == baseline,
          "closing the idle sessions changes nothing: an idle session holds only its "
          "table entry");
    report("after the close", closed, baseline);

    // Round 2, on the same link: the table is recycled, so nothing grows.
    fake_httpd::instance().clear_sent_frames();
    // Fresh descriptors: new clients, landing in the table's recycled slots.
    constexpr fds_t kRound2{.busy = 950, .held = 951, .quiet = 952};
    claim_sessions(*link, kRound2, read_small);
    check(pool.level() == baseline, "a second round of sessions reuses the table");
    report("second round's claim", pool.level(), baseline);
    const std::uint64_t owed2 = run_load_and_settle(*link, kRound2, write_small, now);
    check(owed2 == 0 && pool.level() == baseline,
          "the same load settles to the same level, with no session owing anything");
    report("after the second load", pool.level(), baseline);
    check(link->tx_large_in_use() == 0, "and every large slot is free again");
    close_sessions(*link, now);
    check(pool.level() == closed, "and closing them leaves what the first round left");
    report("after the second close", pool.level(), closed);
    check(pool.held.mismatched() == 0, "every release matched its allocation, both rounds");

    (void)router.remove_child("cli");
    link.reset();
    (void)run_server();
}

}  // namespace

int main() {
    load_stops_and_everything_returns();
    if (g_failures == 0) {
        std::printf("httpd_ws_load_settles: OK\n");
        return 0;
    }
    std::printf("httpd_ws_load_settles: %d FAILURES\n", g_failures);
    return 1;
}
