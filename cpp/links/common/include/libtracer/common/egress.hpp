/**
 * @file
 * @brief The one egress module every stream link adapts (ADR-0087 §2, #2144): one shared
 *        refcounted frame per send, one ring of frame references per (peer, vertex), and a
 *        writer elected by try-lock.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * **One frame per send.** A send that has to wait builds its frame ONCE, in one block drawn
 * from the link's own egress source (@ref tr::net::egress_frame_t): the link's framing and the
 * caller's head spans are copied into it, and a payload that arrived as a published value is
 * kept by reference (`value_ref_t::keep`), never copied. Every peer the send reaches holds a
 * reference to that one block, so a fan-out to N peers costs one gather into one frame, not
 * N copies. A send that does not have to wait builds nothing: it writes straight from the
 * caller's memory.
 *
 * **One ring per (peer, vertex), one mechanism for SAMPLE and STREAM** (ADR-0087 §2, Q5).
 * A send names the lane it rides (@ref tr::graph::delivery_lane_t): the subscription edge it
 * comes from, and the shape the local vertex declared when the edge was admitted — its
 * retention depth and its §4.4 arm. Each peer (@ref tr::net::egress_peer_t) holds the frame on
 * the wire and, behind it, one ring per lane with frames waiting. Nothing else picks the shape,
 * and the `delivery_class` bits are never read here.
 *
 * - **Depth 1 is a SAMPLE.** A newer frame overwrites the one waiting, so the newest frame
 *   wins and a slow peer holds one reference per vertex, not a queue. It is the degenerate
 *   ring, not a separate slot type.
 * - **Depth N is a STREAM.** Frames leave in order. A full ring follows the vertex's §4.4
 *   arm (RFC-0025): best-effort sheds the OLDEST waiting frame; reliable refuses the newest.
 *   Both are counted, never silent.
 * - **Round-robin across lanes, FIFO inside one.** A vertex that publishes fast cannot push
 *   another vertex's frames out of the peer's queue: each has its own ring.
 * - **Frames from no vertex** (a reply, a control frame) ride the peer's control lane: depth
 *   @ref tr::net::kEgressControlDepth, best-effort.
 *
 * A lane's ring is drawn from the link's source when its first frame has to wait and goes back
 * when its last one leaves, so a peer that keeps up holds no ring at all.
 *
 * **The producer writes, elected by try-lock** (ADR-0087 Q6). A sender that finds the peer
 * idle — no writer, nothing waiting — takes the writer role and writes its own record
 * directly. A sender that finds a writer in flight puts its reference in the ring and
 * returns; it never waits on another sender's write. The holder drains the ring before it
 * lets the role go, and re-checks it after (the store-buffering pattern: a pusher draws its
 * lane, then claims; the writer lets the role go, then reads the round, all seq_cst), so
 * nothing is stranded. A sender to an idle peer takes no lock at all: the claim is a
 * try-lock and "nothing waits" is one atomic read (#2145); the peer's own lane lock (#2310)
 * is taken only to put a frame in a lane or take one out, so no two peers share a lock. A write
 * that the socket cuts short keeps its frame on the wire with its offset: the rest goes on the
 * peer's next turn, so a part write never desyncs the stream.
 *
 * **A stall is counted, never judged** (#2899). An offer that found its STREAM lane full, so
 * that the ring's arm shed a frame, on a turn that moved no byte is counted as a stall. Nothing
 * here closes a peer for it: the writer never waits (#2252) and a full lane sheds counted frames,
 * so nothing wedges. A peer that stopped reading is closed by the application's liveness check
 * (@ref tr::net::egress_t::condemn_held, #2198), on the application's own `now`; a link whose
 * application never checks sees counted drops. Only a failed write that cut a frame mid-way
 * condemns the peer at once, since its stream can never be resynced. No timer and no clock read
 * here.
 *
 * **Which thread frees** (ADR-0072, ADR-0080). A frame reference may be dropped by whichever
 * thread finishes or sheds it, so its block comes from a source that is safe to free on any
 * thread, and it is never released under the lane lock (a lane's own block is: it holds
 * nothing but references).
 *
 * Receiver pays: the frames and the rings come from the link's own source, and a ring's
 * depth is its vertex's declaration. No library-internal buffer, no timer.
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <type_traits>
#include <utility>

#include "libtracer/core/config.hpp"
#include "libtracer/core/function_ref.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/park.hpp"
#include "libtracer/core/value.hpp"

namespace tr::detail {

/**
 * @brief Test seam: called with true by every @ref tr::net::egress_t::open, and with false by
 *        each @ref tr::net::egress_t::close that closes an open peer, so a test can count
 *        that every open of a peer is paired with one close (#2824).
 *
 * Install it before the link under test is built, and clear it before the test returns.
 * Consulted only when the build binds `%tr::graph::default_config_t::kFaultInjection` (#1719);
 * a default build carries no branch for it and emits no definition of it.
 */
struct egress_open_close_hook_t {
    /** @brief The armed hook, or null when no test has armed it. An open runs it under the
     *         server's `peers_m_` (`open_session`), so it must not take that lock. */
    static inline void (*hook)(bool opened) noexcept = nullptr;
};

/**
 * @brief Test seam: called by @ref tr::net::egress_t::flush once it holds the writer role,
 *        before its drain, so a test can hold a flush inside its claim (#2888).
 *
 * Consulted only when the build binds `%tr::graph::default_config_t::kFaultInjection`, as
 * @ref egress_open_close_hook_t::hook is.
 */
struct egress_flush_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() noexcept = nullptr;
};

/**
 * @brief Test seam: called by a writer-role holder after it asked for writability and before
 *        it lets the role go, so a test can put the waiter's disarm between the two (#3396).
 *
 * Consulted only when the build binds `%tr::graph::default_config_t::kFaultInjection`, as
 * @ref egress_open_close_hook_t::hook is.
 */
struct egress_release_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() noexcept = nullptr;
};

}  // namespace tr::detail

