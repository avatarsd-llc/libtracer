/**
 * @file
 * @brief #872 — the WS DATA path is bounded by the injected seam: a peer may not name the
 *        receiver's memory budget, and every refusal is COUNTED.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The WS transports used to take neither a `mem_backend_t*` nor a `max_frame`, unlike every
 * other framed transport. Inbound bytes accumulated in a plain `std::vector` with no size
 * check while `decode_frame` decoded the full announced 64-bit length and simply waited for
 * that many bytes — so an unauthenticated peer chose how much memory the node would hold,
 * and on the `-fno-exceptions` profile the failed growth is a peer-triggered `abort()`.
 *
 * ## The instrument, and why it is not an inference
 *
 * Every case drives the REAL RX entry point — a raw socket through the real RFC 6455 opening
 * handshake, the `transport_alloc_softfail_test` idiom — never a decoder call. The bound
 * itself is MEASURED, not argued: @ref peak_rss_bytes reads `getrusage(RUSAGE_SELF).ru_maxrss`,
 * the kernel's own high-water mark for this process, around a window in which the test tries
 * to push @ref kAttackBytes at the server. A receiver that follows the declared length moves
 * that watermark by tens of MiB; a receiver that refuses the frame off its HEADER cannot. The
 * two measured cases therefore run FIRST in `main`, before anything else in this TU can lift
 * the watermark and make a later comparison read zero growth vacuously.
 *
 * `ru_maxrss` is monotone and page-granular, which is exactly right here: it cannot be
 * "reset" by a free, so it answers "did this buffer ever exist", not "does it exist now".
 *
 * ## Coverage
 *  - an over-cap declared 64-bit length is refused off the header — RSS-measured (server);
 *  - a legal slow-loris UNDER the cap is not torn down and completes — RSS-measured;
 *  - the honored cap is the CONFIGURED one, not the built-in default (a frame legal under
 *    the 16 MiB default is refused under a 4 KiB `max_frame`, and accepted without it);
 *  - fragments summing past the cap are refused, so the CONT route is not a way around it;
 *  - each fragment is charged its segment and chain slot, so a message of tiny fragments is
 *    refused long before its payload nears the cap;
 *  - with an rx source that is not the heap, assembling a message draws nothing from the
 *    heap per fragment (a global `operator new` counter, so this TU is its own binary);
 *  - every over-cap close carries 1009 and ticks `rx_dropped_oversize`, classified by which
 *    limit it passed (`malformed_rx` or `dropped_rx`), and a protocol breach carries 1002 and
 *    ticks `malformed_rx` alone (#3534);
 *  - a bounded backend's exhaustion is `dropped_rx` backpressure, not a dead connection;
 *  - the effective cap is `min(max_frame, backend.max_segment_size())` — the bound comes
 *    from the two injected resources, never a literal;
 *  - the DIAL half gets the identical treatment against a hostile SERVER.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_pool.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/mem_source_backend.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "libtracer/ws/ws.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"

namespace {

/** @brief Global-new calls, counted on every thread while @ref g_heap_armed is set. */
std::atomic<std::size_t> g_heap_calls{0};
/** @brief Arms @ref g_heap_calls. */
std::atomic<bool> g_heap_armed{false};

/** @brief The counted allocation itself — malloc-backed so `operator delete` can free it. */
void* counted(std::size_t n) {
    if (g_heap_armed.load(std::memory_order_relaxed))
        g_heap_calls.fetch_add(1, std::memory_order_relaxed);
    return std::malloc(n == 0 ? 1 : n);
}

/** @brief The aligned counted allocation: `aligned_alloc` only for an over-aligned request. */
void* counted_aligned(std::size_t n, std::size_t align) {
    if (align <= alignof(std::max_align_t)) return counted(n);
    if (g_heap_armed.load(std::memory_order_relaxed))
        g_heap_calls.fetch_add(1, std::memory_order_relaxed);
    return std::aligned_alloc(align, ((n == 0 ? 1 : n) + align - 1) / align * align);
}

}  // namespace

