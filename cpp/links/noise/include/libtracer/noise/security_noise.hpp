/**
 * @file
 * @brief The handshakes and transport steps of the Noise link binding (RFC-0033 as amended by
 *        RFC-0038, Amendment 3): `XXpsk3`, `IKpsk2` and `IK`, written once over a compile-time
 *        crypto backend.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * This is the cryptographic half of the binding: the symmetric state, the handshake messages
 * token by token, the first-message MAC, `Split()` and the transport messages, with the datagram
 * layouts of RFC-0038 §6.5. The link half (the slots, the counter and the mark, the replay
 * window, the key phase, the `now` deadlines, the verifier call and the counters) builds on it.
 * Everything here works on caller memory: no allocation of its own, no buffer of its own, no
 * clock and no randomness. The ephemeral private keys come from the caller, who draws them from
 * an injected random source.
 *
 * @section noise_patterns The patterns
 *
 *     XXpsk3:                               IK / IKpsk2:
 *       -> e                                  <- s
 *       <- e, ee, s, es                       ...
 *       -> s, se, psk                         -> e, es, s, ss
 *                                             <- e, ee, se       (IKpsk2: , psk)
 *
 * The device family runs XXpsk3 for a first contact and IKpsk2 for every link-up and rekey; the
 * client family runs XXpsk3 for a claim and IK afterwards (RFC-0038 §6.1). Every pattern uses
 * the prologue `Tracer over Noise v1`. In the PSK patterns every `e` also runs `MixKey(e.pub)`
 * (Noise §9). The static key is the node's (@ref tr::net::noise::node_key_t).
 *
 * @section noise_first_mac The first-message MAC
 *
 * Neither PSK pattern lets a responder check its PSK before public-key work, so every XXpsk3 and
 * IKpsk2 first message ends in a clear trailer `T = counter (u64 LE) || mac (16)`, with
 * `mac = HMAC(K_mac, type || message || counter)[0..16]` and `K_mac = HMAC(psk, label)`
 * (RFC-0038 §7.2). @ref tr::net::noise::check_first_mac reads it with two HMACs and no
 * Diffie-Hellman, so a sender without the PSK, or a replay, costs the responder no public-key
 * work and no memory.
 *
 * On the WebSocket carrier the connection's 17-byte challenge (reference/23 §13.8) follows the
 * prologue in the prologue of every pattern, and begins the MAC's input:
 * `mac = HMAC(K_mac, challenge || type || message || counter)[0..16]`. Each function below takes
 * it as a span that is empty on UDP.
 *
 * @section noise_backend The backend
 *
 * `B` meets @ref tr::net::noise::crypto_backend (`security_noise_crypto.hpp`). The build
 * names one, and `tr::net::noise::default_crypto_t` aliases it. Each is the platform's `crypto`
 * seam, `libtracer/platform/crypto.hpp`, from the block of that name (#3253):
 *
 * | `LIBTRACER_NOISE_CRYPTO` | backend | where |
 * | --- | --- | --- |
 * | `openssl` | `openssl_crypto_t` (openssl block) | host |
 * | `sodium` | `sodium_crypto_t` (sodium block) | host |
 * | `psa` | `psa_crypto_t` (psa-crypto block), mbedTLS through PSA | ESP-IDF, host |
 * | `none` (default) | nothing: this module is not compiled | everywhere |
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <string_view>
#include <utility>

#include "libtracer/noise/identity_key.hpp"
#include "libtracer/noise/security_noise_crypto.hpp"

// The platform's `crypto` seam (#3253): the backend the build's LIBTRACER_NOISE_CRYPTO_* names.
#if defined(LIBTRACER_NOISE_CRYPTO_OPENSSL) || defined(LIBTRACER_NOISE_CRYPTO_SODIUM) || \
    defined(LIBTRACER_NOISE_CRYPTO_PSA)
#include "libtracer/platform/crypto.hpp"
#endif

namespace tr::net::noise {

/** @brief The prologue, `Tracer over Noise v1`, for every pattern (RFC-0038 §6.4). */
inline constexpr std::string_view kPrologue = "Tracer over Noise v1";
/** @brief The label `K_mac` is the HMAC of, under the PSK (RFC-0038 §7.2). */
inline constexpr std::string_view kMacLabel = "Tracer over Noise v1 first-message MAC";

/** @brief The WebSocket carrier's challenge datagram type (reference/23 §3, §13.8). */
inline constexpr std::byte kChallengeType{0x08};
/** @brief The challenge nonce's length. */
inline constexpr std::size_t kChallengeNonceBytes = 16;
/** @brief The challenge datagram: its type and its nonce, 17 bytes. */
inline constexpr std::size_t kChallengeBytes = 1 + kChallengeNonceBytes;
/** @brief The label of the challenge derivation, 30 ASCII bytes (reference/23 §13.8). */
inline constexpr std::string_view kChallengeLabel = "Tracer over Noise v1 challenge";
/** @brief A challenge datagram, held by the initiator that received it. */
using challenge_t = std::array<std::byte, kChallengeBytes>;

/** @brief The first-message MAC's length. */
inline constexpr std::size_t kMacLen = 16;
/** @brief The trailer of every XXpsk3 and IKpsk2 first message: the counter and the MAC. */
inline constexpr std::size_t kTrailerBytes = 8 + kMacLen;
/** @brief A transport datagram's clear header: the type byte and the u64 nonce. */
inline constexpr std::size_t kTransportHeaderBytes = 1 + 8;
/** @brief What a transport datagram adds to its frame: the header and the tag. */
inline constexpr std::size_t kTransportOverhead = kTransportHeaderBytes + kTagLen;
/** @brief The largest frame one Noise message carries: 65535 minus the tag. */
inline constexpr std::size_t kMaxFrameBytes = 65535 - kTagLen;
/** @brief No transport nonce at or above this is sent or decrypted (reference/23 §5). */
inline constexpr std::uint64_t kNonceLimit = std::uint64_t{1} << 62;
/** @brief The largest credential on the wire (RFC-0038 §6.5). */
inline constexpr std::size_t kMaxCredentialBytes = 512;

