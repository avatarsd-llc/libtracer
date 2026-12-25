/**
 * @file
 * @brief `tr::inline_sync_t`, the single-executor sync policy, and the park table with no
 *        stripes (#2596).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Every leg runs the policy's own contract by naming it: its locks are empty types the standard
 * lock templates take, a wait whose predicate holds returns at once, and a wait that would block
 * stops the process, in every build type. Each stop is observed in a forked child, as
 * `rope_cursor_assert_test` observes its asserts. The `sync=inline` leg, which binds the policy
 * with `kParkStripes = 0`, also runs the bound path: `tr::kSingleExecutor`, and a park on a
 * moved word returning while one on an unmoved word stops.
 */

#include "libtracer/platform/inline_sync.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <mutex>
#include <shared_mutex>
#include <type_traits>

#include "libtracer/core/park.hpp"
#include "libtracer/core/sync.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;

/** @brief Child exit code meaning "the wait stopped" (SIGABRT was caught). */
constexpr int kAborted = 91;
/** @brief Child exit code meaning "the wait returned" — the redden signal. */
constexpr int kSurvived = 0;

/** @brief Child SIGABRT handler: report the stop by exit code, never by a core dump. */
extern "C" void on_abort(int) { ::_exit(kAborted); }

/** @brief Run @p fn in a forked child with its stdio dropped; true iff it aborted. */
template <class Fn>
bool aborts(Fn&& fn) {
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) {
        std::signal(SIGABRT, on_abort);
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
        }
        fn();
        ::_exit(kSurvived);
    }
    if (pid < 0) return false;
    int status = 0;
    if (::waitpid(pid, &status, 0) != pid) return false;
    if (WIFSIGNALED(status)) return WTERMSIG(status) == SIGABRT;
    return WIFEXITED(status) && WEXITSTATUS(status) == kAborted;
}

using sync_t = tr::inline_sync_t;

static_assert(std::is_empty_v<sync_t::mutex_t> && std::is_empty_v<sync_t::shared_mutex_t> &&
                  std::is_empty_v<sync_t::condvar_t>,
              "the single-executor primitives hold no state");
static_assert(tr::detail::single_executor_v<sync_t>, "inline_sync_t declares one executor");
static_assert(!tr::detail::single_executor_v<tr::std_sync_t>,
              "a policy that declares nothing is not single-executor");

/** @brief The locks are taken and given through the standard templates, and never refuse. */
void test_locks() {
    sync_t::mutex_t m;
    {
        std::unique_lock<sync_t::mutex_t> lock(m);
        check(lock.owns_lock(), "a unique_lock takes the inline mutex");
    }
    check(m.try_lock(), "try_lock never refuses: one executor never contends");
    m.unlock();
    sync_t::shared_mutex_t rw;
    {
        const std::shared_lock<sync_t::shared_mutex_t> a(rw);
        check(rw.try_lock_shared(), "a second shared hold is admitted");
        rw.unlock_shared();
    }
    const std::lock_guard<sync_t::shared_mutex_t> w(rw);
}

/** @brief A wait whose predicate holds returns; one that would block stops. */
void test_waits() {
    sync_t::mutex_t m;
    sync_t::condvar_t cv;
    std::unique_lock<sync_t::mutex_t> lock(m);
    int asked = 0;
    cv.wait(lock, [&] { return ++asked != 0; });
    check(asked == 1, "a wait whose predicate holds asks once and returns");
    cv.notify_one();
    cv.notify_all();
    check(aborts([&] { cv.wait(lock, [] { return false; }); }),
          "a wait whose predicate is false stops: nobody else can make it true");
    check(aborts([&] { cv.wait(lock); }), "a wait with no predicate stops");
}

/** @brief On the bound path: the build's own trait, and a park table with no stripes. */
void test_bound() {
    if constexpr (tr::detail::kParkStripes == 0) {
        check(tr::kSingleExecutor, "a build with no park stripes is single-executor");
        std::atomic<unsigned> word{1};
        tr::park_wait(word, 0u, std::memory_order_acquire);  // moved: returns at once
        tr::park_wake(word);                                 // nobody sleeps: does nothing
        check(aborts([&] { tr::park_wait(word, 1u, std::memory_order_acquire); }),
              "a park on an unmoved word stops on one executor");
    }
    check(tr::kSingleExecutor == std::is_same_v<tr::graph::config_t::sync_t, tr::inline_sync_t>,
          "tr::kSingleExecutor follows the bound policy");
}

}  // namespace

int main() {
    test_locks();
    test_waits();
    test_bound();
    return tr::testing::summary("inline_sync");
}
