/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The BSD socket calls by name, each answered by the lwip-raw block's descriptor table
 *        (#3260): what `lwip_raw_dispatch.cpp` does on a host with the linker's `--wrap`.
 *
 * These are the calls the links and the stream endpoint make, with `recv` and `sendto` as a
 * `recvmsg` and a `sendmsg` of one entry. `close` and `fcntl` replace newlib's, so a descriptor
 * that is not a socket answers `EBADF`: a target with no OS has no other.
 */
#include <lwip/ip4_addr.h>

#include <cstdarg>
#include <cstddef>

#include "raw_socket.hpp"

namespace raw = tr::net::raw;

extern "C" {

int socket(int domain, int type, int protocol) { return raw::socket(domain, type, protocol); }
int bind(int fd, const sockaddr* addr, socklen_t len) { return raw::bind(fd, addr, len); }
int listen(int fd, int backlog) { return raw::listen(fd, backlog); }
int accept(int fd, sockaddr* addr, socklen_t* len) { return raw::accept(fd, addr, len); }
int connect(int fd, const sockaddr* addr, socklen_t len) { return raw::connect(fd, addr, len); }
int shutdown(int fd, int how) { return raw::shutdown(fd, how); }
int close(int fd) { return raw::close(fd); }
ssize_t recvmsg(int fd, msghdr* msg, int flags) { return raw::recvmsg(fd, msg, flags); }
int getsockopt(int fd, int level, int name, void* val, socklen_t* len) {
    return raw::getsockopt(fd, level, name, val, len);
}
int setsockopt(int fd, int level, int name, const void* val, socklen_t len) {
    return raw::setsockopt(fd, level, name, val, len);
}
int getsockname(int fd, sockaddr* addr, socklen_t* len) { return raw::getsockname(fd, addr, len); }
int getpeername(int fd, sockaddr* addr, socklen_t* len) { return raw::getpeername(fd, addr, len); }

ssize_t recv(int fd, void* buf, size_t n, int flags) {
    iovec v{buf, n};
    msghdr msg{};
    msg.msg_iov = &v;
    msg.msg_iovlen = 1;
    return raw::recvmsg(fd, &msg, flags);
}

ssize_t sendto(int fd, const void* buf, size_t n, int flags, const sockaddr* to, socklen_t tolen) {
    iovec v{const_cast<void*>(buf), n};
    msghdr msg{};
    msg.msg_name = const_cast<sockaddr*>(to);
    msg.msg_namelen = tolen;
    msg.msg_iov = &v;
    msg.msg_iovlen = 1;
    return raw::sendmsg(fd, &msg, flags);
}

int fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    const int arg = va_arg(ap, int);
    va_end(ap);
    return raw::fcntl(fd, cmd, arg);
}

/** @brief IPv4 only, as lwIP's own `inet_pton` parses it. */
int inet_pton(int family, const char* text, void* out) {
    return family == AF_INET ? ip4addr_aton(text, static_cast<ip4_addr_t*>(out)) : -1;
}

}  // extern "C"
