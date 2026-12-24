/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwIP adapter's one refusal at attach (#2147, the #2156 rule on the wait module):
 *        a socket past lwIP's socket array is refused, and nobody attached is evicted; and a
 *        socket closed while still attached is reported to its source as a hang-up.
 *
 * The receiving link pays for its own place in the adapter's list, and its per-socket marks
 * are sized by lwIP's socket count (`NUM_SOCKETS`), so the module draws no memory and an
 * attach is never refused for it. On a chip no socket lands past that array; in the host model
 * (`lwip_model/`, #2148) the array runs from descriptor 3 to `FD_SETSIZE`. This suite raises the
 * descriptor limit, fills the numbers below it, and connects a newcomer to a TCP server on the
 * module: the newcomer's socket lands past the array, and the server's refused registration
 * must close it, keep the first peer open and enumerated, and admit the next peer once low
 * numbers are free again. Built against a library with the lwIP adapter and
 * `kListedWaitSources` bound, as a chip build is.
 */

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/platform/wait.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;
using namespace std::chrono_literals;

/** @brief An idle socketpair end registered with no work to do. */
struct idle_t {
    tr::net::wait_source_t src;
    int pair[2] = {-1, -1};
    idle_t() {
        (void)::socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
        src.fd.store(pair[0]);
        src.fire = [](void*, tr::net::wait_source_t&, std::uint8_t) {};
    }
    ~idle_t() {
        if (pair[0] >= 0) ::close(pair[0]);
        ::close(pair[1]);
    }
};

/** @brief A blocking TCP connect to 127.0.0.1:@p port , or -1. */
int tcp_connect(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd >= 0 && ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) return fd;
    if (fd >= 0) ::close(fd);
    return -1;
}

/** @brief Poll @p done for up to 2 s. */
template <class Pred>
bool eventually(Pred done) {
    for (int i = 0; i < 200; ++i) {
        if (done()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return done();
}

/** @brief Raise the soft descriptor limit past the model's socket array (its last
 *         descriptor is `FD_SETSIZE - 1`); false when the hard one is lower. */
bool room_past_the_set() {
    rlimit r{};
    if (::getrlimit(RLIMIT_NOFILE, &r) != 0 || r.rlim_max < FD_SETSIZE + 64) return false;
    r.rlim_cur = FD_SETSIZE + 64;
    return ::setrlimit(RLIMIT_NOFILE, &r) == 0;
}

void test_refused_attach_refuses_the_newcomer() {
    std::printf("-- a socket past lwIP's socket array is refused, and nobody is evicted\n");
    tr::net::wait_module_t module;
    check(module.ok(), "the module opened, drawing no memory");
    std::thread driver([&module] { module.run(); });
    {
        tr::net::tcp_server_config_t cfg;
        cfg.wait = &module;
        tr::net::tcp_server_transport_t server(0, cfg);
        check(server.ok(), "the tcp server is on the module");
        const auto peers = [&server] {
            std::size_t n = 0;
            server.enumerate_peers([&n](std::string_view) { ++n; });
            return n;
        };
        const int first = tcp_connect(server.local_port());
        check(first >= 0 && eventually([&] { return peers() == 1; }), "the first peer is admitted");

        // Every number below the set taken, so the next accepted socket lands past it.
        std::vector<int> fill;
        for (int fd = ::dup(0); fd >= 0 && fd < FD_SETSIZE; fd = ::dup(0)) fill.push_back(fd);
        idle_t past;
        const int high = ::fcntl(past.pair[0], F_DUPFD, FD_SETSIZE);
        ::close(past.pair[0]);
        past.pair[0] = high;
        past.src.fd.store(high);
        check(high >= FD_SETSIZE && !module.attach(past.src),
              "a socket past lwIP's socket array is refused at attach");

        const int newcomer = tcp_connect(server.local_port());
        pollfd p{newcomer, POLLIN, 0};
        char byte = 0;
        check(newcomer >= 0 && ::poll(&p, 1, 2000) == 1 && ::recv(newcomer, &byte, 1, 0) == 0,
              "the newcomer is closed, not admitted unwaited");
        check(peers() == 1, "the first peer is still admitted (nobody evicted)");
        check(::recv(first, &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN,
              "the first peer's connection is still open");

        for (const int fd : fill) ::close(fd);
        const int next = tcp_connect(server.local_port());
        check(next >= 0 && eventually([&] { return peers() == 2; }),
              "once low numbers are free the same server admits the next peer");
        for (const int fd : {first, newcomer, next})
            if (fd >= 0) ::close(fd);
        module.stop();
        driver.join();
    }
}

/** @brief A source whose socket is closed while still attached hears a hang-up. */
void test_closed_while_attached_hears_a_hangup() {
    std::printf("-- a socket closed while attached is reported as a hang-up, not spun on\n");
    tr::net::wait_module_t module;
    std::thread driver([&module] { module.run(); });
    std::atomic<unsigned> hangups{0};
    idle_t lost;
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
    std::printf("== #2147: the lwIP adapter refuses at attach ==\n");
    if (!room_past_the_set())
        return tr::testing::skipped("wait_lwip_refusal_test",
                                    "the hard descriptor limit is below FD_SETSIZE");
    test_refused_attach_refuses_the_newcomer();
    test_closed_while_attached_hears_a_hangup();
    return tr::testing::summary("wait_lwip_refusal_test");
}
