/**
 * @file
 * @brief #3130 — a stream write that fails partway through a record fails the connection; one
 *        that fails before the record's first byte costs only that record.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Half a record on a stream leaves the peer's framing out of step for everything after it, so
 * no later record may follow it on that connection: the egress condemns the peer (shuts the
 * socket down) and the link goes down, as for a dead peer. A record refused before any of it
 * moved leaves the framing aligned: it is counted as a malformed call and dropped, and the
 * connection carries on. No timer, no clock read, no retry.
 *
 * The failures are forced through the `tr::detail::write_fault_inject_hook_t` seam on a real
 * `tcp_transport_t` dialled at a loopback peer, and the peer is the judge.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "libtracer/core/byteorder.hpp"
#include "libtracer/platform/posix_endpoint.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;
using namespace std::chrono_literals;

std::atomic<int> g_pass{0};  /**< @brief Write attempts to let through before the fault. */
std::atomic<int> g_fired{1}; /**< @brief Faults injected; nonzero keeps the hook inert. */
/** @brief The thread the fault ran on, written before @ref g_fired counts it. */
std::atomic<std::thread::id> g_fired_on{};

/** @brief Let @ref g_pass attempts through, then fail exactly one with EINVAL. */
int fault_after_pass() noexcept {
    if (g_fired.load() != 0) return 0;
    if (g_pass.fetch_sub(1) > 0) return 0;
    g_fired_on.store(std::this_thread::get_id());
    g_fired.fetch_add(1);
    return EINVAL;
}

/**
 * @brief Arm the seam to fail the attempt after @p pass real ones.
 *
 * The hook itself is installed once, before any endpoint thread starts, and stays installed:
 * it is inert once it has fired, so no test writes it while a driving thread may read it.
 */
void arm(int pass) {
    g_pass.store(pass);
    g_fired.store(0);
}

/** @brief The link-down notification, latched. */
struct down_latch_t {
    std::mutex m;
    std::condition_variable cv;
    bool fired = false;
    static void notify(void* ctx, bool up) {
        if (up) return;
        auto* self = static_cast<down_latch_t*>(ctx);
        {
            const std::lock_guard lock(self->m);
            self->fired = true;
        }
        self->cv.notify_all();
    }
    bool wait(std::chrono::milliseconds d) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, d, [&] { return fired; });
    }
    bool now() {
        const std::lock_guard lock(m);
        return fired;
    }
};

/** @brief A tcp link dialled at a loopback peer with a small receive buffer. */
struct rig_t {
    int listener = -1;
    int peer = -1;
    down_latch_t latch;
    std::unique_ptr<tr::net::tcp_transport_t> link;
    bool up = false;

    rig_t() {
        listener = ::socket(AF_INET, SOCK_STREAM, 0);
        const int one = 1;
        ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        const int small = 4096;
        ::setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)::bind(listener, reinterpret_cast<sockaddr*>(&local), sizeof(local));
        (void)::listen(listener, 1);
        socklen_t len = sizeof(local);
        (void)::getsockname(listener, reinterpret_cast<sockaddr*>(&local), &len);
        link = std::make_unique<tr::net::tcp_transport_t>("127.0.0.1", ntohs(local.sin_port),
                                                          tr::net::tcp_config_t{});
        link->set_link_state_notifier(&down_latch_t::notify, &latch);
        link->start_receiving();
        peer = ::accept(listener, nullptr, nullptr);
        up = tr::testing::wait_until_up(*link);  // the connect completes on the wait (#2857)
    }
    ~rig_t() {
        link.reset();
        if (peer >= 0) ::close(peer);
        if (listener >= 0) ::close(listener);
    }
    rig_t(const rig_t&) = delete;
    rig_t& operator=(const rig_t&) = delete;

    /** @brief Everything the peer reads until EOF or @p quiet passes with nothing new. */
    std::vector<std::byte> drain(std::chrono::milliseconds quiet, bool& eof) const {
        std::vector<std::byte> out;
        std::vector<std::byte> chunk(64 * 1024);
        eof = false;
        for (;;) {
            pollfd p{.fd = peer, .events = POLLIN, .revents = 0};
            if (::poll(&p, 1, static_cast<int>(quiet.count())) <= 0) return out;
            const ssize_t n = ::recv(peer, chunk.data(), chunk.size(), 0);
            if (n <= 0) {
                eof = true;
                return out;
            }
            out.insert(out.end(), chunk.data(), chunk.data() + n);
        }
    }
};

