/**
 * @file
 * @brief The `sync` seam as the FreeRTOS block provides it (#3253, #3256): the static blocking
 *        primitives a FreeRTOS chip binds as `config_t::sync_t` (`tr::static_sync_t`, #2454),
 *        the standard ones as the default, the yield and nap a spinner takes, the single-thread
 *        probe, the reclamation fence, and the static FreeRTOS task a link runs on
 *        (`tr::static_thread_t`, #2288).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Core and the link modules include this header by its seam name, `libtracer/platform/sync.hpp`;
 * the esp-idf platform puts this block's folder on the path for a chip target, and the std
 * block's for its `linux` target (`cpp/platform/esp-idf/platform.cmake`); the stm32-freertos
 * platform always does. It is written against FreeRTOS as ESP-IDF spells it: the `freertos/`
 * header path and the portMUX critical section. A platform on the plain kernel answers those
 * names with its own `freertos/` headers (`cpp/platform/stm32-freertos/include/freertos/`).
 *
 * On ESP-IDF `std::mutex`, `std::condition_variable` and `std::shared_mutex` are pthread
 * objects. The IDF pthread layer gives each one a record drawn from the platform heap
 * (`pthread_mutex_init`, `pthread_cond_init`, `pthread_rwlock_init`), and a mutex its FreeRTOS
 * semaphore from the heap too, inside IDF's own code, so the no-heap census of `libtracer.a`
 * never saw a `malloc` for them. (A condition wait was never the heap cost: IDF v6.0's
 * `pthread_cond_timedwait` already makes its semaphore static, on the waiter's stack, as
 * @ref tr::static_condvar_t does.) `tr::static_sync_t` is the static spelling of the same three
 * promises:
 *
 * - @ref tr::static_mutex_t: one `StaticSemaphore_t`, a FreeRTOS mutex with priority
 *   inheritance; a waiter pays nothing.
 * - @ref tr::static_condvar_t: a portMUX and a waiter list; a waiter pays one binary semaphore
 *   on its own stack.
 * - @ref tr::static_shared_mutex_t: a portMUX, two counts and a @ref tr::static_condvar_t; a
 *   waiter pays as the condvar's does.
 *
 * It includes only FreeRTOS and the standard library, never a libtracer header: the override
 * fragment includes it and is itself included FROM `libtracer/core/config.hpp`, so anything this
 * header pulled in from libtracer would be a cycle.
 *
 * None of these is ISR-callable, as no pthread object was.
 */
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <thread>

#include "freertos/FreeRTOS.h"  // IWYU pragma: keep — ordering: FreeRTOS.h before semphr.h
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace tr::mem {
class block_source_t;
}  // namespace tr::mem

namespace tr {

/**
 * @brief A blocking mutex over a statically created FreeRTOS mutex.
 *
 * A FreeRTOS mutex, like the one IDF's `pthread_mutex_t` wraps, inherits the priority of a
 * higher-priority waiter, so a control-plane section held by a low-priority task cannot be
 * starved by a middle one. Non-recursive, and unlocked by the task that locked it, as
 * `std::mutex` requires.
 */
class static_mutex_t {
   public:
    /** @brief Create the mutex in this object's own storage; cannot fail. The handle a static
     *         create returns is the storage's own address (`xQueueGenericCreateStatic` casts
     *         it), so @ref handle recomputes it instead of a member keeping a copy. */
    static_mutex_t() noexcept { (void)xSemaphoreCreateMutexStatic(&buf_); }
    /** @brief Unregister the semaphore; the storage is this object's, so nothing is freed. */
    ~static_mutex_t() { vSemaphoreDelete(handle()); }
    static_mutex_t(const static_mutex_t&) = delete;
    static_mutex_t& operator=(const static_mutex_t&) = delete;

    /**
     * @brief Block until the mutex is taken.
     *
     * Retried: IDF enables `xTaskAbortDelay`, which can end even a `portMAX_DELAY` take early,
     * and a `lock()` that returned then would leave its caller's critical section unguarded.
     */
    void lock() noexcept {
        while (xSemaphoreTake(handle(), portMAX_DELAY) != pdTRUE) {
        }
    }
    /** @brief Take the mutex only if it is free. */
    [[nodiscard]] bool try_lock() noexcept { return xSemaphoreTake(handle(), 0) == pdTRUE; }
    /** @brief Give the mutex back. */
    void unlock() noexcept { (void)xSemaphoreGive(handle()); }

