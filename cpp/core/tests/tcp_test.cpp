/**
 * @file
 * @brief M6 TCP transport tests: length-prefix framing over a real localhost TCP stream.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Proves the stream properties UDP never exercises — a frame split across many
 * small writes reassembles (partial reads), two frames coalesced into one write
 * split apart (stream boundaries honored), and an oversize prefix is rejected as
 * malformed. Plus the ADR-0042 owning-delivery segment identity, backpressure
 * drain (framing sync survives exhaustion), an end-to-end two-node FWD delivery
 * through graph_t + fwd_router_t over TCP (ADR-0040 explicit source routing), and
 * a config-created `kind=tcp` connection via a SPEC written to a module's creator
 * endpoint `/net/<module>/conn` (RFC-0014 §2 — S7 retired the `:children[]` door). A dial
 * link receives, and a server sheds a refused body, under lwIP's recvmsg rule (`recvmsg` is
 * wrapped to apply it). Built under
 * TSan (the recv thread + receiver handoff) and ASan+UBSan. Listeners bind
 * ephemeral ports (local_port()) except the fixed-port config test.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tracer.hpp"
#include "link_edge_log.hpp"
#include "lwip_send_rule.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using namespace std::chrono_literals;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::tcp_transport_t;
using tr::view::view_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::frame_sink_t;

/** @brief lwIP's `lwip_recvmsg` refuses an iovec entry with a null base or no length (EINVAL),
 *         where glibc takes it; with this set, the wrapped `recvmsg` below refuses it the
 *         same way, so the host runs the socket rule a chip target's stack applies. */
std::atomic<bool> lwip_rule{false};
/** @brief The reads the lwIP rule refused. */
std::atomic<int> lwip_refused{0};
}  // namespace

extern "C" ssize_t __real_recvmsg(int fd, msghdr* msg, int flags);
extern "C" ssize_t __wrap_recvmsg(int fd, msghdr* msg, int flags) {
    const std::span<const ::iovec> iov(msg->msg_iov, msg->msg_iovlen);
    if (lwip_rule.load() && std::ranges::any_of(iov, [](const ::iovec& v) {
            return v.iov_base == nullptr || v.iov_len == 0;
        })) {
        lwip_refused.fetch_add(1);
        errno = EINVAL;
        return -1;
    }
    return __real_recvmsg(fd, msg, flags);
}

namespace {

/**
 * @brief A raw POSIX TCP client — the test's hand on the wire, so writes can be split and coalesced
 *        at will (a tcp_transport_t dialer would hide the boundaries).
 */
struct raw_client_t {
    int fd = -1;

    explicit raw_client_t(std::uint16_t port) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &peer.sin_addr);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&peer), sizeof(peer)) < 0) {
            ::close(fd);
            fd = -1;
        }
    }
    ~raw_client_t() {
        if (fd >= 0) ::close(fd);
    }
    void write(std::span<const std::byte> bytes) {
        std::size_t off = 0;
        while (off < bytes.size()) {
            const ssize_t n = ::send(fd, bytes.data() + off, bytes.size() - off, 0);
            if (n <= 0) return;
            off += static_cast<std::size_t>(n);
        }
    }
};

/** @brief One length-prefixed record: u32-LE len ++ payload (the M6 transport framing). */
std::vector<std::byte> record(std::span<const std::byte> payload) {
    std::vector<std::byte> out;
    tr::detail::append_le(out, static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<std::byte> test_frame(std::size_t len, std::uint8_t seed) {
    std::vector<std::byte> f(len);
    for (std::size_t i = 0; i < len; ++i) f[i] = static_cast<std::byte>(seed + i);
    return f;
}

/**
 * @brief Read up to @p want bytes off @p fd within @p budget — the raw client's eye on the
 *        wire, returning whatever arrived when the budget expires (so "nothing arrived" is an
 *        answer the caller can check, not a hang).
 */
std::vector<std::byte> read_within(int fd, std::size_t want, std::chrono::milliseconds budget) {
    std::vector<std::byte> got;
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (got.size() < want) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) break;
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, static_cast<int>(left.count())) <= 0) break;
        std::array<std::byte, 256> chunk;
        const std::size_t take = std::min(chunk.size(), want - got.size());
        const ssize_t n = ::recv(fd, chunk.data(), take, 0);
        if (n <= 0) break;
        got.insert(got.end(), chunk.begin(), chunk.begin() + n);
    }
    return got;
}

void test_raw_frame_duplex() {
    std::printf("TCP transport — raw frames both ways over localhost:\n");
    // Sinks + named receiver lambdas BEFORE the transports: the slot binds the
    // callable by address, and ~tcp_transport_t joins the recv thread, so the
    // callable must outlive the transport.
    frame_sink_t at_listener, at_dialer;
    auto listener_rx = [&](std::span<const std::byte> f) { at_listener.push(f); };
    auto dialer_rx = [&](std::span<const std::byte> f) { at_dialer.push(f); };
    tcp_transport_t listener(std::uint16_t{0});
    check(listener.ok(), "listener bound (ephemeral port)");
    tcp_transport_t dialer("127.0.0.1", listener.local_port());
    check(dialer.ok(), "dialer connected");
    dialer.start_receiving();
    (void)tr::testing::wait_until_up(dialer);  // a send before the connect is a drop

    listener.set_receiver(listener_rx);
    dialer.set_receiver(dialer_rx);

    const auto f1 = test_frame(5, 0x10);
    dialer.send(f1);
    check(at_listener.wait_for_count(1, 2000ms), "dialer->listener frame received");
    check(at_listener.count() == 1 && at_listener.at(0) == f1, "received bytes are identical");

    // The reply direction: the listener sends to its accepted peer.
    const auto f2 = test_frame(9, 0x40);
    listener.send(f2);
    check(at_dialer.wait_for_count(1, 2000ms), "listener->dialer frame received");
    check(at_dialer.count() == 1 && at_dialer.at(0) == f2, "reply bytes are identical");
}

void test_partial_and_coalesced() {
    std::printf("TCP transport — split writes reassemble, coalesced writes split:\n");
    frame_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
    tcp_transport_t listener(std::uint16_t{0});
    listener.set_receiver(rx);

    raw_client_t client(listener.local_port());
    check(client.fd >= 0, "raw client connected");

    // One frame deliberately split across MANY small writes — the prefix arrives
    // byte by byte, the body in two chunks, with pauses so each lands in its own
    // TCP segment (partial-read reassembly across every boundary).
    const auto f1 = test_frame(64, 0x01);
    const auto r1 = record(f1);
    for (std::size_t i = 0; i < 4; ++i) {  // the prefix, one byte at a time
        client.write(std::span(r1).subspan(i, 1));
        std::this_thread::sleep_for(20ms);
    }
    client.write(std::span(r1).subspan(4, 10));  // body head...
    std::this_thread::sleep_for(20ms);
    client.write(std::span(r1).subspan(14));  // ...body tail
    check(sink.wait_for_count(1, 2000ms), "split frame reassembled into ONE delivery");
    check(sink.count() == 1 && sink.at(0) == f1, "reassembled bytes are identical");

    // Two complete frames coalesced into ONE write — the reader must honor the
    // record boundaries and deliver two frames with the right contents.
    const auto f2 = test_frame(7, 0x60);
    const auto f3 = test_frame(31, 0x90);
    std::vector<std::byte> both = record(f2);
    const auto r3 = record(f3);
    both.insert(both.end(), r3.begin(), r3.end());
    client.write(both);
    check(sink.wait_for_count(3, 2000ms), "coalesced write delivered as TWO frames");
    check(sink.count() == 3 && sink.at(1) == f2 && sink.at(2) == f3,
          "stream boundaries honored (both frames byte-identical)");
}

/**
 * @brief The body read pulls the NEXT prefix in with it (#2133): every way that prefix can land
 *        relative to the body before it must still frame — whole behind the body, split across
 *        the body's read and a later one, an empty record riding behind a body, and a body that
 *        ends a write alone (the read must not wait for a prefix that is not coming).
 */
void test_read_ahead_prefix_boundaries() {
    std::printf("TCP transport — the prefix read ahead with a body frames at every boundary:\n");
    frame_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
    tcp_transport_t listener(std::uint16_t{0});
    listener.set_receiver(rx);
    raw_client_t client(listener.local_port());
    check(client.fd >= 0, "raw client connected");

    // A lone frame: nothing follows its body, so the read completes on the body alone.
    const auto f1 = test_frame(48, 0x11);
    client.write(record(f1));
    check(sink.wait_for_count(1, 2000ms) && sink.at(0) == f1,
          "a lone frame is delivered without waiting for a next prefix");

    // Body + HALF the next prefix in one write, the rest of that record later: the read ahead
    // lands 2 bytes, the next prefix read completes the other 2.
    const auto f2 = test_frame(1024, 0x22);
    const auto f3 = test_frame(5, 0x33);
    std::vector<std::byte> w = record(f2);
    const auto r3 = record(f3);
    w.insert(w.end(), r3.begin(), r3.begin() + 2);
    client.write(w);
    std::this_thread::sleep_for(20ms);
    client.write(std::span(r3).subspan(2));
    check(sink.wait_for_count(3, 2000ms) && sink.at(1) == f2 && sink.at(2) == f3,
          "a prefix split across the body read and the next read frames intact");

    // Body, an EMPTY record, then a frame, all in one write: the read ahead brings in the empty
    // record's prefix (a no-op), and the frame behind it still frames.
    const auto f4 = test_frame(4096, 0x44);
    const auto f5 = test_frame(17, 0x55);
    std::vector<std::byte> w2 = record(f4);
    const auto r0 = record({});
    const auto r5 = record(f5);
    w2.insert(w2.end(), r0.begin(), r0.end());
    w2.insert(w2.end(), r5.begin(), r5.end());
    client.write(w2);
    check(sink.wait_for_count(5, 2000ms) && sink.at(3) == f4 && sink.at(4) == f5,
          "an empty record read ahead behind a body is skipped, the next frame delivered");

    // Many frames back to back in one write (each body read carries the next prefix whole),
    // above and below 1 KiB.
    std::vector<std::vector<std::byte>> many;
    std::vector<std::byte> w3;
    for (std::size_t i = 0; i < 8; ++i) {
        many.push_back(test_frame(i % 2 == 0 ? 64 : 16384, static_cast<std::uint8_t>(i)));
        const auto r = record(many.back());
        w3.insert(w3.end(), r.begin(), r.end());
    }
    client.write(w3);
    check(sink.wait_for_count(13, 4000ms), "eight coalesced frames delivered as eight");
    bool same = sink.count() == 13;
    for (std::size_t i = 0; same && i < many.size(); ++i) same = sink.at(5 + i) == many[i];
    check(same, "every coalesced frame byte-identical, in order");
}

