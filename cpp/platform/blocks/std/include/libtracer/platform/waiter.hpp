/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * waiter — the std block's application waiter (RFC-0030 §10.3): a condition variable over a
 * pending handle, for a host whose threads may block (POSIX, and FreeRTOS through its pthreads).
 */
#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

#include "libtracer/core/graph.hpp"

/**
 * @file
 * @brief `tr::platform::posix_waiter_t`, the waiter an application installs to wait on a pending
 *        handle, and the synchronous read and await it gives.
 *
 * libtracer blocks nowhere and reads no clock. Its host API is asynchronous: a read through a
 * door arms a `graph::pending_t`, an await arms a `graph::await_t`, and each ends on another
 * event (a reply, a delivery, a link down). A synchronous form is that call followed by a wait
 * the APPLICATION runs, with a deadline on its own clock. This header is that wait for a host
 * with threads: core never includes it, and an application that never waits never pays for it.
 *
 * The waiter has the two operations RFC-0030 §10.3 names: @ref posix_waiter_t::wake, which the
 * handle's sink calls when the handle ends, and @ref posix_waiter_t::block_until, which blocks
 * on the platform's condition variable until then or until the deadline. A deadline that
 * passes first cancels the handle, which ends it as *expired* (`TIMEOUT`). A cancel that finds
 * a reply reading the record gets no wake (that end runs no sink), so the waiter then polls
 * the handle's `armed()` with the platform's yield until it lets go.
 */

namespace tr::platform {

/**
 * @brief A condition variable over one pending handle: woken by its sink, or ended by the
 *        application's deadline on `std::chrono::steady_clock`.
 *
 * One waiter serves one wait at a time; @ref read_sync and @ref await_sync reset it first.
 */
class posix_waiter_t {
   public:
    /** @brief The clock the deadline is measured on: the application's, never libtracer's. */
    using clock_t = std::chrono::steady_clock;

    /** @brief The handle ended: release @ref block_until. Called from the handle's sink. */
    void wake() noexcept {
        {
            const std::lock_guard lock(m_);
            done_ = true;
        }
        cv_.notify_all();
    }
    /** @brief Block until @ref wake or @p deadline. @return `true` when woken, `false` when
     *         the deadline passed first. */
    [[nodiscard]] bool block_until(clock_t::time_point deadline) {
        std::unique_lock lock(m_);
        return cv_.wait_until(lock, deadline, [this] { return done_; });
    }
    /** @brief Poll @p rec until it lets go: a cancel that lost to a reply in flight ends the
     *         record with no sink, so there is no wake to wait for. */
    template <class Record>
    static void settle(const Record& rec) noexcept {
        while (rec.armed()) std::this_thread::yield();
    }
    /** @brief Ready for the next wait. */
    void reset() noexcept {
        const std::lock_guard lock(m_);
        done_ = false;
    }

   private:
    std::mutex m_;
    std::condition_variable cv_;
    bool done_ = false;
};

namespace detail_waiter {

/** @brief What the handle's sink left for the waiting thread. */
struct outcome_t {
    posix_waiter_t* waiter = nullptr;
    bool ended = false;                   /**< @brief The sink ran. */
    std::optional<graph::status_t> error; /**< @brief Set when it ended without a value. */
    graph::value_ref_t value;             /**< @brief The value, kept past the sink. */
};

/** @brief The sink: keep the outcome (a share of the reply's segments, no byte copy), then
 *         wake the waiter. */
inline void keep(void* ctx, const graph::pending_outcome_t& out) {
    auto& o = *static_cast<outcome_t*>(ctx);
    o.error = out.error;
    if (!out.error) {
        o.value = graph::value_ref_t::composed(view::rope_t(out.payload));
        if (!o.value) o.error = graph::status_t::BACKPRESSURE;
    }
    o.ended = true;
    o.waiter->wake();
}

/** @brief Wait on @p rec until it ends or @p deadline passes, then answer what it ended with. */
template <class Record>
graph::result_t<graph::value_ref_t> wait(Record& rec, outcome_t& o, posix_waiter_t& w,
                                         posix_waiter_t::clock_t::time_point deadline) {
    if (!w.block_until(deadline)) (void)rec.cancel();
    posix_waiter_t::settle(rec);  // the record is let go only once nothing reads it
    if (!o.ended) return std::unexpected(graph::status_t::TIMEOUT);  // expired (RFC-0030 §9.4)
    if (o.error) return std::unexpected(*o.error);
    return std::move(o.value);
}

}  // namespace detail_waiter

/**
 * @brief The synchronous read through a path object, waiting with the application's deadline.
 *
 * A local target answers at once. Below a door the asynchronous read is sent and @p w waits on
 * its handle until the reply, the link's departure or @p deadline, whichever comes first.
 * @return The value; `TIMEOUT` when @p deadline passed first (the handle is cancelled, and a
 *         later reply is dropped as late); the refusal the responder sent, `TRANSPORT_DOWN`, or
 *         any refusal of the asynchronous read.
 */
inline graph::result_t<graph::value_ref_t> read_sync(graph::graph_t& g,
                                                     const graph::path_object_t& p,
                                                     posix_waiter_t& w,
                                                     posix_waiter_t::clock_t::time_point deadline,
                                                     std::string_view caller = {}) {
    w.reset();
    detail_waiter::outcome_t o{.waiter = &w};
    graph::pending_t rec{&detail_waiter::keep, &o};
    graph::result_t<std::optional<graph::value_ref_t>> sent = g.read(p, rec, caller);
    if (!sent) return std::unexpected(sent.error());
    if (*sent) return std::move(**sent);  // local: answered at once, nothing armed
    return detail_waiter::wait(rec, o, w, deadline);
}

/**
 * @brief Await the next change of @p p (`graph::graph_t::await`), waiting with the
 *        application's deadline.
 * @return The first value written after the call; `TIMEOUT` when @p deadline passed first (the
 *         one-shot entry is cleared), or what the await ended with.
 */
inline graph::result_t<graph::value_ref_t> await_sync(graph::graph_t& g,
                                                      const graph::path_object_t& p,
                                                      posix_waiter_t& w,
                                                      posix_waiter_t::clock_t::time_point deadline,
                                                      std::string_view caller = {}) {
    w.reset();
    detail_waiter::outcome_t o{.waiter = &w};
    graph::await_t rec{&detail_waiter::keep, &o};
    if (const graph::result_t<void> armed = g.await(p, rec, caller); !armed)
        return std::unexpected(armed.error());
    return detail_waiter::wait(rec, o, w, deadline);
}

}  // namespace tr::platform
