/**
 * @file
 * @brief The CWT verifier policy (#1995) at its public interface: a valid credential yields its
 *        role, and each check refuses what it must.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Built on the sodium Noise backend only: credentials are signed here with libsodium and a small
 * CBOR writer, so each case changes one
 * thing; one fixed vector from an independent implementation (`cwt_vector.hpp`) proves the
 * module reads what another encoder writes. The issuer set and revocation list are two graph
 * vertices changed by ordinary writes between calls. The last case prints the verify latency.
 */

#include "libtracer/cwt/cwt_verifier.hpp"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "cwt_vector.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/noise/security_noise.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

namespace cwt = tr::net::cwt;
/** @brief The build's Noise crypto backend: libsodium, the one leg this suite runs on. */
using crypto_t = tr::net::noise::default_crypto_t;
using bytes_t = std::vector<std::byte>;
using key32_t = std::array<std::byte, 32>;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::testing::check;

/** @name A CBOR writer for building test credentials */
/** @{ */

/** @brief Append a CBOR head. */
void put_head(bytes_t& out, std::uint8_t major, std::uint64_t arg) {
    const auto m = static_cast<std::uint8_t>(major << 5);
    if (arg < 24) {
        out.push_back(std::byte{static_cast<std::uint8_t>(m | arg)});
        return;
    }
    int width = arg < 0x100 ? 1 : arg < 0x10000 ? 2 : arg < 0x100000000ULL ? 4 : 8;
    const std::uint8_t ai = width == 1 ? 24 : width == 2 ? 25 : width == 4 ? 26 : 27;
    out.push_back(std::byte{static_cast<std::uint8_t>(m | ai)});
    for (int i = width - 1; i >= 0; --i)
        out.push_back(std::byte{static_cast<std::uint8_t>(arg >> (8 * i))});
}

/** @brief Append a CBOR integer. */
void put_int(bytes_t& out, std::int64_t v) {
    if (v >= 0)
        put_head(out, 0, static_cast<std::uint64_t>(v));
    else
        put_head(out, 1, static_cast<std::uint64_t>(-1 - v));
}

/** @brief Append a byte string. */
void put_bstr(bytes_t& out, std::span<const std::byte> b) {
    put_head(out, 2, b.size());
    out.insert(out.end(), b.begin(), b.end());
}

/** @brief Append a text string. */
void put_tstr(bytes_t& out, std::string_view s) {
    put_head(out, 3, s.size());
    for (const char c : s) out.push_back(static_cast<std::byte>(c));
}

/** @} */

/** @brief A deterministic Ed25519 key pair from a one-byte seed pattern. */
struct signer_t {
    std::array<unsigned char, crypto_sign_PUBLICKEYBYTES> pk{}; /**< @brief Public key. */
    std::array<unsigned char, crypto_sign_SECRETKEYBYTES> sk{}; /**< @brief Secret key. */

    /** @brief The pair from the seed whose every byte is @p fill. */
    explicit signer_t(std::uint8_t fill) {
        std::array<unsigned char, crypto_sign_SEEDBYTES> seed{};
        seed.fill(fill);
        crypto_sign_seed_keypair(pk.data(), sk.data(), seed.data());
    }

    /** @brief The public key as bytes. */
    [[nodiscard]] key32_t key() const {
        key32_t k{};
        std::memcpy(k.data(), pk.data(), 32);
        return k;
    }

    /** @brief The public key in X25519 form: the static key a handshake proves. */
    [[nodiscard]] key32_t x25519() const {
        key32_t k{};
        crypto_sign_ed25519_pk_to_curve25519(reinterpret_cast<unsigned char*>(k.data()), pk.data());
        return k;
    }
};

