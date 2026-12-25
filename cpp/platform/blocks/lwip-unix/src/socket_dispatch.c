/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The socket calls of a Linux process routed to lwIP's Unix port by descriptor (#3258),
 *        as ESP-IDF's VFS routes a chip's: every IPv4 socket is lwIP's, and a call on a
 *        descriptor at or past `LWIP_SOCKET_OFFSET` goes to lwIP.
 *
 * A link compiles against the POSIX headers and calls `socket`, `sendmsg`, `close`; lwIP is
 * built against the same headers (`LWIP_SOCKET_EXTERNAL_HEADERS`), so its `lwip_*` calls take
 * the same types and flag values. The executable is linked with `--wrap` for each call below
 * (the `lwip_unix` target's link options), so a call from any object of it lands here, and
 * one on another descriptor (a file, an eventfd, an `AF_UNIX` or `AF_CAN` socket) goes on to the
 * C library. The fortified forms glibc substitutes for a read of a known-size buffer
 * (`__recv_chk`, ...) are routed as well, and abort on a read past the buffer as glibc's do.
 *
 * lwIP starts with the first IPv4 socket: `tcpip_init`, which brings up the loopback interface
 * at 127.0.0.1, and the tcpip thread. lwIP has no `dup2`, so one that names an lwIP descriptor
 * fails with EBADF, as on a chip.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/tcpip.h"

/* The C library's calls, as the linker's --wrap names them. */
int __real_socket(int domain, int type, int protocol);
int __real_bind(int fd, const struct sockaddr* addr, socklen_t len);
int __real_listen(int fd, int backlog);
int __real_accept(int fd, struct sockaddr* addr, socklen_t* len);
int __real_connect(int fd, const struct sockaddr* addr, socklen_t len);
int __real_shutdown(int fd, int how);
int __real_close(int fd);
int __real_dup2(int from, int to);
ssize_t __real_recv(int fd, void* buf, size_t n, int flags);
ssize_t __real___recv_chk(int fd, void* buf, size_t n, size_t buflen, int flags);
ssize_t __real_recvfrom(int fd, void* buf, size_t n, int flags, struct sockaddr* from,
                        socklen_t* fromlen);
ssize_t __real___recvfrom_chk(int fd, void* buf, size_t n, size_t buflen, int flags,
                              struct sockaddr* from, socklen_t* fromlen);
ssize_t __real_recvmsg(int fd, struct msghdr* msg, int flags);
ssize_t __real_send(int fd, const void* buf, size_t n, int flags);
ssize_t __real_sendto(int fd, const void* buf, size_t n, int flags, const struct sockaddr* to,
                      socklen_t tolen);
ssize_t __real_sendmsg(int fd, const struct msghdr* msg, int flags);
int __real_getsockopt(int fd, int level, int name, void* val, socklen_t* len);
int __real_setsockopt(int fd, int level, int name, const void* val, socklen_t len);
int __real_getsockname(int fd, struct sockaddr* addr, socklen_t* len);
int __real_getpeername(int fd, struct sockaddr* addr, socklen_t* len);
int __real_fcntl(int fd, int cmd, ...);
int __real_fcntl64(int fd, int cmd, ...);
ssize_t __real_read(int fd, void* buf, size_t n);
ssize_t __real___read_chk(int fd, void* buf, size_t n, size_t buflen);
ssize_t __real_write(int fd, const void* buf, size_t n);
int __real_poll(struct pollfd* fds, nfds_t n, int timeout);
int __real___poll_chk(struct pollfd* fds, nfds_t n, int timeout, size_t fdslen);

/* Their replacements, declared for -Wmissing-prototypes. */
int __wrap_socket(int domain, int type, int protocol);
int __wrap_bind(int fd, const struct sockaddr* addr, socklen_t len);
int __wrap_listen(int fd, int backlog);
int __wrap_accept(int fd, struct sockaddr* addr, socklen_t* len);
int __wrap_connect(int fd, const struct sockaddr* addr, socklen_t len);
int __wrap_shutdown(int fd, int how);
int __wrap_close(int fd);
int __wrap_dup2(int from, int to);
ssize_t __wrap_recv(int fd, void* buf, size_t n, int flags);
ssize_t __wrap___recv_chk(int fd, void* buf, size_t n, size_t buflen, int flags);
ssize_t __wrap_recvfrom(int fd, void* buf, size_t n, int flags, struct sockaddr* from,
                        socklen_t* fromlen);
ssize_t __wrap___recvfrom_chk(int fd, void* buf, size_t n, size_t buflen, int flags,
                              struct sockaddr* from, socklen_t* fromlen);
ssize_t __wrap_recvmsg(int fd, struct msghdr* msg, int flags);
ssize_t __wrap_send(int fd, const void* buf, size_t n, int flags);
ssize_t __wrap_sendto(int fd, const void* buf, size_t n, int flags, const struct sockaddr* to,
                      socklen_t tolen);
ssize_t __wrap_sendmsg(int fd, const struct msghdr* msg, int flags);
int __wrap_getsockopt(int fd, int level, int name, void* val, socklen_t* len);
int __wrap_setsockopt(int fd, int level, int name, const void* val, socklen_t len);
int __wrap_getsockname(int fd, struct sockaddr* addr, socklen_t* len);
int __wrap_getpeername(int fd, struct sockaddr* addr, socklen_t* len);
int __wrap_fcntl(int fd, int cmd, ...);
int __wrap_fcntl64(int fd, int cmd, ...);
ssize_t __wrap_read(int fd, void* buf, size_t n);
ssize_t __wrap___read_chk(int fd, void* buf, size_t n, size_t buflen);
ssize_t __wrap_write(int fd, const void* buf, size_t n);
int __wrap_poll(struct pollfd* fds, nfds_t n, int timeout);
int __wrap___poll_chk(struct pollfd* fds, nfds_t n, int timeout, size_t fdslen);

/* glibc's report of a fortified call past its buffer: it aborts the process. A routed call is
   checked as glibc checks it, so this build hides no overflow the C library's would catch. */
void __chk_fail(void) __attribute__((noreturn));

/** @brief Whether @p fd is one of lwIP's descriptors. */
static int is_lwip(int fd) { return fd >= LWIP_SOCKET_OFFSET; }

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_up_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_up_cv = PTHREAD_COND_INITIALIZER;
static int g_up = 0;

/** @brief On the tcpip thread, once lwIP is up. */
static void started(void* arg) {
    (void)arg;
    pthread_mutex_lock(&g_up_m);
    g_up = 1;
    pthread_cond_broadcast(&g_up_cv);
    pthread_mutex_unlock(&g_up_m);
}

/** @brief Start lwIP and its tcpip thread, and wait until it runs. */
static void start(void) {
    tcpip_init(started, NULL);
    pthread_mutex_lock(&g_up_m);
    while (!g_up) pthread_cond_wait(&g_up_cv, &g_up_m);
    pthread_mutex_unlock(&g_up_m);
}

int __wrap_socket(int domain, int type, int protocol) {
    if (domain != AF_INET) return __real_socket(domain, type, protocol);
    pthread_once(&g_once, start);
    const int fd = lwip_socket(domain, type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC), protocol);
    if (fd >= 0 && (type & SOCK_NONBLOCK) != 0) (void)lwip_fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

int __wrap_bind(int fd, const struct sockaddr* addr, socklen_t len) {
    return is_lwip(fd) ? lwip_bind(fd, addr, len) : __real_bind(fd, addr, len);
}

int __wrap_listen(int fd, int backlog) {
    return is_lwip(fd) ? lwip_listen(fd, backlog) : __real_listen(fd, backlog);
}

int __wrap_accept(int fd, struct sockaddr* addr, socklen_t* len) {
    return is_lwip(fd) ? lwip_accept(fd, addr, len) : __real_accept(fd, addr, len);
}

int __wrap_connect(int fd, const struct sockaddr* addr, socklen_t len) {
    return is_lwip(fd) ? lwip_connect(fd, addr, len) : __real_connect(fd, addr, len);
}

int __wrap_shutdown(int fd, int how) {
    return is_lwip(fd) ? lwip_shutdown(fd, how) : __real_shutdown(fd, how);
}

int __wrap_close(int fd) { return is_lwip(fd) ? lwip_close(fd) : __real_close(fd); }

int __wrap_dup2(int from, int to) {
    if (!is_lwip(from) && !is_lwip(to)) return __real_dup2(from, to);
    errno = EBADF;
    return -1;
}

ssize_t __wrap_recv(int fd, void* buf, size_t n, int flags) {
    return is_lwip(fd) ? lwip_recv(fd, buf, n, flags) : __real_recv(fd, buf, n, flags);
}

ssize_t __wrap___recv_chk(int fd, void* buf, size_t n, size_t buflen, int flags) {
    if (!is_lwip(fd)) return __real___recv_chk(fd, buf, n, buflen, flags);
    if (n > buflen) __chk_fail();
    return lwip_recv(fd, buf, n, flags);
}

ssize_t __wrap_recvfrom(int fd, void* buf, size_t n, int flags, struct sockaddr* from,
                        socklen_t* fromlen) {
    return is_lwip(fd) ? lwip_recvfrom(fd, buf, n, flags, from, fromlen)
                       : __real_recvfrom(fd, buf, n, flags, from, fromlen);
}

ssize_t __wrap___recvfrom_chk(int fd, void* buf, size_t n, size_t buflen, int flags,
                              struct sockaddr* from, socklen_t* fromlen) {
    if (!is_lwip(fd)) return __real___recvfrom_chk(fd, buf, n, buflen, flags, from, fromlen);
    if (n > buflen) __chk_fail();
    return lwip_recvfrom(fd, buf, n, flags, from, fromlen);
}

ssize_t __wrap_recvmsg(int fd, struct msghdr* msg, int flags) {
    return is_lwip(fd) ? lwip_recvmsg(fd, msg, flags) : __real_recvmsg(fd, msg, flags);
}

ssize_t __wrap_send(int fd, const void* buf, size_t n, int flags) {
    return is_lwip(fd) ? lwip_send(fd, buf, n, flags) : __real_send(fd, buf, n, flags);
}

ssize_t __wrap_sendto(int fd, const void* buf, size_t n, int flags, const struct sockaddr* to,
                      socklen_t tolen) {
    return is_lwip(fd) ? lwip_sendto(fd, buf, n, flags, to, tolen)
                       : __real_sendto(fd, buf, n, flags, to, tolen);
}

ssize_t __wrap_sendmsg(int fd, const struct msghdr* msg, int flags) {
    return is_lwip(fd) ? lwip_sendmsg(fd, msg, flags) : __real_sendmsg(fd, msg, flags);
}

int __wrap_getsockopt(int fd, int level, int name, void* val, socklen_t* len) {
    return is_lwip(fd) ? lwip_getsockopt(fd, level, name, val, len)
                       : __real_getsockopt(fd, level, name, val, len);
}

int __wrap_setsockopt(int fd, int level, int name, const void* val, socklen_t len) {
    return is_lwip(fd) ? lwip_setsockopt(fd, level, name, val, len)
                       : __real_setsockopt(fd, level, name, val, len);
}

int __wrap_getsockname(int fd, struct sockaddr* addr, socklen_t* len) {
    return is_lwip(fd) ? lwip_getsockname(fd, addr, len) : __real_getsockname(fd, addr, len);
}

int __wrap_getpeername(int fd, struct sockaddr* addr, socklen_t* len) {
    return is_lwip(fd) ? lwip_getpeername(fd, addr, len) : __real_getpeername(fd, addr, len);
}

/* fcntl's third argument is an int or a pointer; both travel in one integer register on the
   hosts this builds for, so it is read and passed on as a long. lwIP takes F_GETFL and
   F_SETFL with O_NONBLOCK, as a chip's VFS does. */
int __wrap_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    const long arg = va_arg(ap, long);
    va_end(ap);
    return is_lwip(fd) ? lwip_fcntl(fd, cmd, (int)arg) : __real_fcntl(fd, cmd, arg);
}