namespace tr::net {

/**
 * @brief The depth of a peer's control lane: frames that come from no vertex (a reply, a
 *        control frame, a forwarded record). Compile-time, and best-effort: a full control
 *        lane sheds its oldest frame, counted.
 *
 * Exactly deep enough for a stalled WebSocket session's own read replies and AWAIT answers
 * (#3197): the replies of the one read that may wait (3 frames), plus one answer per AWAIT the
 * session may park (`config_t::kMaxAwaitsPerLink`, 8), which a writer's thread may produce at
 * any time. A TCP server session's read leaves at most 2 (#3210). Each server checks its sum at
 * compile time. Forwarded records, replies to requests from
 * other links and link-wide sends share the lane with no such bound. The ring is drawn only
 * while a frame waits, from the link's own source, so a peer that keeps up pays nothing for
 * its depth.
 */
inline constexpr std::uint16_t kEgressControlDepth = 11;

/**
 * @brief The producer's "more follows" hint (#3225): while one is alive on a thread, each
 *        write a stream link makes on that thread asks the socket layer to hold its bytes for
 *        the write that follows.
 *
 * Every stream socket of the TCP and WebSocket links has Nagle's algorithm off, so a write
 * leaves as soon as it is made and never waits on the peer's ACK of the one before it. A burst
 * of frames would then go out one segment per frame. A producer that knows more frames follow
 * says so for every write but the last, and on Linux the frames go out in full segments:
 *
 * @code
 * for (std::size_t i = 0; i < n; ++i) {
 *     const tr::net::more_follows_t more(i + 1 < n);  // the last write is not held
 *     (void)g.write(v, values[i]);
 * }
 * @endcode
 *
 * It covers every stream write the thread makes while the guard lives: the application's own
 * frames, through a link's direct write or as the writer that drains frames other senders left
 * waiting, and any frame the library originates on that thread, such as a reply or a
 * control-lane frame to a peer outside the burst. So keep the guard's scope tight around the
 * burst's own writes. It is `MSG_MORE` on each of them. The
 * first write the thread makes to the socket with no hint alive sends what the socket holds.
 * Held bytes wait in the socket's own send queue, not in a library buffer, and nothing here
 * reads a clock.
 *
 * **A burst ends with an unhinted write to the same sockets.** Bytes a hinted write left held
 * go out with the next write to that socket made outside the hint, so the last frame of a
 * burst is written with no hint alive, to every subscriber the burst reached:
 *
 * @code
 * {
 *     const tr::net::more_follows_t more;  // frames 0 .. n-2: held
 *     for (std::size_t i = 0; i + 1 < n; ++i) (void)g.write(v, values[i]);
 * }
 * (void)g.write(v, values[n - 1]);  // unhinted, to the same subscribers: sends them all
 * @endcode
 *
 * A burst whose last write does not reach a socket the burst wrote to leaves that socket's
 * held bytes to the socket layer:
 *
 * - **Linux** holds them until the next write without `MSG_MORE`, or until an ACK of data
 *   already in flight; with nothing in flight, until the kernel's probe timer, armed at the
 *   retransmission timeout (at least `TCP_RTO_MIN`, 200 ms), sends them. A lone held write
 *   on loopback arrives after about 207 ms.
 * - **lwIP** (ESP-IDF v6.0) holds nothing, as an ESP32-C6 shows: a lone hinted frame leaves
 *   at once. `lwip_sendmsg` maps `MSG_MORE` to `NETCONN_MORE`, which
 *   `lwip_netconn_do_writemore` passes to `tcp_write` as `TCP_WRITE_FLAG_MORE`; that flag
 *   only sizes the segment's buffer for appends and leaves the PSH bit off, and `tcp_output`
 *   runs after every write, so under `TCP_NODELAY` the bytes leave at once. Writes merge into
 *   one segment only while it waits to be sent (the peer's window, or a refused transmit).
 *   PSH tells nothing there either: `lwip_netconn_do_writemore` sets `TCP_WRITE_FLAG_MORE`
 *   for every entry of a gathered write but the last and never clears it, so the last
 *   entry's `tcp_write` leaves PSH off too. Every write of more than one entry, a WebSocket
 *   data frame (its header, then its payload) among them, goes out with PSH clear, hinted or
 *   not; a one-entry write carries PSH unless it is hinted.
 *
 * UDP and the HTTP responder do not read it. Scopes nest: each restores the hint it found.
 *
 * @note Thread-local: a hint on one thread never holds another thread's writes.
 */
class more_follows_t {
   public:
    /** @brief Hold this thread's stream writes for the one that follows while @p more. */
    explicit more_follows_t(bool more = true) noexcept : was_(held_) { held_ = more; }
    /** @brief Restore the hint this scope found. */
    ~more_follows_t() { held_ = was_; }
    more_follows_t(const more_follows_t&) = delete;
    more_follows_t& operator=(const more_follows_t&) = delete;

    /** @brief Whether this thread's stream writes are held for the one that follows. */
    [[nodiscard]] static bool held() noexcept { return held_; }

   private:
    static inline thread_local bool held_ = false; /**< @brief This thread's hint. */
    bool was_;                                     /**< @brief The hint this scope found. */
};

/**
 * @brief What completes a frame at its first write (`config_t::kWsSeal`): a cipher whose nonces
 *        and keys must follow the order on the wire, which the lanes choose.
 */
class egress_finisher_t {
   public:
    /** @brief Complete @p frame in place for @p at , inside the peer's writer role; false drops
     *         it. It must not wait for a writer role. */
    [[nodiscard]] virtual bool finish(void* at, std::span<std::byte> frame) = 0;

   protected:
    /** @brief Destroyed only as what it is part of. */
    ~egress_finisher_t() = default;
};

namespace detail {
/** @brief What a frame still owes its first write, when the build has a finisher. */
template <bool On>
struct egress_owed_t {
    egress_finisher_t* by = nullptr; /**< @brief Who completes the frame; null: nobody. */
    void* at = nullptr;              /**< @brief What @ref by is told. */
    /** @brief Owe the frame's completion to @p b , told @p a . */
    void owe(egress_finisher_t& b, void* a) noexcept {
        by = &b;
        at = a;
    }
    /** @brief Have @p frame completed, once. */
    [[nodiscard]] bool pay(std::span<std::byte> frame) {
        // A frame that owes nothing may be shared by several writers: it is only read.
        return by == nullptr || std::exchange(by, nullptr)->finish(at, frame);
    }
};
/** @brief A build without a finisher: nothing is owed. */
template <>
struct egress_owed_t<false> {
    /** @brief Named only by a send that such a build never makes. */
    static void owe(egress_finisher_t&, void*) noexcept {}
    /** @brief Always true. */
    [[nodiscard]] static constexpr bool pay(std::span<std::byte>) noexcept { return true; }
};
}  // namespace detail

/**
 * @brief One outbound frame, built once and shared by every peer it reaches.
 *
 * One block from the link's egress source: this header, then the copied head bytes. A frame
 * that ends with a published value keeps it by reference and its bytes follow the head on
 * the wire. The last @ref release returns the block to the source it came from, on whatever
 * thread drops it.
 */
class egress_frame_t {
   public:
    egress_frame_t(const egress_frame_t&) = delete;
    egress_frame_t& operator=(const egress_frame_t&) = delete;

    /**
     * @brief Writes @p in into @p out as it goes on the wire: how a staged frame's value is
     *        transformed (a WebSocket client's mask).
     * @param out  `in.size()` bytes of the frame's own block.
     * @param in   Bytes of the kept value, which others may share: only read.
     * @param head The frame's copied part.
     * @param at   Where the first byte of @p in lies in the frame.
     */
    using stage_t = void (*)(std::byte* out, std::span<const std::byte> in,
                             std::span<const std::byte> head, std::size_t at) noexcept;

    /**
     * @brief Draw a frame of @p head_bytes copied bytes and let @p fill write them.
     *
     * @param src        The link's egress source.
     * @param head_bytes Room for the copied part of the frame.
     * @param fill       Writes the copied part into the span it is given and returns the
     *                   byte count it wrote; `0` refuses (nothing could be encoded).
     * @param value      A payload to keep by reference after the copied part, or null.
     * @param stage      With @p value : the value does not go out as it is but through this,
     *                   a piece at a time, in the room @p fill left of @p head_bytes (#3505).
     *                   The published block, which its vertex and the other subscribers share,
     *                   is only read, and each of its bytes is staged once however many write
     *                   turns it takes. The room is the peer's writer's, so such a frame is for
     *                   one peer, never shared by a fan-out. Null: the value goes out as it is.
     *                   Only a build with a link I/O pool stages (`%mem::kLinkIoBytes`). The
     *                   block, header included, is then a multiple of 8 bytes, and @p fill leaves
     *                   the room at least a window's record and one byte.
     * @return The frame with one reference (the caller's), or null when @p src refused the
     *         block, @p fill refused, or @p value could not be kept.
     */
    [[nodiscard]] static egress_frame_t* make(
        mem::block_source_t& src, std::size_t head_bytes,
        function_ref_t<std::size_t(std::span<std::byte>)> fill,
        const graph::value_t* value = nullptr, stage_t stage = nullptr) noexcept {
        const std::size_t bytes = sizeof(egress_frame_t) + head_bytes;
        void* const mem = src.try_alloc(bytes, alignof(egress_frame_t));
        if (mem == nullptr) return nullptr;
        auto* const f = new (mem) egress_frame_t(src, bytes);
        f->head_len_ = fill(std::span<std::byte>(f->head_data(), head_bytes));
        if (value != nullptr) f->value_ = graph::value_ref_t::keep(*value);
        if ((f->head_len_ == 0 && value == nullptr) || (value != nullptr && !f->value_)) {
            release(f);
            return nullptr;
        }
        if (kStages && stage != nullptr) {
            new (f->window()) window_t{stage};
            f->staged_ = 1;
        }
        return f;
    }

