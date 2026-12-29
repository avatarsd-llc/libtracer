/**
 * @file
 * @brief The per-delivery arms' graph set-up, shared by `bench_publish_leg` on the host and
 *        delivery_arms.cpp on every target (#3185, #3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Every arm writes a 64 B VALUE to `/bench/publish`. A target-vertex arm delivers it to a local
 * vertex under `/bench` through the edge a wire `SUBSCRIBER{PATH}` makes, served by
 * `graph_t::dispatch_edge_target`. The edge is written into `:subscribers[]` under the caller
 * `peer`, so it stores a non-empty caller: an owner's edge carries the empty context, which the
 * gate admits before the lookup, and an ACL-on arm would then time no judge at all. One
 * inherited ALLOW of READ and WRITE for `peer` on `/bench` lets the subscribe and every delivery
 * pass; an arm turns enforcement on by installing the subject lookup, whose token is the
 * caller's own bytes (`session::caller_bytes`).
 *
 * The functions take the harness's value builder (@p own), because the host builds values on
 * the platform heap while the on-target arms build them over a bracketed block source.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "session_scene.hpp"

namespace tr::bench::delivery {

using bytes_t = tr::mem::bytes_t;

/** @brief Payload bytes, the reference point every host bench reports at. */
inline constexpr std::size_t kPayload = 64;

/** @brief The VALUE TLV every arm writes: @ref kPayload bytes of 0xAB, into @p out. */
[[nodiscard]] inline bool value_tlv(bytes_t& out) {
    return tr::bench::session::value_of(out, kPayload, 0xAB);
}

/** @brief Install one inherited ALLOW of READ and WRITE for `peer` on `/bench` (which must
 *         exist), its `:acl` value built by @p own. */
template <typename Own>
[[nodiscard]] bool grant_peer(tr::graph::graph_t& g, Own&& own) {
    using tr::graph::acl_right_t;
    const tr::graph::ace_t ace{.type = tr::graph::ace_type_t::ALLOW,
                               .flags = tr::graph::kAceInherit,
                               .subject = tr::graph::subject_of("peer"),
                               .access_mask = static_cast<std::uint32_t>(acl_right_t::READ) |
                                              static_cast<std::uint32_t>(acl_right_t::WRITE),
                               .expires_ns = 0};
    bytes_t acl(tr::mem::heap_source());
    if (!tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1), acl)) return false;
    return g.write(tr::graph::path_t("/bench:acl"), own(tr::mem::as_span(acl))).has_value();
}

/** @brief Make @p src deliver to the local vertex `/bench/<leaf>`, as the caller `peer`; the
 *         edge's value built by @p own. @return Whether the edge was admitted. */
template <typename Own>
[[nodiscard]] bool target_edge(tr::graph::graph_t& g, tr::graph::vertex_handle_t src,
                               std::string_view leaf, Own&& own) {
    bytes_t segs(tr::mem::heap_source());
    bytes_t path(tr::mem::heap_source());
    bytes_t sub(tr::mem::heap_source());
    const bool built =
        tr::wire::emit_path_segment(segs, "bench") && tr::wire::emit_path_segment(segs, leaf) &&
        tr::wire::emit_tlv(path, tr::wire::type_t::PATH, {}, tr::mem::as_span(segs)) &&
        tr::wire::emit_tlv(sub, tr::wire::type_t::SUBSCRIBER, {.pl = true}, tr::mem::as_span(path));
    if (!built) return false;
    const tr::graph::path_t field("/bench/publish:subscribers[]");
    return g.write(src, field.field(), tr::view::rope_t{own(tr::mem::as_span(sub))}, "peer")
        .has_value();
}

/** @brief Whether every vertex in @p sinks holds the very block @p src published last: proof
 *         the deliveries a row timed landed. */
template <typename Sinks>
[[nodiscard]] bool sinks_hold_last(const tr::graph::graph_t& g, tr::graph::vertex_handle_t src,
                                   const Sinks& sinks) {
    const auto last = g.read(src);
    if (!last) return false;
    for (const tr::graph::vertex_handle_t sink : sinks) {
        const auto got = g.read(sink);
        if (!got || got->get() != last->get()) return false;
    }
    return true;
}

}  // namespace tr::bench::delivery
