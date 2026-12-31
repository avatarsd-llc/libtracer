/**
 * @file
 * @brief #55 (increment 2) — can_transport_t SocketCAN-binding tests over an in-memory fake link,
 * so they pass in plain Docker with NO kernel CAN (vcan).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A
 * fake_can_bus_t wires two (or three) fake_link_t endpoints; each endpoint drains
 * its inbound queue on a worker thread, so the transport's receive path is genuinely
 * cross-thread (TSan-meaningful), mirroring socketcan_link_t's real recv thread.
 *
 * Coverage:
 *   - multi-CAN-frame TLV round-trips byte-exact, both CLASSIC and CAN-FD;
 *   - single-frame TLV round-trips (the lean-value path);
 *   - the dynamic identity↔path map learns the in-band advertise binding;
 *   - CAN-FD egress DLC padding is correct (tail window padded up the DLC lattice)
 *     yet the delivered frame is trimmed byte-exact;
 *   - lifecycle is clean (construct → send → destruct, no leaks/races).
 *
 * The real-vcan end-to-end smoke test lives in the can-vcan-e2e CI job.
 */

#include "libtracer/can/transport_can.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "factory_refusal.hpp"
#include "libtracer/can/can.hpp"
#include "libtracer/can/can_framing.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_pool.hpp"
#include "libtracer/platform/wait.hpp"
#include "link_teardown_table.hpp"
#include "test_support.hpp"

// #2022: a raw CAN link is destroyed as the class it is (or through `poly_ptr_t`), never
// through `can_link_t`.
static_assert(!std::is_destructible_v<tr::net::can_link_t>);
static_assert(std::is_destructible_v<tr::net::can_transport_t>);

namespace tr::net {

/** @brief The test-only door `transport_can.hpp` declares (#2262): reads the lap-fence parks. */
struct can_transport_test_door_t {
    /** @brief How many times a send on @p t parked at the lap fence. */
    static std::size_t fence_waits(const can_transport_t& t) {
        return t.tx_fence_waits_.load(std::memory_order_relaxed);
    }
};

}  // namespace tr::net

namespace {

/** @brief A whole advertise frame in a `std::vector`: the stack header from
 *         `can::encode_advertise_header`, then the path bytes; empty when the advertise
 *         is unencodable. */
[[maybe_unused]] std::vector<std::byte> advertise_vec(const tr::net::can::advertise_t& a) {
    std::array<std::byte, tr::net::can::kAdvertiseHeaderSize> header{};
    if (!tr::net::can::encode_advertise_header(header, a, a.path)) return {};
    std::vector<std::byte> out(header.begin(), header.end());
    for (const char c : a.path) out.push_back(static_cast<std::byte>(c));
    return out;
}

using namespace std::chrono_literals;
namespace can = tr::net::can;

using tr::testing::check;

// ---------------------------------------------------------------------------
// In-memory fake CAN bus + link (the test seam impl of can_link_t).
// ---------------------------------------------------------------------------

class fake_link_t;

class fake_can_bus_t {
   public:
    void attach(fake_link_t* l) {
        const std::lock_guard lock(m_);
        links_.push_back(l);
    }
    void detach(fake_link_t* l) {
        const std::lock_guard lock(m_);
        for (auto it = links_.begin(); it != links_.end(); ++it) {
            if (*it == l) {
                links_.erase(it);
                break;
            }
        }
    }
    void broadcast(fake_link_t* from, const tr::net::can_frame_data_t& f);
    /**
     * @brief Suppress delivery of every frame `pred` accepts — the bus LOSING a frame.
     *
     * A real CAN bus drops frames, and a lost data slice is what leaves a receiver
     * holding an incomplete group. Modelled at the link seam rather than by hand-building
     * frames, so the sender stays the real `can_transport_t::send` path throughout.
     * `nullptr` restores a lossless bus.
     */
    void set_drop(std::function<bool(const tr::net::can_frame_data_t&)> pred) {
        const std::lock_guard lock(m_);
        drop_ = std::move(pred);
    }

   private:
    std::mutex m_;
    std::vector<fake_link_t*> links_;
    std::function<bool(const tr::net::can_frame_data_t&)> drop_;
};

class fake_link_t : public tr::net::can_link_t {
   public:
    explicit fake_link_t(fake_can_bus_t& bus) : bus_(bus) { bus_.attach(this); }
    ~fake_link_t() {
        bus_.detach(this);
        {
            const std::lock_guard lock(m_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    fake_link_t(const fake_link_t&) = delete;
    fake_link_t& operator=(const fake_link_t&) = delete;

    void write_raw(const tr::net::can_frame_data_t& f) override { bus_.broadcast(this, f); }
    void on_receive(rx_fn_t rx) override {
        const std::lock_guard lock(m_);
        rx_ = std::move(rx);
    }
    /** @brief The seam's second phase (#1186): nothing is delivered before this. */
    void start() override {
        if (!worker_.joinable()) worker_ = std::thread([this] { run(); });
    }
    void enqueue(const tr::net::can_frame_data_t& f) {
        const std::lock_guard lock(m_);
        q_.push_back(f);
        cv_.notify_one();
    }

   private:
    void run() {
        // A receive thread runs link callbacks, as the SocketCAN and TWAI links' threads do.
        const tr::net::callback_thread_scope_t delivering;
        std::unique_lock lock(m_);
        while (true) {
            cv_.wait(lock, [this] { return stop_ || !q_.empty(); });
            if (stop_ && q_.empty()) return;
            tr::net::can_frame_data_t f = q_.front();
            q_.pop_front();
            rx_fn_t rx = rx_;
            lock.unlock();
            if (rx) rx(f);
            lock.lock();
        }
    }

    fake_can_bus_t& bus_;
    rx_fn_t rx_;
    std::deque<tr::net::can_frame_data_t> q_;
    std::mutex m_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread worker_;
};

void fake_can_bus_t::broadcast(fake_link_t* from, const tr::net::can_frame_data_t& f) {
    const std::lock_guard lock(m_);
    if (drop_ && drop_(f)) return;  // the bus lost this one
    for (auto* l : links_) {
        if (l != from) l->enqueue(f);
    }
}

/** @brief A passive endpoint that records every frame it sees on the bus (a sniffer). */
class frame_tap_t {
   public:
    explicit frame_tap_t(fake_can_bus_t& bus) : link_(bus) {
        link_.on_receive([this](const tr::net::can_frame_data_t& f) {
            const std::lock_guard lock(m_);
            frames_.push_back(f);
        });
        link_.start();
    }
    [[nodiscard]] std::vector<tr::net::can_frame_data_t> snapshot() {
        const std::lock_guard lock(m_);
        return frames_;
    }
    /**
     * @brief Poll until at least `n` frames have been recorded (the tap drains on its own worker
     *        thread, so it may lag the data path that already delivered).
     */
    void wait_for_count(std::size_t n, std::chrono::milliseconds budget) {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (std::chrono::steady_clock::now() < deadline) {
            {
                const std::lock_guard lock(m_);
                if (frames_.size() >= n) return;
            }
            std::this_thread::sleep_for(5ms);
        }
    }

   private:
    fake_link_t link_;
    std::mutex m_;
    std::vector<tr::net::can_frame_data_t> frames_;
};

/** @brief A receiver sink that captures delivered frames for the test thread. */
class sink_t {
   public:
    void on(std::span<const std::byte> f) {
        const std::lock_guard lock(m_);
        last_.assign(f.begin(), f.end());
        ++count_;
        cv_.notify_all();
    }
    /** @brief Wait until at least `n` frames have been delivered (or the deadline passes). */
    bool wait_for_count(std::size_t n, std::chrono::milliseconds budget) {
        std::unique_lock lock(m_);
        return cv_.wait_for(lock, budget, [&] { return count_ >= n; });
    }
    [[nodiscard]] std::vector<std::byte> last() {
        const std::lock_guard lock(m_);
        return last_;
    }
    /** @brief How many frames have been delivered so far (an EXACT count, not a floor). */
    [[nodiscard]] std::size_t count() {
        const std::lock_guard lock(m_);
        return count_;
    }

   private:
    std::mutex m_;
    std::condition_variable cv_;
    std::vector<std::byte> last_;
    std::size_t count_ = 0;
};

std::vector<std::byte> make_payload(std::size_t n) {
    std::vector<std::byte> v(n);
    for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<std::byte>((i * 7 + 3) & 0xFF);
    return v;
}

bool equal_bytes(const std::vector<std::byte>& a, const std::vector<std::byte>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

/** @brief Poll `cond` until it holds or `budget` elapses (the RX path runs off-thread). */
template <class Fn>
bool wait_until(Fn cond, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) return true;
        std::this_thread::sleep_for(2ms);
    }
    return cond();
}

/**
 * @brief Emit `adv` as node `node`'s control-slot byte stream, in CLASSIC ≤8B windows —
 *        exactly what `can_transport_t::emit_advertise` puts on the wire.
 */
void inject_advertise(fake_link_t& link, std::uint16_t node, const can::advertise_t& adv) {
    const std::vector<std::byte> bytes = advertise_vec(adv);
    const std::uint32_t control_id = can::encode_can_id({0, node, tr::net::kCanControlEndpoint});
    for (std::size_t off = 0; off < bytes.size(); off += 8) {
        tr::net::can_frame_data_t f;
        f.id = control_id;
        f.fd = false;
        const std::size_t n = std::min<std::size_t>(8, bytes.size() - off);
        std::memcpy(f.data.data(), bytes.data() + off, n);
        f.len = static_cast<std::uint8_t>(n);
        link.write_raw(f);
    }
}

/** @brief Emit one raw 8-byte data slice from node `node` on `endpoint`. */
void inject_data(fake_link_t& link, std::uint16_t node, std::uint16_t endpoint) {
    tr::net::can_frame_data_t f;
    f.id = can::encode_can_id({0, node, endpoint});
    f.fd = false;
    f.len = 8;
    for (std::size_t i = 0; i < 8; ++i) f.data[i] = static_cast<std::byte>(endpoint + i);
    link.write_raw(f);
}

/** @brief A pass-through receive backend that counts the segments it served (thread-safe). */
class counting_backend_t final : public tr::mem::mem_backend_t {
   public:
    counting_backend_t() noexcept : mem_backend_t("counting") {}
    tr::view::segment_t* alloc(std::size_t size,
                               tr::mem::alloc_hint_t hint = tr::mem::alloc_hint_t::NONE) override {
        allocs.fetch_add(1, std::memory_order_relaxed);
        return tr::mem::heap_backend().alloc(size, hint);
    }
    void destroy(tr::view::segment_t* seg) noexcept override {
        tr::mem::heap_backend().destroy(seg);
    }
    std::size_t alignment() const noexcept override { return tr::mem::heap_backend().alignment(); }
    std::size_t max_segment_size() const noexcept override {
        return tr::mem::heap_backend().max_segment_size();
    }
    tr::mem::mem_space_t space() const noexcept override { return tr::mem::heap_backend().space(); }

    std::atomic<std::size_t> allocs{0}; /**< @brief Segments served. */
};

/** @brief The shared shape of the RX-bounding tests: node 2 listening, node 1 injecting raw. */
tr::net::transport_can_config_t rx_test_config() {
    tr::net::transport_can_config_t cfg;
    cfg.version = 0;
    cfg.node = 2;
    cfg.mode = tr::net::can::can_frame_mode_t::CLASSIC;
    cfg.path = "q";
    return cfg;
}

// ---------------------------------------------------------------------------
// Tests.
// ---------------------------------------------------------------------------

void test_roundtrip(tr::net::can::can_frame_mode_t mode, std::size_t payload_len,
                    const char* label) {
    std::printf("transport_can round trip (%s, %zu bytes):\n", label, payload_len);

    fake_can_bus_t bus;
    // Sink + named receiver lambda BEFORE the transports: the slot binds the
    // callable by address, and ~can_transport_t joins its receive thread.
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::can_transport_t tx_a(std::move(link_a), {0, 1, mode, "sensor/temp"});
    tr::net::can_transport_t tx_b(std::move(link_b), {0, 2, mode, "actuator/valve"});

    tx_b.set_receiver(rx);

    const std::vector<std::byte> payload = make_payload(payload_len);
    tx_a.send(payload);

    const bool got = sink.wait_for_count(1, 2s);
    check(got, "frame delivered to peer receiver");
    if (got) check(equal_bytes(sink.last(), payload), "delivered bytes are byte-exact");

    // The peer learned the in-band advertise binding for A's first group (base
    // endpoint 1, node 1, version 0).
    const std::uint32_t base_id = can::encode_can_id({0, 1, tr::net::kCanFirstDataEndpoint});
    std::array<char, 64> path_buf{};
    const auto binding = tx_b.learned_binding(base_id, path_buf);
    check(binding.has_value(), "identity↔path map learned the advertise binding");
    if (binding) {
        check(binding->path == "sensor/temp", "learned binding carries the advertised path");
        check(binding->group_total_len == payload_len, "learned binding total length matches");
    }
}

void test_fd_dlc_padding() {
    std::printf("transport_can CAN-FD DLC padding:\n");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    frame_tap_t tap(bus);  // records every frame on the bus

    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::FD, "p"});
    tr::net::can_transport_t tx_b(std::move(link_b),
                                  {0, 2, tr::net::can::can_frame_mode_t::FD, "q"});

