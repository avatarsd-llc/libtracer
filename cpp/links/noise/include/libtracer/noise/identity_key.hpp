/**
 * @file
 * @brief The node's Noise static key: its `:identity` ed25519 key in X25519 form (RFC-0038 §6.2),
 *        and the map that turns a peer's ed25519 key into the X25519 key a handshake proves.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * There is no second key pair. The private half is the clamped first half of SHA-512 of the
 * ed25519 seed, through the backend's `hash512`, so the derived scalar goes straight into a
 * backend key pair. The public half is RFC 7748 §4.1's birational map, `u = (1 + y) / (1 - y)`,
 * after three refusals that make every implementation agree on which keys are valid: a point that
 * does not decode, a point of small order, and a point outside the prime-order subgroup (a
 * mixed-order key). libsodium's `crypto_sign_ed25519_pk_to_curve25519` refuses the same keys,
 * and the `ed25519-to-x25519` conformance vector pins both halves and every refusal.
 *
 * The point checks run here on every backend, on public keys only, in plain variable-time field
 * arithmetic over 2^255 - 19 (sixteen 16-bit limbs, as TweetNaCl spells it): they are the one
 * acceptance policy (maintainer decision 2026-12-25, #3336). The map's arithmetic after them is
 * libsodium's on sodium and portable elsewhere. The vectors check that every backend refuses alike.
 * Comparisons of identities are made in X25519 form (RFC-0038 §6.2, "the sign of x is lost"): a
 * policy that holds an ed25519 key maps it here and compares the result with the handshake's remote
 * static key, never the other way.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

#include "libtracer/noise/security_noise_crypto.hpp"

#if defined(LIBTRACER_NOISE_CRYPTO_SODIUM)
#include <sodium.h>
#endif

namespace tr::net::noise {

namespace ed25519_detail {

/** @brief A field element mod 2^255 - 19: sixteen signed limbs of 16 bits each. */
using fe_t = std::array<std::int64_t, 16>;

/** @brief Carry each limb into the next, folding the top carry back times 38. */
inline void carry(fe_t& o) noexcept {
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] += std::int64_t{1} << 16;
        const std::int64_t c = o[i] >> 16;
        o[(i + 1) * static_cast<std::size_t>(i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c * (std::int64_t{1} << 16);
    }
}

/** @brief `a + b`. */
[[nodiscard]] inline fe_t add(const fe_t& a, const fe_t& b) noexcept {
    fe_t o{};
    for (std::size_t i = 0; i < 16; ++i) o[i] = a[i] + b[i];
    return o;
}

/** @brief `a - b`. */
[[nodiscard]] inline fe_t sub(const fe_t& a, const fe_t& b) noexcept {
    fe_t o{};
    for (std::size_t i = 0; i < 16; ++i) o[i] = a[i] - b[i];
    return o;
}

/** @brief `a * b`. */
[[nodiscard]] inline fe_t mul(const fe_t& a, const fe_t& b) noexcept {
    std::array<std::int64_t, 31> t{};
    for (std::size_t i = 0; i < 16; ++i)
        for (std::size_t j = 0; j < 16; ++j) t[i + j] += a[i] * b[j];
    for (std::size_t i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
    fe_t o{};
    for (std::size_t i = 0; i < 16; ++i) o[i] = t[i];
    carry(o);
    carry(o);
    return o;
}

/** @brief `a` to the power `2^k - c` by square-and-multiply, skipping the multiply at the bit
 *         positions in @p skip: the shared ladder of the inverse and of `(p - 5) / 8`. */
[[nodiscard]] inline fe_t pow_ladder(const fe_t& a, int top, int skip1, int skip2) noexcept {
    fe_t c = a;
    for (int i = top; i >= 0; --i) {
        c = mul(c, c);
        if (i != skip1 && i != skip2) c = mul(c, a);
    }
    return c;
}

/** @brief `a^(p - 2)`, the inverse. */
[[nodiscard]] inline fe_t inv(const fe_t& a) noexcept { return pow_ladder(a, 253, 2, 4); }

/** @brief `a^((p - 5) / 8)`, the square-root exponent. */
[[nodiscard]] inline fe_t pow2523(const fe_t& a) noexcept { return pow_ladder(a, 250, 1, 1); }

/** @brief The canonical 32-byte little-endian encoding of @p n, fully reduced. */
[[nodiscard]] inline key32_t pack(const fe_t& n) noexcept {
    fe_t t = n;
    carry(t);
    carry(t);
    carry(t);
    for (int j = 0; j < 2; ++j) {
        fe_t m{};
        m[0] = t[0] - 0xffed;
        for (std::size_t i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        const bool borrow = ((m[15] >> 16) & 1) != 0;
        m[14] &= 0xffff;
        if (!borrow) t = m;
    }
    key32_t o{};
    for (std::size_t i = 0; i < 16; ++i) {
        o[2 * i] = static_cast<std::byte>(t[i] & 0xff);
        o[2 * i + 1] = static_cast<std::byte>((t[i] >> 8) & 0xff);
    }
    return o;
}

/** @brief The element @p b encodes, its top bit ignored. */
[[nodiscard]] inline fe_t unpack(const key32_t& b) noexcept {
    fe_t o{};
    for (std::size_t i = 0; i < 16; ++i)
        o[i] = std::to_integer<std::int64_t>(b[2 * i]) +
               (std::to_integer<std::int64_t>(b[2 * i + 1]) << 8);
    o[15] &= 0x7fff;
    return o;
}

/** @brief Whether two elements are equal, compared in canonical form. */
[[nodiscard]] inline bool equal(const fe_t& a, const fe_t& b) noexcept {
    return pack(a) == pack(b);
}

/** @brief `d = -121665 / 121666`, the curve constant. */
inline constexpr fe_t kD = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                            0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
/** @brief `2 * d`. */
inline constexpr fe_t kD2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
                             0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
/** @brief `sqrt(-1)`. */
inline constexpr fe_t kSqrtM1 = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                                 0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};
/** @brief The group order `L = 2^252 + 27742317777372353535851937790883648493`, little-endian. */
inline constexpr std::array<std::uint8_t, 32> kOrder = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10};

