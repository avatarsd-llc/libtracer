/**
 * @file
 * @brief The `mem::synchronized_pool_t` SYNCHRONISATION-POLICY seam (#770, ADR-0060 §2):
 *        the critical section is a compile-time policy, and it is the thing that makes
 *        the pool safe at a receive seam.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Host threads stand in for the single-core MCU's priority preemption: what an
 * interrupt-disable critical section serialises on an ESP32-C6, a lock serialises here,
 * and the free-list invariant under test is the same either way. The ESP-IDF policy
 * (`tr::esp::critical_guard_t`) cannot run on a host, so the seam — not that one adapter —
 * is what a host test can prove; the adapter is compile-gated by the IDF component build.
 *
 * Three checks, none of them needing a sanitizer to fire:
 *   1. POLICY ENGAGED — a counting policy proves every `alloc`/`destroy` really passes
 *      through the injected critical section (lock count == 2 × ops), so the seam is the
 *      mechanism and not decoration.
 *   2. NO DOUBLE HAND-OUT under contention — each thread stamps its slot with its own tag
 *      and reads it back; a slot handed to two live segments shows up as a mismatch.
 *   3. FREE-LIST INTACT afterwards — every slot is re-allocatable once the storm ends, so
 *      no slot was lost or duplicated into the list.
 *
 * A fourth, `census_snapshot_is_race_free`, DOES need the sanitizer: it samples the census
 * while another thread allocates, and only the tsan job sees a plain word read unlocked.
 *
 * THE ABLATION (#770): building this TU with `-DLIBTRACER_ABLATE_POOL_SYNC` swaps the
 * policy's `lock`/`unlock` for no-ops — the critical section, and nothing else, removed.
 * The run then goes RED without a sanitizer (measured: 3 threads × 20k iterations dies
 * on the mangled free list — SIGSEGV/exit 139 — before checks 2 and 3 even print). See
 * `cpp/core/tests/CMakeLists.txt` for the exact command; the ablation build is deliberately
 * NOT an `add_test` because "the race manifests" is a probabilistic pass condition.
 */
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/core/guard.hpp"
#include "libtracer/core/guard_mutex.hpp"
#include "libtracer/core/mem_pool.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/mem_source_sync.hpp"
#include "libtracer/core/segment.hpp"
#include "test_support.hpp"

namespace {

using tr::mutex_guard_t;
using tr::mem::synchronized_pool_t;
using tr::view::segment_ptr_t;
using tr::view::segment_t;

using tr::testing::check_quiet;

/**
 * @brief A host guard that COUNTS its acquisitions — the instrument for check 1.
 *
 * Wraps the shipped host guard (@ref tr::mutex_guard_t) so the counted section is the
 * real one. Under `LIBTRACER_ABLATE_POOL_SYNC` the wrapped section is dropped and only
 * the counter remains: the pool is then a bare, unsynchronised `pool_t` behind the same
 * type, which is exactly the defect #770 reports at the receive seam.
 */
struct counting_sync_t {
    static constexpr bool is_isr_safe = false;    /**< @brief Host mutex => not ISR-safe. */
    static constexpr bool is_nonblocking = false; /**< @brief May nap in the OS. */
    static constexpr bool may_spin = false;       /**< @brief Bounded wait, no pure spin. */
    static constexpr const char* name = "test_count_sync";  /**< @brief Backend name. */
    static inline std::atomic<std::size_t> acquisitions{0}; /**< @brief Lock count, all pools. */

    /** @brief Enter the critical section (ablated away when the guard is removed). */
    void lock() noexcept {
        acquisitions.fetch_add(1, std::memory_order_relaxed);
#ifndef LIBTRACER_ABLATE_POOL_SYNC
        inner_.lock();
#endif
    }
    /** @brief Leave the critical section. */
    void unlock() noexcept {
#ifndef LIBTRACER_ABLATE_POOL_SYNC
        inner_.unlock();
#endif
    }

    /** @brief The `tr::guard` lookup: one shared instance (each pool holds its own). */
    static counting_sync_t& for_address(const void*) noexcept {
        static counting_sync_t shared;
        return shared;
    }

