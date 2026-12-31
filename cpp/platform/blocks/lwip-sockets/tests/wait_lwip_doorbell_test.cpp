/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwIP adapter's doorbell (#2148, #2152), on lwIP's Unix port (#3258): an inbound
 *        burst wakes the driver once, a change made on the driving thread rings nothing, a
 *        sender on another thread that arms write interest once rings once, send room
 *        nobody waits on rings nobody, and a source with no socket is fired by an interrupt's
 *        ring beside a socket on the same module (#2261).
 *
 * The doorbell is a semaphore give, counted here by a link-time wrap of `xSemaphoreGive`. A
 * burst is what lwIP's input delivers in one run: the peer writes three full segments in one
 * call, which its thread queues on the loopback interface under the core lock, and the tcpip
 * thread then takes in one pass under the core lock, one receive event each. The count is what
 * the C6 pays in task switches for it: the first event's give wakes the driving task once, and
 * every later event of the burst finds the doorbell already claimed (the driver's read waits
 * for the core lock the burst holds).
 */

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>

#include "freertos/semphr.h"
#include "libtracer/platform/wait.hpp"
#include "stream_pair.hpp"
#include "test_support.hpp"

namespace {
/** @brief Semaphore gives so far: one per doorbell the adapter rang. */
std::atomic<std::size_t> g_gives{0};
}  // namespace

extern "C" {
BaseType_t __real_xSemaphoreGive(SemaphoreHandle_t s);
BaseType_t __wrap_xSemaphoreGive(SemaphoreHandle_t s) {
    g_gives.fetch_add(1);
    return __real_xSemaphoreGive(s);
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

/** @brief A module driven by a thread of the test's own, with a count of its finished passes. */
struct driven_t {
    tr::net::wait_module_t module;
    std::atomic<int> passes{0};
    std::thread driver;
    driven_t() {
        driver = std::thread([this] {
            while (module.run_once(tr::net::wait_module_t::kWaitForever)) passes.fetch_add(1);
        });
    }
    ~driven_t() {
        module.stop();
        driver.join();
    }
    /** @brief Wait until the driver has finished a pass and then sat idle for 50 ms. */
    void settle() {
        int seen = -1;
        while (seen != passes.load()) {
            seen = passes.load();
            std::this_thread::sleep_for(50ms);
        }
    }
};

/** @brief One end of a stream pair on a source that drains what it reads and counts its turns. */
struct counted_t {
    tr::net::wait_source_t src;
    int pair[2] = {-1, -1};
    std::atomic<int> reads{0};
    std::atomic<std::size_t> bytes{0};
    counted_t() {
        (void)tr::testing::stream_pair(pair);
        src.fd.store(pair[0]);
        src.ctx = this;
        src.fire = [](void* ctx, tr::net::wait_source_t&, std::uint8_t ready) {
            auto& c = *static_cast<counted_t*>(ctx);
            if (!tr::net::readable(ready)) return;
            char b[256];
            ssize_t n = 0;
            while ((n = ::recv(c.pair[0], b, sizeof(b), MSG_DONTWAIT)) > 0)
                c.bytes.fetch_add(static_cast<std::size_t>(n));
            c.reads.fetch_add(1);
        };
    }
    ~counted_t() {
        ::close(pair[0]);
        ::close(pair[1]);
    }
};

void test_burst_rings_once() {
    std::printf("-- an inbound burst of 3 segments wakes the driver once\n");
    driven_t d;
    counted_t c;
    check(d.module.attach(c.src), "attached");
    d.settle();
    // Three full segments (TCP_MSS 1440, as ESP-IDF's): one write, within the send buffer and
    // the first congestion window, so the peer's thread queues all three before lwIP's input
    // takes any.
    static const std::array<char, 3 * 1440> burst{};
    for (int round = 0; round < 4; ++round) {
        const std::size_t before = g_gives.load();
        const std::size_t had = c.bytes.load();
        check(::send(c.pair[1], burst.data(), burst.size(), MSG_DONTWAIT) ==
                  static_cast<ssize_t>(burst.size()),
              "the peer writes the burst in one call");
        check(eventually([&] { return c.bytes.load() == had + burst.size(); }),
              "the burst is read");
        d.settle();
        std::printf("   round %d: %zu give(s) for one burst\n", round, g_gives.load() - before);
        check(g_gives.load() - before == 1, "one doorbell for the burst");
    }
    d.module.detach(c.src);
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
    std::atomic<std::size_t> rings_inside{0};
    busy_t() {
        (void)tr::testing::stream_pair(pair);
        (void)tr::testing::stream_pair(other_pair);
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
            const std::size_t before = g_gives.load();
            (void)b.module->attach(b.other);
            b.module->want_write(b.src, true);
            b.module->want_write(b.src, false);
            b.module->detach(b.other);
            b.rings_inside.fetch_add(g_gives.load() - before);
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
    driven_t d;
    int pair[2] = {-1, -1};
    check(tr::testing::stream_pair(pair), "a stream pair");
    tr::net::wait_source_t src;
    src.fd.store(pair[0]);
    std::atomic<int> writes{0};
    // The write turn disarms on the driver, as a link does once its held frame is out.
    struct ctx_t {
        tr::net::wait_module_t* module;
        std::atomic<int>* writes;
    } ctx{&d.module, &writes};
    src.ctx = &ctx;
    src.fire = [](void* c, tr::net::wait_source_t& self, std::uint8_t ready) {
        auto& x = *static_cast<ctx_t*>(c);
        if (!tr::net::writable(ready)) return;
        x.module->want_write(self, false);
        x.writes->fetch_add(1);
    };
    check(d.module.attach(src), "attached");
    d.settle();
    const std::size_t before = g_gives.load();
    std::thread publisher([&] { d.module.want_write(src, true); });
    publisher.join();
    check(eventually([&] { return writes.load() == 1; }), "the write turn came");
    d.settle();
    check(g_gives.load() - before == 1, "the publisher's arm rang once, the driver's disarm none");
    d.module.detach(src);
    ::close(pair[0]);
    ::close(pair[1]);
}

void test_unwanted_send_room_rings_nobody() {
    std::printf("-- send room while no write is armed rings nobody\n");
    driven_t d;
    counted_t c;
    check(d.module.attach(c.src), "attached");
    d.settle();
    const std::size_t before = g_gives.load();
    // The common case after every send: the peer's ACK frees send room.
    char fill[4096] = {};
    while (::send(c.pair[0], fill, sizeof(fill), MSG_DONTWAIT) > 0) {
    }
    for (int quiet = 0; quiet < 3; std::this_thread::sleep_for(20ms))
        quiet = ::recv(c.pair[1], fill, sizeof(fill), MSG_DONTWAIT) > 0 ? 0 : quiet + 1;
    d.settle();
    check(g_gives.load() == before, "the freed send room woke the driver 0 times");
    d.module.detach(c.src);
}

void test_no_socket_source_beside_a_socket() {
    std::printf("-- a source with no socket is fired by an interrupt's ring, beside a socket\n");
    driven_t d;
    counted_t c;
    // What an interrupt queued and what the driver took of it.
    struct queued_t {
        std::atomic<int> in{0};
        std::atomic<int> out{0};
    } q;
    tr::net::wait_source_t src;
    src.fd.store(tr::net::wait_source_t::kNoSocket);
    src.ctx = &q;
    src.fire = [](void* ctx, tr::net::wait_source_t&, std::uint8_t ready) {
        auto& x = *static_cast<queued_t*>(ctx);
        if (tr::net::readable(ready)) x.out.store(x.in.load());
    };
    check(d.module.attach(src), "the source with no socket attached");
    check(!d.module.attach(src), "and is refused while it is attached");
    check(d.module.attach(c.src), "the socket attached");
    d.settle();
    for (int i = 1; i <= 100; ++i) {
        q.in.store(i);
        (void)d.module.wake_from_isr();
        if (i % 10 == 0) check(eventually([&] { return q.out.load() == i; }), "the ring is seen");
    }
    d.settle();
    check(c.reads.load() == 0, "the quiet socket was never fired");
    const int passes = d.passes.load();
    check(::send(c.pair[1], "xy", 2, 0) == 2, "the socket's peer writes");
    check(eventually([&] { return c.bytes.load() == 2; }), "the socket is read");
    d.settle();
    check(d.passes.load() > passes, "by a pass of its own");
    d.module.detach(src);
    q.in.store(-1);
    (void)d.module.wake_from_isr();
    d.settle();
    check(q.out.load() == 100, "detached, it is not fired again");
    d.module.detach(c.src);
}

}  // namespace

int main() {
    std::printf("== #2148: the lwIP adapter's doorbell, on lwIP's Unix port ==\n");
    test_burst_rings_once();
    test_driver_changes_ring_nothing();
    test_other_thread_rings_once();
    test_unwanted_send_room_rings_nobody();
    test_no_socket_source_beside_a_socket();
    return tr::testing::summary("wait_lwip_doorbell_test");
}
