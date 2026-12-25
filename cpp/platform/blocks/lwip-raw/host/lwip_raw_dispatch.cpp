/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The socket calls of a Linux process routed to the lwip-raw block's descriptor table
 *        (#2149), on lwIP's Unix port built `NO_SYS` 1: every IPv4 socket is the table's, and a
 *        call on one of its descriptors (`tr::net::raw::owns`) goes there.
 *
 * The host stand-in for what a bare-metal platform does by name: the links and the stream
 * endpoint call `socket`, `recvmsg`, `close` through the socket seam, unchanged, and the
 * executable is linked with `--wrap` for each call below (lwip-raw.cmake), so a call from any of
 * its objects lands here; one on another descriptor (a file, an `AF_UNIX` socket) goes on to
 * the C library. The fortified forms glibc substitutes for a read of a known-size buffer are
 * routed too. lwIP has no `dup2`, so one that names a table descriptor fails with `EBADF`.
 */
#include <fcntl.h>

#include <cerrno>
#include <cstdarg>
#include <cstddef>

#include "raw_socket.hpp"

namespace raw = tr::net::raw;

extern "C" {

/** @name The C library's calls, as the linker's `--wrap` names them. */
/** @{ */
int __real_socket(int domain, int type, int protocol);
int __real_bind(int fd, const sockaddr* addr, socklen_t len);
int __real_listen(int fd, int backlog);
int __real_accept(int fd, sockaddr* addr, socklen_t* len);
int __real_connect(int fd, const sockaddr* addr, socklen_t len);
int __real_shutdown(int fd, int how);
int __real_close(int fd);
int __real_dup2(int from, int to);
ssize_t __real_recv(int fd, void* buf, size_t n, int flags);
ssize_t __real___recv_chk(int fd, void* buf, size_t n, size_t buflen, int flags);
ssize_t __real_recvfrom(int fd, void* buf, size_t n, int flags, sockaddr* from, socklen_t* fromlen);
ssize_t __real___recvfrom_chk(int fd, void* buf, size_t n, size_t buflen, int flags, sockaddr* from,
                              socklen_t* fromlen);
ssize_t __real_recvmsg(int fd, msghdr* msg, int flags);
ssize_t __real_send(int fd, const void* buf, size_t n, int flags);
ssize_t __real_sendto(int fd, const void* buf, size_t n, int flags, const sockaddr* to,
                      socklen_t tolen);
ssize_t __real_sendmsg(int fd, const msghdr* msg, int flags);
int __real_getsockopt(int fd, int level, int name, void* val, socklen_t* len);
int __real_setsockopt(int fd, int level, int name, const void* val, socklen_t len);
int __real_getsockname(int fd, sockaddr* addr, socklen_t* len);
int __real_getpeername(int fd, sockaddr* addr, socklen_t* len);
int __real_fcntl(int fd, int cmd, ...);
int __real_fcntl64(int fd, int cmd, ...);
/** @} */

/** @name The routed calls. */
/** @{ */

/** @brief `socket`: every `AF_INET` socket is the table's. */
int __wrap_socket(int domain, int type, int protocol) {
    return domain == AF_INET ? raw::socket(domain, type, protocol)
                             : __real_socket(domain, type, protocol);
}

/** @brief `bind`. */
int __wrap_bind(int fd, const sockaddr* addr, socklen_t len) {
    return raw::owns(fd) ? raw::bind(fd, addr, len) : __real_bind(fd, addr, len);
}

/** @brief `listen`. */
int __wrap_listen(int fd, int backlog) {
    return raw::owns(fd) ? raw::listen(fd, backlog) : __real_listen(fd, backlog);
}

/** @brief `accept`. */
int __wrap_accept(int fd, sockaddr* addr, socklen_t* len) {
    return raw::owns(fd) ? raw::accept(fd, addr, len) : __real_accept(fd, addr, len);
}

/** @brief `connect`. */
int __wrap_connect(int fd, const sockaddr* addr, socklen_t len) {
    return raw::owns(fd) ? raw::connect(fd, addr, len) : __real_connect(fd, addr, len);
}

/** @brief `shutdown`. */
int __wrap_shutdown(int fd, int how) {
    return raw::owns(fd) ? raw::shutdown(fd, how) : __real_shutdown(fd, how);
}

/** @brief `close`. */
int __wrap_close(int fd) { return raw::owns(fd) ? raw::close(fd) : __real_close(fd); }

/** @brief `dup2`: refused for a table descriptor, as lwIP has none. */
int __wrap_dup2(int from, int to) {
    if (!raw::owns(from) && !raw::owns(to)) return __real_dup2(from, to);
    errno = EBADF;
    return -1;
}

/** @brief `recvmsg`. */
ssize_t __wrap_recvmsg(int fd, msghdr* msg, int flags) {
    return raw::owns(fd) ? raw::recvmsg(fd, msg, flags) : __real_recvmsg(fd, msg, flags);
}

/** @brief `recvfrom`, as a `recvmsg` of one entry. */
ssize_t __wrap_recvfrom(int fd, void* buf, size_t n, int flags, sockaddr* from,
                        socklen_t* fromlen) {
    if (!raw::owns(fd)) return __real_recvfrom(fd, buf, n, flags, from, fromlen);
    iovec v{buf, n};
    msghdr msg{};
    msg.msg_name = from;
    msg.msg_namelen = fromlen != nullptr ? *fromlen : 0;
    msg.msg_iov = &v;
    msg.msg_iovlen = 1;
    const ssize_t got = raw::recvmsg(fd, &msg, flags);
    if (fromlen != nullptr) *fromlen = msg.msg_namelen;
    return got;
}

/** @brief `__recvfrom_chk`. */
ssize_t __wrap___recvfrom_chk(int fd, void* buf, size_t n, size_t buflen, int flags, sockaddr* from,
                              socklen_t* fromlen) {
    return raw::owns(fd) ? __wrap_recvfrom(fd, buf, n < buflen ? n : buflen, flags, from, fromlen)
                         : __real___recvfrom_chk(fd, buf, n, buflen, flags, from, fromlen);
}

/** @brief `recv`. */
ssize_t __wrap_recv(int fd, void* buf, size_t n, int flags) {
    return raw::owns(fd) ? __wrap_recvfrom(fd, buf, n, flags, nullptr, nullptr)
                         : __real_recv(fd, buf, n, flags);
}

/** @brief `__recv_chk`. */
ssize_t __wrap___recv_chk(int fd, void* buf, size_t n, size_t buflen, int flags) {
    return raw::owns(fd)
               ? __wrap_recvfrom(fd, buf, n < buflen ? n : buflen, flags, nullptr, nullptr)
               : __real___recv_chk(fd, buf, n, buflen, flags);
}

/** @brief `sendmsg`. */
ssize_t __wrap_sendmsg(int fd, const msghdr* msg, int flags) {
    return raw::owns(fd) ? raw::sendmsg(fd, msg, flags) : __real_sendmsg(fd, msg, flags);
}

/** @brief `sendto`, as a `sendmsg` of one entry. */
ssize_t __wrap_sendto(int fd, const void* buf, size_t n, int flags, const sockaddr* to,
                      socklen_t tolen) {
    if (!raw::owns(fd)) return __real_sendto(fd, buf, n, flags, to, tolen);
    iovec v{const_cast<void*>(buf), n};
    msghdr msg{};
    msg.msg_name = const_cast<sockaddr*>(to);
    msg.msg_namelen = tolen;
    msg.msg_iov = &v;
    msg.msg_iovlen = 1;
    return raw::sendmsg(fd, &msg, flags);
}

/** @brief `send`. */
ssize_t __wrap_send(int fd, const void* buf, size_t n, int flags) {
    return raw::owns(fd) ? __wrap_sendto(fd, buf, n, flags, nullptr, 0)
                         : __real_send(fd, buf, n, flags);
}

/** @brief `getsockopt`. */
int __wrap_getsockopt(int fd, int level, int name, void* val, socklen_t* len) {
    return raw::owns(fd) ? raw::getsockopt(fd, level, name, val, len)
                         : __real_getsockopt(fd, level, name, val, len);
}

/** @brief `setsockopt`. */
int __wrap_setsockopt(int fd, int level, int name, const void* val, socklen_t len) {
    return raw::owns(fd) ? raw::setsockopt(fd, level, name, val, len)
                         : __real_setsockopt(fd, level, name, val, len);
}

/** @brief `getsockname`. */
int __wrap_getsockname(int fd, sockaddr* addr, socklen_t* len) {
    return raw::owns(fd) ? raw::getsockname(fd, addr, len) : __real_getsockname(fd, addr, len);
}

/** @brief `getpeername`. */
int __wrap_getpeername(int fd, sockaddr* addr, socklen_t* len) {
    return raw::owns(fd) ? raw::getpeername(fd, addr, len) : __real_getpeername(fd, addr, len);
}

// fcntl's third argument is an int or a pointer; both travel in one integer register on the
// hosts this builds for, so it is read and passed on as a long, as lwip-unix's dispatch does.

/** @brief `fcntl`. */
int __wrap_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    const long arg = va_arg(ap, long);
    va_end(ap);
    return raw::owns(fd) ? raw::fcntl(fd, cmd, static_cast<int>(arg)) : __real_fcntl(fd, cmd, arg);
}

/** @brief `fcntl64`. */
int __wrap_fcntl64(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    const long arg = va_arg(ap, long);
    va_end(ap);
    return raw::owns(fd) ? raw::fcntl(fd, cmd, static_cast<int>(arg))
                         : __real_fcntl64(fd, cmd, arg);
}

/** @} */

}  // extern "C"
