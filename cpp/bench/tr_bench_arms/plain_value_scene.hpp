/**
 * @file
 * @brief The plain-value read arms' operations (#3286), shared by `bench_plain_value` on the host
 *        and plain_value_arms.cpp on every target (#3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * One read takes the payload of one trailer-less `VALUE` TLV held in a stable buffer, the way
 * an application's write handler reads the value it was handed: through
 * `wire::tlv_node_t::over` (the grammar walk with its inline slots) or through
 * `wire::plain_value_payload` (the grammar's one header parse). Both are `noinline`, so a
 * profile attributes each read to one function.
 */
#pragma once

#include <cstddef>
#include <span>

#include "libtracer/core/frame.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/tlv_emit.hpp"

namespace tr::bench::plain_value {

/** @brief A frame's bytes. */
using bytes_view = std::span<const std::byte>;

/** @brief The `over` arm: validate the frame as a node, then take its payload. */
[[nodiscard, gnu::noinline]] inline bytes_view via_over(bytes_view in) {
    const auto node = tr::wire::tlv_node_t::over(in);
    return node ? node->payload() : bytes_view{};
}

/** @brief The accessor arm. */
[[nodiscard, gnu::noinline]] inline bytes_view via_accessor(bytes_view in) {
    const auto p = tr::wire::plain_value_payload(in);
    return p ? *p : bytes_view{};
}

/** @brief A trailer-less VALUE TLV of @p payload bytes of 0xAB into @p out. */
[[nodiscard]] inline bool value_frame(tr::mem::bytes_t& out, std::size_t payload) {
    tr::mem::bytes_t body(tr::mem::heap_source());
    if (!body.resize_for_overwrite(payload)) return false;
    for (std::size_t i = 0; i < payload; ++i) body.data()[i] = std::byte{0xAB};
    return tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, {}, tr::mem::as_span(body));
}

/** @brief Whether @p got is @p frame's own payload of @p payload bytes (the arms' check). */
[[nodiscard]] inline bool reads_payload(bytes_view frame, bytes_view got, std::size_t payload) {
    return got.size() == payload && got.data() == frame.data() + (frame.size() - payload);
}

}  // namespace tr::bench::plain_value
