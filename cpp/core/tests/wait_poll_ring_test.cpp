/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwIP adapter rings its doorbell only for a change made off its driving thread
 *        (#2152): a change a callback makes is in the set the driver rebuilds before it waits
 *        again, so an inbound burst served on the driver rings nothing, and a sender on another
 *        thread that arms write interest once rings once.
 *
 * The doorbell is a one-byte datagram `send`; this suite links with `-Wl,--wrap=send` and
 * counts the one-byte sends, which nothing else here makes. Built against a library with the
 * lwIP adapter and `kListedWaitSources` bound, as a chip build is.
 */

#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>

#include "libtracer/platform/wait.hpp"
#include "test_support.hpp"

/** @brief The one-byte sends: the doorbell's. */
std::atomic<int> g_rings{0};

extern "C" {
ssize_t __real_send(int fd, const void* buf, std::size_t len, int flags);

/** @brief Counts the doorbell's one-byte sends and passes every send through. */
ssize_t __wrap_send(int fd, const void* buf, std::size_t len, int flags) {
    if (len == 1) g_rings.fetch_add(1);
    return __real_send(fd, buf, len, flags);
}
}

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

/**
 * @brief A source whose read turn changes the set from inside its callback, as a server does
 *        when it accepts, holds a reply or lets one go: it attaches a neighbour, arms and
 *        disarms write interest, and detaches the neighbour again.
 */
struct busy_t {
    tr::net::wait_module_t* module = nullptr;
    tr::net::wait_source_t src;
    tr::net::wait_source_t other;
    int pair[2] = {-1, -1};
    int other_pair[2] = {-1, -1};
    std::atomic<int> reads{0};
    std::atomic<int> rings_inside{0};
    busy_t() {
        (void)::socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
        (void)::socketpair(AF_UNIX, SOCK_STREAM, 0, other_pair);
        src.fd.store(pair[0]);
        other.fd.store(other_pair[0]);
        other.ctx = this;
        other.fire = [](void*, tr::net::wait_source_t&, std::uint8_t) {};
        src.ctx = this;
        src.fire = [](void* ctx, tr::net::wait_source_t&, std::uint8_t ready) {
            auto& b = *static_cast<busy_t*>(ctx);
            if (!tr::net::readable(ready)) return;
            char buf[64];
            (void)::recv(b.pair[0], buf, sizeof(buf), MSG_DONTWAIT);
            const int before = g_rings.load();
            (void)b.module->attach(b.other);
            b.module->want_write(b.src, true);
            b.module->want_write(b.src, false);
            b.module->detach(b.other);
            b.rings_inside.fetch_add(g_rings.load() - before);
            b.reads.fetch_add(1);
        };
    }
    ~busy_t() {
        for (const int fd : {pair[0], pair[1], other_pair[0], other_pair[1]}) ::close(fd);
    }
};

void test_driver_changes_ring_nothing() {
    std::printf("-- a change made on the driving thread rings no doorbell\n");
    tr::net::wait_module_t module;
    busy_t b;
    b.module = &module;
    check(module.attach(b.src), "attached");
    std::thread driver([&] { module.run(); });
    for (int i = 0; i < 16; ++i) {
        (void)::send(b.pair[1], "xy", 2, 0);
        const int want = i + 1;
        check(eventually([&] { return b.reads.load() == want; }), "the burst is served");
    }
    check(b.rings_inside.load() == 0, "16 turns that attach, arm, disarm and detach rang 0 times");
    module.detach(b.src);
    module.stop();
    driver.join();
}

void test_other_thread_rings_once() {
    std::printf("-- a sender on another thread that arms write interest rings exactly once\n");
    tr::net::wait_module_t module;
    int pair[2] = {-1, -1};
    (void)::socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    tr::net::wait_source_t src;
    src.fd.store(pair[0]);
    std::atomic<int> writes{0};
    // The write turn disarms on the driver, as a link does once its held frame is out.
    struct ctx_t {
        tr::net::wait_module_t* module;
        std::atomic<int>* writes;
    } ctx{&module, &writes};
    src.ctx = &ctx;
    src.fire = [](void* c, tr::net::wait_source_t& self, std::uint8_t ready) {
        auto& x = *static_cast<ctx_t*>(c);
        if (!tr::net::writable(ready)) return;
        x.module->want_write(self, false);
        x.writes->fetch_add(1);
    };
    check(module.attach(src), "attached");
    std::thread driver([&] { module.run(); });
    std::this_thread::sleep_for(50ms);
    const int before = g_rings.load();
    std::thread publisher([&] { module.want_write(src, true); });
    publisher.join();
    check(eventually([&] { return writes.load() == 1; }), "the write turn came");
    std::this_thread::sleep_for(50ms);
    check(g_rings.load() - before == 1, "the publisher's arm rang once, the driver's disarm none");
    module.detach(src);
    module.stop();
    driver.join();
    ::close(pair[0]);
    ::close(pair[1]);
}

}  // namespace

int main() {
    std::printf("== #2152: the lwIP adapter's doorbell is for other threads ==\n");
    test_driver_changes_ring_nothing();
    test_other_thread_rings_once();
    return tr::testing::summary("wait_poll_ring_test");
}