void test_oversize_prefix() {
    std::printf("TCP transport — an oversize length prefix is malformed:\n");
    std::atomic<int> delivered{0};
    auto rx = [&](std::span<const std::byte>) { delivered.fetch_add(1); };
    tcp_transport_t listener(std::uint16_t{0});
    listener.set_receiver(rx);

    raw_client_t client(listener.local_port());
    std::vector<std::byte> prefix;
    tr::detail::append_le(prefix, static_cast<std::uint32_t>(tcp_transport_t::kMaxFrame + 1));
    client.write(prefix);

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (listener.drop_stats().malformed_rx == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    check(listener.drop_stats().malformed_rx == 1, "the oversize prefix counted as malformed");
    check(delivered.load() == 0, "nothing delivered");

    // A desynced stream cannot be re-framed — the transport tears the connection
    // down, observable as EOF on the client side.
    std::array<std::byte, 1> b;
    const ssize_t n = ::recv(client.fd, b.data(), 1, 0);
    check(n == 0, "the connection was closed (EOF at the peer)");
}

/**
 * @brief A per-connection :settings max_frame tightens the receive cap below kMaxFrame: a prefix
 *        within the 16 MiB protocol ceiling but above the connection's cap is rejected as malformed
 *        (kMaxFrame→:settings; behavior-preserving default when 0).
 */
void test_settings_max_frame() {
    std::printf("TCP transport — a :settings max_frame tightens the receive cap:\n");
    std::atomic<int> delivered{0};
    auto rx = [&](std::span<const std::byte>) { delivered.fetch_add(1); };
    tcp_transport_t listener(std::uint16_t{0}, {.max_frame = 64});
    listener.set_receiver(rx);

    raw_client_t client(listener.local_port());
    std::vector<std::byte> prefix;
    tr::detail::append_le(prefix, std::uint32_t{100});  // 100 > 64 (cap), yet 100 < kMaxFrame
    client.write(prefix);

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (listener.drop_stats().malformed_rx == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    check(listener.drop_stats().malformed_rx == 1, "a frame above the :settings cap is malformed");
    check(delivered.load() == 0, "nothing delivered");
    std::array<std::byte, 1> b;
    check(::recv(client.fd, b.data(), 1, 0) == 0, "the connection was closed (EOF at the peer)");
}

/**
 * @brief A :settings max_frame is TIGHTEN-ONLY (#1035): a configured value ABOVE kMaxFrame is
 *        clamped to it, so a prefix just past the 16 MiB protocol default stays malformed even
 *        under a 32 MiB config — a config-writable key cannot widen the ingress buffering bound.
 *        Non-vacuous on every build: the TCP header compares the length only against max_frame,
 *        so without the clamp the 32 MiB cap ACCEPTS the prefix and drop_stats().malformed_rx
 *        never ticks.
 */
void test_settings_max_frame_cannot_raise_the_cap() {
    std::printf("TCP transport — a :settings max_frame above the default is clamped:\n");
    std::atomic<int> delivered{0};
    auto rx = [&](std::span<const std::byte>) { delivered.fetch_add(1); };
    tcp_transport_t listener(std::uint16_t{0}, {.max_frame = 2 * tcp_transport_t::kMaxFrame});
    listener.set_receiver(rx);

    raw_client_t client(listener.local_port());
    std::vector<std::byte> prefix;
    tr::detail::append_le(prefix, static_cast<std::uint32_t>(tcp_transport_t::kMaxFrame + 1));
    client.write(prefix);

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (listener.drop_stats().malformed_rx == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    check(listener.drop_stats().malformed_rx == 1,
          "a prefix above kMaxFrame is malformed even under a wider config (tighten-only)");
    check(delivered.load() == 0, "nothing delivered");
    // Bounded read: without the clamp the transport ACCEPTS the prefix and waits for a body,
    // so an unbounded recv would hang the red run instead of failing it.
    timeval tv{2, 0};
    ::setsockopt(client.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::array<std::byte, 1> b;
    check(::recv(client.fd, b.data(), 1, 0) == 0, "the connection was closed (EOF at the peer)");
}

/**
 * @brief A heap-delegating backend that RECORDS the size of every allocation asked of it — the
 *        instrument for "the refusal happened BEFORE any allocation proportional to the declared
 *        length", which a `drop_stats().malformed_rx` count alone cannot show.
 *
 * An optional @p cap is its capacity: it reports it (`max_segment_size`) and refuses a larger
 * draw by value, as a bounded source does. Every request is recorded before that refusal, so
 * a frame above the capacity that still reached `alloc` would be seen.
 *
 * @note `alloc` runs on the transport's recv thread while the test reads the counters, so both are
 *       atomics rather than a plain size/count pair.
 */
class alloc_watch_backend_t final : public tr::mem::mem_backend_t {
   public:
    explicit alloc_watch_backend_t(std::size_t cap = ~std::size_t{0}) noexcept
        : mem_backend_t("alloc_watch"), cap_(cap) {}

    tr::view::segment_t* alloc(std::size_t size,
                               tr::mem::alloc_hint_t hint = tr::mem::alloc_hint_t::NONE) override {
        calls_.fetch_add(1, std::memory_order_relaxed);
        std::size_t seen = largest_.load(std::memory_order_relaxed);
        while (size > seen) {
            if (largest_.compare_exchange_weak(seen, size, std::memory_order_relaxed)) break;
        }
        if (size > cap_) return nullptr;
        return tr::mem::heap_backend().alloc(size, hint);
    }
    void destroy(tr::view::segment_t* seg) noexcept override {
        tr::mem::heap_backend().destroy(seg);
    }
    [[nodiscard]] std::size_t max_segment_size() const noexcept override {
        return std::min(cap_, tr::mem::heap_backend().max_segment_size());
    }

    /** @brief How many allocations have been asked of this backend so far. */
    [[nodiscard]] std::size_t calls() const noexcept {
        return calls_.load(std::memory_order_relaxed);
    }
    /** @brief The largest size ever requested (0 if nothing was ever allocated). */
    [[nodiscard]] std::size_t largest() const noexcept {
        return largest_.load(std::memory_order_relaxed);
    }

   private:
    std::size_t cap_;
    std::atomic<std::size_t> calls_{0};
    std::atomic<std::size_t> largest_{0};
};

/**
 * @brief #934 — the frame cap's BOUNDARY, both sides, on a live stream: a frame of EXACTLY
 *        `max_frame` is delivered whole and counts nothing, and `max_frame + 1` is refused and the
 *        link closed — with the refusal proven to precede any allocation of the declared size.
 *
 * The complement of @ref test_settings_max_frame, which only ever declares a length far past the
 * cap and so passes under a `>=` comparison too. An off-by-one at this seam is either a node that
 * tears down a conforming peer's largest legal frame or a node that buffers one byte more than its
 * operator configured; only asserting both sides distinguishes them.
 *
 * The allocation evidence is the point of the injected `alloc_watch_backend_t`: after the at-cap
 * frame the backend has been asked for exactly `kCap` bytes, and the over-cap prefix adds NO
 * further request at all — refuse-and-close, not allocate-then-fail. `length_prefix_framer`'s
 * `len > max_frame` test runs before `backend.alloc(len)`, and this is what pins that order.
 */
void test_settings_max_frame_boundary() {
    std::printf("TCP transport — the max_frame boundary: at the cap delivers, one over closes:\n");
    constexpr std::size_t kCap = 4096;

    frame_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
    alloc_watch_backend_t watch;
    tcp_transport_t listener(std::uint16_t{0}, {.memory = {.rx = &watch}, .max_frame = kCap});
    check(listener.ok(), "listener bound with a 4 KiB max_frame");
    listener.set_receiver(rx);

    raw_client_t client(listener.local_port());
    check(client.fd >= 0, "raw client connected");

    // ----- at the cap: accepted, delivered whole, nothing counted. -----
    const auto at_cap = test_frame(kCap, 0x11);
    client.write(record(at_cap));
    check(sink.wait_for_count(1, 4000ms), "a frame of EXACTLY max_frame is delivered");
    check(sink.count() == 1 && sink.at(0) == at_cap, "and arrives byte-identical, whole");
    check(listener.drop_stats().malformed_rx == 0, "an at-cap frame is not malformed");
    check(listener.drop_stats().dropped_rx == 0, "nor shed as backpressure");
    // Where the reserve is free in the frame's size class the block carries the ingress-loan
    // reserve in front of the frame (RFC-0028 §6.9) — a fixed, frame-independent header, never
    // a function of the declared length.
    const std::size_t drawn =
        kCap + (tr::mem::rx_loan_free(kCap, watch.alignment()) ? tr::mem::kRxLoanBytes : 0);
    check(watch.largest() == drawn,
          "the segment drawn for it was the declared length exactly (plus the loan reserve)");

    // ----- one byte over: refused off the PREFIX, before any body-sized allocation. -----
    const std::size_t calls_before = watch.calls();
    std::vector<std::byte> over_prefix;
    tr::detail::append_le(over_prefix, static_cast<std::uint32_t>(kCap + 1));
    client.write(over_prefix);  // the prefix alone — no body ever follows

    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (listener.drop_stats().malformed_rx == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    check(listener.drop_stats().malformed_rx == 1, "ONE byte over the cap is malformed");
    check(sink.count() == 1, "and nothing further was delivered");
    check(watch.calls() == calls_before,
          "the refusal cost ZERO allocations — the cap is checked before backend.alloc (#934)");
    check(watch.largest() == drawn,
          "so no segment of the over-cap declared length was ever asked for");

    // Refuse-AND-CLOSE: a desynced stream cannot be re-framed, so the peer sees EOF.
    timeval tv{4, 0};
    ::setsockopt(client.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::array<std::byte, 1> b;
    check(::recv(client.fd, b.data(), 1, 0) == 0, "the connection was closed (EOF at the peer)");
}

/**
 * @brief A heap-delegating backend that RECORDS every segment it hands out (segment identity) and
 *        can FAIL its first `fail_first` allocations (backpressure).
 */
class recording_backend_t final : public tr::mem::mem_backend_t {
   public:
    explicit recording_backend_t(int fail_first = 0)
        : mem_backend_t("rec_heap"), fail_remaining_(fail_first) {}

    tr::view::segment_t* alloc(std::size_t size,
                               tr::mem::alloc_hint_t hint = tr::mem::alloc_hint_t::NONE) override {
        if (fail_remaining_.fetch_sub(1, std::memory_order_relaxed) > 0) return nullptr;
        tr::view::segment_t* const seg = tr::mem::heap_backend().alloc(size, hint);
        if (seg != nullptr) {
            const std::lock_guard lock(m_);
            segments_.push_back(seg);
        }
        return seg;
    }
    void destroy(tr::view::segment_t* seg) noexcept override {
        tr::mem::heap_backend().destroy(seg);
    }

    [[nodiscard]] std::vector<tr::view::segment_t*> segments() const {
        const std::lock_guard lock(m_);
        return segments_;
    }

   private:
    std::atomic<int> fail_remaining_;
    mutable std::mutex m_;
    std::vector<tr::view::segment_t*> segments_;
};

/**
 * @brief ADR-0042 — the owning delivery path: an installed view receiver gets each frame as a view
 *        over a fresh refcounted segment from the injected backend, allocated at exactly the frame
 *        length (the stream reader knows `len` before it reads).
 */
void test_view_delivery_segment_identity() {
    std::printf("TCP transport — owning view delivery (ADR-0042 receiver seam):\n");
    recording_backend_t rec;
    std::promise<tr::view::view_t> got;
    auto fut = got.get_future();
    // The receiver must release its OWN references BEFORE it unblocks the waiter (#845):
    // set_value wakes the main thread immediately, so a rope still holding the link is a
    // live second reference the use_count() assertion below can observe. Steal the link,
    // clear the rope, and only then signal — leaving exactly the receiver's reference.
    auto rope_rx = [&](tr::view::rope_t f) {
        if (f.link_count() != 1) return;  // single-link: the trivial rope
        tr::view::view_t v = f.only();    // +1: the rope and v now share the segment
        f = tr::view::rope_t{};           // -1: the rope's link is gone before the wake
        got.set_value(std::move(v));      // hand the sole reference to the waiter
    };
    tcp_transport_t listener(std::uint16_t{0}, {.memory = {.rx = &rec}});
    check(listener.delivers_ropes(), "tcp_transport_t::delivers_ropes() is true");
    tcp_transport_t dialer("127.0.0.1", listener.local_port());
    dialer.start_receiving();
    (void)tr::testing::wait_until_up(dialer);  // a send before the connect is a drop

    listener.set_rope_receiver(rope_rx);

    const auto frame = test_frame(48, 0x21);
    dialer.send(frame);

    const bool arrived = fut.wait_for(2s) == std::future_status::ready;
    check(arrived, "owning frame received on the peer");
    if (arrived) {
        const tr::view::view_t v = fut.get();
        check(static_cast<bool>(v.owner), "frame view OWNS a refcounted segment");
        const auto bytes = v.bytes();
        check(bytes.size() == frame.size() &&
                  std::memcmp(bytes.data(), frame.data(), frame.size()) == 0,
              "owning frame bytes are identical");
        const auto segs = rec.segments();
        check(!segs.empty() && v.owner.get() == segs.front(),
              "the frame segment IS the backend's segment (read straight off the socket)");
        check(v.owner && v.owner->bytes.size() == frame.size(),
              "the segment was allocated at exactly the frame length");
        check(v.owner.use_count() == 1, "the receiver holds the ONLY reference (no library copy)");
    }
    check(listener.drop_stats().dropped_rx == 0, "no backpressure drops on the heap backend");
}

/**
 * @brief ADR-0042 §2 backpressure on a stream: an exhausted backend drops the frame but DRAINS it
 *        off the stream, so framing sync survives and later frames deliver.
 */
void test_backpressure_drain() {
    std::printf("TCP transport — backend exhaustion drains the frame, sync survives:\n");
    recording_backend_t rec(2);  // the first two allocations fail
    frame_sink_t sink;
    auto rope_rx = [&](tr::view::rope_t f) { sink.push(f.links()[0].bytes()); };
    tcp_transport_t listener(std::uint16_t{0}, {.memory = {.rx = &rec}});
    listener.set_rope_receiver(rope_rx);
    tcp_transport_t dialer("127.0.0.1", listener.local_port());
    dialer.start_receiving();
    (void)tr::testing::wait_until_up(dialer);  // a send before the connect is a drop

    const auto f1 = test_frame(8192, 0x01);  // bigger than the drain scratch (4 KiB)
    const auto f2 = test_frame(16, 0x50);
    const auto f3 = test_frame(24, 0xA0);
    dialer.send(f1);
    dialer.send(f2);
    dialer.send(f3);

    check(sink.wait_for_count(1, 3000ms), "the third frame still delivers after two drops");
    check(listener.drop_stats().dropped_rx == 2,
          "both exhausted frames counted as backpressure drops");
    check(sink.count() == 1 && sink.at(0) == f3,
          "framing sync survived the drained frames (byte-identical delivery)");
    check(listener.drop_stats().malformed_rx == 0,
          "no malformed prefixes — the stream never desynced");
}

/**
 * @brief A frame above the receive source's capacity is a resource refusal: nothing is drawn
 *        for it, its body is read past and counted in `dropped_rx`, the link stays up and the
 *        next frame within the capacity is delivered. The peer is not told.
 *
 * The backend's capacity is 1 KiB. On every build the frame above it is shed the same way. On a
 * heap-rooted build the refusal is `view::alloc_rx`'s, made before any draw, so the backend is
 * never even asked (`largest()`); elsewhere the backend refuses it by value. On a heap-rooted
 * build the default rx backend reports `config_t::kRxMaxSegment` the same way.
 */
void test_frame_above_receive_capacity_is_shed() {
    std::printf("TCP transport — a frame above the receive source's capacity is shed whole:\n");
    constexpr std::size_t kCap = 1024;
    frame_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
    alloc_watch_backend_t watch(kCap);
    tcp_transport_t listener(std::uint16_t{0}, {.memory = {.rx = &watch}});
    check(listener.ok(), "listener bound over a 1 KiB receive source");
    listener.set_receiver(rx);
    tcp_transport_t dialer("127.0.0.1", listener.local_port());
    dialer.start_receiving();
    (void)tr::testing::wait_until_up(dialer);  // a send before the connect is a drop

    const auto over = test_frame(kCap + 1, 0x11);
    const auto next = test_frame(kCap, 0x22);
    dialer.send(over);
    dialer.send(next);

    check(sink.wait_for_count(1, 3000ms), "the next frame within the capacity is delivered");
    check(listener.drop_stats().dropped_rx == 1, "the frame above it is counted in dropped_rx");
    check(listener.drop_stats().malformed_rx == 0, "never as malformed: the stream kept framing");
    check(sink.count() == 1 && sink.at(0) == next, "byte-identical delivery after the shed frame");
    if constexpr (tr::mem::kHeapRoot)
        check(watch.largest() <= kCap, "nothing was drawn for the frame above the capacity");
    check(listener.link_up() && dialer.link_up(), "the link stayed up");
    if constexpr (tr::mem::kHeapRoot) {
        check(tr::mem::heap_backend().max_segment_size() == tr::mem::kRxMaxSegment &&
                  tr::mem::net_backend().max_segment_size() == tr::mem::kRxMaxSegment,
              "the heap root's default rx backend reports kRxMaxSegment");
    } else {
        check(tr::mem::heap_backend().max_segment_size() == ~std::size_t{0},
              "elsewhere the heap backend keeps the unbounded default");
    }
}

/**
 * @brief Under lwIP's socket rule a dial link receives every frame its peer sends: its
 *        ingress, with no read-ahead, offers `recvmsg` no empty entry.
 */
void test_dial_link_receives_on_lwip() {
    std::printf("TCP transport — a dial link receives under the lwIP socket rule:\n");
    frame_sink_t at_dialer;
    auto dialer_rx = [&](std::span<const std::byte> f) { at_dialer.push(f); };
    tcp_transport_t listener(std::uint16_t{0});
    lwip_refused.store(0);
    lwip_rule.store(true);
    tcp_transport_t dialer("127.0.0.1", listener.local_port());
    dialer.set_receiver(dialer_rx);
    dialer.start_receiving();
    for (int i = 0; i < 200 && !listener.link_up(); ++i) std::this_thread::sleep_for(10ms);
    const auto f1 = test_frame(5, 0x10);
    const auto f2 = test_frame(300, 0x20);
    const auto f3 = test_frame(2000, 0x30);
    for (const auto& f : {f1, f2, f3}) listener.send(f);
    check(at_dialer.wait_for_count(3, 3000ms), "all three frames reached the dial link");
    check(at_dialer.count() == 3 && at_dialer.at(0) == f1 && at_dialer.at(1) == f2 &&
              at_dialer.at(2) == f3,
          "byte-identical, in order");
    check(lwip_refused.load() == 0 && dialer.link_up(), "no read refused, the link is up");
    lwip_rule.store(false);
}

/**
 * @brief Under lwIP's socket rule a server session sheds a body its receive source refused,
 *        longer than the read-ahead, and keeps the connection: the reads past the refused body
 *        offer `recvmsg` no empty entry.
 */
void test_server_sheds_refused_body_on_lwip() {
    std::printf("TCP transport — a server sheds a refused body under the lwIP socket rule:\n");
    constexpr std::size_t kCap = 1024;
    frame_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
    alloc_watch_backend_t watch(kCap);
    tr::net::tcp_server_transport_t server(0, {.memory = {.rx = &watch}});
    check(server.ok(), "server bound over a 1 KiB receive source");
    server.set_receiver(rx);
    lwip_refused.store(0);
    lwip_rule.store(true);
    raw_client_t client(server.local_port());
    const auto over = test_frame(4096, 0x11);  // longer than the 1152-byte read-ahead
    const auto next = test_frame(16, 0x22);
    client.write(record(over));
    client.write(record(next));
    check(sink.wait_for_count(1, 3000ms), "the next frame is delivered");
    check(sink.count() == 1 && sink.at(0) == next, "byte-identical after the shed frame");
    check(server.drop_stats().dropped_rx == 1, "the refused body is counted in dropped_rx");
    check(lwip_refused.load() == 0 && server.link_up(), "no read refused, the session stays");
    lwip_rule.store(false);
}

/**
 * @brief A TCP server session is open from accept: the WebSocket auth window does not apply
 *        to it, and a silent one that owes nothing outlives any number of checks.
 */
void test_server_session_not_pending() {
    std::printf("TCP transport — a silent server session is not judged by the auth window:\n");
    tr::net::tcp_server_transport_t server(0);
    raw_client_t client(server.local_port());
    for (int i = 0; i < 200 && !server.link_up(); ++i) std::this_thread::sleep_for(10ms);
    check(server.link_up(), "the session is open at accept");
    constexpr std::uint64_t kWindow = tr::net::kWsAuthWindow;
    for (std::uint64_t now = 100'000; now < 100'000 + 4 * kWindow; now += kWindow / 2)
        (void)server.sweep(now, now - 60'000);
    check(server.link_up() && server.frozen_closed() == 0, "four auth windows later it is open");
}

void test_scatter_gather() {
    std::printf("TCP transport — scatter-gather send (rope -> one record, no flatten):\n");
    frame_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
    tcp_transport_t listener(std::uint16_t{0});
    listener.set_receiver(rx);
    tcp_transport_t dialer("127.0.0.1", listener.local_port());
    dialer.start_receiving();
    (void)tr::testing::wait_until_up(dialer);  // a send before the connect is a drop

    // A 3-segment rope (the "rope we put into tx"), one writev with the prefix in
    // front — arriving as ONE length-prefixed frame.
    const std::array<std::byte, 2> s0{std::byte{0x01}, std::byte{0x02}};
    const std::array<std::byte, 3> s1{std::byte{0x03}, std::byte{0x04}, std::byte{0x05}};
    const std::array<std::byte, 1> s2{std::byte{0x06}};
    const std::array<std::span<const std::byte>, 3> iov{std::span<const std::byte>(s0),
                                                        std::span<const std::byte>(s1),
                                                        std::span<const std::byte>(s2)};
    dialer.send(std::span<const std::span<const std::byte>>(iov));

    const std::array<std::byte, 6> expect{std::byte{0x01}, std::byte{0x02}, std::byte{0x03},
                                          std::byte{0x04}, std::byte{0x05}, std::byte{0x06}};
    check(sink.wait_for_count(1, 2000ms), "scatter-gather frame received");
    check(sink.count() == 1 && sink.at(0).size() == 6 &&
              std::memcmp(sink.at(0).data(), expect.data(), 6) == 0,
          "gathered segments arrive concatenated as one frame");
}

/**
 * @brief Build FWD{ op=WRITE, dst=<segs...>, src=<empty PATH>, payload=<VALUE> } — a remote write
 *        routed by explicit source route (RFC-0004 §D, ADR-0040).
 */
std::vector<std::byte> fwd_write(std::initializer_list<std::string_view> dst,
                                 std::span<const std::byte> payload_value_tlv) {
    return tr::testing::b_fwd(tr::graph::fwd_op_t::WRITE, tr::testing::b_path(dst),
                              tr::testing::b_path(std::initializer_list<std::string_view>{}), {},
                              payload_value_tlv);
}

/** @brief FWD{ op=READ, dst, src } — a remote read whose REPLY source-routes back. */
std::vector<std::byte> fwd_read(std::initializer_list<std::string_view> dst,
                                std::initializer_list<std::string_view> src) {
    return tr::testing::b_fwd(tr::graph::fwd_op_t::READ, tr::testing::b_path(dst),
                              tr::testing::b_path(src));
}

void test_two_nodes_over_tcp() {
    std::printf("Two nodes over TCP — FWD delivery through fwd_router_t (ADR-0040):\n");
    // Declaration order matters: the transports are declared AFTER the routers so
    // they destruct FIRST — ~tcp_transport_t joins its recv thread, so no inbound
    // frame can reach a router's child_registry_t after the router is gone.
    graph_t node_a, node_b;
    tr::net::fwd_router_t router_a(node_a);
    tr::net::fwd_router_t router_b(node_b);
    tcp_transport_t tb(std::uint16_t{0});  // B listens
    tcp_transport_t ta("127.0.0.1", tb.local_port());
    ta.start_receiving();
    (void)tr::testing::wait_until_up(ta);  // a send before the connect is a drop

    // B holds the target vertex and a subscriber; A knows the link to B as "b".
    (void)node_b.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)router_a.attach_link("b", ta);  // A routes a `dst` starting with "b" out over TCP to B
    (void)router_b.attach_link("a", tb);  // B's name for the inbound link (src accumulation)

    std::promise<std::vector<std::byte>> got;
    auto fut = got.get_future();
    auto on_temp = [&got](const tr::graph::value_t& v) {
        const auto b = v.only().bytes();
        got.set_value(std::vector<std::byte>(b.begin(), b.end()));
    };
    (void)node_b.subscribe(path_t("/sensor/temp"), on_temp);

    // A client FWD{WRITE dst=/b/sensor/temp} handed to A's router: A strips "b" and
    // forwards /sensor/temp over real TCP to B, whose terminus writes it locally.
    std::vector<std::byte> payload;
    const std::array<std::byte, 2> pv{std::byte{0x2A}, std::byte{0x2B}};
    tr::wire::emit_tlv(payload, type_t::VALUE, opt_t{}, pv);
    const auto frame = fwd_write({"b", "sensor", "temp"}, payload);
    router_a.on_frame("client", frame);

    const bool arrived = fut.wait_for(3s) == std::future_status::ready;
    check(arrived, "node B receives the FWD-delivered value over real TCP");
    if (arrived) {
        const auto r = fut.get();
        check(r.size() == payload.size() && std::memcmp(r.data(), payload.data(), r.size()) == 0,
              "delivered TLV bytes match across the wire (explicit source route)");
    }
}

view_t owned(std::span<const std::byte> bytes) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(bytes.size());
    if (!bytes.empty()) std::memcpy(seg->bytes.data(), bytes.data(), bytes.size());
    return view_t::over(std::move(seg));
}

/** @brief `kind = "tcp"` bound into the library's own SPEC builder (#902). */
view_t tcp_conn_spec(std::string_view name, std::uint16_t port, std::string_view addr = {}) {
    return tr::net::conn_spec(name, port, "tcp", addr);
}

void test_config_constructed_tcp() {
    std::printf("Config-constructed sockets: two nodes over TCP from creator-endpoint SPECs:\n");
    // No provide_link anywhere — both nodes' transports are CONSTRUCTED from the SPEC
    // config (`kind=tcp`) and OWNED by their connection vertices. Declaration order
    // matters: each transport_vertex_t (owning the sockets, hence the recv threads)
    // is declared AFTER the router it feeds, so it destructs FIRST.
    graph_t node_a;
    graph_t node_b;
    tr::net::fwd_router_t router_a(node_a);
    tr::net::fwd_router_t router_b(node_b);

    // A's reply sink, declared BEFORE the sockets exist and therefore destroyed AFTER
    // them (#1489). A's recv thread lives inside `net_a`; it is the thread that fulfils
    // this promise, and only `~transport_vertex_t` joins it. Declared the other way
    // round — the ordinary "just above first use" spelling — the promise's shared state
    // would be freed while a recv thread could still be mid-`set_value`, which is the
    // stack-lifetime shape #1484 hit under TSan.
    std::promise<std::vector<std::byte>> got;
    auto fut = got.get_future();

    tr::net::transport_vertex_t net_a(node_a, router_a);
    tr::net::transport_vertex_t net_b(node_b, router_b);
    // ADR-0073 §4 (declared-only): the application mints the module names — the library
    // registers none. This test-app adopts the built-ins' suggested names.
    (void)net_a.register_module(std::string(tr::net::kTcpClientSuggestedModule), "tcp",
                                tr::net::conn_role_t::DIAL);
    (void)net_b.register_module(std::string(tr::net::kTcpServerSuggestedModule), "tcp",
                                tr::net::conn_role_t::LISTEN);

    // The sink is bound BEFORE the sockets carry frames (configure before frames flow).
    router_a.on_reply(
        [](void* ctx, const tr::view::rope_t& reply) {
            try {
                const tr::view::view_t mat = reply.materialize();
                const auto b = mat.bytes();
                static_cast<std::promise<std::vector<std::byte>>*>(ctx)->set_value(
                    std::vector<std::byte>(b.begin(), b.end()));
            } catch (...) {
            }
        },
        &got);

    // Pick a fresh OS-assigned free localhost port for B's listener. A hardcoded port
    // races leftover sockets across parallel/repeated runs and flakes (#440); a
    // config-constructed listener requires an EXPLICIT port (the factory refuses
    // port 0), so reserve a real free port via a throwaway ephemeral listener and
    // release it (a listener that never accepts closes straight to CLOSED — no
    // TIME_WAIT — so the port is immediately re-bindable below).
    std::uint16_t port;
    {
        tcp_transport_t port_probe{std::uint16_t{0}};
        port = port_probe.local_port();
    }
    check(port != 0, "reserved a free localhost port for the listener");

    // B: a stored value at /temp and a tcp LISTENER on that free port.
    (void)node_b.register_vertex(path_t("/temp"), role_t::STORED_VALUE);
    std::vector<std::byte> tv;
    const std::byte tb{0x2A};
    tr::wire::emit_tlv(tv, type_t::VALUE, opt_t{}, std::span<const std::byte>(&tb, 1));
    (void)node_b.write(path_t("/temp"), owned(tv));
    const auto wb = node_b.write(path_t("/net/tcp-server/conn"), tcp_conn_spec("a", port));
    check(wb.has_value(), "B: SPEC{kind=tcp, port} on the LISTEN module constructs the socket");
    check(router_b.registry().by_name("net/tcp-server/a") != nullptr,
          "B: the socket is wired into the router");

    // A: a tcp CLIENT dialing B's port — a SYNCHRONOUS connect from config.
    const auto wa =
        node_a.write(path_t("/net/tcp-client/conn"), tcp_conn_spec("b", port, "127.0.0.1"));
    check(wa.has_value(),
          "A: SPEC{kind=tcp, addr, port} on the DIAL module constructs the dialing socket");
    const auto s = net_a.settings_of("net/tcp-client/b");
    check(s.has_value() && s->kind == "tcp" && s->addr == "127.0.0.1" && s->port == port,
          "A: the parsed :settings carry kind/addr/port");

    // End-to-end: FWD{READ dst=/b/temp} from A crosses A's config-created stream to
    // B's terminus, and the REPLY source-routes back over the same connection. An
    // engine-managed dial is dormant at creation, and a READ into it only kicks the dial
    // and is dropped (RFC-0014 Amendment 5), so the READ is re-sent until one is answered;
    // the sink keeps the first reply and ignores the rest.
    bool replied = false;
    for (int i = 0; i < 15 && !replied; ++i) {
        router_a.on_frame("self", fwd_read({"net", "tcp-client", "b", "temp"}, {"reply-ep"}));
        replied = fut.wait_for(200ms) == std::future_status::ready;
    }
    check(replied, "the READ reached B and the REPLY returned over the accepted peer");
    if (replied) {
        const std::vector<std::byte> reply_bytes = fut.get();  // owns; decode borrows
        const auto dec = tr::wire::decode(reply_bytes);
        bool has_value = false;
        if (dec && dec->type == type_t::FWD)
            for (const auto& c : dec->children)
                if (c.type == type_t::VALUE && c.payload.size() == 1 &&
                    c.payload[0] == std::byte{0x2A})
                    has_value = true;
        check(has_value, "the REPLY carries B's stored /temp value");
    }
}

/** @brief The peer-named sink: records the HANDLE each frame carried and the NAME it
 *         resolves back to through the seam's own `peer_name` (#1294). */
struct peer_sink_t {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::pair<std::string, std::vector<std::byte>>> frames;
    /** @brief The link the handle is resolved against; set before frames flow. */
    tr::net::bus_link_t* bus = nullptr;

    /** @brief The peer-named receiver callable (bound by address). */
    void operator()(tr::net::peer_handle_t peer, std::span<const std::byte> f) {
        std::array<char, tr::net::kPeerNameChars> scratch{};
        const std::string_view name =
            bus != nullptr ? bus->peer_name(peer, scratch) : std::string_view{};
        {
            const std::lock_guard lock(m);
            frames.emplace_back(std::string(name), std::vector<std::byte>(f.begin(), f.end()));
        }
        cv.notify_all();
    }
    /** @brief True once at least @p n frames arrived before @p timeout. */
    bool wait_count(std::size_t n, std::chrono::milliseconds timeout) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [&] { return frames.size() >= n; });
    }
};

/**
 * @brief The multi-peer server: two concurrent dialers, peer-named inbound
 *        delivery through the bus_link_t facet, broadcast send, a DIRECTED
 *        peer_link send (span AND gathered iov) reaching exactly one peer, and
 *        live peer enumeration tracking a departure — the ws_server_transport_t
 *        #362 contract over raw length-prefix framing.
 */
void test_server_multi_peer_bus() {
    std::printf("TCP transport — multi-peer server (bus facet):\n");

    // Sinks BEFORE the transports (the file's destruction-order idiom).
    peer_sink_t srv_sink;
    frame_sink_t at_a, at_b;
    auto a_rx = [&](std::span<const std::byte> f) { at_a.push(f); };
    auto b_rx = [&](std::span<const std::byte> f) { at_b.push(f); };

    tr::net::tcp_server_transport_t server(0, {.peer_named = true});
    check(server.ok(), "listen socket bound");
    const std::uint16_t port = server.local_port();
    check(server.bus() != nullptr, "peer_named server exposes the bus_link_t facet (ADR-0044)");
    srv_sink.bus = server.bus();
    server.bus()->set_peer_receiver(srv_sink);

    tcp_transport_t a("127.0.0.1", port);
    a.set_receiver(a_rx);
    a.start_receiving();
    (void)tr::testing::wait_until_up(a);  // a send before the connect is a drop
    std::optional<tcp_transport_t> b;
    b.emplace("127.0.0.1", port);
    b->set_receiver(b_rx);
    b->start_receiving();
    (void)tr::testing::wait_until_up(*b);
    check(a.ok() && b->ok(), "TWO dialers connected concurrently (listen(fd,1) era over)");

    // --- inbound: each dialer's frame arrives tagged with a DISTINCT peer name ---
    const auto pa = test_frame(2, 0xA1);
    const auto pb = test_frame(2, 0xB1);
    a.send(pa);
    b->send(pb);
    check(srv_sink.wait_count(2, 2s), "server got both dialers' frames");
    std::string name_a;
    {
        const std::lock_guard lock(srv_sink.m);
        check(srv_sink.frames[0].first != srv_sink.frames[1].first,
              "the two deliveries carry two distinct peer names");
        for (const auto& [peer, bytes] : srv_sink.frames)
            if (bytes == pa) name_a = peer;
    }
    check(!name_a.empty(), "dialer a's frame is identifiable by its peer tag");

    // --- enumeration: both peers audible ---
    std::size_t n_peers = 0;
    server.bus()->enumerate_peers([&](std::string_view) { ++n_peers; });
    check(n_peers == 2, "enumerate_peers lists both open peers");

    // --- broadcast: the flat send() reaches every open peer ---
    const auto bc = test_frame(3, 0xCC);
    server.send(bc);
    check(at_a.wait_for_count(1, 2s) && at_b.wait_for_count(1, 2s),
          "flat server.send() broadcast to both dialers");

    // --- directed: peer_link(name)->send() reaches exactly that peer ---
    tr::net::transport_t* const link_a = server.bus()->peer_link(name_a);
    check(link_a != nullptr, "peer_link resolves dialer a's name");
    const auto da = test_frame(2, 0xDA);
    if (link_a != nullptr) link_a->send(da);
    check(at_a.wait_for_count(2, 2s), "directed send reached dialer a");
    check(!at_b.wait_for_count(2, 300ms), "directed send did NOT reach dialer b");

    // --- directed gathered: prefix + spans as ONE record, reassembled whole ---
    const auto g1 = test_frame(3, 0x30);
    const auto g2 = test_frame(4, 0x40);
    const std::array<std::span<const std::byte>, 2> gathered{std::span(g1), std::span(g2)};
    if (link_a != nullptr) link_a->send(gathered);
    check(at_a.wait_for_count(3, 2s), "gathered directed send reached dialer a");
    {
        std::vector<std::byte> want(g1.begin(), g1.end());
        want.insert(want.end(), g2.begin(), g2.end());
        check(at_a.at(2) == want, "gathered spans arrived concatenated as one frame");
    }

    // --- departure: closing b frees its slot; enumeration tracks it ---
    b.reset();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    std::size_t live = 2;
    while (std::chrono::steady_clock::now() < deadline) {
        live = 0;
        server.bus()->enumerate_peers([&](std::string_view) { ++live; });
        if (live == 1) break;
        std::this_thread::sleep_for(20ms);
    }
    check(live == 1, "departed peer left enumeration (slot recycled)");
    check(server.bus()->peer_link(name_a) != nullptr, "surviving peer still resolves");

    // --- #426 / ADR-0073 §2: peer names are the routable `p<slot>~<gen>` fallback ---
    // Same contract as the ws twin: every name a legal segment (fails before the
    // rename — `<ip>:<port>` carries two reserved characters), the delivery tag is
    // the session spelling, and a recycled slot gets a fresh name.
    {
        bool all_legal = true;
        server.bus()->enumerate_peers([&](std::string_view p) {
            if (!tr::graph::valid_segment(p)) all_legal = false;
        });
        check(all_legal, "every enumerated peer name is a legal path segment (#426)");
        check(tr::testing::is_session_name(name_a) &&
                  (name_a.starts_with("p0~") || name_a.starts_with("p1~")),
              "the DELIVERY TAG is the p<slot>~<gen> name (the return route is addressable)");
    }
    std::optional<tcp_transport_t> c;
    c.emplace("127.0.0.1", port);
    c->start_receiving();
    (void)tr::testing::wait_until_up(*c);  // a send before the connect is a drop
    frame_sink_t at_c;
    auto c_rx = [&](std::span<const std::byte> f) { at_c.push(f); };
    c->set_receiver(c_rx);
    check(c->ok(), "third dialer connected after the departure");
    const auto pc = test_frame(2, 0xC1);
    c->send(pc);
    check(srv_sink.wait_count(3, 2s), "server got the third dialer's frame");
    {
        const std::lock_guard lock(srv_sink.m);
        const auto& [peer, bytes] = srv_sink.frames.back();
        const bool p_form = tr::testing::is_session_name(peer);
        check(bytes == pc && p_form, "the new session delivers under a p<slot>~<gen> name");
        check(peer != name_a, "…and it is not the surviving peer's name (directedness held)");
    }
}

/**
 * @brief #3207: a socket refused at accept because every slot is held is counted in
 *        `peers_refused`: N + 2 silent connections to a server with `max_peers = N` move it
 *        by 2, and the N admitted sessions stay open.
 */
void test_server_cap_refusal_is_counted() {
    std::printf("TCP transport — a refusal at the max_peers cap is counted:\n");
    constexpr std::size_t kN = 3;
    tr::net::tcp_server_transport_t server(0, {.max_peers = kN});
    check(server.ok() && server.peers_refused() == 0, "  capped server bound, nothing refused");
    std::vector<std::unique_ptr<raw_client_t>> held;
    for (std::size_t i = 0; i < kN + 2; ++i)
        held.push_back(std::make_unique<raw_client_t>(server.local_port()));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (server.peers_refused() < 2 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(10ms);
    check(server.peers_refused() == 2, "  the two past the cap are counted in peers_refused");
    std::size_t open = 0;
    server.enumerate_peers([&](std::string_view) { ++open; });
    check(open == kN, "  the admitted sessions are untouched");
}

/** @brief A state store that, once armed, serves one draw and refuses every one after it.
 *         Drawn from on the endpoint's thread and read on the test's, so its tallies are
 *         atomics. */
class serve_one_source_t final : public tr::mem::block_source_t {
   public:
    serve_one_source_t() noexcept : block_source_t("test_serve_one") {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (armed.load() && served.load() == 1) {
            refused.fetch_add(1);
            return nullptr;
        }
        served.fetch_add(armed.load() ? 1 : 0);
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        released.fetch_add(armed.load() ? 1 : 0);
        tr::mem::heap_source().release(p, bytes, align);
    }
    std::atomic<bool> armed{false};
    std::atomic<int> served{0};
    std::atomic<int> refused{0};
    std::atomic<int> released{0};
};

/**
 * @brief #3207: a newcomer whose session the slot table cannot hold (its growth refused) is
 *        refused as the cap refuses one: closed, its session unmade, counted in
 *        `peers_refused`.
 */
void test_server_table_refusal_is_counted() {
    std::printf("TCP transport — a slot-table growth refusal is counted:\n");
    serve_one_source_t state;
    tr::net::tcp_server_transport_t server(0, {.memory = {.state = &state}, .max_peers = 8});
    check(server.ok(), "  server bound on the test state store");
    state.armed.store(true);  // the newcomer's session is served, the table's growth refused
    const raw_client_t client(server.local_port());
    // Until the refusal has run whole: the session unmade, then the count.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((state.released.load() < 1 || server.peers_refused() < 1) &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    check(state.served.load() == 1 && state.refused.load() == 1,
          "  the session drawn, the growth refused");
    check(server.peers_refused() == 1, "  counted in peers_refused");
    check(state.released.load() == 1, "  and the session unmade");
    std::size_t open = 0;
    server.enumerate_peers([&](std::string_view) { ++open; });
    check(open == 0, "  nothing half-built in the table");
}

/**
 * @brief The max_peers deployment cap (RFC-0006 injected bound) + the FLAT
 *        (non-peer-named) surface: a peer beyond the cap is refused cleanly
 *        (its connection closes — no handshake exists to fail), a departure
 *        frees the slot, and flat-mode inbound reaches the plain transport_t
 *        receiver untagged.
 */
void test_server_max_peers_cap() {
    std::printf("TCP transport — server max_peers admission cap (flat mode):\n");

    frame_sink_t srv_rx_sink;
    auto srv_rx = [&](std::span<const std::byte> f) { srv_rx_sink.push(f); };
    tr::net::tcp_server_transport_t server(0, {.max_peers = 1});
    check(server.ok(), "capped server bound");
    check(server.bus() == nullptr, "flat server exposes no bus facet");
    server.set_receiver(srv_rx);
    const std::uint16_t port = server.local_port();

    std::optional<tcp_transport_t> a;
    a.emplace("127.0.0.1", port);
    check(a->ok(), "first dialer admitted");
    a->start_receiving();
    (void)tr::testing::wait_until_up(*a);  // a send before the connect is a drop

    // TCP has no handshake: the refused dialer's connect() lands in the OS
    // accept queue, then the server closes it at admission. Its recv loop sees
    // the EOF and tears down — link_up() flips false within a poll bound, while
    // ok() (the came-up predicate, #1059) keeps answering that the connect DID
    // succeed.
    std::optional<tcp_transport_t> refused;
    refused.emplace("127.0.0.1", port);
    refused->start_receiving();
    const auto rdead = std::chrono::steady_clock::now() + 2s;
    while (refused->link_up() && std::chrono::steady_clock::now() < rdead)
        std::this_thread::sleep_for(20ms);
    check(!refused->link_up(), "second dialer refused cleanly at the cap (connection closed)");
    check(refused->ok(), "its ok() still reports the connect came up — liveness is link_up()");
    refused.reset();

    // Flat-mode inbound: the admitted dialer's frame reaches the plain receiver.
    const auto f = test_frame(4, 0x77);
    a->send(f);
    check(srv_rx_sink.wait_for_count(1, 2s), "flat inbound reached the transport_t receiver");
    check(srv_rx_sink.at(0) == f, "payload intact through the slot framer");

    a.reset();  // departure frees the slot...
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    bool readmitted = false;
    while (!readmitted && std::chrono::steady_clock::now() < deadline) {
        tcp_transport_t c("127.0.0.1", port);
        c.start_receiving();
        (void)tr::testing::wait_until_up(c);  // a send before the connect is a drop
        if (c.ok()) {
            // Prove real admission (not just a queued connect): a frame flows.
            const auto probe = test_frame(2, 0x55);
            c.send(probe);
            readmitted = srv_rx_sink.wait_for_count(2, 500ms);
        }
        if (!readmitted) std::this_thread::sleep_for(50ms);
    }
    check(readmitted, "...and the next dialer is admitted into the recycled slot");
}

/**
 * @brief #889 — a FLAT multi-peer server reports the link down only when its LAST
 *        session departs, never on a mid-life close.
 *
 * A flat server (`peer_named=false`, the default) admits N concurrent peers and has ONE
 * routing identity for all of them — the registered child NAME. Its departure seam is
 * therefore `transport_t::notify_down` (whole link), which `fwd_router_t::link_down`
 * answers by evicting every subscriber edge under that name. Fire it on one peer's hangup
 * and the surviving peers' routing state is evicted underneath them, which is what this
 * guards: the notifier must stay silent while any session is still open, and fire exactly
 * once when the last one goes.
 *
 * The rule lives in `slot_server_t::teardown_slot` (`posix_endpoint.cpp`), shared verbatim
 * with `ws_server_transport_t` since #871 — one home, so it is guarded once, here.
 *
 * Both `downs` reads are taken behind an INBOUND-FRAME BARRIER, never on a slot-recycle
 * transition and never after a sleep. `teardown_slot` clears the slot name in its first
 * critical section and fires the departure seam last, so every state the test can poll for
 * becomes visible while the seam is still ahead — read `downs` there and the guard is a
 * coin flip. A frame written after that state was observed cannot be delivered by the poll
 * pass that is running the teardown (`run()` snapshots revents once per pass), so its
 * arrival orders the read strictly after the seam. That is what makes the two assertions
 * naming #889 bite every run instead of one in five.
 */
void test_flat_server_down_only_on_last_session() {
    std::printf("TCP transport — flat server: notify_down only on the LAST departure (#889):\n");

    frame_sink_t srv_rx_sink;
    auto srv_rx = [&](std::span<const std::byte> f) { srv_rx_sink.push(f); };
    std::atomic<int> downs{0};

    tr::net::tcp_server_transport_t server(0);
    check(server.ok(), "flat server bound");
    check(server.bus() == nullptr, "flat server exposes no bus facet (peer_named=false)");
    server.set_receiver(srv_rx);
    server.set_link_state_notifier(
        [](void* c, bool up) { static_cast<std::atomic<int>*>(c)->fetch_add(up ? 0 : 1); }, &downs);
    const std::uint16_t port = server.local_port();

    frame_sink_t at_a;
    auto a_rx = [&](std::span<const std::byte> f) { at_a.push(f); };
    std::optional<tcp_transport_t> a;
    a.emplace("127.0.0.1", port);
    a->set_receiver(a_rx);
    a->start_receiving();
    (void)tr::testing::wait_until_up(*a);  // a send before the connect is a drop
    std::optional<tcp_transport_t> b;
    b.emplace("127.0.0.1", port);
    b->start_receiving();
    (void)tr::testing::wait_until_up(*b);  // a send before the connect is a drop
    check(a->ok() && b->ok(), "two concurrent dialers on the flat server");

    // Drive one frame from each so BOTH slots are provably open before the close — an
    // assertion about "the last session" is vacuous if the second never got admitted.
    a->send(test_frame(2, 0xA1));
    b->send(test_frame(2, 0xB1));
    check(srv_rx_sink.wait_for_count(2, 2s), "both dialers' frames reached the flat receiver");

    // --- the mid-life close: one of two peers hangs up ---
    b.reset();
    // Wait on the SLOT recycle, not on a sleep: enumerate_peers visits exactly the open,
    // named slots, so 1 means the teardown (and its departure seam) has already run.
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    std::size_t live = 2;
    while (std::chrono::steady_clock::now() < deadline) {
        live = 0;
        server.enumerate_peers([&](std::string_view) { ++live; });
        if (live == 1) break;
        std::this_thread::sleep_for(20ms);
    }
    check(live == 1, "the departed peer's slot was recycled (its teardown ran)");

    // …and the survivor still routes: the broadcast reaches it after the departure.
    const auto bc = test_frame(3, 0xCC);
    server.send(bc);
    check(at_a.wait_for_count(1, 2s), "the surviving peer still receives after the close");
    check(at_a.at(0) == bc, "the survivor's frame is intact");
    a->send(test_frame(2, 0xA2));
    check(srv_rx_sink.wait_for_count(3, 2s), "…and inbound from the survivor still delivers");

    // The `downs` read is taken HERE — one poll-thread step past the teardown — and never on
    // the slot-recycle transition above. `teardown_slot` clears the name in its FIRST
    // critical section and fires the departure seam LAST, so `live == 1` is observable while
    // the seam is still ahead: a read there races the teardown and misses a reintroduced
    // whole-link notify most runs. The survivor's frame closes the race instead of a sleep.
    // It was written after `live == 1` was observed, so the poll pass that carried it cannot
    // be the pass that ran `teardown_slot` — `run()` snapshots revents once per pass, and
    // that pass polled before the frame existed. Its arrival is therefore ordered strictly
    // after the whole teardown, seam included.
    check(downs.load() == 0, "a mid-life close did NOT report the whole link down (#889)");

    // --- the last close: NOW the link is down, exactly once ---
    a.reset();
    const auto ldeadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < ldeadline) {
        live = 0;
        server.enumerate_peers([&](std::string_view) { ++live; });
        if (live == 0) break;
        std::this_thread::sleep_for(20ms);
    }
    check(live == 0, "the last peer's slot was recycled too");

    // The same barrier, built the only way left once every session is gone: a FRESH dialer.
    // Connecting it after `live == 0` puts its accept in a later pass than `teardown_slot`
    // (this pass's listen revents were snapshotted before the connect), and `run()` services
    // peers before it accepts, so its frame lands a pass later still. When that frame
    // arrives, `downs` is final — no sleep is standing in for the ordering, and the window
    // it certifies contains an accept and a delivery, so "nothing further fired" is a
    // statement about a poll loop that demonstrably kept running.
    std::optional<tcp_transport_t> c;
    c.emplace("127.0.0.1", port);
    check(c->ok(), "a fresh dialer connects to the now-idle flat server");
    c->start_receiving();
    (void)tr::testing::wait_until_up(*c);  // a send before the connect is a drop
    c->send(test_frame(2, 0xC1));
    check(srv_rx_sink.wait_for_count(4, 2s),
          "the fresh dialer's frame proves the poll thread ran past the LAST teardown");
    check(downs.load() >= 1, "the LAST session's departure reported the link down");
    check(downs.load() == 1,
          "…exactly once — the mid-life close added nothing, and nothing followed (#889)");
}

/**
 * @brief What a flat server's `inbound_peer()` answered, read on its own poll thread: once
 *        inside each delivery and once from the link-down notifier, which runs outside one.
 */
struct inbound_probe_t {
    const tr::net::transport_t* link = nullptr;  /**< @brief The server under test. */
    std::mutex m;                                /**< @brief Guards the fields below. */
    std::condition_variable cv;                  /**< @brief Signalled on every record. */
    std::vector<tr::net::peer_handle_t> during;  /**< @brief One answer per delivery. */
    std::optional<tr::net::peer_handle_t> after; /**< @brief The answer at link-down. */

    /** @brief The flat receiver: record the answer while the frame is being delivered. */
    void operator()(std::span<const std::byte>) {
        {
            const std::lock_guard lock(m);
            during.push_back(link->inbound_peer());
        }
        cv.notify_all();
    }
    /** @brief The `{fn, ctx}` link-state notifier's down: record the answer outside a
     *         delivery. */
    static void on_down(void* ctx, bool up) {
        if (up) return;
        auto* self = static_cast<inbound_probe_t*>(ctx);
        {
            const std::lock_guard lock(self->m);
            self->after = self->link->inbound_peer();
        }
        self->cv.notify_all();
    }
    /** @brief True once @p n deliveries and the link-down landed before @p timeout. */
    bool wait_done(std::size_t n, std::chrono::milliseconds timeout) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [&] { return during.size() >= n && after.has_value(); });
    }
};

