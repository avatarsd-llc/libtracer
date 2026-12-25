/**
 * @file
 * @brief A connected pair of TCP sockets over 127.0.0.1, for a test that needs two ends of one
 *        stream on whatever socket layer the build has (#3258).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `socketpair(AF_UNIX, ...)` is the C library's alone: lwIP has no `AF_UNIX`, so on lwIP's Unix
 * port (`LIBTRACER_LINUX_LWIP`) its descriptors are not lwIP sockets, and the lwIP wait adapter
 * refuses them. A TCP pair is a socket of every socket layer, so a suite that runs on both
 * builds its pairs here. Both ends have `TCP_NODELAY`, so a test's one-byte writes go out at
 * once, as on an `AF_UNIX` pair.
 */
#pragma once

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace tr::testing {

/** @brief Connect @p sv : `sv[0]` the accepted end, `sv[1]` the dialled one, both blocking.
 *         False, with both -1, when a step fails. */
[[nodiscard]] inline bool stream_pair(int (&sv)[2]) {
    sv[0] = sv[1] = -1;
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    bool ok = listener >= 0 &&
              ::bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 &&
              ::listen(listener, 1) == 0 &&
              ::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
    if (ok) {
        sv[1] = ::socket(AF_INET, SOCK_STREAM, 0);
        ok = sv[1] >= 0 &&
             ::connect(sv[1], reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0;
    }
    if (ok) {
        sv[0] = ::accept(listener, nullptr, nullptr);
        ok = sv[0] >= 0;
    }
    if (listener >= 0) ::close(listener);
    const int one = 1;
    for (const int fd : sv)
        if (ok) ok = ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0;
    if (!ok) {
        for (int& fd : sv) {
            if (fd >= 0) ::close(fd);
            fd = -1;
        }
    }
    return ok;
}

}  // namespace tr::testing
