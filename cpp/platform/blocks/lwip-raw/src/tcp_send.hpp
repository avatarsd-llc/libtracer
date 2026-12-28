/**
 * @file
 * @brief The lwip-raw block's TCP write over a raw pcb: a large wire frame sent by reference
 *        in pieces as the send window frees, held until the peer acknowledges it, with a
 *        per-session count of pinned frames (#3353).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The send half of the raw-pcb block (#2149): the block's socket write (`socket_send`, and
 * `socket_send_pinned` for a pinned one) calls @ref tr::net::detail::tcp_send_t::write for a
 * TCP descriptor, its pcb's `tcp_sent` callback calls
 * @ref tr::net::detail::tcp_send_t::on_sent and then resumes the session's held frame,
 * its `tcp_err` callback calls @ref tr::net::detail::tcp_send_t::on_err , and its close calls
 * @ref tr::net::detail::tcp_send_t::close or @ref tr::net::detail::tcp_send_t::abort .
 * The session record is the descriptor's own, so its pins are paid by the connection
 * (receiver pays). Everything here runs under lwIP's core: the app's loop with `NO_SYS=1`, or
 * the holder of `LOCK_TCPIP_CORE` with `LWIP_TCPIP_CORE_LOCKING` on ESP-IDF, where lwIP's
 * callbacks also run. No lock of its own, no timer, no clock read.
 *
 * **By reference** (maintainer rulings of 2026-12-25 on #3353). A write that carries a pin
 * (send_pin.hpp) is the whole wire frame, header and payload, built once in the shared egress
 * block, so it is identical for every session: it is queued without `TCP_WRITE_FLAG_COPY`,
 * and lwIP's segments point into the block instead of copying it once per session. No session
 * copies a header, so none draws an oversize pbuf for one. A write without a pin copies
 * everything, as lwIP's socket layer does.
 *
 * **In pieces, by reference.** A write queues what lwIP's send buffer has room for, by
 * reference, and reports the rest held; the block's sent callback resumes it at its offset
 * as the window frees, each piece by reference again. A frame is never refused for its size:
 * the byte bound of a session is lwIP's own send buffer and queue length, and `ERR_MEM` is the
 * backpressure, as for a copied write. The payload exists once, as the shared block.
 *
 * **Pins, counted per session, skip and count.** Each run of a frame's queued bytes holds one
 * reference on the frame until the peer acknowledges the run's last byte or lwIP frees the
 * segments; `tcp_sent` reports acknowledged bytes in stream order, and runs are released in
 * that order. A session holds at most `Pins` frames. A frame that would take it past that is
 * skipped for that session alone, before any of its bytes is queued, and counted as dropped:
 * the write reports the frame written, so the stream keeps its framing, no other session is
 * affected and nothing waits. A frame already started is never skipped: its bytes are either
 * the newest run, or every run of the session is released, since runs leave in stream order.
 *
 * **Teardown.** An application's graceful close shuts the send side (`tcp_shutdown`) and
 * keeps the pins until the peer acknowledges them or lwIP's error callback frees the segments,
 * then closes the pcb: bounded by the pin count and lwIP's own timers, and the bytes held at
 * the close are counted. This shuts the send side first, where the ruling of 2026-12-25 on
 * #3353 names `tcp_close`: a `tcp_close` with pins held would let lwIP free the pcb without
 * any callback (an RST for unread data, or a closure with the receive side closed), leaking
 * them. A failure teardown (link down, departure, a refused or revoked peer) aborts the pcb,
 * which frees its segments at once, and releases every pin. Nothing is released early.
 *
 * **Neither close call is refused.** In lwIP 2.2, `tcp_close` and `tcp_shutdown` never refuse
 * an open record's pcb, so no close path here aborts on a refusal; what fails is what lwIP can
 * fail, its error callback (an RST, or its own retransmission timeout), and the link's own
 * teardown. `tcp_close` (`tcp_close_ext` in esp-lwip) reaches `tcp_close_shutdown_fin`, which
 * answers a FIN it cannot queue (`ERR_MEM`) by setting `TF_CLOSEPEND` and returning `ERR_OK`,
 * and lwIP sends the FIN later from `tcp_tmr`. `tcp_shutdown(pcb, 0, 1)` takes the same path
 * and returns `ERR_CONN` only outside `SYN_RCVD`, `ESTABLISHED` and `CLOSE_WAIT`, or for a
 * listener; an open record's pcb is in one of those three, since an RST frees the pcb through
 * the error callback first, unless the application already shut the send side
 * (`shutdown(SHUT_WR)` on the lwip-raw block, #2149, which calls `tcp_shutdown` itself). Then
 * the pcb is in `FIN_WAIT_1`, `FIN_WAIT_2`, `CLOSING` or `LAST_ACK`, a later close's
 * `tcp_shutdown` answers `ERR_CONN`, which close ignores, and the pins stay until the
 * acknowledgement or the error callback, as for any close with pins held. Checked in
 * `src/core/tcp.c` of lwIP `STABLE-2_2_0_RELEASE` and `STABLE-2_2_1_RELEASE`
 * (`tcp_close_shutdown_fin`, `tcp_shutdown`), and of esp-lwip at two pins, whose `tcp.c` is
 * byte-identical: `c6f2f878`, ESP-IDF v6.0.3's and the one #3258's host build fetches, and
 * `fd432e4e`, the v6.0 tag's (`tcp_close_ext`, `tcp_close_shutdown_fin`, `tcp_shutdown`). The
 * version check below holds the build to that.
 *
 * **What the block's wiring (#2149) must hold.**
 * - Every byte the pcb ever sends goes through @ref tcp_send_t::write , from the record's
 *   construction at accept: the release count follows lwIP's acknowledged bytes, so a byte
 *   written around it (an upgrade response) would release a run before its bytes are
 *   acknowledged.
 * - A link is torn down by aborting its sessions, or destroying their records, which aborts
 *   any still closing, before the egress source its frames return to is destroyed.
 * - @ref tcp_send_t::on_sent never aborts the pcb, so the sent callback that calls it returns
 *   `ERR_OK`; @ref tcp_send_t::abort is never called from inside an lwIP callback, which would
 *   then have to return `ERR_ABRT`.
 *
 * **What it saves.** The payload bytes each session holds until its peer acknowledges them:
 * one block for N sessions instead of N copies in lwIP. It saves no copy per transmitted
 * segment where the driver flattens a pbuf chain, as ESP-IDF's Wi-Fi output does: a
 * by-reference segment is a header pbuf chained to the referenced data, which that driver
 * copies into a transient full-size buffer per transmit, retransmits included, and which can
 * fail there with ERR_MEM under low heap.
 *
 * **lwIP options.** By-reference sending needs `LWIP_NETIF_TX_SINGLE_PBUF=0`: with it set,
 * `tcp_write` adds `TCP_WRITE_FLAG_COPY` to every write, so a build that turns the policy on
 * with it set is refused below.
 */
