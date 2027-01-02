/**
 * @file
 * @brief The one place the test tree knows the FWD wire layout (#875).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A hand-rolled `b_fwd` used to be defined **27 times across 23 test files**, each one
 * re-stating the same three facts about the frame: the child ORDER, that the op is the
 * FIRST child and a bare `VALUE` (not a NAME, not a FIELD), and that the envelope carries
 * `opt_t{.pl = true}`. A layout change was a 23-file synchronized edit, and the copies had
 * already drifted — not in the bytes they emitted, but in what their *parameters* meant:
 * `b_fwd(op, dst, src, X)` bound `X` to the SELECTOR in eight files and to the PAYLOAD in
 * eight others, and `fwd_frame_view_test.cpp` took `(…, payload, selector)` in the opposite
 * order from everyone else. Nothing caught it because each copy only ever met its own call
 * sites.
 *
 * This header states the layout once:
 *
 * ```
 *   FWD[.pl] { VALUE op, PATH dst, [FIELD selector], PATH src, [payload], [PATH_REF_REVERSE] }
 * ```
 *
 * (RFC-0004 §B child order; the selector sits between `dst` and `src` so a forwarder can
 * peek `dst` at a fixed offset and skip the rest.) Every builder below funnels through
 * @ref tr::testing::fwd_envelope, so a future layout change edits ONE function body.
 *
 * A reply is a `WRITE` to the requester's reply path, with the empty `src`, a `PATH_REF_REVERSE`
 * child and the outcome as its one payload TLV (RFC-0030 §8.3; the reference terminus puts the
 * reverse child before the payload, and a child is told by its type, never by its place):
 * @ref tr::testing::b_fwd_reply builds one and @ref tr::testing::read_reply reads one back.
 *
 * The deliberately-malformed shapes are parameters here rather than separate hand-rolls:
 * a non-structured envelope (`structured = false`, the missing `.pl` bit) and a zero-length
 * op child (@ref tr::testing::b_fwd_no_op) are both frames a test must be able to build
 * *precisely because* the decoder has to reject them.
 *
 * `tr::testing` is a tests-only namespace — it is not a layer in the L0..L5 model and
 * nothing under `cpp/core/src` or `cpp/core/include` may name it.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "libtracer/core/frame.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/tlv.hpp"
#include "libtracer/core/tlv_emit.hpp"

namespace tr::testing {

/** @brief Raw wire bytes under assembly — what every builder here returns. */
using bytes_t = std::vector<std::byte>;

/**
 * @brief Wrap already-assembled @p children in the FWD envelope.
 *
 * The single home of the envelope's structural bit. @p structured false clears `.pl`, which
 * makes the frame malformed (a FWD body is a child list, never an opaque payload) — the shape
 * the terminus-reject tests need.
 */
inline bytes_t fwd_envelope(std::span<const std::byte> children, bool structured = true) {
    bytes_t out;
    tr::wire::emit_tlv(out, tr::wire::type_t::FWD,
                       structured ? tr::wire::opt_t{.pl = true} : tr::wire::opt_t{}, children);
    return out;
}

/** @brief The op child: one opaque `VALUE` byte, carrying opcode bits 5-0 plus any flags. */
inline bytes_t fwd_op_child(std::uint8_t op_byte) {
    bytes_t out;
    const std::byte b{op_byte};
    tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::span<const std::byte>(&b, 1));
    return out;
}

/** @brief An EMPTY op child — a zero-length `VALUE`, which no opcode read can satisfy. */
inline bytes_t fwd_op_child_empty() {
    bytes_t out;
    tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::span<const std::byte>{});
    return out;
}

