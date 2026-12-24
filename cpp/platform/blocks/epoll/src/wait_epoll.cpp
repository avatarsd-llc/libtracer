/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The WIDE host's wait-module adapter (ADR-0087 §3, #2147): one level-triggered `epoll`
 *        set, woken by an `eventfd`, never by a timeout.
 *
 * Level-triggered on purpose: a batch the driver drops (a source was detached while it was
 * taken) loses nothing, since every source still ready is reported again on the next pass, and
 * a link may read one frame per pass and leave the rest for the next.
 */

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <mutex>

#include "libtracer/platform/wait.hpp"

namespace tr::net {

// The adapter gate: epoll keeps its sources in the kernel, so a build that compiles it carries
// no list link in every source (kListedWaitSources is the lwIP adapter's).
static_assert(!kListedWaitSources,
              "wait_epoll.cpp is compiled on a build whose config binds kListedWaitSources = "
              "true, which only the lwIP adapter (wait_poll.cpp) uses: every wait_source_t would "
              "carry a pointer this adapter never reads. Leave it at its default, false.");

namespace {
/** @brief Events taken per pass: a larger burst is served over several passes. */
constexpr int kBatch = 16;

/** @brief The `epoll` interest of @p s with interest bits @p i : read interest unless its
 *         reads are paused, write interest when armed. */
epoll_event interest_of(wait_source_t& s, std::uint8_t i) noexcept {
    epoll_event ev{};
    ev.events = (s.reads(i) ? EPOLLIN | EPOLLRDHUP : 0U) |
                ((i & wait_source_t::kWrite) != 0 ? EPOLLOUT : 0U);
    ev.data.ptr = &s;
    return ev;
}

/**
 * @brief Register @p s 's socket @p fd in @p ep with operation @p op and its write flag as it
 *        reads now, then again for as long as the flag moved meanwhile.
 *
 * An arm (a sender) and a disarm (the driver) can cross: each flips the flag, then registers
 * it, with no lock between. Whichever registers last re-reads the flag after and registers it
 * once more if it moved, so the kernel always ends with the flag's last value, never a held
 * frame stranded with write interest unregistered. The loop runs again only while another
 * thread is flipping the flag: it is no wait.
 * @return The first registration's result.
 */
int register_interest(int ep, int op, wait_source_t& s, int fd) noexcept {
    std::uint8_t i = s.interest.load(std::memory_order_acquire);
    epoll_event ev = interest_of(s, i);
    const int rc = ::epoll_ctl(ep, op, fd, &ev);
    for (std::uint8_t now = s.interest.load(); rc == 0 && now != i; now = s.interest.load()) {
        i = now;
        ev = interest_of(s, i);
        ::epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev);
    }
    return rc;
}

/** @brief The @ref ready_t bits of the `epoll` events @p e . */
std::uint8_t ready_of(std::uint32_t e) noexcept {
    return static_cast<std::uint8_t>(
        ((e & EPOLLIN) != 0 ? static_cast<unsigned>(ready_t::READ) : 0U) |
        ((e & EPOLLOUT) != 0 ? static_cast<unsigned>(ready_t::WRITE) : 0U) |
        ((e & (EPOLLHUP | EPOLLERR | EPOLLRDHUP)) != 0 ? static_cast<unsigned>(ready_t::HANGUP)
                                                       : 0U));
}
}  // namespace

wait_module_t::wait_module_t() noexcept {
    fd_[0] = ::epoll_create1(EPOLL_CLOEXEC);
    fd_[1] = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (!ok()) return;
    // The wake is the one registration with no source: a null pointer marks it.
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.ptr = nullptr;
    if (::epoll_ctl(fd_[0], EPOLL_CTL_ADD, fd_[1], &ev) != 0) {
        ::close(fd_[1]);
        fd_[1] = -1;
    }
}

wait_module_t::~wait_module_t() {
    for (const int fd : fd_) ::close(fd);  // -1 for one that never opened: EBADF, nothing closed
}