#pragma once

#include <lwip/init.h>
#include <lwip/opt.h>
#include <lwip/tcp.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "send_pin.hpp"

#if defined(LIBTRACER_SEND_BY_REF_MIN) && LWIP_NETIF_TX_SINGLE_PBUF
#error \
    "LIBTRACER_SEND_BY_REF_MIN needs LWIP_NETIF_TX_SINGLE_PBUF=0: with it set, tcp_write copies every payload, so nothing goes by reference (#3353)"
#endif

static_assert(LWIP_VERSION_MAJOR == 2 && LWIP_VERSION_MINOR == 2,
              "tcp_send.hpp relies on lwIP 2.2's tcp_close and tcp_shutdown never refusing an "
              "open pcb (checked on 2.2.0, 2.2.1 and esp-lwip c6f2f878 and fd432e4e): re-check "
              "both before widening this to another lwIP version");

#ifndef LIBTRACER_LWIP_PINS
/** @brief The default count of frames one session holds pinned (#3353). */
#define LIBTRACER_LWIP_PINS 4
#endif

namespace tr::net::detail {

/** @brief The count of frames one session holds pinned, as the build binds it. */
inline constexpr std::size_t kPins = LIBTRACER_LWIP_PINS;

/**
 * @brief One session's pinned runs, released in stream order as the peer acknowledges them.
 *
 * Counts every byte the session queued, copied or pinned, since `tcp_sent` acknowledges both;
 * the counts wrap at 2^32 and are compared by difference, as TCP sequence numbers are. Counters
 * follow the introspection vocabulary of `cpp/core/STYLE.md` §Introspection and are read under
 * lwIP's core, the discipline their writer holds.
 *
 * @tparam Pins Frames the session may hold pinned.
 */
template <std::size_t Pins>
class tcp_pin_ledger_t {
    static_assert(Pins >= 1 && Pins <= 255, "tcp_pin_ledger_t: 1..255 pins");

