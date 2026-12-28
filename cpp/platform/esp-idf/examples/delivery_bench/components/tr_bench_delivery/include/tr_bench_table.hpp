/**
 * @file
 * @brief The text sink every arm set of @ref tr_bench_delivery_run writes to (#3185).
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

   private:
    char* buf_;
    std::size_t cap_;
    std::size_t len_ = 0;
};

/** @brief One arm set: writes its own section of the table. */
using arm_set_fn = void (*)(table_t& out);

/** @brief The per-delivery arms of #3185 (bench_delivery_arms.cpp). */
void delivery_arms(table_t& out);

/** @brief The remote-write arms of #3186, canonical path vs PAIR (bench_spelling_arms.cpp). */
void spelling_arms(table_t& out);

/** @brief The acknowledged field-write arms of #3284 (bench_field_write_arms.cpp). */
void field_write_arms(table_t& out);

/** @brief The plain-value read arms of #3286, accessor vs `over` (bench_plain_value_arms.cpp). */
void plain_value_arms(table_t& out);
/** @brief The Noise-over-UDP arms of #2064 and #3336: per frame, XXpsk3 and IKpsk2 handshakes,
 *         RAM (bench_noise_arms.cpp). */
void noise_arms(table_t& out);

}  // namespace tr::bench
