/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwIP adapter treats an interrupted wait as a wake with nothing ready (#2152): a
 *        signal delivered while `select` waits fires no source, reports no hang-up, and the
 *        sources stay attached and keep being served.
 *
 * The signal is real: a handler is installed and the driving thread is signalled while it
 * waits. This suite links with `-Wl,--wrap=select` only to count the waits that came back
 * interrupted, so the test knows the case it judges happened. Built against a library with
 * the lwIP adapter and `kListedWaitSources` bound, as a chip build is.
 */

#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <thread>

#include "libtracer/platform/wait.hpp"
#include "test_support.hpp"

/** @brief The waits that came back interrupted by a signal. */
std::atomic<int> g_interrupted{0};

extern "C" {
int __real_select(int n, fd_set* rd, fd_set* wr, fd_set* ex, timeval* t);

/** @brief Counts the interrupted waits and passes every wait through. */
int __wrap_select(int n, fd_set* rd, fd_set* wr, fd_set* ex, timeval* t) {
    const int r = __real_select(n, rd, wr, ex, t);
    if (r < 0 && errno == EINTR) g_interrupted.fetch_add(1);
    return r;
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

/** @brief What one source heard. */
struct heard_t {
    std::atomic<int> fires{0};
    std::atomic<int> hangups{0};
    std::atomic<int> reads{0};
    int fd = -1;
};

void test_interrupted_wait_changes_nothing() {
    std::printf("-- a signal during the wait fires nothing, hangs nothing up, detaches nothing\n");
    struct sigaction sa {};
    sa.sa_handler = [](int) {};
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // no SA_RESTART: the wait comes back with EINTR
    check(::sigaction(SIGUSR1, &sa, nullptr) == 0, "handler installed");

    tr::net::wait_module_t module;
    int pair[2] = {-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "socketpair");
    heard_t h;
    h.fd = pair[0];
    tr::net::wait_source_t src;
    src.fd.store(pair[0]);
    src.ctx = &h;
    src.fire = [](void* c, tr::net::wait_source_t&, std::uint8_t ready) {
        auto& x = *static_cast<heard_t*>(c);
        x.fires.fetch_add(1);
        if ((ready & static_cast<std::uint8_t>(tr::net::ready_t::HANGUP)) != 0)
            x.hangups.fetch_add(1);
        char buf[64];
        if (tr::net::readable(ready) && ::recv(x.fd, buf, sizeof(buf), MSG_DONTWAIT) > 0)
            x.reads.fetch_add(1);
    };
    check(module.attach(src), "attached");

    std::thread driver([&] { module.run(); });
    std::this_thread::sleep_for(50ms);  // the driver is blocked in its wait
    const pthread_t t = driver.native_handle();
    for (int i = 0; i < 8; ++i) {
        const int want = i + 1;
        (void)::pthread_kill(t, SIGUSR1);
        check(eventually([&] { return g_interrupted.load() >= want; }), "the wait was interrupted");
    }
    std::this_thread::sleep_for(50ms);
    check(h.fires.load() == 0, "8 interrupted waits fired the idle source 0 times");
    check(h.hangups.load() == 0, "no hang-up was reported");

    // Still attached and served: a byte sent now is read, and the socket is open.
    (void)::send(pair[1], "x", 1, 0);
    check(eventually([&] { return h.reads.load() == 1; }), "the source is still served");
    check(h.hangups.load() == 0, "still no hang-up");

    module.detach(src);
    module.stop();
    driver.join();
    ::close(pair[0]);
    ::close(pair[1]);
}

}  // namespace

int main() {
    std::printf("== #2152: an interrupted wait is a wake with nothing ready ==\n");
    test_interrupted_wait_changes_nothing();
    return tr::testing::summary("wait_poll_eintr_test");
}