/** @brief A point in extended coordinates `(X : Y : Z : T)`, `x = X/Z`, `y = Y/Z`, `xy = T/Z`. */
using point_t = std::array<fe_t, 4>;

/** @brief `p + q`, the unified addition of a twisted Edwards curve with `a = -1` (it doubles). */
[[nodiscard]] inline point_t padd(const point_t& p, const point_t& q) noexcept {
    const fe_t a = mul(sub(p[1], p[0]), sub(q[1], q[0]));
    const fe_t b = mul(add(p[0], p[1]), add(q[0], q[1]));
    const fe_t c = mul(mul(p[3], q[3]), kD2);
    fe_t d = mul(p[2], q[2]);
    d = add(d, d);
    const fe_t e = sub(b, a);
    const fe_t f = sub(d, c);
    const fe_t g = add(d, c);
    const fe_t h = add(b, a);
    return {mul(e, f), mul(h, g), mul(g, f), mul(e, h)};
}

/** @brief Whether @p p is the neutral element `(0, 1)`. */
[[nodiscard]] inline bool neutral(const point_t& p) noexcept {
    return pack(p[0]) == key32_t{} && equal(p[1], p[2]);
}

/** @brief `[n] p` for the little-endian scalar @p n, variable time (public points only). */
[[nodiscard]] inline point_t pmul(const point_t& p, std::span<const std::uint8_t, 32> n) noexcept {
    point_t r = {fe_t{}, fe_t{1}, fe_t{1}, fe_t{}};
    for (int i = 255; i >= 0; --i) {
        r = padd(r, r);
        if (((n[static_cast<std::size_t>(i / 8)] >> (i % 8)) & 1U) != 0) r = padd(r, p);
    }
    return r;
}

}  // namespace ed25519_detail

/**
 * @brief The X25519 public key of the ed25519 public key @p a (RFC-0038 §6.2, steps 1 to 5).
 *
 * The checks are the policy, identical on every backend (maintainer decision 2026-12-25, #3336):
 * they run here, portably, first. Only the conversion's arithmetic is the backend's: libsodium's
 * `crypto_sign_ed25519_pk_to_curve25519` on a sodium build (its own checks then run as an extra),
 * the portable map elsewhere. On psa the vendored Monocypher's map was measured and dropped: the
 * ESP32-C6 image was the same size either way (maintainer decision 2026-12-25, #3336).
 *
 * @return The 32-byte `u`, fully reduced; nothing when @p a does not decode (a `y` at or above
 *         `p`, no `x`, or `x = 0` with the sign bit set), has small order, or lies outside the
 *         prime-order subgroup.
 */
