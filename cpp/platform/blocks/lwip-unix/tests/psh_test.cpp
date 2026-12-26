/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief Whether the last segment of a socket write carries PSH, on lwIP's Unix port built as
 *        ESP-IDF runs lwIP (#3258, ruling of 2026-12-25 on #3363).
 *
 * A spy in front of the loopback interface's output reads the flags of every TCP segment the
 * dialled end of a stream pair sends, and the test reads PSH on the segment that carries the
 * write's last byte. Two cases, one per argument:
 *
 * - `single`: one `send` of 200 bytes. Its last segment carries PSH.
 * - `gathered`: one `sendmsg` of two 100-byte entries, with `MSG_DONTWAIT`. Its last segment
 *   carries NO PSH, the known behaviour of the pinned lwIP: `lwip_netconn_do_writemore`
 *   (src/api/api_msg.c:1791 at the pin) ORs `TCP_WRITE_FLAG_MORE` into its local `apiflags`
 *   for every entry but the last and never clears it, so the last entry is written with MORE
 *   too. Upstream master (af676ca4) still does. The case asserts that behaviour exactly, so a
 *   harness that saw nothing fails it; when the upstream fix reaches the pin, it fails, and
 *   its expectation flips to PSH.
 */

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <thread>

#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/prot/tcp.h"
#include "lwip/tcpip.h"
#include "stream_pair.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;

/** @brief The loopback interface's own output, which the spy hands every packet on to. */
netif_output_fn g_output = nullptr;
/** @brief The dialled end's local port, in network byte order: whose segments are read. */
std::atomic<std::uint16_t> g_port{0};
/** @brief Payload bytes the dialled end has sent so far. */
std::atomic<std::size_t> g_sent{0};
/** @brief The TCP flags of the last segment that carried payload. */
std::atomic<std::uint8_t> g_last_flags{0};

/** @brief Under lwIP's core: read @p p 's TCP flags and payload length, then send it on. */
err_t spy(netif* n, pbuf* p, const ip4_addr_t* addr) {
    std::array<std::uint8_t, 60 + 60> h{};
    const std::uint16_t got = pbuf_copy_partial(p, h.data(), static_cast<u16_t>(h.size()), 0);
    const std::size_t ihl = static_cast<std::size_t>(h[0] & 0x0FU) * 4U;
    if (got >= ihl + 20U && h[9] == 6U) {
        const std::uint8_t* tcp = h.data() + ihl;
        const std::uint16_t src = static_cast<std::uint16_t>(tcp[0] | (tcp[1] << 8));  // as stored
        const std::size_t total = (static_cast<std::size_t>(h[2]) << 8) | h[3];
        const std::size_t thl = static_cast<std::size_t>(tcp[12] >> 4) * 4U;
        if (src == g_port.load() && total > ihl + thl) {
            g_last_flags.store(tcp[13]);
            g_sent.fetch_add(total - ihl - thl);
        }
    }
    return g_output(n, p, addr);
}

/** @brief Put the spy in front of the loopback interface's output, once. */
bool install_spy() {
    LOCK_TCPIP_CORE();
    netif* lo = nullptr;
    netif* n = nullptr;  // NETIF_FOREACH walks a variable it does not declare
    NETIF_FOREACH(n) {
        if (n->name[0] == 'l' && n->name[1] == 'o') lo = n;
    }
    if (lo != nullptr && lo->output != &spy) {
        g_output = lo->output;
        lo->output = &spy;
    }
    UNLOCK_TCPIP_CORE();
    return lo != nullptr;
}

/** @brief Wait up to 2 s for @p bytes of payload to have left the dialled end. */
bool sent(std::size_t bytes) {
    for (int i = 0; i < 200 && g_sent.load() < bytes; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return g_sent.load() >= bytes;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string_view which = argc > 1 ? argv[1] : "";
    std::printf("== #3258: PSH on a write's last segment, on lwIP (%.*s) ==\n",
                static_cast<int>(which.size()), which.data());
    int sv[2] = {-1, -1};
    check(tr::testing::stream_pair(sv), "a stream pair on lwIP");
    sockaddr_in local{};
    socklen_t len = sizeof(local);
    (void)::getsockname(sv[1], reinterpret_cast<sockaddr*>(&local), &len);
    g_port.store(local.sin_port);
    check(install_spy(), "the spy reads the loopback interface's output");

    std::array<std::byte, 200> bytes{};
    if (which == "single") {
        check(::send(sv[1], bytes.data(), bytes.size(), MSG_DONTWAIT) == 200, "one 200-byte send");
    } else {
        ::iovec v[2] = {{bytes.data(), 100}, {bytes.data() + 100, 100}};
        msghdr msg{};
        msg.msg_iov = v;
        msg.msg_iovlen = 2;
        check(::sendmsg(sv[1], &msg, MSG_DONTWAIT) == 200, "one sendmsg of two 100-byte entries");
    }
    check(sent(bytes.size()), "all 200 bytes left the dialled end");
    std::printf("   last segment's flags: 0x%02x\n", g_last_flags.load());
    const bool psh = (g_last_flags.load() & TCP_PSH) != 0;
    if (which == "single")
        check(psh, "the segment with the last byte carries PSH");
    else
        check(!psh,
              "the segment with the last byte carries no PSH, as the pinned lwIP writes a "
              "gathered write (api_msg.c:1791); flip this when upstream fixes it");
    ::close(sv[0]);
    ::close(sv[1]);
    return tr::testing::summary("lwip_unix_psh_test");
}