bool wait_module_t::attach(wait_source_t& s) noexcept {
    // Under the lock a disarm takes, so the registration and the flag change as one step. The
    // driver holds it across no callback, so a creator holding its own lock (a transport vertex
    // building a link under its control-plane lock) never waits here for a callback that takes
    // that lock. A callback that fires before the flag is set and takes its source off waits
    // for this lock, then finds it attached. The socket is read once and recorded: the disarm's
    // delete and want_write's modify use that registered descriptor.
    //
    // Recorded BEFORE the add, seq_cst, against want_write's seq_cst flip-then-read: a
    // store-buffering pair whose attach side is this store and register_interest's seq_cst
    // re-read of the flag after the add (its first read, before the add, is only acquire and
    // carries none of it). A want_write that read -1 flipped the flag before this store, so
    // the re-read after the add sees the flip and registers it; one that read the descriptor
    // modifies it either after the add (current) or before it (ENOENT, and the kernel orders
    // that modify before the add, so the re-read after the add sees the flip).
    const std::lock_guard lock(m_);
    const int fd = s.fd.load(std::memory_order_relaxed);
    if (s.registered.load(std::memory_order_relaxed) >= 0) return false;
    s.registered.store(fd);
    if (register_interest(fd_[0], EPOLL_CTL_ADD, s, fd) == 0) return true;
    s.registered.store(-1, std::memory_order_relaxed);
    return false;
}

void wait_module_t::disarm(wait_source_t& s) noexcept {
    const std::lock_guard lock(m_);
    const int fd = s.registered.load(std::memory_order_relaxed);
    if (fd < 0) return;
    // EBADF (the number is unused) or ENOENT (reused by a file not in the set): the socket
    // was closed while attached, an owner's fault, and the kernel dropped the registration
    // with the file's last reference unless a duplicate keeps it. Both detach. Any other
    // refusal keeps the source attached.
    const int rc = ::epoll_ctl(fd_[0], EPOLL_CTL_DEL, fd, nullptr);
    assert(rc == 0 && "a source's descriptor was closed while it was still attached");
    if (rc != 0 && errno != ENOENT && errno != EBADF) return;
    s.registered.store(-1, std::memory_order_relaxed);
    gen_.fetch_add(1);  // seq_cst: the other half of fire_marked's handshake
}

void wait_module_t::detach(wait_source_t& s) noexcept {
    disarm(s);
    await_quiet(s);
}

namespace {
/** @brief Flip @p bit of @p s 's interest to @p on and register the change on @p ep . */
void flip_interest(int ep, wait_source_t& s, std::uint8_t bit, bool on) noexcept {
    // seq_cst flip and read: the other half of attach's store-buffering pair.
    const std::uint8_t was =
        on ? s.interest.fetch_or(bit) : s.interest.fetch_and(static_cast<std::uint8_t>(~bit));
    if (((was & bit) != 0) == on) return;
    // No lock: `epoll_ctl` is safe against a concurrent wait, and the registration converges
    // with a crossing flip. It modifies the registered descriptor.
    // A source that is not attached (-1, EBADF) or not yet added (ENOENT) keeps the bit: its
    // attach registers the interest as it then reads, and converges the same way.
    (void)register_interest(ep, EPOLL_CTL_MOD, s, s.registered.load());
}
}  // namespace

void wait_module_t::want_write(wait_source_t& s, bool on) noexcept {
    flip_interest(fd_[0], s, wait_source_t::kWrite, on);
}

void wait_module_t::pause_reads(wait_source_t& s, bool on) noexcept {
    flip_interest(fd_[0], s, wait_source_t::kReadsPaused, on);
}

bool wait_module_t::run_once(std::uint32_t timeout_ms) noexcept {
    if (stopping_.load()) return false;
    const callback_thread_scope_t delivering;
    std::array<epoll_event, kBatch> ev;
    const std::uint32_t seen = gen_.load();
    // The caller's timeout, read from no clock: a pass that finds nothing ready returns.
    const int n = ::epoll_wait(fd_[0], ev.data(), kBatch,
                               static_cast<int>(std::min<std::uint32_t>(timeout_ms, INT_MAX)));
    // No lock across a callback; a detach since `seen` stops the batch, and the sources
    // still ready come back next pass. The wake (the null entry) is read, so one wake ends one
    // wait; a stop is the flag the next pass reads, not the counter.
    for (int i = 0; i < n; ++i) {
        auto* const s = static_cast<wait_source_t*>(ev[static_cast<std::size_t>(i)].data.ptr);
        const std::uint32_t e = ev[static_cast<std::size_t>(i)].events;
        if (s == nullptr) {
            std::uint64_t rung = 0;
            (void)!::read(fd_[1], &rung, sizeof(rung));
            continue;
        }
        if (!fire_marked(*s, seen, [s, e] { s->fire(s->ctx, *s, ready_of(e)); })) break;
    }
    return true;
}

void wait_module_t::stop() noexcept {
    stopping_.store(true);
    ring();
}

void wait_module_t::ring() noexcept {
    // The pass reads the counter back to zero; a stop is also the flag every pass reads first.
    const std::uint64_t one = 1;
    (void)!::write(fd_[1], &one, sizeof(one));
}

}  // namespace tr::net
