/**
 * @file
 * @brief A SocketCAN write never waits (#2252): with the socket's send buffer full, `write_raw`
 *        returns at once and the frame is dropped, counted.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * No CAN interface is needed, and a virtual one could not show it: vcan takes every frame at
 * once. The five calls the link opens its socket with are wrapped at link time to hand it one end
 * of a datagram socketpair nobody reads, which is a socket that stays full.
 */

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "libtracer/can/transport_can.hpp"
#include "libtracer/platform/wait.hpp"
#include "test_support.hpp"

namespace {
int g_far = -1; /**< @brief The end nobody reads until the test does. */
}

extern "C" {
/** @brief The CAN socket the link asks for: a datagram pair's end with a small send buffer. */
int __wrap_socket(int, int, int) {
    int sv[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) return -1;
    const int small = 4096;
    (void)::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    g_far = sv[1];
    return sv[0];
}
/** @brief The interface lookup and the bind succeed; the pair needs neither. */
int __wrap_ioctl(int, unsigned long, ...) { return 0; }
int __wrap_bind(int, const sockaddr*, socklen_t) { return 0; }
}

int main() {
    using tr::testing::check;
    std::printf("SocketCAN: a full socket drops, counted, and never blocks the writer:\n");
    tr::net::wait_module_t io;
    tr::net::socketcan_link_t link("fake0", 0, &io);
    check(link.ok(), "the link opened its (stand-in) socket");

    // A write that waited would wait for ever: the watchdog names it, and nothing else ends it.
    std::atomic<bool> done{false};
    std::thread watchdog([&done] {
        for (int i = 0; i < 1000 && !done.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (done.load()) return;
        std::printf("  [FAIL] a write into a full CAN socket blocked\n");
        std::fflush(stdout);
        std::_Exit(1);
    });

    constexpr std::uint32_t kFrames = 4000;
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        tr::net::can_frame_data_t f;
        f.id = i;
        f.fd = i % 2 != 0;
        f.len = 8;
        link.write_raw(f);
    }
    done.store(true);
    watchdog.join();

    std::uint32_t arrived = 0;
    std::byte buf[128];
    while (::recv(g_far, buf, sizeof(buf), MSG_DONTWAIT) > 0) ++arrived;
    check(arrived != 0 && link.tx_refused() != 0, "some frames went out and some were refused");
    check(arrived + link.tx_refused() == kFrames, "and every frame is one or the other");

    tr::net::can_frame_data_t f;
    f.len = 8;
    const std::uint32_t before = link.tx_refused();
    link.write_raw(f);
    check(link.tx_refused() == before && ::recv(g_far, buf, sizeof(buf), MSG_DONTWAIT) > 0,
          "with room again the next frame goes out");
    ::close(g_far);
    return tr::testing::summary("socketcan_nonblocking");
}
