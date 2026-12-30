/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * config_reader — typed accessors over a positional NAME-key / typed-value PAIR container.
 * The pair walk was copied verbatim by all SIX transport-side consumers of a connection
 * config — transport_vertex's universal keys, the tcp / ws / can factories, and the quic
 * and webtransport factories' TLS keys — and this is their one home. Each factory still
 * reads ONLY its own keys from the raw config TLV it receives (ADR-0043 §5 leanness:
 * kind-private keys never land in the shared conn_settings_t) — what is shared is the
 * walk, not the vocabulary.
 *
 * The type lives in `tr::wire` (#985): it walks a `wire::tlv_node_t`'s children in place
 * (#1829), and the L4
 * readers of the same grammar — `graph_t::create_child` (the creation SPEC) and
 * `parse_subscriber_tlv` (the SUBSCRIBER QoS SETTINGS) — may not depend on `tr::net`
 * (dependencies point up the layers only). Before the hoist those two carried the
 * pair-consuming RULE (#927) as hand-written copies with a comment pointing here, which is
 * exactly the duplication that let #927 survive in six places and then in a seventh. The
 * transport plane names it `wire::config_reader_t`; it has no second spelling. `graph::parse_acl`
 * still carries its own walk on purpose, as of #906, under the OPPOSITE unknown-key ruling (reject,
 * not ignore): same mechanics, different disposition, because an ACL is a security document and a
 * connection config is not (#995: security readers reject duplicates; plain NAME-field readers are
 * pair-consuming + last-wins).
 */
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/frame.hpp"

/**
 * @file
 * @brief The pair-consuming NAME-key / typed-value walk: `wire::config_reader_t`.
 */

namespace tr::wire {

/**
 * @brief Typed accessors over a positional-pair TLV's children — a SPEC `config`
 *        SETTINGS, a SUBSCRIBER QoS SETTINGS, or the creation-SPEC envelope itself.
 *
 * The layout is positional NAME-key / value pairs: a `NAME` child carrying the key
 * string, immediately followed by the value child — a `NAME` for string values, a
 * `VALUE` for integers/flags, or a nested `SETTINGS` for a module namespace.
 * Unknown keys are ignored (forward-compat), a key whose value child has the wrong
 * type (or a `VALUE` payload that is not EXACTLY the accessor's width — a u32
 * asked of a 2-byte payload is absent, not zero-extended, #928) is ignored too,
 * and when a key appears more than once the LAST well-formed occurrence wins.
 *
 * The walk is **pair-consuming**: it advances a whole pair at a time, so an
 * unknown key is skipped together with its value and no value child can ever be
 * re-read as a key (#927). Forward-compat tolerance is deliberate here, and is
 * the OPPOSITE ruling from the `graph::parse_acl` walk (#906), which is to
 * REJECT an unknown key: config is where a newer peer legitimately sends more
 * than a receiver understands, whereas an ACL is a security document in which a
 * silently dropped attribute widens access.
 *
 * @note The returned string_views, spans and nodes (and the reader itself) borrow the
 *       frame bytes the node was validated over (@ref tlv_node_t::over) — use them while
 *       those bytes are alive. The reader walks the children in place and allocates nothing
 *       (#1829).
 */
class config_reader_t {
   public:
    /**
     * @brief Construct over @p config's children.
     *
     * @param config The validated pair-container node; nullptr = no config (every
     *               accessor returns nullopt). The node is copied (it is two words of
     *               borrowed bytes); the bytes it borrows must outlive the reader.
     */
    explicit config_reader_t(const tlv_node_t* config) noexcept {
        if (config != nullptr) config_ = *config;
    }

    /** @brief The string value of @p key (a `NAME` value child), if present. */
    [[nodiscard]] std::optional<std::string_view> name(std::string_view key) const noexcept {
        const std::optional<tlv_node_t> val = find(key, type_t::NAME);
        if (!val) return std::nullopt;
        return detail::as_string_view(val->payload());
    }

    /**
     * @brief Whether @p key appears as a key in any well-paired position, whatever
     *        its value's type or width.
     *
     * The presence test for a key a reader must REFUSE rather than skip (a retired
     * key whose silent omission would change behaviour): unlike the typed
     * accessors, a value of the wrong type still counts. Same pair-consuming walk
     * as find(), so a value child spelling @p key is never mistaken for it.
     */
    [[nodiscard]] bool has(std::string_view key) const noexcept {
        bool seen = false;
        walk_pairs([&](const tlv_node_t& k, const tlv_node_t&) noexcept {
            seen = seen || detail::as_string_view(k.payload()) == key;
        });
        return seen;
    }

    /**
     * @brief The raw payload bytes of @p key (a `NAME` value child), if present.
     *
     * The byte-span twin of name() for a value that is a wire segment rather than
     * text — `graph_t::create_child` reads the creation SPEC's "name" this way,
     * because the child name is appended to the parent's key verbatim.
     */
    [[nodiscard]] std::optional<std::span<const std::byte>> name_bytes(
        std::string_view key) const noexcept {
        const std::optional<tlv_node_t> val = find(key, type_t::NAME);
        if (!val) return std::nullopt;
        return val->payload();
    }

    /**
     * @brief The nested `SETTINGS` value child of @p key, or nullopt.
     *
     * A module namespace ("config" in the creation SPEC, a per-transport block in a
     * connection config). A node over the same borrowed bytes, same as every accessor.
     */
    [[nodiscard]] std::optional<tlv_node_t> settings(std::string_view key) const noexcept {
        return find(key, type_t::SETTINGS);
    }

    /** @brief The u8 value of @p key (a 1-byte `VALUE` child), if present. */
    [[nodiscard]] std::optional<std::uint8_t> u8(std::string_view key) const noexcept {
        return value_as<std::uint8_t>(key);
    }

    /** @brief The u16 value of @p key (a 2-byte `VALUE` child), if present. */
    [[nodiscard]] std::optional<std::uint16_t> u16(std::string_view key) const noexcept {
        return value_as<std::uint16_t>(key);
    }

    /** @brief The u32 value of @p key (a 4-byte `VALUE` child), if present. */
    [[nodiscard]] std::optional<std::uint32_t> u32(std::string_view key) const noexcept {
        return value_as<std::uint32_t>(key);
    }

    /** @brief The u64 value of @p key (an 8-byte `VALUE` child), if present. */
    [[nodiscard]] std::optional<std::uint64_t> u64(std::string_view key) const noexcept {
        return value_as<std::uint64_t>(key);
    }

    /** @brief The boolean value of @p key: a 1-byte `VALUE` child read as
     *         u8, nonzero = true. */
    [[nodiscard]] std::optional<bool> flag(std::string_view key) const noexcept {
        const std::optional<std::uint8_t> v = u8(key);
        if (!v) return std::nullopt;
        return *v != 0;
    }

   private:
    /** @brief Decode @p key's exactly-`sizeof(T)`-byte `VALUE` payload little-endian as @p T. */
    template <class T>
    [[nodiscard]] std::optional<T> value_as(std::string_view key) const noexcept {
        const std::optional<tlv_node_t> val = find(key, type_t::VALUE, sizeof(T));
        if (!val) return std::nullopt;
        return detail::load_le<T>(val->payload());
    }

    /**
     * @brief Call @p fn on each well-paired `(NAME key, value)` child pair, in wire order.
     *
     * **Pair-consuming** (#927): the walk takes two children at a time, so a value child is
     * never re-read as the next position's key. A key slot that is not a `NAME` loses the
     * pairing and ends the walk; a trailing unpaired key is ignored.
     */
    template <class Fn>
    void walk_pairs(Fn&& fn) const noexcept {
        if (!config_) return;
        const tlv_children_t ch = config_->children();
        for (auto it = ch.begin(); it != ch.end();) {
            const tlv_node_t k = *it;
            if (++it == ch.end()) return;  // trailing unpaired key
            if (k.type() != type_t::NAME) return;
            const tlv_node_t v = *it;
            ++it;
            fn(k, v);
        }
    }

    /**
     * @brief The last well-formed value child for @p key, or nullopt.
     *
     * **Pair-consuming** (#927): the walk steps two children at a time over
     * `(NAME key, value)` pairs and advances past the value it consumed, so a
     * value child is never re-read as the next position's key. An unknown key
     * is skipped as a WHOLE pair — which is exactly what lets forward-compat
     * tolerance coexist with positional pairing. The every-offset scan this
     * replaces made the grammar ambiguous: a pair whose string value textually
     * equalled a known key (`link_hint = "addr"`) silently bound the FOLLOWING
     * child as that key's value, and last-match-wins then overrode a legitimate
     * earlier occurrence.
     *
     * Within the matching pairs: a value child of the wrong type is ignored and
     * does not clobber an earlier well-formed occurrence, and the last
     * well-formed occurrence wins. A `VALUE` payload whose size is not exactly
     * @p value_width is ignored the same way (#928): `detail::load_le` is
     * width-tolerant by design (the wire deliberately emits variable-width
     * ints), so without this check a 2-byte payload read as u32 silently
     * zero-extends and a 4-byte payload read as u16 silently drops its high
     * bytes — a config the sender never wrote. The strictness is SCOPED to
     * `config_reader_t`; the codebase-wide VALUE-decode convention is decided
     * once alongside #906 (`parse_acl`, strict) and #927. The old
     * empty-payload rejection is this check's trivial case.
     *
     * @param value_width Required `VALUE` payload size in bytes; ignored for a
     *                    non-`VALUE` @p value_type.
     *
     * A child that is not a `NAME` where a key belongs desynchronizes the pair
     * stream, and the walk stops there rather than guessing a resync —
     * resynchronizing on every offset is the defect above. A trailing unpaired
     * key is ignored.
     */
    [[nodiscard]] std::optional<tlv_node_t> find(std::string_view key, type_t value_type,
                                                 std::size_t value_width = 0) const noexcept {
        std::optional<tlv_node_t> found;
        walk_pairs([&](const tlv_node_t& k, const tlv_node_t& val) noexcept {
            // Not our key: skip the whole pair, value slot included (forward-compat).
            if (detail::as_string_view(k.payload()) != key) return;
            if (val.type() != value_type) return;
            if (value_type == type_t::VALUE && val.payload().size() != value_width) return;
            found = val;
        });
        return found;
    }

    std::optional<tlv_node_t> config_; /**< @brief The pair-container node; empty = none. */
};

}  // namespace tr::wire
