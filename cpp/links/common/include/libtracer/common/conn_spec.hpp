/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The ENCODER half of the connection-creation grammar, shipped next to the decoder that
 * consumes it (`transport_vertex_t::endpoint_write` / `config_reader_t`). Before this
 * header the library shipped only the decoder: every consumer that wanted to create a
 * connection — the production first-wiring step — hand-emitted the SPEC from
 * `wire::emit_tlv` / `wire::emit_name` and reached into `tr::detail::store_le` to encode
 * the port. Sixteen private near-copies existed, and they had already drifted: the
 * `tree_of_ropes` example's copy could not spell `kind` or `addr` at all, so the example
 * for "mount a transport" could not express the field that decides which MODULE the
 * connection mounts under.
 *
 * One encoder, one decoder, one grammar. This header adds no wire surface: it emits
 * exactly the bytes docs/modules/connection-config.md documents and `config_reader_t`
 * reads, and it is a builder for that existing grammar, not a change to it.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "libtracer/common/transport_vertex.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/tlv.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/view.hpp"

/**
 * @file
 * @brief `tr::net` connection-creation SPEC builder: @ref tr::net::conn_spec_t and the
 *        @ref tr::net::conn_spec one-liner.
 */

namespace tr::net {

/**
 * @brief Builds the creator-endpoint connection-creation SPEC — the ONE encoder of the
 *        grammar @ref transport_vertex_t decodes.
 *
 * The payload is `SPEC{ NAME "name" NAME <name>, NAME "config" SETTINGS{ pairs } }`, written
 * to the module's creator endpoint `/net/<module>/conn` (RFC-0014 §2, ADR-0027,
 * reference/05). `<name>` is the connection's leaf NAME; there is no `type` pair, because the
 * module segment in the path already fixes the transport and the role.
 *
 * The superseded `/net:children[]` spelling — which carried `type` (`"client"`/`"listener"`)
 * and a `role` override — was retired with its door at RFC-0014 S7, and so were the builder
 * members that emitted those two keys.
 *
 * **The config is built by APPENDING, in call order.** Each setter appends one
 * `(NAME key, value)` pair and returns `*this`, so a chain reads as the SETTINGS it emits
 * and a caller keeps byte-exact control of the order. The reader is order-independent
 * (@ref tr::wire::config_reader_t walks positional pairs and takes the last well-formed occurrence
 * of a key), so order is a byte-level property, not a semantic one. A builder on which no setter
 * ran emits **no `config` at all** — the config-less SPEC, which is the
 * @ref transport_vertex_t::provide_link spelling.
 *
 * **The module is the PATH, not a key.** There is no `module` key and this builder does not
 * invent one: the endpoint a SPEC is written to IS the module. A `kind` pair, when present,
 * must be one that module declares through @ref transport_vertex_t::register_module — a
 * `kind` the module does not declare is refused `SCHEMA_NOT_FOUND` rather than mounted
 * elsewhere (ADR-0073 §4). Omit `kind` when the module declares exactly one; a module
 * declared for two kinds needs one to disambiguate.
 *
 * **Universal vs kind-private keys.** The named setters cover exactly the universal keys
 * `transport_vertex_t` parses into @ref conn_settings_t. A transport kind's PRIVATE keys
 * (quic's `tls`/`insecure`, the tcp/ws servers' `peer_named`/`max_peers`, can's
 * bus identity) never land on that shared record — they are the kind factory's business — so
 * they are spelled through the generic @ref text / @ref u8 / @ref u16 / @ref u32 / @ref flag
 * pairs, whose names mirror @ref tr::wire::config_reader_t's accessors so the encode and decode
 * vocabularies cannot drift.
 *
 * @note Nothing here validates a key against a kind: an unknown key is legal on the wire
 *       (the reader ignores unknown pairs, forward-compat) and a misspelled one is
 *       therefore silent. That is the grammar's property, documented in
 *       docs/modules/connection-config.md; a builder cannot fix it without knowing every
 *       kind's vocabulary, which is exactly the coupling ADR-0043 §5 forbids.
 */
class conn_spec_t {
   public:
    /**
     * @brief Begin the RFC-0014 CREATOR-ENDPOINT SPEC naming the connection @p name — the
     *        payload written to `/net/<module>/conn`.
     *
     * The endpoint spelling carries `{ name, config }` and NO `type` and NO `role`: the module
     * in the path fixes both the transport and the role (RFC-0014 §1 — the role is positional).
     * Since S7 retired the `:children[]` door there is no other spelling.
     *
     * @param name The connection's leaf NAME — REQUIRED, and required by design (ADR-0073 §5):
     *             a creator-chosen name is what makes a retried create idempotent
     *             (`PATH_IN_USE` instead of a second connection). It becomes the last segment
     *             of the `/net/<module>/<name>` mount, so it must be a valid path segment;
     *             the endpoint runs `graph::valid_segment` on it before anything is built.
     *
     * @note It is encoded to bytes HERE, not stored: the builder holds two byte buffers and no
     *       `std::string`, so it never borrows a caller's storage (nothing to dangle) and a
     *       call site pays no string machinery for a control-plane payload.
     */
    explicit conn_spec_t(std::string_view name) {
        wire::emit_name(body_, "name");
        wire::emit_name(body_, name);
    }