/** @brief What a test credential says; each case changes one field. */
struct spec_t {
    const signer_t* signer = nullptr;          /**< @brief Who signs. */
    std::string iss = "owner";                 /**< @brief The `iss` claim. */
    std::optional<std::string> sub = "sensor"; /**< @brief The `sub` claim (the role). */
    std::optional<std::uint64_t> exp;          /**< @brief The `exp` claim, if any. */
    std::optional<std::uint64_t> nbf;          /**< @brief The `nbf` claim, if any. */
    key32_t cnf{};                             /**< @brief The `cnf` key bytes. */
    std::int64_t crv = 6;                      /**< @brief The `cnf` key's curve. */
    std::int64_t alg = -8;                     /**< @brief The protected `alg`. */
    bool crit = false;                         /**< @brief Add a `crit` header. */
    bool duplicate_iss = false;                /**< @brief Repeat the `iss` claim. */
    bool duplicate_kty = false;                /**< @brief Repeat `kty` in the `cnf` key. */
    bool duplicate_crv = false;                /**< @brief Repeat `crv` in the `cnf` key. */
    bool duplicate_x = false;                  /**< @brief Repeat `x` in the `cnf` key. */
    bytes_t extra_claim;                       /**< @brief One more claim (key 100). */
    bool tag61 = false;                        /**< @brief Wrap in the CWT tag. */
};

/** @brief Build and sign the credential @p s describes. */
bytes_t make_token(const spec_t& s) {
    bytes_t prot;
    put_head(prot, 5, s.crit ? 2 : 1);
    put_int(prot, 1);
    put_int(prot, s.alg);
    if (s.crit) {
        put_int(prot, 2);
        put_head(prot, 4, 1);
        put_int(prot, 1);
    }

    bytes_t claims;
    const std::size_t count = 2 + (s.sub ? 1 : 0) + (s.exp ? 1 : 0) + (s.nbf ? 1 : 0) +
                              (s.duplicate_iss ? 1 : 0) + (s.extra_claim.empty() ? 0 : 1);
    put_head(claims, 5, count);
    put_int(claims, 1);
    put_tstr(claims, s.iss);
    if (s.duplicate_iss) {
        put_int(claims, 1);
        put_tstr(claims, "other");
    }
    if (s.sub) {
        put_int(claims, 2);
        put_tstr(claims, *s.sub);
    }
    if (s.exp) {
        put_int(claims, 4);
        put_head(claims, 0, *s.exp);
    }
    if (s.nbf) {
        put_int(claims, 5);
        put_head(claims, 0, *s.nbf);
    }
    put_int(claims, 8);
    put_head(claims, 5, 1);
    put_int(claims, 1);
    put_head(claims, 5,
             3 + (s.duplicate_kty ? 1 : 0) + (s.duplicate_crv ? 1 : 0) + (s.duplicate_x ? 1 : 0));
    put_int(claims, 1);
    put_int(claims, 1);
    put_int(claims, -1);
    put_int(claims, s.crv);
    put_int(claims, -2);
    put_bstr(claims, s.cnf);
    if (s.duplicate_kty) {
        put_int(claims, 1);
        put_int(claims, 1);
    }
    if (s.duplicate_crv) {
        put_int(claims, -1);
        put_int(claims, s.crv);
    }
    if (s.duplicate_x) {
        put_int(claims, -2);
        put_bstr(claims, s.cnf);
    }
    if (!s.extra_claim.empty()) {
        put_int(claims, 100);
        claims.insert(claims.end(), s.extra_claim.begin(), s.extra_claim.end());
    }

    bytes_t tbs;
    put_head(tbs, 4, 4);
    put_tstr(tbs, "Signature1");
    put_bstr(tbs, prot);
    put_bstr(tbs, {});
    put_bstr(tbs, claims);
    std::array<unsigned char, crypto_sign_BYTES> sig{};
    crypto_sign_detached(sig.data(), nullptr, reinterpret_cast<const unsigned char*>(tbs.data()),
                         tbs.size(), s.signer->sk.data());

    bytes_t out;
    if (s.tag61) put_head(out, 6, 61);
    put_head(out, 6, 18);
    put_head(out, 4, 4);
    put_bstr(out, prot);
    put_head(out, 5, 0);
    put_bstr(out, claims);
    put_bstr(out, std::as_bytes(std::span{sig}));
    return out;
}

