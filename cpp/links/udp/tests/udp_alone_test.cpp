/**
 * @file
 * @brief The udp module alone (#3254): a datagram sent by a dialling link reaches a listening
 *        one over the loopback interface, with no other link built or linked.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The program links `libtracer_udp` (and so the platform, links/common and core) and nothing
 * else, so a symbol the udp link needs from another link module, or from the library around the
 * modules, fails the link. A datagram can be lost even on loopback, so the sender repeats it
 * until the listener has one, inside a bounded number of tries.
 */
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <span>
#include <thread>

#include "libtracer/udp/transport_udp.hpp"
#include "own_thread_links.hpp"

namespace {

/** @brief What the listener received. */
struct sink_t {
    std::atomic<int> frames{0};      /**< @brief Datagrams delivered. */
    std::atomic<bool> intact{false}; /**< @brief Whether the last one carried the sent bytes. */
};

/** @brief The frame the dialler sends. */
constexpr std::array<std::byte, 4> kFrame{std::byte{0x10}, std::byte{0x20}, std::byte{0x30},
                                          std::byte{0x40}};

/** @brief The listener's receiver: count the datagram and compare its bytes. */
void on_frame(void* ctx, std::span<const std::byte> frame) {
    auto& sink = *static_cast<sink_t*>(ctx);
    sink.intact.store(frame.size() == kFrame.size() &&
                      std::equal(frame.begin(), frame.end(), kFrame.begin()));
    sink.frames.fetch_add(1);
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    sink_t sink;
    tr::net::udp_transport_t listener(0, {}, 0);
    listener.set_receiver(&on_frame, &sink);
    tr::net::udp_transport_t dialler(0, "127.0.0.1", listener.local_port());
    if (!listener.ok() || !dialler.ok()) {
        std::puts("FAIL a udp link did not come up");
        return 1;
    }
    for (int i = 0; i < 200 && sink.frames.load() == 0; ++i) {
        dialler.send(std::span<const std::byte>(kFrame));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const bool ok = sink.frames.load() > 0 && sink.intact.load();
    std::printf("%s the udp module carries a datagram on its own\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
