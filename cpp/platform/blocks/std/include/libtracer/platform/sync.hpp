/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * sync — the std block's execution seam: the standard library's blocking primitives, the yield
 * and the nap a spinning thread takes, the single-thread probe, the reclamation fence and the
 * static thread a link runs on.
 */
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <shared_mutex>
#include <thread>

// Discovery, not a knob: a hosted thread library is a POSIX one (gthr-posix), whose spawn the
// static thread below takes for its stack-size hint and its error code.
#if !defined(__GLIBCXX__) || defined(_GLIBCXX_HAS_GTHREADS)
#include <pthread.h>
#endif

// Discovery, not a knob: glibc 2.32+ publishes __libc_single_threaded here (#1912).
#if __has_include(<sys/single_threaded.h>)
#include <sys/single_threaded.h>
#endif

#if defined(__linux__) && defined(__has_include)
#if __has_include(<linux/membarrier.h>)
#include <linux/membarrier.h>
#include <sys/syscall.h>
#include <unistd.h>
#if defined(__NR_membarrier)
// The `MEMBARRIER_CMD_*` names are enumerators, not macros, so the header is detected here.
#define LIBTRACER_SYNC_MEMBARRIER 1
#endif
#endif
#endif

/**
 * @file
 * @brief The `sync` seam (#3253) as the std block provides it: `tr::std_sync_t`, the
 *        standard lock templates, `tr::yield_thread`, `tr::nap_thread`,
 *        `tr::process_single_threaded`, the `membarrier` fence and `tr::static_thread_t`.
 *
 * Core and the link modules include no thread or platform header of their own: what they
 * block, yield or fence with comes from this header name, `libtracer/platform/sync.hpp`, and
 * the platform the build selects decides which file answers it (`LIBTRACER_PLATFORM`). The std
 * block answers with the standard library, so every hosted toolchain can compile it; each
 * piece that only some C libraries or kernels have is discovered with `__has_include`, never
 * configured.
 *
 * The lock templates (`std::unique_lock`, `std::lock_guard`, `std::shared_lock`) come from
 * here too: they are generic over the policy's primitives, so `tr::mutex_t` and its kin
 * (`libtracer/core/sync.hpp`) lock with them whichever policy `config_t::sync_t` binds.
 */

namespace tr::mem {
class block_source_t;
}  // namespace tr::mem