    /** @brief Draw a frame whose copied part is @p spans, in order, then @p value if any. */
    [[nodiscard]] static egress_frame_t* make(mem::block_source_t& src,
                                              std::span<const std::span<const std::byte>> spans,
                                              const graph::value_t* value = nullptr) noexcept {
        std::size_t total = 0;
        for (const std::span<const std::byte>& s : spans) total += s.size();
        return make(
            src, total,
            [&](std::span<std::byte> out) {
                std::size_t at = 0;
                for (const std::span<const std::byte>& s : spans) {
                    if (!s.empty()) std::memcpy(out.data() + at, s.data(), s.size());
                    at += s.size();
                }
                return at;
            },
            value);
    }

    /** @brief Leave the copied part to be completed by @p by at the first write. The frame is
     *         one peer's alone. */
    void owe(egress_finisher_t& by, void* at) noexcept { owed_.owe(by, at); }

    /** @brief Complete the frame, once; inside the writer role, before a byte of it is written.
     *  @return False when it cannot be, and is dropped. */
    [[nodiscard]] bool finish() noexcept { return owed_.pay({head_data(), head_len_}); }

    /** @brief One more reference (a peer's ring entry). */
    void retain() noexcept { refs_.fetch_add(1, std::memory_order_relaxed); }

    /** @brief Drop one reference; the last one returns the block. Null is a no-op. */
    static void release(egress_frame_t* f) noexcept {
        if (f == nullptr || f->refs_.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        mem::block_source_t* const src = f->src_;
        const std::size_t bytes = f->block_bytes_;
        f->~egress_frame_t();
        src->release(f, bytes, alignof(egress_frame_t));
    }

    /** @brief The copied part: the link's framing and the caller's head spans. */
    [[nodiscard]] std::span<const std::byte> head() const noexcept {
        return {head_data(), head_len_};
    }
    /** @brief The payload kept by reference, or null. */
    [[nodiscard]] const graph::value_t* value() const noexcept { return value_.get(); }
    /** @brief The frame's whole length on the wire. */
    [[nodiscard]] std::size_t size() const noexcept {
        return head_len_ + (value_ ? value_->total_length() : 0);
    }
    /** @brief The most spans the frame is written from: the head, then one per value link. */
    [[nodiscard]] std::size_t span_count() const noexcept {
        return 1 + (value_ ? value_->link_count() : 0);
    }
    /** @brief Whether the value goes out through a stage, a window at a time: never on a build
     *         without a link I/O pool, whose egress draws have no ceiling. */
    [[nodiscard]] bool staged() const noexcept { return kStages && staged_ != 0; }

    /**
     * @brief Write the frame's spans that lie past its first @p off bytes into @p out.
     *
     * @p out must hold @p max entries, or @ref span_count of them. Empty spans are skipped.
     * With fewer entries than spans, or a value longer than its stage's window, the entries
     * hold the frame's next bytes and not all of them: the caller writes them and asks again. A
     * staged value's bytes are the frame's own and stand until the next call, which only the
     * peer's writer makes.
     * @tparam Entry `std::span<const std::byte>`, or a `{pointer, length}` aggregate such as
     *               `iovec`, filled straight from each span so a writer needs no second table.
     * @return The number of spans written.
     */
    template <class Entry>
    std::size_t spans_from(std::size_t off, Entry* out, std::size_t max = SIZE_MAX) const noexcept {
        std::size_t n = 0;
        const auto put = [&](std::span<const std::byte> s) {
            // An empty span takes no entry, as socket_send takes them (#3235).
            if (off >= s.size()) {
                off -= s.size();
                return;
            }
            const std::span<const std::byte> rest = s.subspan(off);
            if constexpr (std::is_same_v<Entry, std::span<const std::byte>>)
                out[n++] = rest;
            else
                out[n++] = Entry{const_cast<std::byte*>(rest.data()), rest.size()};
            off = 0;
        };
        put(head());
        if (staged())
            put(stage_from(std::exchange(off, 0)));
        else if (value_)
            for (const view::view_t& l : value_->links()) {
                if (n == max) break;
                put(l.bytes());
            }
        return n;
    }

   private:
    egress_frame_t(mem::block_source_t& src, std::size_t bytes) noexcept
        : src_(&src), block_bytes_(bytes) {}
    ~egress_frame_t() = default;

    /** @brief Whether this build stages values: its egress draws have a ceiling. */
    static constexpr bool kStages = mem::kLinkIoBytes != 0;

    /** @brief A staged frame's window: which of the value's bytes its room holds, so a write the
     *         socket cut short resumes from bytes already staged. */
    struct window_t {
        stage_t stage;        /**< @brief How the value goes out. */
        std::size_t from = 0; /**< @brief The value's byte the room starts with. */
        std::size_t len = 0;  /**< @brief The staged bytes in the room. */
    };
    /** @brief Where a staged frame keeps its window: the last bytes of its block. */
    [[nodiscard]] window_t* window() const noexcept {
        auto* const block = reinterpret_cast<std::byte*>(const_cast<egress_frame_t*>(this));
        return reinterpret_cast<window_t*>(block + block_bytes_) - 1;
    }

    /** @brief The value's bytes from its byte @p off : the rest of the window, or, past it, the
     *         next window put through the stage into the room. */
    [[nodiscard]] std::span<const std::byte> stage_from(std::size_t off) const noexcept {
        window_t& w = *window();
        // The room is no part of what the frame says: it is its one writer's scratch.
        std::byte* const out = const_cast<egress_frame_t*>(this)->head_data() + head_len_;
        if (off - w.from >= w.len) {
            const std::size_t room =
                static_cast<std::size_t>(reinterpret_cast<std::byte*>(&w) - out);
            w = {w.stage, off, 0};
            std::size_t at = 0;  // where the link starts in the value
            for (const view::view_t& l : value_->links()) {
                if (w.len == room) break;
                const std::span<const std::byte> all = l.bytes();
                const std::size_t skip = std::min(off + w.len - at, all.size());
                const std::span<const std::byte> in =
                    all.subspan(skip, std::min(all.size() - skip, room - w.len));
                w.stage(out + w.len, in, head(), head_len_ + at + skip);
                w.len += in.size();
                at += all.size();
            }
        }
        return std::span<const std::byte>(out, w.len).subspan(off - w.from);
    }

    [[nodiscard]] std::byte* head_data() noexcept { return reinterpret_cast<std::byte*>(this + 1); }
    [[nodiscard]] const std::byte* head_data() const noexcept {
        return reinterpret_cast<const std::byte*>(this + 1);
    }

    std::atomic<std::uint32_t> refs_{1}; /**< @brief Peers and senders holding the frame. */
    std::uint32_t head_len_ = 0;         /**< @brief Copied bytes after this header. */
    mem::block_source_t* src_;           /**< @brief Where the block goes back to. */
    std::size_t block_bytes_ : std::numeric_limits<std::size_t>::digits -
                               1; /**< @brief The block's size, for the sized release. */
    std::size_t staged_ : 1 = 0;  /**< @brief The value goes out through its window record. */
    graph::value_ref_t value_;    /**< @brief The kept payload, or empty. */
    /** @brief What the first write completes; nothing in a build without a finisher. */
    [[no_unique_address]] detail::egress_owed_t<kWsSeal> owed_{};
};

/** @brief How one write turn on one frame ended — the link's write callback answers this. */
struct egress_step_t {
    std::size_t moved = 0; /**< @brief Bytes this turn put on the wire. */
    bool held = false;     /**< @brief The socket stopped taking bytes before the frame's end:
                                       the rest waits for the peer's next turn. */
    bool failed = false;   /**< @brief The socket is dead or refused the call: the frame is
                                       abandoned, and so is any byte of it still unwritten. */
    bool gone = false;     /**< @brief Failed because the socket is dead: nothing more is
                                       written, and what still waits is left for the close. */
};

/**
 * @brief What one @ref egress_t::send or @ref egress_t::flush cost, for the link's counters.
 */
struct egress_result_t {
    std::uint32_t shed = 0;      /**< @brief Frames this call lost toward the peer: refused
                                             (closed peer, reliable ring full, no block),
                                             displaced from a full ring, or abandoned by a
                                             failed write. The link's `dropped_tx`. */
    std::uint32_t displaced = 0; /**< @brief Of @ref shed, waiting frames a newer one pushed
                                             out (the SAMPLE overwrite, the best-effort
                                             drop-oldest). */
    std::uint32_t abandoned = 0; /**< @brief Of @ref shed, waiting frames a failed write
                                             abandoned while this call drained. So the call's
                                             own frame was taken when @ref shed is just these
                                             and @ref displaced. */
    std::uint32_t stalled = 0;   /**< @brief Offers that found the peer's STREAM lane full
                                             and whose turn moved nothing: counted only, never
                                             a verdict (#2899). A SAMPLE lane never stalls. */
    bool condemn = false;        /**< @brief A failed write cut a frame mid-way: the link
                                             closes the peer. */
    bool room = false;           /**< @brief From @ref egress_t::flush only: a SAMPLE was shed for
                                             want of a block and the socket has taken all there
                                             was. The link reports it
                                             (`transport_t::room_fn_t`). */
};

/** @brief What a session's egress lost as it closed (@ref egress_t::close). */
struct egress_closed_t {
    std::uint32_t lost = 0; /**< @brief Frames still held: on the wire or waiting in a lane. */
    bool cut = false;       /**< @brief A failed write cut a frame mid-way before the close. */
    bool gone = false;      /**< @brief A write found the socket dead before the close. */
};

/**
 * @brief A fan-out's one shared frame, built on the first peer that needs it and released
 *        when the send returns.
 *
 * Pass it as the `frame` argument of every @ref egress_t::send in the fan-out: the first
 * peer that has to wait builds the frame through @p build, every later one shares it, and a
 * fan-out in which every peer was idle builds nothing at all.
 *
 * @tparam Build Callable `egress_frame_t*()`, held by value (a lambda's captures stay on the
 *               caller's stack; nothing here allocates).
 */
template <class Build>
class egress_once_t {
   public:
    /** @brief A frame @p build makes on first use (null refuses, once and for all). */
    explicit egress_once_t(Build build) noexcept : build_(std::move(build)) {}
    ~egress_once_t() { egress_frame_t::release(f_); }
    egress_once_t(const egress_once_t&) = delete;
    egress_once_t& operator=(const egress_once_t&) = delete;

