/**
 * @file
 * @brief #948, #3127 — a malformed `send`/`sendmsg` call is NOT a dead socket: it is
 *        counted, never read as a disconnect, and costs only the record it was making.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `stream_endpoint_t::write_all_iov` treated EVERY non-EINTR failure as "peer gone" and
 * dropped the remainder of the frame without a sound. That conflation is what turned one
 * unimplemented flag on one platform's `sendmsg` — which answers `EOPNOTSUPP`, not a
 * disconnect — into an invisible TOTAL outage: the socket stayed up, the handshake and the
 * pings (single-buffer `send`, a different syscall) kept working, and every data frame
 * vanished. An `EOPNOTSUPP`/`EINVAL` means *our call was malformed*; the socket is healthy
 * and the bytes are still deliverable.
 *
 * The flag that caused it is gone (#3127: a chip's socket write never passes lwIP a flag its
 * `sendmsg` refuses, `lwip_socket_write_test`), and the re-attempt #948 added is gone with it: a
 * call malformed in its arguments is refused again however often it is made, so a retry only
 * doubled the count. What stays is the classification.
 *
 * The instrument is the `tr::detail::write_fault_inject_hook_t::hook` seam, because a host
 * kernel emits none of these errnos here. The hook rejects attempts; the helpers then run for
 * real over a socketpair, and the reader is the judge.
 *
 * Four arms:
 *   1. `sendmsg` rejected       → the record is abandoned and counted once, never retried,
 *                                 and the next record on the same socket lands whole.
 *   2. `send` rejected          → same, on the symmetric single-buffer helper.
 *   3. a REAL dead socket       → drops silently and is NOT counted (the split is a split,
 *                                 not a rename of every failure to "malformed").
 *   4. a PERSISTENT rejection   → one attempt, one count: no spin.
 */

#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string_view>
#include <vector>

#include "libtracer/platform/posix_endpoint.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;

/**
 * @brief Test shim republishing the two protected full-write helpers.
 *
 * They are `protected static` on @ref tr::net::stream_endpoint_t — a derived class may
 * re-export them, which lets the test drive them over a raw socketpair with no transport,
 * framing or recv thread in the way.
 */
struct write_probe_t : tr::net::stream_endpoint_t {
    using tr::net::stream_endpoint_t::write_all;
    using tr::net::stream_endpoint_t::write_all_iov;
};

int g_fake_errno = 0; /**< @brief The errno the seam injects while `g_fake_left > 0`. */
int g_fake_left = 0;  /**< @brief Attempts still to be rejected (< 0 = every attempt). */
int g_fake_fired = 0; /**< @brief Injections actually performed (instrument liveness). */

/**
 * @brief The injection seam's hook: fail the next attempt, or let the real syscall run.
 */
int fake_write_fault() noexcept {
    if (g_fake_left == 0) return 0;
    if (g_fake_left > 0) --g_fake_left;
    ++g_fake_fired;
    return g_fake_errno;
}

/**
 * @brief Arm the seam for @p attempts rejections with @p err (negative = unbounded). The hook
 *        itself is installed once, in `main`, and never written again (its documented rule).
 */
void arm_injection(int err, int attempts) {
    g_fake_errno = err;
    g_fake_left = attempts;
    g_fake_fired = 0;
}

/** @brief Disarm the seam: the installed hook goes inert and lets every syscall run. */
void disarm_injection() { g_fake_left = 0; }

constexpr std::size_t kSpans = 3;    /**< @brief Gather entries in the multi-span arm. */
constexpr std::size_t kSpanLen = 64; /**< @brief Bytes per gather entry (one frame fits the
                                                 socket buffer, so no reader thread is
                                                 needed and the arms stay deterministic). */

/**
 * @brief The payload: a position-derived pattern, so a truncation cannot hide behind a byte
 *        count that happens to match.
 */
std::vector<std::byte> make_payload() {
    std::vector<std::byte> out(kSpans * kSpanLen);
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<std::byte>((i * 31u + (i >> 8)) & 0xffu);
    return out;
}

/** @brief What one write arm delivered, and what the write-fault tally made of the first
 *         write. */
struct arm_result_t {
    std::size_t received = 0;    /**< @brief Bytes the peer read before EOF. */
    bool pattern_ok = false;     /**< @brief Whether bytes arrived AND every one matched —
                                             false on an empty read, so a dropped frame can
                                             never pass this check vacuously. */
    std::uint64_t malformed = 0; /**< @brief Malformed-call faults booked during the arm. */
    int last_errno = 0;          /**< @brief The errno the tally recorded last. */
    int injected = 0;            /**< @brief Injections that actually fired. */
};

/**
 * @brief Drive one full-write helper across a socketpair and read back what arrived.
 *
 * The first write runs under whatever the seam is armed with; with @p follow_up the seam is
 * then disarmed and the same payload written again on the same socket.
 *
 * @param use_iov false drives `write_all` (`send`), true drives `write_all_iov` (`sendmsg`).
 * @param kill_peer true closes the reading end BEFORE the write — a REAL dead socket, no
 *        injection involved.
 * @param follow_up true writes the payload a second time, unarmed.
 */
