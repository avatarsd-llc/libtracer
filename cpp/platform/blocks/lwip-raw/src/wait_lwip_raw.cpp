/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The wait-module adapter over the lwip-raw block's descriptor table (#2149): one pass
 *        on the application's main loop, with `NO_SYS` 1.
 *
 * **One pass, no wait.** With `NO_SYS` 1 nothing runs beside the application's loop: lwIP's
 * callbacks run inside the loop's own `netif_poll_all` and `sys_check_timeouts`, so nothing
 * could end a wait early, and @ref tr::net::wait_module_t::run_once never waits. It fires every
 * attached source the table reports ready for what it waits on (raw_socket.hpp,
 * @ref tr::net::raw::ready_of) and returns; its timeout is not read. The loop sleeps, or waits
 * for an interrupt, on its own terms, and libtracer reads no clock, holds no lock, rings no
 * doorbell and keeps no timer. @ref tr::net::wait_module_t::run would only spin, so a
 * main-loop build calls `run_once`.
 *
 * **Level-triggered.** Readiness is read from the record on every pass, so a source that
 * stops at its read budget, or a listener with a second connection queued, fires again on the
 * next pass with no new event, as on the other adapters.
 *
 * **What the module holds.** Each source carries its own place in the module's list
 * (`wait_source_t::next`, receiver pays), as on the lwIP socket adapter, so the module holds no
 * table; the records it asks about are the descriptor table's.
 */

#include <cstdint>
#include <mutex>

#include "libtracer/platform/wait.hpp"
#include "raw_socket.hpp"

namespace tr::net {

// The adapter gate, as wait_lwip.cpp states it: this adapter links its sources through their
// own records, so a build that compiles it binds the member that gives them the link.
static_assert(kListedWaitSources,
              "wait_lwip_raw.cpp (the lwip-raw adapter) is compiled on a build whose config "
              "binds kListedWaitSources = false. Bind `static constexpr bool kListedWaitSources "
              "= true;` in libtracer/config_override.hpp.");

wait_module_t::wait_module_t() noexcept {
    // Nothing to open: both read as open, so ok() holds.
    fd_[0] = 0;
    fd_[1] = 0;
}

wait_module_t::~wait_module_t() = default;

bool wait_module_t::attach(wait_source_t& s) noexcept {
    if (!raw::owns(s.fd.load(std::memory_order_relaxed))) return false;
    const std::lock_guard lock(m_);
    if (s.attached.load(std::memory_order_relaxed)) return false;
    // In at the head: a pass in flight walks from the head it took and never meets it.
    s.next = head_;
    head_ = &s;
    s.attached.store(true, std::memory_order_relaxed);
    return true;
}

void wait_module_t::disarm(wait_source_t& s) noexcept {
    const std::lock_guard lock(m_);
    if (!s.attached.load(std::memory_order_relaxed)) return;
    wait_source_t** at = &head_;
    while (*at != &s) at = &(*at)->next;
    *at = s.next;  // its own link is left: a pass holding it stops at the bump below first
    s.attached.store(false, std::memory_order_relaxed);
    gen_.fetch_add(1);  // the other half of fire_marked's handshake
}

void wait_module_t::detach(wait_source_t& s) noexcept {
    disarm(s);
    await_quiet(s);
}

void wait_module_t::want_write(wait_source_t& s, bool on) noexcept {
    // The next pass reads the interest: no pass is waiting to be told.
    if (on)
        s.interest.fetch_or(wait_source_t::kWrite);
    else
        s.interest.fetch_and(static_cast<std::uint8_t>(~wait_source_t::kWrite));
}

void wait_module_t::pause_reads(wait_source_t& s, bool on) noexcept {
    if (on)
        s.interest.fetch_or(wait_source_t::kReadsPaused);
    else
        s.interest.fetch_and(static_cast<std::uint8_t>(~wait_source_t::kReadsPaused));
}

bool wait_module_t::run_once(std::uint32_t /*timeout_ms*/) noexcept {
    if (stopping_.load()) return false;
    const callback_thread_scope_t delivering;
    std::uint32_t seen = 0;
    wait_source_t* first = nullptr;
    {
        const std::lock_guard lock(m_);
        seen = gen_.load();
        first = head_;
    }
    // A detach since `seen` stops the batch; the rest is read again on the next pass. Each
    // source's successor is taken before its callback runs, which may detach it.
    for (wait_source_t* s = first; s != nullptr;) {
        wait_source_t* next = nullptr;
        const bool live = fire_marked(*s, seen, [&] {
            next = s->next;
            const std::uint8_t in = s->interest.load(std::memory_order_acquire);
            const std::uint8_t ready =
                raw::ready_of(s->fd.load(std::memory_order_relaxed), s->reads(in),
                              (in & wait_source_t::kWrite) != 0);
            if (ready != 0) s->fire(s->ctx, *s, ready);
        });
        if (!live) break;
        s = next;
    }
    return true;
}

void wait_module_t::stop() noexcept { stopping_.store(true); }

void wait_module_t::ring() noexcept {
    // One executor: the next pass reads every change before it could wait, and it never waits.
}

}  // namespace tr::net
