// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
/**
 * @file pmu_read.hpp
 * @brief A user-mode PMU counter read with no syscall per sample (#3560).
 *
 * `instr_count.hpp` brackets a batch with two `ioctl`s and a `read`, which is right for a
 * count per batch and far too heavy to bracket one operation. This reader opens the same kind
 * of event (`perf_event_open`, user mode only, the calling thread), maps the event's control
 * page, and reads the counter with `rdpmc` under the page's sequence lock, as the kernel's
 * perf documentation describes for self-monitoring. It is what the shared arm sets'
 * host shim (`tr_bench_arms/host/target_impl.hpp`) samples one operation with.
 *
 * Where the kernel or the hypervisor does not allow user `rdpmc` (`cap_user_rdpmc` clear, a
 * guest without a virtual PMU, `perf_event_paranoid` 3), @ref pmu_counter_t::available is
 * false and the caller falls back to its own clock and says so. No library timer and no clock
 * read is involved: the library reads none (CLAUDE.md).
 */
#pragma once

#include <cstdint>

#if defined(__linux__) && defined(__x86_64__)
#include <linux/perf_event.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace bench {

/** @brief One user-mode hardware event of the calling thread, read with `rdpmc`. */
class pmu_counter_t {
   public:
    /** @brief Open @p config (`PERF_COUNT_HW_CPU_CYCLES`, `PERF_COUNT_HW_INSTRUCTIONS`, ...). */
    explicit pmu_counter_t([[maybe_unused]] std::uint64_t config) {
#if defined(__linux__) && defined(__x86_64__) && defined(__NR_perf_event_open)
        perf_event_attr attr{};
        attr.type = PERF_TYPE_HARDWARE;
        attr.size = sizeof(attr);
        attr.config = config;
        attr.pinned = 1;  // never multiplexed: a counter it cannot get is refused, not scaled
        attr.exclude_kernel = 1;
        attr.exclude_hv = 1;
        fd_ = static_cast<int>(syscall(__NR_perf_event_open, &attr, 0, -1, -1, 0));
        if (fd_ < 0) return;
        void* const p = mmap(nullptr, static_cast<std::size_t>(sysconf(_SC_PAGESIZE)), PROT_READ,
                             MAP_SHARED, fd_, 0);
        if (p == MAP_FAILED) {
            close_all();
            return;
        }
        page_ = static_cast<const perf_event_mmap_page*>(p);
        if (!page_->cap_user_rdpmc || page_->index == 0) close_all();
#endif
    }
    ~pmu_counter_t() { close_all(); }
    pmu_counter_t(const pmu_counter_t&) = delete;
    pmu_counter_t& operator=(const pmu_counter_t&) = delete;

    /** @brief Whether the counter can be read from user mode. */
    [[nodiscard]] bool available() const noexcept { return page_ != nullptr; }

    /** @brief The counter's current value. Only meaningful when @ref available. */
    [[nodiscard, gnu::always_inline]] std::uint64_t read() const noexcept {
#if defined(__linux__) && defined(__x86_64__)
        std::uint32_t seq = 0;
        std::uint64_t count = 0;
        do {
            seq = page_->lock;
            asm volatile("" ::: "memory");
            const std::uint32_t idx = page_->index;
            count = static_cast<std::uint64_t>(page_->offset);
            if (idx != 0) {
                const unsigned width = page_->pmc_width;
                std::uint64_t pmc = __builtin_ia32_rdpmc(static_cast<int>(idx - 1));
                pmc <<= 64 - width;
                count += static_cast<std::uint64_t>(static_cast<std::int64_t>(pmc) >> (64 - width));
            }
            asm volatile("" ::: "memory");
        } while (page_->lock != seq);
        return count;
#else
        return 0;
#endif
    }

   private:
    void close_all() noexcept {
#if defined(__linux__) && defined(__x86_64__)
        if (page_ != nullptr)
            munmap(const_cast<perf_event_mmap_page*>(page_),
                   static_cast<std::size_t>(sysconf(_SC_PAGESIZE)));
        if (fd_ >= 0) close(fd_);
        page_ = nullptr;
        fd_ = -1;
#endif
    }

    int fd_ = -1;
#if defined(__linux__) && defined(__x86_64__)
    const perf_event_mmap_page* page_ = nullptr;
#else
    const void* page_ = nullptr;
#endif
};

}  // namespace bench
