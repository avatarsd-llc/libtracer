/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `tr::static_thread_t` as the std block spawns it (#2288): POSIX `pthread_create`, with
 *        the stack-size hint applied through its attr and a boot record from the caller's source.
 */

#include <pthread.h>

#include <cstddef>
#include <new>

#include "libtracer/core/mem_source.hpp"
#include "libtracer/platform/sync.hpp"

namespace tr {

namespace {

/** @brief What the new thread needs before it can run: drawn at start, released by the thread
 *         as its first act, so a detached thread never reads its (possibly gone) owner. */
struct boot_t {
    static_thread_t::entry_t fn;
    void* arg;
    mem::block_source_t* src;
};

void* thread_entry(void* p) {
    auto* const b = static_cast<boot_t*>(p);
    const boot_t copy = *b;
    copy.src->release(b, sizeof(boot_t), alignof(boot_t));
    copy.fn(copy.arg);
    return nullptr;
}

}  // namespace

bool static_thread_t::start(entry_t fn, void* arg, std::size_t stack, const char* /*name*/,
                            mem::block_source_t& src) noexcept {
    if (started_) return false;
    void* const p = src.try_alloc(sizeof(boot_t), alignof(boot_t));
    if (p == nullptr) return false;
    auto* const b = ::new (p) boot_t{fn, arg, &src};
    pthread_attr_t attr;
    ::pthread_attr_init(&attr);
    // A hint below the platform floor makes setstacksize answer EINVAL and leaves the attr's
    // default in place: the spawn still happens, on the default stack.
    if (stack != 0) (void)::pthread_attr_setstacksize(&attr, stack);
    // An error code, never a throw: a `std::thread` spawn failure is a `std::abort()` under
    // -fno-exceptions.
    started_ = ::pthread_create(&t_, &attr, &thread_entry, b) == 0;
    ::pthread_attr_destroy(&attr);
    if (!started_) src.release(b, sizeof(boot_t), alignof(boot_t));
    return started_;
}

void static_thread_t::join() noexcept {
    if (!started_) return;
    started_ = false;
    (void)::pthread_join(t_, nullptr);
}

void static_thread_t::detach() noexcept {
    if (!started_) return;
    started_ = false;
    (void)::pthread_detach(t_);
}

bool static_thread_t::joinable() const noexcept { return started_; }

}  // namespace tr
