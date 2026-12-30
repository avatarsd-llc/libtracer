/**
 * @file
 * @brief The Noise link's crypto half (#2072, #3336): the build's backend meets the contract,
 *        the key map (RFC-0038 §6.2), the XXpsk3, IKpsk2 and IK handshakes token by token, the
 *        first-message MAC (§7.2) and the transport steps, the refusals around them, and no
 *        allocation before the MAC is proven nor per frame.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Built only when `LIBTRACER_NOISE_CRYPTO` names a backend. It tests that backend
 * (`tr::net::noise::default_crypto_t`) and nothing else, so each CI leg proves its own
 * backend. RFC-0038 Appendix A is checked byte for byte by `conformance_runner` from
 * `conformance/vectors/v1/noise/`; this suite covers the primitives under it and the
 * refusals around it.
 *
 * The allocation rows count every `malloc` family call in the process (glibc only, and not
 * under a sanitizer, which owns `malloc` itself), so a library's internal allocations are
 * counted as well as the module's own.
 */

#include "libtracer/noise/security_noise.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "test_support.hpp"

using tr::testing::check;

namespace noise = tr::net::noise;
using crypto_t = noise::default_crypto_t;

/** @name Process-wide allocation counter (glibc interposition) */
/** @{ */
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define LT_NOISE_SANITIZED 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define LT_NOISE_SANITIZED 1
#endif

#if defined(__GLIBC__) && !defined(LT_NOISE_SANITIZED)
/** @brief Whether this build counts allocations (glibc, no sanitizer). */
inline constexpr bool kCountsAllocations = true;
/** @brief Allocation calls since process start: `malloc`, `calloc`, `realloc`, aligned. */
static std::size_t g_allocations = 0;

extern "C" {
void* __libc_malloc(std::size_t);
void* __libc_calloc(std::size_t, std::size_t);
void* __libc_realloc(void*, std::size_t);
void* __libc_memalign(std::size_t, std::size_t);
void __libc_free(void*);

/** @brief Counting `malloc`. */
void* malloc(std::size_t n) {
    ++g_allocations;
    return __libc_malloc(n);
}
/** @brief Counting `calloc`. */
void* calloc(std::size_t c, std::size_t n) {
    ++g_allocations;
    return __libc_calloc(c, n);
}
/** @brief Counting `realloc`. */
void* realloc(void* p, std::size_t n) {
    ++g_allocations;
    return __libc_realloc(p, n);
}
/** @brief Counting `aligned_alloc`. */
void* aligned_alloc(std::size_t a, std::size_t n) {
    ++g_allocations;
    return __libc_memalign(a, n);
}
/** @brief Counting `posix_memalign`. */
int posix_memalign(void** out, std::size_t a, std::size_t n) {
    ++g_allocations;
    *out = __libc_memalign(a, n);
    return *out != nullptr ? 0 : 12;  // ENOMEM
}
/** @brief Plain `free`. */
void free(void* p) { __libc_free(p); }
}
#else
/** @brief Whether this build counts allocations (glibc, no sanitizer). */
inline constexpr bool kCountsAllocations = false;
/** @brief Allocation calls since process start (not counted on this build). */
static std::size_t g_allocations = 0;
#endif
/** @} */