    tx_b.set_receiver(rx);

    // 100 bytes in FD: windows 64 + 36; the 36-byte tail pads up to DLC 48.
    const std::vector<std::byte> payload = make_payload(100);
    tx_a.send(payload);
    check(sink.wait_for_count(1, 2s), "FD payload delivered");
    check(equal_bytes(sink.last(), payload), "FD delivered bytes byte-exact (padding trimmed)");

    // The tap drains on its own thread and lags the delivery path; the frame
    // census (hellos + advertise + data) is a v2 wire detail the test should not
    // hard-code — wait for the condition itself: the padded tail data frame.
    bool saw_full = false, saw_padded = false, saw_control = false;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    do {
        saw_full = saw_padded = saw_control = false;
        for (const auto& f : tap.snapshot()) {
            const auto fields = can::decode_can_id(f.id);
            if (!fields) continue;
            if (fields->endpoint == tr::net::kCanControlEndpoint) {
                saw_control = true;
                continue;
            }
            if (f.len == 64) saw_full = true;
            if (f.len == 48) saw_padded = true;  // can_fd_dlc_round_up(36) == 48
        }
        if (saw_control && saw_full && saw_padded) break;
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    check(saw_control, "an advertise rode the control slot");
    check(saw_full, "interior FD slice carried a full 64-byte data field");
    check(saw_padded, "tail FD slice padded up to DLC 48 (can_fd_dlc_round_up(36))");
}

void test_control_stream_resync() {
    std::printf("transport_can control-stream resync (mid-stream join):\n");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    fake_link_t injector(bus);  // stands in for the tail of an in-flight advertise

    // B is listening BEFORE A exists — then a fragment of node 1's control
    // stream arrives (what a mid-stream join or a lost control frame leaves
    // behind). Without resynchronization this wedges B's decoder for node 1
    // permanently and A's later traffic is never delivered.
    tr::net::can_transport_t tx_b(std::move(link_b),
                                  {0, 2, tr::net::can::can_frame_mode_t::CLASSIC, "q"});
    tx_b.set_receiver(rx);

    tr::net::can_frame_data_t fragment;
    fragment.id = can::encode_can_id({0, 1, tr::net::kCanControlEndpoint});
    fragment.fd = false;
    fragment.len = 5;
    const std::uint8_t tail[5] = {0x6F, 0x72, 0x2F, 0x74, 0x65};  // "or/te" — path bytes
    for (std::size_t i = 0; i < 5; ++i) fragment.data[i] = static_cast<std::byte>(tail[i]);
    injector.write_raw(fragment);

    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    const std::vector<std::byte> payload = make_payload(24);
    tx_a.send(payload);

    const bool got = sink.wait_for_count(1, 2s);
    check(got, "delivery survives a garbage control-stream prefix (resync)");
    if (got) check(equal_bytes(sink.last(), payload), "resynced delivery is byte-exact");
}

void test_lifecycle() {
    std::printf("transport_can lifecycle (construct/send/destruct):\n");
    fake_can_bus_t bus;
    for (int i = 0; i < 8; ++i) {
        sink_t sink;
        auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
        auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
        auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
        tr::net::can_transport_t tx_a(std::move(link_a),
                                      {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "a"});
        tr::net::can_transport_t tx_b(std::move(link_b),
                                      {0, 2, tr::net::can::can_frame_mode_t::CLASSIC, "b"});
        tx_b.set_receiver(rx);
        tx_a.send(make_payload(30));
        sink.wait_for_count(1, 1s);
    }
    check(true, "8 construct/send/destruct cycles completed without crash");
}

/** @brief A single-frame value should also self-deliver via its advertise (slice_count 1). */
void test_single_value() {
    std::printf("transport_can single value (one frame):\n");
    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "p"});
    tr::net::can_transport_t tx_b(std::move(link_b),
                                  {0, 2, tr::net::can::can_frame_mode_t::CLASSIC, "q"});
    tx_b.set_receiver(rx);
    const std::vector<std::byte> payload = make_payload(5);
    tx_a.send(payload);
    check(sink.wait_for_count(1, 2s), "single-frame value delivered");
    check(equal_bytes(sink.last(), payload), "single-frame bytes byte-exact");
}

/**
 * @brief #912 — a flood of data slices on NEVER-ADVERTISED endpoints is capped by the
 *        injected `max_pending` and every eviction is counted.
 *
 * This is the reachable-by-any-bus-peer growth path: a data frame with no matching
 * binding is parked, and the only drain is `learn_advertise`'s covered-range re-drive,
 * which a peer that simply never advertises never triggers. `rx_ttl` is set far out of
 * reach here so the COUNT cap is unambiguously what bounds it.
 */
void test_pending_flood_is_capped_and_counted() {
    std::printf("transport_can pending-slice flood (never-advertised endpoints):\n");

    fake_can_bus_t bus;
    fake_link_t injector(bus);  // stands in for a peer that floods data, never advertises
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::transport_can_config_t cfg = rx_test_config();
    cfg.max_pending = 4;
    cfg.rx_ttl = 60s;  // far out of reach: the count cap must be what bounds this
    tr::net::can_transport_t tx_b(std::move(link_b), cfg);

    constexpr std::uint16_t kFlood = 64;
    for (std::uint16_t ep = 1; ep <= kFlood; ++ep) inject_data(injector, /*node=*/1, ep);

    const std::uint64_t expect_dropped = kFlood - cfg.max_pending;
    const bool settled =
        wait_until([&] { return tx_b.drop_stats().dropped_rx >= expect_dropped; }, 2s);
    check(settled, "the flood's evictions were counted on drop_stats().dropped_rx");
    check(tx_b.pending_slices() <= cfg.max_pending,
          "parked slices never exceed the injected max_pending");
    check(tx_b.drop_stats().dropped_rx == expect_dropped,
          "every slice above the cap is counted exactly once (evict-and-count)");
    check(tx_b.dropped_groups() == 0, "no reassembly group was involved");
}

/**
 * @brief #912 — a parked slice whose advertise NEVER lands ages out.
 *
 * The count cap is disabled here, so the age-out is the only thing that can reclaim
 * these: this is the bound that holds under the shipped default config, where the
 * count caps are opt-in (RFC-0006 host-bounded).
 */