    /** @brief `port` — VALUE u16; peer port on a DIAL, bind port on a LISTEN. */
    conn_spec_t& port(std::uint16_t value) { return u16("port", value); }

    /** @brief `kind` — NAME; the transport-factory selector AND the module selector. */
    conn_spec_t& kind(std::string_view value) { return text("kind", value); }

    /** @brief `addr` — NAME; the peer address (IPv4 dotted-quad) a DIAL connects to. */
    conn_spec_t& addr(std::string_view value) { return text("addr", value); }

    /** @brief `max_frame` — VALUE u32; the per-connection inbound frame cap, in bytes. */
    conn_spec_t& max_frame(std::uint32_t value) { return u32("max_frame", value); }

    /** @brief `backoff` — VALUE u32, in ms; the RFC-0014 §4 self-heal retry interval. */
    conn_spec_t& backoff_ms(std::uint32_t value) { return u32("backoff", value); }

    /** @brief `connect_timeout` — VALUE u32, in ms; parsed and handed to the kind's factory, and
     *         no send waits on it (RFC-0014 Amendment 5); #2304 makes it the attempt bound
     *         compared against the app's `now`. */
    conn_spec_t& connect_timeout_ms(std::uint32_t value) { return u32("connect_timeout", value); }

    /**
     * @brief Append an arbitrary NAME-valued pair — the kind-private escape hatch.
     *
     * The encode counterpart of `config_reader_t::name(key)`. Deliberately not called
     * `name`: this appends a config PAIR, whereas the connection's own NAME is a
     * constructor argument, and the two are one typo apart.
     */
    conn_spec_t& text(std::string_view key, std::string_view value) {
        wire::emit_name(cfg_, key);
        wire::emit_name(cfg_, value);
        return *this;
    }

    /** @brief Append an arbitrary VALUE u8 pair — see @ref text. */
    conn_spec_t& u8(std::string_view key, std::uint8_t value) {
        wire::emit_name(cfg_, key);
        wire::emit_value_le(cfg_, value);
        return *this;
    }

    /** @brief Append an arbitrary VALUE u16 pair — see @ref text. */
    conn_spec_t& u16(std::string_view key, std::uint16_t value) {
        wire::emit_name(cfg_, key);
        wire::emit_value_le(cfg_, value);
        return *this;
    }

    /** @brief Append an arbitrary VALUE u32 pair — see @ref text. */
    conn_spec_t& u32(std::string_view key, std::uint32_t value) {
        wire::emit_name(cfg_, key);
        wire::emit_value_le(cfg_, value);
        return *this;
    }

    /** @brief Append an arbitrary VALUE u64 pair — see @ref text. */
    conn_spec_t& u64(std::string_view key, std::uint64_t value) {
        wire::emit_name(cfg_, key);
        wire::emit_value_le(cfg_, value);
        return *this;
    }

    /** @brief Append a boolean pair — a VALUE u8 of 0 or 1 (`config_reader_t::flag`). */
    conn_spec_t& flag(std::string_view key, bool value) {
        return u8(key, static_cast<std::uint8_t>(value ? 1 : 0));
    }

    /**
     * @brief The SPEC as raw wire bytes.
     *
     * The `config` SETTINGS is emitted only when at least one setter ran — an untouched
     * builder yields `SPEC{name}`, the config-less spelling a staged link takes.
     */
    [[nodiscard]] std::vector<std::byte> bytes() const {
        // The core-array form plus one copy (#1781); empty when the heap refused.
        mem::bytes_t out(mem::heap_source());
        if (!bytes(out)) return {};
        return std::vector<std::byte>(out.begin(), out.end());
    }