/** @brief The datagram type byte (RFC-0038 §6.5); every other value is reserved, and `0x01`,
 *         `0x02` (NNpsk0's) and `0x10`-`0x12` are retired, never reissued. */
enum class msg_type_t : std::uint8_t {
    TRANSPORT_PHASE_0 = 0x04, /**< @brief Transport message, key phase 0. */
    TRANSPORT_PHASE_1 = 0x05, /**< @brief Transport message, key phase 1. */
    XXPSK3_FIRST = 0x18,      /**< @brief XXpsk3 `-> e`, with the trailer. */
    XXPSK3_SECOND = 0x19,     /**< @brief XXpsk3 `<- e, ee, s, es`. */
    XXPSK3_THIRD = 0x1A,      /**< @brief XXpsk3 `-> s, se, psk`. */
    IK_FIRST = 0x20,          /**< @brief IK `-> e, es, s, ss`. */
    IK_SECOND = 0x21,         /**< @brief IK `<- e, ee, se`. */
    IKPSK2_FIRST = 0x28,      /**< @brief IKpsk2 `-> e, es, s, ss`, with the trailer. */
    IKPSK2_SECOND = 0x29,     /**< @brief IKpsk2 `<- e, ee, se, psk`. */
};

/** @brief A handshake pattern of the binding (RFC-0038 §6.4). */
enum class pattern_t : std::uint8_t {
    XXPSK3, /**< @brief The first contact of either family. */
    IKPSK2, /**< @brief The device family's link-up and rekey. */
    IK,     /**< @brief The client family's later sessions (WebSocket carrier only). */
};

/**
 * @brief Why a step refused, mapped by the link onto reference/23 §11's counters.
 *
 * `MALFORMED` and `NONCE_BOUND` are `malformed_rx`. `AUTH`, `PAYLOAD` and `LOW_ORDER` on a
 * handshake message are `noise_handshake_failed`; `AUTH` on a transport message is
 * `noise_decrypt_failed`. `STATE` is a caller error, and `BACKEND` a library failure.
 */
enum class refusal_t : std::uint8_t {
    MALFORMED,   /**< @brief Wrong size or type byte; nothing was decrypted. */
    AUTH,        /**< @brief A tag or the first-message MAC did not verify. */
    PAYLOAD,     /**< @brief An authentic payload with reserved flag bits set, or not empty. */
    LOW_ORDER,   /**< @brief A Diffie-Hellman gave an all-zero X25519 result. */
    NONCE_BOUND, /**< @brief A transport nonce at or above 2^62. */
    STATE,       /**< @brief The step was called out of order for this role. */
    BACKEND,     /**< @brief The crypto library failed. */
};

/** @brief Which side of the handshake a state plays; a DIAL link initiates. */
enum class role_t : std::uint8_t {
    INITIATOR, /**< @brief Writes the first message. */
    RESPONDER, /**< @brief Reads the first message. */
};

/** @brief One token of a message pattern (Noise §7). */
enum class token_t : std::uint8_t {
    NONE, /**< @brief End of the message's tokens. */
    E,    /**< @brief The sender's ephemeral key. */
    S,    /**< @brief The sender's static key, encrypted. */
    EE,   /**< @brief `DH(e, re)`. */
    ES,   /**< @brief `DH(e, rs)` on the initiator, `DH(s, re)` on the responder. */
    SE,   /**< @brief `DH(s, re)` on the initiator, `DH(e, rs)` on the responder. */
    SS,   /**< @brief `DH(s, rs)`. */
    PSK,  /**< @brief `MixKeyAndHash(psk)`. */
};

/** @brief What one pattern is: its name, its pre-message and its messages' tokens and types. */
struct pattern_desc_t {
    std::string_view name;                        /**< @brief The full protocol name. */
    bool pre_responder_static;                    /**< @brief `<- s` before the messages. */
    bool psk;                                     /**< @brief A PSK pattern. */
    std::uint8_t messages;                        /**< @brief How many messages. */
    std::array<std::array<token_t, 4>, 3> tokens; /**< @brief Each message's tokens. */
    std::array<std::uint8_t, 3> counts;           /**< @brief How many tokens each has. */
    std::array<msg_type_t, 3> types;              /**< @brief Each message's type byte. */
    std::array<std::uint8_t, 3> fixed;            /**< @brief Each datagram's size with no
                                                       credential (RFC-0038 §6.5). */
};

