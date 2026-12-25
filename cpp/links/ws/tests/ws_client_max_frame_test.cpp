/**
 * @file
 * @brief The WebSocket client's frame bound (#3093): built against a fragment that binds
 *        `kWsClientMaxFrame` to @ref kBound, a client frame one byte over it is refused before
 *        anything is drawn from the link's `memory.io` and counted in `dropped_tx`, and a frame
 *        at the bound is drawn, sent and received whole.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <new>
#include <span>
#include <thread>
#include <vector>

#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/mem_source_backend.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;

/** @brief The bound the fixture fragment binds (cpp/links/ws/tests/CMakeLists.txt). */
constexpr std::size_t kBound = 256;
static_assert(tr::net::kWsClientMaxFrame == kBound, "built against the fixture fragment");

/** @brief A heap-backed source that counts its draws. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : block_source_t("ws_client_max_frame_test") {}
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        draws.fetch_add(1, std::memory_order_relaxed);
        return ::operator new(bytes, std::align_val_t{align}, std::nothrow);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        ::operator delete(p, bytes, std::align_val_t{align});
    }
    std::atomic<int> draws{0}; /**< @brief Blocks ever drawn. */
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

}  // namespace

int main() {
    std::printf("ws client frame bound (#3093), kWsClientMaxFrame = %zu:\n", kBound);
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
    if (!server.ok() || !client.link_up()) return tr::testing::summary("ws_client_max_frame");

    const std::vector<std::byte> over(kBound + 1, std::byte{0x5A});
    const int draws0 = io.draws.load();
    const auto dropped0 = client.drop_stats().dropped_tx;
    client.send(over);
    check(io.draws.load() == draws0, "over the bound: nothing is drawn");
    check(client.drop_stats().dropped_tx == dropped0 + 1, "over the bound: dropped_tx counts it");

    const std::vector<std::byte> at(kBound, std::byte{0xA5});
    client.send(at);
    check(io.draws.load() > draws0, "at the bound: the masked frame is drawn");
    check(eventually([&] { return sink.frames.load() == 1; }) && sink.last.load() == kBound,
          "at the bound: the server receives it whole, and only it");
    check(client.drop_stats().dropped_tx == dropped0 + 1, "at the bound: nothing more is dropped");
    return tr::testing::summary("ws_client_max_frame");
}