namespace tr {

// Discovery, not a knob: a standard library built without threads (an MCU toolchain's newlib
// libstdc++) has the lock templates, the yield and the sleep, but no mutex to bind.
#if !defined(__GLIBCXX__) || defined(_GLIBCXX_HAS_GTHREADS)
/** @brief The host's blocking primitives: the standard library's, as core always used. */
struct std_sync_t {
    using mutex_t = std::mutex;                /**< @brief The blocking lock. */
    using shared_mutex_t = std::shared_mutex;  /**< @brief Shared readers, one writer. */
    using condvar_t = std::condition_variable; /**< @brief Waits on a `unique_lock<mutex_t>`. */
};
#endif

/** @brief Let another ready thread run: what a spinner does while it waits on a publisher a
 *         preemption left half way. */
inline void yield_thread() noexcept { std::this_thread::yield(); }

/**
 * @brief Sleep the calling thread for about @p d: the one sanctioned sleep in core, a contender
 *        that spun out on a host lock (`guard_mutex.hpp`).
 *
 * A template, so it is instantiated where a caller names it and nowhere else.
 * @tparam Rep    The duration's tick count type.
 * @tparam Period The duration's tick length.
 */
template <class Rep, class Period>
inline void nap_thread(const std::chrono::duration<Rep, Period>& d) noexcept {
    std::this_thread::sleep_for(d);
}

/**
 * @brief Whether the process has never started a second thread (#1912).
 *
 * The test `std::shared_ptr` makes before every count update (libstdc++'s
 * `__gnu_cxx::__is_single_threaded`): while it answers true no other thread can name a count,
 * so the native binding may update it with a plain load and store instead of a locked RMW.
 * Starting a thread clears the flag before the thread runs, and that start orders every
 * earlier plain update before the new thread's first access. Where the C library does not
 * publish the flag (an MCU's newlib, musl) this answers false and the count is always atomic.
 */
[[nodiscard]] inline bool process_single_threaded() noexcept {
#if __has_include(<sys/single_threaded.h>)
    return ::__libc_single_threaded != 0;
#else
    return false;
#endif
}

#if defined(LIBTRACER_SYNC_MEMBARRIER)
/** @brief This target has `membarrier(2)` with the private expedited command. */
inline constexpr bool kHaveMembarrier = true;
#else
/** @brief This target has `membarrier(2)` with the private expedited command. */
inline constexpr bool kHaveMembarrier = false;
#endif

/** @brief Register this process for the private expedited `membarrier`; true on success.
 *         False on a target without it (@ref kHaveMembarrier). */
[[nodiscard]] inline bool membarrier_register() noexcept {
#if defined(LIBTRACER_SYNC_MEMBARRIER)
    return syscall(__NR_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0;
#else
    return false;
#endif
}

/** @brief Run the private expedited `membarrier`: every thread of the process passes a full
 *         barrier before it returns. False when the call failed, or on a target without it. */
[[nodiscard]] inline bool membarrier_fence() noexcept {
#if defined(LIBTRACER_SYNC_MEMBARRIER)
    return syscall(__NR_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) == 0;
#else
    return false;
#endif
}

#if !defined(__GLIBCXX__) || defined(_GLIBCXX_HAS_GTHREADS)
/**
 * @brief One joinable thread, spawned with `pthread_create` so that a stack-size hint applies and
 *        a failed spawn is an error code, not the `std::abort()` a `std::thread` is under
 *        `-fno-exceptions` (#2288).
 *
 * What the source pays: a three-pointer boot record, released by the thread as it begins; the
 * stack is the platform's mapping, not a heap block. The std block compiles it
 * (`cpp/platform/blocks/std/src/static_thread.cpp`).
 *
 * The ESP-IDF `linux` target takes this thread too. Its FreeRTOS port runs every task on one
 * simulated CPU, and a receive loop blocked in a host `recvfrom` never blocks in FreeRTOS terms,
 * so a receive task at the pthread priority would starve the lower-priority task that spawned
 * it. A host pthread is outside that scheduler, as a `std::thread` there always was.
 *
 * Not copyable or movable: a caller-visible move would race a concurrent @ref join. The
 * destructor joins.
 */
class static_thread_t {
   public:
    /** @brief The thread body: a plain function taking the argument @ref start was given. */
    using entry_t = void (*)(void* arg);

    /** @brief No thread. */
    static_thread_t() noexcept = default;
    static_thread_t(const static_thread_t&) = delete;
    static_thread_t& operator=(const static_thread_t&) = delete;
    /** @brief Joins a still-running thread (a no-op when none was started or it was joined). */
    ~static_thread_t() { join(); }

    /**
     * @brief Spawn @p fn(@p arg) on a new thread.
     *
     * @param fn    The body; it runs once and the thread ends when it returns.
     * @param arg   Passed to @p fn unchanged.
     * @param stack Stack bytes, or 0 for the platform default. A hint below the platform floor
     *              leaves the default in place.
     * @param name  Unused here (a FreeRTOS platform names its task with it).
     * @param src   Where the boot record comes from; it MUST outlive the thread's first step.
     * @retval false The spawn failed (the source refused, or the platform did); nothing runs
     *               and nothing is held. Also false when a thread is already running here.
     */
    [[nodiscard]] bool start(entry_t fn, void* arg, std::size_t stack, const char* name,
                             mem::block_source_t& src) noexcept;

    /** @brief Wait for the thread to end (idempotent). */
    void join() noexcept;

    /** @brief Let the thread run on without this object (`pthread_detach`); it is no longer
     *         joinable here. */
    void detach() noexcept;

    /** @brief True from a successful @ref start until @ref join or @ref detach. */
    [[nodiscard]] bool joinable() const noexcept;

   private:
    pthread_t t_{};        /**< @brief The thread, valid while `started_` is set. */
    bool started_ = false; /**< @brief Set by a successful @ref start; cleared by join/detach. */
};
#endif

}  // namespace tr