/**
 * @brief #1915 — a flat TCP server names the delivering session only inside a delivery.
 *
 * Both reads run on the server's poll thread: the receiver's inside the delivery, the
 * link-down notifier's after the last session's frames have all been handed up.
 */
void test_flat_server_inbound_peer_only_inside_a_delivery() {
    std::printf(
        "TCP transport — flat server: inbound_peer() outside a delivery is empty (#1915):\n");

    inbound_probe_t probe;
    tr::net::tcp_server_transport_t server(0);
    check(server.ok(), "flat server bound");
    probe.link = &server;
    server.set_receiver(probe);
    server.set_link_state_notifier(&inbound_probe_t::on_down, &probe);

    {
        raw_client_t client(server.local_port());
        check(client.fd >= 0, "raw client connected");
        client.write(record(test_frame(3, 0x10)));
        client.write(record(test_frame(5, 0x20)));
    }  // the client hangs up: its session is the last, so the link reports down

    check(probe.wait_done(2, 2s), "both frames delivered, then the link-down fired");
    const std::lock_guard lock(probe.m);
    check(probe.during.size() == 2 && probe.during[0].valid() && probe.during[1].valid(),
          "inside each delivery the link names the delivering session");
    check(probe.during.size() == 2 && probe.during[0] == probe.during[1],
          "both frames came from the same session");
    check(probe.after.has_value() && !probe.after->valid(),
          "outside a delivery the link reports no inbound session");
}

