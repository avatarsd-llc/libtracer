/**
 * @file
 * @brief Conformance harness for the seed vectors under conformance/vectors/v1/.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * No JSON parser: input.bin is self-describing, so the codec is validated by
 *   (1) generic roundtrip  — encode(decode(input.bin)) == input.bin, for every vector;
 *   (2) golden builders     — encode(built) == input.bin && decode(input.bin) == built;
 *   (3) targeted asserts     — the CRC value, the PATH child count, reserved-bit rejection;
 *   (4) negative vectors    — decode(reject.bin) MUST fail with the error named by
 *       expected.json's "reject" field (extracted by a tiny scan, no JSON parser);
 *   (5) input legality       — every input.bin is a legal frame (packed PATH bodies, PAIR
 *       elements, the FWD head) unless expected.json declares "malformed_input": true (#1587);
 *   (6) noise cases          — on a build with a Noise crypto backend, every
 *       noise/<case>/identity.json (RFC-0038 Appendix A) is replayed and each recorded value
 *       compared: the key map, every XXpsk3, IKpsk2 and IK message byte for byte, and the
 *       first-message MAC's verdicts (#3336).
 * expected.json stays as the human-readable / cross-language spec: its "decoded" and "answer"
 * keys (a terminus's expected response, conformance/HARNESS.md) are never read here.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/path_ref.hpp"
#include "libtracer/core/tlv_emit.hpp"
#if defined(LIBTRACER_NOISE_CRYPTO_OPENSSL) || defined(LIBTRACER_NOISE_CRYPTO_SODIUM) || \
    defined(LIBTRACER_NOISE_CRYPTO_PSA)
#include "libtracer/noise/security_noise.hpp"
#endif
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

namespace fs = std::filesystem;
using tr::wire::tlv_t;
using tr::wire::type_t;

using tr::testing::check;

// --- hex + error helpers (used by the --roundtrip differential-fuzz mode) ----
/**
 * @brief The four decode outcomes, mapped to the stable conformance ERR:<name> strings.
 *
 * decode only ever yields these; any other err_t (schema/flow/…) is UNKNOWN here.
 */
const char* error_name(tr::wire::err_t e) noexcept {
    switch (e) {
        case tr::wire::err_t::FRAME_TRUNCATED:
            return "FRAME_TRUNCATED";
        case tr::wire::err_t::FRAME_INVALID:
            return "FRAME_INVALID";
        case tr::wire::err_t::FRAME_CRC_FAIL:
            return "FRAME_CRC_FAIL";
        case tr::wire::err_t::TLV_NESTING_TOO_DEEP:
            return "TLV_NESTING_TOO_DEEP";
        default:
            return "UNKNOWN";
    }
}

std::optional<std::vector<std::byte>> from_hex(std::string_view s) {
    if (s.size() % 2 != 0) return std::nullopt;
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<std::byte> out;
    out.reserve(s.size() / 2);
    for (std::size_t i = 0; i < s.size(); i += 2) {
        const int hi = nibble(s[i]);
        const int lo = nibble(s[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<std::byte>((hi << 4) | lo));
    }
    return out;
}

std::string to_hex(std::span<const std::byte> b) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(b.size() * 2);
    for (const std::byte by : b) {
        const auto v = std::to_integer<std::uint8_t>(by);
        out.push_back(kHex[v >> 4]);
        out.push_back(kHex[v & 0x0F]);
    }
    return out;
}

/**
 * @brief Read one hex frame per stdin line; for each, print decode->encode re-encoded as hex, or
 *        `ERR:<reason>` if it fails to decode.
 *
 * One output line per input line —
 * the differential-fuzz driver (conformance/diff_fuzz.py) compares these
 * against the TS core and the canonical generator output, byte-for-byte.
 */
int run_roundtrip() {
    std::string line;
    while (std::getline(std::cin, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty()) {
            std::printf("ERR:EMPTY_LINE\n");
            continue;
        }
        const auto bytes = from_hex(line);
        if (!bytes) {
            std::printf("ERR:BAD_HEX\n");
            continue;
        }
        const auto dec = tr::wire::decode(*bytes);
        if (!dec) {
            std::printf("ERR:%s\n", error_name(dec.error()));
            continue;
        }
        const std::vector<std::byte> re = tr::wire::encode(*dec);
        std::printf("%s\n", to_hex(re).c_str());
    }
    return 0;
}

/**
 * @brief The expected decode-error name for a negative case: the value of expected.json's top-level
 *        "reject" field (tiny scan-to-quote, mirroring the Rust vector tests' json_str helper — the
 *        field is machine-written pure ASCII, no escapes).
 */
std::optional<std::string> reject_expectation(const fs::path& case_dir) {
    std::ifstream f(case_dir / "expected.json");
    if (!f) return std::nullopt;
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const std::size_t key = text.find("\"reject\"");
    if (key == std::string::npos) return std::nullopt;
    const std::size_t colon = text.find(':', key + 8);
    if (colon == std::string::npos) return std::nullopt;
    const std::size_t q1 = text.find('"', colon + 1);
    if (q1 == std::string::npos) return std::nullopt;
    const std::size_t q2 = text.find('"', q1 + 1);
    if (q2 == std::string::npos) return std::nullopt;
    return text.substr(q1 + 1, q2 - q1 - 1);
}

/** @brief One negative case: decode(reject.bin) MUST fail with exactly the expected error. */
bool check_reject(const fs::path& reject_bin, std::span<const std::byte> bytes) {
    const auto want = reject_expectation(reject_bin.parent_path());
    if (!want) return false;  // a reject.bin without a "reject" expectation is malformed
    const auto dec = tr::wire::decode(bytes);
    return !dec.has_value() && *want == error_name(dec.error());
}

// --- input.bin legality pre-pass (#1587) ------------------------------------

