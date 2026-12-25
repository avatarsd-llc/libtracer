/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwIP adapter's one refusal at attach (#2147, the #2156 rule on the wait module), on
 *        lwIP's Unix port (#3258): a descriptor outside lwIP's socket array is refused and
 *        nobody attached is evicted; and a socket closed while still attached is reported to
 *        its source as a hang-up.
 *
 * The receiving link pays for its own place in the adapter's list, and its per-socket marks are
 * sized by lwIP's socket count (`NUM_SOCKETS`, which is `MEMP_NUM_NETCONN`), so the module draws
 * no memory and an attach is never refused for it. No lwIP socket lies outside that array: lwIP
 * refuses a socket past it itself, at `socket` or `accept`. So the refusal is driven with
 * descriptors lwIP never hands out, one past the array and one of the C library's (an `AF_UNIX`
 * pair, which lwIP has not).
 */

#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

#include "libtracer/platform/wait.hpp"
#include "lwip/opt.h"
#include "stream_pair.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;
using namespace std::chrono_literals;

/** @brief Poll @p done for up to 2 s. */
template <class Pred>
bool eventually(Pred done) {
    for (int i = 0; i < 200; ++i) {
        if (done()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return done();
}

/** @brief One end of a stream pair on a source that counts its read turns. */
struct counted_t {
    tr::net::wait_source_t src;
    int pair[2] = {-1, -1};
    std::atomic<int> reads{0};
    counted_t() {
        (void)tr::testing::stream_pair(pair);
        src.fd.store(pair[0]);
        src.ctx = this;
        src.fire = [](void* ctx, tr::net::wait_source_t&, std::uint8_t ready) {
            auto& c = *static_cast<counted_t*>(ctx);
            if (!tr::net::readable(ready)) return;
            char b[64];
            (void)::recv(c.pair[0], b, sizeof(b), MSG_DONTWAIT);
            c.reads.fetch_add(1);
        };
    }
    ~counted_t() {
        if (pair[0] >= 0) ::close(pair[0]);
        ::close(pair[1]);
    }
};

void test_outside_the_array_is_refused() {
    std::printf("-- a descriptor outside lwIP's socket array is refused, and nobody is evicted\n");
    tr::net::wait_module_t module;
    check(module.ok(), "the module opened, drawing no memory");
    std::thread driver([&module] { module.run(); });
    counted_t first;
    check(first.pair[0] >= LWIP_SOCKET_OFFSET && module.attach(first.src),
          "an lwIP socket is attached");

    tr::net::wait_source_t past;
    past.fd.store(LWIP_SOCKET_OFFSET + MEMP_NUM_NETCONN);
    past.fire = [](void*, tr::net::wait_source_t&, std::uint8_t) {};
    check(!module.attach(past), "a descriptor one past lwIP's socket array is refused");
    int local[2] = {-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, local) == 0 && local[0] < LWIP_SOCKET_OFFSET,
          "an AF_UNIX pair is the C library's");
    tr::net::wait_source_t below;
    below.fd.store(local[0]);
    below.fire = [](void*, tr::net::wait_source_t&, std::uint8_t) {};
    check(!module.attach(below), "a descriptor below lwIP's socket array is refused");
    ::close(local[0]);
    ::close(local[1]);

    (void)::send(first.pair[1], "x", 1, 0);
    check(eventually([&] { return first.reads.load() == 1; }),
          "the attached socket is still served (nobody evicted)");
    module.detach(first.src);
    module.stop();
    driver.join();
}

/** @brief A source whose socket is closed while still attached hears a hang-up. */
void test_closed_while_attached_hears_a_hangup() {
    std::printf("-- a socket closed while attached is reported as a hang-up, not spun on\n");
    tr::net::wait_module_t module;
    std::thread driver([&module] { module.run(); });
    std::atomic<unsigned> hangups{0};
    counted_t lost;
    lost.src.ctx = &hangups;
    lost.src.fire = [](void* ctx, tr::net::wait_source_t&, std::uint8_t ready) {
        if ((ready & static_cast<std::uint8_t>(tr::net::ready_t::HANGUP)) != 0)
            static_cast<std::atomic<unsigned>*>(ctx)->fetch_add(1);
    };
    check(module.attach(lost.src), "the source is attached");
    ::close(lost.pair[0]);              // breaks the detach-before-close rule on purpose
    module.want_write(lost.src, true);  // marks it and rings, so the next pass looks at it
    check(eventually([&] { return hangups.load() != 0; }),
          "a source whose socket lwIP no longer knows hears a hang-up");
    module.detach(lost.src);
    lost.pair[0] = -1;
    module.stop();
    driver.join();
}

}  // namespace

int main() {
    std::printf("== #2147: the lwIP adapter refuses at attach, on lwIP's Unix port ==\n");
    test_outside_the_array_is_refused();
    test_closed_while_attached_hears_a_hangup();
    return tr::testing::summary("wait_lwip_refusal_test");
}