/**
 * @brief A `PATH` TLV over @p segs — the address form the transport tests build (#1115).
 *
 * The `b_fwd` family takes already-built `dst`/`src` TLV bytes, which suited the 23 files
 * #875 migrated because they had `path_t` bytes in hand. The transport and mount tests
 * instead spell their addresses as segment lists, and each of them re-derived the same two
 * facts to turn one into the other. Since RFC-0018 those facts are: a segment is a packed
 * `[u8 len][bytes]` record, and the containing `PATH` carries `opt_t{}` because its body is
 * NOT a child list. Those are layout facts, so they belong here rather than in eight test
 * files.
 *
 * An EMPTY @p segs is the reply-route-so-far of an origin hop: a present, zero-length `PATH`
 * that grows one segment per forwarder. It is emitted, never omitted — a missing `src` child
 * is a different (malformed) frame.
 */
template <class Segs>
inline bytes_t b_path(const Segs& segs) {
    bytes_t body;
    for (std::string_view s : segs) {
        const bool ok = tr::wire::emit_path_segment(body, s);
        (void)ok;  // a test that spells an unspellable segment wants the short body
    }
    bytes_t out;
    tr::wire::emit_tlv(out, tr::wire::type_t::PATH, tr::wire::opt_t{}, body);
    return out;
}

/**
 * @brief A `PATH` TLV over already-assembled packed BODY bytes — the escape-bearing and
 *        deliberately-ragged shapes RFC-0018 §5.4 needs a builder for.
 */
inline bytes_t b_path_body(std::span<const std::byte> body) {
    bytes_t out;
    tr::wire::emit_tlv(out, tr::wire::type_t::PATH, tr::wire::opt_t{}, body);
    return out;
}

/**
 * @brief A `PATH` of ONE PAIR record (`00 16 08 <index> <generation>`, RFC-0029 §4) — the
 *        `src` a successful terminus reply carries for its target (RFC-0029 §6.2, #2245).
 */
inline bytes_t b_path_pair(std::uint32_t index, std::uint32_t generation) {
    bytes_t body{std::byte{0x00}, std::byte{0x16}, std::byte{0x08}};
    for (const std::uint32_t v : {index, generation})
        for (int i = 0; i < 4; ++i) body.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFFu));
    return b_path_body(body);
}

/**
 * @brief One RFC-0018 §5.4 escape record — `00 <kind> <len> <payload>` — appended to @p out.
 *
 * Nothing in the core mints one; this exists so a test can put one on the wire and check
 * that a frame-path walker STEPS OVER it while a key-context walker REFUSES it.
 */