/**
 * @brief The `expected.json` manifest key a deliberately-illegal `input.bin` declares.
 *
 * The round-trip contract is satisfied by ANY well-formed TLV, so a vector can bank a frame
 * no conformant origin emits and still score `ok` on every core (a since-retired RFC-0027 label
 * vector did, until a99d362f). The legality pre-pass closes that: every `input.bin` must also be a
 * frame the reference would accept as legal, unless its manifest says `"malformed_input":
 * true` — the vectors whose whole point is an address a hop MUST refuse but can still carry.
 */
constexpr std::string_view kMalformedInputKey = "malformed_input";

/**
 * @brief Whether @p case_dir's `expected.json` declares `"malformed_input": true` (tiny scan,
 *        the same no-JSON-parser shape as @ref reject_expectation).
 */
bool malformed_input_declared(const fs::path& case_dir) {
    std::ifstream f(case_dir / "expected.json");
    if (!f) return false;
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const std::string quoted = "\"" + std::string(kMalformedInputKey) + "\"";
    const std::size_t key = text.find(quoted);
    if (key == std::string::npos) return false;
    std::size_t at = text.find(':', key + quoted.size());
    if (at == std::string::npos) return false;
    at = text.find_first_not_of(" \t\r\n", at + 1);
    return at != std::string::npos && text.compare(at, 4, "true") == 0;
}

/**
 * @brief Why a packed `PATH` body is not a legal frame-path address, or `nullopt` if it is.
 *
 * Frame-path context (RFC-0018 §5.4 Amendment 1), the permissive one: escape records are
 * admissible and a foreign `kind` is stepped over by its declared length. What is NOT
 * admissible anywhere is a body that does not tile into records, and a `kind = 0x16` element
 * that is not an RFC-0029 PAIR (`len = 8`) — RFC-0027's retired `len = 4` label included.
 */
std::optional<std::string> packed_path_illegal(std::span<const std::byte> body) {
    std::size_t at = 0;
    while (at < body.size()) {
        const std::size_t span = tr::wire::packed_record_span(body, at);
        if (span == 0) return "PATH body does not tile into packed records (RFC-0018)";
        const auto kind = tr::wire::packed_escape_kind(body, at);
        if (kind == tr::wire::kPackedEscapeKindPair && !tr::wire::path_pair_at(body, at))
            return "PATH carries a malformed `0x16` element: not a PAIR (RFC-0029 §5.1)";
        at += span;
    }
    return std::nullopt;
}

/**
 * @brief Why a `FWD` is not a legal frame, or `nullopt` if it is — RFC-0004 §B's child order
 *        `{ op, dst, [FIELD], src, … }`, with a defined opcode (`READ` or `WRITE`) in the raw
 *        `op` byte and a non-empty `src` on a `READ`.
 *
 * Deliberately the HEAD only: what follows `src` (the payload, the `PATH_REF_REVERSE` child a
 * reply write or a subscribe request carries after it) is op-dependent and already parsed by
 * the terminus; the head is what every conformant origin must spell, and the slot the a99d362f
 * defect dropped. The retired `AWAIT` (2) and `REPLY` (3) name no operation (RFC-0030 §10.1):
 * a vector that carries one declares `malformed_input`.
 */
std::optional<std::string> fwd_illegal(const tlv_t& t) {
    if (!t.opt.pl) return "FWD is not structured (RFC-0004 §B: opt.PL = 1)";
    const auto& ch = t.children;
    const auto is_u8_value = [](const tlv_t& c) {
        return c.type == type_t::VALUE && !c.opt.pl && c.payload.size() == 1;
    };
    if (ch.empty() || !is_u8_value(ch[0])) return "FWD's first child is not a u8 VALUE op";
    // The RAW byte: bits 7-6 are reserved and MUST be zero (RFC-0029 §5.3), so a set bit names
    // no operation, as the terminus reads it. Only a forwarder masks.
    const auto opcode = std::to_integer<std::uint8_t>(ch[0].payload[0]);
    if (opcode > static_cast<std::uint8_t>(tr::graph::fwd_op_t::WRITE))
        return "FWD op names no defined operation, a retired one, or sets a reserved bit "
               "(RFC-0004 §B, RFC-0030 §10.1)";
    // `dst` and `src` MAY each be a `PATH_REF` (RFC-0024 §9.1's amendment of RFC-0004 §B).
    const auto is_address = [](const tlv_t& c) {
        return c.type == type_t::PATH || c.type == type_t::PATH_REF;
    };
    std::size_t i = 1;
    if (i >= ch.size() || !is_address(ch[i])) return "FWD dst is missing or not a PATH / PATH_REF";
    ++i;
    if (i < ch.size() && ch[i].type == type_t::FIELD) ++i;
    if (i >= ch.size() || !is_address(ch[i])) return "FWD src is missing or not a PATH / PATH_REF";
    // A zero-length `src` asks for no reply, and only a WRITE may (RFC-0004 Amendment 2).
    if (opcode == static_cast<std::uint8_t>(tr::graph::fwd_op_t::READ) && ch[i].payload.empty() &&
        ch[i].children.empty())
        return "FWD READ has a zero-length src (RFC-0004 Amendment 2)";
    return std::nullopt;
}

/** @brief Why a decoded tree is not a legal frame, or `nullopt` if every node in it is. */
std::optional<std::string> frame_illegal(const tlv_t& t) {
    if (t.type == type_t::PATH) {
        if (t.opt.pl) return "PATH is structured (RFC-0018: a packed body is opt.PL = 0)";
        if (auto why = packed_path_illegal(t.payload)) return why;
    }
    if (t.type == type_t::FWD) {
        if (auto why = fwd_illegal(t)) return why;
    }
    for (const tlv_t& c : t.children) {
        if (auto why = frame_illegal(c)) return why;
    }
    return std::nullopt;
}

/**
 * @brief The legality verdict for one `input.bin`: `nullopt` when it passes, else the failure
 *        message.
 *
 * Both directions fail: an illegal frame without the flag (the bug class), and a flag on a
 * legal frame (a stale declaration, which would otherwise excuse the next real defect).
 * @param bytes    The vector's `input.bin`.
 * @param declared Whether its manifest declares `"malformed_input": true`.
 */
