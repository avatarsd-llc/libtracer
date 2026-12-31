/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "libtracer/common/frame_ingress.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/ws/ws.hpp"
#include "libtracer/ws/ws_assembler.hpp"

/**
 * @file
 * @brief @ref tr::net::ws_framing_t — the one set of RFC 6455 receive rules, shared by every
 *        WebSocket link that frames its own byte stream (#2484).
 */

namespace tr::net {

/** @brief What the body of the frame being received needs from its header (the length is
 *         frame ingress's own). */
struct ws_rx_frame_t {
    ws::opcode_t op = ws::opcode_t::CONT;   /**< @brief Its opcode. */
    bool fin = false;                       /**< @brief Its FIN bit. */
    bool masked = false;                    /**< @brief Its MASK bit. */
    std::array<std::uint8_t, 4> mask_key{}; /**< @brief Its masking key, when masked. */
};

/** @brief The opcode, one RFC 6455 reserves, that a sealed end's @ref ws_rx_frame_t holds while
 *         the body of a refused frame is read past (`config_t::kWsSeal`). */
inline constexpr ws::opcode_t kWsShed{0xF};

/**
 * @brief The RFC 6455 receive rules every end shares, as frame ingress calls them
 *        (`frame_ingress.hpp`): the header rules on the way in, then unmasking, fragment
 *        chaining and the opcode's answer on each whole body.
 *
 * Core's WS server and dial-out client frame their streams with it. What differs between them
 * is reached through @p End, the end's own adapter: `cap()` (the live receive cap),
 * `malformed()`, `oversize(bytes)` (a frame or message of that many bytes is over the cap) and
 * `dropped()` (its counters), `pong(bytes)` (its PONG, masked or not), `closing(bytes)` (its
 * CLOSE, carrying the status code that @p bytes starts with) and `hand_up(message)` (its
 * delivery), plus the
 * `frame` (@ref ws_rx_frame_t) and `assembler` (@ref ws_assembler_t) state of the stream being
 * read. In a build with `config_t::kWsSeal` it also answers `sealed_bound()` (the largest
 * message a sealed end accepts now, 0 on a plain one) and `rx()` (its receive source).
 *
 * @tparam End The receiving end's adapter (see above).
 */
template <class End>
struct ws_framing_t {
    End& end; /**< @brief The receiving end. */

    /** @brief Judge the header bytes read so far; an over-cap length (1009) or a protocol
     *         breach (1002) is counted and closes the stream before anything is drawn. */
    [[nodiscard]] ingress_header_t header(std::span<const std::byte> have) const {
        if constexpr (kWsSeal)
            if (const std::size_t bound = end.sealed_bound(); bound != 0)
                return sealed_header(have, bound);
        const ws::header_t h = ws::decode_header(have, end.cap());
        if (h.status == ws::decode_status_t::NEED_MORE)
            return {ingress_header_t::kind_t::MORE, h.size, 0};
        if (h.status != ws::decode_status_t::OK) {
            // An over-cap length, or a §5.5 control breach or a §5.2 reserved opcode: a stream
            // we refuse to keep reading. Count it, say why, and the stream is torn down
            // (§7.1.7).
            refuse(h.status == ws::decode_status_t::OVER_CAP, h.len);
            return {ingress_header_t::kind_t::CLOSE, 0, 0};
        }
        end.frame = {h.op, h.fin, h.masked, h.mask_key};
        return {ingress_header_t::kind_t::BODY, h.size, h.len};
    }

    /**
     * @brief One whole body, in its exact segment (empty when the source refused it).
     *
     * Always inlined, together with the data step below, into the ingress's one advance step
     * (#2871): each has that single call site, so the merge costs no code, and it takes their
     * two frames off the in-call delivery path's stack.
     */
    [[nodiscard, gnu::always_inline]] bool body(tr::view::rx_block_t& blk, std::size_t len) const {
        if (kWsSeal && end.frame.op == kWsShed)
            return true;  // read past, and counted off its header
        if (len != 0 && !blk.seg) {
            // The receiving link's source refused the body (backpressure): the message is
            // shed and counted, the connection lives and re-syncs at the next BINARY. A
            // PING shed here goes unanswered.
            end.dropped();
            if (!ws::is_control_opcode(end.frame.op)) end.assembler.reset();
            return end.frame.op != ws::opcode_t::CLOSE;
        }
        const std::span<std::byte> bytes = blk.seg ? blk.frame(len) : std::span<std::byte>{};
        if (end.frame.masked) ws::detail::xor_mask(bytes, end.frame.mask_key);
        switch (end.frame.op) {
            case ws::opcode_t::BINARY:
            case ws::opcode_t::CONT:
                return data(len != 0 ? blk.take(len) : tr::view::view_t{});
            case ws::opcode_t::PING:
                end.pong(bytes);  // the header rules held it to <= 125 bytes (§5.5)
                return true;
            case ws::opcode_t::CLOSE:
                end.closing(bytes);  // <= 125 bytes as well
                return false;        // tear this one connection down
            default:
                return true;  // TEXT / PONG: ignored (a RESERVED opcode never gets here: #1060)
        }
    }

