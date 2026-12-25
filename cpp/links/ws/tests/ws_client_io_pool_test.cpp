/**
 * @file
 * @brief The WebSocket client on a chip-shaped build (#3093): the link I/O pool, its frame
 *        bound and its chained frames, on a host.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Built against a fragment (cpp/links/ws/tests/CMakeLists.txt) that binds what the ESP-IDF
 * component binds on a chip: the static arena with a link I/O pool carved off it, so
 * `tr::net::kEgressChunked` holds and a frame is laid out in whole `kEgressBlockBytes` blocks,
 * and `kWsClientMaxFrame` = @ref kBound. It checks that:
 *  - a client frame one byte over the bound is refused before anything is drawn from the
 *    link's `memory.io`, and counted in `dropped_tx`;
 *  - a frame at the bound is drawn as three whole blocks of one size, sent as one gather and
 *    received whole;
 *  - a chained frame gathers its blocks in order, a write resumed at any offset (across a block
 *    boundary too) starts at that byte, and its last release returns every block;
 *  - a chained frame whose source refuses a block part-way returns every block it drew;
 *  - `tr::mem::io_source()` carves exactly its derived total (`kLinkIoBytes`) and refuses,
 *    counted, past it;
 *  - client frames whose sizes drift through every class from 64 to 1,024 B at full control-lane
 *    depth never carve past a pool of the derived total, and every draw past it is refused and
 *    counted;
 *  - on a pool of the client's default share, a burst of 8 small masked frames queued behind a
 *    peer that reads nothing, then a frame at the default bound, is taken whole with no
 *    refusal, and the peer gets every byte in order once it reads.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <new>
#include <span>
#include <thread>
#include <vector>

#include "libtracer/common/egress.hpp"
#include "libtracer/core/mem_arena.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/mem_source_backend.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "test_support.hpp"

namespace {

using tr::net::egress_frame_t;
using tr::net::kEgressBlockBytes;
using tr::testing::check;

/** @brief The bound the fixture fragment binds: past two blocks, so a frame at it takes three. */
constexpr std::size_t kBound = 5000;
static_assert(tr::net::kWsClientMaxFrame == kBound, "built against the fixture fragment");
static_assert(tr::net::kEgressChunked && kEgressBlockBytes == 2048,
              "the fixture's pool lays frames out in 2 KiB blocks");

/** @brief A heap-backed source that counts its draws, records their sizes and can refuse. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : block_source_t("ws_client_io_pool_test") {}
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (refuse_after.load() == 0) return nullptr;
        refuse_after.fetch_sub(1);
        draws.fetch_add(1);
        if (bytes == kEgressBlockBytes) whole.fetch_add(1);
        live.fetch_add(1);
        return ::operator new(bytes, std::align_val_t{align}, std::nothrow);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        live.fetch_sub(1);
        ::operator delete(p, bytes, std::align_val_t{align});
    }
    std::atomic<int> draws{0};              /**< @brief Blocks ever drawn. */
    std::atomic<int> whole{0};              /**< @brief Of those, whole blocks. */
    std::atomic<int> live{0};               /**< @brief Blocks out. */
    std::atomic<int> refuse_after{1 << 30}; /**< @brief Draws still served. */
};

/** @brief Byte @p i of the test pattern: no period that a block boundary could hide. */
[[nodiscard]] std::byte pattern(std::size_t i) {
    return static_cast<std::byte>((i * 7u + i / 251u) & 0xFFu);
}

/** @brief What the server received: the last frame's bytes, and how many frames. */
struct sink_t {
    std::mutex m;                       /**< @brief Guards @ref last. */
    std::vector<std::byte> last;        /**< @brief The last frame. */
    std::atomic<std::size_t> frames{0}; /**< @brief Frames received. */
    void operator()(std::span<const std::byte> f) {
        {
            const std::lock_guard<std::mutex> lock(m);
            last.assign(f.begin(), f.end());
        }
        frames.fetch_add(1);
    }
};

/** @brief The bytes a frame's spans from @p off gather, in order. */
[[nodiscard]] std::vector<std::byte> gather(const egress_frame_t& f, std::size_t off) {
    std::vector<std::span<const std::byte>> spans(f.span_count());
    std::vector<std::byte> out;
    for (std::size_t i = 0, k = f.spans_from(off, spans.data()); i < k; ++i)
        out.insert(out.end(), spans[i].begin(), spans[i].end());
    return out;
}

