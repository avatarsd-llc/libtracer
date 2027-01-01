/**
 * @file
 * @brief The text sink every shared arm set writes to (#3185, #3560): the shim's output side.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdio>

namespace tr::bench {

/**
 * @brief Formatted text into a caller's fixed buffer: never allocates, never overflows.
 *
 * Every @ref put counts the bytes it WOULD have written, so @ref needed is the whole table's
 * length even after the buffer filled. @ref finish marks a truncated buffer.
 */
class table_t {
   public:
    /** @brief Write into @p buf, @p cap bytes, NUL included. */
    table_t(char* buf, std::size_t cap) noexcept : buf_(buf), cap_(cap) {
        if (cap_ != 0) buf_[0] = '\0';
    }

    /** @brief Append printf-formatted text; what does not fit is counted, not written. */
    [[gnu::format(printf, 2, 3)]] void put(const char* fmt, ...) noexcept {
        va_list ap;
        va_start(ap, fmt);
        const std::size_t room = len_ < cap_ ? cap_ - len_ : 0;
        const int n = std::vsnprintf(room != 0 ? buf_ + len_ : nullptr, room, fmt, ap);
        va_end(ap);
        if (n > 0) len_ += static_cast<std::size_t>(n);
    }

    /**
     * @brief Close the table: on truncation, overwrite the buffer's tail with a marker line.
     * @return The length the whole table needs, NUL excluded.
     */
    std::size_t finish() noexcept {
        if (len_ >= cap_ && cap_ != 0) {
            char mark[96];
            const int m = std::snprintf(
                mark, sizeof mark, "\n[TRUNCATED: buffer of %u B, the table needs %u B]\n",
                static_cast<unsigned>(cap_), static_cast<unsigned>(len_ + 1));
            const std::size_t k = m > 0 ? static_cast<std::size_t>(m) : 0;
            const std::size_t at = cap_ - 1 > k ? cap_ - 1 - k : 0;
            std::snprintf(buf_ + at, cap_ - at, "%s", mark);
        }
        return len_;
    }

    /** @brief Count one result line, and whether its verdict was a fail. */
    void count_row(bool failed) noexcept {
        ++rows_;
        fails_ += failed ? 1U : 0U;
    }
    /** @brief Result lines counted so far. */
    [[nodiscard]] unsigned rows() const noexcept { return rows_; }
    /** @brief Of them, the failed ones. */
    [[nodiscard]] unsigned fails() const noexcept { return fails_; }

   private:
    char* buf_;
    std::size_t cap_;
    std::size_t len_ = 0;
    unsigned rows_ = 0;
    unsigned fails_ = 0;
};

/** @brief One arm set: writes its own section of the table. */
using arm_set_fn = void (*)(table_t& out);

/** @brief The per-delivery arms of #3185 and the call arms of #3556 (delivery_arms.cpp). */
void delivery_arms(table_t& out);

/** @brief The remote-write arms of #3186, canonical path vs PAIR (spelling_arms.cpp). */
void spelling_arms(table_t& out);

/** @brief The acknowledged field-write arms of #3284 (field_write_arms.cpp). */
void field_write_arms(table_t& out);

/** @brief The plain-value read arms of #3286, accessor vs `over` (plain_value_arms.cpp). */
void plain_value_arms(table_t& out);

/** @brief The control-loop arms of #3562, per step over three block sources (control_arms.cpp). */
void control_arms(table_t& out);

/**
 * @brief Every shared arm set, in order, into @p out (run.cpp).
 *
 * ADD AN ARM SET HERE: write `void my_arms(table_t& out)` in its own source file beside this
 * one, against the shim (target.hpp) and, for its setup and checks, a scene header shared with
 * the host bench that times the same operation; declare it above and list it in run.cpp. It
 * writes its own heading and rows through `out.put` and keeps large objects (a router, a graph)
 * in static storage, not on the caller's stack.
 */
void shared_arm_sets(table_t& out);

/** @brief The Noise-over-UDP set (esp-idf/noise_arms.cpp): ESP-only, over lwIP loopback and PSA,
 *         run after the shared sets by @ref tr_bench_delivery_run. */
void noise_arms(table_t& out);

}  // namespace tr::bench