/**
 * @brief Take the out-of-contract path #889 exists to refuse: reach `set_peer_receiver`
 *        by an explicit upcast to the PUBLIC `bus_link_t` base, past the null `bus()`.
 *
 * A template so the upcast is a DEPENDENT expression and is therefore checked at
 * INSTANTIATION rather than at definition. On a target that closed the bus module out a
 * listener has no such base at all (#1438), and the caller's `if constexpr` then never
 * instantiates this.
 */
template <typename server_t>
void force_peer_sink(server_t& server, peer_sink_t& sink) {
    sink.bus = &static_cast<tr::net::bus_link_t&>(server);
    static_cast<tr::net::bus_link_t&>(server).set_peer_receiver(sink);
}

/**
 * @brief #889 — a FLAT server refuses peer-named wiring: `set_peer_receiver` is rejected
 *        and inbound keeps reaching the flat `transport_t` receiver.
 *
 * `bus()` returning nullptr is the contract "this link has no peer-named tier". But
 * `bus_link_t` is a PUBLIC base, so the setter is reachable by an explicit upcast — and
 * before #889 that silently flipped the server into peer-named delivery the contract said
 * did not exist. The mode authority is the constructed `peer_named` flag alone: the wiring
 * is refused, and delivery keys off the flag rather than off "a peer sink happens to be
 * installed".
 *
 * A TEMPLATE only so the forced upcast sits in a discarded `if constexpr` branch: where the
 * bus module is closed out the base does not exist, so the refusal is the TYPE SYSTEM's —
 * strictly stronger than the runtime gate, and the `static_assert` below is what states it.
 */