void* operator new(std::size_t n) {
    void* const p = counted(n);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new[](std::size_t n) {
    void* const p = counted(n);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return counted(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return counted(n); }
void* operator new(std::size_t n, std::align_val_t a) {
    void* const p = counted_aligned(n, static_cast<std::size_t>(a));
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new[](std::size_t n, std::align_val_t a) { return operator new(n, a); }
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_aligned(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_aligned(n, static_cast<std::size_t>(a));
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

namespace {

using namespace std::chrono_literals;
namespace ws = tr::net::ws;

using tr::testing::check;

// --- the memory instrument --------------------------------------------------

/**
 * @brief This process's PEAK resident set in bytes (`getrusage`'s `ru_maxrss`, KiB on Linux).
 *
 * A high-water mark maintained by the kernel, so it survives the free that a torn-down
 * connection performs — which is the property that makes it an honest answer to "was this
 * buffer ever allocated?" rather than "is it allocated now?".
 */
[[nodiscard]] std::size_t peak_rss_bytes() {
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
    return static_cast<std::size_t>(ru.ru_maxrss) * 1024u;
}

/** @brief How many bytes a case tries to push behind an over-cap declared length. */
constexpr std::size_t kAttackBytes = 64u * 1024u * 1024u;

/** @brief The peak-RSS growth a bounded receiver may show across an attack window.
 *
 * Generous by three orders of magnitude relative to what an UNBOUNDED receiver shows
 * (@ref kAttackBytes), and far above the few pages a torn-down connection can move: the
 * assertion is about the ORDER of the answer, so it needs no tuning to stay meaningful. */
constexpr std::size_t kRssSlack = 16u * 1024u * 1024u;

// --- raw-socket helpers (the transport_alloc_softfail_test idiom) ------------

/** @brief Connect a raw TCP client to `127.0.0.1:port`; -1 on failure. */
int tcp_connect(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

/**
 * @brief Write every byte of @p b to @p fd; false once the peer is gone.
 *
 * `MSG_NOSIGNAL` is load-bearing, not hygiene: half these cases exist to make the server
 * CLOSE mid-write, and a default `send` onto a closed socket raises `SIGPIPE`, which would
 * kill the test process instead of failing an assertion.
 */
bool write_bytes(int fd, std::span<const std::byte> b) {
    std::size_t off = 0;
    while (off < b.size()) {
        const ssize_t n = ::send(fd, b.data() + off, b.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return false;
        off += static_cast<std::size_t>(n);
    }
    return true;
}

/** @brief Read until @p done or the budget expires; `*closed` is set on a peer FIN/RST. */
template <typename Done>
std::vector<std::byte> read_until(int fd, Done done, std::chrono::milliseconds budget,
                                  bool* closed = nullptr) {
    std::vector<std::byte> buf;
    std::array<std::byte, 4096> chunk;
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!done(buf) && std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 25) <= 0) continue;
        const ssize_t n = ::recv(fd, chunk.data(), chunk.size(), 0);
        if (n <= 0) {
            if (closed != nullptr) *closed = true;
            break;
        }
        buf.insert(buf.end(), chunk.data(), chunk.data() + n);
    }
    return buf;
}

/** @brief Whether the server's next bytes are one CLOSE carrying @p code alone, and then the
 *         stream ends (#3534). */
bool ends_with_close(int fd, std::uint16_t code) {
    bool closed = false;
    const std::vector<std::byte> got =
        read_until(fd, [](const std::vector<std::byte>&) { return false; }, 2s, &closed);
    const std::vector<std::byte> want{std::byte{0x88}, std::byte{2}, std::byte(code >> 8),
                                      std::byte(code & 0xFFU)};
    return closed && got == want;
}

/** @brief The fixed masking key every client frame this TU builds uses (RFC 6455 §5.3). */
constexpr std::array<std::uint8_t, 4> kMask{0x37, 0xFA, 0x21, 0x3D};

/** @brief Mask one payload byte at stream offset @p i under @ref kMask. */
[[nodiscard]] std::byte mask_at(std::byte b, std::size_t i) {
    return static_cast<std::byte>(std::to_integer<std::uint8_t>(b) ^ kMask[i % 4]);
}

/**
 * @brief A masked client→server frame HEADER that DECLARES @p declared_len payload bytes.
 *
 * The declaration is deliberately decoupled from what the caller then writes — that gap is
 * the whole attack: a peer announces a length it never intends to deliver and lets the
 * receiver hold the difference.
 */
std::vector<std::byte> masked_client_header(ws::opcode_t op, std::uint64_t declared_len,
                                            bool fin = true) {
    std::vector<std::byte> out;
    out.push_back(static_cast<std::byte>((fin ? 0x80u : 0x00u) | static_cast<std::uint8_t>(op)));
    if (declared_len < 126) {
        out.push_back(static_cast<std::byte>(0x80u | static_cast<std::uint8_t>(declared_len)));
    } else if (declared_len <= 0xFFFFu) {
        out.push_back(static_cast<std::byte>(0x80u | 126u));
        out.push_back(static_cast<std::byte>((declared_len >> 8) & 0xFFu));
        out.push_back(static_cast<std::byte>(declared_len & 0xFFu));
    } else {
        out.push_back(static_cast<std::byte>(0x80u | 127u));
        for (int i = 7; i >= 0; --i)
            out.push_back(static_cast<std::byte>((declared_len >> (i * 8)) & 0xFFu));
    }
    for (std::uint8_t m : kMask) out.push_back(static_cast<std::byte>(m));
    return out;
}

/** @brief A complete masked client→server frame carrying exactly @p payload. */
std::vector<std::byte> masked_client_frame(ws::opcode_t op, std::span<const std::byte> payload,
                                           bool fin = true) {
    std::vector<std::byte> out = masked_client_header(op, payload.size(), fin);
    for (std::size_t i = 0; i < payload.size(); ++i) out.push_back(mask_at(payload[i], i));
    return out;
}

/** @brief The RFC 6455 opening-handshake request this TU's raw clients send. */
constexpr std::string_view kUpgradeRequest =
    "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

/** @brief Drive the opening handshake on a raw client fd; true once the 101 is read. */
bool raw_handshake(int cfd) {
    if (!write_bytes(cfd, std::span<const std::byte>(
                              reinterpret_cast<const std::byte*>(kUpgradeRequest.data()),
                              kUpgradeRequest.size())))
        return false;
    const auto resp = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            return std::string_view(reinterpret_cast<const char*>(b.data()), b.size())
                       .find("\r\n\r\n") != std::string_view::npos;
        },
        2s);
    return std::string_view(reinterpret_cast<const char*>(resp.data()), resp.size())
               .find("101 Switching Protocols") != std::string_view::npos;
}

/** @brief How many peers @p server currently reports as OPEN (handshaken, named). */
[[nodiscard]] std::size_t open_peers(const tr::net::ws_server_transport_t& server) {
    std::size_t n = 0;
    server.enumerate_peers([&n](std::string_view) { ++n; });
    return n;
}

/** @brief Block until @p server counts at least @p want OPEN peers. */
[[nodiscard]] bool wait_for_peers(const tr::net::ws_server_transport_t& server, std::size_t want,
                                  std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        std::size_t n = 0;
        server.enumerate_peers([&n](std::string_view) { ++n; });
        if (n >= want) return true;
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

/** @brief Block until @p probe answers true, or @p budget expires. */
template <typename Probe>
[[nodiscard]] bool wait_until(Probe probe, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (probe()) return true;
        std::this_thread::sleep_for(2ms);
    }
    return probe();
}

/**
 * @brief A collecting span sink (bound by address via `set_receiver(F&)`).
 *
 * Deliveries land on the transport's own recv thread while the test thread reads, so the
 * vector is guarded — this is a cross-thread observation, not a local one.
 */
struct frame_sink_t {
    mutable std::mutex m;                       /**< @brief Guards @ref frames. */
    std::vector<std::vector<std::byte>> frames; /**< @brief One entry per delivered message. */

    /** @brief The receiver callable. */
    void operator()(std::span<const std::byte> f) {
        const std::lock_guard lock(m);
        frames.emplace_back(f.begin(), f.end());
    }
    /** @brief How many messages have been delivered so far. */
    [[nodiscard]] std::size_t count() const {
        const std::lock_guard lock(m);
        return frames.size();
    }
    /** @brief A copy of the first delivered message (empty if none). */
    [[nodiscard]] std::vector<std::byte> first() const {
        const std::lock_guard lock(m);
        return frames.empty() ? std::vector<std::byte>{} : frames.front();
    }
};

/** @brief The per-connection receive cap the attack cases configure (64 KiB). */
constexpr std::size_t kSmallCap = 64u * 1024u;

// ---------------------------------------------------------------------------
// The two RSS-MEASURED cases. These run first — see the file header.
// ---------------------------------------------------------------------------

/**
 * @brief An over-cap declared length is refused off the HEADER, and the receiver's memory
 *        never follows it.
 *
 * The peer announces a 1 TiB payload in the 64-bit length field and then writes as much of
 * it as the kernel will take. A receiver that trusts the declaration buffers every byte it
 * is given; this one must fail the connection at the header, so the process high-water mark
 * cannot move by anything like what was offered.
 */
void test_oversize_declared_length_is_refused_and_bounded() {
    std::printf("ws server — a 1 TiB declared length is refused off the header (#872):\n");
    tr::net::ws_server_transport_t server(0, {.max_frame = kSmallCap});
    check(server.ok(), "server bound");
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");

    const std::size_t rss_before = peak_rss_bytes();

    // 1 TiB: three orders past the configured cap and past any plausible heap, so the only
    // way the watermark moves is a receiver that started collecting toward it.
    const std::vector<std::byte> header =
        masked_client_header(ws::opcode_t::BINARY, std::uint64_t{1} << 40);
    check(write_bytes(cfd, header), "the oversize header was written");

    // Offer the body. A bounded receiver has already closed, so this stops after a chunk or
    // two; an unbounded one takes all of it.
    const std::vector<std::byte> body(64u * 1024u, std::byte{0x5A});
    std::size_t pushed = 0;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (pushed < kAttackBytes && std::chrono::steady_clock::now() < deadline) {
        if (!write_bytes(cfd, body)) break;
        pushed += body.size();
    }

    const std::size_t rss_after = peak_rss_bytes();
    const std::size_t growth = rss_after > rss_before ? rss_after - rss_before : 0;
    std::printf("        offered %zu KiB; peak RSS moved %zu KiB\n", pushed / 1024, growth / 1024);

    check(growth < kRssSlack, "the process peak RSS did not follow the declared length");
    check(wait_until([&] { return server.drop_stats().malformed_rx == 1; }, 2s),
          "malformed_rx ticked exactly once");
    check(server.drop_stats().dropped_rx == 0, "and nothing was counted as backpressure");
    check(server.stats().rx_dropped_oversize == 1, "a served session's over-cap close is counted");
    check(ends_with_close(cfd, ws::kCloseMessageTooBig), "the server closed it with 1009");
    check(wait_until([&] { return open_peers(server) == 0; }, 2s), "and recycled the peer's slot");
    ::close(cfd);
}

/**
 * @brief A slow-loris frame UNDER the cap is NOT torn down — it is held, bounded by the cap,
 *        and delivered when the peer finishes it.
 *
 * The complement that keeps the case above from passing for the wrong reason: the fix must
 * bound ingress by the cap, not refuse every incomplete frame. The peer declares exactly the
 * configured cap, dribbles half of it, pauses past several poll rounds, then completes it.
 */
void test_partial_frame_under_the_cap_is_held_then_delivered() {
    std::printf("ws server — a slow-loris frame at the cap is held, bounded, and delivered:\n");
    // The sink is declared BEFORE the transport, so it OUTLIVES it: a transport's recv
    // thread is joined by its destructor, and a sink destroyed first would be delivered
    // into during that window.
    frame_sink_t sink;
    tr::net::ws_server_transport_t server(0, {.max_frame = kSmallCap});
    server.set_receiver(sink);
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");

    const std::size_t rss_before = peak_rss_bytes();

    // The honored cap: `max_frame`, or the default rx backend's capacity where that is smaller
    // (a heap-rooted build's `config_t::kRxMaxSegment`).
    std::vector<std::byte> payload(server.effective_max_frame());
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::byte>(i * 7);
    check(write_bytes(cfd, masked_client_header(ws::opcode_t::BINARY, payload.size())),
          "the at-the-cap header was written");

    std::vector<std::byte> first_half;
    for (std::size_t i = 0; i < payload.size() / 2; ++i)
        first_half.push_back(mask_at(payload[i], i));
    check(write_bytes(cfd, first_half), "half the body was written");

    // Several poll rounds (the server's poll bound is 100 ms) with nothing arriving.
    std::this_thread::sleep_for(400ms);
    check(server.drop_stats().malformed_rx == 0, "a legal partial frame is NOT malformed");
    check(open_peers(server) == 1, "and the connection is still open");

    std::vector<std::byte> second_half;
    for (std::size_t i = payload.size() / 2; i < payload.size(); ++i)
        second_half.push_back(mask_at(payload[i], i));
    check(write_bytes(cfd, second_half), "the rest of the body was written");

    check(wait_until([&] { return sink.count() != 0; }, 3s), "the completed frame arrived");
    check(sink.first() == payload, "with exactly the bytes the peer sent");

    const std::size_t growth = peak_rss_bytes() - rss_before;
    check(growth < kRssSlack, "and holding it cost the cap, not the declared 64-bit space");
    ::close(cfd);
}

// ---------------------------------------------------------------------------
// The cap is the CONFIGURED one
// ---------------------------------------------------------------------------

/**
 * @brief The honored bound comes from `max_frame`, not from a literal: one 8 KiB frame is
 *        refused by a 4 KiB-capped server and accepted by an uncapped one.
 *
 * Both servers see byte-identical input, so the only thing that can explain the two answers
 * is the constructor argument — which is what `:settings max_frame` feeds through
 * `conn_settings_t` (parsed in `builtin_transport_ws_dial.cpp`, the server built in
 * `builtin_transport_ws_listen.cpp`).
 */
void test_the_cap_is_the_configured_one() {
    std::printf("ws server — the refused length tracks `max_frame`, not a built-in number:\n");
    std::vector<std::byte> payload(8192);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::byte>(i);
    const std::vector<std::byte> frame = masked_client_frame(ws::opcode_t::BINARY, payload);

    {
        // The sink is declared BEFORE the transport, so it OUTLIVES it: a transport's recv
        // thread is joined by its destructor, and a sink destroyed first would be delivered
        // into during that window.
        frame_sink_t sink;
        tr::net::ws_server_transport_t tight(0, {.max_frame = 4096});
        tight.set_receiver(sink);
        const int cfd = tcp_connect(tight.local_port());
        check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken (4 KiB cap)");
        check(write_bytes(cfd, frame), "the 8 KiB frame was written");
        check(wait_until([&] { return tight.drop_stats().malformed_rx == 1; }, 2s),
              "the 4 KiB-capped server refused it");
        check(sink.count() == 0, "and delivered nothing");
        ::close(cfd);
    }
    {
        frame_sink_t sink;
        tr::net::ws_server_transport_t wide(0);  // the default cap (kMaxFrame, 16 MiB)
        wide.set_receiver(sink);
        const int cfd = tcp_connect(wide.local_port());
        check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken (default cap)");
        check(write_bytes(cfd, frame), "the same 8 KiB frame was written");
        check(wait_until([&] { return sink.count() != 0; }, 3s),
              "the default-cap server delivered it");
        check(sink.first() == payload, "byte-for-byte");
        check(wide.drop_stats().malformed_rx == 0, "and counted nothing malformed");
        ::close(cfd);
    }
}

/**
 * @brief Fragments summing past the cap are refused — the CONT route is not a way around it.
 *
 * Each fragment here is legal on its own (well under the cap), so only a bound applied to
 * the REASSEMBLED total can catch this. Without it a peer walks past any cap 125 bytes at a
 * time and the rope grows without limit.
 */
void test_fragments_cannot_walk_past_the_cap() {
    std::printf("ws server — fragments summing past the cap fail the connection:\n");
    constexpr std::size_t kCap = 4096;
    // The sink is declared BEFORE the transport, so it OUTLIVES it: a transport's recv
    // thread is joined by its destructor, and a sink destroyed first would be delivered
    // into during that window.
    frame_sink_t sink;
    tr::net::ws_server_transport_t server(0, {.max_frame = kCap});
    server.set_receiver(sink);
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    const std::vector<std::byte> chunk(kCap / 4, std::byte{0x2C});
    check(write_bytes(cfd, masked_client_frame(ws::opcode_t::BINARY, chunk, /*fin=*/false)),
          "fragment 1 (a quarter of the cap) written");
    check(write_bytes(cfd, masked_client_frame(ws::opcode_t::CONT, chunk, /*fin=*/false)),
          "fragment 2 (half the cap is now held) written");
    std::this_thread::sleep_for(200ms);
    check(server.drop_stats().malformed_rx == 0 && sink.count() == 0,
          "neither fragment is refused on its own");

    const std::vector<std::byte> rest(kCap / 2 + 1, std::byte{0x2C});
    check(write_bytes(cfd, masked_client_frame(ws::opcode_t::CONT, rest, /*fin=*/true)),
          "fragment 3 (its payload alone takes the total past the cap) written");
    check(wait_until([&] { return server.drop_stats().malformed_rx == 1; }, 2s),
          "the over-cap TOTAL is malformed");
    check(server.stats().rx_dropped_oversize == 1, "and counted as one over-cap frame is");
    check(sink.count() == 0, "and no message was delivered");
    check(ends_with_close(cfd, ws::kCloseMessageTooBig), "the connection was closed with 1009");
    ::close(cfd);
}

/**
 * @brief Each fragment is charged its segment and chain slot, not its payload alone: a
 *        message of one-byte fragments is refused while its payload is far under the cap.
 *
 * Every fragment holds a segment and a link however few bytes it carries, so a cap that
 * counted payload alone let a few hundred bytes of payload hold hundreds of segments.
 */
void test_tiny_fragments_are_charged_their_segment() {
    std::printf("ws server — tiny fragments are charged their segment and chain slot:\n");
    constexpr std::size_t kCap = 4096;
    constexpr std::size_t kFragments = 400;  // 400 B of payload, a tenth of the cap
    frame_sink_t sink;
    tr::net::ws_server_transport_t server(0, {.max_frame = kCap});
    server.set_receiver(sink);
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    const std::array<std::byte, 1> one{std::byte{0x5A}};
    std::vector<std::byte> wire = masked_client_frame(ws::opcode_t::BINARY, one, /*fin=*/false);
    for (std::size_t i = 1; i < kFragments; ++i) {
        const std::vector<std::byte> f = masked_client_frame(ws::opcode_t::CONT, one, false);
        wire.insert(wire.end(), f.begin(), f.end());
    }
    // The write may be cut short once the server fails the connection; that is the answer.
    (void)write_bytes(cfd, wire);
    check(wait_until([&] { return server.drop_stats().malformed_rx == 1; }, 2s),
          "the charged cost passed the cap and the message is malformed");
    check(sink.count() == 0, "and no message was delivered");
    check(ends_with_close(cfd, ws::kCloseMessageTooBig), "the connection was closed with 1009");
    ::close(cfd);
}

/** @brief A span sink that counts messages and bytes and allocates nothing itself. */
struct counting_sink_t {
    std::atomic<std::size_t> messages{0}; /**< @brief Messages delivered. */
    std::atomic<std::size_t> bytes{0};    /**< @brief Their bytes, summed. */

    /** @brief The receiver callable. */
    void operator()(std::span<const std::byte> f) {
        bytes.fetch_add(f.size(), std::memory_order_relaxed);
        messages.fetch_add(1, std::memory_order_relaxed);
    }
};

/**
 * @brief With an rx source that is not the heap, the heap draws of one fragmented message do
 *        not grow with its fragment count, and the message still reassembles byte-exact.
 *
 * The rx source is a bump slab with nothing behind it, so every segment, the fragment chain
 * and the span sink's materialize come from the slab or are refused. A 4-fragment and a
 * 64-fragment message are each sent whole and counted with the global `operator new` armed:
 * a chain on the heap grows with the count, a chain on the rx source does not.
 */
void test_assembly_draws_no_heap_per_fragment() {
    std::printf("ws server — assembly draws nothing from the heap per fragment:\n");
    std::vector<std::byte> slab(1u << 20);
    tr::mem::bump_source_t bump(slab, tr::mem::null_source());
    tr::mem::source_backend_t rx(bump);
    counting_sink_t sink;
    tr::net::ws_server_transport_t server(0, {.memory = {.rx = &rx}, .max_frame = kSmallCap});
    server.set_receiver(sink);
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    constexpr std::size_t kPiece = 16;
    const std::vector<std::byte> piece(kPiece, std::byte{0x33});
    // One fragmented message as one write, built before the counter is armed.
    const auto message = [&](std::size_t fragments) {
        std::vector<std::byte> wire =
            masked_client_frame(ws::opcode_t::BINARY, piece, /*fin=*/false);
        for (std::size_t i = 1; i < fragments; ++i) {
            const std::vector<std::byte> f =
                masked_client_frame(ws::opcode_t::CONT, piece, /*fin=*/i + 1 == fragments);
            wire.insert(wire.end(), f.begin(), f.end());
        }
        return wire;
    };
    // The heap calls one message costs, on every thread, from its first byte to its delivery.
    const auto heap_calls_for = [&](const std::vector<std::byte>& wire) {
        const std::size_t before = sink.messages.load();
        g_heap_calls.store(0);
        g_heap_armed.store(true);
        const bool written = write_bytes(cfd, wire);
        const bool delivered = wait_until([&] { return sink.messages.load() == before + 1; }, 2s);
        g_heap_armed.store(false);
        check(written && delivered, "the fragmented message was delivered");
        return g_heap_calls.load();
    };

    const std::vector<std::byte> few = message(4);
    const std::vector<std::byte> many = message(64);
    (void)heap_calls_for(few);  // warm-up: first-use allocations are not the claim
    const std::size_t bytes_before = sink.bytes.load();
    const std::size_t at_few = heap_calls_for(few);
    const std::size_t at_many = heap_calls_for(many);
    std::printf("  heap calls: %zu at 4 fragments, %zu at 64\n", at_few, at_many);
    check(at_many <= at_few, "16x the fragments draw no more from the heap");
    check(sink.bytes.load() - bytes_before == (4 + 64) * kPiece,
          "and both messages reassembled byte-exact in length");
    check(server.drop_stats().dropped_rx == 0 && server.drop_stats().malformed_rx == 0,
          "with nothing refused");
    ::close(cfd);
}

// ---------------------------------------------------------------------------
// The injected backend: it is where the bytes come from, and where the bound comes from
// ---------------------------------------------------------------------------

/**
 * @brief The effective cap is `min(max_frame, backend.max_segment_size())` — read off the
 *        two injected resources, never restated as a number.
 */
void test_effective_cap_is_the_min_of_the_two_seams() {
    std::printf("ws — the effective cap is min(max_frame, backend capacity):\n");
    std::vector<std::byte> slab(64u * 1024u);
    tr::mem::pool_t pool(slab, /*slot_payload=*/4096);

    const tr::net::ws_server_transport_t pooled(0,
                                                {.memory = {.rx = &pool}, .max_frame = 1u << 20});
    check(pooled.effective_max_frame() == pool.max_segment_size(),
          "a pool narrower than max_frame bounds the cap");

    const tr::net::ws_server_transport_t tight(0, {.max_frame = 1024});
    check(tight.effective_max_frame() == 1024, "a max_frame narrower than the backend wins");

    // The default rx backend's capacity: unbounded on a slab-pool or arena build, the
    // receive-source capacity `config_t::kRxMaxSegment` on a heap-rooted one.
    const std::size_t default_cap = std::min(tr::net::ws_server_transport_t::kMaxFrame,
                                             tr::mem::net_backend().max_segment_size());
    const tr::net::ws_server_transport_t plain(0);
    check(plain.effective_max_frame() == default_cap,
          "and the default is the shared kMaxFrame, one home with tcp/quic/webtransport, bounded "
          "by the default rx backend's capacity");

    // Tighten-only (#1035): a configured value ABOVE the protocol default cannot widen the
    // ingress cap — it is clamped to kMaxFrame at assignment (configured_cap). Non-vacuous
    // wherever the default rx backend is unbounded: without the clamp its max_segment_size
    // lets 32 MiB through.
    const tr::net::ws_server_transport_t wide(
        0, {.max_frame = 2 * tr::net::ws_server_transport_t::kMaxFrame});
    check(wide.effective_max_frame() == default_cap,
          "a max_frame ABOVE the default is clamped to kMaxFrame — tighten-only, never raise");
}

/**
 * @brief A frame over the rx backend's capacity but within `max_frame` is over the link's cap:
 *        the connection closes with 1009, and it is counted as backpressure (`dropped_rx`), not
 *        as malformed (#3534, the rule #932 gives every framed transport).
 *
 * `max_frame` is left wide, so the only bound the 1 KiB-slot pool can impose is its
 * `max_segment_size`, which the cap takes as `min(max_frame, max_segment_size())`. A
 * heap-rooted build's default rx backend reports `config_t::kRxMaxSegment` the same way, so
 * this is the path a frame above that capacity takes on a WebSocket link.
 */
void test_header_above_receive_capacity_fails_the_connection() {
    std::printf("ws server — a header above the rx backend's capacity fails the connection:\n");
    std::vector<std::byte> slab(4u * (1024u + 512u));
    tr::mem::pool_t pool(slab, /*slot_payload=*/1024);
    frame_sink_t sink;
    tr::net::ws_server_transport_t server(0, {.memory = {.rx = &pool}, .max_frame = 1u << 20});
    check(server.effective_max_frame() == pool.max_segment_size(), "the pool bounds the cap");
    server.set_receiver(sink);
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");

    const std::vector<std::byte> header =
        masked_client_header(ws::opcode_t::BINARY, pool.max_segment_size() + 1);
    check(write_bytes(cfd, header), "a header declaring one byte above the capacity was written");
    check(wait_until([&] { return server.drop_stats().dropped_rx == 1; }, 2s),
          "dropped_rx ticked exactly once");
    check(server.drop_stats().malformed_rx == 0, "and nothing was counted as malformed");
    check(server.stats().rx_dropped_oversize == 1, "the over-cap close is counted");
    check(sink.count() == 0, "nothing was delivered");
    check(ends_with_close(cfd, ws::kCloseMessageTooBig), "the server closed it with 1009");
    ::close(cfd);
}

/**
 * @brief Fragments are classified by the same two limits (#3534): a message whose cost passes
 *        the backend's capacity but not `max_frame` is `dropped_rx`, and closes with 1009.
 */
void test_fragments_above_receive_capacity_are_backpressure() {
    std::printf("ws server — fragments summing past the rx backend's capacity alone:\n");
    std::vector<std::byte> slab(8u * (1024u + 512u));
    tr::mem::pool_t pool(slab, /*slot_payload=*/1024);
    frame_sink_t sink;
    tr::net::ws_server_transport_t server(0, {.memory = {.rx = &pool}, .max_frame = 1u << 20});
    server.set_receiver(sink);
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");
    // The first fragment fits with its own cost; the second takes the total past 1 KiB.
    const std::vector<std::byte> half(600, std::byte{0x2D});
    check(write_bytes(cfd, masked_client_frame(ws::opcode_t::BINARY, half, /*fin=*/false)) &&
              write_bytes(cfd, masked_client_frame(ws::opcode_t::CONT, half, /*fin=*/true)),
          "two fragments written");
    check(ends_with_close(cfd, ws::kCloseMessageTooBig), "closed with 1009");
    check(server.stats().rx_dropped_oversize == 1 && server.drop_stats().dropped_rx == 1 &&
              server.drop_stats().malformed_rx == 0,
          "counted as over the cap and as backpressure, not as malformed");
    check(sink.count() == 0, "nothing was delivered");
    ::close(cfd);
}

/** @brief A protocol breach on a served session is `malformed_rx` alone and closes with 1002:
 *         a reserved opcode, and a control frame over 125 bytes (#3534). */
void test_protocol_breach_is_not_oversize() {
    std::printf("ws server — a protocol breach closes with 1002, not counted as oversize:\n");
    const struct {
        const char* what;
        ws::opcode_t op;
        std::uint64_t len;
    } cases[] = {{"a reserved opcode", static_cast<ws::opcode_t>(0x3), 0},
                 {"a PING over 125 bytes", ws::opcode_t::PING, 126},
                 {"a PING over 125 bytes and over the cap", ws::opcode_t::PING, 1u << 20}};
    for (const auto& k : cases) {
        std::printf("  %s\n", k.what);
        tr::net::ws_server_transport_t server(0, {.max_frame = 4096});
        const int cfd = tcp_connect(server.local_port());
        check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");
        check(write_bytes(cfd, masked_client_header(k.op, k.len)), "the header was written");
        check(ends_with_close(cfd, ws::kCloseProtocolError), "closed with 1002");
        check(server.drop_stats().malformed_rx == 1 && server.drop_stats().dropped_rx == 0,
              "malformed_rx ticked once, and nothing else");
        check(server.stats().rx_dropped_oversize == 0, "rx_dropped_oversize did not move");
        ::close(cfd);
    }
}

/**
 * @brief A refusal from the injected backend is BACKPRESSURE: the message is shed, the
 *        counter ticks, and the connection survives to carry the next one.
 *
 * The pool hands out four 4 KiB slots. A fragmented message whose links outlast the pool
 * makes `over_bytes` answer `nullopt` mid-reassembly — the ADR-0042 §2 refusal channel. That
 * must not look like a protocol violation, and must not cost the link.
 */
void test_backend_exhaustion_is_counted_backpressure() {
    std::printf("ws server — RX-backend exhaustion sheds the message, keeps the link:\n");
    // Four slots of 4 KiB each: the cap is the slot payload, so a five-fragment message of
    // 512-byte pieces stays legal on total length while outrunning the slot count.
    std::vector<std::byte> slab(4u * (4096u + 512u));
    tr::mem::pool_t pool(slab, /*slot_payload=*/4096);
    // Read the slot count ONCE, here, while this is the only thread that can touch the pool:
    // `pool_t` declares "single-threaded reclamation" and from the line below the recv thread
    // owns it, so the loop bound must not re-query it.
    const std::size_t slots = pool.capacity();
    check(slots >= 4, "the pool carved at least four slots");

    // Both the sink and the POOL are declared before the transport, so both outlive it:
    // the recv thread allocates from `pool` and delivers to `sink` right up until the
    // destructor joins it.
    frame_sink_t sink;
    tr::net::ws_server_transport_t server(0, {.memory = {.rx = &pool}});
    server.set_receiver(sink);
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    const std::vector<std::byte> piece(512, std::byte{0x11});
    check(write_bytes(cfd, masked_client_frame(ws::opcode_t::BINARY, piece, /*fin=*/false)),
          "fragment 1 written");
    for (std::size_t i = 1; i < slots + 1; ++i)
        check(write_bytes(cfd, masked_client_frame(ws::opcode_t::CONT, piece, /*fin=*/false)),
              "another fragment written");

    check(wait_until([&] { return server.drop_stats().dropped_rx >= 1; }, 3s),
          "the exhausted pool showed up as dropped_rx");
    check(server.drop_stats().malformed_rx == 0, "and NOT as a protocol violation");

    // The link is still usable: a PING must still be answered.
    check(write_bytes(cfd, masked_client_frame(ws::opcode_t::PING,
                                               std::span<const std::byte>(piece.data(), 4))),
          "a PING was written after the drop");
    auto pong = read_until(cfd, [](const std::vector<std::byte>& b) { return b.size() >= 6; }, 2s);
    const auto dec = ws::decode_frame(pong);
    check(dec.has_value() && dec->first.op == ws::opcode_t::PONG,
          "the connection survived the exhaustion and answered it");
    ::close(cfd);
}

/** @brief A source over @p upstream that refuses, while armed, every block of exactly
 *         @ref refused_bytes (one request shape, so the refusal lands on one draw), or every
 *         block of at least @ref refused_from. */
struct refuse_size_source_t final : tr::mem::block_source_t {
    explicit refuse_size_source_t(tr::mem::block_source_t& upstream) noexcept
        : block_source_t("refuse-size"), up(&upstream) {}
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (armed.load() && (bytes == refused_bytes || bytes >= refused_from)) {
            refusals.fetch_add(1);
            return nullptr;
        }
        return up->try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        up->release(p, bytes, align);
    }
    tr::mem::block_source_t* up;          /**< @brief Where the granted blocks come from. */
    std::size_t refused_bytes = 0;        /**< @brief The one request size refused. */
    std::size_t refused_from = SIZE_MAX;  /**< @brief Every request this size or wider. */
    std::atomic<bool> armed{false};       /**< @brief Whether the refusal is live. */
    std::atomic<std::size_t> refusals{0}; /**< @brief Requests refused so far. */
};

/**
 * @brief The delivered rope's link table comes from the rx source (#2284), and its refusal
 *        there is backpressure: the message is shed as `dropped_rx`, the link survives.
 *
 * A three-fragment message is delivered as a three-link rope, whose table is one block of
 * exactly three views. The fragment chain grows in blocks of eight or more, and every
 * segment is far larger, so refusing that one size refuses only the rope's table.
 */
void test_delivered_rope_table_comes_from_the_rx_source() {
    std::printf("ws server — the delivered rope's link table is drawn from the rx source:\n");
    std::vector<std::byte> slab(1u << 20);
    tr::mem::bump_source_t bump(slab, tr::mem::null_source());
    refuse_size_source_t gate(bump);
    gate.refused_bytes = 3 * sizeof(tr::view::view_t);
    tr::mem::source_backend_t rx(gate);
    counting_sink_t sink;
    tr::net::ws_server_transport_t server(0, {.memory = {.rx = &rx}});
    server.set_receiver(sink);
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    const std::vector<std::byte> piece(512, std::byte{0x44});
    std::vector<std::byte> wire = masked_client_frame(ws::opcode_t::BINARY, piece, false);
    for (std::size_t i = 1; i < 3; ++i) {
        const std::vector<std::byte> f =
            masked_client_frame(ws::opcode_t::CONT, piece, /*fin=*/i + 1 == 3);
        wire.insert(wire.end(), f.begin(), f.end());
    }

    gate.armed.store(true);
    check(write_bytes(cfd, wire), "a three-fragment message written");
    check(wait_until([&] { return server.drop_stats().dropped_rx == 1; }, 2s),
          "the refused link table shed the message as dropped_rx");
    check(gate.refusals.load() >= 1, "... and the refusal came through the rx source");
    check(sink.messages.load() == 0 && server.drop_stats().malformed_rx == 0,
          "nothing was delivered, and nothing is malformed");

    gate.armed.store(false);
    check(write_bytes(cfd, wire), "the same message written again");
    check(wait_until([&] { return sink.messages.load() == 1; }, 2s),
          "the link survived: with room, the message is delivered");
    check(sink.bytes.load() == 3 * piece.size(), "... whole");
    ::close(cfd);
}

/** @brief A peer-named span sink that counts messages; the peer handle is not the claim. */
struct counting_peer_sink_t {
    counting_sink_t* inner; /**< @brief Where the count lands. */
    /** @brief The peer receiver callable. */
    void operator()(tr::net::peer_handle_t, std::span<const std::byte> f) const { (*inner)(f); }
};

/**
 * @brief A span-only sink whose fragmented message the rx source refuses to materialize is a
 *        counted `dropped_rx` (#2504), on the flat tier and the peer-named tier alike.
 *
 * A three-fragment message reaches a span sink as one materialized block of all three
 * pieces, the only draw that wide: every segment holds one piece and every table is a few
 * views. Refusing that width refuses only the materialize. `receiver_slot_t::deliver_rope`
 * used to drop that message and move no counter.
 */
void test_refused_materialize_is_counted(bool peer_named) {
    std::printf("ws server (%s) — a refused span-sink materialize is dropped_rx (#2504):\n",
                peer_named ? "peer-named" : "flat");
    constexpr std::size_t kPiece = 512;
    std::vector<std::byte> slab(1u << 20);
    tr::mem::bump_source_t bump(slab, tr::mem::null_source());
    refuse_size_source_t gate(bump);
    gate.refused_from = 3 * kPiece;
    tr::mem::source_backend_t rx(gate);
    counting_sink_t sink;
    counting_peer_sink_t peer_sink{&sink};
    tr::net::ws_server_transport_t server(0, {.memory = {.rx = &rx}, .peer_named = peer_named});
    if (server.bus() != nullptr)
        server.bus()->set_peer_receiver(peer_sink);
    else
        server.set_receiver(sink);
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    const std::vector<std::byte> piece(kPiece, std::byte{0x55});
    std::vector<std::byte> wire = masked_client_frame(ws::opcode_t::BINARY, piece, false);
    for (std::size_t i = 1; i < 3; ++i) {
        const std::vector<std::byte> f =
            masked_client_frame(ws::opcode_t::CONT, piece, /*fin=*/i + 1 == 3);
        wire.insert(wire.end(), f.begin(), f.end());
    }

    gate.armed.store(true);
    check(write_bytes(cfd, wire), "a three-fragment message written");
    check(wait_until([&] { return server.drop_stats().dropped_rx == 1; }, 2s),
          "the refused materialize shed the message as dropped_rx");
    check(gate.refusals.load() >= 1, "... the refusal came through the rx source");
    check(sink.messages.load() == 0 && server.drop_stats().malformed_rx == 0,
          "... nothing was delivered, and nothing is malformed");

    gate.armed.store(false);
    check(write_bytes(cfd, wire), "the same message written again");
    check(wait_until([&] { return sink.messages.load() == 1; }, 2s),
          "with room, the message is delivered whole");
    check(sink.bytes.load() == 3 * kPiece && server.drop_stats().dropped_rx == 1,
          "... byte-exact in length, and no further drop counted");
    ::close(cfd);
}

// ---------------------------------------------------------------------------
// The DIAL half — a server we chose to dial is no more trusted than one that dialled us
// ---------------------------------------------------------------------------

/** @brief Accept one client, complete the server side of the RFC 6455 handshake, then send
 *         a frame header declaring @p declared_len and dribble body bytes at it.
 *  @return Whether the client's last word was one masked CLOSE with 1009. */
bool hostile_ws_server(int lfd, std::uint64_t declared_len) {
    const int cfd = ::accept(lfd, nullptr, nullptr);
    if (cfd < 0) return false;
    const auto req = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            return std::string_view(reinterpret_cast<const char*>(b.data()), b.size())
                       .find("\r\n\r\n") != std::string_view::npos;
        },
        2s);
    const std::string_view text(reinterpret_cast<const char*>(req.data()), req.size());
    const std::size_t kpos = text.find("Sec-WebSocket-Key: ");
    if (kpos == std::string_view::npos) {
        ::close(cfd);
        return false;
    }
    const std::size_t vstart = kpos + std::string_view("Sec-WebSocket-Key: ").size();
    const std::string key(text.substr(vstart, text.find("\r\n", vstart) - vstart));

    std::string resp =
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: ";
    resp += ws::accept_key(key);
    resp += "\r\n\r\n";
    (void)write_bytes(cfd, std::span<const std::byte>(
                               reinterpret_cast<const std::byte*>(resp.data()), resp.size()));

    // No pause here. This used to sleep 100 ms so the 101 landed in its own TCP segment,
    // because the client's handshake dropped whatever followed the CRLFCRLF in the same
    // `recv` and the case would then pass or fail on segment boundaries rather than on the
    // bound it tests. That defect is fixed (#1020 — the handshake hands the pipelined bytes
    // to the recv loop), so the mask is gone and this case now runs against BOTH segment
    // layouts: the frame header is free to coalesce with the 101.

    // A SERVER frame is unmasked (RFC 6455 §5.1): FIN|BINARY, the 64-bit length marker,
    // then the declared length — and then nothing like that many bytes.
    std::vector<std::byte> header;
    header.push_back(static_cast<std::byte>(0x80u | 0x2u));
    header.push_back(static_cast<std::byte>(127u));
    for (int i = 7; i >= 0; --i)
        header.push_back(static_cast<std::byte>((declared_len >> (i * 8)) & 0xFFu));
    if (write_bytes(cfd, header)) {
        const std::vector<std::byte> body(64u * 1024u, std::byte{0x33});
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline)
            if (!write_bytes(cfd, body)) break;
    }
    const auto end = read_until(cfd, [](const std::vector<std::byte>&) { return false; }, 2s);
    ::close(cfd);
    return end.size() == 8 && end[0] == std::byte{0x88} && end[1] == std::byte{0x82} &&
           (end[6] ^ end[2]) == std::byte{0x03} && (end[7] ^ end[3]) == std::byte{0xF1};
}