   public:
    /**
     * @brief Whether @p pin 's frame may queue bytes: it already holds the newest run, or the
     *        session holds fewer than `Pins` frames. Otherwise the frame is dropped, counted.
     */
    [[nodiscard]] bool admit(const send_pin_t& pin) noexcept {
        if (count_ < Pins || at(count_ - 1).owner == pin.owner) return true;
        ++dropped_;
        return false;
    }

    /** @brief Account @p bytes queued: copied when @p pin is null, else by reference to its
     *         owner, one run per frame, the owner retained once when its run opens. */
    void queued(std::size_t bytes, const send_pin_t* pin) noexcept {
        queued_ += static_cast<std::uint32_t>(bytes);
        if (pin == nullptr) return;
        in_use_ += static_cast<std::uint32_t>(bytes);
        if (count_ != 0 && at(count_ - 1).owner == pin->owner) {
            at(count_ - 1).end = queued_;
            at(count_ - 1).bytes += static_cast<std::uint32_t>(bytes);
            return;
        }
        pin->retain(pin->owner);
        at(count_++) = run_t{queued_, static_cast<std::uint32_t>(bytes), pin->owner, pin->release};
    }

    /** @brief The peer acknowledged @p len more bytes: release every run they cover. */
    void on_sent(std::uint32_t len) noexcept {
        acked_ += len;
        while (count_ != 0 && static_cast<std::int32_t>(acked_ - at(0).end) >= 0) pop();
    }

    /** @brief lwIP freed the session's segments: release every run. */
    void release_all() noexcept {
        while (count_ != 0) pop();
    }

    /** @brief The application closed the session: count the bytes of the runs still held. */
    void note_close() noexcept { pinned_at_close_ += in_use_; }

    /** @brief No run is held. */
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    /** @brief Frames held pinned now. */
    [[nodiscard]] std::size_t pins() const noexcept { return count_; }
    /** @brief Bytes of the runs held now: a run counts whole until its last byte is
     *         acknowledged. */
    [[nodiscard]] std::uint32_t in_use() const noexcept { return in_use_; }
    /** @brief Frames skipped with every pin held, since construction: lost to that session,
     *         and reported upward as written, so nobody else is told. */
    [[nodiscard]] std::uint32_t dropped() const noexcept { return dropped_; }
    /**
     * @brief At each graceful close, @ref in_use then, summed since construction: the bytes
     *        queued by reference whose runs the close kept held, each run whole. Counted on
     *        the close path, as the ruling of 2026-12-25 on #3353 asks.
     */
    [[nodiscard]] std::uint32_t pinned_at_close() const noexcept { return pinned_at_close_; }

   private:
    /** @brief One frame's queued bytes: its owner, released once the count passes @ref end. */
    struct run_t {
        std::uint32_t end;               /**< @brief The queued count at the run's last byte. */
        std::uint32_t bytes;             /**< @brief The run's bytes. */
        void* owner;                     /**< @brief The pin's owner. */
        void (*release)(void*) noexcept; /**< @brief Drops the run's reference. */
    };