    /** @brief The frame, built now if this is the first call. */
    [[nodiscard]] egress_frame_t* operator()() noexcept {
        if (!tried_) {
            tried_ = true;
            f_ = build_();
        }
        return f_;
    }

   private:
    Build build_;                 /**< @brief Builds the frame. */
    egress_frame_t* f_ = nullptr; /**< @brief The built frame, or null. */
    bool tried_ = false;          /**< @brief `build_` already ran. */
};

class egress_t;

/**
 * @brief One peer's egress state: the frame on the wire, the lanes waiting behind it, the
 *        writer role and the peer's own lane lock.
 *
 * At most 24 B on a 64-bit host (pinned below; 16 B on a 32-bit MCU), and nothing else at
 * rest: a lane — one ring per (peer, vertex), plus the control lane (ADR-0087 §2) — is drawn
 * from the link's source when that vertex's first frame has to wait, and returned when its
 * last waiting frame leaves. A peer that keeps up never holds one. The lanes are guarded by
 * a bit of the peer's own role byte (#2310), so no two peers' sends share a lock.
 */
class egress_peer_t {
   public:
    egress_peer_t() = default;
    egress_peer_t(const egress_peer_t&) = delete;
    egress_peer_t& operator=(const egress_peer_t&) = delete;

    /** @brief Something waits for the socket to take bytes: a waiter should report this
     *         peer's writability and call @ref egress_t::flush when it comes. */
    [[nodiscard]] bool wants_write() const noexcept {
        return held_.load(std::memory_order_acquire);
    }
    /** @brief A frame waits or is being written: a sender holds the writer role, a lane holds
     *         a frame, or one is held for the socket (#3154). A reader that answers what it
     *         reads waits for this to clear, so no reply of its own is shed. Never true once a
     *         write found the socket dead: the reader then reads the end. Any thread, seq_cst
     *         (a reader that pauses on it pairs with a writer that lets it go). */
    [[nodiscard]] bool busy() const noexcept {
        const std::uint8_t r = role_.load(std::memory_order_seq_cst);
        return (r & kGone) == 0 &&
               ((r & kWriter) != 0 || tail_.load(std::memory_order_seq_cst) != nullptr ||
                held_.load(std::memory_order_seq_cst));
    }
    /** @brief The peer is closed: never opened (@ref egress_t::open), or closed since
     *         (@ref egress_t::close). */
    [[nodiscard]] bool closed() const noexcept {
        return (role_.load(std::memory_order_acquire) & kClosed) != 0;
    }

   private:
    friend class egress_t;

    static constexpr std::uint8_t kWriter = 1;   /**< @brief A sender holds the writer role. */
    static constexpr std::uint8_t kClosed = 2;   /**< @brief Closed: nobody may claim the role. */
    static constexpr std::uint8_t kLanes = 4;    /**< @brief A lane step holds this peer's lanes. */
    static constexpr std::uint8_t kLaneWait = 8; /**< @brief A sender sleeps for `kLanes`. */
    /** @brief A failed write cut a frame of this session mid-way; cleared by the next open. */
    static constexpr std::uint8_t kCut = 16;
    /** @brief A write found this session's socket dead: nothing more is drained, and what
     *         still waits is the close's to count. Cleared by the next open. */
    static constexpr std::uint8_t kGone = 32;
    /** @brief The waiter found the writer role held after its flush and left the request for
     *         writability to the holder (@ref egress_t::waiter_arms , #3396): the holder's
     *         release finds it, clears it and asks again. */
    static constexpr std::uint8_t kWriteWanted = 64;
    /** @brief A SAMPLE toward this peer was shed because its link's source refused the block to
     *         wait in, and its edge is marked (`delivery_lane_t::owe`, #2252): the waiter is
     *         asked for the peer's next writable turn, whose @ref egress_t::flush clears this
     *         and reports it (@ref egress_result_t::room). Cleared by the next open. */
    static constexpr std::uint8_t kOwed = 128;
    /** @brief What a holder clears as it lets the role go: the role, and the waiter's mark. */
    static constexpr auto kLetGo = static_cast<std::uint8_t>(~(kWriter | kWriteWanted));

    /**
     * @brief One vertex's ring toward this peer: FIFO inside, one block from the link's
     *        source, the ring's `depth` entries right after this header.
     */
    struct lane_t {
        const void* key;     /**< @brief The delivery lane's key (null: the control lane). */
        lane_t* next;        /**< @brief The next lane in the round (circular). */
        std::uint16_t depth; /**< @brief Ring entries (≥ 1). */
        std::uint16_t head;  /**< @brief Oldest waiting entry. */
        std::uint16_t count; /**< @brief Waiting entries (≥ 1 while the lane exists). */
        bool reliable;       /**< @brief The STREAM arm a full ring takes. */
        /** @brief The ring, right after the header in the same block. */
        [[nodiscard]] egress_frame_t** ring() noexcept {
            return reinterpret_cast<egress_frame_t**>(this + 1);
        }
    };

