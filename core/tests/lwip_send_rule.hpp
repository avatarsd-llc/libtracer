/**
 * @file
 * @brief lwIP's empty-entry rule for `sendmsg`, for a test that links with
 *        `-Wl,--wrap=sendmsg` (#3235). Include it in exactly one translation unit of the test.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * lwIP's TCP write takes the entries of one `sendmsg` in order and fails the call at an entry
 * with no base, even an empty one (`tcp_write` checks the pointer before the length), after the
 * entries before it are queued. The wrapped `sendmsg` below does the same on a stream, so a host
 * test meets the rule a chip target's stack applies: a write that hands the socket layer such
 * an entry loses the rest of its bytes and fails, as it would on the chip.
 */
#pragma once

#include <sys/socket.h>
#include <sys/uio.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <span>

extern "C" ssize_t __real_sendmsg(int fd, const msghdr* msg, int flags);
extern "C" ssize_t __wrap_sendmsg(int fd, const msghdr* msg, int flags) {
    const std::span<const iovec> iov(msg->msg_iov, msg->msg_iovlen);
    const auto null =
        std::ranges::find_if(iov, [](const iovec& v) { return v.iov_base == nullptr; });
    if (msg->msg_name != nullptr || null == iov.end()) return __real_sendmsg(fd, msg, flags);
    msghdr before = *msg;
    before.msg_iovlen = static_cast<std::size_t>(null - iov.begin());
    if (before.msg_iovlen != 0 && __real_sendmsg(fd, &before, flags) < 0) return -1;
    errno = EIO;
    return -1;
}
