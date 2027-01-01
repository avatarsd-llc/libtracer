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
 * until the listener has one, inside a bounded number of tries. Both links are driven on the
 * test's own thread (#3489).
 */
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <span>

#include "libtracer/udp/transport_udp.hpp"
#include "pumped_io.hpp"

namespace {

/** @brief What the listener received. */
struct sink_t {
    int frames = 0;      /**< @brief Datagrams delivered. */
    bool intact = false; /**< @brief Whether the last one carried the sent bytes. */
};

/** @brief The frame the dialler sends. */
constexpr std::array<std::byte, 4> kFrame{std::byte{0x10}, std::byte{0x20}, std::byte{0x30},
                                          std::byte{0x40}};

/** @brief The listener's receiver: count the datagram and compare its bytes. */
void on_frame(void* ctx, std::span<const std::byte> frame) {
    auto& sink = *static_cast<sink_t*>(ctx);
    sink.intact =
        frame.size() == kFrame.size() && std::equal(frame.begin(), frame.end(), kFrame.begin());
    ++sink.frames;
}

}  // namespace

int main() {
    sink_t sink;
    tr::net::wait_module_t io;
    tr::net::udp_transport_t listener(0, {}, 0, {.wait = &io});
    listener.set_receiver(&on_frame, &sink);
    tr::net::udp_transport_t dialler(0, "127.0.0.1", listener.local_port(), {.wait = &io});
    if (!listener.ok() || !dialler.ok()) {
        std::puts("FAIL a udp link did not come up");
        return 1;
    }
    for (int i = 0; i < 200 && sink.frames == 0; ++i) {
        dialler.send(std::span<const std::byte>(kFrame));
        (void)tr::testing::pump(
            io, [&] { return sink.frames != 0; }, std::chrono::milliseconds(10));
    }
    const bool ok = sink.frames > 0 && sink.intact;
    std::printf("%s the udp module carries a datagram on its own\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