/** @brief A chained frame gathers in order, resumes at any offset and returns every block. */
void chain_order_and_resume() {
    counting_source_t src;
    constexpr std::size_t kBytes = 5000;
    egress_frame_t* const f =
        egress_frame_t::make_chunked(src, kBytes, [](std::span<std::byte> out, std::size_t at) {
            for (std::size_t i = 0; i < out.size(); ++i) out[i] = pattern(at + i);
        });
    check(f != nullptr && src.draws.load() == 3 && f->span_count() == 3 && f->size() == kBytes,
          "chain: 5,000 bytes take three whole blocks, one span each");
    if (f == nullptr) return;
    // The first block holds kFirst bytes and the second kFirst + kSecond: resume on, before and
    // after each boundary, and at the ends.
    constexpr std::size_t kFirst = kEgressBlockBytes - sizeof(egress_frame_t);
    constexpr std::size_t kSecond = kEgressBlockBytes - sizeof(tr::net::detail::egress_chunk_t);
    bool ok = true;
    for (const std::size_t off : {std::size_t{0}, kFirst - 1, kFirst, kFirst + 1,
                                  kFirst + kSecond - 1, kFirst + kSecond, kBytes - 1}) {
        const std::vector<std::byte> got = gather(*f, off);
        bool same = got.size() == kBytes - off;
        for (std::size_t i = 0; same && i < got.size(); ++i) same = got[i] == pattern(off + i);
        ok = ok && same;
    }
    check(ok, "chain: the gather is in order, and a resumed write starts at its byte");
    egress_frame_t::release(f);
    check(src.live.load() == 0, "chain: the last release returns every block");
}

