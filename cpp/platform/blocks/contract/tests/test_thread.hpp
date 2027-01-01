/**
 * @file
 * @brief `tr::testing::test_thread_t`: the second context the contract suites check against.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `std::thread` wherever the standard library has one. A library built without threads (newlib's
 * for `arm-none-eabi`, #3262) has none, and there it is the platform's own static thread with the
 * same constructor and join.
 */
#pragma once

#include <version>

#if !defined(__GLIBCXX__) || defined(_GLIBCXX_HAS_GTHREADS)

#include <thread>

namespace tr::testing {
using test_thread_t = std::thread;
}  // namespace tr::testing

#else

#include <functional>
#include <memory>
#include <utility>

#include "libtracer/core/mem_heap.hpp"
#include "libtracer/platform/sync.hpp"
#include "test_support.hpp"

namespace tr::testing {

/** @brief The part of `std::thread` the suites use, over `tr::static_thread_t`. */
class test_thread_t {
   public:
    /** @brief Run @p body on a new task. A task that does not start fails the suite. */
    template <typename F>
    explicit test_thread_t(F body) : state_(std::make_unique<state_t>(std::move(body))) {
        check(state_->thread.start([](void* arg) { static_cast<state_t*>(arg)->body(); },
                                   state_.get(), 0, "tr_test", tr::mem::heap_source()),
              "a second task starts");
    }
    /** @brief Wait for the body to return. */
    void join() { state_->thread.join(); }

   private:
    /** @brief What the running task points at, so the handle itself can move. */
    struct state_t {
        template <typename F>
        explicit state_t(F f) : body(std::move(f)) {}
        std::function<void()> body;
        tr::static_thread_t thread;
    };
    std::unique_ptr<state_t> state_;
};

}  // namespace tr::testing

#endif
