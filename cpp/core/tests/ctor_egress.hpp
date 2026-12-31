/**
 * @file
 * @brief Checks that a link's constructor wired its base's egress store to the `memory.io` it
 *        was given (#3602): shared by the kinds whose own frames do not go through the base.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <span>

#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/core/value.hpp"
#include "libtracer/core/view.hpp"
#include "test_support.hpp"

namespace tr::testing {

/** @brief A `memory.io` over the raw heap that counts what it serves. */
class counted_io_t final : public mem::block_source_t {
   public:
    counted_io_t() noexcept : block_source_t("counted-io") {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        served_.fetch_add(1, std::memory_order_relaxed);
        return mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        mem::heap_source().release(p, bytes, align);
    }
    /** @brief How many blocks it has served. */
    [[nodiscard]] std::size_t served() const noexcept {
        return served_.load(std::memory_order_relaxed);
    }

   private:
    std::atomic<std::size_t> served_{0};
};

/**
 * @brief Check that @p link, built over @p io with no `set_egress_source` call, reports @p io
 *        as its egress store and draws a wide retained send's gather table from it.
 *
 * The control is the narrow form of the same send, whose table fits the base's stack array:
 * the wide one draws exactly one block more. Call it on a link that is not up, so nothing
 * else sends on it.
 */
inline void check_ctor_wires_egress(net::transport_t& link, const counted_io_t& io) {
    check(&link.egress_source() == &io, "  the base's egress store is memory.io");
    const view::view_t one = view::view_t::over(view::heap_alloc(1));
    const std::array<std::span<const std::byte>, 16> head{one.bytes()};
    const graph::value_ref_t value = graph::value_ref_t::composed(view::rope_t(one));
    const auto draws = [&](std::size_t width) {
        const std::size_t before = io.served();
        link.send(std::span(head).first(width), *value, graph::delivery_lane_t{});
        return io.served() - before;
    };
    const std::size_t narrow = draws(1);
    check(draws(head.size()) == narrow + 1, "  and a wide send's gather is drawn from it");
}

}  // namespace tr::testing