/** @brief One tcp record as the peer reads it: u32-LE length, then the body. */
std::vector<std::byte> record(std::span<const std::byte> body) {
    std::vector<std::byte> out(4);
    tr::wire::store_le(std::span<std::byte>(out), static_cast<std::uint32_t>(body.size()), 4);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

void test_a_fault_partway_fails_the_connection() {
    std::printf("a write that fails partway through a record fails the connection:\n");
    rig_t r;
    check(r.up && r.peer >= 0, "the tcp link connected and the peer accepted");
    const std::vector<std::byte> big(8u * 1024u * 1024u, std::byte{0x11});
    arm(1);  // the first attempt moves what the window takes; the next one is refused
    r.link->send(big);
    check(g_fired.load() == 1, "instrument live: the attempt after the first was refused");
    check(r.latch.wait(4s) && !r.link->link_up(), "the link went down, as for a dead peer");
    const std::vector<std::byte> later(16, std::byte{0x77});
    r.link->send(later);
    bool eof = false;
    const auto got = r.drain(2s, eof);
    std::printf("       the peer read %zu of the record's %zu bytes, then %s\n", got.size(),
                big.size() + 4, eof ? "EOF" : "silence");
    check(!got.empty() && got.size() < big.size() + 4, "the record was cut short on the wire");
    check(eof, "and the connection ended there");
    bool clean = true;
    for (std::size_t i = 4; clean && i < got.size(); ++i) clean = got[i] == std::byte{0x11};
    check(clean, "no byte of a later record followed the cut");
}

void test_a_fault_resuming_a_held_record_fails_the_connection() {
    std::printf("a write that fails resuming a part-sent, held record fails the connection:\n");
    rig_t r;
    check(r.up && r.peer >= 0, "the tcp link connected and the peer accepted");
    const std::vector<std::byte> big(8u * 1024u * 1024u, std::byte{0x44});
    // The send returns once the socket is full, however many attempts that took, with the rest of
    // the 8 MiB held: the fault is armed only then, so the attempt it refuses is a resume,
    // whatever the kernel moved in between.
    r.link->send(big);
    check(r.link->link_up() && !r.latch.now(), "the record is held part-sent, link up");
    arm(0);
    // The peer reads, the socket turns writable, and the driving thread resumes the record.
    bool eof = false;
    const auto got = r.drain(2s, eof);
    check(g_fired.load() == 1 && g_fired_on.load() != std::this_thread::get_id(),
          "instrument live: the resume was refused, on the driving thread");
    check(r.latch.wait(4s) && !r.link->link_up(), "the link went down, as for a dead peer");
    std::printf("       the peer read %zu of the record's %zu bytes, then %s\n", got.size(),
                big.size() + 4, eof ? "EOF" : "silence");
    check(!got.empty() && got.size() < big.size() + 4 && eof,
          "the record was cut short and the connection ended there");
}

void test_a_fault_before_any_byte_costs_only_the_record() {
    std::printf("a write that fails before the record's first byte costs only that record:\n");
    rig_t r;
    check(r.up && r.peer >= 0, "the tcp link connected and the peer accepted");
    const auto before = tr::net::write_fault_stats();
    const std::vector<std::byte> lost(32, std::byte{0x22});
    arm(0);  // the first attempt is refused
    r.link->send(lost);
    check(g_fired.load() == 1, "instrument live: the record's first attempt was refused");
    check(tr::net::write_fault_stats().malformed_calls == before.malformed_calls + 1,
          "counted as one malformed call");
    const std::vector<std::byte> next(32, std::byte{0x33});
    r.link->send(next);
    bool eof = false;
    const auto got = r.drain(500ms, eof);
    check(got == record(next), "the next record arrived whole, and nothing of the refused one");
    check(!eof && r.link->link_up() && !r.latch.now(), "on the same connection, still up");
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    std::printf("== #3130: a stream write cut partway fails the connection ==\n");
    if constexpr (!tr::graph::config_t::kFaultInjection)
        return tr::testing::skipped("stream_partial_fault",
                                    "this build compiled the fault-injection hooks out");
    tr::detail::write_fault_inject_hook_t::hook = &fault_after_pass;
    test_a_fault_partway_fails_the_connection();
    test_a_fault_resuming_a_held_record_fails_the_connection();
    test_a_fault_before_any_byte_costs_only_the_record();
    return tr::testing::summary("stream_partial_fault");
}