    /** @brief The @p i th run from the oldest. */
    [[nodiscard]] run_t& at(std::size_t i) noexcept { return runs_[(head_ + i) % Pins]; }

    /** @brief Release the oldest run. */
    void pop() noexcept {
        const run_t r = at(0);
        head_ = static_cast<std::uint8_t>((head_ + 1) % Pins);
        --count_;
        in_use_ -= r.bytes;
        r.release(r.owner);
    }

    std::array<run_t, Pins> runs_{};    /**< @brief The held runs, a ring. */
    std::uint8_t head_ = 0;             /**< @brief The oldest run's index. */
    std::uint8_t count_ = 0;            /**< @brief Runs held. */
    std::uint32_t queued_ = 0;          /**< @brief Bytes queued, copied or pinned (wraps). */
    std::uint32_t acked_ = 0;           /**< @brief Bytes the peer acknowledged (wraps). */
    std::uint32_t in_use_ = 0;          /**< @brief Bytes of the held runs. */
    std::uint32_t dropped_ = 0;         /**< @brief Frames skipped with every pin held. */
    std::uint32_t pinned_at_close_ = 0; /**< @brief @ref in_use_ at the closes, summed. */
};

/** @brief How a @ref tcp_send_t::write ended. */
enum class tcp_write_end_t : std::uint8_t {
    COMPLETE, /**< @brief Every byte queued. */
    SKIPPED,  /**< @brief Every pin was held: nothing queued, counted as dropped. */
    FULL,     /**< @brief lwIP's send buffer or queue is full: the rest waits for the window. */
    GONE,     /**< @brief The connection failed or its send side is shut: nothing more goes. */
};

/** @brief What a @ref tcp_send_t::write did. */
struct tcp_write_result_t {
    std::size_t moved;   /**< @brief Bytes taken: queued, or the whole frame when skipped. */
    tcp_write_end_t end; /**< @brief Why the write stopped. */
};

/**
 * @brief One TCP session's send side over a raw pcb (#3353).
 *
 * Constructed at accept, before any byte is written: see the file's wiring rules. About 96 B
 * on a 32-bit target with the default 4 pins (a 16 B run each).
 *
 * @tparam Pins Frames the session may hold pinned.
 */
template <std::size_t Pins = kPins>
class tcp_send_t {
   public:
    /** @brief The send side of @p pcb , an established connection. */
    explicit tcp_send_t(tcp_pcb* pcb) noexcept : pcb_(pcb) {}
    tcp_send_t(const tcp_send_t&) = delete;
    tcp_send_t& operator=(const tcp_send_t&) = delete;
    /** @brief A record destroyed with its pcb still open, or still closing, aborts it, so no
     *         pin outlives the record. */
    ~tcp_send_t() { abort(); }

    /**
     * @brief Queue as much of @p vec as lwIP takes now, never waiting: by reference to
     *        @p pin 's owner, or copied when @p pin is null.
     *
     * Each `tcp_write` but the record's last carries `TCP_WRITE_FLAG_MORE`, and so does the
     * last when @p more holds it for the write that follows; otherwise what was queued is sent
     * with `tcp_output`. A write after the send side is shut is refused by lwIP: `GONE`.
     *
     * @tparam Iov An entry with `iov_base` and `iov_len`, such as `iovec`.
     */
    template <class Iov>
    tcp_write_result_t write(std::span<const Iov> vec, const send_pin_t* pin, bool more) noexcept {
        if (pcb_ == nullptr) return {0, tcp_write_end_t::GONE};
        std::size_t total = 0;
        for (const Iov& v : vec) total += v.iov_len;
        if (pin != nullptr && !ledger_.admit(*pin)) return {total, tcp_write_end_t::SKIPPED};
        const u8_t copy = pin == nullptr ? TCP_WRITE_FLAG_COPY : 0;
        // lwIP takes exactly what its send buffer has room for, so the write's extent is known
        // before the first call; a refusal part-way (the queue length, or the connection)
        // ends it where it stands.
        std::size_t take = std::min<std::size_t>(total, tcp_sndbuf(pcb_));
        tcp_write_end_t end = take < total ? tcp_write_end_t::FULL : tcp_write_end_t::COMPLETE;
        std::size_t moved = 0;
        for (const Iov& v : vec) {
            const auto* at = static_cast<const std::byte*>(v.iov_base);
            for (std::size_t left = std::min(v.iov_len, take - moved); left != 0;) {
                const std::size_t part = std::min<std::size_t>(left, 0xFFFFU);
                const bool hold = moved + part < total || more;
                const err_t e =
                    tcp_write(pcb_, at, static_cast<u16_t>(part),
                              static_cast<u8_t>(copy | (hold ? TCP_WRITE_FLAG_MORE : 0)));
                if (e != ERR_OK) {
                    end = e == ERR_MEM ? tcp_write_end_t::FULL : tcp_write_end_t::GONE;
                    take = moved;
                    break;
                }
                ledger_.queued(part, pin);
                at += part;
                left -= part;
                moved += part;
            }
        }
        if (!more || end != tcp_write_end_t::COMPLETE) (void)tcp_output(pcb_);
        return {moved, end};
    }