int __wrap_fcntl64(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    const long arg = va_arg(ap, long);
    va_end(ap);
    return is_lwip(fd) ? lwip_fcntl(fd, cmd, (int)arg) : __real_fcntl64(fd, cmd, arg);
}

ssize_t __wrap_read(int fd, void* buf, size_t n) {
    return is_lwip(fd) ? lwip_read(fd, buf, n) : __real_read(fd, buf, n);
}

ssize_t __wrap___read_chk(int fd, void* buf, size_t n, size_t buflen) {
    if (!is_lwip(fd)) return __real___read_chk(fd, buf, n, buflen);
    if (n > buflen) __chk_fail();
    return lwip_read(fd, buf, n);
}

ssize_t __wrap_write(int fd, const void* buf, size_t n) {
    return is_lwip(fd) ? lwip_write(fd, buf, n) : __real_write(fd, buf, n);
}

/* A poll set is all lwIP's or all the C library's: the first descriptor decides. */
int __wrap_poll(struct pollfd* fds, nfds_t n, int timeout) {
    return n != 0 && is_lwip(fds[0].fd) ? lwip_poll(fds, n, timeout) : __real_poll(fds, n, timeout);
}

int __wrap___poll_chk(struct pollfd* fds, nfds_t n, int timeout, size_t fdslen) {
    if (n == 0 || !is_lwip(fds[0].fd)) return __real___poll_chk(fds, n, timeout, fdslen);
    if (fdslen / sizeof(*fds) < n) __chk_fail();
    return lwip_poll(fds, n, timeout);
}
