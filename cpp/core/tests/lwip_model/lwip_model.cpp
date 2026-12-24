/**
 * @file
 * @brief The host model of lwIP's socket events and FreeRTOS's semaphore (lwip_model.hpp).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#include "lwip_model.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <mutex>
#include <thread>

#include "freertos/semphr.h"
#include "lwip/priv/sockets_priv.h"
#include "lwip/priv/tcpip_priv.h"

namespace tr::testing::lwip_model {
namespace {

/** @brief What lwIP's sockets.c registers on every socket: here nothing, as the marks are
 *         read from the descriptor. */
void sockets_event(netconn* /*conn*/, netconn_evt /*evt*/, u16_t /*len*/) {}

/** @brief The core lock: held by the tcpip thread while it delivers, and by a call. */
std::mutex g_core;
/** @brief Set on a thread inside @ref tcpip_api_call . */
thread_local bool g_in_call = false;
/** @brief Semaphore gives so far. */
std::atomic<std::size_t> g_gives{0};

/** @brief Every socket's netconn and record. */
struct table_t {
    // Indexed by descriptor, a model detail: lwIP's own array is indexed by descriptor less
    // LWIP_SOCKET_OFFSET, which lwip_socket_dbg_get_socket bounds as lwIP does.
    std::array<netconn, FD_SETSIZE> conns{};
    std::array<lwip_sock, FD_SETSIZE> socks{};
    table_t() {
        for (int fd = 0; fd < FD_SETSIZE; ++fd) {
            const auto i = static_cast<std::size_t>(fd);
            conns[i].callback = &sockets_event;
            conns[i].callback_arg.socket = fd;  // lwIP names the descriptor, not the index
            socks[i].conn = {fd, &conns[i]};
            socks[i].rcvevent = {fd, mark_kind_t::RCV};
            socks[i].sendevent = {fd, mark_kind_t::SEND};
            socks[i].errevent = {fd, mark_kind_t::ERR};
        }
    }
};
table_t& table() {
    static table_t t;
    return t;
}

/** @brief The tcpip thread's edge-triggered set; opened with the thread. */
int g_epoll = -1;

/** @brief Each descriptor's watch generation, under the core: an event carries the one it was
 *         watched with, so one for an earlier socket of the same number is dropped. A closed
 *         socket's registration outlives its number while another reference holds its file
 *         (an accepted socket the peer still owns, a dup), and lwIP never tells a reused
 *         socket of its predecessor's events. */
std::array<std::uint32_t, FD_SETSIZE> g_watch_gen{};

/** @brief Deliver @p evt to socket @p fd 's netconn under the core. */
void deliver(int fd, netconn_evt evt) {
    netconn& c = table().conns[static_cast<std::size_t>(fd)];
    c.callback(&c, evt, 0);
}

/** @brief The tcpip thread: each edge the kernel reports is a netconn event. */
void tcpip_thread() {
    std::array<epoll_event, 64> evs{};
    for (;;) {
        const int n = ::epoll_wait(g_epoll, evs.data(), static_cast<int>(evs.size()), -1);
        const std::lock_guard lock(g_core);
        for (int k = 0; k < n; ++k) {
            const std::uint64_t tag = evs[static_cast<std::size_t>(k)].data.u64;
            const int fd = static_cast<int>(tag & 0xFFFF'FFFFU);
            if (fd < 0 || fd >= FD_SETSIZE ||
                g_watch_gen[static_cast<std::size_t>(fd)] != static_cast<std::uint32_t>(tag >> 32U))
                continue;  // an earlier socket of the same number
            const std::uint32_t e = evs[static_cast<std::size_t>(k)].events;
            if ((e & (EPOLLERR | EPOLLHUP)) != 0) deliver(fd, NETCONN_EVT_ERROR);
            if ((e & (EPOLLIN | EPOLLRDHUP)) != 0) deliver(fd, NETCONN_EVT_RCVPLUS);
            if ((e & EPOLLOUT) != 0) deliver(fd, NETCONN_EVT_SENDPLUS);
        }
    }
}

/** @brief Open the set and start the tcpip thread, once. */
void start_tcpip() {
    static const bool started = [] {
        g_epoll = ::epoll_create1(EPOLL_CLOEXEC);
        std::thread(&tcpip_thread).detach();
        return true;
    }();
    (void)started;
}

/** @brief Watch @p fd for edges: added, or kept if it already is. */
void watch(int fd) {
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
    const std::uint32_t gen = ++g_watch_gen[static_cast<std::size_t>(fd)];
    ev.data.u64 = (std::uint64_t{gen} << 32U) | static_cast<std::uint32_t>(fd);
    if (::epoll_ctl(g_epoll, EPOLL_CTL_ADD, fd, &ev) != 0 && errno == EEXIST)
        (void)::epoll_ctl(g_epoll, EPOLL_CTL_MOD, fd, &ev);
}

}  // namespace

conn_t::operator netconn*() const noexcept {
    // A closed descriptor is a socket lwIP has freed: no netconn.
    return ::fcntl(fd, F_GETFD) < 0 ? nullptr : conn;
}

mark_t::operator int() const noexcept {
    pollfd p{fd, POLLIN | POLLOUT, 0};
    if (::poll(&p, 1, 0) != 1) return 0;
    switch (kind) {
        case mark_kind_t::RCV:
            return (p.revents & POLLIN) != 0 ? 1 : 0;
        case mark_kind_t::SEND:
            return (p.revents & POLLOUT) != 0 ? 1 : 0;
        case mark_kind_t::ERR:
            return (p.revents & POLLERR) != 0 ? 1 : 0;
    }
    return 0;
}

std::size_t gives() noexcept { return g_gives.load(); }

void receive_burst(int fd, int n) noexcept {
    const std::lock_guard lock(g_core);
    for (int k = 0; k < n; ++k) deliver(fd, NETCONN_EVT_RCVPLUS);
}

void unwatch(int fd) noexcept { (void)::epoll_ctl(g_epoll, EPOLL_CTL_DEL, fd, nullptr); }

void protect() noexcept { g_core.lock(); }

void unprotect() noexcept { g_core.unlock(); }

}  // namespace tr::testing::lwip_model

using namespace tr::testing::lwip_model;

extern "C" lwip_sock* lwip_socket_dbg_get_socket(int fd) {
    if (fd < LWIP_SOCKET_OFFSET || fd >= FD_SETSIZE) return nullptr;
    const auto i = static_cast<std::size_t>(fd);
    lwip_sock& s = table().socks[i];
    if (g_in_call && s.conn != nullptr) watch(fd);
    return &s;
}

err_t tcpip_api_call(tcpip_api_call_fn fn, tcpip_api_call_data* call) {
    start_tcpip();
    const std::lock_guard lock(g_core);
    g_in_call = true;
    const err_t r = fn(call);
    g_in_call = false;
    return r;
}

SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t* buf) {
    buf->given = false;
    return buf;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks) {
    std::unique_lock lock(s->m);
    const auto given = [s] { return s->given; };
    if (ticks == portMAX_DELAY)
        s->cv.wait(lock, given);
    else if (!s->cv.wait_for(lock, std::chrono::milliseconds(ticks), given))
        return 0;
    s->given = false;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
    g_gives.fetch_add(1);
    // Notified under the lock: the taker's semaphore lives on its stack, and it may leave the
    // moment it sees the token, so nothing here may touch it after the lock is let go.
    const std::lock_guard lock(s->m);
    s->given = true;
    s->cv.notify_one();
    return pdTRUE;
}