    /** @brief The lane served last; `tail_->next` is served next. Its lanes are the lane
     *         lock's (`kLanes`); the pointer is atomic so a sender and the writer can see that
     *         nothing waits without taking that lock (#2145). Null: nothing waits. */
    std::atomic<lane_t*> tail_{nullptr};
    egress_frame_t* wire_ = nullptr; /**< @brief The frame being written (writer only). */
    std::uint32_t off_ = 0;          /**< @brief Bytes of `wire_` on the wire (writer only). */
    std::atomic<std::uint8_t> role_{kClosed}; /**< @brief `kWriter` | `kClosed` | `kLanes` |
                                                           `kLaneWait` | `kCut` | `kGone` |
                                                           `kWriteWanted` | `kOwed`. */
    std::atomic<bool> held_{false};           /**< @brief @ref wants_write. */
};

static_assert(sizeof(void*) != 8 || sizeof(egress_peer_t) <= 24,
              "the egress slot is at most 24 B per peer (#2144)");

/**
 * @brief The link-level half of the egress module: the source its lanes are drawn from.
 *
 * One per link, and it holds no lock: each peer's lanes are guarded by that peer's own lane
 * lock (#2310), a bit of its role byte. The lock is held only for a lane step — an index step,
 * and the lane block drawn or returned with it — never across a write, a frame build or a
 * frame release, and never by a send that finds the peer idle (#2145): it guards the lanes,
 * not the writer election and not the write. A sender that finds it held sleeps on the role
 * byte (`%tr::park_wait`: no clock, and no libstdc++ waiter table on an MCU, #2507) until the
 * holder lets it go, so a holder preempted inside its step gets the CPU back from a
 * higher-priority sender (the #1618 hang a spinner would bring back).
 *
 * @note Thread-safe: any number of senders, plus the link's own receive or wait context.
 */
class egress_t {
   public:
    /** @brief An egress whose lanes are drawn from @p src. */
    explicit egress_t(mem::block_source_t& src) noexcept : src_(&src) {}

    /** @brief That source: the link's one egress store, which its frames come from too. */
    [[nodiscard]] mem::block_source_t& source() const noexcept { return *src_; }

    egress_t(const egress_t&) = delete;
    egress_t& operator=(const egress_t&) = delete;

    /** @brief The @p arm of a caller with no waiter to arm, and of the waiter's own turns: an
     *         empty call the compiler drops, so such a caller pays nothing for the seam. */
    struct no_arm_t {
        /** @brief Arm nothing. */
        constexpr void operator()() const noexcept {}
    };

    /** @brief The @p current of a send to whoever holds the peer: every tenancy is current. */
    struct any_tenant_t {
        /** @brief Always current. */
        constexpr bool operator()() const noexcept { return true; }
    };

    /**
     * @brief Put one record on the wire toward @p p, or queue it on its vertex's lane behind
     *        the write in flight.
     *
     * @param p      The destination peer.
     * @param lane   The vertex the record comes from and the ring it waits in: depth 1 is a
     *               SAMPLE (a newer frame overwrites the one waiting), depth N a STREAM whose
     *               full ring takes the vertex's arm. Null key: the control lane
     *               (@ref kEgressControlDepth, best-effort). Lanes are served round-robin, FIFO
     *               inside each.
     * @param frame  Builds the shared frame when it is needed — called at most once per call,
     *               and only when the record has to wait. Return a frame with one reference
     *               the caller keeps (this call adds its own), or null to refuse. A fan-out
     *               passes the same lazily-built frame for every peer.
     * @param direct Writes the caller's record from its own memory, from byte 0, when the
     *               peer was idle: `egress_step_t(function_ref_t<egress_frame_t*()>)`, by value,
     *               handed @p frame , which a write by reference builds instead (#3353).
     * @param write  Writes a waiting frame from an offset: `egress_step_t(const
     *               egress_frame_t&, std::size_t off)`.
     * @param condemn Shuts the peer's socket down. Called while this call still holds the
     *               writer role, so the socket it names cannot have been closed and reused —
     *               only when a failed write cut a frame mid-way
     *               (@ref egress_result_t::condemn), and perhaps more than once in one call, so
     *               it is idempotent (`shutdown(2)` is).
     * @param arm    Arms write interest for a frame the socket cut short. Called while this
     *               call still holds the writer role, and only once
     *               @ref egress_peer_t::wants_write reports the frame (#2775): a waiter that
     *               disarms and then looks again either sees the frame or is re-armed here.
     * @param current Whether the peer is still the session the record is for (#2911). Asked
     *               where the peer cannot be closed and reopened under the answer: holding the
     *               writer role, or under the lane lock with the peer open. A record for a
     *               session that has gone, whose slot another session took, is shed. The
     *               default takes whoever holds the peer.
     */
    template <class Direct, class Write, class Arm = no_arm_t, class Current = any_tenant_t>
    egress_result_t send(egress_peer_t& p, const graph::delivery_lane_t& lane,
                         function_ref_t<egress_frame_t*()> frame, Direct&& direct, Write&& write,
                         function_ref_t<void()> condemn, Arm&& arm = Arm{},
                         Current&& current = Current{}) {
        egress_result_t r;
        // The role first, by try-lock and no mutex (#2145): only its holder may read wire_.
        // A closed peer refuses the claim, so it is told apart before anything is built.
        const bool own = claim(p);
        if (!own && p.closed()) {
            ++r.shed;  // the peer has gone: nobody to write to
            return r;
        }
        // Nothing waits: no lane (the seq_cst read pairs with a pusher's, see drain_owned) and
        // no frame on the wire. A send to a peer that keeps up takes no mutex at all.
        if (own && p.tail_.load(std::memory_order_seq_cst) == nullptr && p.wire_ == nullptr) {
            // The role is held, so the peer cannot close and reopen for another session.
            // The direct write is handed the send's frame builder (#3353), so a write by
            // reference builds the frame without capturing it.
            const egress_step_t s =
                current() ? std::forward<Direct>(direct)(frame) : egress_step_t{0, false, true};
            bool held = false;
            if (s.failed) {
                ++r.shed;
                // A frame cut off, or a dead socket: either way it is shut, so its read ends.
                r.condemn = cut(p, s.moved != 0) | gone(p, s.gone);
            } else if (s.held) {
                // Cut short: the rest waits on the wire, so the stream never desyncs.
                if (egress_frame_t* const f = frame()) {
                    f->retain();
                    p.wire_ = f;
                    p.off_ = static_cast<std::uint32_t>(s.moved);
                    held = true;
                } else {
                    ++r.shed;
                    r.condemn = cut(p, s.moved != 0);  // half a record went out, the rest cannot
                    owe(p, lane);
                }
            }
            drain_owned(p, std::forward<Write>(write), condemn, std::forward<Arm>(arm), r, held, 0,
                        true);
            return r;
        }
        egress_frame_t* const f = frame();
        egress_frame_t* out = f;
        std::uint16_t lost = 0;  // the depth of the full lane this offer cost a frame of
        if (f == nullptr) {
            ++r.shed;
            owe(p, lane);
        } else {
            f->retain();
            const lanes_guard_t lock(p);
            // Open under the lane lock: a close waits for it, so no reopen moves the tenancy.
            if ((lock.role & egress_peer_t::kClosed) != 0 || !current())
                ++r.shed;
            else
                out = admit(p, lane, f, r, lost);
        }
        egress_frame_t::release(out);  // outside the lane lock: it may free a block
        // The store-buffering pair: the push above, then the claim. A holder that let the
        // role go after our push re-reads the round and finds it; a holder that has not let
        // go yet drains it. Either way it leaves. The claimed turn
        // resumes a held frame first: this offer is the event a stall counts.
        if (own || claim(p))
            drain_owned(p, std::forward<Write>(write), condemn, std::forward<Arm>(arm), r, false,
                        lost);
        return r;
    }