    /** @brief `tcp_sent`: the peer acknowledged @p len bytes. A closing session whose last
     *         pin is released hands its pcb to lwIP; this never aborts. */
    void on_sent(u16_t len) noexcept {
        ledger_.on_sent(len);
        if (closing_ && ledger_.empty()) finish();
    }

    /** @brief `tcp_err`: lwIP freed the pcb and its segments, so every pin goes. */
    void on_err() noexcept {
        pcb_ = nullptr;
        closing_ = false;
        ledger_.release_all();
    }

    /**
     * @brief The application's graceful close: with nothing pinned, the pcb goes to lwIP now;
     *        otherwise the send side is shut and the pins stay until the peer acknowledges
     *        them or lwIP's error callback frees them. lwIP refuses neither call (see the
     *        file's note).
     */
    void close() noexcept {
        if (pcb_ == nullptr || closing_) return;
        if (ledger_.empty()) {
            finish();
            return;
        }
        ledger_.note_close();
        tcp_recv(pcb_, nullptr);  // lwIP's own sink takes what still arrives
        (void)tcp_shutdown(pcb_, 0, 1);
        closing_ = true;
    }

    /** @brief A failure teardown: abort the pcb, which frees its segments, then release every
     *         pin at once. Never from inside an lwIP callback. */
    void abort() noexcept {
        if (pcb_ != nullptr) {
            detach();
            tcp_abort(std::exchange(pcb_, nullptr));
        }
        closing_ = false;
        ledger_.release_all();
    }

    /** @brief The pcb is lwIP's alone: the record may serve another connection. */
    [[nodiscard]] bool done() const noexcept { return pcb_ == nullptr; }
    /** @brief Closed by the application, with pins still held. */
    [[nodiscard]] bool closing() const noexcept { return closing_; }
    /** @brief The session's pins and their counters. */
    [[nodiscard]] const tcp_pin_ledger_t<Pins>& pins() const noexcept { return ledger_; }

   private:
    /** @brief Clear every callback that names the record, so lwIP calls none of them again. */
    void detach() noexcept {
        tcp_arg(pcb_, nullptr);
        tcp_sent(pcb_, nullptr);
        tcp_err(pcb_, nullptr);
        tcp_recv(pcb_, nullptr);
    }

    /** @brief Hand the pcb, which references none of the record's pins, to lwIP to close. */
    void finish() noexcept {
        detach();
        (void)tcp_close(std::exchange(pcb_, nullptr));
        closing_ = false;
    }

    tcp_pcb* pcb_;                  /**< @brief The connection, or null when lwIP's. */
    bool closing_ = false;          /**< @brief Closed with pins still held. */
    tcp_pin_ledger_t<Pins> ledger_; /**< @brief The session's pins. */
};

}  // namespace tr::net::detail