/** @brief The three patterns' descriptions, indexed by @ref pattern_t. */
inline constexpr std::array<pattern_desc_t, 3> kPatterns = {{
    {"Noise_XXpsk3_25519_ChaChaPoly_SHA256",
     false,
     true,
     3,
     {{{token_t::E, token_t::NONE, token_t::NONE, token_t::NONE},
       {token_t::E, token_t::EE, token_t::S, token_t::ES},
       {token_t::S, token_t::SE, token_t::PSK, token_t::NONE}}},
     {1, 4, 3},
     {msg_type_t::XXPSK3_FIRST, msg_type_t::XXPSK3_SECOND, msg_type_t::XXPSK3_THIRD},
     {73, 98, 66}},
    {"Noise_IKpsk2_25519_ChaChaPoly_SHA256",
     true,
     true,
     2,
     {{{token_t::E, token_t::ES, token_t::S, token_t::SS},
       {token_t::E, token_t::EE, token_t::SE, token_t::PSK},
       {token_t::NONE, token_t::NONE, token_t::NONE, token_t::NONE}}},
     {4, 4, 0},
     {msg_type_t::IKPSK2_FIRST, msg_type_t::IKPSK2_SECOND, msg_type_t::IKPSK2_FIRST},
     {122, 50, 0}},
    {"Noise_IK_25519_ChaChaPoly_SHA256",
     true,
     false,
     2,
     {{{token_t::E, token_t::ES, token_t::S, token_t::SS},
       {token_t::E, token_t::EE, token_t::SE, token_t::NONE},
       {token_t::NONE, token_t::NONE, token_t::NONE, token_t::NONE}}},
     {4, 3, 0},
     {msg_type_t::IK_FIRST, msg_type_t::IK_SECOND, msg_type_t::IK_FIRST},
     {98, 50, 0}},
}};

/** @brief The description of @p p. */
[[nodiscard]] constexpr const pattern_desc_t& describe(pattern_t p) noexcept {
    return kPatterns[static_cast<std::size_t>(p)];
}

static_assert(kTransportOverhead == 25, "reference/23 §3 transport overhead");

/**
 * @brief The pattern and message index a handshake datagram's type byte names, if it names one.
 * @return `{pattern, index}`, or `index == 3` for a type that is no handshake message.
 */
[[nodiscard]] constexpr std::pair<pattern_t, std::uint8_t> classify(std::uint8_t type) noexcept {
    for (std::uint8_t p = 0; p < kPatterns.size(); ++p)
        for (std::uint8_t i = 0; i < kPatterns[p].messages; ++i)
            if (std::uint8_t(kPatterns[p].types[i]) == type) return {pattern_t(p), i};
    return {pattern_t::XXPSK3, 3};
}

/**
 * @brief Noise's SymmetricState (Noise §5.2): the chaining key, the handshake hash, the cipher
 *        key and its nonce.
 *
 * The state is a plain value: it copies, so a handshake reads a message into a copy and keeps it
 * only when the message is accepted, and a refused message leaves the handshake where it was. The
 * cipher key `k` stays in the state across messages (XXpsk3's third message encrypts its `s`
 * under the key the second message ended with), and goes into the caller's backend cipher only
 * for the one seal or open that uses it, which then clears it. Its destructor wipes `ck` and `k`.
 *
 * @tparam B The crypto backend.
 */
template <crypto_backend B>
class symmetric_state_t {
   public:
    symmetric_state_t() = default;
    /** @brief Copy the state. */
    symmetric_state_t(const symmetric_state_t&) = default;
    /** @brief Copy-assign the state. */
    symmetric_state_t& operator=(const symmetric_state_t&) = default;
    ~symmetric_state_t() {
        wipe(ck_);
        wipe(k_);
    }

    /**
     * @brief Noise `InitializeSymmetric(protocol_name)`: a name of at most `HASHLEN` bytes is
     *        padded with zeros, a longer one hashed.
     * @return False if the hash failed.
     */
    [[nodiscard]] bool initialize(std::span<const std::byte> protocol_name) {
        has_key_ = false;
        n_ = 0;
        wipe(k_);
        h_ = key32_t{};
        const bool ok =
            protocol_name.size() > kHashLen
                ? B::hash(protocol_name, {}, h_)
                : (std::memcpy(h_.data(), protocol_name.data(), protocol_name.size()), true);
        ck_ = h_;
        return ok;
    }

    /** @brief `h = HASH(h || data)`. */
    [[nodiscard]] bool mix_hash(std::span<const std::byte> data) { return B::hash(h_, data, h_); }

    /** @brief `ck, k = HKDF(ck, ikm, 2)`, `n = 0`. */
    [[nodiscard]] bool mix_key(std::span<const std::byte> ikm) {
        std::array<std::byte, 2 * kHashLen> out{};
        const bool ok = B::hkdf(ck_, ikm, out);
        std::memcpy(ck_.data(), out.data(), kHashLen);
        std::memcpy(k_.data(), out.data() + kHashLen, kHashLen);
        wipe(out);
        has_key_ = ok;
        n_ = 0;
        return ok;
    }

    /** @brief `ck, temp_h, k = HKDF(ck, ikm, 3)`, `MixHash(temp_h)`, `n = 0` (the `psk` token). */
    [[nodiscard]] bool mix_key_and_hash(std::span<const std::byte> ikm) {
        std::array<std::byte, 3 * kHashLen> out{};
        bool ok = B::hkdf(ck_, ikm, out);
        std::memcpy(ck_.data(), out.data(), kHashLen);
        std::memcpy(k_.data(), out.data() + 2 * kHashLen, kHashLen);
        ok = ok && mix_hash(std::span<const std::byte>(out.data() + kHashLen, kHashLen));
        wipe(out);
        has_key_ = ok;
        n_ = 0;
        return ok;
    }

    /**
     * @brief Noise `EncryptAndHash`: seal @p pt with `h` as associated data into @p out
     *        (`pt.size() + kTagLen` bytes), then mix the ciphertext into `h`.
     *
     * Every payload and static key of the binding's patterns is sealed under a key, so the
     * unkeyed pass-through Noise defines for other patterns is refused here instead of carried.
     *
     * @param aead The cipher, keyed here for this call and cleared again before it returns.
     */
    [[nodiscard]] bool encrypt_and_hash(typename B::aead_t& aead, std::span<const std::byte> pt,
                                        std::byte* out) {
        const bool ok = has_key_ && aead.set_key(k_) && aead.seal(n_, h_, pt, out);
        aead.clear();
        if (!ok) return false;
        ++n_;
        return mix_hash(std::span<const std::byte>(out, pt.size() + kTagLen));
    }