template <bool kBus = tr::net::kBusLinks>
void test_flat_server_rejects_peer_receiver() {
    std::printf("TCP transport — flat server refuses peer-named wiring (#889):\n");

    frame_sink_t flat_sink;
    auto flat_rx = [&](std::span<const std::byte> f) { flat_sink.push(f); };
    peer_sink_t peer_sink;

    tr::net::tcp_server_transport_t server(0);
    check(server.ok(), "flat server bound");
    check(server.bus() == nullptr, "flat server exposes no bus facet");
    static_assert(std::is_base_of_v<tr::net::bus_link_t, tr::net::tcp_server_transport_t> == kBus,
                  "the facet is a base of a listener iff this build carries the bus module");
    server.set_receiver(flat_rx);
    // The out-of-contract path itself: the public base, named explicitly. A member-shadowing
    // guard would not catch this call, so the refusal has to live in bus_link_t.
    if constexpr (kBus) force_peer_sink(server, peer_sink);

    tcp_transport_t a("127.0.0.1", server.local_port());
    check(a.ok(), "dialer connected");
    a.start_receiving();
    (void)tr::testing::wait_until_up(a);  // a send before the connect is a drop
    const auto f = test_frame(4, 0x91);
    a.send(f);

    check(flat_sink.wait_for_count(1, 2s), "inbound still reached the FLAT transport_t receiver");
    check(flat_sink.count() == 1 && flat_sink.at(0) == f, "the flat delivery is byte-intact");
    {
        const std::lock_guard lock(peer_sink.m);
        check(peer_sink.frames.empty(), "the forced peer-named sink received NOTHING");
    }
}