    /**
     * @brief The SPEC's wire bytes appended to a core byte array (#1781) — the same bytes as
     *        the vector-returning @ref bytes, with nothing staged on the side.
     * @retval false The source refused; @p out may hold a partial SPEC, which the caller drops.
     */
    [[nodiscard]] bool bytes(mem::bytes_t& out) const noexcept {
        using wire::opt_t;
        using wire::type_t;
        constexpr std::string_view kConfig = "config";
        const bool has_cfg = !cfg_.empty();
        const std::size_t cfg_bytes =
            has_cfg ? wire::header_bytes(opt_t{}) + kConfig.size() +
                          wire::header_bytes(opt_t{.ll = cfg_.size() > 0xFFFFu}) + cfg_.size()
                    : 0;
        const std::size_t body = body_.size() + cfg_bytes;
        return wire::emit_header(out, type_t::SPEC, opt_t{.pl = true, .ll = body > 0xFFFFu},
                                 body) &&
               out.append(body_.data(), body_.size()) &&
               (!has_cfg || (wire::emit_name(out, kConfig) &&
                             wire::emit_tlv(out, type_t::SETTINGS, opt_t{.pl = true}, cfg_)));
    }

    /**
     * @brief The SPEC as an owned @ref tr::view::view_t, ready to `write` to
     *        `/net/<module>/conn`.
     *
     * @return An EMPTY view when the copy could not be allocated — the same
     *         degrade-don't-throw contract the rest of the control plane keeps
     *         (`view::over_bytes` is the seam). Writing an empty view fails the create; it
     *         never silently mounts a half-built connection. A caller that wants the
     *         allocation to come from an injected backend writes @ref bytes into its own array
     *         and calls `view::over_bytes(mem::as_span(out), backend)` instead (#793).
     */
    [[nodiscard]] view::view_t view() const {
        mem::bytes_t out(mem::heap_source());
        if (!bytes(out)) return view::view_t{};
        return view::over_bytes(mem::as_span(out)).value_or(view::view_t{});
    }

   private:
    std::vector<std::byte> body_; /**< @brief The SPEC body's fixed head — the `name` pair,
                                              encoded by the constructor. */
    std::vector<std::byte> cfg_;  /**< @brief The `config` SETTINGS body, appended in call
                                              order; empty = emit no `config` at all. */
};

/**
 * @brief The connection SPEC in one call — the shape nearly every call site wants.
 *
 * Equivalent to `conn_spec_t(name).port(port)` plus `.kind(kind)` and `.addr(addr)` when those
 * are non-empty; an empty @p kind or @p addr omits the key. For a kind-private key, a
 * config-less SPEC, or any other field, build a @ref conn_spec_t.
 *
 * There is no `role` argument and no `type` argument: both died with the `:children[]` door
 * at RFC-0014 S7. The endpoint this payload is written to says which module — and therefore
 * which transport and which role — the connection belongs to.
 *
 * @return An owned view of the SPEC bytes (empty on allocation failure — see
 *         @ref conn_spec_t::view).
 */
[[nodiscard]] inline view::view_t conn_spec(std::string_view name, std::uint16_t port,
                                            std::string_view kind = {},
                                            std::string_view addr = {}) {
    conn_spec_t spec(name);
    // Pair order is `kind`, `addr`, `port` — the order the `conn/create-via-spec` conformance
    // vector carries and the TypeScript `encodeConnSpec` emits. The reader is order-insensitive
    // (@ref tr::wire::config_reader_t walks positional pairs), so this is a byte-level agreement,
    // not a semantic one — but it is the agreement that lets one vector pin all three cores.
    if (!kind.empty()) spec.kind(kind);
    if (!addr.empty()) spec.addr(addr);
    spec.port(port);
    return spec.view();
}

/**
 * @brief The REMOVAL payload — a bare `NAME{ <name> }` — written to `/net/<module>/conn`.
 *
 * The other half of the creator endpoint's one control (RFC-0014 §2): create and remove
 * collapse onto the same vertex and are told apart by the written TLV's TYPE, so removal
 * needs no verb and no field, just the connection's leaf NAME. Writing this for a name that
 * does not resolve is a no-op success; writing it for the reserved endpoint name `conn` is
 * refused (`PERMISSION_DENIED`) — the endpoint cannot be made to remove itself.
 *
 * @return An owned view of the NAME bytes (empty on allocation failure — see
 *         @ref conn_spec_t::view).
 */
[[nodiscard]] inline view::view_t conn_remove(std::string_view name) {
    mem::bytes_t out(mem::heap_source());
    if (!wire::emit_name(out, name)) return view::view_t{};
    return view::over_bytes(mem::as_span(out)).value_or(view::view_t{});
}

}  // namespace tr::net