    /**
     * @brief Noise `DecryptAndHash`: open @p ct with `h` as associated data into @p out
     *        (`ct.size() - kTagLen` bytes), then mix the ciphertext into `h`.
     *
     * The next `h` is computed from the ciphertext before it is opened, so @p out may be
     * `ct.data()`: a payload is decrypted in place, where it arrived, and never copied.
     *
     * @param aead The cipher, keyed here for this call and cleared again before it returns.
     * @return False on a bad tag, or with no key set; the state is then unchanged.
     */
    [[nodiscard]] bool decrypt_and_hash(typename B::aead_t& aead, std::span<const std::byte> ct,
                                        std::byte* out) {
        key32_t next{};
        const bool ok = has_key_ && ct.size() >= kTagLen && B::hash(h_, ct, next) &&
                        aead.set_key(k_) && aead.open(n_, h_, ct, out);
        aead.clear();
        if (!ok) return false;
        ++n_;
        h_ = next;
        return true;
    }

    /** @brief Noise `Split()`: @p k1 encrypts initiator to responder, @p k2 the reverse. */
    [[nodiscard]] bool split(key32_t& k1, key32_t& k2) const {
        std::array<std::byte, 2 * kHashLen> out{};
        const bool ok = B::hkdf(ck_, {}, out);
        std::memcpy(k1.data(), out.data(), kHashLen);
        std::memcpy(k2.data(), out.data() + kHashLen, kHashLen);
        wipe(out);
        return ok;
    }

    /** @brief The chaining key `ck`. */
    [[nodiscard]] const key32_t& chaining_key() const noexcept { return ck_; }
    /** @brief The handshake hash `h`; after the last message, the channel binding. */
    [[nodiscard]] const key32_t& handshake_hash() const noexcept { return h_; }
    /** @brief Whether a cipher key is set. */
    [[nodiscard]] bool has_key() const noexcept { return has_key_; }

   private:
    key32_t ck_{};         /**< @brief The chaining key. */
    key32_t h_{};          /**< @brief The handshake hash. */
    key32_t k_{};          /**< @brief The cipher key, when `has_key_` is set. */
    std::uint64_t n_ = 0;  /**< @brief The cipher nonce. */
    bool has_key_ = false; /**< @brief Whether `k` is set. */
};

/**
 * @brief `K_mac = HMAC-SHA-256(psk, "Tracer over Noise v1 first-message MAC")` (RFC-0038 §7.2):
 *        a link computes it once, when it is built and when its PSK is replaced.
 */
template <crypto_backend B>
[[nodiscard]] bool first_mac_key(const key32_t& psk, key32_t& out) {
    return hmac_sha256(&B::hash, psk, std::as_bytes(std::span(kMacLabel)), out);
}

/**
 * @brief A PSK and its `K_mac` (RFC-0038 §7.2), held once by the application's key store and
 *        borrowed by every link that names it: no link keeps a PSK or a MAC key of its own.
 *
 * The key store builds one per key with @ref set, keeps it at a stable address for as long as a
 * link may name it, and wipes it on destruction.
 */
struct psk_t {
    key32_t key{};   /**< @brief The PSK. */
    key32_t k_mac{}; /**< @brief `HMAC-SHA-256(key, label)`. */

    psk_t() = default;
    psk_t(const psk_t&) = delete;
    psk_t& operator=(const psk_t&) = delete;
    ~psk_t() {
        wipe(key);
        wipe(k_mac);
    }

    /** @brief Take @p k as the PSK and derive its `K_mac` over backend @p B. */
    template <crypto_backend B>
    [[nodiscard]] bool set(const key32_t& k) {
        key = k;
        return first_mac_key<B>(key, k_mac);
    }
};

/**
 * @brief Write into @p out the challenge a WebSocket responder sends on the connection @p at of
 *        generation @p gen (reference/23 §13.8): the type byte, then the first 16 bytes of
 *        `HMAC-SHA-256(seed, label || at || gen)`, the two u32 little-endian.
 */
template <crypto_backend B>
[[nodiscard]] bool derive_challenge(const key32_t& seed, std::uint32_t at, std::uint32_t gen,
                                    std::span<std::byte, kChallengeBytes> out) {
    std::array<std::byte, kChallengeLabel.size() + 8> in{};
    std::memcpy(in.data(), kChallengeLabel.data(), kChallengeLabel.size());
    for (std::size_t i = 0; i < 4; ++i) {
        in[kChallengeLabel.size() + i] = static_cast<std::byte>((at >> (8 * i)) & 0xFF);
        in[kChallengeLabel.size() + 4 + i] = static_cast<std::byte>((gen >> (8 * i)) & 0xFF);
    }
    key32_t mac{};
    const bool ok = hmac_sha256(&B::hash, seed, in, mac);
    out[0] = kChallengeType;
    std::memcpy(out.data() + 1, mac.data(), kChallengeNonceBytes);
    wipe(mac);
    return ok;
}

/**
 * @brief Append the trailer `counter || mac` to a first message whose type byte and Noise
 *        message are the first `datagram.size() - kTrailerBytes` bytes of @p datagram, the MAC
 *        over @p challenge first (empty on UDP).
 */