    /**
     * @brief The socket of @p p reported writability: resume its held frame and drain its
     *        lanes, unless a sender already holds the role (it drains them itself). With
     *        nothing waiting it takes no role (#2888). Parameters as @ref send.
     */
    template <class Write>
    egress_result_t flush(egress_peer_t& p, Write&& write, function_ref_t<void()> condemn) {
        egress_result_t r;
        // Nothing waits, no lane and no held frame: leave without the role (#2888). Held over
        // nothing, it would send a send that lands meanwhile down the waiting path, where a
        // frame its builder cannot keep is shed. A lane pushed after this read is drained by
        // its pusher's own claim, and a sender that holds a frame after it arms the waiter.
        if (p.tail_.load(std::memory_order_seq_cst) == nullptr && !p.wants_write() && !owes(p))
            return r;
        if (!claim(p)) return r;
        ::tr::detail::fire_fault_hook<::tr::detail::egress_flush_hook_t>();
        drain_owned(p, std::forward<Write>(write), condemn, no_arm_t{}, r);
        // The socket took everything: what was shed meanwhile can go now. Cleared before the
        // report, so a SAMPLE shed again by the resend asks for another turn.
        if (owes(p) && !p.wants_write()) {
            p.role_.fetch_and(static_cast<std::uint8_t>(~egress_peer_t::kOwed),
                              std::memory_order_seq_cst);
            r.room = true;
        }
        return r;
    }

    /** @brief Ask for @p p 's next writable turn to be reported as room (@ref
     *         egress_result_t::room). It leaves the waiter's mark too, so whoever holds the
     *         writer role asks for that turn as it leaves; the waiter's own thread arms by
     *         @ref waiter_arms instead. */
    static void owe(egress_peer_t& p) noexcept {
        p.role_.fetch_or(egress_peer_t::kOwed | egress_peer_t::kWriteWanted,
                         std::memory_order_seq_cst);
    }

    /**
     * @brief Run @p fn inside @p p 's writer role, then let the role go. Nothing is written
     *        here: before it lets the role go it asks for the socket's writability (@p arm),
     *        so what waits, or what a sender pushes meanwhile and leaves to this holder, is
     *        drained by the waiter's flush, as a full socket's frame is. Not on a peer a write
     *        found dead: nothing more goes to it. The claim does not wait: a role somebody
     *        holds, or a closed peer, runs nothing.
     *
     * For work on the peer's socket from any thread once a send let the role go: inside the
     * role the socket is still the peer's own (a teardown waits the role out before it
     * closes the fd).
     * @param fn  Called with whether nothing more can be written: no lane and no frame on the
     *            wire, or a write found the socket dead.
     * @param arm Asks for the socket's writability: again, inside a role claimed again, when
     *            the waiter left its request to this holder meanwhile (@ref waiter_arms).
     * @return Whether @p fn ran.
     */
    template <class Fn, class Arm>
    bool with_role(egress_peer_t& p, Fn&& fn, Arm&& arm) {
        if (!claim(p)) return false;
        const bool gone = (p.role_.load(std::memory_order_relaxed) & egress_peer_t::kGone) != 0;
        std::forward<Fn>(fn)(
            gone || (p.wire_ == nullptr && p.tail_.load(std::memory_order_seq_cst) == nullptr));
        for (;;) {
            if (!gone) arm();
            // The holder's half of the write-interest handoff (see drain_owned): let the role
            // go, and find the waiter's mark in the same read-modify-write.
            const std::uint8_t was =
                p.role_.fetch_and(egress_peer_t::kLetGo, std::memory_order_seq_cst);
            if ((was & egress_peer_t::kClosed) != 0) park_wake(p.role_);  // a teardown waits
            if ((was & egress_peer_t::kWriteWanted) == 0 || !claim(p)) return true;
        }
    }

    /**
     * @brief The waiter's half of the write-interest handoff (#3396): whether the waiter arms
     *        @p p 's write interest itself once its flush is done. It does while a frame waits,
     *        held for the socket or in a lane, and no other thread holds the writer role.
     *
     * While another thread holds the role it returns false and leaves the request to that
     * holder. A level-triggered wait would otherwise fire on the socket every pass while the
     * holder keeps the role, and the flush could take nothing: on one core with priorities, a
     * waiter above the holder would never let it run again.
     *
     * The ordering, which the waiter's caller keeps by disarming FIRST and asking after: the
     * read-modify-write that finds the role held also marks it (`kWriteWanted`, seq_cst), and
     * the holder lets the role go with a read-modify-write of the same byte that returns the
     * mark (drain_owned, @ref with_role). Both act on one byte, so its modification order
     * decides it: either this call finds the role free, and the waiter arms for what the holder
     * left (its frame is stored before its release, which this load reads), or the release
     * finds the mark, after the waiter's disarm, and the holder claims the role again and asks
     * for writability inside it. A release that races the waiter's decision never leaves
     * frames waiting with nobody armed. The release path costs no load of its own: the mark is
     * cleared by the instruction that let the role go, and read from its result.
     * @note Driving thread only, outside the role.
     * @note If the release path is touched again, fold this mark's re-claim into its existing
     *       lane re-check (drain_owned) rather than adding a branch beside it.
     */
    [[nodiscard]] static bool waiter_arms(egress_peer_t& p) noexcept {
        std::uint8_t r = p.role_.load(std::memory_order_seq_cst);
        while ((r & egress_peer_t::kWriter) != 0)
            if (p.role_.compare_exchange_weak(r, r | egress_peer_t::kWriteWanted,
                                              std::memory_order_seq_cst))
                return false;
        return (r & egress_peer_t::kGone) == 0 &&
               ((r & egress_peer_t::kOwed) != 0 ||
                p.tail_.load(std::memory_order_seq_cst) != nullptr ||
                p.held_.load(std::memory_order_seq_cst));
    }

    /**
     * @brief The application's liveness check closing @p p (#2198): run @p condemn if a frame
     *        still waits on its wire, or if @p rx_stuck, inside the writer role, so the socket
     *        it shuts down is still the peer's own (a teardown waits the role out before it
     *        closes the fd).
     *
     * The claim does not wait. A role somebody holds is a write in progress, so the peer is
     * not frozen and nothing runs. Nothing is written here: a lane frame found with the wire
     * free waits on the wire for the peer's own writability, as a full socket's would.
     * @param rx_stuck The peer owes the rest of a frame of its own and sent no byte of it since
     *                 the last check (#2812): it is condemned with nothing on its wire.
     * @param current  Asked inside the role: false when @p p's connection is no longer the one
     *                 the check looked at, and nothing is condemned.
     * @param arm      Asks for the socket's writability, inside the role, for the frame left
     *                 on the wire, as @ref send 's does.
     * @return True iff @p condemn ran.
     */
    bool condemn_held(egress_peer_t& p, function_ref_t<void()> condemn, bool rx_stuck,
                      function_ref_t<bool()> current, function_ref_t<void()> arm) {
        if (!claim(p)) return false;
        egress_result_t r;
        r.condemn = current() && (rx_stuck || p.wire_ != nullptr);
        drain_owned(
            p, [](const egress_frame_t&, std::size_t) { return egress_step_t{0, true, false}; },
            condemn, arm, r, r.condemn);
        return r.condemn;
    }

