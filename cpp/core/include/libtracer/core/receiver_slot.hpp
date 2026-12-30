/**
 * @file
 * @brief The one home of the transport delivery-tier mechanism: receiver storage, snapshot and
 *        tier select.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * receiver_slot — the ONE home of the transport delivery-tier mechanism. Every
 * transport adapter used to re-implement the same three behaviors around its
 * receiver pair: the guarded storage, a dirty-flag snapshot dance (dodging
 * a per-frame std::function heap copy), and the owning-rope-vs-borrowed-span
 * tier select. The slot owns all three behind four calls; the callbacks are
 * plain {function pointer, context} pairs (ADR-0047 hot-path shape), so the
 * per-frame snapshot is a trivial copy and the dirty flag ceases to exist.
 *
 * The storage is guarded by one generation word, not by a `tr::mutex_t` (#3413): every
 * link holds a slot for as long as it lives, and on an RTOS that mutex is a whole
 * semaphore, more than the four words it guarded. The `Tag...` pack prepends transport-defined
 * delivery tags (a bus link's sending-peer handle) to both sinks.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <utility>

#include "libtracer/core/park.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/view.hpp"

namespace tr::net {

/**
 * @brief The delivery-tier receiver slot every transport adapter shares.
 *
 * Holds the two inbound sinks of the ADR-0042/ADR-0053 receiver seam — the
 * borrowed-span sink and the owning-rope sink — as trivially-copyable
 * `{fn, ctx}` pairs, and performs the tier select on delivery: an owning frame
 * prefers the rope sink and falls back to handing the same bytes borrowed; a
 * borrowed frame can only ever go to the span sink (no adapter wraps a span
 * into a rope whose refcounts would lie about lifetime, ADR-0042 §1).
 *
 * Thread contract: setters may race the transport's receive thread and each other. A
 * deliver takes one coherent snapshot of both pairs, never a new `fn` beside a stale
 * `ctx`, and dispatches from it holding nothing (a sink may re-enter the transport, this
 * slot's setters included). Two installs overlapping, or a deliver landing inside one, wait
 * for it asleep (`%tr::park_wait`), so no frame is lost to an install. The context pointer's
 * lifetime is the caller's responsibility and must cover every possible delivery.
 *
 * @tparam Tag Extra leading sink parameters a transport tags deliveries with
 *             (e.g. `peer_handle_t` — a bus link's sending-peer handle, #1294).
 */
template <typename... Tag>
class receiver_slot_t {
   public:
    /** @brief The borrowed-span sink: the frame is valid only for the call. */
    using span_fn_t = void (*)(void* ctx, Tag..., std::span<const std::byte>);
    /** @brief The owning sink: refcounted rope links the sink may keep or forward. */
    using rope_fn_t = void (*)(void* ctx, Tag..., view::rope_t);

    /**
     * @brief Install (or clear, with nullptr) the borrowed-span sink.
     * @param fn  The sink; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible delivery.
     */
    void set(span_fn_t fn, void* ctx) noexcept { publish(span_fn_, span_ctx_, fn, ctx); }

    /**
     * @brief Install (or clear, with nullptr) the owning-rope sink.
     * @param fn  The sink; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible delivery.
     */
    void set_rope(rope_fn_t fn, void* ctx) noexcept { publish(rope_fn_, rope_ctx_, fn, ctx); }

    /**
     * @brief True iff an owning-rope sink is currently installed.
     *
     * The receive-loop strategy query: a transport that must choose its buffer
     * strategy BEFORE the blocking read (recv into a refcounted segment vs a
     * borrowed scratch) keys it off this, per iteration.
     */
    [[nodiscard]] bool has_rope() const noexcept {
        return rope_fn_.load(std::memory_order_acquire) != nullptr;
    }

    /**
     * @brief True iff ANY sink (span or rope) is currently installed.
     *
     * The precedence query for transports with two slots (a bus link's
     * peer-named slot vs the flat @c transport_t slot): deliver to the
     * higher-precedence slot iff it has a sink, else fall back.
     */
    [[nodiscard]] bool has_any() const noexcept {
        return has_rope() || span_fn_.load(std::memory_order_acquire) != nullptr;
    }

    /**
     * @brief Deliver one OWNING frame — the tier select.
     *
     * Prefers the rope sink (the frame crosses as a single-link rope the sink
     * may pin, subrope, or forward); with only a span sink installed, hands the
     * same bytes borrowed (the view is released when the call returns). No sink
     * installed drops the frame.
     *
     * @param tag   The transport's delivery tags (the `Tag...` pack).
     * @param frame The frame, narrowed to its exact length, owning its segment.
     */
    void deliver(Tag... tag, view::view_t frame) const {
        const snapshot_t s = snapshot();
        if (s.rope_fn != nullptr) {
            s.rope_fn(s.rope_ctx, tag..., view::rope_t{std::move(frame)});
        } else if (s.span_fn != nullptr) {
            s.span_fn(s.span_ctx, tag..., frame.bytes());
        }
    }