template <crypto_backend B>
[[nodiscard]] bool seal_first_mac(const key32_t& k_mac, std::uint64_t counter,
                                  std::span<std::byte> datagram,
                                  std::span<const std::byte> challenge = {}) {
    if (datagram.size() < kTrailerBytes + 1) return false;
    const std::size_t at = datagram.size() - kTrailerBytes;
    for (std::size_t i = 0; i < 8; ++i)
        datagram[at + i] = static_cast<std::byte>((counter >> (8 * i)) & 0xFF);
    key32_t mac{};
    const bool ok = hmac_sha256(&B::hash, k_mac, challenge, datagram.first(at + 8), mac);
    std::memcpy(datagram.data() + at + 8, mac.data(), kMacLen);
    wipe(mac);
    return ok;
}

/**
 * @brief Check a first message's trailer with no Diffie-Hellman (RFC-0038 §7.2 step 3): two
 *        HMAC-SHA-256 over @p challenge (empty on UDP) and the datagram, and a compare in time
 *        independent of the bytes.
 * @return The authentic counter; the caller checks it against its mark (step 4).
 * @retval AUTH The MAC did not verify.
 */
template <crypto_backend B>
[[nodiscard]] std::expected<std::uint64_t, refusal_t> check_first_mac(
    const key32_t& k_mac, std::span<const std::byte> datagram,
    std::span<const std::byte> challenge = {}) {
    if (datagram.size() < kTrailerBytes + 1) return std::unexpected(refusal_t::MALFORMED);
    const std::size_t at = datagram.size() - kTrailerBytes;
    key32_t mac{};
    if (!hmac_sha256(&B::hash, k_mac, challenge, datagram.first(at + 8), mac))
        return std::unexpected(refusal_t::BACKEND);
    std::byte diff{0};
    for (std::size_t i = 0; i < kMacLen; ++i) diff |= mac[i] ^ datagram[at + 8 + i];
    wipe(mac);
    if (diff != std::byte{0}) return std::unexpected(refusal_t::AUTH);
    std::uint64_t counter = 0;
    for (std::size_t i = 0; i < 8; ++i) counter |= std::uint64_t(datagram[at + i]) << (8 * i);
    return counter;
}

/** @brief A transport datagram's clear header, read before any decryption (reference/23 §5). */
struct transport_header_t {
    std::uint8_t phase = 0;  /**< @brief The key phase, 0 or 1 (from the type byte). */
    std::uint64_t nonce = 0; /**< @brief The nonce, below @ref kNonceLimit. */
};

/**
 * @brief Read a transport datagram's type and nonce, with no decryption: the steps that come
 *        before the replay pre-check (reference/23 §5 steps 1 and 2).
 * @retval MALFORMED   Fewer than 25 bytes, or a type byte other than 0x04 / 0x05.
 * @retval NONCE_BOUND The nonce is at or above 2^62.
 */
[[nodiscard]] inline std::expected<transport_header_t, refusal_t> parse_transport_header(
    std::span<const std::byte> datagram) noexcept {
    if (datagram.size() < kTransportOverhead) return std::unexpected(refusal_t::MALFORMED);
    const auto type = static_cast<std::uint8_t>(datagram[0]);
    if (type != std::uint8_t(msg_type_t::TRANSPORT_PHASE_0) &&
        type != std::uint8_t(msg_type_t::TRANSPORT_PHASE_1))
        return std::unexpected(refusal_t::MALFORMED);
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < 8; ++i) n |= std::uint64_t(datagram[1 + i]) << (8 * i);
    if (n >= kNonceLimit) return std::unexpected(refusal_t::NONCE_BOUND);
    return transport_header_t{.phase = std::uint8_t(type & 1), .nonce = n};
}

/**
 * @brief The two transport keys of one session, keyed into the backend once at `Split()`:
 *        seal toward the peer, open from it (Noise §11.4, explicit nonces).
 *
 * Nonce choice, the replay window and the key phase are the link's (reference/23 §5, §6);
 * this type applies a given nonce and phase. `seal` and `open` allocate nothing, and take one
 * call at a time per direction: a link serialises its senders, or keeps one session cipher
 * per sending thread (the backend contract).
 *
 * @tparam B The crypto backend.
 */
template <crypto_backend B>
class transport_cipher_t {
   public:
    /** @brief Key both directions (what `Split()` feeds). */
    [[nodiscard]] bool set_keys(const key32_t& send, const key32_t& recv) {
        return send_.set_key(send) && recv_.set_key(recv);
    }

    /** @brief Drop both keys (wiped, or the library's key slots freed), so a discarded
     *         session holds no key material; @ref set_keys keys it again. */
    void clear() {
        send_.clear();
        recv_.clear();
    }

    /** @brief Exchange both directions' keys with @p other, with no key set anew: on a PSA
     *         backend no slot is freed or taken, so the exchange cannot fail. */
    void swap(transport_cipher_t& other) noexcept {
        send_.swap(other.send_);
        recv_.swap(other.recv_);
    }

    /**
     * @brief Write one transport datagram: the type byte for @p phase, nonce @p n, then
     *        @p frame sealed with empty associated data, and its tag.
     *
     * @p frame may already sit at `out.data() + kTransportHeaderBytes`, which seals in place;
     * any other overlap with @p out is undefined.
     *
     * @return The datagram size, `frame.size() + kTransportOverhead`.
     * @retval MALFORMED   @p phase is not 0 or 1, the frame is above @ref kMaxFrameBytes, or
     *                     @p out is too small.
     * @retval NONCE_BOUND @p n is at or above 2^62.
     */
    [[nodiscard]] std::expected<std::size_t, refusal_t> seal(std::uint8_t phase, std::uint64_t n,
                                                             std::span<const std::byte> frame,
                                                             std::span<std::byte> out) {
        if (n >= kNonceLimit) return std::unexpected(refusal_t::NONCE_BOUND);
        if (phase > 1 || frame.size() > kMaxFrameBytes ||
            out.size() < frame.size() + kTransportOverhead)
            return std::unexpected(refusal_t::MALFORMED);
        if (!send_.seal(n, {}, frame, out.data() + kTransportHeaderBytes))
            return std::unexpected(refusal_t::BACKEND);
        out[0] = static_cast<std::byte>(std::uint8_t(msg_type_t::TRANSPORT_PHASE_0) | phase);
        for (std::size_t i = 0; i < 8; ++i)
            out[1 + i] = static_cast<std::byte>((n >> (8 * i)) & 0xFF);
        return frame.size() + kTransportOverhead;
    }