void test_pending_slices_age_out() {
    std::printf("transport_can pending-slice age-out (advertise never lands):\n");

    fake_can_bus_t bus;
    fake_link_t injector(bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::transport_can_config_t cfg = rx_test_config();
    cfg.max_pending = 0;  // count cap OFF — only the age-out can reclaim these
    cfg.rx_ttl = 30ms;
    tr::net::can_transport_t tx_b(std::move(link_b), cfg);

    constexpr std::uint16_t kParked = 6;
    for (std::uint16_t ep = 1; ep <= kParked; ++ep) inject_data(injector, /*node=*/1, ep);
    check(wait_until([&] { return tx_b.pending_slices() == kParked; }, 2s),
          "all slices parked awaiting an advertise that never comes");

    std::this_thread::sleep_for(150ms);                   // >> rx_ttl
    inject_data(injector, /*node=*/1, /*endpoint=*/100);  // any inbound frame drives the sweep

    check(wait_until([&] { return tx_b.pending_slices() <= 1; }, 2s),
          "the stale parked slices were swept");
    check(tx_b.drop_stats().dropped_rx >= kParked,
          "every aged-out slice is counted on drop_stats().dropped_rx");
}

/**
 * @brief #912 — a degenerate `peer_ttl` of zero must not DISABLE the age-out.
 *
 * `rx_ttl` derives from `peer_ttl` when left at its `kCanRxTtlFromPeerTtl` sentinel,
 * so `peer_ttl_ms=0` derives `rx_ttl = 0`. Zero already means "instantly expired" to
 * the peer enumeration (`now - last_heard > 0`) and to the group sweep
 * (`sweep_stale(0)` retains only what was touched this instant) — but `expire_pending`
 * read the same zero as "sweep disabled" and returned early. With the shipped default
 * `max_pending = 0` (count cap off), that left the parked queue with NO bound at all:
 * exactly the unbounded growth #912 closes, re-opened by one config value.
 *
 * The two arms below are what make this non-vacuous. The zero arm must reclaim; the
 * far-window arm must NOT, or "the sweep ran" would be indistinguishable from "the
 * sweep runs unconditionally", which would be a different bug wearing this test's
 * green tick.
 */
void test_zero_peer_ttl_does_not_disable_the_age_out() {
    std::printf("transport_can zero peer_ttl keeps the age-out live (#912):\n");

    {
        fake_can_bus_t bus;
        fake_link_t injector(bus);  // a peer that floods data and never advertises
        auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

        tr::net::transport_can_config_t cfg = rx_test_config();
        cfg.max_pending = 0;  // count cap OFF — the age-out is the only bound
        cfg.peer_ttl = 0ms;   // degenerate: nothing is live
        cfg.rx_ttl = tr::net::kCanRxTtlFromPeerTtl;  // derive it — this is the vector
        tr::net::can_transport_t tx_b(std::move(link_b), cfg);

        // The claim is about GROWTH, so the flood has to be large enough that "it
        // did not grow" is not just "not much arrived yet".
        constexpr std::uint16_t kFlood = 64;
        for (std::uint16_t ep = 1; ep <= kFlood; ++ep) inject_data(injector, /*node=*/1, ep);

        check(wait_until([&] { return tx_b.drop_stats().dropped_rx >= kFlood - 1; }, 2s),
              "a derived rx_ttl of 0 reclaims — it is not read as 'sweep disabled'");
        check(tx_b.pending_slices() <= 1,
              "the parked queue stays bounded with the count cap off (#912 does not re-open)");
    }

    {
        // The other arm: a window that has NOT elapsed must retain, or the assertion
        // above would pass for a sweep that simply drops everything every time.
        fake_can_bus_t bus;
        fake_link_t injector(bus);
        auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

        tr::net::transport_can_config_t cfg = rx_test_config();
        cfg.max_pending = 0;
        cfg.rx_ttl = 60s;  // far out of reach
        tr::net::can_transport_t tx_b(std::move(link_b), cfg);

        constexpr std::uint16_t kParked = 4;
        for (std::uint16_t ep = 1; ep <= kParked; ++ep) inject_data(injector, /*node=*/1, ep);
        check(wait_until([&] { return tx_b.pending_slices() == kParked; }, 2s),
              "slices park under a far window");
        inject_data(injector, /*node=*/1, /*endpoint=*/100);
        std::this_thread::sleep_for(50ms);
        check(tx_b.pending_slices() >= kParked, "a live window retains — the sweep is not blind");
        check(tx_b.drop_stats().dropped_rx == 0, "nothing was counted as reclaimed");
    }
}

/**
 * @brief #912 — an incomplete reassembly group (a lost data slice) is erased by the
 *        on-advertise stale sweep and ticks dropped_groups().
 *
 * `erase` is reached only after `is_complete`, so before this a group missing any
 * slice pinned its buffered slices for the transport's life.
 */
void test_incomplete_group_is_swept() {
    std::printf("transport_can stale incomplete-group sweep (lost data slice):\n");

    fake_can_bus_t bus;
    fake_link_t injector(bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::transport_can_config_t cfg = rx_test_config();
    cfg.rx_ttl = 30ms;
    tr::net::can_transport_t tx_b(std::move(link_b), cfg);

    // Node 1 advertises a 2-slice group at base endpoint 1 ...
    can::advertise_t adv;
    adv.can_id = can::encode_can_id({0, 1, tr::net::kCanFirstDataEndpoint});
    adv.group = true;
    adv.group_total_len = 16;
    adv.slice_count = 2;
    adv.path = "sensor/temp";
    inject_advertise(injector, /*node=*/1, adv);
    // ... and only the FIRST slice arrives; the second is lost on the bus.
    inject_data(injector, /*node=*/1, /*endpoint=*/tr::net::kCanFirstDataEndpoint);
    check(wait_until([&] { return tx_b.learned_binding(adv.can_id).has_value(); }, 2s),
          "the incomplete group's binding was learned");
    check(tx_b.dropped_groups() == 0, "nothing swept while the group is young");

    std::this_thread::sleep_for(150ms);  // >> rx_ttl

    // A later, unrelated advertise drives the sweep (every group is born of one).
    can::advertise_t later = adv;
    later.can_id = can::encode_can_id({0, 1, 10});
    later.group = false;
    later.group_total_len = 8;
    later.slice_count = 1;
    inject_advertise(injector, /*node=*/1, later);

    check(wait_until([&] { return tx_b.dropped_groups() >= 1; }, 2s),
          "the stale incomplete group was swept and counted on dropped_groups()");
}

/**
 * @brief #912 — `max_groups` reaches the reassembly buffer at all.
 *
 * The buffer was default-constructed, so `max_groups` was 0 and its evict-oldest
 * could never fire in production however the connection was configured. Three
 * concurrently-incomplete groups against a ceiling of 2 must evict one.
 */
void test_max_groups_reaches_the_reassembly_buffer() {
    std::printf("transport_can max_groups plumbing (injected group ceiling):\n");

    fake_can_bus_t bus;
    fake_link_t injector(bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::transport_can_config_t cfg = rx_test_config();
    cfg.max_groups = 2;
    cfg.rx_ttl = 60s;  // far out of reach: the COUNT bound must be what evicts
    tr::net::can_transport_t tx_b(std::move(link_b), cfg);

    // Three distinct 2-slice groups, each left one slice short, so none completes
    // and none is erased by the delivery path.
    for (std::uint16_t g = 0; g < 3; ++g) {
        const std::uint16_t base = static_cast<std::uint16_t>(1 + g * 2);
        can::advertise_t adv;
        adv.can_id = can::encode_can_id({0, 1, base});
        adv.group = true;
        adv.group_total_len = 16;
        adv.slice_count = 2;
        adv.path = "sensor/temp";
        inject_advertise(injector, /*node=*/1, adv);
        inject_data(injector, /*node=*/1, base);  // only slice 0 of 2
    }

    check(wait_until([&] { return tx_b.dropped_groups() >= 1; }, 2s),
          "a 3rd live group against a ceiling of 2 evicted the oldest");
}

/**
 * @brief #910 — a group needing more endpoint slots than exist is refused WHOLE, before
 *        its manifest is emitted, so no receiver is left holding an uncompleteable group.
 *
 * The defect: `emit_advertise` ran BEFORE the per-slice loop that discovers
 * `slice_can_id` has run out of endpoint slots, so the manifest promised `slice_count`
 * slices and the loop `break`ed after delivering fewer. Every listener created a
 * reassembly group keyed on that promise and buffered the partial slices forever.
 *
 * The receiver-side assertion is the load-bearing one, and it is made two ways: no
 * binding was ever learned (nothing reached the bus), and — after a window longer than
 * `rx_ttl`, with a real later advertise driving the stale sweep — `dropped_groups()` is
 * still zero, i.e. there was no pinned group for the sweep to find. A test that only
 * checked `drop_stats().dropped_tx` would pass against a fix that advertised and then retracted.
 */
void test_oversized_group_is_refused_before_advertising() {
    std::printf("transport_can oversized group refused before the advertise (#910):\n");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::transport_can_config_t cfg_b = rx_test_config();
    cfg_b.rx_ttl = 30ms;  // short, so any pinned group is provably sweepable below
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    tr::net::can_transport_t tx_b(std::move(link_b), cfg_b);
    tx_b.set_receiver(rx);

    // Exactly one slice more than the data-endpoint window holds. Sized from the
    // constants, not from 32768: the bound is the CAN ID's, and if kEndpointBits ever
    // widens this test must follow it rather than silently stop testing the boundary.
    const std::vector<std::byte> huge =
        make_payload((tr::net::kCanMaxGroupSlices + 1) * tr::net::can::kCanClassicMaxData);
    tx_a.send(huge);

    check(wait_until([&] { return tx_a.drop_stats().dropped_tx >= 1; }, 2s),
          "the oversized frame was refused whole and counted on drop_stats().dropped_tx");

    const std::uint32_t base_id = can::encode_can_id({0, 1, tr::net::kCanFirstDataEndpoint});
    std::this_thread::sleep_for(150ms);  // >> rx_ttl, and past anything the bus could carry
    check(!tx_b.learned_binding(base_id).has_value(),
          "no manifest reached the bus — the receiver bound nothing");

    // A real, small group now drives the receiver's stale sweep (every group is born of
    // an advertise, which is the sweep's cadence). Nothing to reclaim => the counter
    // stays at zero; an advertise-then-break leaves a group here and it gets swept.
    const std::vector<std::byte> small = make_payload(24);
    tx_a.send(small);
    check(sink.wait_for_count(1, 2s), "the node is LIVE: the next frame is delivered");
    check(equal_bytes(sink.last(), small), "and its bytes are byte-exact");
    check(tx_b.dropped_groups() == 0,
          "no never-completing group was ever buffered at the receiver");
    check(tx_b.pending_slices() == 0, "and no orphan data slices were parked");
}

/**
 * @brief #910, the silent half — a group over 65535 slices no longer wraps its advertised
 *        count into a different message.
 *
 * `alloc_base` narrowed the slice count to `std::uint16_t` and `adv.slice_count` cast the
 * same `std::size_t`, so 65536 slices became `0` in both places: the reservation trivially
 * "fit", and the manifest went out as the HELLO form (`slice_count == 0`), which binds
 * nothing. The data slices that followed matched no binding at all and every one of them
 * parked in the pending queue. The reservation is now computed in `std::size_t` and any
 * count over `kCanMaxGroupSlices` is refused, which closes the wrap as a special case of
 * the same bound.
 */
void test_u16_slice_count_wrap_cannot_advertise_a_hello() {
    std::printf("transport_can >65535-slice group cannot wrap into a hello (#910):\n");

    fake_can_bus_t bus;
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    tr::net::can_transport_t tx_b(std::move(link_b), rx_test_config());

    // One slice past the u16 range — the count that used to narrow to zero.
    const std::size_t slices = std::size_t{0xFFFF} + 1;
    const std::vector<std::byte> huge = make_payload(slices * tr::net::can::kCanClassicMaxData);
    tx_a.send(huge);

    check(wait_until([&] { return tx_a.drop_stats().dropped_tx >= 1; }, 2s),
          "the wrapping frame was refused whole and counted on drop_stats().dropped_tx");
    std::this_thread::sleep_for(150ms);  // let anything that DID reach the bus arrive
    check(tx_b.pending_slices() == 0,
          "no unbindable data slices were emitted, so none parked at the receiver");
    check(tx_b.dropped_groups() == 0, "and no group was created at the receiver");
}

/**
 * @brief #911, #2258 — a group whose one segment the receive backend refuses is dropped whole
 *        and counted; nothing short is ever delivered, and the node stays live.
 *
 * The receiver draws ONE segment of the advertised total when it admits a group. The refusal
 * here comes from a REAL injected backend, not a stub: a `mem::synchronized_pool_t<>` over a
 * caller-owned slab, drained to no free slot. That is the production backpressure shape
 * (`alloc` answering `nullptr` on a bounded node), reached through the config seam an
 * embedder actually sets.
 */
void test_rx_segment_refusal_drops_the_group_and_counts() {
    std::printf("transport_can ingress segment refusal drops + counts, never fabricates (#911):\n");

    // The injected byte seam: 64-byte slots, room for one small group's segment each.
    alignas(std::max_align_t) std::array<std::byte, 8192> slab{};
    tr::mem::synchronized_pool_t<> pool(slab, 64);
    std::vector<tr::view::segment_ptr_t> held;
    while (tr::view::segment_ptr_t s = tr::view::segment_alloc(pool, 64)) {
        held.push_back(std::move(s));
    }
    check(!held.empty(), "the injected pool was drained");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::transport_can_config_t cfg_b = rx_test_config();
    cfg_b.rx_backend = &pool;
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    tr::net::can_transport_t tx_b(std::move(link_b), cfg_b);
    tx_b.set_receiver(rx);

    // 24 bytes => 3 CLASSIC windows; the admission's one draw is refused.
    tx_a.send(make_payload(24));

    check(wait_until([&] { return tx_b.drop_stats().dropped_rx >= 3; }, 2s),
          "each slice of the refused group ticked drop_stats().dropped_rx");
    check(!sink.wait_for_count(1, 200ms), "NOTHING was delivered for the refused group");
    check(tx_b.dropped_groups() == 1, "and the refused admission was counted on dropped_groups()");

    // One slot back, so the node is live again. A DIFFERENT byte pattern on purpose, so a
    // remnant of the refused group could not pass for this delivery.
    held.pop_back();
    const std::vector<std::byte> two_windows(2 * tr::net::can::kCanClassicMaxData, std::byte{0xC3});
    tx_a.send(two_windows);
    check(sink.wait_for_count(1, 2s), "the node is LIVE: the next group is delivered");
    check(equal_bytes(sink.last(), two_windows), "and its bytes are byte-exact");
    check(sink.count() == 1, "exactly ONE frame was ever delivered — nothing short slipped by");
}

/**
 * @brief #2258 — an advertise whose total its slice count cannot carry is refused at
 *        admission and counted, so a peer cannot make the receiver draw a size it never sends.
 *
 * The receiver pays for what its peer announces. Two classic slices carry at most 16 bytes, so
 * a claim of 1000 (or of 4 GiB) is refused before any draw; the slices that follow find no
 * group and are counted too.
 */
void test_oversize_advertise_is_refused_and_counted() {
    std::printf("transport_can oversize advertise is refused + counted (#2258):\n");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    counting_backend_t counting;
    fake_link_t injector(bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::transport_can_config_t cfg = rx_test_config();
    cfg.rx_backend = &counting;
    tr::net::can_transport_t tx_b(std::move(link_b), cfg);
    tx_b.set_receiver(rx);

    std::uint16_t base = tr::net::kCanFirstDataEndpoint;
    for (const std::uint32_t claim : {1000u, 0xFFFFFFFFu}) {
        can::advertise_t adv;
        adv.can_id = can::encode_can_id({0, 1, base});
        adv.group = true;
        adv.group_total_len = claim;
        adv.slice_count = 2;
        adv.path = "sensor/temp";
        inject_advertise(injector, /*node=*/1, adv);
        inject_data(injector, /*node=*/1, base);
        inject_data(injector, /*node=*/1, static_cast<std::uint16_t>(base + 1));
        base = static_cast<std::uint16_t>(base + 2);
    }
    check(wait_until([&] { return tx_b.drop_stats().dropped_rx >= 4; }, 2s),
          "every slice of both refused groups ticked drop_stats().dropped_rx");
    check(tx_b.dropped_groups() == 2, "both oversize advertises were refused, counted");
    check(counting.allocs.load() == 0, "and the receive backend was never asked for the size");
    check(sink.count() == 0, "nothing was delivered");
}

/**
 * @brief #2258 — admission is bounded by the link's own caps: a geometry-valid claim over
 *        `max_message`, a run past the endpoint window, and a group past the in-flight budget
 *        are each refused before any draw and counted, and a full budget never evicts.
 */
void test_admission_is_bounded_by_the_link_caps() {
    std::printf("transport_can admission bounded by max_message / rx_inflight_bytes (#2258):\n");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    counting_backend_t counting;
    fake_link_t injector(bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::transport_can_config_t cfg = rx_test_config();
    cfg.rx_backend = &counting;
    cfg.max_message = 1024;
    cfg.rx_inflight_bytes = 64 + 8 + 16;  // one 64-byte group in flight, not two
    tr::net::can_transport_t tx_b(std::move(link_b), cfg);
    tx_b.set_receiver(rx);

    const auto advertise = [&](std::uint16_t base, std::uint16_t count, std::uint32_t total) {
        can::advertise_t adv;
        adv.can_id = can::encode_can_id({0, 1, base});
        adv.group = true;
        adv.group_total_len = total;
        adv.slice_count = count;
        adv.path = "sensor/temp";
        inject_advertise(injector, /*node=*/1, adv);
    };
    // 4000 classic slices carrying 32000 bytes: geometry-valid, over max_message.
    advertise(tr::net::kCanFirstDataEndpoint, 4000, 32000);
    // A run of 200 from endpoint 4000 runs past the 4095-slot window: it can never complete.
    advertise(4000, 200, 1600);
    check(wait_until([&] { return tx_b.dropped_groups() >= 2; }, 2s),
          "the over-cap claim and the over-the-run claim were both refused, counted");
    check(counting.allocs.load() == 0, "neither drew from the receive backend");

    // One 64-byte group fills the budget; the second is refused and the first still completes.
    advertise(100, 8, 64);
    advertise(200, 8, 64);
    check(wait_until([&] { return tx_b.dropped_groups() >= 3; }, 2s),
          "the group past the in-flight budget was refused, counted");
    check(counting.allocs.load() == 1, "only the admitted group drew its segment");
    for (std::uint16_t i = 0; i < 8; ++i) inject_data(injector, /*node=*/1, 100 + i);
    check(sink.wait_for_count(1, 2s), "the open group was not evicted: it completes");
    check(tx_b.dropped_groups() == 3, "and nothing else was dropped");
}

/**
 * @brief #911, the second door — a DLC-0 data slice reaches the SAME corruption by the
 *        success path, so it takes the same disposition.
 *
 * A zero-length data field once walked the success path and inserted an engaged-empty
 * placeholder the buffer counted like any slice, so the group completed one slice early and
 * a SHORT frame was delivered as valid. Since #2258 a slice shorter than its place in the
 * group's segment is refused, and this pins that the DLC-0 frame is one of them.
 *
 * A conforming sender never emits one, so the vector is a hand-built non-conforming peer:
 * a manifest promising two 8-byte slices, one real slice, and a DLC-0 second.
 */
void test_rx_zero_length_slice_drops_the_group_and_counts() {
    std::printf("transport_can ingress DLC-0 slice drops + counts, never completes (#911):\n");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    fake_link_t injector(bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_b(std::move(link_b), rx_test_config());
    tx_b.set_receiver(rx);

    can::advertise_t adv;
    adv.can_id = can::encode_can_id({0, 1, tr::net::kCanFirstDataEndpoint});
    adv.group = true;
    adv.group_total_len = 16;  // two full CLASSIC windows
    adv.slice_count = 2;
    adv.path = "sensor/temp";
    inject_advertise(injector, /*node=*/1, adv);

    inject_data(injector, /*node=*/1, /*endpoint=*/tr::net::kCanFirstDataEndpoint);

    // The second slice, declaring no data field at all.
    tr::net::can_frame_data_t empty;
    empty.id = can::encode_can_id({0, 1, tr::net::kCanFirstDataEndpoint + 1});
    empty.fd = false;
    empty.len = 0;
    injector.write_raw(empty);

    check(!sink.wait_for_count(1, 500ms),
          "no SHORT frame was delivered for the group the DLC-0 slice completed");
    check(wait_until([&] { return tx_b.drop_stats().dropped_rx >= 1; }, 2s),
          "the zero-length slice ticked drop_stats().dropped_rx");
    check(tx_b.dropped_groups() >= 1,
          "and the group it would have falsely completed was reclaimed on dropped_groups()");

    // Liveness, on a distinct byte pattern so a truncated remnant of the group above
    // could not masquerade as this delivery. The wait is RELATIVE to whatever already
    // arrived: an absolute `wait_for_count(1)` passes instantly in a build that shipped
    // the short frame, so it would report liveness on the very corruption above — the
    // guard has to be able to fail for the reason it names.
    const std::size_t before = sink.count();
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 3, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/other"});
    const std::vector<std::byte> live(2 * tr::net::can::kCanClassicMaxData, std::byte{0xA7});
    tx_a.send(live);
    check(sink.wait_for_count(before + 1, 2s), "the node is LIVE: a later group is delivered");
    check(equal_bytes(sink.last(), live), "and its bytes are byte-exact");
    check(sink.count() == 1, "exactly ONE frame was ever delivered — nothing short slipped by");
}

/**
 * @brief #909 — the endpoint space wraps, a base RECURS, and the stale binding parked on
 *        that run must not capture the new group's slices.
 *
 * The whole vector is driven through the REAL `send` path: the sender's own `alloc_base`
 * consumes the 12-bit endpoint window and wraps it, and the only thing the harness does by
 * hand is LOSE two frames on the bus, which is what a real bus does and what leaves a
 * receiver holding an incomplete group.
 *
 * The sequence, all from one node, sized from the ID field widths so it tracks the wire:
 *
 *  1. `s1`   — 5 slices at base 1, delivered; the allocator advances to 6.
 *  2. `trap` — 3 slices at base 6 (`0xA1` throughout). Slices 1 and 2 are LOST, so the
 *              receiver keeps binding `[6, 9)` and a group holding index 0 only.
 *  3. filler — one group sized to consume the rest of the window exactly.
 *  4. `s4`   — 6 slices; the reservation no longer fits, so `alloc_base` **wraps** back to
 *              the first data slot and the group lands at `[1, 7)`. The allocator is now
 *              one lap on and about to re-issue slots the trap still claims.
 *  5. `b`    — 2 slices at base 7 (`0xB2` throughout), inside the trap's stale `[6, 9)`.
 *
 * Unfixed, step 5 is silent cross-talk between two unrelated payloads. `process_data`
 * scans `learned_` in ascending base order and takes the FIRST range containing the
 * endpoint, so `b`'s slices at endpoints 7 and 8 resolve against the STALE base-6 binding,
 * not their own: they are filed into group `(n1, 6)` at indices 1 and 2, which the trap's
 * surviving index 0 completes. The rope assembles as `trap[0] ++ b[0] ++ b[1]`, is trimmed
 * to the TRAP's advertised total, and is delivered as valid — 8 bytes of `0xA1` with 16
 * bytes of `0xB2` welded onto them, while `b` itself is never delivered at all.
 *
 * The two payloads are deliberately CONSTANT and DIFFERENT rather than index-derived: with
 * `make_payload`'s pattern a misattributed slice can be byte-identical to the correct one,
 * so the corruption would be invisible to a byte compare and the test would pass on the
 * defect it exists to catch.
 *
 * `rx_ttl` is parked far out of reach so the reclamation asserted below can only be the
 * invalidation — never the `#912` age-out, which would reclaim the trap for a reason that
 * has nothing to do with keying.
 */
void test_endpoint_wraparound_does_not_alias_stale_state() {
    std::printf("transport_can endpoint wraparound does not alias stale bindings (#909):\n");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::transport_can_config_t cfg_b = rx_test_config();
    cfg_b.rx_ttl = 60s;  // far out of reach: the age-out must NOT be what reclaims the trap
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    tr::net::can_transport_t tx_b(std::move(link_b), cfg_b);
    tx_b.set_receiver(rx);

    constexpr std::size_t kWin = tr::net::can::kCanClassicMaxData;
    // Every slot count below is derived from the CAN-ID field widths, never chosen: widen
    // kEndpointBits and this test follows the wire instead of silently stopping at a
    // boundary that moved.
    constexpr std::uint16_t kFirst = tr::net::kCanFirstDataEndpoint;
    constexpr std::size_t kLeadSlices = 5;
    constexpr std::uint16_t kTrapBase = static_cast<std::uint16_t>(kFirst + kLeadSlices);
    constexpr std::size_t kTrapSlices = 3;
    // What is left of the endpoint window after the lead group and the trap.
    constexpr std::size_t kFillerSlices = can::kEndpointMax - (kTrapBase + kTrapSlices) + 1;
    // The post-wrap group ends one slot INTO the trap's run, so the next base lands inside
    // it — the aliasing geometry, not merely a repeated base.
    constexpr std::size_t kWrapSlices = (kTrapBase + 1) - kFirst;
    constexpr std::size_t kBSlices = 2;
    static_assert(kBSlices + 1 <= kTrapSlices, "b must fit inside the trap's stale run");

    const std::uint32_t trap_id = can::encode_can_id({0, 1, kTrapBase});

    // 1. Lead group — ordinary traffic that moves the allocator off the first slot.
    tx_a.send(make_payload(kLeadSlices * kWin));

    // 2. The trap: everything but its FIRST slice is lost on the bus. Index 0 is the one
    //    that survives because it is the index `b` will not overwrite.
    const std::vector<std::byte> trap_payload(kTrapSlices * kWin, std::byte{0xA1});
    bus.set_drop([&](const tr::net::can_frame_data_t& f) {
        const auto fields = can::decode_can_id(f.id);
        return fields && fields->node == 1 && fields->endpoint > kTrapBase &&
               fields->endpoint < kTrapBase + kTrapSlices;
    });
    tx_a.send(trap_payload);  // write_raw is synchronous, so the loss is complete on return
    bus.set_drop(nullptr);
    check(wait_until([&] { return tx_b.learned_binding(trap_id).has_value(); }, 2s),
          "the trap's binding was learned and its group left incomplete");

    // 3. Consume the rest of the endpoint window, so the next reservation cannot fit.
    tx_a.send(make_payload(kFillerSlices * kWin));

    // 4. THE WRAP: this reservation runs off the end of the window, so alloc_base resets
    //    to the first data slot and the allocator starts re-issuing slots the trap holds.
    tx_a.send(make_payload(kWrapSlices * kWin));

    // Settle before the aliased send, so "the fourth delivery" is unambiguously b's.
    check(sink.wait_for_count(3, 10s), "the lead, filler and wrapping groups all delivered");

    // 5. The aliased group: base 7, wholly inside the trap's stale [6, 9).
    const std::vector<std::byte> b_payload(kBSlices * kWin, std::byte{0xB2});
    tx_a.send(b_payload);

    const bool got = sink.wait_for_count(4, 10s);
    check(got, "the post-wrap group was delivered");
    const std::vector<std::byte> delivered = sink.last();

    // The headline: `b` is delivered as ITSELF. Unfixed this is 24 bytes — one slice of the
    // trap's 0xA1 with b's 16 bytes of 0xB2 welded on — so both the length and the bytes
    // are wrong, and the first assertion below names the cross-talk directly.
    const bool clean =
        std::find(delivered.begin(), delivered.end(), std::byte{0xA1}) == delivered.end();
    check(clean, "NO byte of the stale group's payload appears in the delivered frame");
    check(equal_bytes(delivered, b_payload),
          "the post-wrap group is delivered byte-exact as itself");

    // ...and the stale state it would have been filed under is gone, counted as reclaimed.
    check(!tx_b.learned_binding(trap_id).has_value(),
          "the stale binding on the re-issued run was retired, not left to shadow");
    check(tx_b.dropped_groups() == 1,
          "the stale group was reclaimed exactly once and counted on dropped_groups()");
    check(sink.count() == 4, "exactly four groups were ever delivered — nothing extra slipped by");
}

/** @brief #912 — a healthy exchange reports zero on every drop counter. */
void test_clean_run_counters_are_zero() {
    std::printf("transport_can drop counters on a clean run:\n");
    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    tr::net::can_transport_t tx_b(std::move(link_b),
                                  {0, 2, tr::net::can::can_frame_mode_t::CLASSIC, "q"});
    tx_b.set_receiver(rx);
    const std::vector<std::byte> payload = make_payload(40);
    tx_a.send(payload);
    check(sink.wait_for_count(1, 2s), "frame delivered");
    check(tx_b.drop_stats().dropped_rx == 0 && tx_b.dropped_groups() == 0,
          "receiver reports zero RX drops on a clean run");
    check(tx_b.dropped_presink() == 0, "receiver reports zero pre-sink drops on a clean run");
    check(tx_a.drop_stats().dropped_tx == 0, "sender reports zero TX drops on a clean run");
    check(tx_b.pending_slices() == 0, "no slices left parked after delivery");
}

/**
 * @brief #1103 / ADR-0081 §4 — a group completing inside the sink-install window is
 *        dropped with the NAMED counter, never silently and never folded.
 *
 * The window is the span `transport_vertex_t::make_connection` opens between the
 * transport's constructor (link receiving, RX callback registered, hello sent) and
 * `fwd_router_t::add_child` installing the receiver. Reproduced directly: B's link is
 * fully live — the group reassembles and completes on its RX thread — but delivery
 * finds both receiver slots empty. Non-vacuity: revert the `deliver` hunk and the
 * first check reddens, because the empty `receiver_slot_t` returns without moving any
 * counter at all.
 */
void test_presink_window_drop_is_named() {
    std::printf("transport_can pre-sink window drop is a NAMED counter (#1103):\n");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    tr::net::can_transport_t tx_b(std::move(link_b),
                                  {0, 2, tr::net::can::can_frame_mode_t::CLASSIC, "q"});

    // NO receiver on B — this IS the window.
    const std::vector<std::byte> payload = make_payload(20);
    tx_a.send(payload);

    check(wait_until([&] { return tx_b.dropped_presink() == 1; }, 2s),
          "the group completing inside the window ticks dropped_presink");
    check(tx_b.drop_stats().dropped_rx == 0, "the drop is NOT folded into dropped_rx");
    check(tx_b.dropped_groups() == 0, "the drop is NOT folded into dropped_groups");
    check(sink.count() == 0, "nothing was delivered (no sink existed)");
    // Ingestion was never gated, only delivery: the liveness bookkeeping the RX
    // callback drives kept running through the window, so A is already audible.
    bool heard_a = false;
    tx_b.enumerate_peers([&](std::string_view p) { heard_a = heard_a || p == "n1"; });
    check(heard_a, "last_heard kept running through the window (A is enumerable)");

    // Positive control on the SAME transports: wire the sink and the next group is
    // delivered — the counter names the window, it does not disable the path.
    tx_b.set_receiver(rx);
    tx_a.send(payload);
    check(sink.wait_for_count(1, 2s), "the post-wiring group is delivered");
    check(equal_bytes(sink.last(), payload), "delivered bytes are byte-exact");
    check(tx_b.dropped_presink() == 1, "the counter did not move on a delivered group");
}

/**
 * @brief #1011 — a binding no re-issue OVERLAPPED is refused once the producer's endpoint
 *        allocator has lapped, instead of welding two payloads into one frame.
 *
 * The sibling of `test_endpoint_wraparound_does_not_alias_stale_state`, and deliberately its
 * geometric complement: there the post-wrap run lands INSIDE the trap's range, so
 * `invalidate_overlapping` fires. Here the post-wrap run is DISJOINT from it, which is exactly
 * the case that rule skips — correctly, since nothing is aliased — leaving the trap's binding
 * live a whole revolution after the slices it promised were lost.
 *
 * Staged on the real send path throughout, with the bus LOSING frames rather than the test
 * hand-building them:
 *
 *  1. lead   — 5 slices at `[1, 6)`, moving the allocator off the first slot.
 *  2. trap   — 3 slices at `[6, 9)` (`0xA1`) with every slice but index 0 lost. The binding is
 *              learned; the group keeps one true slice and can never complete.
 *  3. filler — one group consuming the rest of the endpoint window exactly.
 *  4. wrap   — 5 slices; the reservation no longer fits, so `alloc_base` wraps back and the
 *              group lands at `[1, 6)` — DISJOINT from `[6, 9)`, so the trap SURVIVES.
 *  5. weld   — 3 slices at `[6, 9)` (`0xB2`) whose ADVERTISE is lost on the bus, along with its
 *              own index-0 slice. Indices 1 and 2 land with no manifest of their own.
 *
 * Unfixed, step 5 completes the trap's stale group: `trap[0] ++ weld[1] ++ weld[2]`, trimmed to
 * the TRAP's advertised total and delivered as valid — 8 bytes of `0xA1` with 16 bytes of `0xB2`
 * welded on, at exactly the length the receiver expected. The payloads are constant and
 * different rather than index-derived, so a misattributed slice cannot be byte-identical to the
 * correct one and the corruption stays visible to a byte compare.
 *
 * Fixed, the wrap advertise at base 1 fails to exceed the last base node 1 placed, so the lap is
 * observed and every node-1 binding — the trap included — is marked prior-lap. Step 5's slices
 * resolve to it, are refused, and are counted BY NAME. `rx_ttl` is parked far out of reach so
 * nothing asserted here can be the `#912` age-out.
 *
 * Non-vacuity is asserted in the same run: the group sent afterwards, with its advertise intact,
 * delivers byte-exact and moves no counter.
 */
void test_stale_lap_binding_is_refused_not_welded() {
    std::printf("transport_can refuses a prior-lap binding instead of welding (#1011):\n");

    fake_can_bus_t bus;
    sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::transport_can_config_t cfg_b = rx_test_config();
    cfg_b.rx_ttl = 60s;  // far out of reach: the age-out must not be what refuses anything
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    tr::net::can_transport_t tx_b(std::move(link_b), cfg_b);
    tx_b.set_receiver(rx);

    constexpr std::size_t kWin = tr::net::can::kCanClassicMaxData;
    // Derived from the CAN-ID field widths, never chosen: widen kEndpointBits and the
    // geometry follows the wire instead of stopping at a boundary that moved.
    constexpr std::uint16_t kFirst = tr::net::kCanFirstDataEndpoint;
    constexpr std::size_t kLeadSlices = 5;
    constexpr std::uint16_t kTrapBase = static_cast<std::uint16_t>(kFirst + kLeadSlices);
    constexpr std::size_t kTrapSlices = 3;
    constexpr std::size_t kFillerSlices = can::kEndpointMax - (kTrapBase + kTrapSlices) + 1;
    // The post-wrap group stops exactly where the trap's run begins: DISJOINT, which is
    // precisely what the overlap rule skips. That is the whole point of this case.
    constexpr std::size_t kWrapSlices = kTrapBase - kFirst;
    static_assert(kFirst + kWrapSlices == kTrapBase, "the wrap run must NOT overlap the trap");

    const std::uint32_t trap_id = can::encode_can_id({0, 1, kTrapBase});

    // 1. Lead group — ordinary traffic.
    tx_a.send(make_payload(kLeadSlices * kWin));

    // 2. The trap: everything but its FIRST slice is lost, so index 0 survives as the
    //    true byte the weld would later be built on top of.
    const std::vector<std::byte> trap_payload(kTrapSlices * kWin, std::byte{0xA1});
    bus.set_drop([&](const tr::net::can_frame_data_t& f) {
        const auto fields = can::decode_can_id(f.id);
        return fields && fields->node == 1 && fields->endpoint > kTrapBase &&
               fields->endpoint < kTrapBase + kTrapSlices;
    });
    tx_a.send(trap_payload);  // write_raw is synchronous, so the loss is complete on return
    bus.set_drop(nullptr);
    check(wait_until([&] { return tx_b.learned_binding(trap_id).has_value(); }, 2s),
          "the trap's binding was learned and its group left incomplete");

    // 3. Consume the rest of the endpoint window, so the next reservation cannot fit.
    tx_a.send(make_payload(kFillerSlices * kWin));

    // 4. THE WRAP, landing disjoint from the trap.
    tx_a.send(make_payload(kWrapSlices * kWin));
    check(sink.wait_for_count(3, 10s), "the lead, filler and wrapping groups all delivered");
    check(tx_b.learned_binding(trap_id).has_value(),
          "the trap SURVIVED the disjoint re-issue — the overlap rule does not reach it");

    // 5. The weld attempt: a whole group's manifest lost on the control slot, plus its own
    //    index-0 slice, so only the indices the trap is missing arrive.
    const std::vector<std::byte> weld_payload(kTrapSlices * kWin, std::byte{0xB2});
    bus.set_drop([&](const tr::net::can_frame_data_t& f) {
        const auto fields = can::decode_can_id(f.id);
        if (!fields || fields->node != 1) return false;
        return fields->endpoint == tr::net::kCanControlEndpoint || fields->endpoint == kTrapBase;
    });
    tx_a.send(weld_payload);
    bus.set_drop(nullptr);

    // The headline. Unfixed, a fourth delivery appears: 24 bytes of 0xA1 ++ 0xB2, the exact
    // length the trap's manifest promised, indistinguishable downstream from good data.
    check(wait_until([&] { return tx_b.dropped_stale_binding() == 2; }, 2s),
          "both manifest-less slices were refused against the prior-lap binding and counted");
    check(sink.count() == 3, "NOTHING was delivered from the weld — no fourth group");
    check(tx_b.dropped_groups() >= 1,
          "the stale group's buffered slice was reclaimed, counted on dropped_groups()");
    check(tx_b.drop_stats().dropped_rx == 0, "the refusal is NOT folded into dropped_rx");

    // Non-vacuity: the guard refuses a prior lap, not the ordinary path. The next group
    // carries its own advertise, so it is delivered byte-exact and moves no counter.
    const std::uint64_t refused_before = tx_b.dropped_stale_binding();
    const std::vector<std::byte> good = make_payload(3 * kWin);
    tx_a.send(good);
    check(sink.wait_for_count(4, 10s), "a group with its own advertise still delivers");
    check(equal_bytes(sink.last(), good), "and it is delivered byte-exact as itself");
    check(tx_b.dropped_stale_binding() == refused_before,
          "the counter did not move on the healthy path");
}

/** @brief A one-slice, non-delivered advertise binding `{0, node, endpoint}`: a binding that
 *         creates no reassembly group, which is all the table-bound tests need. */
can::advertise_t one_slot_advertise(std::uint16_t node, std::uint16_t endpoint) {
    can::advertise_t adv;
    adv.can_id = can::encode_can_id({0, node, endpoint});
    adv.group_total_len = 8;
    adv.slice_count = 1;
    adv.target = 7;  // addressed elsewhere: learned and consumed, never reassembled
    adv.path = "p";
    return adv;
}

/**
 * @brief #2203 — an advertise binds only its carrier's own slots, in our version band.
 *
 * A node advertises its own data slots on its own control ID, so an advertise naming another
 * node, or another protocol version, than the frame that carried it binds nothing and is
 * counted on dropped_rx. Non-vacuity: the same advertise from its own node binds.
 */
void test_advertise_must_match_its_carrier() {
    std::printf("transport_can refuses an advertise that does not match its carrier (#2203):\n");
    fake_can_bus_t bus;
    fake_link_t injector(bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_b(std::move(link_b), rx_test_config());

    can::advertise_t other_node = one_slot_advertise(/*node=*/3, 5);
    inject_advertise(injector, /*node=*/1, other_node);  // node 1 claims node 3's slot
    can::advertise_t other_version = one_slot_advertise(/*node=*/1, 6);
    other_version.can_id = can::encode_can_id({1, 1, 6});
    inject_advertise(injector, /*node=*/1, other_version);
    check(wait_until([&] { return tx_b.drop_stats().dropped_rx == 2; }, 2s),
          "both mismatched advertises were refused and counted on dropped_rx");
    check(!tx_b.learned_binding(other_node.can_id).has_value(),
          "an advertise naming another node than its carrier binds nothing");
    check(!tx_b.learned_binding(other_version.can_id).has_value(),
          "an advertise naming another protocol version binds nothing");

    inject_advertise(injector, /*node=*/3, other_node);
    check(wait_until([&] { return tx_b.learned_binding(other_node.can_id).has_value(); }, 2s),
          "the same advertise from its own node binds");
    check(tx_b.drop_stats().dropped_rx == 2, "and moves no counter");
}

/**
 * @brief #2203 — the learned-binding table stops at the build's per-link cap, never evicting.
 *
 * Enough nodes each fill their whole data-endpoint window to reach
 * `config_t::kCanLearnedBindings`; one more new binding is refused and counted on
 * dropped_binding_cap, and every binding already learned survives. A re-issue of a slot the
 * table already holds is a rewrite, so the cap never refuses it.
 */
void test_binding_table_is_capped_per_link() {
    std::printf("transport_can learned-binding table is capped per link (#2203):\n");
    fake_can_bus_t bus;
    fake_link_t injector(bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::transport_can_config_t cfg = rx_test_config();
    cfg.rx_ttl = 60s;
    tr::net::can_transport_t tx_b(std::move(link_b), cfg);

    constexpr std::size_t kCap = tr::graph::config_t::kCanLearnedBindings;
    constexpr std::uint16_t kFirst = tr::net::kCanFirstDataEndpoint;
    // Nodes 1, 3, 4, ... (node 2 is the receiver), each filling its window until kCap.
    std::size_t sent = 0;
    std::uint16_t node = 1;
    std::uint16_t ep = kFirst;
    std::uint32_t last_id = 0;
    for (; sent < kCap; ++sent) {
        const can::advertise_t adv = one_slot_advertise(node, ep);
        inject_advertise(injector, node, adv);
        last_id = adv.can_id;
        if (ep == can::kEndpointMax) {
            node = static_cast<std::uint16_t>(node == 1 ? 3 : node + 1);
            ep = kFirst;
        } else {
            ++ep;
        }
    }
    check(wait_until([&] { return tx_b.learned_binding(last_id).has_value(); }, 30s),
          "the table filled to the cap");
    check(tx_b.dropped_binding_cap() == 0 && tx_b.drop_stats().dropped_rx == 0,
          "nothing was refused on the way to the cap");

    const can::advertise_t over = one_slot_advertise(node, ep);
    inject_advertise(injector, node, over);
    check(wait_until([&] { return tx_b.dropped_binding_cap() == 1; }, 2s),
          "the binding past the cap was refused and counted on dropped_binding_cap");
    check(!tx_b.learned_binding(over.can_id).has_value(), "it bound nothing");
    check(tx_b.learned_binding(one_slot_advertise(1, kFirst).can_id).has_value(),
          "the oldest binding was NOT evicted to make room");

    // A re-issue of a slot already held rewrites it in place, cap or no cap.
    can::advertise_t again = one_slot_advertise(1, kFirst);
    again.path = "q2";
    inject_advertise(injector, 1, again);
    std::array<char, 8> path{};
    check(wait_until(
              [&] {
                  const auto b = tx_b.learned_binding(again.can_id, path);
                  return b && b->path == "q2";
              },
              2s),
          "a re-issue at the cap rewrote its own slot");
    check(tx_b.dropped_binding_cap() == 1, "and the cap did not refuse it");
}

/**
 * @brief #2200 / #2203 — a same-id re-issue rewrites its slot in place and discards the old
 *        group, so the fresh group delivers as itself.
 *
 * Node 1 advertises a 2-slice group and only its first slice arrives. A fresh advertise under
 * the very same id (the wrapped allocator re-issuing that base) keeps the slot, takes the new
 * manifest and path, and reclaims the half-built group; the fresh group's two slices then
 * deliver at the NEW total length.
 */
void test_same_id_reissue_rewrites_in_place() {
    std::printf("transport_can same-id re-issue rewrites the binding in place:\n");
    fake_can_bus_t bus;
    fake_link_t injector(bus);
    sink_t sink;
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::transport_can_config_t cfg = rx_test_config();
    cfg.rx_ttl = 60s;
    tr::net::can_transport_t tx_b(std::move(link_b), cfg);
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    tx_b.set_receiver(rx);

    constexpr std::uint16_t kBase = 9;
    can::advertise_t first;
    first.can_id = can::encode_can_id({0, 1, kBase});
    first.group = true;
    first.group_total_len = 16;
    first.slice_count = 2;
    first.path = "old/path";
    inject_advertise(injector, 1, first);
    inject_data(injector, 1, kBase);  // the second slice is lost
    check(wait_until([&] { return tx_b.learned_binding(first.can_id).has_value(); }, 2s),
          "the first binding was learned with its group half-built");

    can::advertise_t fresh = first;
    fresh.group_total_len = 12;  // a different manifest under the same id
    fresh.path = "new/path";
    inject_advertise(injector, 1, fresh);
    inject_data(injector, 1, kBase);
    inject_data(injector, 1, kBase + 1);
    check(sink.wait_for_count(1, 2s), "the fresh group delivered");
    check(sink.last().size() == fresh.group_total_len,
          "it delivered at the FRESH manifest's length, not the old one's");
    check(tx_b.dropped_groups() == 1, "the half-built group was reclaimed once, counted");
    std::array<char, 16> path{};
    const auto b = tx_b.learned_binding(first.can_id, path);
    check(b && b->path == "new/path" && b->group_total_len == fresh.group_total_len,
          "the slot now holds the fresh manifest and path");
    check(sink.count() == 1 && tx_b.drop_stats().dropped_rx == 0,
          "nothing else delivered or dropped");
}

}  // namespace

/**
 * @brief ADR-0053 §5: the owning peer-named sink receives the reassembled group AS THE ROPE IT
 *        ALREADY IS — one link per slice, CAN-FD DLC padding trimmed by SHORTENING the tail link
 *        (never a flatten), bytes byte-exact, zero-copy.
 */
void test_rope_delivery() {
    std::printf("transport_can owning rope delivery (ADR-0053):\n");

    fake_can_bus_t bus;
    // Capture state + named peer-rope lambda BEFORE the transports (the slot
    // binds the callable by address; ~can_transport_t joins its receive thread).
    std::mutex m;
    std::condition_variable cv;
    std::string peer;
    std::optional<tr::view::rope_t> got;
    // The seam tags the frame with the sender's HANDLE (#1294); the NAME the case asserts
    // on is resolved back from it through the bus's own `peer_name`, which is the whole of
    // the round trip this delivery is supposed to make.
    tr::net::bus_link_t* rx_bus = nullptr;
    auto peer_rope_rx = [&](tr::net::peer_handle_t handle, tr::view::rope_t frame) {
        std::array<char, tr::net::kPeerNameChars> scratch{};
        const std::lock_guard lock(m);
        peer = rx_bus != nullptr ? rx_bus->peer_name(handle, scratch) : std::string_view{};
        got = std::move(frame);  // the refcounted links outlive the callback
        cv.notify_all();
    };
    auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);

    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::FD, "p"});
    tr::net::can_transport_t tx_b(std::move(link_b),
                                  {0, 2, tr::net::can::can_frame_mode_t::FD, "q"});

    check(tx_b.delivers_ropes(), "can_transport_t::delivers_ropes() is true");

    rx_bus = tx_b.bus();
    tx_b.set_peer_rope_receiver(peer_rope_rx);

    // 100 bytes in FD: slices 64 + 36; the 36-byte tail was padded to DLC 48 on
    // the wire, and the padding must not reach the delivered value.
    const std::vector<std::byte> payload = make_payload(100);
    tx_a.send(payload);

    std::unique_lock lock(m);
    const bool arrived = cv.wait_for(lock, 2s, [&] { return got.has_value(); });
    check(arrived, "group delivered to the owning peer-named sink");
    if (!arrived) return;

    check(peer == "n1", "delivered under the SENDER's peer name");
    check(got->total_length() == payload.size(), "rope length == advertised total (trimmed)");
    check(got->link_count() == 1, "one link: the group's one segment (#2258)");
    std::vector<std::byte> flatbytes;
    got->walk([&](std::span<const std::byte> sp) {
        flatbytes.insert(flatbytes.end(), sp.begin(), sp.end());
    });
    check(equal_bytes(flatbytes, payload), "rope bytes are byte-exact");
}

/**
 * @brief The driver's back-pressure gate a test arms on one slice of one group (#2262).
 *
 * Shared by the test thread and the sending threads: it records every frame in the order
 * the transport handed it to the "driver", and parks the writer of the armed frame until
 * the test releases it, which is what a full TWAI queue does to `write_raw`.
 */
struct tx_gate_t {
    std::mutex m;
    std::condition_variable cv;
    std::uint32_t block_id = 0;  // the CAN id whose write parks; 0 = never
    bool blocked = false;        // a writer is parked on block_id
    bool released = false;
    std::vector<tr::net::can_frame_data_t> log;  // the bus order, as the driver saw it

    /** @brief Wait until a writer is parked on the armed frame. */
    bool wait_blocked(std::chrono::milliseconds budget) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, budget, [this] { return blocked; });
    }
    void release() {
        const std::lock_guard lock(m);
        released = true;
        cv.notify_all();
    }
    [[nodiscard]] std::vector<tr::net::can_frame_data_t> snapshot() {
        const std::lock_guard lock(m);
        return log;
    }
};

/** @brief A fake link whose driver blocks on the gate's armed frame, then forwards to a bus. */
class gated_link_t : public tr::net::can_link_t {
   public:
    gated_link_t(fake_can_bus_t& bus, tx_gate_t& gate) : out_(bus), gate_(gate) {}
    void write_raw(const tr::net::can_frame_data_t& f) override {
        {
            std::unique_lock lock(gate_.m);
            if (f.id == gate_.block_id && !gate_.released) {
                gate_.blocked = true;
                gate_.cv.notify_all();
                gate_.cv.wait(lock, [this] { return gate_.released; });
            }
            gate_.log.push_back(f);
        }
        out_.write_raw(f);
    }
    void on_receive(rx_fn_t rx) override { out_.on_receive(std::move(rx)); }
    void start() override { out_.start(); }

   private:
    fake_link_t out_;
    tx_gate_t& gate_;
};

/** @brief Every payload a receiver delivered, in order. */
struct all_sink_t {
    std::mutex m;
    std::vector<std::vector<std::byte>> got;
    void on(std::span<const std::byte> f) {
        const std::lock_guard lock(m);
        got.emplace_back(f.begin(), f.end());
    }
    [[nodiscard]] std::size_t count() {
        const std::lock_guard lock(m);
        return got.size();
    }
};

/**
 * @brief The endpoints of node 1's data frames inside `[base, base + n)`, in log order.
 *
 * A group's slices are contiguous on its own id run when this is exactly
 * `base, base + 1, ..., base + n - 1`: every slice once, in index order, and no frame of
 * any other group on the run.
 */
std::vector<std::uint16_t> run_of(const std::vector<tr::net::can_frame_data_t>& log,
                                  std::uint16_t base, std::size_t n) {
    std::vector<std::uint16_t> eps;
    for (const auto& f : log) {
        const auto fields = can::decode_can_id(f.id);
        if (fields && fields->node == 1 && fields->endpoint >= base && fields->endpoint < base + n)
            eps.push_back(fields->endpoint);
    }
    return eps;
}

bool is_run(const std::vector<std::uint16_t>& eps, std::uint16_t base, std::size_t n) {
    if (eps.size() != n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (eps[i] != base + i) return false;
    }
    return true;
}

/**
 * @brief #2262 — a driver that blocks mid-group no longer holds a second sender for the
 *        whole group, and each group's slices still go out whole and in order on its run.
 *
 * Group A (6 slices) parks in the driver on its third slice. Group B (3 slices) is sent
 * from another thread on the SAME transport and must return while A is still parked:
 * before the fix tx_m_ was held across A's whole slice loop, so B waited out A's
 * back-pressure. Both are then delivered byte-exact to a peer, and the driver's log shows
 * each group's slices as one unbroken, ordered run of its own ids.
 */
void test_blocked_group_does_not_hold_a_concurrent_sender() {
    std::printf(
        "transport_can driver back-pressure mid-group does not hold another sender "
        "(#2262):\n");

    fake_can_bus_t bus;
    all_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    tx_gate_t gate;
    constexpr std::uint16_t kFirst = tr::net::kCanFirstDataEndpoint;
    constexpr std::size_t kA = 6;
    constexpr std::size_t kB = 3;
    constexpr std::size_t kWin = tr::net::can::kCanClassicMaxData;
    gate.block_id = can::encode_can_id({0, 1, static_cast<std::uint16_t>(kFirst + 2)});

    auto link_a = tr::mem::make_poly<gated_link_t>(tr::mem::net_source(), bus, gate);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    tr::net::can_transport_t tx_b(std::move(link_b), rx_test_config());
    tx_b.set_receiver(rx);

    const std::vector<std::byte> a_payload(kA * kWin, std::byte{0xA1});
    const std::vector<std::byte> b_payload(kB * kWin, std::byte{0xB2});
    std::thread a_thread([&] { tx_a.send(a_payload); });
    check(gate.wait_blocked(2s), "group A is parked in the driver on its third slice");

    std::atomic<bool> b_done{false};
    std::thread b_thread([&] {
        tx_a.send(b_payload);
        b_done.store(true);
    });
    const bool b_free = wait_until([&] { return b_done.load(); }, 2s);
    check(b_free, "group B's send returned while group A was still parked in the driver");

    gate.release();
    a_thread.join();
    b_thread.join();

    check(wait_until([&] { return sink.count() >= 2; }, 5s), "both groups were delivered");
    {
        const std::lock_guard lock(sink.m);
        const bool a_ok = std::find(sink.got.begin(), sink.got.end(), a_payload) != sink.got.end();
        const bool b_ok = std::find(sink.got.begin(), sink.got.end(), b_payload) != sink.got.end();
        check(a_ok && b_ok && sink.got.size() == 2,
              "each group was delivered byte-exact as itself, nothing welded or extra");
    }
    const auto log = gate.snapshot();
    check(is_run(run_of(log, kFirst, kA), kFirst, kA),
          "group A's slices went out whole and in index order on its own id run");
    check(is_run(run_of(log, kFirst + kA, kB), kFirst + kA, kB),
          "group B's slices went out whole and in index order on its own, disjoint run");
    if (b_free) {
        // B finished inside A's group: the bus order proves the lock no longer spans it.
        const auto at = [&](std::uint32_t id) {
            return std::find_if(log.begin(), log.end(), [&](const auto& f) { return f.id == id; }) -
                   log.begin();
        };
        check(at(can::encode_can_id({0, 1, kFirst + kA + kB - 1})) < at(gate.block_id),
              "B's last slice reached the driver before A's parked slice did");
    }
    check(tx_b.drop_stats().dropped_rx == 0 && tx_b.dropped_groups() == 0,
          "the receiver dropped nothing");
    check(tr::net::can_transport_test_door_t::fence_waits(tx_a) == 0,
          "no send parked at the lap fence: nothing wrapped");
}

/**
 * @brief #2262 — the lap fence: a group that would wrap the endpoint allocator waits until
 *        no group is in flight, so it never re-issues the ids of a group still being sent.
 *
 * With the lock no longer spanning a group, a wrapping reservation could otherwise land
 * on the very run a parked group is still sending on. Its advertise would retire that
 * group's binding and the parked tail would weld onto the new group.
 */
void test_wrap_waits_for_the_group_in_flight() {
    std::printf("transport_can allocator wrap waits for the group in flight (#2262):\n");

    fake_can_bus_t bus;
    all_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.on(f); };
    tx_gate_t gate;
    constexpr std::uint16_t kFirst = tr::net::kCanFirstDataEndpoint;
    constexpr std::size_t kA = 6;
    constexpr std::size_t kWin = tr::net::can::kCanClassicMaxData;
    // One slot more than the window has left after A, so its reservation must wrap.
    constexpr std::size_t kWrap = can::kEndpointMax - (kFirst + kA) + 2;
    static_assert(kWrap <= tr::net::kCanMaxGroupSlices, "the wrapping group must be sendable");
    gate.block_id = can::encode_can_id({0, 1, static_cast<std::uint16_t>(kFirst + 2)});

    auto link_a = tr::mem::make_poly<gated_link_t>(tr::mem::net_source(), bus, gate);
    auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
    tr::net::can_transport_t tx_a(std::move(link_a),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "sensor/temp"});
    tr::net::transport_can_config_t cfg_b = rx_test_config();
    cfg_b.rx_ttl = 60s;  // out of reach: only the fence may keep the groups apart
    tr::net::can_transport_t tx_b(std::move(link_b), cfg_b);
    tx_b.set_receiver(rx);

    const std::vector<std::byte> a_payload(kA * kWin, std::byte{0xA1});
    const std::vector<std::byte> w_payload(kWrap * kWin, std::byte{0xC3});
    std::thread a_thread([&] { tx_a.send(a_payload); });
    check(gate.wait_blocked(2s), "group A is parked in the driver on its third slice");

    std::atomic<bool> w_done{false};
    std::thread w_thread([&] {
        tx_a.send(w_payload);
        w_done.store(true);
    });
    // Deterministic: the fence counts the park before it waits, under tx_m_.
    check(
        wait_until([&] { return tr::net::can_transport_test_door_t::fence_waits(tx_a) >= 1; }, 2s),
        "the wrapping group parked at the lap fence while group A was in flight");
    check(!w_done.load(), "the wrapping group waits while group A is still in flight");
    check(run_of(gate.snapshot(), kFirst, kA).size() == 2,
          "nothing reached A's run while A was parked (only its first two slices)");

    gate.release();
    a_thread.join();
    w_thread.join();

    check(wait_until([&] { return sink.count() >= 2; }, 10s), "both groups were delivered");
    {
        const std::lock_guard lock(sink.m);
        const bool a_ok = std::find(sink.got.begin(), sink.got.end(), a_payload) != sink.got.end();
        const bool w_ok = std::find(sink.got.begin(), sink.got.end(), w_payload) != sink.got.end();
        check(a_ok && w_ok && sink.got.size() == 2,
              "A and the wrapping group were each delivered byte-exact, never welded");
    }
    check(tx_b.dropped_stale_binding() == 0, "no slice resolved to a retired binding");
}