std::optional<std::string> legality_failure(std::span<const std::byte> bytes, bool declared) {
    const auto dec = tr::wire::decode(bytes);
    if (!dec) return std::string("input.bin does not decode");
    const auto why = frame_illegal(*dec);
    if (why && !declared)
        return "input.bin is not a legal frame (" + *why + ") — a deliberately-illegal vector " +
               "must declare \"" + std::string(kMalformedInputKey) + "\": true in expected.json";
    if (!why && declared)
        return "expected.json declares \"" + std::string(kMalformedInputKey) +
               "\": true but input.bin is a legal frame — drop the flag";
    return std::nullopt;
}

/**
 * @brief True when the in-place node @p n reads exactly as the owning tree @p t: type, opt,
 *        payload bytes, trailer values and every child, recursively (#1648).
 */
bool same_tree(const tr::wire::tlv_node_t& n, const tlv_t& t) {
    if (n.type() != t.type || n.opt() != t.opt || n.trailer() != t.trailer) return false;
    if (!std::ranges::equal(n.payload(), t.payload)) return false;
    std::size_t i = 0;
    for (const tr::wire::tlv_node_t c : n.children()) {
        if (i >= t.children.size() || !same_tree(c, t.children[i])) return false;
        ++i;
    }
    return i == t.children.size();
}

std::vector<std::byte> read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    const std::vector<char> raw((std::istreambuf_iterator<char>(f)),
                                std::istreambuf_iterator<char>());
    std::vector<std::byte> out(raw.size());
    std::ranges::transform(raw, out.begin(), [](char c) {
        return static_cast<std::byte>(static_cast<unsigned char>(c));
    });
    return out;
}

// --- golden builders (construct each seed TLV programmatically) -------------
tlv_t status_ok() { return tlv_t{.type = type_t::STATUS}; }
tlv_t value(std::span<const std::byte> p) { return tlv_t{.type = type_t::VALUE, .payload = p}; }
tlv_t name(std::span<const std::byte> p) { return tlv_t{.type = type_t::NAME, .payload = p}; }

/**
 * @brief A packed two-segment `PATH` (RFC-0018): `opt.PL = 0`, body = `[u8 len][bytes]`
 *        records. The body bytes are OWNED by @p storage, which must outlive the TLV.
 */
tlv_t path2(std::span<const std::byte> a, std::span<const std::byte> b,
            std::vector<std::byte>& storage) {
    storage.clear();
    (void)tr::wire::emit_path_segment(storage, a);
    (void)tr::wire::emit_path_segment(storage, b);
    return tlv_t{.type = type_t::PATH, .payload = std::span<const std::byte>(storage)};
}

tlv_t value_crc(std::span<const std::byte> p) {
    tlv_t t{.type = type_t::VALUE, .payload = p};
    t.opt.cr = true;
    t.trailer =
        tr::wire::trailer_t{.ts = std::nullopt,
                            .crc = tr::wire::crc_t{.width = tr::wire::crc_t::width_t::CRC32C,
                                                   .value = tr::crc::crc32c(p)}};
    return t;
}

// --- encode/decode symmetry (#886) -----------------------------------------

/** @brief A `PATH_REF` over @p body, with the raw structural bits a caller could set. */
tlv_t path_ref(std::span<const std::byte> body, bool pl = false, bool ll = false) {
    tlv_t t{.type = type_t::PATH_REF};
    t.opt.pl = pl;
    t.opt.ll = ll;
    // PL routes the body through `children`, exactly as a caller who mistook a PATH_REF for a
    // structured type would build it; otherwise the body is the opaque element array.
    if (pl) {
        t.children.push_back(name(body));
    } else {
        t.payload = body;
    }
    return t;
}

/** @brief A structured `FWD` wrapping one child — the nesting case for the symmetry property. */
tlv_t fwd_wrapping(const tlv_t& child) {
    tlv_t t{.type = type_t::FWD};
    t.opt.pl = true;
    t.children.push_back(child);
    return t;
}

/**
 * @brief One symmetry case: a tree, and whether `encode` is required to accept it.
 *
 * `accepted == false` is not "this is untestable" — it is the assertion that `encode` REFUSES,
 * which is the half of the property that was missing before #886.
 */
struct symmetry_case_t {
    std::string what; /**< @brief The shape, as it appears on the PASS/FAIL line. */
    tlv_t tlv;        /**< @brief The tree to serialize. */
    bool accepted;    /**< @brief Whether `encode` must emit bytes rather than refuse. */
};

/**
 * @brief The standing codec property: every `encode()` SUCCESS must `decode()` (#886).
 *
 * This is the durable instrument, not a regression test for one shape. `encode` and
 * `grammar::parse_header` are two spellings of one grammar, and nothing but this property
 * keeps them honest: before #886 an ill-formed `PATH_REF` `tlv_t` serialized happily and
 * `decode` answered `tr::frame::invalid`, so the library round-tripped into a frame it
 * would not accept. Any future per-type rule added to the decoder and forgotten in the
 * encoder fails here.
 *
 * Refusal is spelled "emits nothing" — an accepted TLV always carries at least its 4-byte
 * header, so an empty result cannot be confused with a legal encoding.
 */
void check_symmetry(const symmetry_case_t& c) {
    const std::vector<std::byte> bytes = tr::wire::encode(c.tlv);
    check(bytes.empty() != c.accepted,
          c.what + (c.accepted ? " — encode emits" : " — encode refuses (emits nothing)"));
    // The property proper. Guarded on non-empty so a refusal does not score a vacuous pass:
    // decode() of an empty buffer fails, which would read as "the property holds" for every
    // rejected case. The acceptance check above is what makes this non-vacuous.
    if (!bytes.empty()) {
        const auto dec = tr::wire::decode(bytes);
        check(dec.has_value(), c.what + " — and the emitted bytes decode");
    }
}

