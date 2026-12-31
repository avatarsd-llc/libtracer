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
 * The storage is guarded by one generation word in each slot and one `tr::mutex_t` that all
 * slots share (#3413): every link holds a slot for as long as it lives, and on an RTOS a mutex
 * is a whole semaphore, more than the four words it guarded. Installs are wiring, so one at a
 * time is enough. The `Tag...` pack prepends transport-defined delivery tags (a bus link's
 * sending-peer handle) to both sinks.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <utility>

#include "libtracer/core/rope.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/view.hpp"
#include "libtracer/platform/sync.hpp"

namespace tr::detail {

/**
 * @brief The words of a @ref tr::net::receiver_slot_t and the rules that guard them, for every tag
 * pack: a function pointer is stored as `void (*)()` and cast back by the slot that knows it.
 *
 * An install runs under one mutex that all slots share, and keeps the slot's generation odd while
 * it stores. A delivery loads the words and takes them when the generation was even and did not
 * move. Otherwise it takes and gives back that mutex and loads them again, so a delivering task
 * that met an install lends the installing one its priority and never spins against it (ADR-0063
 * erratum 1). The mutex is a leaf: nothing is called and no other lock is taken under
 * it, and no sink runs under it, so a sink may install and an install may hold any other lock.
 */
class receiver_words_t {
   protected:
    /** @brief Any sink's function pointer. */
    using any_fn_t = void (*)();
    /** @brief One sink: the function and the context it was installed with. */
    struct sink_t {
        any_fn_t fn;
        void* ctx;
    };
    /** @brief Both sinks as one install left them. */
    struct snapshot_t {
        sink_t span;
        sink_t rope;
    };
    /** @brief One sink's two words, which an install stores as one. */
    struct words_t {
        std::atomic<any_fn_t> fn{nullptr};
        std::atomic<void*> ctx{nullptr};
    };

    /** @brief Store one sink as a single publish: the generation is odd while it runs. */
    [[gnu::noinline]] void publish(words_t& words, any_fn_t fn, void* ctx) noexcept {
        const std::lock_guard lock(install_mutex());
        const std::uint32_t g = gen_.load(std::memory_order_relaxed);
        gen_.store(g + 1, std::memory_order_relaxed);
        words.fn.store(fn, std::memory_order_release);  // odd before either word moves
        words.ctx.store(ctx, std::memory_order_release);
        gen_.store(g + 2, std::memory_order_release);
    }

    /** @brief Both sinks as one install left them; loads only, unless an install is running. */
    [[nodiscard]] snapshot_t snapshot() const noexcept {
        for (;;) {
            const std::uint32_t g = gen_.load(std::memory_order_acquire);
            // Acquire: a word of a later install brings that install's odd generation with it.
            const snapshot_t s{{span_.fn.load(std::memory_order_acquire),
                                span_.ctx.load(std::memory_order_acquire)},
                               {rope_.fn.load(std::memory_order_acquire),
                                rope_.ctx.load(std::memory_order_acquire)}};
            if ((g & 1U) == 0U && gen_.load(std::memory_order_relaxed) == g) return s;
            const std::lock_guard met(install_mutex());  // sleep until that install is done
        }
    }

    words_t span_; /**< @brief The borrowed-span sink. */
    words_t rope_; /**< @brief The owning-rope sink. */

   private:
    /** @brief The one lock of every slot in the program, taken by an install and by a delivery
     *         that met one. */
    [[gnu::noinline]] static tr::mutex_t& install_mutex() noexcept {
        static tr::mutex_t m;
        return m;
    }

    std::atomic<std::uint32_t> gen_{0}; /**< @brief Even: settled. Odd: an install runs. */
};

}  // namespace tr::detail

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
 * slot's setters included). Two installs overlapping, on any slots, or a deliver landing inside
 * one, wait for it on a mutex all slots share, so no frame is lost to an install. The context
 * pointer's lifetime is the caller's responsibility and must cover every possible delivery.
 *
 * @tparam Tag Extra leading sink parameters a transport tags deliveries with
 *             (e.g. `peer_handle_t` — a bus link's sending-peer handle, #1294).
 */
template <typename... Tag>
class receiver_slot_t : private tr::detail::receiver_words_t {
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
    void set(span_fn_t fn, void* ctx) noexcept {
        publish(span_, reinterpret_cast<any_fn_t>(fn), ctx);
    }

    /**
     * @brief Install (or clear, with nullptr) the owning-rope sink.
     * @param fn  The sink; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible delivery.
     */
    void set_rope(rope_fn_t fn, void* ctx) noexcept {
        publish(rope_, reinterpret_cast<any_fn_t>(fn), ctx);
    }

    /**
     * @brief True iff an owning-rope sink is currently installed.
     *
     * The receive-loop strategy query: a transport that must choose its buffer
     * strategy BEFORE the blocking read (recv into a refcounted segment vs a
     * borrowed scratch) keys it off this, per iteration.
     */
    [[nodiscard]] bool has_rope() const noexcept {
        return rope_.fn.load(std::memory_order_acquire) != nullptr;
    }

    /**
     * @brief True iff ANY sink (span or rope) is currently installed.
     *
     * The precedence query for transports with two slots (a bus link's
     * peer-named slot vs the flat @c transport_t slot): deliver to the
     * higher-precedence slot iff it has a sink, else fall back.
     */
    [[nodiscard]] bool has_any() const noexcept {
        const snapshot_t s = snapshot();
        return s.rope.fn != nullptr || s.span.fn != nullptr;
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
        if (s.rope.fn != nullptr) {
            call(s.rope, tag..., view::rope_t{std::move(frame)});
        } else if (s.span.fn != nullptr) {
            call(s.span, tag..., frame.bytes());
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
        if (s.rope.fn != nullptr) {
            call(s.rope, tag..., std::move(frame));
            return true;
        }
        if (s.span.fn == nullptr) return false;
        const std::expected<view::view_t, view::flatten_err_t> flat =
            frame.try_materialize(backend);
        if (flat) call(s.span, tag..., flat->bytes());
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
        if (s.span.fn != nullptr) call(s.span, tag..., frame);
    }

   private:
    /** @brief Call the borrowed-span sink @p s . */
    static void call(sink_t s, Tag... tag, std::span<const std::byte> frame) {
        reinterpret_cast<span_fn_t>(s.fn)(s.ctx, tag..., frame);
    }
    /** @brief Call the owning-rope sink @p s . */
    static void call(sink_t s, Tag... tag, view::rope_t frame) {
        reinterpret_cast<rope_fn_t>(s.fn)(s.ctx, tag..., std::move(frame));
    }
};

// Every link carries this slot at rest, on every target (#3413): its two pairs and one word.
static_assert(sizeof(receiver_slot_t<>) <= 5 * sizeof(void*), "a receiver slot is five words");

}  // namespace tr::net
