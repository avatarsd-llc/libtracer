/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "libtracer/core/mem_source.hpp"

/**
 * @file
 * @brief L2/L3 (`tr::wire`) — THE packed `PATH` body grammar (RFC-0018).
 *
 * A `PATH` (`0x06`) body is `opt.PL = 0` and holds a self-delimiting sequence of
 * **segment records**, each `[u8 len][len bytes of UTF-8]`, in order. The walk is
 * `p += 1 + body[p]` — one byte load, one add, and the bounds compare the load
 * already needed. That is the whole point of the encoding: it replaces a 4-byte
 * `NAME` TLV header (type + option byte + `u16` length) whose option byte admitted
 * several legal spellings of one address, so a packed body has exactly ONE spelling
 * per address and byte-keying the vertex map is guaranteed rather than tested
 * (RFC-0018 §4, reversing ADR-0062 §"Considered options").
 *
 * `len == 0` is the **escape record** of RFC-0018 §8, normative since §5.4
 * Amendment 1: `00 <u8 kind> <u8 len> <len bytes>`, total `3 + len` bytes. It is
 * **admissible in a frame path** — a forwarder steps over one it does not implement
 * by its declared length rather than dropping a frame it is only relaying — and
 * **rejected in canonical / key context**, because an element is not canonical bytes
 * and the vertex-map key must stay pure-string for `key_view_t`'s
 * byte-prefix-implies-ancestor invariant to hold. `kind = 0x16` is RFC-0029's PAIR
 * element and is spelled in `path_pair.hpp`; this header stays KIND-AGNOSTIC — it
 * frames, spans and skips a record without knowing what any kind means, which is the
 * property a non-implementing hop relies on.
 *
 * The two contexts are two functions here, named for the rule they enforce
 * (`packed_path_valid_key` vs `packed_record_span`), so no call site has to
 * decide the question with a bool argument it might pass the wrong way.
 */