/** @brief One issuer record: the name zero-padded to 8 bytes, then the key. */
bytes_t issuer_record(std::string_view name, const key32_t& key) {
    bytes_t r(cwt::kIssuerRecordBytes, std::byte{0});
    std::memcpy(r.data(), name.data(), name.size());
    std::memcpy(r.data() + cwt::kIssuerNameBytes, key.data(), 32);
    return r;
}

/** @brief The application's clock in the tests: a value the test sets. */
std::uint64_t g_now = 1000;

/** @brief The `now` seam over @ref g_now. */
std::uint64_t test_now(void*) { return g_now; }

/** @brief A graph with the two list vertices, written through the ordinary graph API. */
struct fixture_t {
    graph_t g;                          /**< @brief The node's graph. */
    tr::graph::vertex_handle_t issuers; /**< @brief The issuer set. */
    tr::graph::vertex_handle_t revoked; /**< @brief The revocation list. */
    signer_t owner{0x11};               /**< @brief The issuer in the set. */
    signer_t device{0x22};              /**< @brief The peer the credential names. */
    cwt::verifier_config_t config;      /**< @brief The policy's configuration. */

    fixture_t()
        : issuers(g.register_vertex(*path_t::parse("/cwt/issuers"), role_t::STORED_VALUE)),
          revoked(g.register_vertex(*path_t::parse("/cwt/revoked"), role_t::STORED_VALUE)),
          config{&g, issuers, revoked, {&test_now, nullptr}, nullptr} {
        write(issuers, issuer_record("owner", owner.key()));
    }

    /** @brief Replace a list's value: an ordinary write. */
    void write(tr::graph::vertex_handle_t v, const bytes_t& value) {
        check(g.write(v, tr::testing::make_value(value)).has_value(), "list write succeeds");
    }

    /** @brief A valid credential for @ref device signed by @ref owner. */
    [[nodiscard]] spec_t valid() const {
        spec_t s;
        s.signer = &owner;
        s.cnf = device.key();
        return s;
    }
};

/** @brief True iff @p r is a refusal for @p why. */
bool refused(const std::expected<tr::net::noise::subject_t, cwt::refusal_t>& r,
             cwt::refusal_t why) {
    return !r.has_value() && r.error() == why;
}

void test_valid() {
    std::printf("A valid credential yields its role:\n");
    fixture_t f;
    const cwt::verifier_t<crypto_t> v{f.config};
    const bytes_t token = make_token(f.valid());
    const auto r = v.judge(f.device.x25519(), token);
    check(r.has_value() && r->view() == "sensor", "the role is the subject token");

    static_assert(tr::net::noise::verifier_policy<cwt::verifier_t<crypto_t>>);
    const auto via = v.verify(f.device.x25519(), token);
    check(via.has_value() && via->view() == "sensor", "the same answer through the seam call");
    check(!v.verify(f.device.x25519(), {}).has_value(), "a refusal is nullopt at the seam");

    spec_t x = f.valid();
    x.crv = 4;
    x.cnf = f.device.x25519();
    check(v.judge(f.device.x25519(), make_token(x)).has_value(), "a cnf key in X25519 form");
    spec_t t = f.valid();
    t.tag61 = true;
    check(v.judge(f.device.x25519(), make_token(t)).has_value(), "the CWT tag ahead of tag 18");

    // An independent encoder's credential (gen_vector.py).
    namespace vec = tr::testing::cwt_vector;
    key32_t issuer{};
    key32_t device{};
    std::memcpy(issuer.data(), vec::kIssuerKey.data(), 32);
    std::memcpy(device.data(), vec::kStaticKey.data(), 32);
    f.write(f.issuers, issuer_record("owner", issuer));
    g_now = vec::kExp - 1;
    const auto fixed = v.judge(device, std::as_bytes(std::span{vec::kToken}));
    check(fixed.has_value() && fixed->view() == "sensor", "the fixed vector is accepted");
    g_now = 1000;
}

