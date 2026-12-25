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
 *  - a chained frame whose source refuses a block part-way returns every block it drew.
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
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

/** @brief What the server received: each frame's size. */
struct sink_t {
    std::atomic<std::size_t> frames{0}; /**< @brief Frames received. */
    std::atomic<std::size_t> last{0};   /**< @brief The last one's size. */
    void operator()(std::span<const std::byte> f) {
        last.store(f.size());
        frames.fetch_add(1);
    }
};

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
    const std::vector<std::byte> at(kBound, std::byte{0xA5});
    client.send(at);
    check(io.whole.load() - whole0 == 3, "at the bound: three whole blocks, one class");
    check(eventually([&] { return sink.frames.load() == 1; }) && sink.last.load() == kBound,
          "at the bound: the server receives it whole, and only it");
    check(client.drop_stats().dropped_tx == dropped0 + 1, "at the bound: nothing more is dropped");
    return tr::testing::summary("ws_client_io_pool");
}