    /**
     * @brief One data frame's bytes: the assembler completes an unfragmented message at once,
     *        as the one view over its segment, and chains a fragment until its message
     *        completes. A BINARY mid-assembly drops the stale message (§5.4).
     */
    [[nodiscard, gnu::always_inline]] bool data(tr::view::view_t piece) const {
        ws_assembler_t::result_t r = assemble(std::move(piece));
        // Fragments summing past the cap get the answer a single over-cap frame gets, so the
        // fragmented route is not a way around the bound.
        if (r.status == ws_assembler_t::status_t::OVERSIZE) {
            refuse(true, end.assembler.charged);
            return false;
        }
        // A refused chain is a refused body by another name: shed, counted, and the
        // connection re-syncs at the next BINARY.
        if (r.status == ws_assembler_t::status_t::REFUSED) end.dropped();
        if (r.status == ws_assembler_t::status_t::COMPLETE) end.hand_up(std::move(r.message));
        return true;
    }

    /** @brief The assembler's step for this end: a sealed end's messages come out in one
     *         piece, a plain one's as the fragments they arrived in. */
    [[nodiscard, gnu::always_inline]] ws_assembler_t::result_t assemble(
        tr::view::view_t piece) const {
        if constexpr (kWsSeal)
            if (const std::size_t bound = end.sealed_bound(); bound != 0)
                return end.assembler.on_sealed_piece(end.frame.op, end.frame.fin, std::move(piece),
                                                     bound, end.rx());
        return end.assembler.on_piece(end.frame.op, end.frame.fin, std::move(piece), end.cap());
    }

    /**
     * @brief The header rules of a sealed end (reference/23 §13.2), where a message is refused
     *        and the connection stays open: a text message, one above @p bound, and a
     *        fragment that takes its message's running total past it are each counted once in
     *        `malformed_rx`, off the header, and read past with nothing drawn, through the
     *        message's FIN. A breach of RFC 6455 itself closes the stream as on a plain end.
     */
    [[nodiscard]] ingress_header_t sealed_header(std::span<const std::byte> have,
                                                 std::size_t bound) const {
        const ws::header_t h = ws::decode_header(have, UINT32_MAX);
        if (h.status == ws::decode_status_t::NEED_MORE)
            return {ingress_header_t::kind_t::MORE, h.size, 0};
        if (h.status != ws::decode_status_t::OK) {
            refuse(false, 0);
            return {ingress_header_t::kind_t::CLOSE, 0, 0};
        }
        const bool cont = h.op == ws::opcode_t::CONT;
        // A continuation of no open message belongs to one already refused, and counted.
        const bool stray = cont && !end.assembler.assembling();
        const bool refused =
            h.op == ws::opcode_t::TEXT ||
            ((cont || h.op == ws::opcode_t::BINARY) && !stray &&
             h.len > bound - std::min(bound, cont ? end.assembler.charged : std::size_t{0}));
        if (refused) {
            end.malformed();
            end.assembler.reset();
        }
        const bool shed = stray || refused;
        end.frame = {shed ? kWsShed : h.op, h.fin, h.masked, h.mask_key};
        return {shed ? ingress_header_t::kind_t::SKIP : ingress_header_t::kind_t::BODY, h.size,
                h.len};
    }

    /** @brief Count why the stream is refused, @p bytes past the cap when @p over and a breach of
     *         the protocol otherwise, and send its last word, a CLOSE with the code that says so.
     *         The bytes of the refused frame are not read, so a stack that answers a close with
     *         unread bytes with a reset may still cost the peer the code. */
    [[gnu::cold, gnu::noinline]] void refuse(bool over, std::size_t bytes) const {
        const std::uint16_t code = over ? ws::kCloseMessageTooBig : ws::kCloseProtocolError;
        if (over)
            end.oversize(bytes);
        else
            end.malformed();
        const std::array<std::byte, 2> word{std::byte(code >> 8), std::byte(code & 0xFFU)};
        end.closing(word);
    }
};

}  // namespace tr::net
