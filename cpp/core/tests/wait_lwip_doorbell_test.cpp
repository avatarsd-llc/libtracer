/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwIP adapter's doorbell (#2148, #2152): an inbound burst wakes the driver once, a
 *        change made on the driving thread rings nothing, a sender on another thread that arms
 *        write interest once rings once, and send room nobody waits on rings nobody.
 *
 * The doorbell is a semaphore give; the host model (`lwip_model/`) counts the gives. A burst is
 * delivered the way lwIP's input delivers one, as a run of receive events under the core lock,
 * and the count is what the C6 pays in task switches for it: the tcpip task's give wakes the
 * driving task once, and every later event of the burst finds the doorbell already claimed.
 * Built against a library with the lwIP adapter and `kListedWaitSources` bound, as a chip
 * build is.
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
#include "lwip_model.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;
using namespace std::chrono_literals;
namespace model = tr::testing::lwip_model;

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

/** @brief One socketpair end on a source that drains what it reads and counts its turns. */
struct counted_t {
    tr::net::wait_source_t src;
    int pair[2] = {-1, -1};
    std::atomic<int> reads{0};
    counted_t() {
        (void)::socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
        src.fd.store(pair[0]);
        src.ctx = this;
        src.fire = [](void* ctx, tr::net::wait_source_t&, std::uint8_t ready) {
            auto& c = *static_cast<counted_t*>(ctx);
            if (!tr::net::readable(ready)) return;
            char b[256];
            while (::recv(c.pair[0], b, sizeof(b), MSG_DONTWAIT) > 0) {
            }
            c.reads.fetch_add(1);
        };
    }
    ~counted_t() {
        ::close(pair[0]);
        ::close(pair[1]);
    }
};

void test_burst_rings_once() {
    std::printf("-- an inbound burst of 32 segments wakes the driver once\n");
    driven_t d;
    counted_t c;
    check(d.module.attach(c.src), "attached");
    model::unwatch(c.pair[0]);  // only the bursts below reach the socket
    d.settle();
    for (int round = 0; round < 4; ++round) {
        const std::size_t before = model::gives();
        const int reads = c.reads.load();
        // The bytes are queued first, then lwIP's input tells the socket of each segment.
        for (int i = 0; i < 32; ++i) (void)::send(c.pair[1], "x", 1, MSG_DONTWAIT);
        model::receive_burst(c.pair[0], 32);
        check(eventually([&] { return c.reads.load() > reads; }), "the burst is read");
        d.settle();
        std::printf("   round %d: %zu give(s) for 32 receive events\n", round,
                    model::gives() - before);
        check(model::gives() - before == 1, "one doorbell for the burst");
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
            const std::size_t before = model::gives();
            (void)b.module->attach(b.other);
            b.module->want_write(b.src, true);
            b.module->want_write(b.src, false);
            b.module->detach(b.other);
            b.rings_inside.fetch_add(model::gives() - before);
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
    (void)::socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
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
    const std::size_t before = model::gives();
    std::thread publisher([&] { d.module.want_write(src, true); });
    publisher.join();
    check(eventually([&] { return writes.load() == 1; }), "the write turn came");
    d.settle();
    check(model::gives() - before == 1, "the publisher's arm rang once, the driver's disarm none");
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
    const std::size_t before = model::gives();
    // The common case after every send: the peer's ACK frees send room.
    char fill[4096] = {};
    while (::send(c.pair[0], fill, sizeof(fill), MSG_DONTWAIT) > 0) {
    }
    while (::recv(c.pair[1], fill, sizeof(fill), MSG_DONTWAIT) > 0) {
    }
    std::this_thread::sleep_for(50ms);
    d.settle();
    check(model::gives() == before, "the freed send room woke the driver 0 times");
    d.module.detach(c.src);
}

}  // namespace

int main() {
    std::printf("== #2148: the lwIP adapter's doorbell ==\n");
    test_burst_rings_once();
    test_driver_changes_ring_nothing();
    test_other_thread_rings_once();
    test_unwanted_send_room_rings_nobody();
    return tr::testing::summary("wait_lwip_doorbell_test");
}