/**
 * @brief #2258 — a reassembled message costs ONE receive-backend allocation and arrives as a
 *        ONE-link rope, at every size.
 *
 * The receiver drew one segment per CAN data field and chained them, so a 1 KiB classic message
 * was 128 allocations and a 128-link rope. The advertise names the group's total length, so the
 * receiver now draws one segment of that size when it admits the group and copies each slice
 * into place. This pins the count, per message, at 64 B, 1 KiB, 4 KiB and 16 KiB, classic (the
 * worst case: 8 B slices) and FD.
 */
void test_one_segment_per_message() {
    std::printf("transport_can reassembly draws one segment per message (#2258):\n");
    for (const auto mode :
         {tr::net::can::can_frame_mode_t::CLASSIC, tr::net::can::can_frame_mode_t::FD}) {
        fake_can_bus_t bus;
        std::mutex m;
        std::condition_variable cv;
        std::optional<tr::view::rope_t> got;
        auto rope_rx = [&](tr::net::peer_handle_t, tr::view::rope_t frame) {
            const std::lock_guard lock(m);
            got = std::move(frame);
            cv.notify_all();
        };
        counting_backend_t counting;
        auto link_a = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
        auto link_b = tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus);
        tr::net::transport_can_config_t cfg_b{0, 2, mode, "q"};
        cfg_b.rx_backend = &counting;
        tr::net::can_transport_t tx_a(std::move(link_a), {0, 1, mode, "p"});
        tr::net::can_transport_t tx_b(std::move(link_b), cfg_b);
        tx_b.set_peer_rope_receiver(rope_rx);

        for (const std::size_t size :
             {std::size_t{64}, std::size_t{1024}, std::size_t{4096}, std::size_t{16384}}) {
            const std::size_t before = counting.allocs.load();
            const std::vector<std::byte> payload = make_payload(size);
            tx_a.send(payload);
            std::unique_lock lock(m);
            const bool arrived = cv.wait_for(lock, 5s, [&] { return got.has_value(); });
            const std::size_t allocs = counting.allocs.load() - before;
            std::printf("    %s %zu B: %zu receive allocation(s), %zu link(s)\n",
                        mode == tr::net::can::can_frame_mode_t::FD ? "FD" : "classic", size, allocs,
                        arrived ? got->link_count() : 0);
            check(arrived, "  the message was delivered");
            if (!arrived) return;
            check(allocs == 1, "  exactly ONE receive-backend allocation for the message");
            check(got->link_count() == 1, "  delivered as a one-link rope");
            std::vector<std::byte> flat;
            got->walk([&](std::span<const std::byte> sp) {
                flat.insert(flat.end(), sp.begin(), sp.end());
            });
            check(equal_bytes(flat, payload), "  byte-exact");
            got.reset();
        }
    }
}