void test_cnf_mismatch() {
    std::printf("cnf must name the session's static key:\n");
    fixture_t f;
    const cwt::verifier_t<crypto_t> v{f.config};
    const signer_t other{0x33};
    check(refused(v.judge(other.x25519(), make_token(f.valid())), cwt::refusal_t::CNF_MISMATCH),
          "a credential presented by another key is refused");
    spec_t s = f.valid();
    s.cnf = other.key();
    check(refused(v.judge(f.device.x25519(), make_token(s)), cwt::refusal_t::CNF_MISMATCH),
          "a credential naming another key is refused");
}

void test_issuer_set() {
    std::printf("iss must be in the issuer set, changed at run time by writes:\n");
    fixture_t f;
    const cwt::verifier_t<crypto_t> v{f.config};
    const signer_t cloud{0x44};
    spec_t s = f.valid();
    s.iss = "cloud";
    s.signer = &cloud;
    const bytes_t token = make_token(s);
    check(refused(v.judge(f.device.x25519(), token), cwt::refusal_t::UNKNOWN_ISSUER),
          "an unknown iss is refused");

    bytes_t both = issuer_record("owner", f.owner.key());
    const bytes_t added = issuer_record("cloud", cloud.key());
    both.insert(both.end(), added.begin(), added.end());
    f.write(f.issuers, both);
    check(v.judge(f.device.x25519(), token).has_value(), "accepted once a write adds the issuer");

    f.write(f.issuers, issuer_record("owner", f.owner.key()));
    check(refused(v.judge(f.device.x25519(), token), cwt::refusal_t::UNKNOWN_ISSUER),
          "refused again once a write removes it");

    s.iss = "cloud-relay";  // longer than an issuer name can be
    s.signer = &f.owner;
    check(refused(v.judge(f.device.x25519(), make_token(s)), cwt::refusal_t::MALFORMED),
          "an iss longer than an issuer name (8 bytes) is malformed");
    s.iss = "own";  // a prefix of a known name
    check(refused(v.judge(f.device.x25519(), make_token(s)), cwt::refusal_t::UNKNOWN_ISSUER),
          "a prefix of an issuer name matches no record");

    fixture_t h;
    h.write(h.issuers, bytes_t(cwt::kIssuerRecordBytes - 1, std::byte{0}));
    const cwt::verifier_t<crypto_t> broken{h.config};
    check(refused(broken.judge(h.device.x25519(), make_token(h.valid())),
                  cwt::refusal_t::BAD_POLICY_DATA),
          "an issuer set that is not whole records refuses every credential");
}

void test_expiry() {
    std::printf("nbf and exp against the application's now:\n");
    fixture_t f;
    const cwt::verifier_t<crypto_t> v{f.config};
    spec_t s = f.valid();
    s.exp = 2000;
    const bytes_t token = make_token(s);
    g_now = 1999;
    check(v.judge(f.device.x25519(), token).has_value(), "accepted before exp");
    g_now = 2000;
    check(refused(v.judge(f.device.x25519(), token), cwt::refusal_t::OUTSIDE_VALIDITY),
          "refused at exp");
    g_now = 5000;
    check(refused(v.judge(f.device.x25519(), token), cwt::refusal_t::OUTSIDE_VALIDITY),
          "refused after exp");
    g_now = 1000;

    cwt::verifier_config_t no_clock = f.config;
    no_clock.now = {};
    const cwt::verifier_t<crypto_t> blind{no_clock};
    check(refused(blind.judge(f.device.x25519(), token), cwt::refusal_t::OUTSIDE_VALIDITY),
          "with no now, a credential with exp is refused");
    check(blind.judge(f.device.x25519(), make_token(f.valid())).has_value(),
          "with no now, a credential without exp is still judged");

    spec_t n = f.valid();
    n.nbf = 1500;  // RFC 7519 §4.1.5 through RFC 8392: not accepted before nbf
    const bytes_t early = make_token(n);
    g_now = 1499;
    check(refused(v.judge(f.device.x25519(), early), cwt::refusal_t::OUTSIDE_VALIDITY),
          "refused before nbf");
    g_now = 1500;
    check(v.judge(f.device.x25519(), early).has_value(), "accepted at nbf");
    g_now = 1000;
    check(refused(blind.judge(f.device.x25519(), early), cwt::refusal_t::OUTSIDE_VALIDITY),
          "with no now, a credential with nbf is refused");
}

