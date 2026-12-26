/**
 * @file
 * @brief The lwip-raw block's TCP write over a raw pcb: a large wire frame sent by reference
 *        and held until the peer acknowledges it, capped per session (#3353).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The send half of the raw-pcb block (#2149): the block's socket write calls
 * @ref tr::net::detail::tcp_send_t::write for a TCP descriptor, its pcb's `tcp_sent` callback
 * calls @ref tr::net::detail::tcp_send_t::on_sent , its `tcp_err` callback
 * @ref tr::net::detail::tcp_send_t::on_err , and its close calls
 * @ref tr::net::detail::tcp_send_t::close or @ref tr::net::detail::tcp_send_t::abort .
 * The session record is the descriptor's own, so its pins are paid by the connection
 * (receiver pays). Everything here runs under lwIP's core: the app's loop with `NO_SYS=1`, or
 * the holder of `LOCK_TCPIP_CORE` with `LWIP_TCPIP_CORE_LOCKING` on ESP-IDF, where lwIP's
 * callbacks also run. No lock of its own, no timer, no clock read.
 *
 * **By reference** (maintainer ruling of 2026-12-25 on #3353). A write that carries a pin
 * (send_pin.hpp) is the whole wire frame, header and payload, built once in the shared egress
 * block, so it is identical for every session: it is queued without `TCP_WRITE_FLAG_COPY`,
 * one contiguous span, and lwIP's segments point into the block instead of copying it once
 * per session. No session copies a header, so none draws an oversize pbuf for one. Each run of
 * pinned bytes takes one reference on its owner; `tcp_sent` reports acknowledged bytes in
 * stream order, and each run is released once the acknowledged count passes its end. A write
 * without a pin copies everything, as lwIP's socket layer does.
 *
 * **What it saves.** The payload bytes each session holds until its peer acknowledges them:
 * one block for N sessions instead of N copies in lwIP. It saves no copy per transmitted
 * segment where the driver flattens a pbuf chain, as ESP-IDF's Wi-Fi output does: a
 * by-reference segment is a header pbuf chained to the referenced data, which that driver
 * copies into a transient full-size buffer per transmit, retransmits included, and which can
 * fail there with ERR_MEM under low heap.
 *
 * **Capped per session, skip and count.** A session holds at most `CapBytes` pinned bytes in
 * at most `Entries` runs. A frame that would take it over is skipped for that session alone,
 * before any of its bytes is queued, and counted: the write reports the frame written, so the
 * stream keeps its framing, and no other session is affected and nothing waits. A frame
 * already started is never skipped.
 *
 * **Teardown.** An application's graceful close keeps the pins until the peer acknowledges
 * them or lwIP's error callback frees the segments: bounded by the cap and lwIP's own timers,
 * with the bytes pinned at the close counted. A failure teardown (link down, departure, a
 * refused or revoked peer) aborts the pcb, which frees its segments at once, and releases
 * every pin (maintainer ruling of 2026-12-25 on #3353). Nothing is released early.
 *
 * **lwIP options.** By-reference sending needs `LWIP_NETIF_TX_SINGLE_PBUF=0`: with it set,
 * `tcp_write` adds `TCP_WRITE_FLAG_COPY` to every write, so a build that turns the policy on
 * with it set is refused below.
 */
#pragma once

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

#ifndef LIBTRACER_LWIP_PIN_CAP_BYTES
/** @brief The default per-session pin cap in bytes: two ~1 KiB frames (#3353). */
#define LIBTRACER_LWIP_PIN_CAP_BYTES 2048
#endif
#ifndef LIBTRACER_LWIP_PIN_ENTRIES
/** @brief The default per-session count of pinned frames (#3353). */
#define LIBTRACER_LWIP_PIN_ENTRIES 4
#endif

namespace tr::net::detail {

/** @brief The per-session pin cap in bytes the build binds. */
inline constexpr std::size_t kPinCapBytes = LIBTRACER_LWIP_PIN_CAP_BYTES;
/** @brief The per-session count of pinned frames the build binds. */
inline constexpr std::size_t kPinEntries = LIBTRACER_LWIP_PIN_ENTRIES;

/**
 * @brief One session's pinned runs, released in stream order as the peer acknowledges them.
 *
 * Counts every byte the session queued, copied or pinned, since `tcp_sent` acknowledges both;
 * the counts wrap at 2^32 and are compared by difference, as TCP sequence numbers are. Counters
 * follow the introspection vocabulary of `cpp/core/STYLE.md` §Introspection and are read under
 * lwIP's core, the discipline their writer holds.
 *
 * @tparam CapBytes Pinned bytes the session may hold.
 * @tparam Entries  Pinned frames the session may hold.
 */
template <std::size_t CapBytes, std::size_t Entries>
class tcp_pin_ledger_t {
    static_assert(Entries >= 1 && Entries <= 255, "tcp_pin_ledger_t: 1..255 entries");

