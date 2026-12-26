/**
 * @file
 * @brief The CWT verifier policy (#1995): a CWT (RFC 8392) signed with COSE_Sign1 (RFC 9052)
 *        under Ed25519, checked against an issuer set and a revocation list held as graph data.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * An optional policy module behind the verifier seam (RFC-0038 §6.9, #1994): it meets
 * `tr::net::noise::verifier_policy`, so a Noise link's identity host calls its `verify`. It is
 * outside core: core links no crypto and no CBOR, and a build that does not select this module
 * compiles none of it. It is header-only and links no crypto library of its own: Ed25519 comes
 * through the Noise link's crypto backend `B` (`noise::ed25519_verify`, the seam's one acceptance
 * policy over `B::ed25519_verify`), and the `cnf` key map is the Noise module's
 * `ed25519_to_x25519`, so a build that already has Noise pays only for the CBOR parse and the
 * policy (maintainer rulings of 2026-12-25 on #1995, among them ruling 397).
 *
 * `verify(static_key, credential)` accepts the credential only when all of these hold, and
 * answers the credential's role as the subject token, or `std::nullopt` for a refusal; `judge`
 * is the same check with the refusal's reason:
 *
 * - the credential is a well-formed COSE_Sign1 (optionally tagged 61 and/or 18) whose protected
 *   header names EdDSA (`alg` −8) and no `crit`, and whose payload is a CWT claims map;
 * - `cnf` (RFC 8747) holds a COSE_Key (OKP, Ed25519 or X25519) that equals the session's proven
 *   static key, compared in X25519 form (an Ed25519 key is mapped by RFC-0038 §6.2 first);
 * - `iss` names an issuer in the issuer set, and the signature verifies under that issuer's key;
 * - `exp`, when present, is later than the application's `now` (the module reads no clock);
 * - the static key is not on the revocation list.
 *
 * The role is the `sub` claim, 1 to `noise::kSubjectChars` (32) bytes. Rights stay in the device's
 * ACL (ADR-0086): the token carries none.
 *
 * **The policy data is graph data.** Two STORED_VALUE vertices the application registers and
 * names in @ref tr::net::cwt::verifier_config_t hold the issuer set and the revocation list, as
 * flat arrays of fixed-size records (@ref tr::net::cwt::kIssuerRecordBytes, @ref
 * tr::net::cwt::kRevokedRecordBytes). An ordinary write replaces either list at run time, and the
 * next `verify` reads it; who may write them is the vertices' ACL. A vertex never written is an
 * empty list. A value that is not a whole number of records refuses every credential (@ref
 * tr::net::cwt::refusal_t::BAD_POLICY_DATA), so a damaged list never reads as a shorter one.
 *
 * **Cost.** Nothing is allocated. `verify` reads the two vertices lock-free, and its one buffer
 * is the COSE `Sig_structure` on the caller's stack, `Cap + 24` bytes. Cheap refusals come
 * first: size, revocation, parse, `cnf`, `exp`, issuer; the signature check is last.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>

#include "libtracer/core/graph.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/value.hpp"
#include "libtracer/noise/ed25519.hpp"
#include "libtracer/noise/identity_key.hpp"
#include "libtracer/noise/verifier.hpp"

namespace tr::net::cwt {

/** @brief The largest credential on the wire, in bytes (RFC-0038 §5.2, §6.5). */
inline constexpr std::size_t kCredentialWireMax = 512;

/** @brief The receive cap a NARROW build uses by default (RFC-0038 §6.5). */
inline constexpr std::size_t kNarrowCredentialCap = 256;

/** @brief Bytes of an issuer name in an issuer record: an `iss` longer than this matches none. */
inline constexpr std::size_t kIssuerNameBytes = 8;

/**
 * @brief One issuer record: the `iss` name, zero-padded to @ref kIssuerNameBytes, then the
 *        issuer's 32-byte Ed25519 public key.
 */
inline constexpr std::size_t kIssuerRecordBytes = kIssuerNameBytes + 32;

/** @brief One revocation record: a revoked static key, 32 bytes in X25519 form. */
inline constexpr std::size_t kRevokedRecordBytes = 32;

/** @brief `now` when the application supplied none: every credential with an `exp` is refused. */
inline constexpr std::uint64_t kNowUnknown = ~std::uint64_t{0};