void test_revocation() {
    std::printf("The static key must not be on the revocation list:\n");
    fixture_t f;
    const cwt::verifier_t<crypto_t> v{f.config};
    const bytes_t token = make_token(f.valid());
    const signer_t other{0x55};
    const key32_t dev = f.device.x25519();
    const key32_t oth = other.x25519();

    bytes_t list(oth.begin(), oth.end());
    f.write(f.revoked, list);
    check(v.judge(dev, token).has_value(), "another key revoked: still accepted");
    list.insert(list.end(), dev.begin(), dev.end());
    f.write(f.revoked, list);
    check(refused(v.judge(dev, token), cwt::refusal_t::REVOKED), "a revoked key is refused");

    // The same list as a value of two links, split inside the revoked record.
    tr::view::rope_t rope;
    rope.append(tr::testing::make_value(std::span{list}.first(45)));
    rope.append(tr::testing::make_value(std::span{list}.subspan(45)));
    check(f.g.write(f.revoked, std::move(rope)).has_value(), "two-link write succeeds");
    const auto stored = f.g.read(f.revoked);
    check(stored && (*stored)->link_count() == 2, "the list is stored as two links");
    check(refused(v.judge(dev, token), cwt::refusal_t::REVOKED),
          "a record split across links is still read");

    f.write(f.revoked, bytes_t(oth.begin(), oth.end()));
    check(v.judge(dev, token).has_value(), "accepted again once a write lifts it");

    f.write(f.revoked, bytes_t(31, std::byte{0}));
    check(refused(v.judge(dev, token), cwt::refusal_t::BAD_POLICY_DATA),
          "a revocation list that is not whole records refuses every credential");
}

/** @brief A list a peer wrote over a link is stored as the VALUE TLV it was sent in. */
void test_lists_over_a_link() {
    std::printf("Lists written over a link:\n");
    fixture_t f;
    const cwt::verifier_t<crypto_t> v{f.config};
    const bytes_t token = make_token(f.valid());
    const key32_t dev = f.device.x25519();
    const auto tlv = [](std::span<const std::byte> records) {
        bytes_t out;
        tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{}, records);
        return out;
    };
    f.write(f.issuers, tlv(issuer_record("owner", f.owner.key())));
    f.write(f.revoked, tlv({}));
    check(v.judge(dev, token).has_value(), "an issuer set and an empty revocation list");
    f.write(f.revoked, tlv(dev));
    check(refused(v.judge(dev, token), cwt::refusal_t::REVOKED), "a revoked key");
    bytes_t bad = tlv(dev);
    bad[2] = std::byte{31};  // a length that is not the value's
    f.write(f.revoked, bad);
    check(refused(v.judge(dev, token), cwt::refusal_t::BAD_POLICY_DATA),
          "four bytes that are not the header refuse every credential");
}

/** @brief A Noise link stand-in on a link list: it records the keys `revoke` ends for it. */
struct fake_link_t : tr::net::noise::revocable_link_t {
    /** @brief Join @p list as a link that holds a session for @p key. */
    fake_link_t(tr::net::noise::link_list_t& list, const key32_t& key) : list_(list), key_(key) {
        join(list, &on_revoke);
    }
    fake_link_t(const fake_link_t&) = delete;
    fake_link_t& operator=(const fake_link_t&) = delete;
    ~fake_link_t() { leave(list_); }

    /** @brief The per-link revoke step: a session for this link's key ends. */
    static std::size_t on_revoke(tr::net::noise::revocable_link_t& self,
                                 const tr::net::noise::static_key_t& key) {
        auto& link = static_cast<fake_link_t&>(self);
        link.ended += key == link.key_ ? 1 : 0;
        return 0;  // no handshake step in flight to end
    }

    int ended = 0; /**< @brief Sessions `revoke` ended on this link. */

   private:
    tr::net::noise::link_list_t& list_; /**< @brief The list it joined. */
    key32_t key_;                       /**< @brief The remote static key it holds. */
};