// --- noise/ identity cases (RFC-0038 Appendix A, #3336) -----------------------
#if defined(LIBTRACER_NOISE_CRYPTO_OPENSSL) || defined(LIBTRACER_NOISE_CRYPTO_SODIUM) || \
    defined(LIBTRACER_NOISE_CRYPTO_PSA)
/** @brief Whether this build has a Noise crypto backend to replay the noise/ cases on. */
constexpr bool kHasNoise = true;

/**
 * @brief The string value of the first @p key in @p text (tiny scan, no JSON parser: every key
 *        of an identity.json is unique, except inside `checks`, which is scanned per object).
 */
std::string identity_str(std::string_view text, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    const std::size_t at = text.find(needle);
    if (at == std::string_view::npos) return {};
    const std::size_t open = text.find('"', text.find(':', at + needle.size()));
    const std::size_t close = text.find('"', open + 1);
    return std::string(text.substr(open + 1, close - open - 1));
}

/** @brief The bytes of the hex value of @p key in @p text; empty when absent. */
std::vector<std::byte> identity_bytes(std::string_view text, std::string_view key) {
    return from_hex(identity_str(text, key)).value_or(std::vector<std::byte>{});
}

/** @brief The 32-byte hex value of @p key in @p text; zero when absent or not 32 bytes. */
tr::net::noise::key32_t identity_key(std::string_view text, std::string_view key) {
    tr::net::noise::key32_t k{};
    const auto b = identity_bytes(text, key);
    if (b.size() == k.size()) std::ranges::copy(b, k.begin());
    return k;
}

/** @brief The decimal value of @p key in @p text; 0 when absent. */
std::uint64_t identity_number(std::string_view text, std::string_view key) {
    return std::stoull("0" + identity_str(text, key));
}

/** @brief Counts the backend's X25519 work, so a MAC verdict is shown to run none. */
struct x25519_census_t {
    static inline std::size_t calls = 0; /**< @brief `set` and `agree` calls. */
};

/** @brief The build's backend with its X25519 calls counted. */
struct counted_crypto_t : tr::net::noise::default_crypto_t {
    /** @brief The wrapped key pair, counting each call. */
    struct dh_key_t : tr::net::noise::default_crypto_t::dh_key_t {
        /** @brief Counted `set`. */
        [[nodiscard]] bool set(const tr::net::noise::key32_t& p, tr::net::noise::key32_t& pub) {
            ++x25519_census_t::calls;
            return tr::net::noise::default_crypto_t::dh_key_t::set(p, pub);
        }
        /** @brief Counted `agree`. */
        [[nodiscard]] bool agree(const tr::net::noise::key32_t& peer,
                                 tr::net::noise::key32_t& out) const {
            ++x25519_census_t::calls;
            return tr::net::noise::default_crypto_t::dh_key_t::agree(peer, out);
        }
    };
};