    /**
     * @brief Check the tag of @p datagram and decrypt it in place.
     * @param h The header @ref parse_transport_header read from @p datagram.
     * @return The plaintext, inside @p datagram at offset @ref kTransportHeaderBytes; empty
     *         for a confirmation or an acknowledgement.
     * @retval AUTH The tag did not verify (the bytes are then unspecified).
     */
    [[nodiscard]] std::expected<std::span<std::byte>, refusal_t> open(
        const transport_header_t& h, std::span<std::byte> datagram) {
        if (datagram.size() < kTransportOverhead) return std::unexpected(refusal_t::MALFORMED);
        const auto ct = datagram.subspan(kTransportHeaderBytes);
        if (!recv_.open(h.nonce, {}, ct, ct.data())) return std::unexpected(refusal_t::AUTH);
        return ct.first(ct.size() - kTagLen);
    }

   private:
    typename B::aead_t send_{}; /**< @brief Toward the peer. */
    typename B::aead_t recv_{}; /**< @brief From the peer. */
};

/**
 * @brief One side's HandshakeState for one of the binding's patterns, over RFC-0038 §6.5's
 *        datagrams, token by token (Noise §5.3).
 *
 * The side that writes a message calls @ref write; the other calls @ref read. After the
 * pattern's last message either calls @ref split. A datagram here is the type byte and the Noise
 * message; a PSK pattern's first message also ends in the trailer, which the link seals with
 * @ref seal_first_mac after @ref write and checks with @ref check_first_mac before @ref read.
 *
 * A refused @ref read leaves the state where it was, so a forged or damaged message does not
 * spoil the handshake it was aimed at. A payload is decrypted in place, inside the datagram it
 * arrived in, and @ref read answers a view of it: a credential is read where it was decrypted,
 * never copied. The remote static key a message proves is @ref remote_static after that
 * message.
 *
 * The handshake owns its cipher, which holds a key only during one seal or open, and its
 * ephemeral key pair. The static key is the node's, borrowed; the PSK is the link's, borrowed.
 *
 * @tparam B The crypto backend.
 */
template <crypto_backend B>
class handshake_t {
   public:
    /**
     * @brief Start a handshake: `InitializeSymmetric`, `MixHash(prologue)` and, for an IK
     *        pattern, the pre-message `MixHash(rs)`.
     * @param pattern The pattern.
     * @param role    This side.
     * @param s       The node's static key; it must outlive this handshake.
     * @param psk     The PSK of a PSK pattern (ignored by IK); it must outlive this handshake.
     * @param rs      An IK-pattern initiator's peer key (RFC-0038 §7.6); ignored otherwise.
     * @param challenge The WebSocket connection's challenge, which follows the prologue bytes in
     *                the prologue (reference/23 §2); empty on UDP.
     */
    handshake_t(pattern_t pattern, role_t role, const node_key_t<B>& s, const key32_t& psk,
                const key32_t& rs, std::span<const std::byte> challenge = {})
        : desc_(&describe(pattern)), role_(role), s_(s), psk_(psk) {
        const bool init = role == role_t::INITIATOR;
        if (desc_->pre_responder_static) rs_ = init ? rs : s.public_key();
        std::array<std::byte, kPrologue.size() + kChallengeBytes> prologue{};
        std::memcpy(prologue.data(), kPrologue.data(), kPrologue.size());
        const std::size_t extra = std::min(challenge.size(), kChallengeBytes);
        if (extra != 0) std::memcpy(prologue.data() + kPrologue.size(), challenge.data(), extra);
        const bool started = s.installed() && challenge.size() <= kChallengeBytes &&
                             ss_.initialize(std::as_bytes(std::span(desc_->name))) &&
                             ss_.mix_hash(std::span(prologue).first(kPrologue.size() + extra)) &&
                             (!desc_->pre_responder_static || ss_.mix_hash(rs_));
        // A handshake that did not start is past its end: every step, split included, refuses
        // it as out of order.
        index_ = started ? 0 : desc_->messages + 1;
        if (!init && desc_->pre_responder_static) rs_ = key32_t{};
    }
    handshake_t(const handshake_t&) = delete;
    handshake_t& operator=(const handshake_t&) = delete;
    ~handshake_t() {
        wipe(re_);
        wipe(rs_);
    }