namespace tr::wire {

/** @brief Max bytes one packed segment record's payload may carry (`u8` length field). */
inline constexpr std::size_t kPackedSegMaxBytes = 255;

/**
 * @brief The escape record's length byte — RFC-0018 §8 / §5.4 Amendment 1.
 *
 * Zero is not a spellable segment (path syntax rejects an empty segment, so `/a//b` is
 * invalid rather than a spelling of `/a/b`), which is what makes it free to reserve.
 */
inline constexpr std::uint8_t kPackedEscapeLen = 0;

/** @brief Bytes of an escape record beyond its declared payload: `00`, kind, len. */
inline constexpr std::size_t kPackedEscapeOverhead = 3;

/**
 * @brief The escape `kind` of RFC-0029's PAIR element (a `u32` index, a `u32` generation).
 *
 * The kind lives here because the SKIP path is this header's, and skipping is what every hop
 * must do whether or not it implements the kind. What the payload MEANS, and how it is spelled
 * and read, is `path_pair.hpp`'s.
 */
inline constexpr std::uint8_t kPackedEscapeKindPair = 0x16;

/**
 * @brief Total bytes of the packed record starting at @p at of @p body — the walk's ONE
 *        locus, in **frame-path** context (an escape record is stepped over, not refused).
 * @retval 0 The bytes at @p at are ragged: no length byte, or a record that runs past the
 *           body's end. A well-framed record is at least 2 bytes, so 0 is unambiguous.
 */
[[nodiscard]] constexpr std::size_t packed_record_span(std::span<const std::byte> body,
                                                       std::size_t at) noexcept {
    if (at >= body.size()) return 0;
    const auto len = static_cast<std::uint8_t>(body[at]);
    if (len != kPackedEscapeLen) return at + 1 + len > body.size() ? 0 : 1 + len;
    // The escape: `00 <kind> <len> <payload>`. Self-delimiting by design (RFC-0018 §8) —
    // the node least likely to implement `kind` is exactly the node that must step over it.
    if (at + kPackedEscapeOverhead > body.size()) return 0;
    const auto esc = static_cast<std::uint8_t>(body[at + 2]);
    return at + kPackedEscapeOverhead + esc > body.size() ? 0 : kPackedEscapeOverhead + esc;
}

/**
 * @brief The reply-endpoint token grammar's reserved prefix (RFC-0030 §9.1, reference/03): a NAME
 *        segment that begins with these two bytes names a pending request at its requester, and
 *        never a vertex, a field step, a lasting name, a session or a mount.
 */
inline constexpr std::string_view kReplyTokenPrefix = "~o";

/**
 * @brief The length of the reply token this implementation mints: `~o`, then the boot epoch
 *        (8 hex digits), the pending-index slot (4) and its generation (8). Another node's
 *        tokens are opaque to this one (RFC-0030 §9.1); this length is what this node reads back.
 */
inline constexpr std::size_t kReplyTokenChars = 22;

/** @brief True iff @p name is a segment of the reserved reply-token grammar. */
[[nodiscard]] constexpr bool is_reply_token(std::string_view name) noexcept {
    return name.starts_with(kReplyTokenPrefix);
}

/**
 * @brief True iff any NAME record of @p body is a reply token: a chain that holds one names a
 *        reply endpoint, never a hop, so no path object learns it (RFC-0030 §8.7).
 *
 * A ragged body frays at a record whose declared length runs past the body's end, so there is no
 * record after the fray point to judge: every byte past it lies inside that one record's claim.
 * It answers for the whole records before the fray. A receiver that reads such a body as a `dst`
 * meets the same overrun in its own record walk (`packed_record_span`) and refuses the address
 * as malformed; it never reads the tail as a token, so a ragged chain cannot end a request in
 * one, and a chain the peer refuses is cleared by that refusal (§5.2).
 */
[[nodiscard]] inline bool holds_reply_token(std::span<const std::byte> body) noexcept {
    for (std::size_t at = 0; at < body.size();) {
        const std::size_t n = packed_record_span(body, at);
        if (n == 0) return false;
        const std::size_t len = static_cast<std::uint8_t>(body[at]);
        const std::string_view name(reinterpret_cast<const char*>(body.data() + at + 1),
                                    len == kPackedEscapeLen ? 0u : len);
        if (is_reply_token(name)) return true;
        at += n;
    }
    return false;
}

/**
 * @brief Where @p body's LAST record starts when it is a reply token, else `body.size()`.
 *
 * The one reader of "does this route end in a token" (RFC-0030 §9.2, RFC-0021 Amendment 4):
 * the requester's reply endpoint reads it to recognise a reply write, and a producer composing
 * an omitted `SUBSCRIBER` target strips exactly that one record. A ragged body answers
 * `body.size()`: nothing to strip.
 */
[[nodiscard]] inline std::size_t reply_token_at(std::span<const std::byte> body) noexcept {
    std::size_t last = body.size();
    for (std::size_t at = 0; at < body.size();) {
        const std::size_t n = packed_record_span(body, at);
        if (n == 0) return body.size();
        last = at;
        at += n;
    }
    if (last == body.size() || static_cast<std::uint8_t>(body[last]) == kPackedEscapeLen)
        return body.size();
    const std::size_t len = static_cast<std::uint8_t>(body[last]);
    const std::string_view name(reinterpret_cast<const char*>(body.data() + last + 1), len);
    return is_reply_token(name) ? last : body.size();
}

/** @brief True iff the record at @p at of @p body is the `len == 0` escape (RFC-0018 §8). */
[[nodiscard]] constexpr bool packed_record_is_escape(std::span<const std::byte> body,
                                                     std::size_t at) noexcept {
    return at < body.size() && static_cast<std::uint8_t>(body[at]) == kPackedEscapeLen;
}

/**
 * @brief The `kind` byte of the escape record at @p at, or `nullopt` when the bytes there are
 *        a literal segment or a ragged record.
 *
 * The kind is what an element is READ BY. A record's meaning never comes from its position in
 * the body — RFC-0027 §5.1 applies RFC-0024 amendment 2's ruling to path elements, and a
 * positional reading "breaks the moment any future RFC adds a second trailing child".
 */
[[nodiscard]] constexpr std::optional<std::uint8_t> packed_escape_kind(
    std::span<const std::byte> body, std::size_t at) noexcept {
    if (!packed_record_is_escape(body, at) || packed_record_span(body, at) == 0)
        return std::nullopt;
    return static_cast<std::uint8_t>(body[at + 1]);
}

/**
 * @brief The declared payload of the escape record at @p at, or `nullopt` when the bytes there
 *        are not a well-framed escape.
 *
 * An empty payload is a legal escape (`00 <kind> 00`) and answers an empty span, which is why
 * the "not an escape" answer is `nullopt` and not an empty span: the two are different facts and
 * a caller that conflates them reads a kind it never saw.
 */
[[nodiscard]] constexpr std::optional<std::span<const std::byte>> packed_escape_payload(
    std::span<const std::byte> body, std::size_t at) noexcept {
    if (!packed_record_is_escape(body, at)) return std::nullopt;
    const std::size_t span = packed_record_span(body, at);
    if (span == 0) return std::nullopt;
    return body.subspan(at + kPackedEscapeOverhead, span - kPackedEscapeOverhead);
}

/**
 * @brief Append one escape record — `00 <u8 kind> <u8 len> <payload>` (RFC-0018 §8).
 * @return False, appending NOTHING, when @p payload is longer than @ref kPackedSegMaxBytes,
 *         which the record's one-byte length field cannot express.
 *
 * Kind-agnostic on purpose: this writes the FRAMING, and the kind's own body rules belong to
 * whoever owns the kind (RFC-0029's PAIR is in `path_pair.hpp`).
 */
[[nodiscard]] inline bool emit_path_escape(std::vector<std::byte>& out, std::uint8_t kind,
                                           std::span<const std::byte> payload) {
    if (payload.size() > kPackedSegMaxBytes) return false;
    out.push_back(static_cast<std::byte>(kPackedEscapeLen));
    out.push_back(static_cast<std::byte>(kind));
    out.push_back(static_cast<std::byte>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return true;
}

/**
 * @brief Does @p body tile exactly into packed records that are ALL literal segments —
 *        the **canonical / key** context rule (RFC-0018 §5.4).
 *
 * An escape record answers false here, and that is the whole asymmetry with
 * `packed_record_span`: an element is not canonical bytes, so a `PATH` carrying one is
 * never a `path_lookup_key` and never a vertex-map key. Keeping canonical keys
 * pure-string is what preserves `key_view_t`'s byte-prefix-implies-ancestor invariant
 * unchanged, which is RFC-0018 falsifier 4.
 *
 * An EMPTY body is valid: it is the graph root (`/`), zero segments.
 */
[[nodiscard]] constexpr bool packed_path_valid_key(std::span<const std::byte> body) noexcept {
    std::size_t at = 0;
    while (at < body.size()) {
        const auto len = static_cast<std::uint8_t>(body[at]);
        if (len == kPackedEscapeLen) return false;  // escape: admissible in a frame, not a key
        if (at + 1 + len > body.size()) return false;
        at += 1 + len;
    }
    return true;
}

/**
 * @brief Append one packed segment record `[u8 len][bytes]` for @p seg.
 * @return False, appending NOTHING, when @p seg is empty (which would spell the escape) or
 *         longer than @ref kPackedSegMaxBytes (which the length field cannot express).
 */
[[nodiscard]] inline bool emit_path_segment(std::vector<std::byte>& out,
                                            std::span<const std::byte> seg) {
    if (seg.empty() || seg.size() > kPackedSegMaxBytes) return false;
    out.push_back(static_cast<std::byte>(seg.size()));
    out.insert(out.end(), seg.begin(), seg.end());
    return true;
}

/**
 * @brief Store one packed segment record `[u8 len][bytes]` for @p seg into @p out — the
 *        span form of @ref emit_path_segment, for a caller filling a block it sized itself
 *        (`child_registry_t`'s slot text, #1779).
 *
 * An EMPTY @p out only measures, so one walk both sizes and fills the block. The vector form
 * above does not delegate here on purpose: its body is inlined on the graph's key builders,
 * and re-shaping it re-partitions their inline budget (the `emit_header` precedent in
 * `tlv_emit.hpp`). The two are pinned equal by `net_plane_refusal_test`.
 *
 * @return The record's byte count (`1 + seg.size()`); `0`, storing NOTHING, when @p seg is
 *         empty or longer than @ref kPackedSegMaxBytes, or a non-empty @p out is too small.
 */
[[nodiscard]] inline std::size_t store_path_segment(std::span<std::byte> out,
                                                    std::string_view seg) noexcept {
    if (seg.empty() || seg.size() > kPackedSegMaxBytes) return 0;
    if (out.empty()) return 1 + seg.size();
    if (out.size() < 1 + seg.size()) return 0;
    out[0] = static_cast<std::byte>(seg.size());
    for (std::size_t i = 0; i < seg.size(); ++i) out[1 + i] = static_cast<std::byte>(seg[i]);
    return 1 + seg.size();
}

/** @brief Text overload of @ref emit_path_segment (no temporary buffer). */
[[nodiscard]] inline bool emit_path_segment(std::vector<std::byte>& out, std::string_view seg) {
    return emit_path_segment(out, std::span<const std::byte>(
                                      reinterpret_cast<const std::byte*>(seg.data()), seg.size()));
}

/**
 * @brief The same record appended to a core byte array (#1778). Reserve
 *        `seg.size() + 1` more first and the append cannot be refused, so a false return
 *        then means only what it means above: @p seg is not a legal segment.
 */
[[nodiscard]] inline bool emit_path_segment(mem::bytes_t& out,
                                            std::span<const std::byte> seg) noexcept {
    if (seg.empty() || seg.size() > kPackedSegMaxBytes) return false;
    const std::byte len{static_cast<std::uint8_t>(seg.size())};
    return out.append(&len, 1) && out.append(seg.data(), seg.size());
}

/** @brief Text overload of the core-array form. */
[[nodiscard]] inline bool emit_path_segment(mem::bytes_t& out, std::string_view seg) noexcept {
    return emit_path_segment(out, std::span<const std::byte>(
                                      reinterpret_cast<const std::byte*>(seg.data()), seg.size()));
}

/** @brief The escape record appended to a core byte array (#1781).
 *  @retval false @p payload is longer than @ref kPackedSegMaxBytes (nothing appended), or the
 *          source refused. */
[[nodiscard]] inline bool emit_path_escape(mem::bytes_t& out, std::uint8_t kind,
                                           std::span<const std::byte> payload) noexcept {
    if (payload.size() > kPackedSegMaxBytes) return false;
    const std::array<std::byte, 3> head{static_cast<std::byte>(kPackedEscapeLen),
                                        static_cast<std::byte>(kind),
                                        static_cast<std::byte>(payload.size())};
    return out.append(head.data(), head.size()) && out.append(payload.data(), payload.size());
}

}  // namespace tr::wire
