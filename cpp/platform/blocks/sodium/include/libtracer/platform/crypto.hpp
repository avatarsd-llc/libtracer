/**
 * @file
 * @brief The libsodium crypto backend of the Noise link (#2072): `LIBTRACER_NOISE_CRYPTO=sodium`.
 *
 * The sodium block's `crypto` seam (#3253): a build that selects this backend puts this
 * block's folder on the include path, and `libtracer/platform/crypto.hpp` resolves here.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Meets @ref tr::net::noise::crypto_backend over libsodium's stateless calls on caller
 * memory: a cipher is its 32-byte key, a key pair its private scalar, and HKDF is built over
 * the incremental `crypto_hash_sha256` with the shared stack HMAC (1.0.18, the version Ubuntu
 * 24.04 ships, has no HKDF call). Nothing allocates, in the handshake or per frame.
 */
#pragma once

#include <sodium.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "libtracer/noise/security_noise_crypto.hpp"

namespace tr::net::noise {

/** @brief libsodium: stateless calls, keys held in the backend's own objects. */
struct sodium_crypto_t {
    /** @brief The backend's name in reports. */
    static constexpr const char* kName = "sodium";

    /** @brief `sodium_init`; idempotent, false only if the library cannot run here. */
    [[nodiscard]] static bool init() { return sodium_init() >= 0; }

    /** @brief SHA-256 of `a || b`, on a stack state. */
    [[nodiscard]] static bool hash(std::span<const std::byte> a, std::span<const std::byte> b,
                                   key32_t& out) {
        crypto_hash_sha256_state st;
        const bool ok =
            crypto_hash_sha256_init(&st) == 0 &&
            crypto_hash_sha256_update(&st, reinterpret_cast<const unsigned char*>(a.data()),
                                      a.size()) == 0 &&
            crypto_hash_sha256_update(&st, reinterpret_cast<const unsigned char*>(b.data()),
                                      b.size()) == 0 &&
            crypto_hash_sha256_final(&st, reinterpret_cast<unsigned char*>(out.data())) == 0;
        sodium_memzero(&st, sizeof(st));
        return ok;
    }

    /** @brief SHA-512 of @p in. */
    [[nodiscard]] static bool hash512(std::span<const std::byte> in,
                                      std::array<std::byte, 64>& out) {
        return crypto_hash_sha512(reinterpret_cast<unsigned char*>(out.data()),
                                  reinterpret_cast<const unsigned char*>(in.data()),
                                  in.size()) == 0;
    }

    /**
     * @brief libsodium's Ed25519 verify (RFC 8032). Call it through `noise::ed25519_verify`,
     *        which applies the shared acceptance policy first (`libtracer/noise/ed25519.hpp`).
     */
    [[nodiscard]] static bool ed25519_verify(const key32_t& public_key,
                                             std::span<const std::byte> message,
                                             std::span<const std::byte, 64> signature) {
        return crypto_sign_verify_detached(
                   reinterpret_cast<const unsigned char*>(signature.data()),
                   reinterpret_cast<const unsigned char*>(message.data()), message.size(),
                   reinterpret_cast<const unsigned char*>(public_key.data())) == 0;
    }

    /** @brief Noise HKDF over @ref hash, through the shared stack HMAC. */
    [[nodiscard]] static bool hkdf(const key32_t& ck, std::span<const std::byte> ikm,
                                   std::span<std::byte> out) {
        return hkdf_from_hmac([](const key32_t& k, std::span<const std::byte> d,
                                 key32_t& o) { return hmac_sha256(&hash, k, d, o); },
                              ck, ikm, out);
    }

    /** @brief An X25519 key pair: the private scalar. */
    struct dh_key_t {
        dh_key_t() = default;
        dh_key_t(const dh_key_t&) = delete;
        dh_key_t& operator=(const dh_key_t&) = delete;
        ~dh_key_t() { sodium_memzero(priv_.data(), priv_.size()); }

        /** @brief Take @p priv as the private key and compute its public key. */
        [[nodiscard]] bool set(const key32_t& priv, key32_t& pub) {
            priv_ = priv;
            return crypto_scalarmult_base(reinterpret_cast<unsigned char*>(pub.data()),
                                          reinterpret_cast<const unsigned char*>(priv_.data())) ==
                   0;
        }

        /** @brief Wipe the private key: the pair holds nothing until the next @ref set. */
        void clear() noexcept { sodium_memzero(priv_.data(), priv_.size()); }

        /** @brief X25519 with @p peer; libsodium refuses an all-zero result itself. */
        [[nodiscard]] bool agree(const key32_t& peer, key32_t& out) const {
            return crypto_scalarmult(reinterpret_cast<unsigned char*>(out.data()),
                                     reinterpret_cast<const unsigned char*>(priv_.data()),
                                     reinterpret_cast<const unsigned char*>(peer.data())) == 0;
        }

       private:
        key32_t priv_{}; /**< @brief The private scalar (clamped by the library on use). */
    };

    /** @brief A ChaCha20-Poly1305 (IETF) cipher: its key. */
    struct aead_t {
        aead_t() = default;
        aead_t(const aead_t&) = delete;
        aead_t& operator=(const aead_t&) = delete;
        ~aead_t() { sodium_memzero(key_.data(), key_.size()); }

        /** @brief Store the key. */
        [[nodiscard]] bool set_key(const key32_t& k) {
            key_ = k;
            return true;
        }

        /** @brief Wipe the key. */
        void clear() { sodium_memzero(key_.data(), key_.size()); }

        /** @brief Exchange keys with @p other: a key moves without being copied anew. */
        void swap(aead_t& other) noexcept { std::swap(key_, other.key_); }

        /** @brief Seal @p pt under nonce @p n; @p out takes `pt.size() + kTagLen` bytes. */
        [[nodiscard]] bool seal(std::uint64_t n, std::span<const std::byte> ad,
                                std::span<const std::byte> pt, std::byte* out) {
            const auto nonce = chachapoly_nonce(n);
            unsigned long long len = 0;
            return crypto_aead_chacha20poly1305_ietf_encrypt(
                       reinterpret_cast<unsigned char*>(out), &len,
                       reinterpret_cast<const unsigned char*>(pt.data()), pt.size(),
                       reinterpret_cast<const unsigned char*>(ad.data()), ad.size(), nullptr,
                       reinterpret_cast<const unsigned char*>(nonce.data()),
                       reinterpret_cast<const unsigned char*>(key_.data())) == 0;
        }

        /** @brief Open @p ct under nonce @p n into @p out; false on a bad tag. */
        [[nodiscard]] bool open(std::uint64_t n, std::span<const std::byte> ad,
                                std::span<const std::byte> ct, std::byte* out) {
            const auto nonce = chachapoly_nonce(n);
            unsigned long long len = 0;
            return crypto_aead_chacha20poly1305_ietf_decrypt(
                       reinterpret_cast<unsigned char*>(out), &len, nullptr,
                       reinterpret_cast<const unsigned char*>(ct.data()), ct.size(),
                       reinterpret_cast<const unsigned char*>(ad.data()), ad.size(),
                       reinterpret_cast<const unsigned char*>(nonce.data()),
                       reinterpret_cast<const unsigned char*>(key_.data())) == 0;
        }

       private:
        key32_t key_{}; /**< @brief The cipher key. */
    };
};

static_assert(crypto_backend<sodium_crypto_t>);

}  // namespace tr::net::noise