/**
 * @brief #889, the other direction — a PEER-NAMED server never downgrades to flat
 *        delivery just because only a flat receiver happens to be installed.
 *
 * This is the half the mode authority owns on its own. Before #889 the tier select read
 * `peer_rx_.has_any()`, so a peer-named link with no peer sink wired handed its frames to
 * the plain `transport_t` receiver — UNTAGGED. On a link that carries many peers under one
 * name that is a misroute waiting to happen: the return route grown from an untagged frame
 * names the LINK, and a bus mount's own name is not a routable next-hop (RFC-0020 /
 * ADR-0073 §3) — its `send()` BROADCASTS, so the reply would go to every peer. The mode
 * says peer-named, so the peer tier is the only tier; an unwired one drops.
 *
 * The negative half is paired with a live control: the same connection, the right tier
 * wired, delivers — so "nothing arrived" cannot be a dead link passing by accident.
 */
void test_peer_named_server_does_not_downgrade_to_flat() {
    std::printf("TCP transport — a peer-named server does not downgrade to flat (#889):\n");

    frame_sink_t flat_sink;
    auto flat_rx = [&](std::span<const std::byte> f) { flat_sink.push(f); };
    peer_sink_t peer_sink;

    tr::net::tcp_server_transport_t server(0, {.peer_named = true});
    check(server.ok(), "peer-named server bound");
    check(server.bus() != nullptr, "peer-named server exposes the bus facet");
    // The WRONG tier for this mode, and the only one wired.
    server.set_receiver(flat_rx);

    tcp_transport_t a("127.0.0.1", server.local_port());
    check(a.ok(), "dialer connected");
    a.start_receiving();
    (void)tr::testing::wait_until_up(a);  // a send before the connect is a drop
    a.send(test_frame(4, 0x31));
    check(!flat_sink.wait_for_count(1, 500ms),
          "the peer-named link did NOT deliver to the flat transport_t receiver");

    // The control: same connection, the RIGHT tier wired — so the silence above was the
    // tier decision, not a dead link.
    peer_sink.bus = server.bus();
    server.bus()->set_peer_receiver(peer_sink);
    const auto f2 = test_frame(4, 0x32);
    a.send(f2);
    check(peer_sink.wait_count(1, 2s), "…and the peer-named tier delivers once it is wired");
    {
        const std::lock_guard lock(peer_sink.m);
        check(peer_sink.frames.size() == 1 && peer_sink.frames[0].second == f2 &&
                  peer_sink.frames[0].first.starts_with("p0~") &&
                  tr::testing::is_session_name(peer_sink.frames[0].first),
              "the delivered frame is intact and tagged with the p<slot>~<gen> peer name");
    }
    check(flat_sink.count() == 0, "the flat receiver never received anything on this link");
}

/**
 * @brief A broadcast that lands INSIDE the accept publish neither waits on the accept nor
 *        touches the half-published slot — `open ⇒ fd valid`, proven by holding that instant
 *        open rather than by racing for it.
 *
 * `slot_server_t::accept_peer` publishes the fd FIRST, then opens the session's egress, then
 * `open` (#891, #2144). Open the session first — what this server did before #891 — and a
 * broadcast can read `open == true` next to `fd == -1` and hand the record to fd -1. In
 * production that window is two instructions wide, so a racing test cannot pin it.
 *
 * So this test does not race: `detail::tcp_peer_publishing_hook_t::hook` PARKS the poll thread at
 * the mid-publish instant and the whole broadcast happens inside that parked window. The slot is
 * not open yet, so the broadcast skips it and returns at once — before #2144 it blocked on the
 * shared write mutex for the rest of the accept. Once the park is released the session opens,
 * and the NEXT broadcast is the first thing the client reads: nothing of the skipped one
 * reached its socket.
 */
void test_accept_publish_is_atomic_to_senders() {
    std::printf(
        "TCP transport — a broadcast inside the accept publish skips the half-published peer:\n");

    tr::net::tcp_server_transport_t server(0);
    check(server.ok(), "listen socket bound");

    // The parked window. `reached` is set on the server's poll thread; `released` by this
    // thread once the broadcast has been made.
    std::mutex m;
    std::condition_variable cv;
    bool reached = false;
    bool released = false;
    bool armed = true;  // one-shot: a later accept (none here) must not park
    struct hook_state_t {
        std::mutex* m;
        std::condition_variable* cv;
        bool* reached;
        bool* released;
        bool* armed;
    };
    static hook_state_t s_state{};  // the hook is a plain function pointer: no capture
    s_state = hook_state_t{&m, &cv, &reached, &released, &armed};

    /** @brief Clears the seam however this test leaves. */
    struct hook_guard_t {
        ~hook_guard_t() { tr::net::detail::tcp_peer_publishing_hook_t::hook = nullptr; }
    } const guard;

    tr::net::detail::tcp_peer_publishing_hook_t::hook = [] {
        std::unique_lock lock(*s_state.m);
        if (!*s_state.armed) return;
        *s_state.armed = false;
        *s_state.reached = true;
        s_state.cv->notify_all();
        // Park the publish here until the test has broadcast. Bounded so a broken build
        // fails the assertions rather than hanging the suite.
        s_state.cv->wait_for(lock, 5s, [] { return *s_state.released; });
    };

    const raw_client_t client(server.local_port());
    check(client.fd >= 0, "raw client connected");

    {
        std::unique_lock lock(m);
        check(cv.wait_for(lock, 2s, [&] { return reached; }),
              "the poll thread reached the instant mid-publish");
    }

    // The whole broadcast happens INSIDE the parked window: the slot is not open, so it is
    // skipped, and the sender returns without waiting for the accept to finish.
    const auto early = test_frame(6, 0x5A);
    const std::uint64_t shed0 = server.drop_stats().dropped_tx;
    std::atomic<bool> sent{false};
    std::thread sender([&] {
        server.send(early);
        sent.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(200ms);
    check(sent.load(std::memory_order_acquire),
          "the broadcast returned inside the parked window — it never waits on an accept");
    {
        const std::lock_guard lock(m);
        released = true;
    }
    cv.notify_all();
    sender.join();
    check(server.drop_stats().dropped_tx == shed0 + 1,
          "the skipped peer is counted as one shed frame (#2970)");

    // The session opens once the park is released; the next broadcast reaches it, and is the
    // FIRST thing on the client's socket.
    const auto payload = test_frame(6, 0x6B);
    const auto want = record(payload);
    std::vector<std::byte> got;
    for (int i = 0; i < 40 && got.empty(); ++i) {
        std::this_thread::sleep_for(25ms);
        server.send(payload);
        got = read_within(client.fd, want.size(), 100ms);
    }
    check(got == want,
          "the first frame the accepted peer reads is a whole one sent after it opened");
}

/** @brief A bound+listening raw loopback socket the test drives by hand (accept, write, close). */
struct raw_listener_t {
    int fd = -1;            /**< @brief The listening socket, or -1 if setup failed. */
    std::uint16_t port = 0; /**< @brief The ephemeral port the kernel assigned. */

    raw_listener_t() {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return;
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        local.sin_port = 0;
        if (::bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0 ||
            ::listen(fd, 1) < 0) {
            ::close(fd);
            fd = -1;
            return;
        }
        sockaddr_in bound{};
        socklen_t blen = sizeof(bound);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &blen) == 0)
            port = ntohs(bound.sin_port);
    }
    ~raw_listener_t() {
        if (fd >= 0) ::close(fd);
    }
    raw_listener_t(const raw_listener_t&) = delete;
    raw_listener_t& operator=(const raw_listener_t&) = delete;
};

