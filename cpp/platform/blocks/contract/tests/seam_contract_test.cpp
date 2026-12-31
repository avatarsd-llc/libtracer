/**
 * @file
 * @brief The seam contract suite (#3253): what core and the links rely on from the platform's
 *        `sync`, `random`, `socket` and `wait` seams, checked through the seam header names alone.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A platform is done when this suite passes on it (and `thread_id_test`, the `thread_id`
 * seam's half). It links core and the platform's own adapters (`libtracer_platform`) and no
 * link, so it says what a port must provide before any link module builds on it:
 *
 * - **sync**: the policy's three primitives lock and wake through the std lock templates; a
 *   spinner can yield and nap; the single-thread probe answers false once a second thread has
 *   started; the `membarrier` fence answers false where the target has none; the static thread
 *   a link runs on starts from a block source, runs its body once and joins (#3256).
 * - **random**: a read fills the whole buffer and two reads differ; an empty one succeeds.
 * - **socket**: a datagram socket is made, bound, read and written with the BSD calls.
 * - **wait**: the module reports a readable source to its callback from one pass, reports
 *   nothing once the source is detached, and a stopped module's pass returns false.
 *
 * On a build whose sync policy is a single executor (`tr::kSingleExecutor`, #2596) there is no
 * second context to exclude, wake or start, so the sync half checks what that policy promises
 * instead: a lock never refuses, and a wait whose predicate holds returns (#3260). Where lwIP has
 * no thread (`NO_SYS` 1) the suite feeds it, as the application's main loop does.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/platform/random.hpp"
#include "libtracer/platform/socket.hpp"
#include "libtracer/platform/sync.hpp"
#include "libtracer/platform/wait.hpp"
#include "test_support.hpp"
#include "test_thread.hpp"

#if __has_include(<lwip/opt.h>)
#include <lwip/init.h>
#include <lwip/netif.h>
#endif

namespace {

using tr::testing::check;

/** @brief The part of a main loop's turn that moves loopback traffic, where nothing else does. */
void feed_stack() {
#if defined(NO_SYS) && NO_SYS
    netif_poll_all();
#endif
}

/** @brief sync: the build's primitives lock, share and wake with the std lock templates. */
void sync_primitives_lock_and_wake() {
    std::printf("sync — the policy's primitives:\n");
    tr::mutex_t m;
    {
        std::unique_lock lock(m);
        check(lock.owns_lock(), "tr::mutex_t locks through std::unique_lock");
    }
    check(m.try_lock(), "... and is free again once the lock is gone");
    m.unlock();

    tr::shared_mutex_t rw;
    {
        std::shared_lock reader(rw);
        check(rw.try_lock_shared(), "tr::shared_mutex_t admits a second reader beside the first");
        rw.unlock_shared();
        if constexpr (!tr::kSingleExecutor)
            check(!rw.try_lock(), "... and no writer while one reads");
    }
    check(rw.try_lock(), "a writer takes it once the readers are gone");
    rw.unlock();

    tr::condvar_t cv;
    if constexpr (tr::kSingleExecutor) {
        std::unique_lock lock(m);
        cv.notify_one();
        cv.wait(lock, [] { return true; });
        check(lock.owns_lock(), "tr::condvar_t returns from a wait whose predicate holds");
        return;
    }
    bool ready = false;
    std::atomic<bool> woke{false};
    tr::testing::test_thread_t waiter([&] {
        std::unique_lock lock(m);
        cv.wait(lock, [&] { return ready; });
        woke.store(true);
    });
    {
        const std::lock_guard lock(m);
        ready = true;
    }
    cv.notify_one();
    waiter.join();
    check(woke.load(), "tr::condvar_t wakes a waiter on a std::unique_lock<tr::mutex_t>");
}

/** @brief sync: the execution helpers core spins and fences with. */
void sync_execution_helpers() {
    std::printf("sync — yield, nap, single-thread probe, membarrier:\n");
    tr::yield_thread();
    tr::nap_thread(std::chrono::microseconds{1});
    check(true, "tr::yield_thread and tr::nap_thread return to the caller");

    if constexpr (!tr::kSingleExecutor) {
        tr::testing::test_thread_t other([] {});
        other.join();
        check(!tr::process_single_threaded(),
              "tr::process_single_threaded answers false once a second thread has started");
    }

    if (!tr::kHaveMembarrier) {
        check(!tr::membarrier_register() && !tr::membarrier_fence(),
              "without membarrier both the registration and the fence answer false");
    } else if (tr::membarrier_register()) {
        check(tr::membarrier_fence(), "a registered process's membarrier fence succeeds");
    } else {
        check(true, "membarrier is compiled in but the kernel refused the registration");
    }
}