/** @brief The teardown table's CAN rig (#2813): two transports on one fake bus, the link
 *         under test delivering on its fake link's receive thread. */
struct can_teardown_rig_t {
    static constexpr const char* name = "can";
    can_teardown_rig_t() {
        link_.emplace(tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus_),
                      tr::net::transport_can_config_t{.version = 0,
                                                      .node = 2,
                                                      .mode = can::can_frame_mode_t::CLASSIC,
                                                      .path = "under/test"});
        peer_.emplace(
            tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus_),
            tr::net::transport_can_config_t{
                .version = 0, .node = 1, .mode = can::can_frame_mode_t::CLASSIC, .path = "peer"});
    }
    bool ok() { return true; }
    tr::net::transport_t& link() { return *link_; }
    void poke() { peer_->send(make_payload(4)); }
    void destroy_link() { link_.reset(); }
    fake_can_bus_t bus_;
    std::optional<tr::net::can_transport_t> link_;
    std::optional<tr::net::can_transport_t> peer_;
};

/** @brief CAN against the one teardown table: it already met the contract (#2786). */
void test_teardown_table() {
    tr::testing::teardown::run_table<can_teardown_rig_t>(
        [](bool ok, std::string_view what) { check(ok, what); });
}

/** @brief #3551: the `can` factory names the SPEC key it refuses. It has no retired key: one it
 *         does not know is an unknown pair, ignored (RFC-0014 Amendment 4). */