/** @brief Why `judge` refused a credential. Never sent to the peer (RFC-0038 §9.3). */
enum class refusal_t : std::uint8_t {
    OVERSIZE,        /**< @brief Longer than the build's receive cap. */
    MALFORMED,       /**< @brief Empty, not the COSE_Sign1/CWT shape above, or a bad claim. */
    REVOKED,         /**< @brief The static key is on the revocation list. */
    CNF_MISMATCH,    /**< @brief `cnf` names a key other than the session's static key. */
    EXPIRED,         /**< @brief `exp` is at or before `now`, or `now` is unknown. */
    UNKNOWN_ISSUER,  /**< @brief `iss` is not in the issuer set. */
    BAD_SIGNATURE,   /**< @brief The signature does not verify under the issuer's key. */
    BAD_POLICY_DATA, /**< @brief An issuer set or revocation list value is not whole records. */
};

/** @brief The application's clock, read only for a credential that carries `exp`. */
using now_fn_t = std::uint64_t (*)(void* ctx);

/**
 * @brief Where the policy finds its state: the graph, its two list vertices, and `now`.
 *
 * Both vertices must be registered (STORED_VALUE) before the first `verify`, and the graph must
 * outlive the verifier. These four members are the whole configuration surface.
 */
struct verifier_config_t {
    const tr::graph::graph_t* graph;    /**< @brief The graph that holds both lists. */
    tr::graph::vertex_handle_t issuers; /**< @brief The issuer set (@ref kIssuerRecordBytes). */
    tr::graph::vertex_handle_t revoked; /**< @brief The revocation list (32-byte records). */
    /**
     * @brief The application's `now` in seconds since the Unix epoch, the unit of `exp`
     *        (RFC 8392 NumericDate). Unset, `now` is @ref kNowUnknown.
     */
    tr::graph::graph_hook_t<now_fn_t> now{};
};

namespace detail {

/**
 * @brief A bounded, forward-only CBOR (RFC 8949) reader over one span.
 *
 * Definite lengths only: an indefinite length, a reserved additional-information value or a
 * length past the end of the input fails the read.
 */
class cbor_reader_t {
   public:
    /** @brief Read @p in from its first byte. */
    explicit cbor_reader_t(std::span<const std::byte> in) noexcept : in_(in) {}

    /** @brief A data item's head: its major type and its argument. */
    struct head_t {
        std::uint8_t major = 0; /**< @brief 0 to 7. */
        std::uint64_t arg = 0;  /**< @brief The value, length, count or tag number. */
    };

    /** @brief Read the next item's head; false on a malformed or truncated head. */
    [[nodiscard]] bool head(head_t& h) noexcept {
        if (pos_ >= in_.size()) return false;
        const auto ib = std::to_integer<std::uint8_t>(in_[pos_++]);
        h.major = static_cast<std::uint8_t>(ib >> 5);
        const std::uint8_t ai = ib & 0x1F;
        if (ai < 24) {
            h.arg = ai;
            return true;
        }
        if (ai > 27) return false;  // reserved, or an indefinite length
        const std::size_t n = std::size_t{1} << (ai - 24);
        if (in_.size() - pos_ < n) return false;
        h.arg = 0;
        for (std::size_t i = 0; i < n; ++i)
            h.arg = (h.arg << 8) | std::to_integer<std::uint8_t>(in_[pos_++]);
        return true;
    }

    /** @brief Take the next @p n bytes as @p out; false past the end. */
    [[nodiscard]] bool take(std::uint64_t n, std::span<const std::byte>& out) noexcept {
        if (in_.size() - pos_ < n) return false;
        out = in_.subspan(pos_, static_cast<std::size_t>(n));
        pos_ += static_cast<std::size_t>(n);
        return true;
    }

    /** @brief Read a head of major type @p major; false on any other. */
    [[nodiscard]] bool expect(std::uint8_t major, std::uint64_t& arg) noexcept {
        head_t h;
        if (!head(h) || h.major != major) return false;
        arg = h.arg;
        return true;
    }

    /** @brief Read a byte or text string of major type @p major. */
    [[nodiscard]] bool string(std::uint8_t major, std::span<const std::byte>& out) noexcept {
        std::uint64_t n = 0;
        return expect(major, n) && take(n, out);
    }