/** @brief sync: the static thread a link runs on (#3256), spawned from the thread-stack source. */
void sync_static_thread_runs_and_joins() {
    std::printf("sync — the static thread:\n");
    std::atomic<int> ran{0};
    tr::static_thread_t thread;
    check(thread.start([](void* arg) { static_cast<std::atomic<int>*>(arg)->fetch_add(1); }, &ran,
                       0, "tr_seam", tr::mem::stack_source()),
          "tr::static_thread_t starts from the thread-stack source");
    check(thread.joinable(), "... and is joinable while it runs");
    thread.join();
    check(ran.load() == 1 && !thread.joinable(), "... runs its body once and joins");
}

/** @brief random: a read fills the whole buffer, and the next one differs (#3442). */
void random_fills_and_varies() {
    std::printf("random — the platform's generator:\n");
    // 32 bytes: two equal reads, or an 8-byte lane still zero in both, are no chance event.
    std::array<std::byte, 32> a{};
    std::array<std::byte, 32> b{};
    check(tr::random_fill(a) && tr::random_fill(b), "two reads answer");
    check(a != b, "... with different bytes");
    bool filled = true;
    for (std::size_t lane = 0; lane < a.size(); lane += 8) {
        std::byte any{0};
        for (std::size_t i = lane; i < lane + 8; ++i) any |= a[i] | b[i];
        filled = filled && any != std::byte{0};
    }
    check(filled, "... from the first byte to the last");
    check(tr::random_fill({}), "an empty buffer is filled");
}

/** @brief A loopback datagram socket bound to an ephemeral port. */
struct udp_socket_t {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ::sockaddr_in addr{};

    udp_socket_t() {
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::socklen_t len = sizeof addr;
        if (fd >= 0 && ::bind(fd, reinterpret_cast<const ::sockaddr*>(&addr), sizeof addr) == 0)
            (void)::getsockname(fd, reinterpret_cast<::sockaddr*>(&addr), &len);
    }
    ~udp_socket_t() {
        if (fd >= 0) ::close(fd);
    }
    udp_socket_t(const udp_socket_t&) = delete;
    udp_socket_t& operator=(const udp_socket_t&) = delete;

    [[nodiscard]] bool send_to(const udp_socket_t& to, std::byte b) const {
        return ::sendto(fd, &b, 1, 0, reinterpret_cast<const ::sockaddr*>(&to.addr),
                        sizeof to.addr) == 1;
    }
};

/** @brief socket: the BSD calls make, bind, write and read a datagram. */
void socket_round_trip() {
    std::printf("socket — the BSD calls:\n");
    udp_socket_t a;
    udp_socket_t b;
    check(a.fd >= 0 && b.fd >= 0 && b.addr.sin_port != 0, "two datagram sockets are bound");
    check(a.send_to(b, std::byte{0x5A}), "one writes a datagram to the other");
    feed_stack();
    std::array<std::byte, 4> buf{};
    ::iovec iov{buf.data(), buf.size()};
    ::msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    check(::recvmsg(b.fd, &msg, 0) == 1 && buf[0] == std::byte{0x5A},
          "the other reads it back with recvmsg");
}

/** @brief The source the wait checks attach: counts the passes that found it readable. */
struct counted_source_t {
    tr::net::wait_source_t src{};
    std::atomic<int> reads{0};

    explicit counted_source_t(int fd) {
        src.fd.store(fd);
        src.ctx = this;
        src.fire = [](void* ctx, tr::net::wait_source_t& self, std::uint8_t ready) {
            if (!tr::net::readable(ready)) return;
            std::array<std::byte, 4> buf{};
            (void)::recv(self.fd.load(), buf.data(), buf.size(), 0);
            static_cast<counted_source_t*>(ctx)->reads.fetch_add(1);
        };
    }
};

/** @brief wait: one pass reports a readable source; a detached one is not reported. */
void wait_reports_ready_sources() {
    std::printf("wait — the module over the platform's adapter:\n");
    tr::net::wait_module_t module;
    check(module.ok(), "the module is ready to wait");

    udp_socket_t writer;
    udp_socket_t reader;
    counted_source_t source(reader.fd);
    check(module.attach(source.src), "a source attaches");
    check(writer.send_to(reader, std::byte{1}), "a datagram is on its way");
    feed_stack();
    for (int i = 0; i < 4 && source.reads.load() == 0; ++i) (void)module.run_once(1000);
    check(source.reads.load() == 1, "one pass reports the readable source to its callback");

    module.detach(source.src);
    check(writer.send_to(reader, std::byte{2}), "a second datagram arrives after the detach");
    feed_stack();
    (void)module.run_once(50);
    check(source.reads.load() == 1, "a detached source is not reported");

    module.stop();
    check(!module.run_once(0), "a stopped module's pass returns false");
}

}  // namespace

int main() {
    std::printf("seam contract (#3253)\n\n");
#if defined(NO_SYS) && NO_SYS
    lwip_init();  // no tcpip thread does it
#endif
    sync_primitives_lock_and_wake();
    sync_execution_helpers();
    if constexpr (!tr::kSingleExecutor) sync_static_thread_runs_and_joins();
    random_fills_and_varies();
    socket_round_trip();
    wait_reports_ready_sources();
    return tr::testing::summary("seam_contract");
}