    /**
     * @brief Write this side's next message: the type byte, the tokens and @p payload, sealed.
     *
     * @param e_priv  The ephemeral private key when the message carries `e`, from the
     *                application's random source: fresh for each handshake, never reused, and
     *                wiped by the caller after this call.
     * @param payload The payload: empty for a first-contact first message, else the flags byte
     *                and the credential (RFC-0038 §6.5).
     * @param out     At least @ref message_bytes `(payload.size())` bytes; a PSK pattern's first
     *                message leaves @ref kTrailerBytes after them for the trailer.
     * @return The bytes written (the trailer not included).
     * @retval LOW_ORDER A Diffie-Hellman gave an all-zero result; nothing is kept.
     */
    [[nodiscard]] std::expected<std::size_t, refusal_t> write(const key32_t& e_priv,
                                                              std::span<const std::byte> payload,
                                                              std::span<std::byte> out) {
        if (done() || !writes_next() || out.size() < message_bytes(payload.size()))
            return std::unexpected(refusal_t::STATE);
        symmetric_state_t<B> next = ss_;
        std::size_t at = 1;
        out[0] = static_cast<std::byte>(desc_->types[index_]);
        for (std::size_t i = 0; i < desc_->counts[index_]; ++i) {
            const token_t t = desc_->tokens[index_][i];
            if (t == token_t::E) {
                key32_t pub{};
                if (!e_.set(e_priv, pub)) return std::unexpected(refusal_t::BACKEND);
                std::memcpy(out.data() + at, pub.data(), kDhLen);
                at += kDhLen;
                if (!next.mix_hash(pub) || (desc_->psk && !next.mix_key(pub)))
                    return std::unexpected(refusal_t::BACKEND);
            } else if (t == token_t::S) {
                if (!next.encrypt_and_hash(cipher_, s_.public_key(), out.data() + at))
                    return std::unexpected(refusal_t::BACKEND);
                at += kDhLen + kTagLen;
            } else if (const auto r = token(next, t, re_, rs_); !r) {
                return std::unexpected(r.error());
            }
        }
        if (!next.encrypt_and_hash(cipher_, payload, out.data() + at))
            return std::unexpected(refusal_t::BACKEND);
        ss_ = next;
        ++index_;
        release_ephemeral_when_done();
        return at + payload.size() + kTagLen;
    }

    /**
     * @brief Read the peer's next message: check every tag, take its keys, and decrypt its
     *        payload in place.
     * @param datagram The type byte and the Noise message (a first message's trailer already
     *                 checked and cut off). Writable: the payload is decrypted where it lies.
     * @return The payload, inside @p datagram.
     * @retval MALFORMED Not this message's type, or shorter than its fixed part.
     * @retval AUTH      A tag did not verify.
     * @retval LOW_ORDER A Diffie-Hellman gave an all-zero result.
     */
    [[nodiscard]] std::expected<std::span<std::byte>, refusal_t> read(
        std::span<std::byte> datagram) {
        if (done() || writes_next()) return std::unexpected(refusal_t::STATE);
        if (datagram.size() < message_bytes(0) ||
            datagram[0] != static_cast<std::byte>(desc_->types[index_]))
            return std::unexpected(refusal_t::MALFORMED);
        symmetric_state_t<B> next = ss_;
        key32_t re = re_;
        key32_t rs = rs_;
        std::size_t at = 1;
        refusal_t why = refusal_t::BACKEND;
        bool ok = true;
        for (std::size_t i = 0; ok && i < desc_->counts[index_]; ++i) {
            const token_t t = desc_->tokens[index_][i];
            if (t == token_t::E) {
                std::memcpy(re.data(), datagram.data() + at, kDhLen);
                at += kDhLen;
                ok = next.mix_hash(re) && (!desc_->psk || next.mix_key(re));
            } else if (t == token_t::S) {
                ok = next.decrypt_and_hash(cipher_, datagram.subspan(at, kDhLen + kTagLen),
                                           rs.data());
                why = refusal_t::AUTH;
                at += kDhLen + kTagLen;
            } else {
                const auto r = token(next, t, re, rs);
                ok = r.has_value();
                why = r ? why : r.error();
            }
        }
        const std::span<std::byte> ct = datagram.subspan(at);
        if (!ok) return std::unexpected(why);
        if (!next.decrypt_and_hash(cipher_, ct, ct.data())) return std::unexpected(refusal_t::AUTH);
        ss_ = next;
        re_ = re;
        rs_ = rs;
        ++index_;
        release_ephemeral_when_done();
        return ct.first(ct.size() - kTagLen);
    }

    /** @brief After the last message: this side's two transport keys, @p send toward the peer
     *         and @p recv from it, for a caller that keys its own ciphers. */
    [[nodiscard]] std::expected<void, refusal_t> split(key32_t& send, key32_t& recv) const {
        if (index_ != desc_->messages) return std::unexpected(refusal_t::STATE);
        const bool init = role_ == role_t::INITIATOR;
        if (!(init ? ss_.split(send, recv) : ss_.split(recv, send)))
            return std::unexpected(refusal_t::BACKEND);
        return {};
    }

    /** @brief After the last message: key @p out for this side's two directions. */
    [[nodiscard]] std::expected<void, refusal_t> split(transport_cipher_t<B>& out) const {
        if (index_ != desc_->messages) return std::unexpected(refusal_t::STATE);
        key32_t k1{};
        key32_t k2{};
        const bool init = role_ == role_t::INITIATOR;
        const bool ok = ss_.split(k1, k2) && out.set_keys(init ? k1 : k2, init ? k2 : k1);
        wipe(k1);
        wipe(k2);
        if (!ok) return std::unexpected(refusal_t::BACKEND);
        return {};
    }

    /** @brief The size of the next message with a payload of @p payload bytes: the type byte,
     *         each `e` (32) and sealed `s` (48), and the sealed payload; trailer not included. */
    [[nodiscard]] std::size_t message_bytes(std::size_t payload) const noexcept {
        if (done()) return 0;
        std::size_t n = 1 + payload + kTagLen;
        for (const token_t t : desc_->tokens[index_])
            n += t == token_t::E ? kDhLen : t == token_t::S ? kDhLen + kTagLen : 0;
        return n;
    }

    /** @brief Whether the next message carries `e`, so its writer needs an ephemeral key. */
    [[nodiscard]] bool next_has_e() const noexcept {
        return !done() && desc_->tokens[index_][0] == token_t::E;
    }