/**
 * @brief #1045 — a DIAL link reads NOTHING until start_receiving(), so a frame
 *        the peer pushes ON CONNECT cannot be dropped into an empty sink.
 *
 * A constructor that connects AND spawns the recv thread before it returns (the eager shape
 * #2247 removed) lets `set_receiver` run only afterwards. A peer that pushes the instant it accepts
 * has that frame in flight before the constructor returns, and whether it beats the caller's next
 * statement is decided by nothing but scheduling: the recv thread reaching its first
 * read versus the calling thread performing one store. Lose that race and
 * `receiver_slot_t`'s empty slot drops the frame — no `drop_stats().dropped_rx`, no
 * `drop_stats().malformed_rx`, a healthy-looking connection. Measured at `ce5e902b` with a 300 ms
 * sink-install delay: peer pushed 1, sink received 0, both counters 0.
 *
 * The guard does not race it. The peer writes ONE complete length-prefixed record the moment
 * it accepts and then goes quiet; the link is constructed (unarmed) and its sink is
 * installed IMMEDIATELY — so the silence below cannot be explained by a missing sink, only by
 * an un-armed link. Then:
 *
 *  - SILENCE. For a generous window nothing is delivered and neither counter moves, because
 *    not one byte has been read off the socket.
 *  - the FRAME, once `start_receiving()` runs — the positive control that keeps the silence
 *    from being vacuous: the bytes were really there, and really decodable.
 *
 * Spawning the recv thread in `tcp_transport_t`'s DIAL constructor reddens this in one
 * of two ways — the frame is delivered inside the silence window, or it was decoded into the
 * empty slot before `set_receiver` ran and never arrives at all. Both are failures, and which
 * one shows is exactly the scheduling race the fix removes.
 */
void test_push_on_connect_waits_for_start_receiving() {
    std::printf("TCP transport — a push-on-connect frame waits for the sink (#1045):\n");
    const raw_listener_t peer_listener;
    check(peer_listener.fd >= 0, "raw listener bound and listening");

    const auto pushed = test_frame(11, 0x70);
    const auto rec = record(pushed);

    std::promise<bool> one_write_done;  // the whole record went out as ONE send
    std::promise<void> test_done;       // safe to close the peer socket
    auto one_write_fut = one_write_done.get_future();
    auto done_fut = test_done.get_future();

    std::thread pusher([&] {
        const int cfd = ::accept(peer_listener.fd, nullptr, nullptr);
        if (cfd < 0) {
            one_write_done.set_value(false);
            return;
        }
        // The push-on-connect shape: one COMPLETE record the instant the connection is
        // accepted, and then the peer never writes again.
        const ssize_t sent = ::send(cfd, rec.data(), rec.size(), 0);
        one_write_done.set_value(sent == static_cast<ssize_t>(rec.size()));
        done_fut.wait();
        ::close(cfd);
    });

    // The sink outlives the transport that delivers to it (this file's destruction idiom).
    frame_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
    {
        tcp_transport_t dialer("127.0.0.1", peer_listener.port);
        check(dialer.ok(), "the deferred dialer started its connect");
        // Installed BEFORE the window: what holds the frame back below is the un-armed link,
        // and nothing else.
        dialer.set_receiver(rx);
        check(one_write_fut.wait_for(3s) == std::future_status::ready && one_write_fut.get(),
              "the peer pushed one COMPLETE record the moment it accepted");

        // Orders of magnitude more than a recv thread needs to drain what is already sitting
        // in the socket, so a link that spawned that thread in its constructor fails here.
        std::this_thread::sleep_for(500ms);
        check(sink.count() == 0,
              "the deferred link delivered NOTHING for the whole window: nothing was read");
        check(dialer.drop_stats().dropped_rx == 0 && dialer.drop_stats().malformed_rx == 0,
              "and it was not shed under another name either (both counters still 0)");

        dialer.start_receiving();
        check(sink.wait_for_count(1, 4s),
              "after start_receiving() the pushed frame was DELIVERED, not dropped");
        check(sink.count() == 1 && sink.at(0) == pushed, "carrying the pushed frame's own bytes");
        check(dialer.drop_stats().dropped_rx == 0 && dialer.drop_stats().malformed_rx == 0,
              "delivered with both counters still 0");
        test_done.set_value();
    }
    pusher.join();
}

/**
 * @brief #1045 — `start_receiving()` is a safe no-op on every link that has nothing to arm.
 *
 * `transport_vertex_t::make_connection` calls it unconditionally on every link it wires, so
 * every case with nothing left to arm must be inert: a second call on an armed DIAL
 * link, a LISTEN link (its accept
 * loop is that one `start`), and a link whose dial failed (no socket to serve).
 *
 * The observable for "no second thread" is exactly-one delivery plus a clean teardown:
 * `posix_endpoint_t::start` may be called at most once, and a second call would overwrite the
 * thread handle so `stop_and_join` joins only the newer one — leaving the older thread running
 * on a destroyed object, which the sanitized CI builds of this suite report.
 */
void test_start_receiving_is_idempotent() {
    std::printf("TCP transport — start_receiving() is idempotent and inert where it must be:\n");

    // (a) a DIAL armed twice + (b) a LISTEN link, whose thread started in the constructor.
    {
        frame_sink_t at_listener, at_dialer;
        auto listener_rx = [&](std::span<const std::byte> f) { at_listener.push(f); };
        auto dialer_rx = [&](std::span<const std::byte> f) { at_dialer.push(f); };
        tcp_transport_t listener(std::uint16_t{0});
        check(listener.ok(), "listener bound (ephemeral port)");
        listener.start_receiving();  // before any peer at all
        tcp_transport_t dialer("127.0.0.1", listener.local_port());
        check(dialer.ok(), "dialer started");
        listener.set_receiver(listener_rx);
        dialer.set_receiver(dialer_rx);
        // The connect completes on the wait (#2857), so the dialer is armed once here; the
        // repeated arming below is what this case is about.
        dialer.start_receiving();
        check(tr::testing::wait_until_up(dialer), "dialer connected");

        // Round-trip FIRST, so the listener has demonstrably ACCEPTED its peer (its accept
        // loop polls on a 100 ms grain, so calling straight after the connect would find
        // `conn_fd_` still -1 and exercise nothing).
        const auto f1 = test_frame(5, 0x10);
        dialer.send(f1);
        check(at_listener.wait_for_count(1, 2000ms), "the listener accepted its peer and receives");

        // ...and only now arm both, twice each: this is the state in which a missing guard
        // spawns a second `serve` loop onto the accepted fd.
        listener.start_receiving();
        listener.start_receiving();
        dialer.start_receiving();
        dialer.start_receiving();

        const auto f1b = test_frame(13, 0x30);
        dialer.send(f1b);
        check(at_listener.wait_for_count(2, 2000ms), "the listener still receives after arming");
        const auto f2 = test_frame(9, 0x40);
        listener.send(f2);
        check(at_dialer.wait_for_count(1, 2000ms), "the one-phase dialer still receives");
        std::this_thread::sleep_for(200ms);
        check(at_listener.count() == 2 && at_listener.at(0) == f1 && at_listener.at(1) == f1b,
              "each frame exactly once at the listener (no second serve loop on its peer)");
        check(at_dialer.count() == 1 && at_dialer.at(0) == f2,
              "exactly once at the dialer (no second recv thread)");
        check(listener.drop_stats().malformed_rx == 0 && dialer.drop_stats().malformed_rx == 0,
              "and neither stream lost framing sync");
    }

    // (c) a dial that FAILED: ok() is false and there is no socket to serve. The port is a
    // real free one (reserved and released — a listener that never accepts closes straight to
    // CLOSED, no TIME_WAIT), so the connect is refused rather than landing somewhere.
    std::uint16_t dead_port = 0;
    {
        tcp_transport_t port_probe{std::uint16_t{0}};
        dead_port = port_probe.local_port();
    }
    check(dead_port != 0, "reserved (and released) a free localhost port");
    std::atomic<int> delivered{0};
    auto rx = [&](std::span<const std::byte>) { delivered.fetch_add(1); };
    {
        // Refused at once (the dial never started), or on the wait (#2857): never up.
        tcp_transport_t bad("127.0.0.1", dead_port);
        bad.set_receiver(rx);
        bad.start_receiving();
        bad.start_receiving();
        check(!tr::testing::wait_until_up(bad, 500ms), "the dial to a closed port failed");
    }
    check(delivered.load() == 0, "arming a failed dial delivered nothing and did not crash");
}

}  // namespace

// Proves the recv_stack knob (libtracer #486): a transport constructed with an
// explicit recv-thread stack size still spawns its recv thread and round-trips.
// On an MCU this is the RAM lever (right-size the thread instead of raising the
// global pthread default); here it confirms the value plumbs through start() to
// pthread_attr_setstacksize and the recv thread runs correctly (under TSan+ASan).
void test_recv_stack_sized() {
    std::printf("TCP transport — explicit recv-thread stack size round-trips:\n");
    // Sized down from the ~8 MiB host default, yet ample under the sanitizers for
    // a one-frame round-trip; the point is that a non-default size is honored.
    constexpr std::size_t kStack = 512 * 1024;
    frame_sink_t at_listener;
    auto listener_rx = [&](std::span<const std::byte> f) { at_listener.push(f); };
    tcp_transport_t listener(std::uint16_t{0}, {.recv_stack = kStack});
    check(listener.ok(), "listener bound with a sized recv stack");
    tcp_transport_t dialer("127.0.0.1", listener.local_port(), {.recv_stack = kStack});
    check(dialer.ok(), "dialer connected with a sized recv stack");
    dialer.start_receiving();
    (void)tr::testing::wait_until_up(dialer);  // a send before the connect is a drop

    listener.set_receiver(listener_rx);
    const auto f1 = test_frame(7, 0x22);
    dialer.send(f1);
    check(at_listener.wait_for_count(1, 2000ms), "frame received over the sized-stack recv thread");
    check(at_listener.count() == 1 && at_listener.at(0) == f1, "received bytes are identical");
}

/**
 * @brief #2751 — one session torn down by its own callback and by a shut_down at
 *        once departs once.
 *
 * The server's own teardown of a departed peer is parked (`detail::slot_teardown_hook_t::hook`)
 * after it has cleared the session's `open` flag and before it closes the session's egress.
 * A `shut_down` made meanwhile on a thread that runs link callbacks tears the same session
 * down: it finds the session no longer open, so it closes the egress and fires no departure.
 * Released, the parked teardown finds the egress closed and fires the one departure. Both
 * keep the session's descriptor for the destructor.
 */
