/**
 * @file
 * @brief Ed25519 verify behind the crypto seam, under one acceptance policy for every backend
 *        (maintainer ruling 397, 2026-12-25, #1995).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A backend that verifies Ed25519 provides `B::ed25519_verify(public_key, message, signature)`:
 * libsodium's and OpenSSL's own verify, and on psa-crypto the vendored Monocypher, since mbedTLS
 * has none. Callers do not call it directly. They call @ref tr::net::noise::ed25519_verify, which
 * first applies the policy below and only then asks the backend. Backends differ on these edge
 * cases, so the policy is written once, here, and every backend then accepts exactly the same
 * signatures.
 *
 * The policy, RFC 8032 §5.1.7 strict plus a point rule, decided here and never by a backend:
 *
 * - `S` is below the group order `L`;
 * - `R` and `A` each decode canonically to a point of prime order, which refuses non-canonical
 *   encodings, encodings of no point, and small-order and mixed-order points (the check
 *   @ref tr::net::noise::ed25519_to_x25519 makes).
 *
 * What remains is the cofactorless equation `[S]B = R + [k]A` over well-formed values, which each
 * backend checks.
 */
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

#include "libtracer/noise/identity_key.hpp"
#include "libtracer/noise/security_noise_crypto.hpp"

namespace tr::net::noise {

/** @brief A crypto backend that can also verify an Ed25519 signature (RFC 8032). */
template <class B>
concept ed25519_backend =
    crypto_backend<B> && requires(const key32_t& public_key, std::span<const std::byte> message,
                                  std::span<const std::byte, 64> signature) {
        { B::ed25519_verify(public_key, message, signature) } -> std::same_as<bool>;
    };

namespace ed25519_policy {

/** @brief The group order `L`, little-endian (RFC 8032 §5.1). */
inline constexpr std::array<std::uint8_t, 32> kOrder = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10};

/** @brief True iff the scalar @p s, 32 bytes little-endian, is below `L`. */
[[nodiscard]] inline bool below_order(std::span<const std::byte, 32> s) noexcept {
    for (std::size_t i = 32; i-- > 0;) {
        const auto b = std::to_integer<std::uint8_t>(s[i]);
        if (b != kOrder[i]) return b < kOrder[i];
    }
    return false;
}

/**
 * @brief The shared acceptance policy (file comment) alone: whether @p public_key and
 *        @p signature may reach a backend's verify at all.
 *
 * `S` first, a byte compare. Then `R` and `A`, each through the RFC-0038 §6.2 decode and
 * subgroup check (@ref tr::net::noise::ed25519_to_x25519): a non-canonical encoding, a `y` with
 * no point, the neutral element, a small-order or a mixed-order point is refused. For `R` the
 * subgroup rule refuses nothing an honest signer makes: `[S]B - [k]A` has prime order when `A`
 * does, so a torsion component in `R` could never pass the equation anyway.
 */
[[nodiscard]] inline bool admits(const key32_t& public_key,
                                 std::span<const std::byte, 64> signature) noexcept {
    key32_t r{};
    for (std::size_t i = 0; i < r.size(); ++i) r[i] = signature[i];
    return below_order(signature.last<32>()) && ed25519_to_x25519(r).has_value() &&
           ed25519_to_x25519(public_key).has_value();
}

}  // namespace ed25519_policy

/**
 * @brief Verify @p signature over @p message under @p public_key (RFC 8032 Ed25519): the shared
 *        acceptance policy (@ref ed25519_policy::admits), then the backend's own verify.
 */
template <ed25519_backend B>
[[nodiscard]] bool ed25519_verify(const key32_t& public_key, std::span<const std::byte> message,
                                  std::span<const std::byte, 64> signature) {
    return ed25519_policy::admits(public_key, signature) &&
           B::ed25519_verify(public_key, message, signature);
}

}  // namespace tr::net::noise
