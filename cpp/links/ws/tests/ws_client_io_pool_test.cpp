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
 *  - a chained frame whose source refuses a block part-way returns every block it drew.
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <new>
#include <span>
#include <thread>
#include <vector>

#include "libtracer/common/egress.hpp"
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

}  // namespace

int main() {
    std::printf("ws client on a chip-shaped build (#3093), kWsClientMaxFrame = %zu:\n", kBound);
    chain_order_and_resume();
    refused_part_way();
    counting_source_t io;  // outlives the client
    sink_t sink;
    tr::mem::source_backend_t rx(tr::mem::heap_source());
    tr::net::ws_server_transport_t server(0, {.memory = {.rx = &rx}});
    check(server.ok(), "server listening");
    server.set_receiver(sink);
    tr::net::ws_client_transport_t client("127.0.0.1", server.local_port(),
                                          {.memory = {.io = &io}});
    client.start_receiving();
    check(client.ok() && tr::testing::wait_until_up(client), "client connected");
    if (!server.ok() || !client.link_up()) return tr::testing::summary("ws_client_io_pool");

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
    return tr::testing::summary("ws_client_io_pool");
}