    /** @brief Whether this side writes the next message (false: it reads it). */
    [[nodiscard]] bool writes_next() const noexcept {
        return (index_ % 2 == 0) == (role_ == role_t::INITIATOR);
    }
    /** @brief Whether every message of the pattern has been written or read. */
    [[nodiscard]] bool done() const noexcept { return index_ >= desc_->messages; }
    /** @brief How many messages have been written or read. */
    [[nodiscard]] std::uint8_t index() const noexcept { return index_; }
    /** @brief The pattern. */
    [[nodiscard]] const pattern_desc_t& pattern() const noexcept { return *desc_; }
    /** @brief The remote static key: the IK initiator's from the start, else once a message
     *         carrying it has been read. */
    [[nodiscard]] const key32_t& remote_static() const noexcept { return rs_; }
    /** @brief The symmetric state so far; after the last message, `h` is the handshake hash. */
    [[nodiscard]] const symmetric_state_t<B>& symmetric_state() const noexcept { return ss_; }

   private:
    /**
     * @brief After the pattern's last message, release this side's ephemeral key pair: a PSA
     *        backend frees its key slot here, before the link keys the new session's two.
     *
     * Nothing can use `e_` afterwards. Its one use is `e_.agree` in `token()`, which only
     * `write()` and `read()` reach, for a message they have not yet completed, and both refuse
     * once `done()` holds (`index_ == desc_->messages`). `split()`, the next step, runs no
     * Diffie-Hellman: it is `HKDF(ck, "")` over the symmetric state. By pattern, the last
     * Diffie-Hellman with `e` is in the last message or earlier (the side's own key in each token,
     * as `token()`'s table pairs them): XXpsk3's initiator uses `e` in `ee` and `es`
     * (message 2), its responder in `ee` (message 2) and `se` (message 3, the last); IKpsk2's
     * and IK's initiator uses `e` in `es` (message 1) and `ee` (message 2, the last), their
     * responder in `ee` and `se` (message 2). A retransmitted message is its stored bytes,
     * resent without a Diffie-Hellman.
     */
    void release_ephemeral_when_done() noexcept {
        if (done()) e_.clear();
    }

    /** @brief A Diffie-Hellman or `psk` token into @p ss, refusing an all-zero result
     *         (reference/23 §2, for every Diffie-Hellman). */
    [[nodiscard]] std::expected<void, refusal_t> token(symmetric_state_t<B>& ss, token_t t,
                                                       const key32_t& re, const key32_t& rs) const {
        if (t == token_t::PSK)
            return ss.mix_key_and_hash(psk_) ? std::expected<void, refusal_t>{}
                                             : std::unexpected(refusal_t::BACKEND);
        // Which of our keys meets which of theirs (Noise §5.3), by token from EE and by role:
        // bit 0 set when ours is `e` (else `s`), bit 1 when theirs is `re` (else `rs`).
        static constexpr std::array<std::array<std::uint8_t, 2>, 4> kKeys = {
            {{3, 3}, {1, 2}, {2, 1}, {0, 0}}};
        const std::uint8_t k =
            kKeys[std::size_t(t) - std::size_t(token_t::EE)][role_ == role_t::INITIATOR ? 0 : 1];
        const key32_t& peer = (k & 2U) != 0 ? re : rs;
        key32_t shared{};
        const bool low =
            !((k & 1U) != 0 ? e_.agree(peer, shared) : s_.agree(peer, shared)) || all_zero(shared);
        const bool ok = !low && ss.mix_key(shared);
        wipe(shared);
        if (!ok) return std::unexpected(low ? refusal_t::LOW_ORDER : refusal_t::BACKEND);
        return {};
    }

    const pattern_desc_t* desc_;          /**< @brief The pattern. */
    role_t role_;                         /**< @brief This side. */
    const node_key_t<B>& s_;              /**< @brief The node's static key. */
    const key32_t& psk_;                  /**< @brief The link's PSK. */
    symmetric_state_t<B> ss_{};           /**< @brief The symmetric state. */
    typename B::dh_key_t e_{};            /**< @brief This side's ephemeral key pair. */
    mutable typename B::aead_t cipher_{}; /**< @brief The handshake cipher. */
    key32_t re_{};                        /**< @brief The peer's ephemeral key. */
    key32_t rs_{};                        /**< @brief The peer's static key. */
    std::uint8_t index_ = 0;              /**< @brief The next message. */
};

/** @brief The bits of a second message's flags byte: the new session's key phase. */
inline constexpr std::uint8_t kFlagPhase = 0x01;
/** @brief The bit of a second message's flags byte: the responder held no session. */
inline constexpr std::uint8_t kFlagSecondFresh = 0x02;
/** @brief The bit of a first-contact third or IK-pattern first message: the initiator held no
 *         session as it began this attempt. */
inline constexpr std::uint8_t kFlagFresh = 0x01;

#if defined(LIBTRACER_NOISE_CRYPTO_OPENSSL)
/** @brief The build's crypto backend (`LIBTRACER_NOISE_CRYPTO=openssl`). */
using default_crypto_t = openssl_crypto_t;
#elif defined(LIBTRACER_NOISE_CRYPTO_SODIUM)
/** @brief The build's crypto backend (`LIBTRACER_NOISE_CRYPTO=sodium`). */
using default_crypto_t = sodium_crypto_t;
#elif defined(LIBTRACER_NOISE_CRYPTO_PSA)
/** @brief The build's crypto backend (`LIBTRACER_NOISE_CRYPTO=psa`). */
using default_crypto_t = psa_crypto_t;
#endif

}  // namespace tr::net::noise