void test_a_session_torn_down_twice_departs_once() {
    std::printf("TCP transport — a session torn down twice at once departs once (#2751):\n");
    static std::atomic<bool> armed{false}, reached{false}, released{false};
    armed.store(false);
    reached.store(false);
    released.store(false);
    struct hook_guard_t {
        ~hook_guard_t() { tr::net::detail::slot_teardown_hook_t::hook = nullptr; }
    } const guard;
    tr::net::detail::slot_teardown_hook_t::hook = [] {
        if (!armed.exchange(false)) return;
        reached.store(true);
        for (int i = 0; i < 5000 && !released.load(); ++i) std::this_thread::sleep_for(1ms);
    };

    frame_sink_t srv_rx_sink;
    auto srv_rx = [&](std::span<const std::byte> f) { srv_rx_sink.push(f); };
    std::atomic<int> downs{0};
    {
        tr::net::tcp_server_transport_t server(0);
        check(server.ok(), "flat server bound");
        server.set_receiver(srv_rx);
        server.set_link_state_notifier(
            [](void* c, bool up) { static_cast<std::atomic<int>*>(c)->fetch_add(up ? 0 : 1); },
            &downs);
        std::optional<tcp_transport_t> a;
        a.emplace("127.0.0.1", server.local_port());
        a->start_receiving();
        (void)tr::testing::wait_until_up(*a);  // a send before the connect is a drop
        a->send(test_frame(2, 0xA1));
        check(srv_rx_sink.wait_for_count(1, 2s), "the peer's session is open");

        armed.store(true);
        a.reset();  // the peer hangs up: the server's own callback tears its session down
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!reached.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        check(reached.load(), "the server's own teardown is parked mid-session");

        std::thread other([&] {
            const tr::net::callback_thread_scope_t delivering;  // another link's callback
            server.shut_down();
        });
        other.join();
        check(downs.load() == 0, "the shut_down fired no departure for it");
        released.store(true);
        const auto d2 = std::chrono::steady_clock::now() + 3s;
        while (downs.load() == 0 && std::chrono::steady_clock::now() < d2)
            std::this_thread::sleep_for(1ms);
        std::this_thread::sleep_for(50ms);
        check(downs.load() == 1, "the session departed exactly once");
    }
    check(downs.load() == 1, "and the destructor fired no second departure");
}

/**
 * @brief #2824 — the one-peer listener opens its peer once per connection, at accept and never
 *        in its constructor, and every open is paired with one close.
 *
 * Counted through `%tr::detail::egress_open_close_hook_t::hook` across construct → accept → the
 * peer leaves → a second peer is accepted → destroy, with the second peer still connected so the
 * destructor's close is the one that pairs its open. A build that does not bind
 * `kFaultInjection` never calls the hook, so the count arm says it is skipped there.
 */
void test_listener_opens_its_peer_at_accept() {
    std::printf("TCP transport — the one-peer listener opens its peer at accept, once (#2824):\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  skipped: this build does not bind kFaultInjection, so nothing counts\n");
        return;
    }
    static std::atomic<int> opens{0}, closes{0};
    opens.store(0);
    closes.store(0);
    struct hook_guard_t {
        ~hook_guard_t() { tr::detail::egress_open_close_hook_t::hook = nullptr; }
    } const guard;
    tr::detail::egress_open_close_hook_t::hook = [](bool opened) noexcept {
        (opened ? opens : closes).fetch_add(1);
    };

    frame_sink_t at_listener;
    auto rx = [&](std::span<const std::byte> f) { at_listener.push(f); };
    std::atomic<int> downs{0};
    std::optional<raw_client_t> second;  // outlives the listener: the destructor closes its peer
    {
        tcp_transport_t listener(std::uint16_t{0});
        check(listener.ok(), "listener bound (ephemeral port)");
        listener.set_receiver(rx);
        listener.set_link_state_notifier(
            [](void* c, bool up) { static_cast<std::atomic<int>*>(c)->fetch_add(up ? 0 : 1); },
            &downs);
        check(opens.load() == 0 && closes.load() == 0,
              "constructed, the peer is closed: nothing opened it");
        {
            raw_client_t first(listener.local_port());
            first.write(record(test_frame(3, 0x51)));
            check(at_listener.wait_for_count(1, 2s), "the first peer was accepted");
            check(opens.load() == 1 && closes.load() == 0, "the accept opened the peer, once");
        }  // the first peer leaves
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (downs.load() == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        check(downs.load() == 1, "the link reported the first peer gone");
        check(opens.load() == 1 && closes.load() == 1, "its leaving closed the peer, once");

        second.emplace(listener.local_port());
        second->write(record(test_frame(4, 0x52)));
        check(at_listener.wait_for_count(2, 2s), "the listener accepted a second peer");
        check(opens.load() == 2 && closes.load() == 1, "the re-accept opened the peer once more");
    }
    check(opens.load() == 2 && closes.load() == 2,
          "destroying the link closed the open peer: every open paired with one close");
}

/**
 * @brief #2824 — a send on a one-peer listener before its first accept finds the peer closed:
 *        it is shed and counted, and nothing of it waits for the peer that comes later.
 */
void test_listener_send_before_first_accept_is_counted() {
    std::printf("TCP transport — a send before the listener's first accept is counted (#2824):\n");
    frame_sink_t at_listener;
    auto rx = [&](std::span<const std::byte> f) { at_listener.push(f); };
    tcp_transport_t listener(std::uint16_t{0});
    check(listener.ok(), "listener bound (ephemeral port)");
    listener.set_receiver(rx);
    listener.send(test_frame(8, 0x61));
    check(listener.drop_stats().dropped_tx == 1, "a send with no peer yet is shed, counted");

    raw_client_t client(listener.local_port());
    client.write(record(test_frame(2, 0x62)));
    check(at_listener.wait_for_count(1, 2s), "the first peer was accepted");
    check(read_within(client.fd, 1, 200ms).empty(),
          "the shed frame never reaches it: nothing waited for the peer");
    const auto f = test_frame(6, 0x63);
    listener.send(f);
    check(read_within(client.fd, record(f).size(), 2s) == record(f),
          "a send after the accept reaches the peer");
    check(listener.drop_stats().dropped_tx == 1, "and is not counted as shed");
}

/**
 * @brief #2835 — a FLAT server's notifier brackets exactly the runs with a session open: an
 *        up when the first opens, a down when the last departs, both agreeing with
 *        `link_up()`, and a new session after the last departure is a new up.
 */
void test_flat_server_up_on_first_session() {
    std::printf(
        "TCP transport — flat server: up on the first session, down on the last (#2835):\n");
    frame_sink_t srv_rx_sink;
    auto srv_rx = [&](std::span<const std::byte> f) { srv_rx_sink.push(f); };
    tr::net::tcp_server_transport_t server(0);
    check(server.ok(), "flat server bound");
    server.set_receiver(srv_rx);
    const tr::testing::link_edge_log_t log(server);
    check(!server.link_up() && log.seq().empty(), "with no session the flat link is down, silent");

    std::optional<tcp_transport_t> a;
    a.emplace("127.0.0.1", server.local_port());
    a->start_receiving();
    (void)tr::testing::wait_until_up(*a);  // a send before the connect is a drop
    a->send(test_frame(2, 0xA1));
    check(srv_rx_sink.wait_for_count(1, 2s) && log.wait_for("U", 2s),
          "the first session is one up, and link_up() agrees");
    std::optional<tcp_transport_t> b;
    b.emplace("127.0.0.1", server.local_port());
    b->start_receiving();
    (void)tr::testing::wait_until_up(*b);  // a send before the connect is a drop
    b->send(test_frame(2, 0xB1));
    check(srv_rx_sink.wait_for_count(2, 2s) && log.seq() == "U",
          "a second session reports nothing: the link was already up");
    b.reset();
    a->send(test_frame(2, 0xA2));  // carried after b's teardown pass, the #889 ordering
    check(srv_rx_sink.wait_for_count(3, 2s) && log.seq() == "U" && server.link_up(),
          "a mid-life departure reports nothing, and the link is still up");
    a.reset();
    check(log.wait_for("UD", 2s) && !server.link_up(), "the last departure is one down");

    std::optional<tcp_transport_t> c;
    c.emplace("127.0.0.1", server.local_port());
    c->start_receiving();
    (void)tr::testing::wait_until_up(*c);  // a send before the connect is a drop
    c->send(test_frame(2, 0xC1));
    check(srv_rx_sink.wait_for_count(4, 2s) && log.wait_for("UDU", 2s) && server.link_up(),
          "a session after the last departure is a new up");
    // Its departure fires on the poll thread, so it is awaited here, while the log stands.
    c.reset();
    check(log.wait_for("UDUD", 2s), "and its departure a new down");
}

/**
 * @brief #2835 — a one-peer listener comes up at every accept: its notifier reads up, down,
 *        up across a peer that leaves and a peer that replaces it, agreeing with `link_up()`.
 */
void test_listener_up_on_every_accept() {
    std::printf("TCP transport — a one-peer listener reports up at every accept (#2835):\n");
    frame_sink_t at_listener;
    auto rx = [&](std::span<const std::byte> f) { at_listener.push(f); };
    tcp_transport_t listener(std::uint16_t{0});
    check(listener.ok(), "listener bound (ephemeral port)");
    listener.set_receiver(rx);
    const tr::testing::link_edge_log_t log(listener);
    check(!listener.link_up() && log.seq().empty(), "before the first accept: down, silent");
    {
        raw_client_t first(listener.local_port());
        first.write(record(test_frame(3, 0x51)));
        check(at_listener.wait_for_count(1, 2s) && log.wait_for("U", 2s),
              "the first accept is one up, and link_up() agrees");
    }
    check(log.wait_for("UD", 2s) && !listener.link_up(), "the peer leaving is one down");
    {
        raw_client_t second(listener.local_port());
        second.write(record(test_frame(4, 0x52)));
        check(at_listener.wait_for_count(2, 2s) && log.wait_for("UDU", 2s),
              "the re-accept is a new up, never a second down");
    }
    // Its departure fires on the poll thread, so it is awaited here, while the log stands.
    check(log.wait_for("UDUD", 2s), "and its leaving a new down");
}

/**
 * @brief #3137 — a dial torn down during `shut_down()` reads down until it is destroyed:
 *        the fd its teardown keeps for the destructor is not a live connection.
 */
void test_link_up_false_after_a_teardown_during_shut_down() {
    std::printf("TCP transport — link_up() is false after a teardown during shut_down (#3137):\n");
    std::optional<tcp_transport_t> peer;
    peer.emplace(std::uint16_t{0});
    check(peer->ok(), "listener bound (ephemeral port)");
    tcp_transport_t dialer("127.0.0.1", peer->local_port());
    check(dialer.ok() && dialer.start_receiving(), "dialled");
    check(tr::testing::wait_until_up(dialer), "the connect completed: link_up() is true");
    dialer.shut_down();
    check(!dialer.link_up(), "after shut_down: link_up() is false");
    peer.reset();  // the peer closes its end
    check(!dialer.link_up(), "after the peer closed: still false, before the link is destroyed");
}

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    // #1438: this suite is labelled `bus` because it drives the ADR-0044 peer-named tier —
    // `bus()->set_peer_receiver(...)` and friends. On a build that closed the module out
    // `bus()` is null by construction, so those lines dereference nullptr and the suite
    // CRASHES instead of reporting anything. `ctest -LE bus` deselects it there; this is
    // what it does when someone runs it anyway, and a stated skip is the right answer
    // because the subject is absent, not broken.
    if constexpr (!tr::net::kBusLinks)
        return tr::testing::skipped("tcp",
                                    "this build closed the ADR-0044 bus module out "
                                    "(kBusLinks = false); the peer-named tier under test "
                                    "does not exist here");
    test_raw_frame_duplex();
    test_recv_stack_sized();
    test_partial_and_coalesced();
    test_read_ahead_prefix_boundaries();
    test_oversize_prefix();
    test_settings_max_frame();
    test_settings_max_frame_cannot_raise_the_cap();
    test_settings_max_frame_boundary();
    test_view_delivery_segment_identity();
    test_backpressure_drain();
    test_frame_above_receive_capacity_is_shed();
    test_dial_link_receives_on_lwip();
    test_server_sheds_refused_body_on_lwip();
    test_server_session_not_pending();
    test_scatter_gather();
    test_two_nodes_over_tcp();
    test_config_constructed_tcp();
    test_server_multi_peer_bus();
    test_server_max_peers_cap();
    test_server_cap_refusal_is_counted();
    test_server_table_refusal_is_counted();
    test_flat_server_down_only_on_last_session();
    test_flat_server_inbound_peer_only_inside_a_delivery();
    test_flat_server_rejects_peer_receiver();
    test_peer_named_server_does_not_downgrade_to_flat();
    test_accept_publish_is_atomic_to_senders();
    test_push_on_connect_waits_for_start_receiving();
    test_start_receiving_is_idempotent();
    test_a_session_torn_down_twice_departs_once();
    test_listener_opens_its_peer_at_accept();
    test_listener_send_before_first_accept_is_counted();
    test_flat_server_up_on_first_session();
    test_listener_up_on_every_accept();
    test_link_up_false_after_a_teardown_during_shut_down();
    return tr::testing::summary("tcp");
}