    /** @brief Read an integer (major type 0 or 1) as a signed value; false on anything else. */
    [[nodiscard]] bool integer(std::int64_t& v) noexcept {
        head_t h;
        if (!head(h) || h.major > 1 || h.arg > static_cast<std::uint64_t>(INT64_MAX)) return false;
        v = h.major == 0 ? static_cast<std::int64_t>(h.arg) : -1 - static_cast<std::int64_t>(h.arg);
        return true;
    }

    /**
     * @brief Skip the rest of an item whose head @p h was just read, nested items included.
     *
     * Iterative: it counts the items still owed, so nesting costs no stack. A count larger
     * than the bytes left cannot be met, since every item takes at least one byte, and fails.
     */
    [[nodiscard]] bool skip_after(head_t h) noexcept {
        std::uint64_t owed = 0;
        for (;;) {
            std::span<const std::byte> unused;
            if (h.major == 2 || h.major == 3) {
                if (!take(h.arg, unused)) return false;
            } else if (h.major == 4 || h.major == 5 || h.major == 6) {
                const std::uint64_t items = h.major == 6 ? 1 : h.major == 5 ? h.arg * 2 : h.arg;
                if (h.arg > in_.size() || items > in_.size() - pos_) return false;
                owed += items;
            }
            if (owed == 0) return true;
            --owed;
            if (!head(h)) return false;
        }
    }

    /** @brief Skip the next item whole. */
    [[nodiscard]] bool skip() noexcept {
        head_t h;
        return head(h) && skip_after(h);
    }

    /** @brief The major type of the next item, without consuming it; 0xFF at the end. */
    [[nodiscard]] std::uint8_t peek_major() const noexcept {
        return pos_ < in_.size()
                   ? static_cast<std::uint8_t>(std::to_integer<std::uint8_t>(in_[pos_]) >> 5)
                   : std::uint8_t{0xFF};
    }

    /** @brief True when every byte has been read. */
    [[nodiscard]] bool at_end() const noexcept { return pos_ == in_.size(); }