/** @brief Poll @p done for up to 10 s. */
template <class Done>
bool eventually(Done done) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done()) {
        if (std::chrono::steady_clock::now() >= until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

/** @brief A chained frame whose source refuses its third block returns the two it drew. */
void refused_part_way() {
    counting_source_t src;
    src.refuse_after.store(2);
    egress_frame_t* const f =
        egress_frame_t::make_chunked(src, 5000, [](std::span<std::byte>, std::size_t) {});
    check(f == nullptr && src.draws.load() == 2 && src.live.load() == 0,
          "refused part-way: no frame, and both blocks drawn went back");
}

/**
 * @brief A peer socket that takes at most `room` bytes now and records what it took: the
 *        stalled-reader half of the burst case.
 */
struct fake_sock_t {
    std::size_t room = 0;       /**< @brief Bytes it still takes. */
    std::vector<std::byte> got; /**< @brief Everything it took, in order. */
    tr::net::egress_step_t write(const egress_frame_t& f, std::size_t off) {
        std::vector<std::span<const std::byte>> spans(f.span_count());
        tr::net::egress_step_t step;
        for (std::size_t i = 0, k = f.spans_from(off, spans.data()); i < k; ++i) {
            const std::size_t n = std::min(spans[i].size(), room);
            got.insert(got.end(), spans[i].begin(),
                       spans[i].begin() + static_cast<std::ptrdiff_t>(n));
            room -= n;
            step.moved += n;
            if (n < spans[i].size()) {
                step.held = true;
                break;
            }
        }
        return step;
    }
};

/** @brief The ESP-IDF default client bound (Kconfig `LIBTRACER_WS_CLIENT_MAX_FRAME`). */
constexpr std::size_t kDefaultBound = 4056;

/** @brief Whole blocks a masked client frame of @p payload bytes takes on this build. */
constexpr std::size_t blocks_for(std::size_t payload) {
    std::size_t bytes = tr::net::ws::detail::client_frame_bytes(payload);
    std::size_t n = 1;
    bytes -= std::min(bytes, kEgressBlockBytes - sizeof(egress_frame_t));
    while (bytes > 0) {
        bytes -= std::min(bytes, kEgressBlockBytes - sizeof(tr::net::detail::egress_chunk_t));
        ++n;
    }
    return n;
}

/** @brief The client's default share on this build, as the ESP-IDF component derives it: its
 *         link kind's 2,048 B plus the whole blocks one default-bound frame takes. */
constexpr std::size_t kShare = 2048 + blocks_for(kDefaultBound) * kEgressBlockBytes;

/** @brief The share's region and the pool over it: the link I/O pool's power-of-two classes. */
alignas(64) std::array<std::byte, kShare> g_share{};
constexpr std::size_t kShareClasses[] = {64, 128, 256, 512, 1024, 2048};

/**
 * @brief The client_burst shape (#3225) against the client's default share: 8 x 64 B frames
 *        queued back to back while the peer reads nothing, then a 4,056 B frame, all on the
 *        control lane a client send rides. Every frame is built as the client builds it
 *        (`make_chunked` over `put_client_frame_at`), from a pool of exactly that share.
 */
void burst_on_the_default_share() {
    tr::mem::arena_t<tr::graph::guard_t> arena{std::span<std::byte>(g_share)};
    std::array<void*, 6> heads{};
    tr::mem::arena_pool_t<tr::graph::guard_t, 6> pool(
        "share", std::span<const std::size_t, 6>(kShareClasses), std::span<void*, 6>(heads), arena);
    std::vector<std::byte> want;
    std::uint32_t shed = 0;
    fake_sock_t sock;  // reads nothing until the whole burst is queued
    {
        tr::net::egress_t eg(pool);
        tr::net::egress_peer_t p;
        eg.open(p);
        const auto send = [&](std::size_t payload, std::uint32_t key) {
            std::vector<std::byte> bytes(payload);
            for (std::size_t i = 0; i < payload; ++i) bytes[i] = pattern(i + key);
            const std::span<const std::byte> one[1] = {bytes};
            const std::size_t total = tr::net::ws::detail::client_frame_bytes(payload);
            const std::size_t at = want.size();
            want.resize(at + total);
            tr::net::ws::detail::put_client_frame_at(std::span<std::byte>(want).subspan(at, total),
                                                     0, tr::net::ws::opcode_t::BINARY, one, key,
                                                     true);
            tr::net::egress_once_t once([&] {
                return egress_frame_t::make_chunked(
                    pool, total, [&](std::span<std::byte> out, std::size_t from) {
                        tr::net::ws::detail::put_client_frame_at(
                            out, from, tr::net::ws::opcode_t::BINARY, one, key, true);
                    });
            });
            const tr::net::egress_result_t r = eg.send(
                p, {}, once,
                [&] {
                    const egress_frame_t* const f = once();
                    if (f == nullptr) return tr::net::egress_step_t{0, false, true};
                    return sock.write(*f, 0);
                },
                [&](const egress_frame_t& f, std::size_t off) { return sock.write(f, off); },
                [] {});
            shed += r.shed;
        };
        for (std::uint32_t i = 0; i < 8; ++i) send(64, 0x01020304u + i);
        send(kDefaultBound, 0x0A0B0C0Du);
        sock.room = SIZE_MAX;  // the peer reads again
        const tr::net::egress_result_t r = eg.flush(
            p, [&](const egress_frame_t& f, std::size_t off) { return sock.write(f, off); }, [] {});
        shed += r.shed;
        eg.close(p);
    }
    std::printf("  share %zu B: pool peak %zu B, %zu refused\n", kShare, pool.stats().peak,
                pool.stats().refused);
    check(shed == 0 && pool.stats().refused == 0,
          "burst on the default share: no frame shed and no block refused");
    check(sock.got == want, "burst on the default share: every byte arrives, in order");
    check(pool.stats().in_use == 0, "burst on the default share: every block went back");
}

/** @brief The largest client payload whose single-block frame lands in class @p cls. */
std::size_t payload_for_class(std::size_t cls) {
    std::size_t p = cls;
    while (p > 0 && sizeof(egress_frame_t) + tr::net::ws::detail::client_frame_bytes(p) > cls) --p;
    return p;
}

/**
 * @brief The drifting-size worst case on a pool of the derived total: round after round, 12
 *        client frames (the control lane's 11 plus the one on the wire) of one class, queued
 *        while the peer reads nothing, then drained, the class stepping 64, 128, ... 1,024 B
 *        and around again. Each class keeps what it carved, so the carve climbs to the pool's
 *        total and no further: draws past it are refused, and counted as shed frames.
 */
void drift_never_carves_past_the_total() {
    tr::mem::arena_t<tr::graph::guard_t> arena{std::span<std::byte>(g_share)};
    std::array<void*, 6> heads{};
    tr::mem::arena_pool_t<tr::graph::guard_t, 6> pool(
        "drift", std::span<const std::size_t, 6>(kShareClasses), std::span<void*, 6>(heads), arena);
    std::uint32_t shed = 0;
    bool within = true;
    {
        tr::net::egress_t eg(pool);
        tr::net::egress_peer_t p;
        eg.open(p);
        fake_sock_t sock;
        for (int lap = 0; lap < 2; ++lap) {
            for (const std::size_t cls : {64u, 128u, 256u, 512u, 1024u}) {
                const std::size_t payload = payload_for_class(cls);
                const std::vector<std::byte> bytes(payload, std::byte{0x3C});
                const std::span<const std::byte> one[1] = {bytes};
                const std::size_t total = tr::net::ws::detail::client_frame_bytes(payload);
                sock.room = 0;
                for (std::uint16_t i = 0; i <= tr::net::kEgressControlDepth; ++i) {
                    tr::net::egress_once_t once([&] {
                        return egress_frame_t::make_chunked(
                            pool, total, [&](std::span<std::byte> out, std::size_t from) {
                                tr::net::ws::detail::put_client_frame_at(
                                    out, from, tr::net::ws::opcode_t::BINARY, one, i, true);
                            });
                    });
                    shed += eg.send(
                                  p, {}, once,
                                  [&] {
                                      const egress_frame_t* const f = once();
                                      if (f == nullptr)
                                          return tr::net::egress_step_t{0, false, true};
                                      return sock.write(*f, 0);
                                  },
                                  [&](const egress_frame_t& f, std::size_t off) {
                                      return sock.write(f, off);
                                  },
                                  [] {})
                                .shed;
                    within = within && arena.used() <= kShare;
                }
                sock.room = SIZE_MAX;
                shed += eg.flush(
                              p,
                              [&](const egress_frame_t& f, std::size_t off) {
                                  return sock.write(f, off);
                              },
                              [] {})
                            .shed;
            }
        }
        eg.close(p);
    }
    std::printf("  drift on %zu B: carved %zu B, %zu refused, %u frames shed\n", kShare,
                arena.used(), pool.stats().refused, shed);
    check(within && arena.used() <= kShare, "drift: the carve never passes the pool's total");
    check(pool.stats().refused > 0 && shed > 0,
          "drift: draws past the total are refused, and counted as shed frames");
    check(pool.stats().in_use == 0, "drift: every block went back");
}

/** @brief `io_source()` carves exactly the derived total, `kLinkIoBytes`, and refuses past it. */
void io_source_carves_its_total() {
    tr::mem::block_source_t& io = tr::mem::io_source();
    std::vector<void*> blocks;
    for (void* b = io.try_alloc(64, 64); b != nullptr; b = io.try_alloc(64, 64))
        blocks.push_back(b);
    check(blocks.size() * 64 == tr::mem::kLinkIoBytes,
          "io_source: it carves exactly kLinkIoBytes in 64 B blocks");
    check(io.stats().refused == 1, "io_source: the draw past it is refused and counted");
    for (void* b : blocks) io.release(b, 64, 64);
    check(io.stats().in_use == 0, "io_source: every block went back");
}

/** @brief The client end to end against a server, each on an io source of its own, so neither
 *         draws from `io_source()`. */
void client_end_to_end() {
    counting_source_t io;         // outlives the client
    counting_source_t server_io;  // and the server
    sink_t sink;
    tr::mem::source_backend_t rx(tr::mem::heap_source());
    tr::net::ws_server_transport_t server(0, {.memory = {.rx = &rx, .io = &server_io}});
    check(server.ok(), "server listening");
    server.set_receiver(sink);
    tr::net::ws_client_transport_t client("127.0.0.1", server.local_port(),
                                          {.memory = {.io = &io}});
    client.start_receiving();
    check(client.ok() && tr::testing::wait_until_up(client), "client connected");
    if (!server.ok() || !client.link_up()) return;

    const std::vector<std::byte> over(kBound + 1, std::byte{0x5A});
    const int draws0 = io.draws.load();
    const auto dropped0 = client.drop_stats().dropped_tx;
    client.send(over);
    check(io.draws.load() == draws0, "over the bound: nothing is drawn");
    check(client.drop_stats().dropped_tx == dropped0 + 1, "over the bound: dropped_tx counts it");

    const int whole0 = io.whole.load();
    std::vector<std::byte> at(kBound);
    for (std::size_t i = 0; i < at.size(); ++i) at[i] = pattern(i);
    client.send(at);
    check(io.whole.load() - whole0 == 3, "at the bound: three whole blocks, one class");
    const bool one = eventually([&] { return sink.frames.load() == 1; });
    bool same = false;
    {
        const std::lock_guard<std::mutex> lock(sink.m);
        same = sink.last == at;
    }
    check(one && same, "at the bound: the server receives its bytes whole, and only it");
    check(client.drop_stats().dropped_tx == dropped0 + 1, "at the bound: nothing more is dropped");
}

}  // namespace

int main() {
    std::printf("ws client on a chip-shaped build (#3093), kWsClientMaxFrame = %zu:\n", kBound);
    chain_order_and_resume();
    refused_part_way();
    burst_on_the_default_share();
    drift_never_carves_past_the_total();
    client_end_to_end();
    // LAST, and the only case that touches the process-wide io_source(): it carves the whole
    // pool into its 64 B class, and the pool never gives a carved block back to the arena, so
    // after it every io_source() draw larger than 64 B is refused. Every other case draws from
    // a source of its own.
    io_source_carves_its_total();
    return tr::testing::summary("ws_client_io_pool");
}