/** @brief The text of @p dir's identity.json. */
std::string identity_text(const fs::path& dir) {
    std::ifstream f(dir / "identity.json");
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

/** @brief `ed25519-to-x25519`: both halves of the key map, the negated key and the refusals. */
void check_key_map(const std::string& text, const std::string& at) {
    namespace noise = tr::net::noise;
    using B = noise::default_crypto_t;
    check(B::init(), at + "the backend initialises");
    for (const std::string device : {"device_a", "device_b"}) {
        const std::size_t from = text.find("\"" + device + "\"");
        const std::string_view obj =
            std::string_view(text).substr(from, text.find('}', from) - from);
        const noise::key32_t seed = identity_key(obj, "ed25519_seed");
        const noise::key32_t ed = identity_key(obj, "ed25519_public");
        const noise::key32_t xpub = identity_key(obj, "x25519_public");
        const noise::key32_t xpriv = identity_key(obj, "x25519_private");
        const auto mapped = noise::ed25519_to_x25519(ed);
        check(mapped && *mapped == xpub, at + device + ": the public key maps (RFC 7748 §4.1)");
        std::array<std::byte, 64> h{};
        noise::key32_t sk{};
        const bool hashed = B::hash512(seed, h);
        std::copy_n(h.begin(), sk.size(), sk.begin());
        sk[0] &= std::byte{0xF8};
        sk[31] = (sk[31] & std::byte{0x7F}) | std::byte{0x40};
        check(hashed && sk == xpriv, at + device + ": the scalar is clamped SHA-512(seed)[0..32]");
        noise::node_key_t<B> k;
        check(k.install_ed25519(seed, ed) && k.public_key() == xpub,
              at + device + ": the node key installs, X25519(sk, 9) equal to the mapped key");
    }
    const std::size_t neg = text.find("\"negated_device_b\"");
    const std::string_view nobj = std::string_view(text).substr(neg, text.find('}', neg) - neg);
    const auto nmap = noise::ed25519_to_x25519(identity_key(nobj, "ed25519_public"));
    check(nmap && *nmap == identity_key(nobj, "x25519_public"),
          at + "-B maps to the same X25519 key as B: the sign of x is lost");
    const std::size_t ref = text.find("\"refused\"");
    const std::string_view robj = std::string_view(text).substr(ref, text.find('}', ref) - ref);
    for (const char* name : {"neutral_element_y_1", "order_2_y_minus_1", "non_canonical_y_equals_p",
                             "x_zero_with_sign_bit", "mixed_order_b_plus_order_2"})
        check(!noise::ed25519_to_x25519(identity_key(robj, name)),
              at + "refused: " + name + ", as libsodium refuses it");
    const std::size_t br = text.find("\"browser\"");
    const std::string_view bobj = std::string_view(text).substr(br, text.find('}', br) - br);
    noise::node_key_t<B> browser;
    check(browser.install_x25519(identity_key(bobj, "x25519_private")) &&
              browser.public_key() == identity_key(bobj, "x25519_public"),
          at + "a bare X25519 browser key installs");
}

/**
 * @brief One handshake case, replayed through two @ref tr::net::noise::handshake_t sides:
 *        every message, the trailer of a PSK first message, the handshake hash, both transport
 *        keys and the four transport datagrams, byte for byte.
 */
void check_identity_handshake(const std::string& text, const std::string& at) {
    namespace noise = tr::net::noise;
    using B = noise::default_crypto_t;
    const std::string name = identity_str(text, "protocol_name");
    const noise::pattern_t pattern =
        name == noise::describe(noise::pattern_t::XXPSK3).name   ? noise::pattern_t::XXPSK3
        : name == noise::describe(noise::pattern_t::IKPSK2).name ? noise::pattern_t::IKPSK2
                                                                 : noise::pattern_t::IK;
    const noise::pattern_desc_t& desc = noise::describe(pattern);
    check(B::init() && name == desc.name &&
              identity_bytes(text, "prologue") ==
                  std::vector<std::byte>(std::as_bytes(std::span(noise::kPrologue)).begin(),
                                         std::as_bytes(std::span(noise::kPrologue)).end()),
          at + "the protocol name and the prologue are RFC-0038 §6.4's");
    noise::node_key_t<B> si;
    noise::node_key_t<B> sr;
    check(si.install_x25519(identity_key(text, "initiator_static_private")) &&
              si.public_key() == identity_key(text, "initiator_static_public") &&
              sr.install_x25519(identity_key(text, "responder_static_private")) &&
              sr.public_key() == identity_key(text, "responder_static_public"),
          at + "both static keys install to their recorded public keys");
    const noise::key32_t psk = identity_key(text, "psk");
    const std::uint64_t counter = identity_number(text, "msg1_counter_decimal");
    noise::key32_t k_mac{};
    check(!desc.psk || noise::first_mac_key<B>(psk, k_mac), at + "K_mac from the PSK");
    noise::handshake_t<B> i(pattern, noise::role_t::INITIATOR, si, psk, sr.public_key());
    noise::handshake_t<B> r(pattern, noise::role_t::RESPONDER, sr, psk, noise::key32_t{});
    const noise::key32_t ei = identity_key(text, "initiator_ephemeral_private");
    const noise::key32_t er = identity_key(text, "responder_ephemeral_private");
    for (std::uint8_t idx = 0; idx < desc.messages; ++idx) {
        const std::string n = std::to_string(idx + 1);
        noise::handshake_t<B>& w = idx % 2 == 0 ? i : r;
        noise::handshake_t<B>& rd = idx % 2 == 0 ? r : i;
        const std::vector<std::byte> payload = identity_bytes(text, "msg" + n + "_payload");
        const bool trailer = idx == 0 && desc.psk;
        std::vector<std::byte> d(w.message_bytes(payload.size()) +
                                 (trailer ? noise::kTrailerBytes : 0));
        const auto wrote = w.write(idx % 2 == 0 ? ei : er, payload, d);
        const bool sealed = wrote && (!trailer || noise::seal_first_mac<B>(k_mac, counter, d));
        check(sealed && to_hex(d) == identity_str(text, "msg" + n) &&
                  std::to_string(d.size()) == identity_str(text, "msg" + n + "_bytes_decimal"),
              at + "msg" + n + " (" + std::to_string(d.size()) + " B), written byte for byte");
        if (trailer) {
            const auto got = noise::check_first_mac<B>(k_mac, d);
            check(got && *got == counter,
                  at + "msg1's trailer: the MAC verifies, the counter reads");
        }
        const auto read =
            rd.read(std::span(d).first(d.size() - (trailer ? noise::kTrailerBytes : 0)));
        check(read && std::ranges::equal(*read, payload),
              at + "msg" + n + " read by the other side, its payload decrypted in place");
    }
    check(i.done() && r.done() && i.remote_static() == sr.public_key() &&
              r.remote_static() == si.public_key(),
          at + "both sides done, each holding the other's static key");
    check(to_hex(i.symmetric_state().handshake_hash()) == identity_str(text, "handshake_hash") &&
              to_hex(r.symmetric_state().handshake_hash()) == identity_str(text, "handshake_hash"),
          at + "both sides' handshake hash");
    noise::key32_t k1{};
    noise::key32_t k2{};
    check(i.symmetric_state().split(k1, k2) && to_hex(k1) == identity_str(text, "k_i2r") &&
              to_hex(k2) == identity_str(text, "k_r2i"),
          at + "Split(): k_i2r and k_r2i");
    noise::transport_cipher_t<B> ti;
    noise::transport_cipher_t<B> tr_;
    check(i.split(ti).has_value() && r.split(tr_).has_value(), at + "both sides split");
    const auto phase = static_cast<std::uint8_t>(identity_number(text, "transport_phase_decimal"));
    const auto transport = [&](noise::transport_cipher_t<B>& from, noise::transport_cipher_t<B>& to,
                               std::uint64_t nonce, std::string_view frame, std::string_view want) {
        const std::vector<std::byte> pt =
            frame.empty() ? std::vector<std::byte>{} : identity_bytes(text, frame);
        std::vector<std::byte> d(pt.size() + noise::kTransportOverhead);
        const auto n = from.seal(phase, nonce, pt, d);
        const bool wrote = n && to_hex(d) == identity_str(text, want);
        const auto h = noise::parse_transport_header(d);
        const auto opened = to.open(h.value_or(noise::transport_header_t{}), d);
        return wrote && h && opened && std::ranges::equal(*opened, pt);
    };
    check(transport(ti, tr_, 0, "", "confirmation"), at + "the empty confirmation, i->r");
    check(transport(ti, tr_, 1, "frame_i2r", "datagram_i2r"), at + "frame i->r");
    check(transport(tr_, ti, 0, "", "acknowledgement"), at + "the empty acknowledgement, r->i");
    check(transport(tr_, ti, 1, "frame_r2i", "datagram_r2i"), at + "frame r->i");
}

/**
 * @brief `psk-first-message-mac`: `K_mac` for both PSKs, and every check's verdict from RFC-0038
 *        §7.2 steps 1, 3 and 4 alone (size and type, the MAC, the counter against the mark), with
 *        no X25519 call before the verdict.
 */
void check_first_message_mac(const std::string& text, const std::string& at) {
    namespace noise = tr::net::noise;
    using B = counted_crypto_t;
    noise::key32_t k{};
    noise::key32_t kc{};
    check(B::init(), at + "the backend initialises");
    // K_mac under the fleet and the claim PSKs of Appendix A.2.
    noise::key32_t fleet{};
    noise::key32_t claim{};
    for (std::size_t j = 0; j < 32; ++j) {
        fleet[j] = static_cast<std::byte>(j);
        claim[j] = static_cast<std::byte>(31 - j);
    }
    check(noise::first_mac_key<B>(fleet, k) && to_hex(k) == identity_str(text, "k_mac"),
          at + "K_mac under the fleet PSK");
    check(noise::first_mac_key<B>(claim, kc) && to_hex(kc) == identity_str(text, "k_mac_claim"),
          at + "K_mac under the claim PSK");
    std::size_t from = text.find("\"checks\"");
    std::size_t n = 0;
    while ((from = text.find("\"variant\"", from)) != std::string::npos) {
        const std::size_t end = text.find('}', from);
        const std::string_view obj = std::string_view(text).substr(from, end - from);
        from = end;
        ++n;
        const std::vector<std::byte> d = identity_bytes(obj, "datagram");
        const std::uint64_t mark = identity_number(obj, "responder_mark_decimal");
        const std::size_t calls = x25519_census_t::calls;
        std::string verdict = "accept";
        const std::uint8_t type = d.empty() ? 0 : std::to_integer<std::uint8_t>(d[0]);
        const std::size_t fixed = type == 0x18 ? 73 : type == 0x28 ? 122 : 0;
        noise::key32_t km{};
        if (fixed == 0 || d.size() < fixed || d.size() > fixed + noise::kMaxCredentialBytes) {
            verdict = "malformed_rx";
        } else if (!noise::first_mac_key<B>(identity_key(obj, "responder_psk"), km)) {
            verdict = "backend";
        } else if (const auto c = noise::check_first_mac<B>(km, d); !c) {
            verdict = "noise_handshake_failed";
        } else if (*c <= mark) {
            verdict = "noise_handshake_replayed";
        }
        const std::size_t ran = x25519_census_t::calls - calls;
        check(verdict == identity_str(obj, "expected") &&
                  std::to_string(ran) ==
                      identity_str(obj, "x25519_operations_before_verdict_decimal"),
              at + identity_str(obj, "variant") + ": " + verdict + ", " + std::to_string(ran) +
                  " X25519 operations");
    }
    check(n == 21, at + "every check is judged (three first messages, seven each)");
}

/** @brief One noise/ case, replayed on the build's backend, by its kind. */
void check_noise_case(const fs::path& dir, const std::string& label) {
    const std::string text = identity_text(dir);
    const std::string at = label + ": ";
    const std::string name = dir.filename().string();
    if (name == "ed25519-to-x25519") return check_key_map(text, at);
    if (name == "psk-first-message-mac") return check_first_message_mac(text, at);
    check_identity_handshake(text, at);
}
#else
/** @brief Whether this build has a Noise crypto backend to replay the noise/ cases on. */
constexpr bool kHasNoise = false;

/** @brief Built without a Noise backend: nothing to replay a case on. */
void check_noise_case(const fs::path&, const std::string&) {}
#endif
}  // namespace

