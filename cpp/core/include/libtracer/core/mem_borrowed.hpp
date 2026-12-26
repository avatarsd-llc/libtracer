/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * mem_borrowed — wrap caller-owned bytes in a segment WITHOUT taking ownership
 * of them. destroy returns only the small segment_t control block libtracer
 * drew; the user's bytes are never touched. This is the transparent
 * byte-router / live-raw MVP (ADR-0012): point a segment at a register, a
 * program variable, a const ROM table, or any externally-owned buffer, and
 * libtracer routes those bytes — no copy, no CRC imposed. The caller guarantees
 * the bytes stay valid while any view holds them.
 *
 * The single-argument helpers draw the control block from the default value source
 * (`mem::value_source()`) and return it there, never to the process heap: the host root's value
 * pool, the MCU arena, or the platform heap only on the heap-rooted build (#2090). A graph built
 * over an injected source draws its control blocks from that source instead, through a
 * `borrowed_backend_t` the deployer builds over `graph_t::value_source()` and hands to the
 * seam-taking `view::borrow` / `view::borrow_const` overloads (ADR-0079 Decision 4, #2660,
 * #2665). A truly zero-allocation
 * static descriptor — the permanent MMIO segment whose refcount is never released — is the
 * deferred mem_mmio backend.
 */
#pragma once

#include <new>
#include <span>

#include "libtracer/core/backend.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/segment.hpp"

/**
 * @file
 * @brief The `mem_borrowed` L0 backend (`tr::mem`) and its L1 borrow helpers (`tr::view`).
 */

namespace tr::mem {

/**
 * @brief Backend for borrowed bytes: draws and returns only the `segment_t` control block,
 *        through the block source it was built over.
 *
 * One class serves both address spaces: @p space is what its segments report, and the tag
 * follows it, so `mem::transfer` refuses a `DEVICE` borrow like any other device segment.
 *
 * A deployer that injects a source into a graph builds one of these over that graph's
 * @c value_source and borrows through it, so a borrowed value's control block is charged to
 * the injected store like every other value draw (ADR-0079 Decision 4, #2660). Like the
 * source, it must outlive every segment it served.
 */
class borrowed_backend_t final : public mem_backend_t {
    block_source_t* src_; /**< @brief Where the control blocks come from. */
    mem_space_t space_;   /**< @brief What its segments report. */

   public:
    /** @brief A backend whose control blocks come from @p src and whose segments report
     *         @p space. @p src must outlive every segment it served. */
    borrowed_backend_t(block_source_t& src, mem_space_t space) noexcept
        : mem_backend_t(space == mem_space_t::DEVICE ? "mem_borrowed_device" : "mem_borrowed"),
          src_(&src),
          space_(space) {}

    /**
     * @brief A segment over @p bytes, its control block drawn from this backend's source.
     * @retval nullptr The source refused the control block (backpressure).
     */
    [[nodiscard]] view::segment_t* wrap(std::span<std::byte> bytes) noexcept {
        void* const p = src_->try_alloc(sizeof(view::segment_t), alignof(view::segment_t));
        return p == nullptr ? nullptr : ::new (p) view::segment_t(this, bytes);
    }
    /** @brief Return the control block to the source it came from; the bytes are not ours. */
    void destroy(view::segment_t* seg) noexcept override {
        seg->~segment_t();
        src_->release(seg, sizeof(view::segment_t), alignof(view::segment_t));
    }
    /** @brief The address space its segments report. */
    [[nodiscard]] mem_space_t space() const noexcept override { return space_; }
    /** @brief `BORROWED`, or `BORROWED_DEVICE` for a device-space borrow. */
    [[nodiscard]] backend_tag tag() const noexcept override {
        return space_ == mem_space_t::DEVICE ? backend_tag::BORROWED_DEVICE : backend_tag::BORROWED;
    }

    // Module-set traits (ADR-0047 §2). `needs_cache_ops` is read by `mem::transfer`. A
    // DEVICE borrow is host memory tagged DEVICE (a vendor-free stand-in), and
    // `mem::transfer` refuses it by its SPACE tag, not this trait (#928).
    static constexpr bool needs_cache_ops =
        false; /**< @brief No DMA cache maintenance (host RAM). */
    static constexpr bool is_isr_safe =
        false; /**< @brief `destroy` returns the control block to a source that may lock. */
    static constexpr bool is_nonblocking =
        false; /**< @brief The source may lock or draw a slab (#928). */
    static constexpr bool owns_bytes =
        false; /**< @brief Borrows caller-owned bytes — must NOT be durably stored. */
};

namespace detail {

/** @brief The process-wide borrowed backend (function-local static) over the default value
 *         source. */
[[nodiscard]] inline borrowed_backend_t& borrowed_backend() noexcept {
    static borrowed_backend_t backend(value_source(), mem_space_t::HOST);
    return backend;
}

/** @brief The process-wide borrowed backend whose segments report `DEVICE` space — for
 *         non-CPU memory (and as a vendor-free stand-in to test the codec's device-link
 *         handling). */
[[nodiscard]] inline borrowed_backend_t& borrowed_device_backend() noexcept {
    static borrowed_backend_t backend(value_source(), mem_space_t::DEVICE);
    return backend;
}

}  // namespace detail

}  // namespace tr::mem

namespace tr::view {

/**
 * @brief The seam-taking `%borrow`: wrap writable caller-owned @p bytes in a segment without
 *        owning them, the control block drawn from @p backend's source.
 *
 * The writable twin of the seam-taking `%borrow_const`: a graph over an injected source is
 * written through it, with @p backend built over that graph's @c value_source (ADR-0079
 * Decision 4, #2665). A refusal is a null segment, the same by-value BACKPRESSURE channel as
 * `%borrow_const`: the caller answers BACKPRESSURE and does not write, so the vertex keeps its
 * value.
 *
 * @param bytes   The caller-owned bytes; they must outlive every view over the segment.
 * @param backend Where the control block comes from; it must outlive the segment.
 * @retval nullptr The backend's source refused the control block (BACKPRESSURE).
 */
[[nodiscard]] inline segment_ptr_t borrow(std::span<std::byte> bytes,
                                          mem::borrowed_backend_t& backend) {
    return segment_ptr_t::adopt(backend.wrap(bytes));
}

/**
 * @brief Wrap writable caller-owned @p bytes in a segment without owning them, the control
 *        block drawn from the default value source (@ref mem::value_source).
 *
 * An L1 handle producer (docs/adr/0016 §2). The caller guarantees the bytes
 * outlive every view that holds them.
 */
[[nodiscard]] inline segment_ptr_t borrow(std::span<std::byte> bytes) {
    return borrow(bytes, mem::detail::borrowed_backend());
}

/**
 * @brief The seam-taking `%borrow_const`: wrap read-only caller-owned @p bytes (ROM, a const
 *        table, an MMIO read view), the control block drawn from @p backend's source.
 *
 * The overload a graph over an injected source is written through, with @p backend built over
 * that graph's @c value_source (#2660), as the seam-taking `%over_bytes` is with its
 * @c value_backend. A refusal is a null segment, the same by-value BACKPRESSURE channel as
 * `%over_bytes`' `std::nullopt`: the caller answers BACKPRESSURE and does not write, so the
 * vertex keeps its value.
 *
 * @param bytes   The caller-owned bytes; they must outlive every view over the segment.
 * @param backend Where the control block comes from; it must outlive the segment.
 * @retval nullptr The backend's source refused the control block (BACKPRESSURE).
 */
[[nodiscard]] inline segment_ptr_t borrow_const(std::span<const std::byte> bytes,
                                                mem::borrowed_backend_t& backend) {
    std::span<std::byte> writable(const_cast<std::byte*>(bytes.data()), bytes.size());
    return segment_ptr_t::adopt(backend.wrap(writable));
}

/**
 * @brief Wrap read-only caller-owned @p bytes, the control block drawn from the default value
 *        source (@ref mem::value_source).
 *
 * The span is const; libtracer never writes through a borrowed-const segment,
 * so the `const_cast` only restores the segment's uniform writable-at-the-type-
 * level base.
 */
[[nodiscard]] inline segment_ptr_t borrow_const(std::span<const std::byte> bytes) {
    return borrow_const(bytes, mem::detail::borrowed_backend());
}

/**
 * @brief Wrap caller-owned @p bytes as a `DEVICE`-space (non-CPU) segment.
 *
 * The resulting view reports @ref view_t::is_device; the codec must not
 * CPU-dereference it (docs/adr/0024). A real device backend lives in the
 * linux `cuda` platform module and registers its own byte-move (`register_device_backend`);
 * this borrow tags existing memory `DEVICE` (e.g. for tests or a custom binding),
 * registers nothing, and so `mem::transfer` refuses it.
 */
[[nodiscard]] inline segment_ptr_t borrow_device(std::span<std::byte> bytes) {
    return segment_ptr_t::adopt(mem::detail::borrowed_device_backend().wrap(bytes));
}

}  // namespace tr::view