namespace {

/** @brief Parse a hex literal into bytes (test inputs only; no validation). */
template <std::size_t N>
std::array<std::byte, N> hex(std::string_view s) {
    std::array<std::byte, N> out{};
    auto nib = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    for (std::size_t i = 0; i < N; ++i)
        out[i] = static_cast<std::byte>((nib(s[2 * i]) << 4) | nib(s[2 * i + 1]));
    return out;
}

/** @brief A 32-byte key whose byte i is `base + i` (the RFC-0038 Appendix A.2 inputs). */
noise::key32_t ramp(int base) {
    noise::key32_t k{};
    for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::byte>(base + int(i));
    return k;
}

/** @brief The bytes of @p s, for a test credential. */
std::span<const std::byte> bytes_of(std::string_view s) { return std::as_bytes(std::span(s)); }

/** @brief Device A's ed25519 public key (Appendix A, `ed25519-to-x25519`). */
constexpr std::string_view kEdA =
    "174553b456dddfc6908ecab1c101fe6ab21e2baa0617795b7d43a63482993fd5";
/** @brief Device A's X25519 public key. */
constexpr std::string_view kXA = "e240f142b821efa128c8a1b1ee98c5c2d0d6186429edeedd3cccde89f7bf754a";
/** @brief Device B's ed25519 public key. */
constexpr std::string_view kEdB =
    "cd14b37f956e953194ff7fb73b3d81dcc561d61a7538094b7c3e1a643ee5f3aa";
/** @brief Device B's X25519 public key. */
constexpr std::string_view kXB = "3de70cb2b9bb0bda3873d13e8a7cf4ea870dabeb296caa1dfce0a5f411c8d234";

/** @brief Counts the backend's X25519 work and its cipher keys, to show what runs when. */
struct census_t {
    static inline int sets = 0;   /**< @brief `dh_key_t::set` calls (key generation). */
    static inline int agrees = 0; /**< @brief `dh_key_t::agree` calls (Diffie-Hellman). */
    static inline int keyed = 0;  /**< @brief Ciphers holding a key now. */
};

/**
 * @brief The build's backend with its X25519 calls counted and its cipher keys tracked: a
 *        compile-time policy wrapping another, which is all an injected test seam needs to be.
 */
struct counting_crypto_t : crypto_t {
    /** @brief The wrapped key pair, counting each call. */
    struct dh_key_t : crypto_t::dh_key_t {
        /** @brief Counted `set`. */
        [[nodiscard]] bool set(const noise::key32_t& p, noise::key32_t& pub) {
            ++census_t::sets;
            return crypto_t::dh_key_t::set(p, pub);
        }
        /** @brief Counted `agree`. */
        [[nodiscard]] bool agree(const noise::key32_t& peer, noise::key32_t& out) const {
            ++census_t::agrees;
            return crypto_t::dh_key_t::agree(peer, out);
        }
    };
    /** @brief The wrapped cipher, tracking whether it holds a key. */
    struct aead_t : crypto_t::aead_t {
        bool holds = false; /**< @brief A key is set and not cleared since. */
        aead_t() = default;
        aead_t(const aead_t&) = delete;
        aead_t& operator=(const aead_t&) = delete;
        ~aead_t() { clear(); }
        /** @brief Tracked `set_key`. */
        [[nodiscard]] bool set_key(const noise::key32_t& k) {
            if (!holds) ++census_t::keyed;
            holds = true;
            return crypto_t::aead_t::set_key(k);
        }
        /** @brief Tracked `clear`. */
        void clear() {
            crypto_t::aead_t::clear();
            if (holds) --census_t::keyed;
            holds = false;
        }
    };
};
static_assert(noise::crypto_backend<counting_crypto_t>);

/** @brief Two devices' node keys (Appendix A devices A and B), with credentials. */
template <class B>
struct devices_t {
    noise::node_key_t<B> a; /**< @brief Device A, the initiator. */
    noise::node_key_t<B> b; /**< @brief Device B, the responder. */
    bool ok = false;        /**< @brief Both installed. */
    devices_t() {
        ok = B::init() && a.install_ed25519(ramp(0x60), hex<32>(kEdA)) &&
             b.install_ed25519(ramp(0x80), hex<32>(kEdB)) &&
             a.set_credential(bytes_of("credential of A")) &&
             b.set_credential(bytes_of("credential of device B"));
    }
};

/** @brief One completed handshake: both sides' transport ciphers and their handshake hashes. */
template <class B>
struct pair_t {
    noise::transport_cipher_t<B> initiator;   /**< @brief The initiator's session keys. */
    noise::transport_cipher_t<B> responder;   /**< @brief The responder's session keys. */
    noise::key32_t h_initiator{};             /**< @brief The initiator's handshake hash. */
    noise::key32_t h_responder{};             /**< @brief The responder's handshake hash. */
    noise::key32_t rs_initiator{};            /**< @brief The key the initiator holds for B. */
    noise::key32_t rs_responder{};            /**< @brief The key the responder holds for A. */
    std::vector<std::byte> cred_at_initiator; /**< @brief The credential A read. */
    std::vector<std::byte> cred_at_responder; /**< @brief The credential B read. */
    bool ok = false;                          /**< @brief Every step succeeded. */
};

/**
 * @brief Write the next message of @p w with @p cred as its credential (after a flags byte,
 *        except a first-contact first message, which is empty), seal a PSK first message's
 *        trailer, and read it with @p rd.
 * @return The payload @p rd read; empty and @p ok false on any failure.
 */
template <class B>
std::vector<std::byte> exchange(noise::handshake_t<B>& w, noise::handshake_t<B>& rd,
                                const noise::key32_t& e, std::uint8_t flags,
                                std::span<const std::byte> cred, const noise::key32_t& k_mac,
                                bool& ok) {
    const bool empty = w.index() == 0 && w.pattern().messages == 3;
    std::vector<std::byte> payload;
    if (!empty) {
        payload.push_back(static_cast<std::byte>(flags));
        payload.insert(payload.end(), cred.begin(), cred.end());
    }
    const bool trailer = w.index() == 0 && w.pattern().psk;
    std::vector<std::byte> d(w.message_bytes(payload.size()) +
                             (trailer ? noise::kTrailerBytes : 0));
    const auto n = w.write(e, payload, d);
    ok = ok && n && (!trailer || noise::seal_first_mac<B>(k_mac, 7, d));
    if (trailer) ok = ok && noise::check_first_mac<B>(k_mac, d).value_or(0) == 7;
    const auto got = rd.read(std::span(d).first(d.size() - (trailer ? noise::kTrailerBytes : 0)));
    ok = ok && got && std::ranges::equal(*got, payload);
    return got ? std::vector<std::byte>(got->begin(), got->end()) : std::vector<std::byte>{};
}

/** @brief Run @p pattern end to end between devices A and B with credentials both ways. */
template <class B>
void handshake(pair_t<B>& out, noise::pattern_t pattern) {
    devices_t<B> dev;
    out.ok = dev.ok;
    const noise::key32_t psk = ramp(0);
    noise::key32_t k_mac{};
    out.ok = out.ok && noise::first_mac_key<B>(psk, k_mac);
    noise::handshake_t<B> i(pattern, noise::role_t::INITIATOR, dev.a, psk, dev.b.public_key());
    noise::handshake_t<B> r(pattern, noise::role_t::RESPONDER, dev.b, psk, noise::key32_t{});
    const bool xx = pattern == noise::pattern_t::XXPSK3;
    const auto p1 = exchange(i, r, ramp(0x20), 1,
                             xx ? std::span<const std::byte>{} : dev.a.credential(), k_mac, out.ok);
    const auto p2 = exchange(r, i, ramp(0x40), 2,
                             xx ? dev.b.credential() : std::span<const std::byte>{}, k_mac, out.ok);
    std::vector<std::byte> p3;
    if (xx) p3 = exchange(i, r, ramp(0x20), 1, dev.a.credential(), k_mac, out.ok);
    out.ok = out.ok && i.done() && r.done() && i.split(out.initiator).has_value() &&
             r.split(out.responder).has_value();
    out.h_initiator = i.symmetric_state().handshake_hash();
    out.h_responder = r.symmetric_state().handshake_hash();
    out.rs_initiator = i.remote_static();
    out.rs_responder = r.remote_static();
    out.cred_at_initiator.assign(p2.begin() + (p2.empty() ? 0 : 1), p2.end());
    const auto& from_a = xx ? p3 : p1;
    out.cred_at_responder.assign(from_a.begin() + (from_a.empty() ? 0 : 1), from_a.end());
}

/** @brief The primitives: SHA-256 in two parts, SHA-512, HMAC, X25519 and the nonce layout. */
void test_primitives() {
    std::printf("Primitives (the build's backend):\n");
    check(crypto_t::init(), "the backend initialises");

    noise::key32_t h{};
    const std::array abc{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    const auto sha_abc =
        hex<32>("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    check(crypto_t::hash(abc, {}, h) && h == sha_abc, "SHA-256(\"abc\") is the FIPS 180-2 value");
    check(crypto_t::hash(std::span(abc).first(1), std::span(abc).subspan(1), h) && h == sha_abc,
          "SHA-256 of two parts is SHA-256 of their concatenation");
    std::array<std::byte, 64> h512{};
    check(crypto_t::hash512(abc, h512) &&
              h512 == hex<64>("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                              "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"),
          "SHA-512(\"abc\") is the FIPS 180-2 value");
    noise::key32_t mac{};
    check(noise::hmac_sha256(&crypto_t::hash, bytes_of("Jefe"),
                             bytes_of("what do ya want for nothing?"), mac) &&
              mac == hex<32>("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"),
          "HMAC-SHA-256 is RFC 4231 test case 2");
    std::vector<std::byte> big(1000, std::byte{0x5A});
    noise::key32_t mac_big{};
    check(noise::hmac_sha256(&crypto_t::hash, ramp(0), big, mac_big),
          "HMAC-SHA-256 takes a message of any length (1000 B)");

    const auto a_priv = hex<32>("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    const auto b_priv = hex<32>("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    const auto a_pub = hex<32>("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a");
    const auto b_pub = hex<32>("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f");
    const auto shared = hex<32>("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");
    crypto_t::dh_key_t a;
    crypto_t::dh_key_t b;
    noise::key32_t pa{};
    noise::key32_t pb{};
    noise::key32_t sa{};
    noise::key32_t sb{};
    check(a.set(a_priv, pa) && pa == a_pub && b.set(b_priv, pb) && pb == b_pub,
          "X25519 public keys are RFC 7748 §6.1's");
    check(a.agree(pb, sa) && b.agree(pa, sb) && sa == shared && sb == shared,
          "X25519 shared secret is RFC 7748 §6.1's, from both sides");

    constexpr auto n = noise::chachapoly_nonce(0x0807060504030201ULL);
    check(n == hex<12>("000000000102030405060708"),
          "the Noise nonce is 32 zero bits then the counter little-endian");
}

/** @brief The key map (RFC-0038 §6.2): both halves, and an identity whose halves disagree. */
void test_key_map() {
    std::printf("Key map (RFC-0038 §6.2):\n");
    const auto xa = noise::ed25519_to_x25519(hex<32>(kEdA));
    check(xa && *xa == hex<32>(kXA), "device A's ed25519 key maps to its X25519 key");
    check(!noise::ed25519_to_x25519(
              hex<32>("0100000000000000000000000000000000000000000000000000000000000000")),
          "the neutral element is refused");
    noise::node_key_t<crypto_t> k;
    check(k.install_ed25519(ramp(0x60), hex<32>(kEdA)) && k.installed() &&
              k.public_key() == hex<32>(kXA),
          "device A's seed and key install as one identity");
    noise::node_key_t<crypto_t> wrong;
    check(!wrong.install_ed25519(ramp(0x80), hex<32>(kEdA)) && !wrong.installed(),
          "a seed and a public key of two identities are refused");
    std::vector<std::byte> too_big(noise::kMaxCredentialBytes + 1);
    check(!k.set_credential(too_big) && k.set_credential(std::span(too_big).first(512)) &&
              k.credential().size() == 512,
          "a credential is at most 512 bytes");
}

/** @brief Both device patterns, and the client IK, complete with the same hash and keys, and
 *         each side holds the other's static key and credential. */
void test_handshake_round_trip() {
    std::printf("Handshake round trips:\n");
    for (const auto pattern :
         {noise::pattern_t::XXPSK3, noise::pattern_t::IKPSK2, noise::pattern_t::IK}) {
        const std::string name(noise::describe(pattern).name);
        pair_t<crypto_t> p;
        handshake(p, pattern);
        check(p.ok, name + ": every message and both splits succeed");
        check(p.h_initiator == p.h_responder, name + ": both sides reach the same handshake hash");
        check(p.rs_initiator == hex<32>(kXB) && p.rs_responder == hex<32>(kXA),
              name + ": each side holds the other's X25519 static key");
        const std::string_view ca(reinterpret_cast<const char*>(p.cred_at_responder.data()),
                                  p.cred_at_responder.size());
        check(ca == "credential of A", name + ": the responder read the initiator's credential");
        if (pattern == noise::pattern_t::XXPSK3) {
            const std::string_view cb(reinterpret_cast<const char*>(p.cred_at_initiator.data()),
                                      p.cred_at_initiator.size());
            check(cb == "credential of device B",
                  name + ": the initiator read the responder's credential");
        }
        std::array<std::byte, 64 + noise::kTransportOverhead> d{};
        const std::array frame{std::byte{0x01}, std::byte{0x00}, std::byte{0x04}, std::byte{0x00},
                               std::byte{'p'},  std::byte{'i'},  std::byte{'n'},  std::byte{'g'}};
        const auto n = p.initiator.seal(0, 1, frame, d);
        const auto hd = noise::parse_transport_header(std::span(d.data(), n.value_or(0)));
        const auto pt = hd ? p.responder.open(*hd, std::span(d.data(), *n))
                           : std::expected<std::span<std::byte>, noise::refusal_t>(
                                 std::unexpected(noise::refusal_t::MALFORMED));
        check(n && pt && std::equal(pt->begin(), pt->end(), frame.begin(), frame.end()),
              name + ": a frame sealed by the initiator opens at the responder");
    }
}

/** @brief The first-message MAC (RFC-0038 §7.2): sealed and checked with no X25519, refused
 *         on any changed byte or another PSK, and no cipher holds a key between calls. */
void test_first_mac() {
    std::printf("First-message MAC (RFC-0038 §7.2):\n");
    using B = counting_crypto_t;
    devices_t<B> dev;
    const noise::key32_t psk = ramp(0);
    noise::key32_t k_mac{};
    noise::key32_t k_other{};
    check(
        dev.ok && noise::first_mac_key<B>(psk, k_mac) && noise::first_mac_key<B>(ramp(1), k_other),
        "two MAC keys build");
    noise::handshake_t<B> i(noise::pattern_t::IKPSK2, noise::role_t::INITIATOR, dev.a, psk,
                            dev.b.public_key());
    std::vector<std::byte> payload{std::byte{1}};
    std::vector<std::byte> d(i.message_bytes(1) + noise::kTrailerBytes);
    check(i.write(ramp(0x20), payload, d).has_value() &&
              noise::seal_first_mac<B>(k_mac, 0x0102030405060708ULL, d) && d.size() == 122,
          "an IKpsk2 first message with no credential is 122 B with its trailer");
    census_t::sets = census_t::agrees = 0;
    const auto good = noise::check_first_mac<B>(k_mac, d);
    check(good && *good == 0x0102030405060708ULL, "the MAC verifies and the counter reads back");
    bool every_byte_refused = true;
    for (std::size_t byte = 0; byte < d.size(); ++byte) {
        auto t = d;
        t[byte] ^= std::byte{0x01};
        const auto r = noise::check_first_mac<B>(k_mac, t);
        every_byte_refused = every_byte_refused && !r && r.error() == noise::refusal_t::AUTH;
    }
    check(every_byte_refused,
          "a flipped bit anywhere, the type, the message, the counter or the "
          "MAC, is refused as AUTH");
    check(noise::check_first_mac<B>(k_other, d).error() == noise::refusal_t::AUTH,
          "under another PSK it is refused as AUTH");
    check(census_t::sets == 0 && census_t::agrees == 0, "no check above ran any X25519 work");
    check(census_t::keyed == 0, "and no cipher holds a key between handshake calls");
}

/** @brief Refusals: the wrong type, a damaged tag that leaves the handshake usable, an all-zero
 *         Diffie-Hellman, and a step out of order. */
void test_handshake_refusals() {
    std::printf("Handshake refusals:\n");
    devices_t<crypto_t> dev;
    const noise::key32_t psk = ramp(0);
    noise::handshake_t<crypto_t> i(noise::pattern_t::XXPSK3, noise::role_t::INITIATOR, dev.a, psk,
                                   noise::key32_t{});
    noise::handshake_t<crypto_t> r(noise::pattern_t::XXPSK3, noise::role_t::RESPONDER, dev.b, psk,
                                   noise::key32_t{});
    std::vector<std::byte> m1(i.message_bytes(0));
    check(dev.ok && i.write(ramp(0x20), {}, m1).has_value() && m1.size() == 49,
          "an XXpsk3 first message is 49 B before its trailer");
    check(i.write(ramp(0x20), {}, m1).error() == noise::refusal_t::STATE,
          "the initiator cannot write the second message");
    auto retyped = m1;
    retyped[0] = std::byte{0x28};
    check(r.read(retyped).error() == noise::refusal_t::MALFORMED,
          "a message under another pattern's type is MALFORMED");
    check(r.read(std::span(m1).first(48)).error() == noise::refusal_t::MALFORMED,
          "a message shorter than its fixed part is MALFORMED");
    auto damaged = m1;
    damaged[40] ^= std::byte{0x01};
    check(r.read(damaged).error() == noise::refusal_t::AUTH, "a damaged tag is AUTH");
    auto genuine = m1;
    check(r.read(genuine).has_value(), "and the genuine message is still read after it");

    std::vector<std::byte> m2(r.message_bytes(1));
    const std::array flags{std::byte{0x02}};
    check(r.write(ramp(0x40), flags, m2).has_value(), "the responder writes its second message");
    auto low = m2;
    std::fill(low.begin() + 1, low.begin() + 1 + noise::kDhLen, std::byte{0});
    check(i.read(low).error() == noise::refusal_t::LOW_ORDER,
          "a second message whose ephemeral key is zero is refused as LOW_ORDER");
    check(i.read(m2).has_value(), "and the genuine second message is still read after it");
    noise::transport_cipher_t<crypto_t> t;
    check(i.split(t).error() == noise::refusal_t::STATE,
          "a split before the last message is refused");
}

/** @brief Transport messages: layout, in place and out of place, tampering, the nonce bound. */
void test_transport() {
    std::printf("Transport messages:\n");
    pair_t<crypto_t> p;
    handshake(p, noise::pattern_t::IKPSK2);
    check(p.ok, "a session is established");

    const std::vector<std::byte> empty;
    std::array<std::byte, noise::kTransportOverhead> conf{};
    const auto n0 = p.initiator.seal(0, 0, empty, conf);
    const auto h0 = noise::parse_transport_header(conf);
    const auto e0 = p.responder.open(h0.value_or(noise::transport_header_t{}), conf);
    check(n0 && *n0 == 25 && h0 && e0 && e0->empty(),
          "an empty confirmation is 25 B and opens empty");

    // In place: the frame already sits at the datagram's payload offset.
    std::vector<std::byte> d(16384 + noise::kTransportOverhead);
    for (std::size_t k = 0; k < 16384; ++k)
        d[noise::kTransportHeaderBytes + k] = static_cast<std::byte>(k * 7);
    const std::vector<std::byte> want(d.begin() + noise::kTransportHeaderBytes,
                                      d.end() - noise::kTagLen);
    const auto sealed =
        p.responder.seal(1, 5, std::span(d).subspan(noise::kTransportHeaderBytes, 16384), d);
    check(sealed && *sealed == d.size() && d[0] == std::byte{0x05},
          "a 16 KiB frame seals in place under key phase 1 (type 0x05)");
    const auto hd = noise::parse_transport_header(d);
    const auto opened = p.initiator.open(hd.value_or(noise::transport_header_t{}), d);
    check(hd && opened && std::equal(opened->begin(), opened->end(), want.begin(), want.end()),
          "and opens in place to the same frame");

    // Tampering: the nonce, the ciphertext and the tag each fail the tag check.
    std::array<std::byte, 64 + noise::kTransportOverhead> g{};
    std::array<std::byte, 64> f{};
    f.fill(std::byte{0x5A});
    (void)p.initiator.seal(0, 3, f, g);
    bool all_refused = true;
    for (std::size_t byte = 1; byte < g.size(); ++byte) {
        auto t = g;
        t[byte] ^= std::byte{0x10};
        const auto th = noise::parse_transport_header(t);
        all_refused = all_refused && (!th || !p.responder.open(*th, t));
    }
    check(all_refused, "a flipped bit in the nonce, ciphertext or tag is refused");

    // Layout refusals, before any decryption.
    check(noise::parse_transport_header(std::span(g).first(24)).error() ==
              noise::refusal_t::MALFORMED,
          "a transport datagram below 25 B is MALFORMED");
    auto t = g;
    t[0] = std::byte{0x03};
    check(noise::parse_transport_header(t).error() == noise::refusal_t::MALFORMED,
          "a reserved type byte is MALFORMED");
    t = g;
    t[8] = std::byte{0x40};  // nonce = 2^62 (byte 7 of the LE nonce)
    check(noise::parse_transport_header(t).error() == noise::refusal_t::NONCE_BOUND,
          "a nonce of 2^62 is refused before decryption");
    check(p.initiator.seal(0, noise::kNonceLimit, f, g).error() == noise::refusal_t::NONCE_BOUND,
          "sealing at nonce 2^62 is refused");
    check(p.initiator.seal(2, 0, f, g).error() == noise::refusal_t::MALFORMED,
          "a key phase other than 0 or 1 is refused");
    check(p.initiator.seal(0, 0, f, std::span(g).first(64 + 24)).error() ==
              noise::refusal_t::MALFORMED,
          "a destination below frame + 25 B is refused");
}

/**
 * @brief Allocations: none for a first message's MAC check and none per frame, on every backend
 *        (RFC-0038 §7.2); the per-handshake and per-session costs are reported.
 */
void test_allocations() {
    std::printf("Allocations (process-wide malloc count):\n");
    if (!kCountsAllocations) {
        std::printf("  [SKIP] not counted on this build (sanitizer or non-glibc)\n");
        return;
    }
    devices_t<crypto_t> dev;
    const noise::key32_t psk = ramp(0);
    noise::key32_t k_mac{};
    (void)noise::first_mac_key<crypto_t>(psk, k_mac);
    noise::handshake_t<crypto_t> i(noise::pattern_t::IKPSK2, noise::role_t::INITIATOR, dev.a, psk,
                                   dev.b.public_key());
    std::vector<std::byte> payload{std::byte{1}};
    std::vector<std::byte> m1(i.message_bytes(1) + noise::kTrailerBytes);
    std::size_t mark = g_allocations;
    (void)i.write(ramp(0x20), payload, m1);
    (void)noise::seal_first_mac<crypto_t>(k_mac, 9, m1);
    const std::size_t init_first = g_allocations - mark;

    mark = g_allocations;
    const auto counter = noise::check_first_mac<crypto_t>(k_mac, m1);
    const std::size_t mac_cost = g_allocations - mark;
    noise::key32_t k_other{};
    (void)noise::first_mac_key<crypto_t>(ramp(1), k_other);
    mark = g_allocations;
    const auto refused = noise::check_first_mac<crypto_t>(k_other, m1);
    const std::size_t refused_cost = g_allocations - mark;
    check(counter && mac_cost == 0, "a first message's MAC is checked with no allocation");
    check(!refused && refused_cost == 0, "one under another PSK is refused with no allocation");

    mark = g_allocations;
    noise::handshake_t<crypto_t> r(noise::pattern_t::IKPSK2, noise::role_t::RESPONDER, dev.b, psk,
                                   noise::key32_t{});
    (void)r.read(std::span(m1).first(m1.size() - noise::kTrailerBytes));
    std::vector<std::byte> m2(r.message_bytes(1));
    const std::array flags{std::byte{0x02}};
    (void)r.write(ramp(0x40), flags, m2);
    const std::size_t resp = g_allocations - mark;
    mark = g_allocations;
    noise::transport_cipher_t<crypto_t> ti;
    noise::transport_cipher_t<crypto_t> tr_;
    const std::size_t session_ciphers = (g_allocations - mark) / 2;
    (void)r.split(tr_);
    mark = g_allocations;
    (void)i.read(m2);
    const bool split_ok = i.split(ti).has_value();
    const std::size_t init_second = g_allocations - mark;
    std::printf(
        "  [INFO] %s: per session ciphers %zu, initiator handshake %zu, responder handshake %zu\n",
        crypto_t::kName, session_ciphers, init_first + init_second, resp);
    check(split_ok, "the counted handshake completes");

    bool zero_per_frame = true;
    for (const std::size_t size : {std::size_t{0}, std::size_t{64}, std::size_t{1024},
                                   std::size_t{4096}, std::size_t{16384}, std::size_t{65519}}) {
        std::vector<std::byte> d(size + noise::kTransportOverhead);
        const std::size_t before = g_allocations;
        bool ok = true;
        for (std::uint64_t n = 0; n < 64; ++n) {
            const auto s =
                ti.seal(0, n, std::span(d).subspan(noise::kTransportHeaderBytes, size), d);
            const auto h = noise::parse_transport_header(d);
            ok = ok && s && h && tr_.open(*h, d);
        }
        const std::size_t per = g_allocations - before;
        std::printf("  [INFO] %s: %zu B frame, 64 seal+open: %zu allocations\n", crypto_t::kName,
                    size, per);
        zero_per_frame = zero_per_frame && ok && per == 0;
    }
    check(zero_per_frame, "seal and open allocate nothing, 0 B to 65519 B frames");
}

}  // namespace

/**
 * @brief The portable key map refuses and accepts exactly the keys libsodium's
 *        `crypto_sign_ed25519_pk_to_curve25519` does, and maps the accepted ones to the same
 *        X25519 key (maintainer decision 2026-12-25, #3336): valid keys, the identity, the
 *        eight torsion encodings of libsodium's blocklist (small order), the mixed-order key of
 *        RFC-0038 §6.2's refused set, and non-canonical encodings. On another backend the same
 *        set is checked against the verdicts libsodium gave when the vectors were generated.
 */
void test_key_map_against_libsodium() {
    struct case_t {
        const char* hex; /**< @brief The ed25519 public key. */
        bool accepted;   /**< @brief libsodium's verdict. */
    };
    static constexpr std::array<case_t, 13> kCases = {{
        {"174553b456dddfc6908ecab1c101fe6ab21e2baa0617795b7d43a63482993fd5", true},
        {"cd14b37f956e953194ff7fb73b3d81dcc561d61a7538094b7c3e1a643ee5f3aa", true},
        {"cd14b37f956e953194ff7fb73b3d81dcc561d61a7538094b7c3e1a643ee5f32a", true},
        {"0100000000000000000000000000000000000000000000000000000000000000", false},
        {"ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f", false},
        {"0000000000000000000000000000000000000000000000000000000000000000", false},
        {"0000000000000000000000000000000000000000000000000000000000000080", false},
        {"c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a", false},
        {"26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05", false},
        {"20eb4c806a916ace6b008048c4c27e233a9e29e58ac7f6b483c1e59bc11a0c55", false},
        {"edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f", false},
        {"eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f", false},
        {"0100000000000000000000000000000000000000000000000000000000000080", false},
    }};
    for (const case_t& c : kCases) {
        const auto a = hex<32>(c.hex);
        const std::optional<noise::key32_t> ours = noise::ed25519_to_x25519(a);
        check(ours.has_value() == c.accepted,
              std::string("key map verdict matches libsodium's for ") + c.hex);
#if defined(LIBTRACER_NOISE_CRYPTO_SODIUM)
        noise::key32_t theirs{};
        const bool lib = crypto_sign_ed25519_pk_to_curve25519(
                             reinterpret_cast<unsigned char*>(theirs.data()),
                             reinterpret_cast<const unsigned char*>(a.data())) == 0;
        check(lib == c.accepted && (!lib || (ours && *ours == theirs)),
              std::string("libsodium agrees, live, on ") + c.hex);
#endif
    }
}

int main() {
    test_primitives();
    test_key_map();
    test_key_map_against_libsodium();
    test_handshake_round_trip();
    test_first_mac();
    test_handshake_refusals();
    test_transport();
    test_allocations();
    return tr::testing::summary("security_noise_test");
}
