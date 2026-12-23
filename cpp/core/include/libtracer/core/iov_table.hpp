/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * iov_table — the ONE nothrow overflow store behind the socket transports that
 * assemble an ::iovec table for their egress: WS, TCP and UDP (#848). Five copies
 * of the same "stack array, else grow a std::vector" pattern lived in
 * transport_ws.cpp, transport_tcp.cpp and transport_udp.cpp — the ws
 * build_server_iov gather (shared by the broadcast and the directed send), the ws
 * broadcast's per-peer scratch, tcp's prefixed_iov_t record, tcp's broadcast
 * scratch, and the udp datagram gather. All five grew with a THROWING
 * resize/reserve on an entry count the sending peer chooses (a rope's link count x
 * its region count), which on the -fno-exceptions MCU profile is abort(), not a
 * dropped frame.
 *
 * NOT every POSIX transport in the tree: quic and webtransport override send(iov)
 * and gather into one owned msquic send buffer instead (msquic_endpoint.hpp), so
 * they never build an ::iovec table and never reach this store.
 *
 * The router's terminus reply gather uses it too (#2264): a reply of up to
 * kMaxInlineIov links is gathered on the stack, and only a wider one (a
 * composed-root read) draws its table from the receiving link's source.
 */
#pragma once

#include <cstddef>
#include <span>

#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"

/**
 * @file
 * @brief @ref tr::net::iov_table_t — the nothrow scatter-gather entry table shared by the
 *        WS, TCP and UDP egress paths (#848) and the router's terminus reply (#2264).
 */

namespace tr::net {

/**
 * @brief The inline scatter-gather entry count each of the three gather transports (WS,
 *        TCP, UDP) carries on the stack before it reaches for the overflow store.
 *
 * A FWD forward/reply gathers only a few spans, so the common broadcast never allocates.
 * MEASURED (`bench_transport_iov`): the overflow fires at exactly **17 caller spans**,
 * because the frame header / length prefix takes entry 0.
 */
inline constexpr std::size_t kMaxInlineIov = 16;

/**
 * @brief A scatter-gather entry table: the caller's stack array while the entry count
 *        fits, a NOTHROW heap block when it does not.
 *
 * @tparam Entry The platform gather descriptor — `::iovec` at every instantiation in this
 *         tree. Templated so this header pulls in no system socket header —
 *         `posix_endpoint.hpp` only forward-declares `struct iovec`, and
 *         `tr::mem::block_array_t` needs the complete type. The transports instantiate
 *         `iov_table_t<::iovec>` in their `.cpp`.
 *
 * @par Why this exists rather than a `try_resize`
 * The overflow arm's entry count is chosen by the SENDING peer: `ws_assembler_t::on_data`
 * appends one owning rope link per WS fragment with no cap on fragment count, and
 * `route_fwd_forward`'s rope arm gathers `link count x region count` entries out of it.
 * Fourteen fragments already exceed the inline bound. Growth here draws from a
 * `tr::mem::block_source_t` (ADR-0065) whose exhaustion answer is `nullptr`, so the caller
 * DROPS the frame the way both arms of `route_fwd_forward` already do — a truncated frame
 * on the wire is worse than no frame.
 *
 * @par What this does NOT cover
 * This closes the gather tables of the three socket transports named above. It is not the
 * whole forward path: a forward reaching `can_transport_t` is cut into CAN windows straight
 * from its spans (#2679), with no gather table at all. The windows are those
 * `tr::net::can::can_frame_at` (`%can_framing.hpp`) defines. That window table used to grow with
 * a THROWING `push_back`; #1110 closed it by DELETING the table — the windows are derivable
 * from the payload length and the mode, so the framing now allocates nothing and cannot
 * fail (#932 finished the job, replacing the leftover wrapper class with free functions).
 * It could not have been closed with this class: `mem::block_array_t` requires a trivially
 * copyable, trivially destructible element and `view_t` carries an intrusive refcount.
 *
 * The table owns its overflow block for its own (local, per-send) lifetime; the returned
 * pointer aliases either the caller's stack array or that block, so the table must outlive
 * the write.
 */
template <class Entry>
class iov_table_t {
   public:
    /**
     * @brief A table over the caller's stack array @p inline_vec, overflowing into @p src.
     *
     * @param inline_vec The caller's stack entry array (the no-allocation fast path).
     * @param src        The failable seam the overflow block is drawn from. MANDATORY
     *                   (#873 family 1): there is no default, so a caller that injects
     *                   nothing is a COMPILE ERROR rather than a silent draw on the
     *                   process-wide `%mem::heap_source()`. Every socket transport passes
     *                   its own `transport_t::egress_source()`, which is what makes the
     *                   store's size the node's egress bound; a caller that genuinely
     *                   wants the process heap must now say `mem::heap_source()` out loud.
     *                   Must outlive the table.
     */
    explicit iov_table_t(std::span<Entry> inline_vec, mem::block_source_t& src) noexcept
        : inline_(inline_vec), overflow_(src) {}

    /**
     * @brief Claim room for @p entries gather entries and return the (uninitialized) table.
     *
     * The entries themselves are filled by the caller; only the STORAGE is this class's
     * business. Honors the @ref tr::detail::probe_fail_hook_t::hook test seam, so the drop leg is
     * reachable from a behavioural test without exhausting the host heap.
     *
     * @retval nullptr The seam refused — the caller MUST drop the frame (never truncate it).
     */
    [[nodiscard]] Entry* acquire(std::size_t entries) noexcept {
        if (entries <= inline_.size()) return inline_.data();
        if (!tr::detail::probe_hook_ok(entries * sizeof(Entry))) return nullptr;
        if (!overflow_.reserve(entries)) return nullptr;
        return overflow_.data();
    }

   private:
    std::span<Entry> inline_;            /**< @brief The caller's stack array. */
    mem::block_array_t<Entry> overflow_; /**< @brief The nothrow overflow block. */
};

}  // namespace tr::net