inline void append_path_escape(bytes_t& out, std::uint8_t kind,
                               std::span<const std::byte> payload) {
    out.push_back(std::byte{0});
    out.push_back(static_cast<std::byte>(kind));
    out.push_back(static_cast<std::byte>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
}

/** @brief @ref b_path over a braced segment list — `b_path({"node", "leaf"})`. */
inline bytes_t b_path(std::initializer_list<std::string_view> segs) {
    return b_path<std::initializer_list<std::string_view>>(segs);
}

namespace detail {

/** @brief Append @p src to @p dst — the assembly primitive every builder here shares. */
inline void append(bytes_t& dst, std::span<const std::byte> src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

/**
 * @brief Assemble the FWD body from an already-built @p op_child and emit the envelope.
 *
 * THE layout: `op, dst, [selector], src, [payload], [reverse]`. Empty optional children are
 * omitted rather than emitted zero-length, which is what a real origin puts on the wire.
 * @p reverse is a whole `PATH_REF_REVERSE` TLV, the body's last child.
 */
inline bytes_t fwd_frame(std::span<const std::byte> op_child, std::span<const std::byte> dst,
                         std::span<const std::byte> selector, std::span<const std::byte> src,
                         std::span<const std::byte> payload, std::span<const std::byte> reverse,
                         bool structured) {
    bytes_t body;
    append(body, op_child);
    append(body, dst);
    if (!selector.empty()) append(body, selector);
    append(body, src);
    if (!payload.empty()) append(body, payload);
    if (!reverse.empty()) append(body, reverse);
    return fwd_envelope(body, structured);
}

}  // namespace detail

/**
 * @brief A FWD frame from a RAW op byte — the form that can set flag bits (RFC-0024 §7.5).
 *
 * @param op_byte   the raw op byte; a set bit 7 or 6 is an undefined opcode (#2245).
 * @param dst       the destination `PATH` TLV bytes.
 * @param src       the reply-route `PATH` TLV bytes.
 * @param selector  optional `FIELD` selector, emitted BETWEEN `dst` and `src`.
 * @param payload   optional trailing payload TLV bytes.
 */
inline bytes_t b_fwd_raw_op(std::uint8_t op_byte, std::span<const std::byte> dst,
                            std::span<const std::byte> src,
                            std::span<const std::byte> selector = {},
                            std::span<const std::byte> payload = {}) {
    return detail::fwd_frame(fwd_op_child(op_byte), dst, selector, src, payload, {}, true);
}

/**
 * @brief A FWD frame — the canonical builder every test should reach for first.
 *
 * @param op        the operation; its opcode byte becomes the first `VALUE` child.
 * @param dst       the destination `PATH` TLV bytes.
 * @param src       the reply-route `PATH` TLV bytes.
 * @param selector  optional `FIELD` selector, emitted BETWEEN `dst` and `src`.
 * @param payload   optional trailing payload TLV bytes.
 */
inline bytes_t b_fwd(tr::graph::fwd_op_t op, std::span<const std::byte> dst,
                     std::span<const std::byte> src, std::span<const std::byte> selector = {},
                     std::span<const std::byte> payload = {}) {
    return b_fwd_raw_op(static_cast<std::uint8_t>(op), dst, src, selector, payload);
}

/**
 * @brief A reply write (RFC-0030 §8.3): `FWD{ WRITE, dst, PATH{}, PATH_REF_REVERSE, payload }`,
 *        the reverse child before the payload, as the reference terminus spells it.
 *
 * @param dst      the reply's `dst`: the request's `src` as the responder saw it — a `PATH` TLV.
 * @param payload  the outcome, one TLV: the value a READ read, the empty `STATUS` a WRITE is
 *                 acknowledged with, an 8-byte entry identity, or a top-level `ERROR`.
 * @param reverse  the reverse child's BODY (packed path elements: the responder's PAIR, or its
 *                 residual NAMEs); empty emits a child with an empty body.
 */
inline bytes_t b_fwd_reply(std::span<const std::byte> dst, std::span<const std::byte> payload,
                           std::span<const std::byte> reverse = {}) {
    bytes_t src;
    tr::wire::emit_tlv(src, tr::wire::type_t::PATH, tr::wire::opt_t{}, {});
    bytes_t rev;
    tr::wire::emit_tlv(rev, tr::wire::type_t::PATH_REF_REVERSE, tr::wire::opt_t{}, reverse);
    bytes_t body;
    detail::append(body, fwd_op_child(static_cast<std::uint8_t>(tr::graph::fwd_op_t::WRITE)));
    detail::append(body, dst);
    detail::append(body, src);
    detail::append(body, rev);
    detail::append(body, payload);
    return fwd_envelope(body, true);
}

/** @brief A top-level `ERROR{ VALUE u16 LE code }` — an error reply's whole payload (RFC-0030
 * §8.6). */
inline bytes_t b_error(std::uint16_t code) {
    const std::array<std::byte, 2> le{static_cast<std::byte>(code & 0xFF),
                                      static_cast<std::byte>(code >> 8)};
    bytes_t value;
    tr::wire::emit_tlv(value, tr::wire::type_t::VALUE, tr::wire::opt_t{}, le);
    bytes_t out;
    tr::wire::emit_tlv(out, tr::wire::type_t::ERROR, tr::wire::opt_t{.pl = true}, value);
    return out;
}

/**
 * @brief What a test reads back off a frame a node sent as a reply (RFC-0030 §8.3).
 *
 * @ref ok is true only for the reply shape: a `WRITE` with the empty `src`, a `PATH_REF_REVERSE`
 * child and exactly one payload TLV, the reverse child before the payload. @ref error holds the
 * registered code when the payload is a top-level `ERROR`. Spans borrow the frame.
 */
struct reply_t {
    bool ok = false;                           /**< @brief The frame is a reply write. */
    std::span<const std::byte> dst{};          /**< @brief The `dst` PATH's body. */
    std::span<const std::byte> payload{};      /**< @brief The payload TLV, whole. */
    tr::wire::type_t payload_type{};           /**< @brief Its type. */
    std::span<const std::byte> payload_body{}; /**< @brief Its body. */
    std::optional<std::uint16_t> error{};      /**< @brief The code of an `ERROR` payload. */
    std::span<const std::byte> reverse{};      /**< @brief The reverse child's body. */
    /** @brief True for an answered reply (no `ERROR`). */
    [[nodiscard]] bool result() const noexcept { return ok && !error; }
};

/** @brief Read @p frame as a reply write; `ok` is false for any other frame. */
inline reply_t read_reply(std::span<const std::byte> frame) {
    reply_t r;
    const auto root = tr::wire::tlv_node_t::over(frame);
    if (!root || root->type() != tr::wire::type_t::FWD) return r;
    std::vector<tr::wire::tlv_node_t> ch;
    for (const tr::wire::tlv_node_t n : root->children()) ch.push_back(n);
    if (ch.size() != 5 || ch[0].type() != tr::wire::type_t::VALUE || ch[0].body().size() != 1 ||
        std::to_integer<std::uint8_t>(ch[0].body()[0]) !=
            static_cast<std::uint8_t>(tr::graph::fwd_op_t::WRITE) ||
        ch[1].type() != tr::wire::type_t::PATH || ch[2].type() != tr::wire::type_t::PATH ||
        !ch[2].body().empty() || ch[3].type() != tr::wire::type_t::PATH_REF_REVERSE)
        return r;
    r.ok = true;
    r.dst = ch[1].body();
    r.payload = ch[4].wire();
    r.payload_type = ch[4].type();
    r.payload_body = ch[4].body();
    r.reverse = ch[3].body();
    if (ch[4].type() == tr::wire::type_t::ERROR) {
        for (const tr::wire::tlv_node_t c : ch[4].children()) {
            if (c.type() == tr::wire::type_t::VALUE && c.body().size() == 2)
                r.error =
                    static_cast<std::uint16_t>(std::to_integer<std::uint16_t>(c.body()[0]) |
                                               std::to_integer<std::uint16_t>(c.body()[1]) << 8);
            break;
        }
        if (!r.error) r.error = 0;
    }
    return r;
}

/**
 * @brief A reply token segment's NAME (RFC-0030 §9.1, this implementation's spelling): `~o`, then
 *        @p epoch (8 hex digits), @p slot (4) and @p gen (8).
 */
inline std::string reply_token(std::uint32_t epoch, std::uint32_t slot, std::uint32_t gen) {
    constexpr std::string_view kHex = "0123456789abcdef";
    std::string t = "~o";
    const auto put = [&](std::uint32_t v, int digits) {
        for (int i = digits - 1; i >= 0; --i) t.push_back(kHex[(v >> (4 * i)) & 0xF]);
    };
    put(epoch, 8);
    put(slot, 4);
    put(gen, 8);
    return t;
}

/**
 * @brief A FWD frame whose op child is a ZERO-LENGTH `VALUE` — a malformed-frame probe.
 *
 * Well-formed in envelope and child count, unreadable in opcode: the shape that proves a
 * forwarder reads the op byte's LENGTH before its value.
 */
inline bytes_t b_fwd_no_op(std::span<const std::byte> dst, std::span<const std::byte> src,
                           std::span<const std::byte> selector = {},
                           std::span<const std::byte> payload = {}) {
    return detail::fwd_frame(fwd_op_child_empty(), dst, selector, src, payload, {}, true);
}

}  // namespace tr::testing
