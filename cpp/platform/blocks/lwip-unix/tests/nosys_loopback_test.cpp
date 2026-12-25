/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief lwIP's Unix port built `NO_SYS` 1 (#3258), as a bare-metal target runs lwIP: one main
 *        loop feeds the stack and calls its raw API, with no thread and no lock. A TCP
 *        connection over the loopback interface carries a write handed over by reference
 *        (`tcp_write` without `TCP_WRITE_FLAG_COPY`), and the sender hears every byte of it
 *        acknowledged, which is when such a write's bytes are the caller's again (#3353). What
 *        a raw-pcb block's suite (#2149) builds on.
 */

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

#include "lwip/init.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "test_support.hpp"

namespace {

using tr::testing::check;

/** @brief What the two ends saw. */
struct seen_t {
    tcp_pcb* accepted = nullptr;           /**< @brief The listener's connection. */
    bool connected = false;                /**< @brief The dialler's connect completed. */
    std::size_t acked = 0;                 /**< @brief Bytes the dialler heard acknowledged. */
    std::size_t received = 0;              /**< @brief Bytes the accepted end read. */
    bool same = true;                      /**< @brief Every byte read matched the written one. */
    std::array<std::uint8_t, 4096> sent{}; /**< @brief The bytes written, by reference. */
};

seen_t g;

err_t on_recv(void* /*arg*/, tcp_pcb* pcb, pbuf* p, err_t err) {
    if (p == nullptr || err != ERR_OK) return ERR_OK;
    std::array<std::uint8_t, 4096> got{};
    const std::size_t n = pbuf_copy_partial(p, got.data(), p->tot_len, 0);
    g.same = g.same && g.received + n <= g.sent.size() &&
             std::memcmp(got.data(), g.sent.data() + g.received, n) == 0;
    g.received += n;
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

err_t on_accept(void* /*arg*/, tcp_pcb* pcb, err_t err) {
    if (err != ERR_OK || pcb == nullptr) return ERR_VAL;
    g.accepted = pcb;
    tcp_recv(pcb, &on_recv);
    return ERR_OK;
}

err_t on_sent(void* /*arg*/, tcp_pcb* /*pcb*/, u16_t len) {
    g.acked += len;
    return ERR_OK;
}

err_t on_connected(void* /*arg*/, tcp_pcb* pcb, err_t err) {
    g.connected = err == ERR_OK;
    tcp_sent(pcb, &on_sent);
    // By reference: lwIP queues the caller's bytes and reads them until they are acknowledged.
    (void)tcp_write(pcb, g.sent.data(), static_cast<u16_t>(g.sent.size()), 0);
    (void)tcp_output(pcb);
    return ERR_OK;
}

/** @brief The application's main loop: feed lwIP until @p done holds, for up to 5 s. */
template <class Pred>
bool pump(Pred done) {
    for (int i = 0; i < 5000 && !done(); ++i) {
        netif_poll_all();
        sys_check_timeouts();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

}  // namespace

int main() {
    std::printf("== #3258: lwIP's Unix port, NO_SYS 1 ==\n");
    lwip_init();
    for (std::size_t i = 0; i < g.sent.size(); ++i) g.sent[i] = static_cast<std::uint8_t>(i * 7);
    ip_addr_t lo;
    IP_ADDR4(&lo, 127, 0, 0, 1);

    tcp_pcb* listener = tcp_new();
    check(listener != nullptr && tcp_bind(listener, &lo, 0) == ERR_OK, "a listener is bound");
    const u16_t port = listener->local_port;
    listener = tcp_listen(listener);
    tcp_accept(listener, &on_accept);
    tcp_pcb* dialler = tcp_new();
    check(dialler != nullptr && tcp_connect(dialler, &lo, port, &on_connected) == ERR_OK,
          "a connect to it is under way");
    check(pump([] { return g.connected && g.accepted != nullptr; }),
          "the main loop completes the connection, with no thread");
    check(pump([] { return g.received == g.sent.size() && g.acked == g.sent.size(); }),
          "a 4 KiB write handed over by reference is read whole and acknowledged whole");
    check(g.same, "byte for byte");

    (void)tcp_close(dialler);
    (void)tcp_close(g.accepted);
    (void)tcp_close(listener);
    for (int i = 0; i < 10; ++i) netif_poll_all();
    return tr::testing::summary("lwip_unix_nosys_loopback_test");
}