    /**
     * @brief Deliver one OWNING frame that is already a rope (a reassembling
     *        bus's group — chained slice views, never a flatten).
     *
     * The rope sink takes it as-is (zero-copy). A span-only sink needs
     * contiguous bytes: a single-link rope hands its bytes borrowed (zero-copy);
     * a multi-link rope pays ONE materialize into @p backend — the span tier's
     * honesty cost, never the rope tier's. A REFUSED materialize (an OOM, or a
     * DEVICE link the CPU cannot read) DROPS the frame (#917): before the refusal
     * had a name, its empty view was handed to the span sink as though those were
     * the frame's bytes — a truncated frame reported as a complete one.
     *
     * The slot keeps no counter: it answers whether a sink took the frame, and the
     * calling link counts a `false` on its own drop counter (#2504). The answer is
     * taken from the same snapshot the delivery used, so a sink swapped after a
     * caller's own @ref has_rope / @ref has_any query is still answered honestly.
     *
     * @param tag     The transport's delivery tags (the `Tag...` pack).
     * @param frame   The reassembled frame as the rope it already is.
     * @param backend Where a span-only fallback materializes a multi-link rope.
     * @return True iff a sink received the frame; false for an empty slot or a
     *         refused materialize, both of them a drop the caller names.
     */
    [[nodiscard]] bool deliver_rope(Tag... tag, view::rope_t frame,
                                    mem::mem_backend_t& backend = mem::heap_backend()) const {
        const snapshot_t s = snapshot();
        if (s.rope_fn != nullptr) {
            s.rope_fn(s.rope_ctx, tag..., std::move(frame));
            return true;
        }
        if (s.span_fn == nullptr) return false;
        const std::expected<view::view_t, view::flatten_err_t> flat =
            frame.try_materialize(backend);
        if (flat) s.span_fn(s.span_ctx, tag..., flat->bytes());
        return flat.has_value();
    }

    /**
     * @brief Deliver one BORROWED frame — span sink only, by construction.
     *
     * A borrowed span cannot become an owning rope (ADR-0042 §1), so an
     * installed rope sink is honestly ignored here; transports that can hand up
     * owning frames use @ref deliver instead.
     *
     * @param tag   The transport's delivery tags (the `Tag...` pack).
     * @param frame The frame bytes, valid only for the duration of the call.
     */
    void deliver_borrowed(Tag... tag, std::span<const std::byte> frame) const {
        const snapshot_t s = snapshot();
        if (s.span_fn != nullptr) s.span_fn(s.span_ctx, tag..., frame);
    }

   private:
    struct snapshot_t {
        span_fn_t span_fn;
        void* span_ctx;
        rope_fn_t rope_fn;
        void* rope_ctx;
    };

    /** @brief Store one pair as a single publish: the generation is odd while it runs. */
    template <typename Fn>
    void publish(std::atomic<Fn>& fn_word, std::atomic<void*>& ctx_word, Fn fn,
                 void* ctx) noexcept {
        std::uint32_t g = gen_.load(std::memory_order_relaxed);
        while ((g & 1U) != 0U || !gen_.compare_exchange_weak(g, g + 1, std::memory_order_acquire,
                                                             std::memory_order_relaxed)) {
            if ((g & 1U) == 0U) continue;  // lost the word to another install: `g` is reloaded
            tr::park_wait(gen_, g, std::memory_order_relaxed);
            g = gen_.load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_release);  // odd before either word moves
        fn_word.store(fn, std::memory_order_relaxed);
        ctx_word.store(ctx, std::memory_order_relaxed);
        gen_.store(g + 2, std::memory_order_release);
        tr::park_wake(gen_);
    }

    /** @brief Both pairs as one install left them; loads only, unless an install is running. */
    [[nodiscard]] snapshot_t snapshot() const noexcept {
        for (;;) {
            const std::uint32_t g = gen_.load(std::memory_order_acquire);
            if ((g & 1U) != 0U) {
                tr::park_wait(gen_, g, std::memory_order_relaxed);
                continue;
            }
            const snapshot_t s{span_fn_.load(std::memory_order_relaxed),
                               span_ctx_.load(std::memory_order_relaxed),
                               rope_fn_.load(std::memory_order_relaxed),
                               rope_ctx_.load(std::memory_order_relaxed)};
            std::atomic_thread_fence(std::memory_order_acquire);
            if (gen_.load(std::memory_order_relaxed) == g) return s;
        }
    }

    std::atomic<std::uint32_t> gen_{0}; /**< @brief Even: settled. Odd: an install runs. */
    std::atomic<span_fn_t> span_fn_{nullptr};
    std::atomic<void*> span_ctx_{nullptr};
    std::atomic<rope_fn_t> rope_fn_{nullptr};
    std::atomic<void*> rope_ctx_{nullptr};
};

// Every link carries this slot at rest, on every target (#3413): its two pairs and one word.
static_assert(sizeof(receiver_slot_t<>) <= 5 * sizeof(void*), "a receiver slot is five words");

}  // namespace tr::net