   public:
    /**
     * @brief Reserve @p bytes for a frame about to start: false, counted, when the cap or the
     *        entry count would be passed, and the frame is skipped for this session.
     */
    [[nodiscard]] bool admit(std::size_t bytes) noexcept {
        if (count_ == Entries || bytes > CapBytes - in_use_) {
            ++refused_;
            return false;
        }
        in_use_ += static_cast<std::uint32_t>(bytes);
        return true;
    }

    /** @brief Give back @ref admit 's reservation of @p bytes for a frame that queued none:
     *         its next turn starts it again. */
    void cancel(std::size_t bytes) noexcept {
        in_use_ -= std::min(in_use_, static_cast<std::uint32_t>(bytes));
    }

    /** @brief Account @p bytes queued by copy. */
    void copied(std::size_t bytes) noexcept { queued_ += static_cast<std::uint32_t>(bytes); }

    /**
     * @brief Account @p bytes queued by reference to @p pin 's owner: one run per frame, the
     *        owner retained once when its run opens.
     */
    void pinned(std::size_t bytes, const send_pin_t& pin) noexcept {
        queued_ += static_cast<std::uint32_t>(bytes);
        if (count_ != 0 && at(count_ - 1).owner == pin.owner) {
            run_t& tail = at(count_ - 1);
            tail.end = queued_;
            tail.bytes += static_cast<std::uint32_t>(bytes);
            return;
        }
        pin.retain(pin.owner);
        at(count_++) = run_t{queued_, static_cast<std::uint32_t>(bytes), pin.owner, pin.release};
    }

    /** @brief The peer acknowledged @p len more bytes: release every run they cover. */
    void on_sent(std::uint32_t len) noexcept {
        acked_ += len;
        while (count_ != 0 && static_cast<std::int32_t>(acked_ - at(0).end) >= 0) pop();
    }

    /** @brief lwIP freed the session's segments: release every run, and every reservation. */
    void release_all() noexcept {
        while (count_ != 0) pop();
        in_use_ = 0;
    }

    /** @brief Count the bytes still pinned when the application closes the session. */
    void note_close() noexcept { pinned_at_close_ += in_use_; }

    /** @brief No run is pinned. */
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    /** @brief Pinned or reserved bytes now. */
    [[nodiscard]] std::uint32_t in_use() const noexcept { return in_use_; }
    /** @brief Frames skipped over the cap since construction. */
    [[nodiscard]] std::uint32_t refused() const noexcept { return refused_; }
    /** @brief Bytes still pinned at the application's closes, summed since construction. */
    [[nodiscard]] std::uint32_t pinned_at_close() const noexcept { return pinned_at_close_; }

   private:
    /** @brief One frame's pinned bytes: its owner, released once the count passes @ref end. */
    struct run_t {
        std::uint32_t end;               /**< @brief The queued count at the run's last byte. */
        std::uint32_t bytes;             /**< @brief The run's pinned bytes. */
        void* owner;                     /**< @brief The pin's owner. */
        void (*release)(void*) noexcept; /**< @brief Drops the run's reference. */
    };

    /** @brief The @p i th run from the oldest. */
    [[nodiscard]] run_t& at(std::size_t i) noexcept { return runs_[(head_ + i) % Entries]; }

    /** @brief Release the oldest run. */
    void pop() noexcept {
        const run_t r = at(0);
        head_ = static_cast<std::uint8_t>((head_ + 1) % Entries);
        --count_;
        in_use_ -= std::min(in_use_, r.bytes);
        r.release(r.owner);
    }

    std::array<run_t, Entries> runs_{}; /**< @brief The pinned runs, a ring. */
    std::uint8_t head_ = 0;             /**< @brief The oldest run's index. */
    std::uint8_t count_ = 0;            /**< @brief Runs held. */
    std::uint32_t queued_ = 0;          /**< @brief Bytes queued, copied or pinned (wraps). */
    std::uint32_t acked_ = 0;           /**< @brief Bytes the peer acknowledged (wraps). */
    std::uint32_t in_use_ = 0;          /**< @brief Bytes pinned or reserved. */
    std::uint32_t refused_ = 0;         /**< @brief Frames skipped over the cap. */
    std::uint32_t pinned_at_close_ = 0; /**< @brief Bytes pinned at the closes. */
};

/** @brief How a @ref tcp_send_t::write ended. */
enum class tcp_write_end_t : std::uint8_t {
    COMPLETE, /**< @brief Every byte queued. */
    SKIPPED,  /**< @brief The frame was over the session's pin cap: nothing queued, counted. */
    FULL,     /**< @brief lwIP's send buffer is full: the rest waits for the next turn. */
    GONE,     /**< @brief The connection failed or is closing: nothing more goes. */
};

/** @brief What a @ref tcp_send_t::write did. */
struct tcp_write_result_t {
    std::size_t moved;   /**< @brief Bytes taken: queued, or the whole frame when skipped. */
    tcp_write_end_t end; /**< @brief Why the write stopped. */
};

/**
 * @brief One TCP session's send side over a raw pcb (#3353).
 *
 * @tparam CapBytes Pinned bytes the session may hold.
 * @tparam Entries  Pinned frames the session may hold.
 */
template <std::size_t CapBytes = kPinCapBytes, std::size_t Entries = kPinEntries>
class tcp_send_t {
   public:
    /** @brief The send side of @p pcb , an established connection. */
    explicit tcp_send_t(tcp_pcb* pcb) noexcept : pcb_(pcb) {}