   private:
    std::span<const std::byte> in_; /**< @brief The input, borrowed. */
    std::size_t pos_ = 0;           /**< @brief The next byte to read. */
};

/** @brief What the parse of a credential yields: borrowed views into it. */
struct cwt_view_t {
    std::span<const std::byte> protected_bytes; /**< @brief The protected header's bstr body. */
    std::span<const std::byte> payload;         /**< @brief The claims map's bstr body. */
    std::span<const std::byte> signature;       /**< @brief 64 bytes. */
    std::span<const std::byte> iss;             /**< @brief The `iss` text. */
    std::span<const std::byte> sub;             /**< @brief The `sub` text: the role. */
    std::span<const std::byte> cnf_x;           /**< @brief The `cnf` key's 32 bytes. */
    bool cnf_is_ed25519 = false;                /**< @brief `crv` 6 (else 4, X25519). */
    bool has_exp = false;                       /**< @brief Whether `exp` was present. */
    std::uint64_t exp = 0;                      /**< @brief `exp`, NumericDate seconds. */
};

/** @name The COSE claim and header labels this policy reads */
/** @{ */
inline constexpr std::int64_t kIss = 1;     /**< @brief CWT `iss`. */
inline constexpr std::int64_t kSub = 2;     /**< @brief CWT `sub`. */
inline constexpr std::int64_t kExp = 4;     /**< @brief CWT `exp`. */
inline constexpr std::int64_t kCnf = 8;     /**< @brief CWT `cnf` (RFC 8747). */
inline constexpr std::int64_t kAlg = 1;     /**< @brief COSE header `alg`. */
inline constexpr std::int64_t kCrit = 2;    /**< @brief COSE header `crit`. */
inline constexpr std::int64_t kEdDsa = -8;  /**< @brief COSE algorithm EdDSA. */
inline constexpr std::int64_t kCoseKey = 1; /**< @brief `cnf` member holding a COSE_Key. */
inline constexpr std::int64_t kKty = 1;     /**< @brief COSE_Key `kty`. */
inline constexpr std::int64_t kOkp = 1;     /**< @brief `kty` OKP. */
inline constexpr std::int64_t kCrv = -1;    /**< @brief COSE_Key `crv`. */
inline constexpr std::int64_t kX = -2;      /**< @brief COSE_Key `x`. */
inline constexpr std::int64_t kX25519 = 4;  /**< @brief `crv` X25519. */
inline constexpr std::int64_t kEd25519 = 6; /**< @brief `crv` Ed25519. */
/** @} */

/** @brief Parse the COSE_Key inside `cnf` into @p out: OKP, Ed25519 or X25519, 32-byte `x`. */
[[nodiscard]] inline bool parse_cose_key(cbor_reader_t& r, cwt_view_t& out) noexcept {
    std::uint64_t n = 0;
    if (!r.expect(5, n)) return false;
    std::int64_t kty = 0;
    std::int64_t crv = 0;
    for (; n > 0; --n) {
        std::int64_t key = 0;
        if (!r.integer(key)) return false;
        if (key == kKty) {
            if (!r.integer(kty)) return false;
        } else if (key == kCrv) {
            if (!r.integer(crv)) return false;
        } else if (key == kX) {
            if (!r.string(2, out.cnf_x)) return false;
        } else if (!r.skip()) {
            return false;
        }
    }
    out.cnf_is_ed25519 = crv == kEd25519;
    return kty == kOkp && (crv == kEd25519 || crv == kX25519) && out.cnf_x.size() == 32;
}

/** @brief Parse the claims map; each claim this policy reads at most once. */
[[nodiscard]] inline bool parse_claims(std::span<const std::byte> payload,
                                       cwt_view_t& out) noexcept {
    cbor_reader_t r{payload};
    std::uint64_t n = 0;
    if (!r.expect(5, n)) return false;
    unsigned seen = 0;
    for (; n > 0; --n) {
        cbor_reader_t::head_t k;
        if (!r.head(k)) return false;
        if (k.major > 1) {  // a text or other non-integer label: not one this policy reads
            if (!r.skip_after(k) || !r.skip()) return false;
            continue;
        }
        const std::int64_t key = k.major == 0 && k.arg <= 8 ? static_cast<std::int64_t>(k.arg) : 0;
        const unsigned bit = key > 0 ? 1U << key : 0U;
        if ((seen & bit) != 0) return false;  // a duplicate claim is ambiguous: refuse it
        seen |= bit;
        bool ok = true;
        if (key == kIss) {
            ok = r.string(3, out.iss);
        } else if (key == kSub) {
            ok = r.string(3, out.sub);
        } else if (key == kExp) {
            ok = r.expect(0, out.exp);
            out.has_exp = true;
        } else if (key == kCnf) {
            std::uint64_t m = 0;
            ok = r.expect(5, m);
            bool key_found = false;
            for (; ok && m > 0; --m) {
                std::int64_t member = 0;
                ok = r.integer(member);
                if (ok && member == kCoseKey && !key_found) {
                    ok = parse_cose_key(r, out);
                    key_found = true;
                } else if (ok) {
                    ok = r.skip();
                }
            }
            ok = ok && key_found;
        } else {
            ok = r.skip();
        }
        if (!ok) return false;
    }
    constexpr unsigned kRequired = (1U << kIss) | (1U << kSub) | (1U << kCnf);
    return r.at_end() && (seen & kRequired) == kRequired;
}

/** @brief Parse @p cred as a tagged or untagged COSE_Sign1 carrying a CWT. */
[[nodiscard]] inline bool parse_cose_sign1(std::span<const std::byte> cred,
                                           cwt_view_t& out) noexcept {
    cbor_reader_t r{cred};
    cbor_reader_t::head_t h;
    if (!r.head(h)) return false;
    if (h.major == 6 && h.arg == 61 && !r.head(h)) return false;  // CWT tag (RFC 8392 §6)
    if (h.major == 6 && h.arg == 18 && !r.head(h)) return false;  // COSE_Sign1 tag
    if (h.major != 4 || h.arg != 4) return false;
    if (!r.string(2, out.protected_bytes)) return false;
    if (r.peek_major() != 5 || !r.skip()) return false;  // the unprotected header, unread
    if (!r.string(2, out.payload) || !r.string(2, out.signature)) return false;
    if (!r.at_end() || out.signature.size() != 64) return false;

    cbor_reader_t p{out.protected_bytes};
    std::uint64_t n = 0;
    if (!p.expect(5, n)) return false;
    std::int64_t alg = 0;
    unsigned algs = 0;  // exactly one `alg`: a repeated one is ambiguous
    for (; n > 0; --n) {
        std::int64_t key = 0;
        if (!p.integer(key) || key == kCrit) return false;  // no critical parameter is understood
        algs += key == kAlg ? 1U : 0U;
        if (key == kAlg ? !p.integer(alg) : !p.skip()) return false;
    }
    return p.at_end() && algs == 1 && alg == kEdDsa && parse_claims(out.payload, out);
}

/** @brief Write a CBOR head for @p major and @p arg (a length below 65536) at @p at. */
[[nodiscard]] inline std::size_t put_head(std::byte* at, std::uint8_t major,
                                          std::size_t arg) noexcept {
    const auto m = static_cast<std::byte>(major << 5);
    if (arg < 24) {
        at[0] = m | static_cast<std::byte>(arg);
        return 1;
    }
    if (arg < 256) {
        at[0] = m | std::byte{24};
        at[1] = static_cast<std::byte>(arg);
        return 2;
    }
    at[0] = m | std::byte{25};
    at[1] = static_cast<std::byte>(arg >> 8);
    at[2] = static_cast<std::byte>(arg);
    return 3;
}

/** @brief How a scan of a list vertex ended. */
enum class scan_t : std::uint8_t {
    MISS, /**< @brief No record matched (or the list is empty). */
    HIT,  /**< @brief A record matched. */
    BAD,  /**< @brief The value is not whole records, or not in host memory. */
};

/**
 * @brief Scan the fixed-size records of @p v's value, across its links, until @p match says so.
 *
 * Each record is copied to a stack buffer of @p N bytes, so a record split across two links
 * reads like any other.
 */
template <std::size_t N, class Match>
[[nodiscard]] scan_t scan_records(const tr::graph::graph_t& g, tr::graph::vertex_handle_t v,
                                  Match&& match) {
    const auto value = g.read(v);
    if (!value) return value.error() == tr::graph::status_t::NOT_FOUND ? scan_t::MISS : scan_t::BAD;
    if ((*value)->total_length() % N != 0 || !(*value)->all_host()) return scan_t::BAD;
    std::array<std::byte, N> record{};
    std::size_t fill = 0;
    for (const tr::view::view_t& link : (*value)->links()) {
        for (const std::byte b : link.bytes()) {
            record[fill++] = b;
            if (fill < N) continue;
            fill = 0;
            if (match(std::span<const std::byte, N>{record})) return scan_t::HIT;
        }
    }
    return scan_t::MISS;
}

}  // namespace detail