   private:
    /** @brief The semaphore created in @ref buf_. */
    SemaphoreHandle_t handle() noexcept { return reinterpret_cast<SemaphoreHandle_t>(&buf_); }

    StaticSemaphore_t buf_{}; /**< @brief The semaphore's storage, and its handle. */
};

/**
 * @brief A condition variable whose waiters each sleep on a binary semaphore of their own,
 *        created on their own stack.
 *
 * The object itself is a portMUX and a FIFO list of the waiters' records. A wait links its
 * record under the portMUX BEFORE it releases the caller's lock, so a notify that follows the
 * caller's state change always finds it: no wakeup is lost. A notify unlinks under the portMUX
 * and gives each semaphore after leaving it, reading the next link first, because a waiter's
 * record dies the moment its wait returns.
 *
 * Every wait is untimed (#2579, #2337): libtracer reads no clock, so a deadline is the
 * application's, driven through its `now`, and nothing here waits on a tick timeout.
 *
 * Waits on any lock with `unlock()` / `lock()`, a `std::unique_lock<static_mutex_t>` in core.
 */
class static_condvar_t {
   public:
    static_condvar_t() noexcept = default;
    static_condvar_t(const static_condvar_t&) = delete;
    static_condvar_t& operator=(const static_condvar_t&) = delete;

    /** @brief Wake the longest-waiting sleeper, if any. */
    void notify_one() noexcept { wake(false); }
    /** @brief Wake every sleeper. */
    void notify_all() noexcept { wake(true); }

    /** @brief Release @p lock, sleep until notified, take @p lock again. May wake spuriously. */
    template <class Lock>
    void wait(Lock& lock) noexcept {
        block(lock);
    }
    /** @brief Sleep until @p pred holds, re-checked under @p lock. */
    template <class Lock, class Pred>
    void wait(Lock& lock, Pred pred) {
        while (!pred()) wait(lock);
    }

   private:
    /** @brief One sleeper's record, on its own stack for the length of its wait. */
    struct waiter_t {
        StaticSemaphore_t buf{};  /**< @brief @ref sem's storage. */
        SemaphoreHandle_t sem{};  /**< @brief Given once, by the notify that unlinks this. */
        waiter_t* next = nullptr; /**< @brief The list link, under @ref mux_. */
    };

    /** @brief Link a record, release @p lock, sleep until notified, retake @p lock. The caller
     *         re-checks its predicate. */
    template <class Lock>
    void block(Lock& lock) noexcept {
        waiter_t w;
        // Under static_shared_mutex_t the caller's lock is a portMUX section, so this create
        // runs with interrupts masked. IDF advises against FreeRTOS calls there, but a static
        // create neither blocks nor allocates: it initializes the caller's own storage.
        w.sem = xSemaphoreCreateBinaryStatic(&w.buf);
        portENTER_CRITICAL(&mux_);
        *tail_ = &w;
        tail_ = &w.next;
        portEXIT_CRITICAL(&mux_);
        lock.unlock();
        // Untimed, and retried: IDF enables `xTaskAbortDelay`, which can end even a
        // `portMAX_DELAY` take early. The record stays linked until a notify claims it, so this
        // frame must not leave before that notify's give, or the notifier would give a
        // semaphore on a dead stack.
        while (xSemaphoreTake(w.sem, portMAX_DELAY) != pdTRUE) {
        }
        vSemaphoreDelete(w.sem);
        lock.lock();
    }

    /** @brief Claim the head (or every) record under @ref mux_, then give each outside it. */
    void wake(bool all) noexcept {
        portENTER_CRITICAL(&mux_);
        waiter_t* claimed = head_;
        if (claimed != nullptr && !all) {
            head_ = claimed->next;
            if (head_ == nullptr) tail_ = &head_;
            claimed->next = nullptr;
        } else {
            head_ = nullptr;
            tail_ = &head_;
        }
        portEXIT_CRITICAL(&mux_);
        while (claimed != nullptr) {
            waiter_t* const w = claimed;
            claimed = w->next;  // read before the give: the record dies once its wait returns
            (void)xSemaphoreGive(w->sem);
        }
    }

    portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED; /**< @brief Guards the list. */
    waiter_t* head_ = nullptr;                        /**< @brief Longest-waiting sleeper. */
    waiter_t** tail_ = &head_;                        /**< @brief Where the next one links. */
};

/**
 * @brief Shared readers or one writer, as `std::shared_mutex`, over a portMUX-guarded count.
 *
 * Readers are preferred, as glibc's default rwlock prefers them: a reader enters whenever no
 * writer holds the lock, even while a writer waits, so a reader that nests under another
 * reader's hold on a second lock cannot be wedged by a queued writer. The state edits are a few
 * instructions inside the portMUX; every sleep is on @ref cv_, after the portMUX is released.
 * No priority inheritance, as IDF's `pthread_rwlock_t` has none.
 */
class static_shared_mutex_t {
   public:
    static_shared_mutex_t() noexcept = default;
    static_shared_mutex_t(const static_shared_mutex_t&) = delete;
    static_shared_mutex_t& operator=(const static_shared_mutex_t&) = delete;

    /** @brief Block until no reader or writer holds the lock, then hold it alone. */
    void lock() noexcept {
        std::unique_lock<section_t> l(s_);
        while (writer_ || readers_ != 0) cv_.wait(l);
        writer_ = true;
    }
    /** @brief Give the exclusive hold back and wake every sleeper. */
    void unlock() noexcept {
        {
            const std::lock_guard<section_t> l(s_);
            writer_ = false;
        }
        cv_.notify_all();
    }
    /** @brief Hold the lock alone only if no reader or writer holds it now. */
    [[nodiscard]] bool try_lock() noexcept {
        const std::lock_guard<section_t> l(s_);
        if (writer_ || readers_ != 0) return false;
        writer_ = true;
        return true;
    }
    /** @brief Block until no writer holds the lock, then hold it shared. */
    void lock_shared() noexcept {
        std::unique_lock<section_t> l(s_);
        while (writer_) cv_.wait(l);
        ++readers_;
    }
    /** @brief Hold the lock shared only if no writer holds it now. */
    [[nodiscard]] bool try_lock_shared() noexcept {
        const std::lock_guard<section_t> l(s_);
        if (writer_) return false;
        ++readers_;
        return true;
    }
    /** @brief Give a shared hold back; the last reader out wakes a waiting writer. */
    void unlock_shared() noexcept {
        bool last = false;
        {
            const std::lock_guard<section_t> l(s_);
            last = --readers_ == 0;
        }
        if (last) cv_.notify_all();
    }

   private:
    /** @brief The portMUX critical section the counts are edited in. */
    struct section_t {
        portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;    /**< @brief The section's token. */
        void lock() noexcept { portENTER_CRITICAL(&mux); }  /**< @brief Enter. */
        void unlock() noexcept { portEXIT_CRITICAL(&mux); } /**< @brief Leave. */
    };