    /**
     * @brief Queue @p vec on the pcb, never waiting: by reference to @p pin 's owner, or
     *        copied when @p pin is null.
     *
     * Each `tcp_write` but the record's last carries `TCP_WRITE_FLAG_MORE`, and so does the
     * last when @p more holds it for the write that follows; otherwise the segments are sent
     * with `tcp_output`.
     *
     * @tparam Iov An entry with `iov_base` and `iov_len`, such as `iovec`.
     */
    template <class Iov>
    tcp_write_result_t write(std::span<const Iov> vec, const send_pin_t* pin, bool more) noexcept {
        if (pcb_ == nullptr || closing_) return {0, tcp_write_end_t::GONE};
        std::size_t total = 0;
        for (const Iov& v : vec) total += v.iov_len;
        if (pin != nullptr && pin->first && !ledger_.admit(total))
            return {total, tcp_write_end_t::SKIPPED};
        const u8_t copy = pin == nullptr ? TCP_WRITE_FLAG_COPY : 0;
        std::size_t moved = 0;
        tcp_write_end_t end = tcp_write_end_t::COMPLETE;
        for (const Iov& v : vec) {
            const auto* at = static_cast<const std::byte*>(v.iov_base);
            for (std::size_t left = v.iov_len; left != 0;) {
                const std::size_t part = std::min<std::size_t>({left, tcp_sndbuf(pcb_), 0xFFFFU});
                const bool last = moved + part == total && !more;
                const err_t e =
                    part == 0
                        ? static_cast<err_t>(ERR_MEM)  // lwIP's ERR_MEM is an enumerator
                        : tcp_write(pcb_, at, static_cast<u16_t>(part),
                                    static_cast<u8_t>(copy | (last ? 0 : TCP_WRITE_FLAG_MORE)));
                if (e != ERR_OK) {
                    end = e == ERR_MEM ? tcp_write_end_t::FULL : tcp_write_end_t::GONE;
                    break;
                }
                if (pin != nullptr)
                    ledger_.pinned(part, *pin);
                else
                    ledger_.copied(part);
                at += part;
                left -= part;
                moved += part;
            }
            if (end != tcp_write_end_t::COMPLETE) break;
        }
        if (moved == 0 && pin != nullptr && pin->first) ledger_.cancel(total);
        if (moved != 0 && (!more || end != tcp_write_end_t::COMPLETE)) (void)tcp_output(pcb_);
        return {moved, end};
    }

    /** @brief `tcp_sent`: the peer acknowledged @p len bytes. A closing session whose last
     *         pin is released hands its pcb to lwIP. */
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
     *        otherwise the send side is shut (`tcp_shutdown`, which keeps the pcb and its
     *        segments) and the pins stay until the peer acknowledges them or lwIP's error
     *        callback frees them. The bytes pinned here are counted.
     */
    void close() noexcept {
        if (pcb_ == nullptr || closing_) return;
        if (ledger_.empty()) {
            finish();
            return;
        }
        ledger_.note_close();
        tcp_recv(pcb_, nullptr);  // lwIP's own sink takes what still arrives
        if (tcp_shutdown(pcb_, 0, 1) != ERR_OK) {
            abort();  // no FIN could be queued: the close cannot be graceful
            return;
        }
        closing_ = true;
    }

    /** @brief A failure teardown: abort the pcb, which frees its segments, then release every
     *         pin at once. */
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
    [[nodiscard]] const tcp_pin_ledger_t<CapBytes, Entries>& pins() const noexcept {
        return ledger_;
    }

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
        tcp_pcb* const pcb = std::exchange(pcb_, nullptr);
        closing_ = false;
        if (tcp_close(pcb) != ERR_OK) tcp_abort(pcb);
    }

    tcp_pcb* pcb_;                               /**< @brief The connection, or null when lwIP's. */
    bool closing_ = false;                       /**< @brief Closed with pins held. */
    tcp_pin_ledger_t<CapBytes, Entries> ledger_; /**< @brief The session's pins. */
};

}  // namespace tr::net::detail