   private:
    mutex_guard_t inner_{};
};

static_assert(tr::guard<mutex_guard_t>, "the shipped host guard models the trait");
static_assert(tr::guard<counting_sync_t>, "a user guard models the trait");
/** The ISR-safety trait is the GUARD's fact, forwarded by the pool (ADR-0047 §2). */
static_assert(synchronized_pool_t<mutex_guard_t>::is_isr_safe == mutex_guard_t::is_isr_safe,
              "the pool must publish its guard's ISR-safety, not its own guess");

using counted_pool_t = synchronized_pool_t<counting_sync_t>;

constexpr std::size_t kThreads = 3;
constexpr std::size_t kSlotPayload = 64;
constexpr std::size_t kIters = 20000;

/**
 * @brief Checks 1–3: N threads alloc / stamp / verify / release against one pool.
 *
 * The slab is sized so the pool holds a few more slots than there are threads: enough
 * that `alloc` usually succeeds, tight enough that the free list is genuinely hot.
 */
void contended_policy_seam() {
    std::vector<std::byte> slab((kThreads + 2) * (kSlotPayload + sizeof(segment_t) + 64));
    counted_pool_t pool(slab, kSlotPayload);
    check_quiet(pool.capacity() >= kThreads, "pool must hold at least one slot per thread");

    counting_sync_t::acquisitions.store(0, std::memory_order_relaxed);
    std::atomic<std::size_t> mismatches{0};
    std::atomic<std::size_t> ops{0};

    std::vector<std::thread> ts;
    for (std::size_t t = 0; t < kThreads; ++t) {
        ts.emplace_back([&, t] {
            const auto tag = static_cast<std::byte>(0x11 * (t + 1));
            for (std::size_t i = 0; i < kIters; ++i) {
                segment_t* raw = pool.alloc(kSlotPayload);
                if (raw == nullptr) continue;  // transient exhaustion — legal backpressure
                segment_ptr_t p = segment_ptr_t::adopt(raw);
                std::span<std::byte> b = raw->bytes;
                for (auto& byte : b) byte = tag;  // stamp our slot
                for (auto byte : b)               // no other live segment shares it
                    if (byte != tag) mismatches.fetch_add(1, std::memory_order_relaxed);
                ops.fetch_add(1, std::memory_order_relaxed);
                // p drops here -> destroy through the policy's critical section.
            }
        });
    }
    for (auto& th : ts) th.join();

    // 1. The policy is the mechanism: one lock per alloc + one per destroy.
    check_quiet(counting_sync_t::acquisitions.load() == 2 * ops.load(),
                "policy seam: the injected critical section was not taken on every alloc/destroy");
    check_quiet(ops.load() > 0, "policy seam: no allocation succeeded");
    // 2. No slot was live in two segments at once.
    check_quiet(mismatches.load() == 0, "policy seam: a slot was handed to two live segments");

    // 3. The free list survived: every slot is handed out again, exactly once.
    std::vector<segment_ptr_t> held;
    std::vector<std::byte*> bases;
    for (std::size_t i = 0; i < pool.capacity(); ++i) {
        segment_t* raw = pool.alloc(kSlotPayload);
        check_quiet(raw != nullptr, "free-list integrity: a slot went missing after the storm");
        if (raw == nullptr) break;
        bases.push_back(raw->bytes.data());
        held.push_back(segment_ptr_t::adopt(raw));
    }
    check_quiet(pool.alloc(kSlotPayload) == nullptr,
                "free-list integrity: the pool handed out more slots than it owns");
    for (std::size_t i = 0; i < bases.size(); ++i)
        for (std::size_t j = i + 1; j < bases.size(); ++j)
            check_quiet(bases[i] != bases[j],
                        "free-list integrity: one slot appeared twice in the list");
}

/**
 * @brief The WRAPPER FORWARDS THE WHOLE CENSUS, not half of it (#1503 finding 4).
 *
 * `synchronized_pool_t` forwarded `capacity()` and stopped there, so wrapping a bounded
 * resource in its thread-safe form lost its occupancy — on precisely the pool that is
 * shared, i.e. the one whose occupancy is hardest to reason about. `in_use()` is the
 * used-polarity primary (cpp/core/STYLE.md §Introspection), and free is derived from it.
 */
void wrapper_forwards_the_whole_census() {
    std::printf("\nwrapper census forwarding (#1503):\n");
    constexpr std::size_t kSlotPayload = 32;
    std::vector<std::byte> slab(8 * (kSlotPayload + sizeof(segment_t) + 64));
    synchronized_pool_t<mutex_guard_t> pool(slab, kSlotPayload);

    const std::size_t cap = pool.capacity();
    check_quiet(cap > 0, "census: the wrapped pool carved some slots");
    check_quiet(pool.in_use() == 0, "census: a fresh pool has nothing in use");

    std::vector<segment_ptr_t> held;
    for (std::size_t i = 0; i < 3 && i < cap; ++i) {
        segment_t* raw = pool.alloc(kSlotPayload);
        check_quiet(raw != nullptr, "census: the pool served a slot");
        if (raw == nullptr) break;
        held.push_back(segment_ptr_t::adopt(raw));
    }
    check_quiet(pool.in_use() == held.size(), "census: in_use counts USED slots, not free ones");
    check_quiet(pool.capacity() == cap, "census: the ceiling does not move under load");

    held.clear();
    check_quiet(pool.in_use() == 0, "census: reclaim returns every slot");
}

/**
 * @brief A census SNAPSHOT is a defined read: one thread allocates and frees while another
 *        samples the census (cpp/core/STYLE.md §Introspection, snapshot-coherence clause).
 *
 * Both pools keep their counts as plain words written under their guard, so both census reads
 * take that guard too. The ordinary run checks only that every sample is in range; the tsan
 * job is what fires if either read drops the guard.
 */
void census_snapshot_is_race_free() {
    std::printf("\ncensus snapshot under load:\n");
    constexpr std::size_t kRounds = 20000;

    std::vector<std::byte> slab(4 * (kSlotPayload + sizeof(segment_t) + 64));
    synchronized_pool_t<mutex_guard_t> pool(slab, kSlotPayload);
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (std::size_t i = 0; i < kRounds; ++i)
            if (void* p = pool.try_alloc(16, 8); p != nullptr) pool.release(p, 16, 8);
        done.store(true, std::memory_order_release);
    });
    bool in_range = true;
    while (!done.load(std::memory_order_acquire)) in_range &= pool.in_use() <= pool.capacity();
    writer.join();
    check_quiet(in_range, "snapshot: a sampled in_use() exceeded the ceiling");
    check_quiet(pool.in_use() == 0, "snapshot: every slot came back");

    // Small enough that the writer also drives the refusal arm the counters live on.
    alignas(std::max_align_t) std::byte bytes[256];
    std::array<tr::mem::size_class_t, 2> classes{};
    tr::mem::pool_source_t<tr::mem::sync_mutex_t> src(bytes, classes);
    done.store(false, std::memory_order_relaxed);
    std::thread carver([&] {
        for (std::size_t i = 0; i < kRounds; ++i) {
            const std::size_t n = 16 + 8 * (i % 64);
            if (void* p = src.try_alloc(n, 8); p != nullptr) src.release(p, n, 8);
        }
        done.store(true, std::memory_order_release);
    });
    while (!done.load(std::memory_order_acquire)) {
        const tr::mem::source_stats_t st = src.stats();
        in_range &= st.in_use <= st.capacity && src.used() <= st.capacity;
        in_range &= src.largest_refused() <= 16 + 8 * 63 && src.classes_used() <= classes.size();
        (void)src.refused();
        (void)src.overflowed();
    }
    carver.join();
    check_quiet(in_range, "snapshot: a sampled pool_source_t census was out of range");
    check_quiet(src.refused() > 0, "snapshot: the carver never reached the refusal arm");
}

}  // namespace

int main() {
    contended_policy_seam();
    wrapper_forwards_the_whole_census();
    census_snapshot_is_race_free();
#ifdef LIBTRACER_ABLATE_POOL_SYNC
    std::printf("mem_sync_policy_test: ABLATION build (critical section removed)\n");
#endif
    return tr::testing::summary("mem_sync_policy");
}