/** @brief The client refuses an over-cap declared length from the server it dialled, tells it
 *         1009, and counts it by the limit it passed (#3534): 1 TiB is over `max_frame`, and with
 *         @p pooled a length within `max_frame` is over the rx backend's 1 KiB segments. */
void test_client_refuses_an_oversize_server_frame(bool pooled) {
    std::printf("ws client — a hostile server's %s frame is refused and counted:\n",
                pooled ? "over-capacity" : "1 TiB");
    std::vector<std::byte> slab(4u * (1024u + 512u));
    tr::mem::pool_t pool(slab, /*slot_payload=*/1024);
    const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    check(lfd >= 0, "raw listener created");
    const int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local.sin_port = 0;
    check(::bind(lfd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0, "listener bound");
    check(::listen(lfd, 1) == 0, "listener listening");
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    ::getsockname(lfd, reinterpret_cast<sockaddr*>(&bound), &blen);

    bool told = false;
    std::thread hostile([&] {
        told = hostile_ws_server(lfd, pooled ? std::uint64_t{2048} : std::uint64_t{1} << 40);
    });

    tr::net::ws_client_config_t cfg{.max_frame = kSmallCap};
    if (pooled) cfg.memory.rx = &pool;
    tr::net::ws_client_transport_t client("127.0.0.1", ntohs(bound.sin_port), cfg);
    check(client.ok(), "the client dialled");
    client.start_receiving();
    const auto counted = [&] {
        const auto d = client.drop_stats();
        return d.malformed_rx == (pooled ? 0 : 1) && d.dropped_rx == (pooled ? 1 : 0);
    };
    check(wait_until(counted, 5s), pooled ? "the client counted it as backpressure, alone"
                                          : "the client counted it as malformed, alone");

    hostile.join();
    check(told, "and sent a masked CLOSE with 1009");
    ::close(lfd);
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    std::printf("#872 — WS RX is bounded by the injected backend + max_frame seam\n");
    // The two RSS-measured cases run FIRST: `ru_maxrss` is a process-wide high-water mark,
    // so anything that allocated before them would mask the growth they exist to detect.
    test_oversize_declared_length_is_refused_and_bounded();
    test_partial_frame_under_the_cap_is_held_then_delivered();
    test_the_cap_is_the_configured_one();
    test_fragments_cannot_walk_past_the_cap();
    test_tiny_fragments_are_charged_their_segment();
    test_assembly_draws_no_heap_per_fragment();
    test_effective_cap_is_the_min_of_the_two_seams();
    test_header_above_receive_capacity_fails_the_connection();
    test_fragments_above_receive_capacity_are_backpressure();
    test_protocol_breach_is_not_oversize();
    test_backend_exhaustion_is_counted_backpressure();
    test_delivered_rope_table_comes_from_the_rx_source();
    test_refused_materialize_is_counted(false);
    test_refused_materialize_is_counted(true);
    test_client_refuses_an_oversize_server_frame(false);
    test_client_refuses_an_oversize_server_frame(true);
    return tr::testing::summary("ws_rx_bound");
}