    section_t s_;               /**< @brief Guards @ref readers_ and @ref writer_. */
    std::uint32_t readers_ = 0; /**< @brief Shared holds outstanding. */
    bool writer_ = false;       /**< @brief Whether one task holds the lock exclusively. */
    static_condvar_t cv_;       /**< @brief Where a blocked reader or writer sleeps. */
};

/** @brief A FreeRTOS chip's binding of `config_t::sync_t`: the three types above. */
struct static_sync_t {
    using mutex_t = static_mutex_t;               /**< @brief The blocking lock. */
    using shared_mutex_t = static_shared_mutex_t; /**< @brief Shared readers, one writer. */
    using condvar_t = static_condvar_t;           /**< @brief Waits on a `unique_lock<mutex_t>`. */
};

// Discovery, not a knob, as in the std block: a standard library built without threads (newlib's
// libstdc++ for `arm-none-eabi`) has the lock templates but no mutex to bind.
#if !defined(__GLIBCXX__) || defined(_GLIBCXX_HAS_GTHREADS)
/** @brief The toolchain's blocking primitives, `config_t::sync_t`'s default: on ESP-IDF they are
 *         the pthread objects described above, so a build that keeps the heap out binds
 *         @ref static_sync_t instead (the ESP-IDF component does). */
struct std_sync_t {
    using mutex_t = std::mutex;                /**< @brief The blocking lock. */
    using shared_mutex_t = std::shared_mutex;  /**< @brief Shared readers, one writer. */
    using condvar_t = std::condition_variable; /**< @brief Waits on a `unique_lock<mutex_t>`. */
};

/** @brief Let another ready task run: what a spinner does while it waits on a publisher a
 *         preemption left half way. */
inline void yield_thread() noexcept { std::this_thread::yield(); }

/**
 * @brief Sleep the calling task for about @p d: the one sanctioned sleep in core, a contender
 *        that spun out on a host lock (`guard_mutex.hpp`).
 * @tparam Rep    The duration's tick count type.
 * @tparam Period The duration's tick length.
 */
template <class Rep, class Period>
inline void nap_thread(const std::chrono::duration<Rep, Period>& d) noexcept {
    std::this_thread::sleep_for(d);
}
#else
/** @brief Let another ready task run: what a spinner does while it waits on a publisher a
 *         preemption left half way. The kernel's own yield: this toolchain's
 *         `std::this_thread::yield` does nothing. */
inline void yield_thread() noexcept { taskYIELD(); }

/**
 * @brief Sleep the calling task for about @p d, at least one tick: the one sanctioned sleep in
 *        core, a contender that spun out on a host lock (`guard_mutex.hpp`).
 * @tparam Rep    The duration's tick count type.
 * @tparam Period The duration's tick length.
 */
template <class Rep, class Period>
inline void nap_thread(const std::chrono::duration<Rep, Period>& d) noexcept {
    const auto us = std::chrono::ceil<std::chrono::microseconds>(d).count();
    const auto ticks = static_cast<TickType_t>(us * configTICK_RATE_HZ / 1000000);
    vTaskDelay(ticks != 0 ? ticks : 1);
}
#endif

/** @brief Whether the process has never started a second thread (#1912): always false here, so
 *         every count update stays atomic (newlib publishes no such flag). */
[[nodiscard]] inline bool process_single_threaded() noexcept { return false; }

/** @brief This target has `membarrier(2)` with the private expedited command: FreeRTOS has none. */
inline constexpr bool kHaveMembarrier = false;

/** @brief Register for the private expedited `membarrier`: false, FreeRTOS has none. */
[[nodiscard]] inline bool membarrier_register() noexcept { return false; }

/** @brief Run the private expedited `membarrier`: false, FreeRTOS has none. */
[[nodiscard]] inline bool membarrier_fence() noexcept { return false; }

/**
 * @brief One joinable thread: a FreeRTOS task created static, whose control record,
 *        `StaticTask_t` and stack are ONE block drawn from a `tr::mem::block_source_t` (#2288).
 *
 * On ESP-IDF a `pthread_create` (and a `std::thread`, which is one) draws the task's stack and
 * its pthread record from the platform heap, which is what the zero-heap gate refuses in the
 * archive. A FreeRTOS task created static allocates nothing, so the block a link's own source
 * serves is the whole cost, and a starved source refuses the spawn with an error code instead of
 * an abort. The platform compiles this block's `src/static_thread.cpp`.
 *
 * The thread runs a plain function pointer with one argument. It is not a pthread:
 * `std::mutex`, `std::condition_variable` and `thread_local` all work from a FreeRTOS task
 * there, and a `thread_local` destructor runs when the task is deleted, which @ref join does
 * before it returns the block.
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
     * @brief Spawn @p fn(@p arg) on a new task.
     *
     * @param fn    The body; it runs once and the thread ends when it returns.
     * @param arg   Passed to @p fn unchanged.
     * @param stack Stack bytes, or 0 for the default: `CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT` on
     *              ESP-IDF, 3072 elsewhere.
     * @param name  The task name; must outlive the thread (a literal).
     * @param src   Where the control record, task block and stack come from; it MUST outlive
     *              the thread (until @ref join returns, or, for a thread that may be detached,
     *              the process).
     * @retval false The spawn failed (the source refused, or FreeRTOS did); nothing runs and
     *               nothing is held. Also false when a thread is already running here.
     */
    [[nodiscard]] bool start(entry_t fn, void* arg, std::size_t stack, const char* name,
                             mem::block_source_t& src) noexcept;

    /** @brief Wait for the thread to end and release what it held (idempotent); also reaps any
     *         detached thread that has finished (see @ref detach). */
    void join() noexcept;

    /**
     * @brief Let the thread run on without this object; it is no longer joinable here.
     *
     * A static task cannot return its own stack, so its block is PARKED on a process-wide
     * intrusive list (the link lives inside the block; a static lock guards it; nothing is
     * allocated). A parked block whose body has returned is reaped — the task deleted and the
     * block released to its source — by the next @ref start, @ref join or @ref detach on any
     * `static_thread_t` in the process, so it is held at most until then. The block's source
     * therefore MUST outlive the process: spawn a thread that may be detached from
     * `tr::mem::default_root()` or a source of the same lifetime.
     */
    void detach() noexcept;

    /** @brief True from a successful @ref start until @ref join or @ref detach. */
    [[nodiscard]] bool joinable() const noexcept;

   private:
    void* ctl_ = nullptr; /**< @brief The control record at the head of the drawn block. */
};

}  // namespace tr