int main(int argc, char** argv) {
    // `--roundtrip`: differential-fuzz batch mode (no vectors dir). See run_roundtrip.
    if (argc > 1 && std::string_view(argv[1]) == "--roundtrip") {
        return run_roundtrip();
    }

    // The vectors (#2990), first match wins:
    // - the `--tap <vectors-dir>` argument that the polyglot driver passes (HARNESS.md);
    // - LIBTRACER_VECTORS_DIR, which ctest sets;
    // - else conformance/vectors/v1 under the working directory, which is the repo root
    //   for run-all.py, diff_fuzz.py and gen_results_page.py.
    // Unlike the plain test binaries, this driver runs outside ctest, so it does not stop on an
    // unset variable. The default is relative, so no checkout path is compiled in.
    const char* const env = std::getenv("LIBTRACER_VECTORS_DIR");
    const bool tap = argc > 1 && std::string_view(argv[1]) == "--tap";
    const fs::path vroot = tap && argc > 2                  ? fs::path{argv[2]}
                           : env != nullptr && *env != '\0' ? fs::path{env}
                                                            : fs::path{"conformance/vectors/v1"};

    // `--tap`: emit the portable cross-core contract (encode(decode(input)) == input,
    // per vector) as TAP for the polyglot driver (conformance/HARNESS.md).
    if (tap) {
        std::vector<std::pair<std::string, bool>> tap;
        for (const auto& e : fs::recursive_directory_iterator(vroot)) {
            const auto fname = e.path().filename();
            if (fname != "input.bin" && fname != "reject.bin") continue;
            const std::string rel = fs::relative(e.path().parent_path(), vroot).generic_string();
            const std::vector<std::byte> bytes = read_file(e.path());
            if (fname == "reject.bin") {
                tap.emplace_back(rel, check_reject(e.path(), bytes));
                continue;
            }
            const auto dec = tr::wire::decode(bytes);
            tap.emplace_back(rel, dec.has_value() && tr::wire::encode(*dec) == bytes);
        }
        std::sort(tap.begin(), tap.end());
        std::printf("TAP version 13\n1..%zu\n", tap.size());
        int n = 0, fails = 0;
        for (const auto& [rel, ok] : tap) {
            std::printf("%s %d - %s\n", ok ? "ok" : "not ok", ++n, rel.c_str());
            if (!ok) ++fails;
        }
        return fails == 0 ? 0 : 1;
    }

    std::printf("Generic roundtrip (decode -> encode == input.bin):\n");
    for (const auto& e : fs::recursive_directory_iterator(vroot)) {
        if (e.path().filename() != "input.bin") continue;
        const std::string label = e.path().parent_path().filename().string();
        const std::vector<std::byte> bytes = read_file(e.path());
        const auto dec = tr::wire::decode(bytes);
        if (!dec) {
            check(false, label + " (decode failed)");
            continue;
        }
        check(tr::wire::encode(*dec) == bytes, label);
    }

    std::printf("Input legality (input.bin is a legal frame, or declares %s):\n",
                std::string(kMalformedInputKey).c_str());
    for (const auto& e : fs::recursive_directory_iterator(vroot)) {
        if (e.path().filename() != "input.bin") continue;
        const fs::path dir = e.path().parent_path();
        const std::string label = fs::relative(dir, vroot).generic_string();
        const auto fail = legality_failure(read_file(e.path()), malformed_input_declared(dir));
        check(!fail, label + (fail ? ": " + *fail : std::string()));
    }
    {
        // The gate itself, against known-bad frames: a READ with an empty `src`, and a frame
        // carrying the retired REPLY opcode (RFC-0030 §10.1). Undeclared each must fail and the
        // message must name the flag; declared each must pass.
        static constexpr std::array empty_src_read{
            std::byte{0x0F}, std::byte{0x40}, std::byte{0x0D}, std::byte{0x00},  // FWD, PL=1
            std::byte{0x01}, std::byte{0x00}, std::byte{0x01}, std::byte{0x00},
            std::byte{0x00},                                                     // op = READ
            std::byte{0x06}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},  // dst = /
            std::byte{0x06}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},  // src = <empty>
        };
        static constexpr std::array retired_reply{
            std::byte{0x0F}, std::byte{0x40}, std::byte{0x0F}, std::byte{0x00},  // FWD, PL=1
            std::byte{0x01}, std::byte{0x00}, std::byte{0x01}, std::byte{0x00},
            std::byte{0x03},                                                     // op = 3
            std::byte{0x06}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},  // dst = /
            std::byte{0x06}, std::byte{0x00}, std::byte{0x02}, std::byte{0x00},  // src = /x
            std::byte{0x01}, std::byte{'x'},
        };
        for (const std::span<const std::byte> bad : {std::span<const std::byte>(empty_src_read),
                                                     std::span<const std::byte>(retired_reply)}) {
            const auto undeclared = legality_failure(bad, /*declared=*/false);
            check(undeclared && undeclared->find(kMalformedInputKey) != std::string::npos,
                  "an undeclared illegal input.bin fails, naming the malformed_input flag");
            check(!legality_failure(bad, /*declared=*/true),
                  "the same frame passes once it declares malformed_input");
        }
        // A reply write is a legal frame: a WRITE whose `PATH_REF_REVERSE` child stands before
        // its payload passes undeclared.
        static constexpr std::array reply_write{
            std::byte{0x0F}, std::byte{0x40}, std::byte{0x19}, std::byte{0x00},  // FWD, PL=1
            std::byte{0x01}, std::byte{0x00}, std::byte{0x01}, std::byte{0x00},
            std::byte{0x01},                                                     // op = WRITE
            std::byte{0x06}, std::byte{0x00}, std::byte{0x02}, std::byte{0x00},  // dst = /x
            std::byte{0x01}, std::byte{'x'},  std::byte{0x06}, std::byte{0x00},
            std::byte{0x00}, std::byte{0x00},                                    // src = <empty>
            std::byte{0x15}, std::byte{0x00}, std::byte{0x02}, std::byte{0x00},  // 0x15{x}
            std::byte{0x01}, std::byte{'x'},  std::byte{0x09}, std::byte{0x00},
            std::byte{0x00}, std::byte{0x00},  // STATUS{}
        };
        check(!legality_failure(reply_write, /*declared=*/false),
              "a reply write (WRITE, empty src, 0x15, payload) is a legal input.bin");
    }

    std::printf("Negative vectors (decode(reject.bin) fails with expected.json's error):\n");
    for (const auto& e : fs::recursive_directory_iterator(vroot)) {
        if (e.path().filename() != "reject.bin") continue;
        const std::string label = e.path().parent_path().filename().string();
        check(check_reject(e.path(), read_file(e.path())), label);
    }

    // The in-place walker must accept, refuse and read the corpus exactly as `decode` does
    // (#1648): same verdict, same error, same tree.
    std::printf("Walker equivalence (tlv_node_t::over + children() == decode, every vector):\n");
    for (const auto& e : fs::recursive_directory_iterator(vroot)) {
        const auto fname = e.path().filename();
        if (fname != "input.bin" && fname != "reject.bin") continue;
        const std::string label = e.path().parent_path().filename().string();
        const std::vector<std::byte> bytes = read_file(e.path());
        const auto dec = tr::wire::decode(bytes);
        const auto node = tr::wire::tlv_node_t::over(bytes);
        if (!dec) {
            check(!node && node.error() == dec.error(), label + " (refused alike)");
            continue;
        }
        check(node && same_tree(*node, *dec) && std::ranges::equal(node->bytes(), bytes),
              label + " (read alike)");
    }

    // noise/ cases are handshake transcripts (RFC-0038 Appendix A), not frames: no input.bin, so
    // the codec walks above and the --tap matrix never see them. A build with a Noise crypto
    // backend replays each identity.json on that backend (#3336).
    std::printf("Noise cases (noise/*/identity.json, backend %s):\n",
                kHasNoise ? "of this build" : "none: skipped");
    for (const auto& e : fs::recursive_directory_iterator(vroot)) {
        if (e.path().filename() != "identity.json") continue;
        const fs::path dir = e.path().parent_path();
        const std::string label = fs::relative(dir, vroot).generic_string();
        if (!kHasNoise) {
            std::printf("  [SKIP] %s (configure with -DLIBTRACER_NOISE_CRYPTO=...)\n",
                        label.c_str());
            continue;
        }
        check_noise_case(dir, label);
    }

    std::printf("Golden builders (encode == input.bin && decode == built):\n");
    static constexpr std::array b_true{std::byte{0x01}};
    static constexpr std::array b_val{std::byte{0xAA}, std::byte{0xBB}, std::byte{0xCC},
                                      std::byte{0xDD}, std::byte{0xEE}};
    static constexpr std::array s_sensor{std::byte{'s'}, std::byte{'e'}, std::byte{'n'},
                                         std::byte{'s'}, std::byte{'o'}, std::byte{'r'}};
    static constexpr std::array s_temp{std::byte{'t'}, std::byte{'e'}, std::byte{'m'},
                                       std::byte{'p'}};

    const auto golden = [&](const std::string& sub, const tlv_t& built) {
        const std::vector<std::byte> input = read_file(vroot / sub / "input.bin");
        check(tr::wire::encode(built) == input, sub + " encode");
        const auto dec = tr::wire::decode(input);
        check(dec.has_value() && tr::wire::equal(*dec, built), sub + " decode");
    };
    golden("framing/empty-status-ok", status_ok());
    golden("tlv-types/value-bool-true", value(b_true));
    std::vector<std::byte> sensor_temp_body;
    golden("path/path-sensor-temp", path2(s_sensor, s_temp, sensor_temp_body));
    golden("crc/value-crc32c", value_crc(b_val));

    std::printf("Encode/decode symmetry (every encode() success must decode()):\n");
    {
        // Two well-formed PATH_REF elements, little-endian: (index 7, gen 3), (index 9, gen 1).
        const std::vector<std::byte> ref_body = {
            std::byte{0x07}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
            std::byte{0x03}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
            std::byte{0x09}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
            std::byte{0x01}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}};

        // Bodies are owned here because tlv_t::payload BORROWS. Sizes, not magic numbers: the
        // §4.3 bound and the element stride both come from path_ref.hpp.
        const std::vector<std::byte> odd_body(tr::wire::kPathRefElementBytes + 1, std::byte{0});
        const std::vector<std::byte> over_body(
            tr::wire::kMaxPathRefBodyBytes + tr::wire::kPathRefElementBytes, std::byte{0});
        const std::vector<std::byte> at_bound_body(tr::wire::kMaxPathRefBodyBytes, std::byte{0});
        const std::vector<std::byte> empty_body;

        const symmetry_case_t cases[] = {
            {"empty STATUS", status_ok(), true},
            {"VALUE over opaque bytes", value(b_val), true},
            {"packed PATH of two segment records", path2(s_sensor, s_temp, sensor_temp_body), true},
            {"VALUE with a CRC32C trailer", value_crc(b_val), true},
            {"PATH_REF, two elements", path_ref(ref_body), true},
            {"PATH_REF, zero elements", path_ref(empty_body), true},
            {"PATH_REF at the RFC-0024 §4.3 bound", path_ref(at_bound_body), true},
            {"PATH_REF with opt.PL set", path_ref(ref_body, /*pl=*/true), false},
            {"PATH_REF with opt.LL set", path_ref(ref_body, /*pl=*/false, /*ll=*/true), false},
            {"PATH_REF whose length % 8 != 0", path_ref(odd_body), false},
            {"PATH_REF past the RFC-0024 §4.3 bound", path_ref(over_body), false},
            {"FWD carrying a well-formed PATH_REF", fwd_wrapping(path_ref(ref_body)), true},
            {"FWD carrying an ill-formed PATH_REF", fwd_wrapping(path_ref(ref_body, /*pl=*/true)),
             false},
        };
        for (const symmetry_case_t& c : cases) check_symmetry(c);

        // The accepted spelling must not have drifted either: the generic encode() of a
        // well-formed PATH_REF is the 4-byte envelope (`14 00 <u16 LE length>`) and the body.
        std::vector<std::byte> expect = {std::byte{0x14}, std::byte{0x00}, std::byte{0x10},
                                         std::byte{0x00}};
        expect.insert(expect.end(), ref_body.begin(), ref_body.end());
        check(tr::wire::encode(path_ref(ref_body)) == expect,
              "a well-formed PATH_REF encodes to its envelope and element bytes");
    }

    std::printf("Targeted asserts:\n");
    check(tr::crc::crc32c(b_val) == 0x2312C9B6u, "crc32c(AABBCCDDEE) == 0x2312C9B6");
    {
        static constexpr std::array want{std::byte{0x09}, std::byte{0}, std::byte{0}, std::byte{0}};
        check(std::ranges::equal(tr::wire::encode(status_ok()), want),
              "empty STATUS encodes to 09 00 00 00");
    }
    {
        // The bytes are BOUND: `decode` borrows, and the packed body is read through the
        // decoded node's payload span, so a temporary here would dangle.
        const std::vector<std::byte> path_bytes =
            read_file(vroot / "path/path-sensor-temp" / "input.bin");
        const auto dec = tr::wire::decode(path_bytes);
        // RFC-0018: the body is packed records, so a PATH decodes as ONE opaque node whose
        // payload tiles into `06 'sensor' 04 'temp'` — 12 bytes, no child TLVs at all.
        check(dec.has_value() && !dec->opt.pl && dec->children.empty() &&
                  dec->payload.size() == 12 && tr::wire::packed_path_valid_key(dec->payload),
              "PATH decodes to one packed 12-byte body of two literal records");
    }
    {
        const std::vector<std::byte> bad{std::byte{0x09}, std::byte{0x01}, std::byte{0},
                                         std::byte{0}};
        const auto dec = tr::wire::decode(bad);
        check(!dec.has_value() && dec.error() == tr::wire::err_t::FRAME_INVALID,
              "reserved-bit input rejected as frame::invalid");
    }

    return tr::testing::summary("conformance_runner");
}
