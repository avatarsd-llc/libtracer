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
 * policy (maintainer decision 2026-12-25, #1995).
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
 * - `nbf`, when present, is at or before the application's `now`, and `exp`, when present, is
 *   later than it (the module reads no clock). Both are unsigned integers (NumericDate seconds);
 *   a negative or floating-point one is malformed, a choice of this module;
 * - the static key is not on the revocation list; one write to that list also ends the key's
 *   live sessions through @ref tr::net::cwt::verifier_t::revoke_listed.
 *
 * The role is the `sub` claim, 1 to `noise::kSubjectChars` (32) bytes. Rights stay in the device's
 * ACL (ADR-0086): the token carries none.
 *
 * **The policy data is graph data.** Two STORED_VALUE vertices the application registers and
 * names in @ref tr::net::cwt::verifier_config_t hold the issuer set and the revocation list, as
 * flat arrays of fixed-size records (@ref tr::net::cwt::kIssuerRecordBytes, @ref
 * tr::net::cwt::kRevokedRecordBytes). An ordinary write replaces either list at run time, and the
 * next `verify` reads it, from local code or over a link; who may write them is the vertices' ACL.
 * A vertex never written is an empty list. A value that is not a whole number of records refuses
 * every credential (@ref tr::net::cwt::refusal_t::BAD_POLICY_DATA), so a damaged list never reads
 * as a shorter one.
 *
 * **Cost.** Nothing is allocated. `verify` reads the two vertices lock-free, and its one buffer
 * is the COSE `Sig_structure` on the caller's stack, `Cap + 24` bytes. Cheap refusals come
 * first: size, revocation, parse, `cnf`, `nbf` and `exp`, issuer; the signature check is last.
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

/**
 * @brief Bytes of an issuer name in an issuer record: an `iss` longer than this is malformed.
 *        A choice of this module, not a CWT rule.
 */
inline constexpr std::size_t kIssuerNameBytes = 8;

/**
 * @brief One issuer record: the `iss` name, zero-padded to @ref kIssuerNameBytes, then the
 *        issuer's 32-byte Ed25519 public key.
 */
inline constexpr std::size_t kIssuerRecordBytes = kIssuerNameBytes + 32;

/** @brief One revocation record: a revoked static key, 32 bytes in X25519 form. */
inline constexpr std::size_t kRevokedRecordBytes = 32;

/** @brief `now` when the application supplied none: a credential with `nbf` or `exp` is refused. */
inline constexpr std::uint64_t kNowUnknown = ~std::uint64_t{0};

/** @brief Why `judge` refused a credential. Never sent to the peer (RFC-0038 §9.3). */
enum class refusal_t : std::uint8_t {
    OVERSIZE,         /**< @brief Longer than the build's receive cap. */
    MALFORMED,        /**< @brief Empty, not the COSE_Sign1/CWT shape above, or a bad claim. */
    REVOKED,          /**< @brief The static key is on the revocation list. */
    CNF_MISMATCH,     /**< @brief `cnf` names a key other than the session's static key. */
    OUTSIDE_VALIDITY, /**< @brief `now` is before `nbf`, at or after `exp`, or unknown with either.
                       */
    UNKNOWN_ISSUER,   /**< @brief `iss` is not in the issuer set. */
    BAD_SIGNATURE,    /**< @brief The signature does not verify under the issuer's key. */
    BAD_POLICY_DATA,  /**< @brief An issuer set or revocation list value is not whole records. */
};

/** @brief The application's clock, read once per `verify` for `nbf` and `exp`. */
using now_fn_t = std::uint64_t (*)(void* ctx);

/**
 * @brief Where the policy finds its state: the graph, its two list vertices, and `now`.
 *
 * Both vertices must be registered (STORED_VALUE) before the first `verify`, and the graph must
 * outlive the verifier. These five members are the whole configuration surface.
 */
struct verifier_config_t {
    const tr::graph::graph_t* graph;    /**< @brief The graph that holds both lists. */
    tr::graph::vertex_handle_t issuers; /**< @brief The issuer set (@ref kIssuerRecordBytes). */
    tr::graph::vertex_handle_t revoked; /**< @brief The revocation list (32-byte records). */
    /**
     * @brief The application's `now` in seconds since the Unix epoch, the unit of `nbf` and `exp`
     *        (RFC 8392 NumericDate), read once per `verify`. Unset, `now` is @ref kNowUnknown.
     */
    tr::graph::graph_hook_t<now_fn_t> now{};
    /**
     * @brief The identity host's link list (`link_host::link_list()`), or null. Set, a write to
     *        the revocation list also ends the listed keys' live sessions
     *        (@ref verifier_t::revoke_listed).
     */
    noise::link_list_t* links = nullptr;
};

namespace detail {

/**
 * @brief A bounded, forward-only CBOR (RFC 8949) reader over one span, whose failure is sticky.
 *
 * Definite lengths only: an indefinite length, a reserved additional-information value or a
 * length past the end of the input fails the reader, and so does a `require` that does not hold.
 * Once failed, every read answers zero and empty, so a parse runs straight through and asks
 * @ref done once at the end.
 */
class cbor_reader_t {
   public:
    /** @brief Read @p in from its first byte. */
    explicit cbor_reader_t(std::span<const std::byte> in) noexcept : in_(in) {}

    /** @brief A data item's head: its major type and its argument. */
    struct head_t {
        std::uint8_t major = 0xFF; /**< @brief 0 to 7; 0xFF after a failure. */
        std::uint64_t arg = 0;     /**< @brief The value, length, count or tag number. */
    };

    /** @brief Whether every read so far succeeded. */
    [[nodiscard]] bool ok() const noexcept { return ok_; }

    /** @brief Whether every read succeeded and consumed the whole input. */
    [[nodiscard]] bool done() const noexcept { return ok_ && pos_ == in_.size(); }

    /** @brief Fail the reader unless @p holds. */
    void require(bool holds) noexcept { ok_ = ok_ && holds; }

    /** @brief Read the next item's head. */
    [[nodiscard]] head_t head() noexcept {
        const bool more = pos_ < in_.size();
        const std::uint8_t ib = more ? std::to_integer<std::uint8_t>(in_[pos_]) : 0xFF;
        const std::uint8_t ai = ib & 0x1F;
        const std::size_t n = ai < 24 ? 0 : std::size_t{1} << ((ai - 24) & 3);
        require(more && ai <= 27 && in_.size() - pos_ - 1 >= n);
        if (!ok_) return {};
        head_t h{static_cast<std::uint8_t>(ib >> 5), ai < 24 ? ai : 0U};
        ++pos_;
        for (std::size_t i = 0; i < n; ++i)
            h.arg = (h.arg << 8) | std::to_integer<std::uint8_t>(in_[pos_++]);
        return h;
    }

    /**
     * @brief The one bounded step for every field: read a head of major type @p major and, for a
     *        byte or text string, take its body as @p bytes, between @p min and @p max bytes.
     * @return The head's argument: the value, the count, or the string's length.
     */
    std::uint64_t read(std::uint8_t major, std::span<const std::byte>* bytes = nullptr,
                       std::size_t max = SIZE_MAX, std::size_t min = 0) noexcept {
        const head_t h = head();
        const bool str = bytes != nullptr;
        require(h.major == major &&
                (!str || (h.arg >= min && h.arg <= max && h.arg <= in_.size() - pos_)));
        if (!ok_) return 0;
        if (str) *bytes = in_.subspan(pos_, static_cast<std::size_t>(h.arg));
        pos_ += str ? static_cast<std::size_t>(h.arg) : 0;
        return h.arg;
    }

    /** @brief Read an integer (major type 0 or 1) as a signed value. */
    std::int64_t integer() noexcept {
        const head_t h = head();
        require(h.major <= 1 && h.arg <= static_cast<std::uint64_t>(INT64_MAX));
        const auto v = static_cast<std::int64_t>(h.arg);
        return !ok_ ? 0 : h.major == 0 ? v : -1 - v;
    }

    /**
     * @brief Skip the item whose head @p h was just read, nested items included.
     *
     * Iterative: it counts the items still owed, so nesting costs no stack. A count larger
     * than the bytes left cannot be met, since every item takes at least one byte, and fails.
     */
    void skip_from(head_t h) noexcept {
        std::uint64_t owed = 0;
        for (;;) {
            const bool str = h.major == 2 || h.major == 3;
            const std::uint64_t items = h.major == 4   ? h.arg
                                        : h.major == 5 ? h.arg * 2
                                        : h.major == 6 ? 1
                                                       : 0;
            require(h.arg <= in_.size() && (str ? h.arg : items) <= in_.size() - pos_);
            pos_ += ok_ && str ? static_cast<std::size_t>(h.arg) : 0;
            owed += ok_ ? items : 0;
            if (!ok_ || owed == 0) return;
            --owed;
            h = head();
        }
    }

    /** @brief Skip the next item whole. */
    void skip() noexcept { skip_from(head()); }

    /** @brief Take a tag @p tag when it is next; leave the input as it was otherwise. */
    void take_tag(std::uint64_t tag) noexcept {
        const std::size_t at = pos_;
        const bool was = ok_;
        const head_t h = head();
        const bool taken = h.major == 6 && h.arg == tag;
        pos_ = taken ? pos_ : at;
        ok_ = taken ? ok_ : was;
    }

    /** @brief The major type of the next item, without consuming it; 0xFF at the end. */
    [[nodiscard]] std::uint8_t peek_major() const noexcept {
        return pos_ < in_.size()
                   ? static_cast<std::uint8_t>(std::to_integer<std::uint8_t>(in_[pos_]) >> 5)
                   : std::uint8_t{0xFF};
    }

   private:
    std::span<const std::byte> in_; /**< @brief The input, borrowed. */
    std::size_t pos_ = 0;           /**< @brief The next byte to read. */
    bool ok_ = true;                /**< @brief Whether every read so far succeeded. */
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
    bool timed = false;                         /**< @brief Whether `nbf` or `exp` was present. */
    std::uint64_t not_before = 0;               /**< @brief `nbf`, or 0 without one. */
    std::uint64_t not_after = kNowUnknown;      /**< @brief `exp`, or the largest value without. */
};

/** @name The COSE claim and header labels this policy reads */
/** @{ */
inline constexpr std::int64_t kIss = 1;     /**< @brief CWT `iss`. */
inline constexpr std::int64_t kSub = 2;     /**< @brief CWT `sub`. */
inline constexpr std::int64_t kExp = 4;     /**< @brief CWT `exp`. */
inline constexpr std::int64_t kNbf = 5;     /**< @brief CWT `nbf`. */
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

/**
 * @brief Parse the COSE_Key inside `cnf` into @p out: OKP, Ed25519 or X25519, 32-byte `x`, each
 *        key parameter at most once.
 */
inline void parse_cose_key(cbor_reader_t& r, cwt_view_t& out) noexcept {
    std::int64_t kty = 0;
    std::int64_t crv = 0;
    unsigned seen = 0;
    for (std::uint64_t n = r.read(5); r.ok() && n > 0; --n) {
        const std::int64_t key = r.integer();
        const unsigned bit = key == kKty ? 1U : key == kCrv ? 2U : key == kX ? 4U : 0U;
        r.require((seen & bit) == 0);  // a repeated key parameter is ambiguous
        seen |= bit;
        if (bit == 1U) {
            kty = r.integer();
        } else if (bit == 2U) {
            crv = r.integer();
        } else if (bit == 4U) {
            r.read(2, &out.cnf_x, 32, 32);
        } else {
            r.skip();
        }
    }
    out.cnf_is_ed25519 = crv == kEd25519;
    r.require(kty == kOkp && (crv == kEd25519 || crv == kX25519) && out.cnf_x.size() == 32);
}

/**
 * @brief Parse the claims map. Each claim this policy reads is read at most once (a duplicate
 *        is ambiguous), through the reader's one bounded step, with its type and length.
 */
[[nodiscard]] inline bool parse_claims(std::span<const std::byte> payload,
                                       cwt_view_t& out) noexcept {
    cbor_reader_t r{payload};
    unsigned seen = 0;
    for (std::uint64_t n = r.read(5); r.ok() && n > 0; --n) {
        const cbor_reader_t::head_t k = r.head();
        const unsigned bit = k.major == 0 && k.arg <= std::uint64_t{kCnf} ? 1U << k.arg : 0U;
        r.require((seen & bit) == 0);
        seen |= bit;
        if (k.major > 1) r.skip_from(k);  // a text label: not a claim this policy reads
        if (bit == 1U << kIss) {
            r.read(3, &out.iss, kIssuerNameBytes, 1);
        } else if (bit == 1U << kSub) {
            r.read(3, &out.sub, noise::kSubjectChars, 1);
        } else if (bit == 1U << kExp) {
            out.not_after = r.read(0);
        } else if (bit == 1U << kNbf) {
            out.not_before = r.read(0);
        } else if (bit == 1U << kCnf) {
            r.require(r.read(5) == 1 && r.integer() == kCoseKey);  // cnf holds one COSE_Key
            parse_cose_key(r, out);
        } else {
            r.skip();
        }
    }
    out.timed = (seen & ((1U << kExp) | (1U << kNbf))) != 0;
    constexpr unsigned kRequired = (1U << kIss) | (1U << kSub) | (1U << kCnf);
    return r.done() && (seen & kRequired) == kRequired;
}

/** @brief Parse @p cred as a tagged or untagged COSE_Sign1 carrying a CWT. */
[[nodiscard]] inline bool parse_cose_sign1(std::span<const std::byte> cred,
                                           cwt_view_t& out) noexcept {
    cbor_reader_t r{cred};
    r.take_tag(61);  // CWT tag (RFC 8392 §6)
    r.take_tag(18);  // COSE_Sign1 tag
    r.require(r.read(4) == 4);
    r.read(2, &out.protected_bytes);
    r.require(r.peek_major() == 5);
    r.skip();  // the unprotected header, unread
    r.read(2, &out.payload);
    r.read(2, &out.signature, 64, 64);

    cbor_reader_t p{out.protected_bytes};
    std::int64_t alg = 0;
    unsigned algs = 0;  // exactly one `alg`: a repeated one is ambiguous
    for (std::uint64_t n = p.read(5); p.ok() && n > 0; --n) {
        const std::int64_t key = p.integer();
        p.require(key != kCrit);  // no critical parameter is understood
        algs += key == kAlg ? 1U : 0U;
        if (key == kAlg) {
            alg = p.integer();
        } else {
            p.skip();
        }
    }
    return r.done() && p.done() && algs == 1 && alg == kEdDsa && parse_claims(out.payload, out);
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
 * reads like any other. A write that came over a link is stored as the `VALUE` TLV it was sent in
 * (reference/05), so the records may follow that one 4-byte header. The length alone tells the two
 * apart, so a damaged list sent four bytes short of a whole record is read as records that start
 * at its header, and is not @ref refusal_t::BAD_POLICY_DATA.
 */
template <std::size_t N, class Match>
[[nodiscard]] scan_t scan_records(const tr::graph::graph_t& g, tr::graph::vertex_handle_t v,
                                  Match&& match) {
    const auto value = g.read(v);
    if (!value) return value.error() == tr::graph::status_t::NOT_FOUND ? scan_t::MISS : scan_t::BAD;
    const std::size_t total = (*value)->total_length();
    const std::size_t head = total % N;
    const std::size_t body = total - head;
    const std::array<std::byte, 4> envelope{static_cast<std::byte>(tr::wire::type_t::VALUE),
                                            std::byte{0}, static_cast<std::byte>(body),
                                            static_cast<std::byte>(body >> 8)};
    if ((head != 0 && (head != envelope.size() || body > 0xFFFF)) || !(*value)->all_host())
        return scan_t::BAD;
    std::array<std::byte, N> record{};
    std::size_t skipped = 0;
    std::size_t fill = 0;
    for (const tr::view::view_t& link : (*value)->links()) {
        for (const std::byte b : link.bytes()) {
            if (skipped < head) {
                if (b != envelope[skipped++]) return scan_t::BAD;
                continue;
            }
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
 *             buffer `judge` uses.
 *
 * @note `judge` and `verify` are `const` and hold no state between calls, so any thread may call
 *       them; the lists are read through the graph's lock-free value path.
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
     * Cheapest first: size, revocation, the parse, `cnf`, `nbf` and `exp`, the issuer; the
     * signature last.
     *
     * @param static_key The handshake's proven remote static key, X25519 form.
     * @param credential The opaque credential, borrowed for the call.
     */
    [[nodiscard]] std::expected<noise::subject_t, refusal_t> judge(
        const noise::static_key_t& static_key, std::span<const std::byte> credential) const {
        using detail::scan_t;
        if (credential.size() > Cap) return std::unexpected(refusal_t::OVERSIZE);
        const scan_t revoked = detail::scan_records<kRevokedRecordBytes>(
            *config_.graph, config_.revoked,
            [&](std::span<const std::byte, kRevokedRecordBytes> r) {
                return std::memcmp(r.data(), static_key.data(), 32) == 0;
            });
        // Indexed by scan_t: MISS (unused), HIT, BAD.
        constexpr std::array<refusal_t, 3> kOnRevoked{refusal_t::REVOKED, refusal_t::REVOKED,
                                                      refusal_t::BAD_POLICY_DATA};
        if (revoked != scan_t::MISS)
            return std::unexpected(kOnRevoked[static_cast<std::size_t>(revoked)]);

        detail::cwt_view_t cwt;
        if (!detail::parse_cose_sign1(credential, cwt) || tr::graph::is_reserved_subject(cwt.sub))
            return std::unexpected(refusal_t::MALFORMED);

        // RFC-0038 §6.2: compare in X25519 form, mapping an Ed25519 `cnf` key first.
        noise::key32_t x{};
        std::memcpy(x.data(), cwt.cnf_x.data(), 32);
        const std::optional<noise::key32_t> cnf =
            cwt.cnf_is_ed25519 ? noise::ed25519_to_x25519(x) : std::optional{x};
        if (cnf != static_key) return std::unexpected(refusal_t::CNF_MISMATCH);

        const std::uint64_t now = config_.now.fn ? config_.now.fn(config_.now.ctx) : kNowUnknown;
        if (cwt.timed && (now == kNowUnknown || now < cwt.not_before || now >= cwt.not_after))
            return std::unexpected(refusal_t::OUTSIDE_VALIDITY);

        // The issuer record's name: `iss` zero-padded (the parse bounded it to 8 bytes).
        std::array<std::byte, kIssuerNameBytes> name{};
        std::memcpy(name.data(), cwt.iss.data(), cwt.iss.size());
        noise::key32_t issuer_key{};
        const scan_t issuer = detail::scan_records<kIssuerRecordBytes>(
            *config_.graph, config_.issuers, [&](std::span<const std::byte, kIssuerRecordBytes> r) {
                std::memcpy(issuer_key.data(), r.data() + kIssuerNameBytes, 32);
                return std::memcmp(r.data(), name.data(), kIssuerNameBytes) == 0;
            });
        constexpr std::array<refusal_t, 3> kOnIssuer{
            refusal_t::UNKNOWN_ISSUER, refusal_t::UNKNOWN_ISSUER, refusal_t::BAD_POLICY_DATA};
        if (issuer != scan_t::HIT)
            return std::unexpected(kOnIssuer[static_cast<std::size_t>(issuer)]);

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
                                      cwt.signature.template first<64>()))
            return std::unexpected(refusal_t::BAD_SIGNATURE);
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

    /**
     * @brief The revocation list's write sink: end the live sessions of every listed key.
     *
     * Subscribe it to the revocation vertex with this verifier as its context
     * (`graph.subscribe(revoked_path, &verifier_t::revoke_listed, &verifier)`). On each write it
     * calls `config.links->revoke(key)` for every key on the list (RFC-0038 §6.10): the link
     * walk ends each session and handshake slot held for that key, on every link of the list,
     * and holds a refused DIAL link. A key already revoked costs one walk and changes nothing,
     * so the sink keeps no copy of the previous list. The order §6.10 requires holds by
     * construction: the graph stores the write before it delivers it, so `verify` already
     * refuses the key when `revoke` runs. No lock of this module is held, and a Noise link
     * delivers no frame under its own lock. Without `config.links` the sink does nothing.
     */
    static void revoke_listed(void* ctx, const tr::graph::value_t& /*value*/) {
        const auto* self = static_cast<const verifier_t*>(ctx);
        noise::link_list_t* const links = self->config_.links;
        (void)detail::scan_records<kRevokedRecordBytes>(
            *self->config_.graph, self->config_.revoked,
            [&](std::span<const std::byte, kRevokedRecordBytes> r) {
                noise::static_key_t key{};
                std::memcpy(key.data(), r.data(), key.size());
                if (links != nullptr) links->revoke(key);
                return false;
            });
    }

   private:
    verifier_config_t config_; /**< @brief The graph, the two list vertices, `now` and links. */
};

}  // namespace tr::net::cwt
