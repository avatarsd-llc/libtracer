/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwip-raw block's descriptor table and its BSD calls over raw pcbs (#2149); see
 *        raw_socket.hpp.
 *
 * Every function here, and every lwIP callback it registers, runs under lwIP's core: the
 * application's main loop with `NO_SYS` 1. They are the block's every raw-API call, so a build
 * that takes the core lock (`LOCK_TCPIP_CORE`, #3354) takes it around these alone, and the
 * callbacks are where such a build rings its driver.
 */

#include "raw_socket.hpp"

#include <fcntl.h>
#include <lwip/ip_addr.h>
#include <lwip/pbuf.h>
#include <lwip/tcp.h>
#include <lwip/udp.h>
#include <netinet/tcp.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <span>
#include <utility>

#include "libtracer/platform/wait.hpp"
#include "tcp_send.hpp"

namespace tr::net::raw {

// A stream's unread bytes are one pbuf chain, read at 16-bit offsets: the chain's length,
// `tot_len`, is 16 bits, and the peer's window bounds the unread bytes, so the window must fit.
static_assert(TCP_WND <= 0xFFFF,
              "raw_socket.cpp keeps a stream's unread bytes in one pbuf chain read at 16-bit "
              "offsets: TCP_WND (with window scaling) must not exceed 65535");

namespace {

/** @brief What a record holds. */
enum class kind_t : std::uint8_t {
    FREE,    /**< @brief Nothing: the record serves the next descriptor. */
    TCP,     /**< @brief A stream: dialled, accepted (queued until `accept`) or fresh. */
    LISTEN,  /**< @brief A listener. */
    UDP,     /**< @brief A datagram socket. */
    CLOSING, /**< @brief Closed by the application, its pins held until lwIP frees them. */
};

/**
 * @brief One descriptor's record: about 120 B on a 32-bit target with the default pin ledger,
 *        most of it the TCP send side's.
 */
struct desc_t {
    void* pcb = nullptr;              /**< @brief The `tcp_pcb` or `udp_pcb`; null once failed. */
    pbuf* rx = nullptr;               /**< @brief TCP: the unread chain; UDP: the held datagram. */
    ip_addr_t from{};                 /**< @brief UDP: the held datagram's source. */
    std::uint16_t from_port = 0;      /**< @brief UDP: its source port. */
    kind_t kind = kind_t::FREE;       /**< @brief What the record holds. */
    std::uint8_t err = 0;             /**< @brief The `errno` that failed the socket, or 0. */
    bool connected = false;           /**< @brief TCP: the handshake completed. */
    bool rd_end = false;              /**< @brief The read side ended: the peer's FIN, or a
                                           `shutdown` of it, after which arrivals are dropped. */
    std::uint8_t queue = 0;           /**< @brief LISTEN: its first queued connection's index + 1;
                                           TCP while queued: the next one's; else 0. */
    std::uint32_t refused = 0;        /**< @brief LISTEN: connections reset, no record or pcb. */
    std::uint32_t dropped = 0;        /**< @brief UDP: datagrams dropped, one already held. */
    detail::tcp_send_t<> tx{nullptr}; /**< @brief TCP: the send side and its pins (#3353). */
};

/** @brief The table, sized at build time and never grown. */
std::array<desc_t, kSockets> g_table{};

/** @brief @p fd 's open record, or null. */
desc_t* find(int fd) noexcept {
    if (!owns(fd)) return nullptr;
    desc_t& d = g_table[static_cast<std::size_t>(fd - kFdBase)];
    return d.kind == kind_t::FREE || d.kind == kind_t::CLOSING ? nullptr : &d;
}

/** @brief @p d 's descriptor. */
int fd_of(const desc_t& d) noexcept { return kFdBase + static_cast<int>(&d - g_table.data()); }

/** @brief Set `errno` to @p e and answer -1, as a failed BSD call does. */
int fail(int e) noexcept {
    errno = e;
    return -1;
}

/** @brief lwIP's error as the `errno` a socket call reports. */
int errno_of(err_t e) noexcept {
    static constexpr std::array<std::uint8_t, 17> kMap = {
        0,      ENOBUFS,      ENOBUFS,    ETIMEDOUT, EHOSTUNREACH, EINPROGRESS,
        EINVAL, EWOULDBLOCK,  EADDRINUSE, EALREADY,  EISCONN,      ENOTCONN,
        EIO,    ECONNABORTED, ECONNRESET, ENOTCONN,  EIO};
    const auto i = static_cast<std::size_t>(-e);
    return i < kMap.size() ? kMap[i] : EIO;
}

/** @brief A free record, which holds nothing, given @p kind and @p pcb . */
desc_t* claim(kind_t kind, void* pcb) noexcept {
    const auto it = std::ranges::find(g_table, kind_t::FREE, &desc_t::kind);
    if (it == g_table.end()) return nullptr;
    it->kind = kind;
    it->pcb = pcb;
    return &*it;
}

/** @brief @p d serves the next descriptor: whatever it still holds of lwIP's goes back. */
void release(desc_t& d) noexcept {
    if (d.rx != nullptr) pbuf_free(d.rx);
    // Its send side is done here (never bound, aborted, or freed by lwIP), so destroying it
    // aborts nothing.
    std::destroy_at(&d);
    std::construct_at(&d);
}

/** @brief A closing record whose send side lwIP no longer names is free. */
void settle(desc_t& d) noexcept {
    if (d.kind == kind_t::CLOSING && d.tx.done()) release(d);
}

/** @brief @p sa as lwIP's address and host-order port; false when it is no `sockaddr_in`. */
bool addr_of(const ::sockaddr* sa, ::socklen_t len, ip_addr_t& ip, u16_t& port) noexcept {
    if (sa == nullptr || len < sizeof(::sockaddr_in) || sa->sa_family != AF_INET) return false;
    ::sockaddr_in in{};
    std::memcpy(&in, sa, sizeof(in));
    ip_addr_set_ip4_u32_val(ip, in.sin_addr.s_addr);
    port = lwip_ntohs(in.sin_port);
    return true;
}

/** @brief Write @p ip and @p port to the caller's @p sa , truncated to @p len as BSD does. */
void put_addr(const ip_addr_t& ip, u16_t port, ::sockaddr* sa, ::socklen_t* len) noexcept {
    if (sa == nullptr || len == nullptr) return;
    ::sockaddr_in in{};
    in.sin_family = AF_INET;
    in.sin_port = lwip_htons(port);
    in.sin_addr.s_addr = ip4_addr_get_u32(ip_2_ip4(&ip));
    std::memcpy(sa, &in, std::min<std::size_t>(*len, sizeof(in)));
    *len = sizeof(in);
}

/** @name lwIP's callbacks: each changes one record, which the next pass reads. */
/** @{ */

/** @brief `tcp_recv`: queue @p p on the record, unread and unacknowledged to the window, or
 *         note the peer's FIN; a read side already shut takes it and drops it. */
err_t on_recv(void* arg, tcp_pcb* pcb, pbuf* p, err_t /*err*/) {
    desc_t& d = *static_cast<desc_t*>(arg);
    if (p == nullptr) {
        d.rd_end = true;
    } else if (d.rd_end) {
        tcp_recved(pcb, p->tot_len);
        pbuf_free(p);
    } else if (d.rx == nullptr) {
        d.rx = p;
    } else {
        pbuf_cat(d.rx, p);
    }
    return ERR_OK;
}

/** @brief `tcp_sent`: the peer acknowledged @p len bytes, which releases what they pinned
 *         (#3353); the send room it frees makes the stream writable. */
err_t on_sent(void* arg, tcp_pcb* /*pcb*/, u16_t len) {
    desc_t& d = *static_cast<desc_t*>(arg);
    d.tx.on_sent(len);
    if (d.tx.done()) d.pcb = nullptr;  // a closing record's last pin: lwIP has the pcb
    settle(d);
    return ERR_OK;
}

/** @brief `tcp_err`: lwIP freed the pcb and its segments, so every pin goes (#3353) and the
 *         socket reports the failure. */
void on_err(void* arg, err_t err) {
    desc_t& d = *static_cast<desc_t*>(arg);
    d.tx.on_err();
    d.pcb = nullptr;
    d.err =
        static_cast<std::uint8_t>(err == ERR_RST && !d.connected ? ECONNREFUSED : errno_of(err));
    settle(d);
}

/** @brief The dial completed: the stream is writable. */
err_t on_connected(void* arg, tcp_pcb* /*pcb*/, err_t /*err*/) {
    static_cast<desc_t*>(arg)->connected = true;
    return ERR_OK;
}

/** @brief Bind @p d 's send side to @p pcb (#3353), before any byte is written, and name @p d
 *         in the pcb's stream callbacks. The send side was never bound, so replacing it aborts
 *         nothing. */
void hook_tcp(desc_t& d, tcp_pcb* pcb) noexcept {
    std::destroy_at(&d.tx);
    std::construct_at(&d.tx, pcb);
    tcp_arg(pcb, &d);
    tcp_recv(pcb, &on_recv);
    tcp_sent(pcb, &on_sent);
    tcp_err(pcb, &on_err);
}

/** @brief `tcp_accept`: give the connection a record and queue it on the listener; with none
 *         free, or no pcb from lwIP, refuse it, counted (lwIP resets it). */
err_t on_accept(void* arg, tcp_pcb* pcb, err_t err) {
    desc_t& l = *static_cast<desc_t*>(arg);
    desc_t* const d = err == ERR_OK && pcb != nullptr ? claim(kind_t::TCP, pcb) : nullptr;
    if (d == nullptr) {
        ++l.refused;
        return ERR_MEM;
    }
    d->connected = true;
    hook_tcp(*d, pcb);
    std::uint8_t* tail = &l.queue;
    while (*tail != 0) tail = &g_table[*tail - 1U].queue;
    *tail = static_cast<std::uint8_t>(d - g_table.data() + 1);
    return ERR_OK;
}

/** @brief `udp_recv`: hold @p p , or drop it, counted, while one is held. */
void on_datagram(void* arg, udp_pcb* /*pcb*/, pbuf* p, const ip_addr_t* addr, u16_t port) {
    desc_t& d = *static_cast<desc_t*>(arg);
    if (d.rx != nullptr || d.rd_end) {
        ++d.dropped;
        pbuf_free(p);
        return;
    }
    d.rx = p;
    ip_addr_copy(d.from, *addr);
    d.from_port = port;
}

/** @} */

/** @brief The record's pcb as a stream's. */
tcp_pcb* tcp_of(const desc_t& d) noexcept { return static_cast<tcp_pcb*>(d.pcb); }
/** @brief The record's pcb as a datagram socket's. */
udp_pcb* udp_of(const desc_t& d) noexcept { return static_cast<udp_pcb*>(d.pcb); }

/** @brief Copy what @p p holds into @p msg 's entries, in order; the bytes copied. */
std::size_t copy_out(const pbuf* p, const ::msghdr& msg) noexcept {
    std::size_t got = 0;
    for (const ::iovec& v : std::span(msg.msg_iov, msg.msg_iovlen))
        got += pbuf_copy_partial(p, v.iov_base,
                                 static_cast<u16_t>(std::min<std::size_t>(v.iov_len, 0xFFFFU)),
                                 static_cast<u16_t>(got));
    return got;
}

/** @brief A stream's read: what is queued, else the end of the stream, the failure or
 *         `EAGAIN`. Taken bytes reopen the window. */
::ssize_t read_stream(desc_t& d, ::msghdr& msg, int flags) noexcept {
    if (d.rx == nullptr) return d.rd_end ? 0 : fail(d.err != 0 ? d.err : EAGAIN);
    const std::size_t got = copy_out(d.rx, msg);
    if ((flags & MSG_PEEK) == 0) {
        d.rx = pbuf_free_header(d.rx, static_cast<u16_t>(got));
        if (d.pcb != nullptr) tcp_recved(tcp_of(d), static_cast<u16_t>(got));
    }
    return static_cast<::ssize_t>(got);
}

/** @brief A datagram socket's read: the held datagram, its source and `MSG_TRUNC` when the
 *         entries are shorter; else end of stream once shut, or `EAGAIN`. */
::ssize_t read_datagram(desc_t& d, ::msghdr& msg, int flags) noexcept {
    if (d.rx == nullptr) return d.rd_end ? 0 : fail(EAGAIN);
    const std::size_t got = copy_out(d.rx, msg);
    if (got < d.rx->tot_len) msg.msg_flags |= MSG_TRUNC;
    put_addr(d.from, d.from_port, static_cast<::sockaddr*>(msg.msg_name), &msg.msg_namelen);
    if ((flags & MSG_PEEK) == 0) {
        pbuf_free(d.rx);
        d.rx = nullptr;
    }
    return static_cast<::ssize_t>(got);
}

/** @brief A datagram: the entries copied into one pbuf, sent to @p msg 's address or to the
 *         socket's peer. */
::ssize_t send_datagram(desc_t& d, const ::msghdr& msg) noexcept {
    const std::span<const ::iovec> vec(msg.msg_iov, msg.msg_iovlen);
    std::size_t total = 0;
    for (const ::iovec& v : vec) total += v.iov_len;
    if (total > 0xFFFFU) return fail(EMSGSIZE);
    pbuf* const p = pbuf_alloc(PBUF_TRANSPORT, static_cast<u16_t>(total), PBUF_RAM);
    if (p == nullptr) return fail(ENOBUFS);
    std::size_t at = 0;
    for (const ::iovec& v : vec) {
        // An empty entry may have no base, which pbuf_take_at refuses.
        if (v.iov_len != 0)
            (void)pbuf_take_at(p, v.iov_base, static_cast<u16_t>(v.iov_len),
                               static_cast<u16_t>(at));
        at += v.iov_len;
    }
    ip_addr_t ip{};
    u16_t port = 0;
    const err_t e = addr_of(static_cast<const ::sockaddr*>(msg.msg_name), msg.msg_namelen, ip, port)
                        ? udp_sendto(udp_of(d), p, &ip, port)
                        : udp_send(udp_of(d), p);
    pbuf_free(p);
    return e == ERR_OK ? static_cast<::ssize_t>(total) : fail(errno_of(e));
}

}  // namespace

int socket(int domain, int type, int /*protocol*/) noexcept {
    if (domain != AF_INET) return fail(EAFNOSUPPORT);
    const int base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (base != SOCK_STREAM && base != SOCK_DGRAM) return fail(EPROTONOSUPPORT);
    desc_t* const d = claim(base == SOCK_STREAM ? kind_t::TCP : kind_t::UDP, nullptr);
    if (d == nullptr) return fail(EMFILE);
    if (base == SOCK_STREAM) {
        // Its callbacks and send side are bound at connect: a listener never takes them.
        d->pcb = tcp_new();
    } else {
        udp_pcb* const pcb = udp_new();
        d->pcb = pcb;
        if (pcb != nullptr) udp_recv(pcb, &on_datagram, d);
    }
    if (d->pcb != nullptr) return fd_of(*d);
    release(*d);
    return fail(ENOBUFS);
}

int bind(int fd, const ::sockaddr* addr, ::socklen_t len) noexcept {
    desc_t* const d = find(fd);
    ip_addr_t ip{};
    u16_t port = 0;
    if (d == nullptr || d->pcb == nullptr) return fail(EBADF);
    if (!addr_of(addr, len, ip, port)) return fail(EINVAL);
    const err_t e =
        d->kind == kind_t::UDP ? udp_bind(udp_of(*d), &ip, port) : tcp_bind(tcp_of(*d), &ip, port);
    return e == ERR_OK ? 0 : fail(errno_of(e));
}

int listen(int fd, int backlog) noexcept {
    desc_t* const d = find(fd);
    if (d == nullptr || d->kind != kind_t::TCP || d->pcb == nullptr) return fail(EBADF);
    err_t e = ERR_OK;
    tcp_pcb* const l = tcp_listen_with_backlog_and_err(
        tcp_of(*d), static_cast<u8_t>(std::clamp(backlog, 1, 255)), &e);
    if (l == nullptr) return fail(errno_of(e));
    // The stream pcb is lwIP's again, freed by the call; the listener takes its place.
    d->kind = kind_t::LISTEN;
    d->pcb = l;
    tcp_arg(l, d);
    tcp_accept(l, &on_accept);
    return 0;
}

int accept(int fd, ::sockaddr* addr, ::socklen_t* len) noexcept {
    desc_t* const l = find(fd);
    if (l == nullptr || l->kind != kind_t::LISTEN) return fail(EBADF);
    if (l->queue == 0) return fail(l->rd_end ? EINVAL : EAGAIN);
    desc_t& d = g_table[l->queue - 1U];
    l->queue = std::exchange(d.queue, 0);
    if (d.pcb != nullptr) put_addr(tcp_of(d)->remote_ip, tcp_of(d)->remote_port, addr, len);
    return fd_of(d);
}

int connect(int fd, const ::sockaddr* addr, ::socklen_t len) noexcept {
    desc_t* const d = find(fd);
    ip_addr_t ip{};
    u16_t port = 0;
    if (d == nullptr || d->pcb == nullptr || d->kind == kind_t::LISTEN) return fail(EBADF);
    if (!addr_of(addr, len, ip, port)) return fail(EINVAL);
    if (d->kind == kind_t::UDP) {
        const err_t e = udp_connect(udp_of(*d), &ip, port);
        return e == ERR_OK ? 0 : fail(errno_of(e));
    }
    if (d->tx.done()) hook_tcp(*d, tcp_of(*d));  // a second dial finds its own, which lwIP refuses
    const err_t e = tcp_connect(tcp_of(*d), &ip, port, &on_connected);
    return fail(e == ERR_OK ? EINPROGRESS : errno_of(e));
}

int shutdown(int fd, int how) noexcept {
    desc_t* const d = find(fd);
    if (d == nullptr) return fail(EBADF);
    d->rd_end = d->rd_end || how != SHUT_WR;
    if (how != SHUT_RD && d->kind == kind_t::TCP && d->pcb != nullptr)
        (void)tcp_shutdown(tcp_of(*d), 0, 1);
    return 0;
}

int close(int fd) noexcept {
    desc_t* const d = find(fd);
    if (d == nullptr) return fail(EBADF);
    switch (d->kind) {
        case kind_t::LISTEN:
            // The connections still queued are reset; the listener goes back to lwIP.
            while (d->queue != 0) {
                desc_t& q = g_table[d->queue - 1U];
                d->queue = q.queue;
                q.tx.abort();
                release(q);
            }
            (void)tcp_close(tcp_of(*d));
            break;
        case kind_t::UDP:
            if (d->pcb != nullptr) udp_remove(udp_of(*d));
            break;
        default:
            // Graceful, through the send side: it keeps the record while pins are held.
            if (d->rx != nullptr) pbuf_free(std::exchange(d->rx, nullptr));
            d->kind = kind_t::CLOSING;
            // A stream never dialled has no callbacks and no send side: lwIP frees it now.
            if (d->tx.done() && d->pcb != nullptr) (void)tcp_close(tcp_of(*d));
            d->tx.close();
            settle(*d);
            return 0;
    }
    release(*d);
    return 0;
}

::ssize_t recvmsg(int fd, ::msghdr* msg, int flags) noexcept {
    desc_t* const d = find(fd);
    if (d == nullptr || d->kind == kind_t::LISTEN) return fail(EBADF);
    msg->msg_flags = 0;
    return d->kind == kind_t::UDP ? read_datagram(*d, *msg, flags) : read_stream(*d, *msg, flags);
}

::ssize_t sendmsg(int fd, const ::msghdr* msg, int flags, const detail::send_pin_t* pin) noexcept {
    desc_t* const d = find(fd);
    if (d == nullptr || d->kind == kind_t::LISTEN) return fail(EBADF);
    if (d->kind == kind_t::UDP) return d->pcb != nullptr ? send_datagram(*d, *msg) : fail(EBADF);
    const auto r = d->tx.write(std::span<const ::iovec>(msg->msg_iov, msg->msg_iovlen), pin,
                               (flags & MSG_MORE) != 0);
    if (r.moved != 0 || r.end == detail::tcp_write_end_t::COMPLETE)
        return static_cast<::ssize_t>(r.moved);
    if (r.end == detail::tcp_write_end_t::FULL) return fail(EAGAIN);
    return fail(d->err != 0 ? d->err : EPIPE);
}

int getsockopt(int fd, int level, int name, void* val, ::socklen_t* len) noexcept {
    const desc_t* const d = find(fd);
    if (d == nullptr) return fail(EBADF);
    if (level != SOL_SOCKET || name != SO_ERROR || len == nullptr || *len < sizeof(int))
        return fail(ENOPROTOOPT);
    const int e = d->err;
    std::memcpy(val, &e, sizeof(e));
    *len = sizeof(e);
    return 0;
}

int setsockopt(int fd, int level, int name, const void* val, ::socklen_t len) noexcept {
    desc_t* const d = find(fd);
    if (d == nullptr || d->pcb == nullptr) return fail(EBADF);
    int on = 0;
    if (val == nullptr || len < sizeof(on)) return fail(EINVAL);
    std::memcpy(&on, val, sizeof(on));
    if (level == SOL_SOCKET && name == SO_REUSEADDR) {
        u8_t& so = d->kind == kind_t::UDP ? udp_of(*d)->so_options : tcp_of(*d)->so_options;
        so = static_cast<u8_t>(on != 0 ? so | SOF_REUSEADDR : so & ~SOF_REUSEADDR);
        return 0;
    }
    if (level != IPPROTO_TCP || name != TCP_NODELAY || d->kind != kind_t::TCP)
        return fail(ENOPROTOOPT);
    tcpflags_t& f = tcp_of(*d)->flags;
    f = static_cast<tcpflags_t>(on != 0 ? f | TF_NODELAY : f & ~TF_NODELAY);
    return 0;
}

int getsockname(int fd, ::sockaddr* addr, ::socklen_t* len) noexcept {
    const desc_t* const d = find(fd);
    if (d == nullptr || d->pcb == nullptr) return fail(EBADF);
    if (d->kind == kind_t::UDP)
        put_addr(udp_of(*d)->local_ip, udp_of(*d)->local_port, addr, len);
    else
        put_addr(tcp_of(*d)->local_ip, tcp_of(*d)->local_port, addr, len);
    return 0;
}

int getpeername(int fd, ::sockaddr* addr, ::socklen_t* len) noexcept {
    const desc_t* const d = find(fd);
    if (d == nullptr || d->pcb == nullptr) return fail(d == nullptr ? EBADF : ENOTCONN);
    if (d->kind == kind_t::UDP && (udp_of(*d)->flags & UDP_FLAGS_CONNECTED) != 0) {
        put_addr(udp_of(*d)->remote_ip, udp_of(*d)->remote_port, addr, len);
        return 0;
    }
    if (d->kind != kind_t::TCP || !d->connected) return fail(ENOTCONN);
    put_addr(tcp_of(*d)->remote_ip, tcp_of(*d)->remote_port, addr, len);
    return 0;
}

int fcntl(int fd, int cmd, int arg) noexcept {
    if (find(fd) == nullptr) return fail(EBADF);
    if (cmd == F_GETFL) return O_RDWR | O_NONBLOCK;
    return cmd == F_SETFL && (arg & O_NONBLOCK) != 0 ? 0 : fail(EINVAL);
}

std::uint8_t ready_of(int fd, bool want_read, bool want_write) noexcept {
    constexpr auto kRead = static_cast<unsigned>(ready_t::READ);
    constexpr auto kWrite = static_cast<unsigned>(ready_t::WRITE);
    constexpr auto kHangup = static_cast<unsigned>(ready_t::HANGUP);
    const unsigned want = (want_read ? kRead : 0U) | (want_write ? kWrite : 0U);
    const unsigned heard = want != 0 ? want | kHangup : 0U;  // a hang-up, only to a waiter
    const desc_t* const d = find(fd);
    if (d == nullptr) return static_cast<std::uint8_t>(heard & (kHangup | kRead));
    // `connected` is a stream's alone, and a connected stream whose pcb lwIP freed has failed;
    // `queue` is set on a listener, and on a connection only while no descriptor names it.
    const unsigned got =
        d->err != 0
            ? kRead | kWrite | kHangup
            : (d->rx != nullptr || d->rd_end || d->queue != 0 ? kRead : 0U) |
                  (d->kind == kind_t::UDP || (d->connected && tcp_sndbuf(tcp_of(*d)) != 0 &&
                                              tcp_sndqueuelen(tcp_of(*d)) < TCP_SND_QUEUELEN)
                       ? kWrite
                       : 0U);
    return static_cast<std::uint8_t>(got & heard);
}

stats_t stats(int fd) noexcept {
    const desc_t* const d = find(fd);
    return d == nullptr ? stats_t{0, 0} : stats_t{d->refused, d->dropped};
}

std::size_t in_use() noexcept {
    return static_cast<std::size_t>(
        std::ranges::count_if(g_table, [](const desc_t& d) { return d.kind != kind_t::FREE; }));
}

}  // namespace tr::net::raw