void test_revoke_live_sessions() {
    std::printf("One revocation write refuses the next handshake and ends live sessions:\n");
    fixture_t f;
    tr::net::noise::link_list_t links;
    f.config.links = &links;
    cwt::verifier_t<crypto_t> v{f.config};
    const auto sub = f.g.subscribe(*path_t::parse("/cwt/revoked"),
                                   &cwt::verifier_t<crypto_t>::revoke_listed, &v);
    check(sub.has_value(), "the sink subscribes to the revocation list");

    const key32_t dev = f.device.x25519();
    const signer_t other{0x66};
    fake_link_t to_device{links, dev};
    fake_link_t to_other{links, other.x25519()};
    f.write(f.revoked, bytes_t(dev.begin(), dev.end()));
    check(to_device.ended == 1, "the device's live session ended");
    check(to_other.ended == 0, "another peer's session is untouched");
    check(refused(v.judge(dev, make_token(f.valid())), cwt::refusal_t::REVOKED),
          "and its next handshake is refused");
    check(sub && f.g.unsubscribe(*sub).has_value(), "the sink unsubscribes");
}

void test_signature() {
    std::printf("The signature must verify under the issuer's key:\n");
    fixture_t f;
    const cwt::verifier_t<crypto_t> v{f.config};
    const key32_t dev = f.device.x25519();
    bytes_t token = make_token(f.valid());
    token[token.size() - 1] ^= std::byte{0x01};
    check(refused(v.judge(dev, token), cwt::refusal_t::BAD_SIGNATURE), "a flipped signature bit");

    const signer_t impostor{0x66};
    spec_t s = f.valid();
    s.signer = &impostor;
    check(refused(v.judge(dev, make_token(s)), cwt::refusal_t::BAD_SIGNATURE),
          "a known iss signed by another key");

    // A claim changed after signing: `sensor` to `sensos` inside the payload.
    bytes_t edited = make_token(f.valid());
    const std::string_view role = "sensor";
    const auto at = std::search(edited.begin(), edited.end(), role.begin(), role.end(),
                                [](std::byte a, char b) { return a == static_cast<std::byte>(b); });
    check(at != edited.end(), "found the role in the payload");
    *(at + 5) = static_cast<std::byte>('s');
    check(refused(v.judge(dev, edited), cwt::refusal_t::BAD_SIGNATURE),
          "a payload edited after signing");
}