[[nodiscard]] inline std::optional<key32_t> ed25519_to_x25519(const key32_t& a) noexcept {
    namespace d = ed25519_detail;
    const d::fe_t one{1};
    const d::fe_t y = d::unpack(a);
    key32_t canonical = a;
    canonical[31] &= std::byte{0x7f};
    if (d::pack(y) != canonical) return std::nullopt;  // y >= p
    // x^2 = (y^2 - 1) / (d y^2 + 1): x = u v^3 (u v^7)^((p - 5) / 8), then the root check.
    const d::fe_t y2 = d::mul(y, y);
    const d::fe_t u = d::sub(y2, one);
    const d::fe_t v = d::add(d::mul(y2, d::kD), one);
    const d::fe_t v3 = d::mul(d::mul(v, v), v);
    const d::fe_t v7 = d::mul(d::mul(v3, v3), v);
    d::fe_t x = d::mul(d::mul(u, v3), d::pow2523(d::mul(u, v7)));
    if (!d::equal(d::mul(d::mul(x, x), v), u)) x = d::mul(x, d::kSqrtM1);
    if (!d::equal(d::mul(d::mul(x, x), v), u)) return std::nullopt;  // no square root
    const bool sign = (std::to_integer<unsigned>(a[31]) >> 7) != 0;
    const key32_t xb = d::pack(x);
    if (xb == key32_t{} && sign) return std::nullopt;
    if (((std::to_integer<unsigned>(xb[0]) & 1U) != 0) != sign) x = d::sub(d::fe_t{}, x);
    const d::point_t p = {x, y, one, d::mul(x, y)};
    const d::point_t p2 = d::padd(p, p);
    const d::point_t p4 = d::padd(p2, p2);
    if (d::neutral(d::padd(p4, p4))) return std::nullopt;         // [8]P is neutral: small order
    if (!d::neutral(d::pmul(p, d::kOrder))) return std::nullopt;  // mixed order
#if defined(LIBTRACER_NOISE_CRYPTO_SODIUM)
    // libsodium's own checks run as an extra; the policy is the checks above.
    key32_t out{};
    if (crypto_sign_ed25519_pk_to_curve25519(reinterpret_cast<unsigned char*>(out.data()),
                                             reinterpret_cast<const unsigned char*>(a.data())) != 0)
        return std::nullopt;
    return out;
#else
    return d::pack(d::mul(d::add(one, y), d::inv(d::sub(one, y))));
#endif
}

/**
 * @brief The node's Noise static key pair, and the credential it presents in a handshake
 *        (RFC-0038 §6.2, §6.5): one per node, shared by every Noise link it builds, built once
 *        by the application and outliving those links.
 *
 * The secret lives in the backend's key pair only. A browser-style client installs a bare
 * X25519 key pair with @ref install_x25519; a device installs its ed25519 identity with
 * @ref install_ed25519, which checks once that the two halves agree.
 *
 * @tparam B The crypto backend.
 */
template <crypto_backend B>
class node_key_t {
   public:
    node_key_t() = default;
    node_key_t(const node_key_t&) = delete;
    node_key_t& operator=(const node_key_t&) = delete;

    /**
     * @brief Install the ed25519 identity whose seed is @p seed and public key @p ed_public.
     * @return False, with nothing installed, when the backend fails, @p ed_public does not map
     *         (@ref ed25519_to_x25519), or `X25519(sk, 9)` differs from the mapped public key:
     *         the seed and the public key are not one identity.
     */
    [[nodiscard]] bool install_ed25519(const key32_t& seed, const key32_t& ed_public) {
        std::array<std::byte, 64> h{};
        key32_t sk{};
        key32_t pub{};
        const std::optional<key32_t> mapped = ed25519_to_x25519(ed_public);
        bool ok = mapped.has_value() && B::hash512(seed, h);
        std::memcpy(sk.data(), h.data(), sk.size());
        sk[0] &= std::byte{0xF8};
        sk[31] = (sk[31] & std::byte{0x7F}) | std::byte{0x40};
        ok = ok && key_.set(sk, pub) && pub == *mapped;
        wipe(h);
        wipe(sk);
        public_ = ok ? pub : key32_t{};
        installed_ = ok;
        return ok;
    }

    /**
     * @brief Install a bare X25519 key pair (a client's generated key, RFC-0038 §6.2).
     * @return False, with nothing installed, when the backend refuses the key.
     */
    [[nodiscard]] bool install_x25519(const key32_t& priv) {
        key32_t pub{};
        installed_ = key_.set(priv, pub);
        public_ = installed_ ? pub : key32_t{};
        return installed_;
    }

    /**
     * @brief Set the credential presented in every handshake that carries this key (RFC-0038
     *        §6.5): opaque, 0 to 512 bytes, borrowed for the key's life.
     * @return False, with the credential unchanged, when it is above 512 bytes.
     */
    [[nodiscard]] bool set_credential(std::span<const std::byte> cred) noexcept {
        if (cred.size() > kMaxCredentialBytes) return false;
        cred_ = cred;
        return true;
    }

    /** @brief Whether a key is installed. */
    [[nodiscard]] bool installed() const noexcept { return installed_; }
    /** @brief The X25519 public key. */
    [[nodiscard]] const key32_t& public_key() const noexcept { return public_; }
    /** @brief The credential presented in a handshake; empty when none. */
    [[nodiscard]] std::span<const std::byte> credential() const noexcept { return cred_; }
    /** @brief X25519 of this key with @p peer (the `es`, `se` and `ss` tokens). */
    [[nodiscard]] bool agree(const key32_t& peer, key32_t& out) const {
        return installed_ && key_.agree(peer, out);
    }

    /** @brief The largest credential on the wire (RFC-0038 §6.5). */
    static constexpr std::size_t kMaxCredentialBytes = 512;

   private:
    typename B::dh_key_t key_{};        /**< @brief The key pair, in the backend. */
    key32_t public_{};                  /**< @brief Its public key. */
    std::span<const std::byte> cred_{}; /**< @brief The credential, borrowed. */
    bool installed_ = false;            /**< @brief A key is installed. */
};

}  // namespace tr::net::noise