    /**
     * @brief Close @p p: refuse every later send, wait out a write in flight, release every
     *        frame and every lane. Teardown's half of the role handoff.
     *
     * The caller makes the in-flight write return first — `shutdown(2)` on the socket — and
     * never calls this from inside a write callback on the same peer. It runs once per open:
     * a close of a closed peer returns at once. The wait is on the
     * writer leaving the role (`%tr::park_wait`, #2507), not on a clock.
     *
     * @return What the session loses with it (#3154): the frames it still held, and whether a
     *         failed write had cut one of them mid-way. Nothing for a peer already closed.
     */
    egress_closed_t close(egress_peer_t& p) noexcept {
        std::uint8_t r = p.role_.fetch_or(egress_peer_t::kClosed, std::memory_order_acq_rel);
        // Once per open: a second close, concurrent or later, finds it closed and leaves.
        if ((r & egress_peer_t::kClosed) != 0) return {};
        while ((r & egress_peer_t::kWriter) != 0) {
            park_wait(p.role_, r, std::memory_order_acquire);
            r = p.role_.load(std::memory_order_acquire);
        }
        egress_closed_t out{.lost = p.wire_ != nullptr ? 1U : 0U,
                            .cut = (r & egress_peer_t::kCut) != 0,
                            .gone = (r & egress_peer_t::kGone) != 0};
        egress_frame_t::release(std::exchange(p.wire_, nullptr));
        p.off_ = 0;
        // The lane lock once, empty: a pusher that read the peer open under it has finished
        // its push by now, and one that takes it later reads the peer closed (the lock and
        // `kClosed` share one byte). pop's lock-free "nothing waits" read alone could miss a
        // push that raced the close (#2145).
        { const lanes_guard_t lock(p); }
        for (egress_frame_t* f = pop(p); f != nullptr; f = pop(p)) {
            egress_frame_t::release(f);
            ++out.lost;
        }
        p.held_.store(false, std::memory_order_release);
        ::tr::detail::fire_fault_hook<::tr::detail::egress_open_close_hook_t>(false);
        return out;
    }

    /**
     * @brief Open @p p for a session: a peer starts closed, and a closed one holds no frame.
     *
     * Called once per session, on a closed peer: each open is paired with one @ref close
     * before the next.
     *
     * @param first A frame to put on the wire ahead of anything a sender offers (a WebSocket
     *              server's 101), or null. The egress takes over the caller's reference. It
     *              is held, so the next turn — a send or @ref flush — writes it first.
     */
    void open(egress_peer_t& p, egress_frame_t* first = nullptr) noexcept {
        ::tr::detail::fire_fault_hook<::tr::detail::egress_open_close_hook_t>(true);
        p.wire_ = first;
        p.off_ = 0;
        p.held_.store(first != nullptr, std::memory_order_relaxed);
        // Clears `kClosed` only: a late sender may still hold the lane lock to read the peer
        // closed, and its unlock must not land on a lock somebody took after this store.
        p.role_.fetch_and(egress_peer_t::kLanes | egress_peer_t::kLaneWait,
                          std::memory_order_release);  // and kCut, from the session before
    }

   private:
    using lane_t = egress_peer_t::lane_t;

    /** @brief @p cut , marked on @p p when true: the caller holds the writer role and a
     *         failed write cut a frame mid-way, which @ref close reports. */
    static bool cut(egress_peer_t& p, bool cut) noexcept {
        if (cut) p.role_.fetch_or(egress_peer_t::kCut, std::memory_order_relaxed);
        return cut;
    }

    /** @brief The store refused @p lane 's record the block to wait in: mark its edge, then the
     *         peer, so a flush that finds the peer's mark finds the edge's. A STREAM or control
     *         record has no mark, and its loss is final. */
    static void owe(egress_peer_t& p, const graph::delivery_lane_t& lane) noexcept {
        if (lane.owe()) owe(p);
    }

    /** @brief Whether a marked edge waits for @p p to have room. */
    [[nodiscard]] static bool owes(const egress_peer_t& p) noexcept {
        return (p.role_.load(std::memory_order_seq_cst) & egress_peer_t::kOwed) != 0;
    }

    /** @brief @p gone , marked on @p p when true: the caller holds the writer role and a write
     *         found the socket dead. Released with the role, seq_cst, for @ref
     *         egress_peer_t::busy . */
    static bool gone(egress_peer_t& p, bool gone) noexcept {
        if (gone) p.role_.fetch_or(egress_peer_t::kGone, std::memory_order_relaxed);
        return gone;
    }

    /** @brief Take the writer role on a peer that is open and not being written, whoever
     *         holds its lane lock. The pusher's half of the store-buffering pair (see
     *         drain_owned): seq_cst. */
    [[nodiscard]] static bool claim(egress_peer_t& p) noexcept {
        std::uint8_t r = p.role_.load(std::memory_order_relaxed);
        while ((r & (egress_peer_t::kWriter | egress_peer_t::kClosed)) == 0)
            if (p.role_.compare_exchange_weak(r, r | egress_peer_t::kWriter,
                                              std::memory_order_seq_cst))
                return true;
        return false;
    }

    /**
     * @brief @p p's lane lock for one lane step (#2310): the `kLanes` bit of its role byte.
     *
     * A sender that finds it held marks `kLaneWait` and sleeps on the byte
     * (`%tr::park_wait`, #2507): it never spins against a holder that may be preempted, so a
     * higher-priority sender on the holder's CPU hands that CPU back (#1618, ruling (a) of
     * #2307). The unlock is the one `fetch_and` it always was, and wakes only when somebody
     * marked that it sleeps. No clock. `role` is the role byte the lock was taken over, so a
     * pusher reads `kClosed` in the same read-modify-write that orders it against
     * @ref close.
     */
    struct lanes_guard_t {
        explicit lanes_guard_t(egress_peer_t& peer) noexcept : p(peer) {
            role = p.role_.load(std::memory_order_relaxed);
            for (;;) {
                if ((role & egress_peer_t::kLanes) == 0) {
                    if (p.role_.compare_exchange_weak(role, role | egress_peer_t::kLanes,
                                                      std::memory_order_seq_cst))
                        return;
                } else if ((role & egress_peer_t::kLaneWait) != 0 ||
                           p.role_.compare_exchange_weak(role, role | egress_peer_t::kLaneWait,
                                                         std::memory_order_relaxed)) {
                    role |= egress_peer_t::kLaneWait;
                    park_wait(p.role_, role, std::memory_order_relaxed);  // until the unlock
                    role = p.role_.load(std::memory_order_relaxed);
                }
            }
        }
        ~lanes_guard_t() {
            constexpr auto kHeld =
                static_cast<std::uint8_t>(egress_peer_t::kLanes | egress_peer_t::kLaneWait);
            const std::uint8_t was =
                p.role_.fetch_and(static_cast<std::uint8_t>(~kHeld), std::memory_order_release);
            if ((was & egress_peer_t::kLaneWait) != 0) park_wake(p.role_);
        }
        lanes_guard_t(const lanes_guard_t&) = delete;
        lanes_guard_t& operator=(const lanes_guard_t&) = delete;
        egress_peer_t& p;  /**< @brief The peer whose lanes are held. */
        std::uint8_t role; /**< @brief The role byte the lock was taken over. */
    };