void test_malformed() {
    std::printf("Malformed and oversize credentials are refused:\n");
    fixture_t f;
    const cwt::verifier_t<crypto_t> v{f.config};
    const key32_t dev = f.device.x25519();
    const bytes_t token = make_token(f.valid());
    const auto malformed = [&](std::span<const std::byte> c) {
        return refused(v.judge(dev, c), cwt::refusal_t::MALFORMED);
    };

    check(malformed({}), "an empty credential");
    bool every_prefix = true;
    for (std::size_t n = 0; n < token.size(); ++n)
        every_prefix = every_prefix && !v.judge(dev, std::span{token}.first(n)).has_value();
    check(every_prefix, "every truncation of a valid credential");
    bool every_flip = true;
    for (std::size_t i = 0; i < token.size(); ++i) {
        for (const std::byte bit : {std::byte{0x01}, std::byte{0x80}}) {
            bytes_t m = token;
            m[i] ^= bit;
            every_flip = every_flip && !v.judge(dev, m).has_value();
        }
    }
    check(every_flip, "every one-bit change at bits 0 and 7 of every byte");

    bytes_t trailing = token;
    trailing.push_back(std::byte{0});
    check(malformed(trailing), "a trailing byte");
    bytes_t indefinite = token;
    indefinite[1] = std::byte{0x9F};  // the array head made indefinite
    check(malformed(indefinite), "an indefinite length");

    const auto with = [&](auto edit) {
        spec_t s = f.valid();
        edit(s);
        return make_token(s);
    };
    check(malformed(with([](spec_t& s) { s.alg = -7; })), "an alg other than EdDSA");
    check(malformed(with([](spec_t& s) { s.crit = true; })), "a crit header");
    check(malformed(with([](spec_t& s) { s.sub.reset(); })), "no sub");
    check(malformed(with([](spec_t& s) { s.sub = ""; })), "an empty sub");
    check(malformed(with([](spec_t& s) { s.sub = std::string(33, 'r'); })), "a sub above 32 B");
    check(malformed(with([](spec_t& s) { s.sub = "EVERYONE@"; })), "the reserved wildcard sub");
    check(malformed(with([](spec_t& s) { s.iss = ""; })), "an empty iss");
    check(malformed(with([](spec_t& s) { s.duplicate_iss = true; })), "a duplicate iss");
    check(malformed(with([](spec_t& s) { s.crv = 1; })), "a cnf key on another curve");
    check(malformed(with([](spec_t& s) { s.duplicate_kty = true; })), "a repeated kty in cnf");
    check(malformed(with([](spec_t& s) { s.duplicate_crv = true; })), "a repeated crv in cnf");
    check(malformed(with([](spec_t& s) { s.duplicate_x = true; })), "a repeated x in cnf");

    bytes_t huge_count;
    put_head(huge_count, 4, 0xFFFFFFFFULL);  // an array claiming 2^32 - 1 items
    check(malformed(with([&](spec_t& s) { s.extra_claim = huge_count; })),
          "a count larger than the input");
    bytes_t deep;
    for (int i = 0; i < 100; ++i) put_head(deep, 4, 1);
    put_int(deep, 0);
    check(v.judge(dev, with([&](spec_t& s) { s.extra_claim = deep; })).has_value(),
          "an unknown claim nested 100 deep is skipped without recursion");

    // The receive cap: 256 by default, 512 at most (RFC-0038 §6.5).
    const bytes_t big =
        with([](spec_t& s) { put_bstr(s.extra_claim, bytes_t(160, std::byte{0xAB})); });
    check(big.size() > cwt::kNarrowCredentialCap && big.size() <= cwt::kCredentialWireMax,
          "a credential between 256 and 512 bytes");
    check(refused(v.judge(dev, big), cwt::refusal_t::OVERSIZE), "above the NARROW cap of 256");
    const cwt::verifier_t<crypto_t, cwt::kCredentialWireMax> wide{f.config};
    check(wide.judge(dev, big).has_value(), "accepted under a cap of 512");
    const bytes_t over =
        with([](spec_t& s) { put_bstr(s.extra_claim, bytes_t(400, std::byte{0xAB})); });
    check(over.size() > cwt::kCredentialWireMax, "a credential above 512 bytes");
    check(refused(wide.judge(dev, over), cwt::refusal_t::OVERSIZE), "above the wire maximum");
}

void test_latency() {
    std::printf("Verify latency per handshake (informative):\n");
    fixture_t f;
    const cwt::verifier_t<crypto_t> v{f.config};
    spec_t s = f.valid();
    s.exp = 2000;
    const bytes_t token = make_token(s);
    const key32_t dev = f.device.x25519();
    constexpr int kRounds = 6;
    constexpr int kPerRound = 200;
    double best = 1e30;
    bool ok = true;
    for (int round = 0; round < kRounds; ++round) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kPerRound; ++i) ok = ok && v.judge(dev, token).has_value();
        const auto t1 = std::chrono::steady_clock::now();
        best =
            std::min(best, std::chrono::duration<double, std::micro>(t1 - t0).count() / kPerRound);
    }
    check(ok, "every timed verify accepted");
    std::printf("  [INFO] cwt verify, %zu B credential: %.1f us best of %d rounds of %d\n",
                token.size(), best, kRounds, kPerRound);
}

}  // namespace

int main() {
    if (sodium_init() < 0) return 1;
    test_valid();
    test_cnf_mismatch();
    test_issuer_set();
    test_expiry();
    test_revocation();
    test_lists_over_a_link();
    test_revoke_live_sessions();
    test_signature();
    test_malformed();
    test_latency();
    return tr::testing::summary("cwt_verifier_test");
}