void test_factory_refusal_names_the_key() {
    std::printf("the can factory names the SPEC key it refuses (#3551):\n");
    using tr::graph::status_t;
    using tr::net::conn_spec_t;
    const auto factory = tr::net::can_transport_factory();
    const auto s = tr::testing::whole_settings(tr::net::conn_role_t::DIAL);
    const auto refused = [&](const conn_spec_t& spec, std::string_view key) {
        tr::testing::check_refusal(factory, s, spec, status_t::TYPE_MISMATCH, key);
    };
    refused(conn_spec_t("x").u16("node", 1), "ifname");
    refused(conn_spec_t("x").text("ifname", "none0"), "node");
    refused(conn_spec_t("x").text("ifname", "none0").u16("node", 0xFFFF), "node");
    refused(conn_spec_t("x").text("ifname", "none0").u16("node", 1).u8("version", 0xFF), "version");
    tr::testing::check_refusal(factory, s, conn_spec_t("x").text("ifname", "none0").u16("node", 1),
                               status_t::TRANSPORT_DOWN, {});
}

int main() {
    test_factory_refusal_names_the_key();
    test_roundtrip(tr::net::can::can_frame_mode_t::CLASSIC, 20, "classic, multi-frame");
    test_roundtrip(tr::net::can::can_frame_mode_t::FD, 150, "CAN-FD, multi-frame");
    test_single_value();
    test_fd_dlc_padding();
    test_rope_delivery();
    test_one_segment_per_message();
    test_control_stream_resync();
    test_lifecycle();
    test_clean_run_counters_are_zero();
    test_presink_window_drop_is_named();
    test_pending_flood_is_capped_and_counted();
    test_pending_slices_age_out();
    test_zero_peer_ttl_does_not_disable_the_age_out();
    test_incomplete_group_is_swept();
    test_max_groups_reaches_the_reassembly_buffer();
    test_oversized_group_is_refused_before_advertising();
    test_u16_slice_count_wrap_cannot_advertise_a_hello();
    test_rx_segment_refusal_drops_the_group_and_counts();
    test_oversize_advertise_is_refused_and_counted();
    test_admission_is_bounded_by_the_link_caps();
    test_rx_zero_length_slice_drops_the_group_and_counts();
    test_endpoint_wraparound_does_not_alias_stale_state();
    test_stale_lap_binding_is_refused_not_welded();
    test_advertise_must_match_its_carrier();
    test_binding_table_is_capped_per_link();
    test_same_id_reissue_rewrites_in_place();
    test_blocked_group_does_not_hold_a_concurrent_sender();
    test_wrap_waits_for_the_group_in_flight();
    test_teardown_table();
    return tr::testing::summary("transport_can");
}