arm_result_t run_arm(bool use_iov, bool kill_peer = false, bool follow_up = false) {
    const std::vector<std::byte> payload = make_payload();
    arm_result_t res;

    int sv[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return res;
    if (kill_peer) ::close(sv[1]);

    const tr::net::write_fault_stats_t before = tr::net::write_fault_stats();

    std::vector<std::byte> copy = payload;
    const auto write_once = [&] {
        if (use_iov) {
            std::array<::iovec, kSpans> vec{};
            for (std::size_t i = 0; i < kSpans; ++i)
                vec[i] = {copy.data() + i * kSpanLen, kSpanLen};
            write_probe_t::write_all_iov(sv[0], std::span<const ::iovec>(vec));
        } else {
            write_probe_t::write_all(sv[0], std::span<const std::byte>(copy));
        }
    };
    write_once();

    const tr::net::write_fault_stats_t after = tr::net::write_fault_stats();
    res.malformed = after.malformed_calls - before.malformed_calls;
    res.last_errno = after.last_errno;
    res.injected = g_fake_fired;
    if (follow_up) {
        disarm_injection();
        write_once();
    }

    ::shutdown(sv[0], SHUT_WR);
    if (!kill_peer) {
        bool mismatch = false;
        std::vector<std::byte> buf(payload.size() + 1);
        for (;;) {
            const ssize_t n = ::read(sv[1], buf.data(), buf.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; ++i) {
                const std::size_t at = res.received + static_cast<std::size_t>(i);
                if (at >= payload.size() || buf[static_cast<std::size_t>(i)] != payload[at])
                    mismatch = true;
            }
            res.received += static_cast<std::size_t>(n);
        }
        res.pattern_ok = !mismatch && res.received > 0;
        ::close(sv[1]);
    }
    ::close(sv[0]);
    return res;
}

}  // namespace

/**
 * @brief Runs the #948 write-fault classification cases.
 *
 * @return 0 when every check passed, 1 otherwise.
 */
int main() {
    const std::size_t total = kSpans * kSpanLen;
    std::printf("write-fault classification (#948)\n");
    tr::detail::write_fault_inject_hook_t::hook = &fake_write_fault;  // inert until armed

    // 1. sendmsg rejected with EOPNOTSUPP — the lwIP shape exactly.
    arm_injection(EOPNOTSUPP, -1);
    const arm_result_t iov = run_arm(true, false, /*follow_up=*/true);
    std::printf("  sendmsg/EOPNOTSUPP: %zu/%zu bytes, %llu malformed, errno %d, %d injected\n",
                iov.received, total, static_cast<unsigned long long>(iov.malformed), iov.last_errno,
                iov.injected);
    check(iov.injected == 1, "one attempt: the malformed call is not re-attempted");
    check(iov.malformed == 1, "the fault is classified malformed-call (counted), not peer-gone");
    check(iov.last_errno == EOPNOTSUPP, "the surfaced errno names the defect (EOPNOTSUPP)");
    check(iov.received == total && iov.pattern_ok,
          "the socket was not read as dead: the next multi-span record landed whole, and "
          "nothing of the abandoned one");

    // 2. The symmetric single-buffer helper: one policy, both syscalls.
    arm_injection(EOPNOTSUPP, -1);
    const arm_result_t plain = run_arm(false, false, /*follow_up=*/true);
    std::printf("  send/EOPNOTSUPP:    %zu/%zu bytes, %llu malformed\n", plain.received, total,
                static_cast<unsigned long long>(plain.malformed));
    check(plain.injected == 1 && plain.malformed == 1,
          "write_all books the same malformed-call classification, once");
    check(plain.received == total && plain.pattern_ok,
          "and the next buffer on the same socket landed whole");

    // 3. A REAL dead socket (peer closed, no injection): still silent, still NOT a defect.
    const arm_result_t dead_iov = run_arm(true, /*kill_peer=*/true);
    const arm_result_t dead_send = run_arm(false, /*kill_peer=*/true);
    std::printf("  dead peer:          %llu / %llu malformed\n",
                static_cast<unsigned long long>(dead_iov.malformed),
                static_cast<unsigned long long>(dead_send.malformed));
    check(dead_iov.malformed == 0, "a dead socket is peer-gone, NOT counted as a malformed call");
    check(dead_send.malformed == 0, "same for write_all — the split is a split, not a rename");

    // 4. A PERSISTENT rejection ends at once and is counted once.
    arm_injection(EINVAL, -1);
    const arm_result_t stuck = run_arm(true);
    disarm_injection();
    std::printf("  sendmsg/EINVAL always: %zu/%zu bytes, %llu malformed, errno %d\n",
                stuck.received, total, static_cast<unsigned long long>(stuck.malformed),
                stuck.last_errno);
    check(stuck.injected == 1 && stuck.malformed == 1,
          "a persistently malformed call is made once and counted once (no spin)");
    check(stuck.received == 0, "and abandons its record");
    check(stuck.last_errno == EINVAL, "the surfaced errno tracks the latest defect");

    check(fake_write_fault() == 0, "the injection seam is left inert");

    return tr::testing::summary("write_fault_class");
}