    /**
     * @brief Put @p f in its lane of @p p under the lane's shape, drawing the lane if it is
     *        the vertex's first waiting frame (the peer's lane lock held).
     * @param lost Set to the lane's depth when the lane was full, so the offer cost one of its
     *             frames; left alone otherwise. A refused draw is the source's verdict, not
     *             the peer's, and sets nothing. Its frame is shed, counted: keeping it for the
     *             next drain would need the storage the source just refused (the peer's slot
     *             has no room to name a vertex, and parking it in another lane could let a
     *             stale SAMPLE overtake a newer one). A SAMPLE's edge is marked instead
     *             (@ref owe): the vertex's value of that moment is sent once the peer has
     *             room, or its next publish, whichever comes first.
     * @return The reference the call must release: a displaced frame, @p f itself when the
     *         reliable arm or the source refused it, or null.
     */
    egress_frame_t* admit(egress_peer_t& p, const graph::delivery_lane_t& lane, egress_frame_t* f,
                          egress_result_t& r, std::uint16_t& lost) noexcept {
        lane_t* const tail = p.tail_.load(std::memory_order_relaxed);
        lane_t* l = tail;
        if (l != nullptr) do
                l = l->next;  // the round, from the lane served next
            while (l->key != lane.key && l != tail);
        if (l == nullptr || l->key != lane.key) {
            l = draw(p, lane);
            if (l == nullptr) {
                ++r.shed;  // no block for the lane: refused, counted
                owe(p, lane);
                return f;
            }
        }
        egress_frame_t* out = nullptr;
        if (l->count == l->depth) {
            lost = l->depth;
            if (l->reliable && l->depth > 1) {
                ++r.shed;  // the reliable arm: the newest is refused, nothing waiting is lost
                return f;
            }
            out = l->ring()[l->head];  // SAMPLE overwrite / best-effort drop-oldest
            l->head = static_cast<std::uint16_t>((l->head + 1) % l->depth);
            --l->count;
            ++r.shed;
            ++r.displaced;
        }
        l->ring()[(l->head + l->count) % l->depth] = f;
        ++l->count;
        return out;
    }

    /** @brief Draw @p lane's ring and join it to the END of @p p's round (lane lock held). */
    lane_t* draw(egress_peer_t& p, const graph::delivery_lane_t& lane) noexcept {
        const bool control = lane.key == nullptr;
        const std::uint16_t depth =
            control ? kEgressControlDepth : std::max<std::uint16_t>(lane.depth, 1);
        void* const mem =
            src_->try_alloc(sizeof(lane_t) + sizeof(egress_frame_t*) * depth, alignof(lane_t));
        if (mem == nullptr) return nullptr;
        auto* const l = new (mem) lane_t{lane.key, nullptr, depth, 0, 0, !control && lane.reliable};
        lane_t* const tail = p.tail_.load(std::memory_order_relaxed);
        l->next = tail != nullptr ? tail->next : l;
        if (tail != nullptr) tail->next = l;
        p.tail_.store(l, std::memory_order_seq_cst);  // served after every lane already waiting
        return l;
    }

    /**
     * @brief Pop the oldest frame of the lane served next, and move the round on; a lane
     *        left empty goes back to the source. Null when nothing waits.
     *
     * Only the writer-role holder pops (or @ref close, once the writer has left and every
     * racing push has finished under the lane lock), so only a pop ever empties the round: a
     * null read without the lock is never stale that way, and when nothing waits the pop
     * takes no lock (#2145). A lane a pusher draws meanwhile is found by the writer's
     * re-check after it lets the role go.
     */
    egress_frame_t* pop(egress_peer_t& p) noexcept {
        if (p.tail_.load(std::memory_order_seq_cst) == nullptr) return nullptr;
        const lanes_guard_t lock(p);
        lane_t* const tail = p.tail_.load(std::memory_order_relaxed);
        lane_t* const l = tail->next;
        egress_frame_t* const f = l->ring()[l->head];
        l->head = static_cast<std::uint16_t>((l->head + 1) % l->depth);
        if (--l->count != 0) {
            p.tail_.store(l, std::memory_order_relaxed);  // round-robin: the next lane goes next
            return f;
        }
        tail->next = l->next;
        if (tail == l) p.tail_.store(nullptr, std::memory_order_seq_cst);  // the only lane
        src_->release(l, sizeof(lane_t) + sizeof(egress_frame_t*) * l->depth, alignof(lane_t));
        return f;
    }

    /**
     * @brief The writer's loop: drain the wire frame and the lanes, let the role go, re-check.
     *
     * Ends with the role released. A frame the socket would not finish stays on the wire
     * (@ref egress_peer_t::wants_write) for the next turn. A step is held or failed, never
     * both. A turn that moved nothing, taken by an offer that found its STREAM lane full
     * (@p lost, its depth), is counted as a stall and condemns nothing (#2899). A SAMPLE lane
     * (@p lost 1) and an offer that cost nothing (0) are not stalls.
     *
     * @p drained skips the first drain pass: the caller took the role over empty lanes and
     * wrote its own record. A frame pushed since is found by the re-check after the role is
     * let go, so the pass would only take the lane lock to find nothing.
     */
    template <class Write, class Arm>
    void drain_owned(egress_peer_t& p, Write&& write, function_ref_t<void()> condemn, Arm&& arm,
                     egress_result_t& r, bool held = false, std::uint16_t lost = 0,
                     bool drained = false) {
        for (;;) {
            std::size_t moved = 0;
            // Nothing is drained into a closed peer, nor into a socket a write found dead.
            constexpr std::uint8_t kStop = egress_peer_t::kClosed | egress_peer_t::kGone;
            while (!held && !std::exchange(drained, false) &&
                   (p.role_.load(std::memory_order_relaxed) & kStop) == 0) {
                if (p.wire_ == nullptr) {
                    p.wire_ = pop(p);
                    p.off_ = 0;
                    if (p.wire_ == nullptr) break;
                }
                const egress_step_t s = write(static_cast<const egress_frame_t&>(*p.wire_),
                                              static_cast<std::size_t>(p.off_));
                p.off_ += static_cast<std::uint32_t>(s.moved);
                moved += s.moved;
                held = s.held;  // the socket is full: the frame waits for it
                if (held) break;
                // A failed write abandons its frame. A refused call leaves the socket fine, so the
                // drain goes on. A dead socket stops it and is shut, cut frame or not, so the
                // session's read ends and its close counts what still waits (#3154).
                r.shed += s.failed;
                r.abandoned += s.failed;
                r.condemn |= cut(p, s.failed & (p.off_ != 0)) | gone(p, s.failed & s.gone);
                egress_frame_t::release(std::exchange(p.wire_, nullptr));
                p.off_ = 0;
            }
            // A stall: an offer that cost a frame of a full STREAM lane, on a turn that moved
            // nothing. Counted, never a verdict (#2899): liveness is the application's check.
            r.stalled += (moved == 0) & (std::exchange(lost, 0) > 1);
            if (r.condemn) condemn();  // still inside the role: the socket is the peer's own
            p.held_.store(held, std::memory_order_release);
            if (held | owes(p)) arm();  // after the flag: see send's @p arm
            // The writer's half of the store-buffering pair: let the role go, then look for a
            // lane. A pusher draws its lane, then claims (both seq_cst, no mutex here): either
            // this read finds the lane, or that claim finds the role free. Either way it leaves.
            // The same read-modify-write is the holder's half of the write-interest handoff
            // (@ref waiter_arms): it clears the waiter's mark with the role and returns it. A
            // mark means the waiter disarmed while this held the role, perhaps after the arm
            // above, and left the request to this holder: a held frame then takes a fresh turn
            // in a role claimed again, which asks again. A claim that fails leaves it to the
            // new holder, whose claim came after the waiter's disarm, and so does its arm.
            ::tr::detail::fire_fault_hook<::tr::detail::egress_release_hook_t>();
            const std::uint8_t was =
                p.role_.fetch_and(egress_peer_t::kLetGo, std::memory_order_seq_cst);
            if ((was & egress_peer_t::kClosed) != 0) {
                park_wake(p.role_);  // a teardown waits for exactly this
                return;
            }
            if ((was & egress_peer_t::kGone) != 0) return;  // nothing more goes to it
            // A sender whose SAMPLE was shed for want of a block leaves the same mark (@ref owe),
            // so a role let go just before it is claimed again, and asks.
            if (((was & egress_peer_t::kWriteWanted) == 0) &
                (held | (p.tail_.load(std::memory_order_seq_cst) == nullptr)))
                return;  // the request stands; or nothing waits
            if (!claim(p)) return;
            held = drained = false;  // a fresh turn: the wire frame is written again, or held
        }
    }

    mem::block_source_t* src_; /**< @brief Where the lanes come from. */
};

}  // namespace tr::net