/**
 * @brief The CWT/COSE_Sign1 Ed25519 verifier policy.
 *
 * @tparam B   The Noise link's crypto backend (`noise::default_crypto_t` in a build that names
 *             one), which verifies Ed25519 (`noise::ed25519_backend`).
 * @tparam Cap The build's credential receive cap (RFC-0038 §6.5): @ref kNarrowCredentialCap
 *             by default, @ref kCredentialWireMax on a MID or WIDE build. It sizes the stack
 *             buffer `verify` uses.
 *
 * @note `judge` and `verify` are `const` and holds no state between calls, so any thread may call
 * it; the lists are read through the graph's lock-free value path.
 */
template <class B, std::size_t Cap = kNarrowCredentialCap>
    requires noise::ed25519_backend<B>
class verifier_t {
    static_assert(Cap >= 1 && Cap <= kCredentialWireMax, "RFC-0038 §6.5: 1 <= C <= 512");

   public:
    /**
     * @brief The verifier over @p config. The backend's `init()` is the Noise link's to call.
     */
    explicit verifier_t(const verifier_config_t& config) noexcept : config_(config) {}

    /**
     * @brief Map @p static_key and @p credential to a subject token, or refuse with a reason.
     *
     * @param static_key The handshake's proven remote static key, X25519 form.
     * @param credential The opaque credential, borrowed for the call.
     */
    [[nodiscard]] std::expected<noise::subject_t, refusal_t> judge(
        const noise::static_key_t& static_key, std::span<const std::byte> credential) const {
        if (credential.size() > Cap) return std::unexpected(refusal_t::OVERSIZE);

        const detail::scan_t revoked = detail::scan_records<kRevokedRecordBytes>(
            *config_.graph, config_.revoked,
            [&](std::span<const std::byte, kRevokedRecordBytes> r) {
                return std::memcmp(r.data(), static_key.data(), 32) == 0;
            });
        if (revoked == detail::scan_t::BAD) return std::unexpected(refusal_t::BAD_POLICY_DATA);
        if (revoked == detail::scan_t::HIT) return std::unexpected(refusal_t::REVOKED);

        detail::cwt_view_t cwt;
        if (!detail::parse_cose_sign1(credential, cwt) || cwt.iss.empty() || cwt.sub.empty() ||
            cwt.sub.size() > noise::kSubjectChars || tr::graph::is_reserved_subject(cwt.sub)) {
            return std::unexpected(refusal_t::MALFORMED);
        }

        // RFC-0038 §6.2: compare in X25519 form, mapping an Ed25519 `cnf` key first.
        noise::key32_t cnf{};
        std::memcpy(cnf.data(), cwt.cnf_x.data(), 32);
        if (cwt.cnf_is_ed25519) {
            const std::optional<noise::key32_t> mapped = noise::ed25519_to_x25519(cnf);
            if (!mapped) return std::unexpected(refusal_t::MALFORMED);
            cnf = *mapped;
        }
        if (cnf != static_key) return std::unexpected(refusal_t::CNF_MISMATCH);

        if (cwt.has_exp) {
            const std::uint64_t now =
                config_.now.fn != nullptr ? config_.now.fn(config_.now.ctx) : kNowUnknown;
            if (now == kNowUnknown || now >= cwt.exp) return std::unexpected(refusal_t::EXPIRED);
        }

        noise::key32_t issuer_key{};
        const detail::scan_t issuer = detail::scan_records<kIssuerRecordBytes>(
            *config_.graph, config_.issuers, [&](std::span<const std::byte, kIssuerRecordBytes> r) {
                if (cwt.iss.size() > kIssuerNameBytes) return false;
                if (std::memcmp(r.data(), cwt.iss.data(), cwt.iss.size()) != 0) return false;
                for (std::size_t i = cwt.iss.size(); i < kIssuerNameBytes; ++i)
                    if (r[i] != std::byte{0}) return false;
                std::memcpy(issuer_key.data(), r.data() + kIssuerNameBytes, 32);
                return true;
            });
        if (issuer == detail::scan_t::BAD) return std::unexpected(refusal_t::BAD_POLICY_DATA);
        if (issuer == detail::scan_t::MISS) return std::unexpected(refusal_t::UNKNOWN_ISSUER);

        // Sig_structure = ["Signature1", protected, h'', payload] (RFC 9052 §4.4).
        std::array<std::byte, Cap + 24> tbs;
        std::size_t n = detail::put_head(tbs.data(), 4, 4);
        n += detail::put_head(tbs.data() + n, 3, 10);
        std::memcpy(tbs.data() + n, "Signature1", 10);
        n += 10;
        n += detail::put_head(tbs.data() + n, 2, cwt.protected_bytes.size());
        std::memcpy(tbs.data() + n, cwt.protected_bytes.data(), cwt.protected_bytes.size());
        n += cwt.protected_bytes.size();
        n += detail::put_head(tbs.data() + n, 2, 0);
        n += detail::put_head(tbs.data() + n, 2, cwt.payload.size());
        std::memcpy(tbs.data() + n, cwt.payload.data(), cwt.payload.size());
        n += cwt.payload.size();
        if (!noise::ed25519_verify<B>(issuer_key, std::span<const std::byte>{tbs.data(), n},
                                      cwt.signature.template first<64>())) {
            return std::unexpected(refusal_t::BAD_SIGNATURE);
        }

        return *noise::subject_t::of(
            {reinterpret_cast<const char*>(cwt.sub.data()), cwt.sub.size()});
    }

    /**
     * @brief The seam call (`noise::verifier_policy`): @ref judge without the reason, which a
     *        peer is never told (RFC-0038 §9.3).
     */
    [[nodiscard]] std::optional<noise::subject_t> verify(
        const noise::static_key_t& static_key, std::span<const std::byte> credential) const {
        const auto r = judge(static_key, credential);
        return r ? std::optional<noise::subject_t>{*r} : std::nullopt;
    }

   private:
    verifier_config_t config_; /**< @brief The graph, the two list vertices and `now`. */
};

}  // namespace tr::net::cwt
