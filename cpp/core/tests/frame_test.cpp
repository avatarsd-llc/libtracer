/**
 * @file
 * @brief Frame-codec nesting + length-width tests.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Locks the docs/reference/01 §"Iterative parsing
 * requirement" under RFC-0006: nested TLVs are parsed iteratively (no
 * recursion) and depth is bounded by the RECEIVER'S decode resources, never a
 * constant. A heap-resourced decode parses a frame far deeper than the old cap
 * of 32; a null-spill grammar walk whose inline slots ARE its whole budget
 * rejects a deeper frame cleanly as NESTING_TOO_DEEP ("exceeds this receiver's
 * decode resources") — no crash, no throw.
 *
 * Also locks the ONE length-width policy (#924): `encode` goes through
 * `emit_tlv`, so a `tlv_t` built programmatically with a default `opt`
 * (`ll = false`) over a body larger than 0xFFFF widens to the u32 LL form and
 * round-trips through `decode` instead of serializing a length truncated to
 * `size & 0xFFFF`. Bodies at or under 0xFFFF stay byte-identical — pinned.
 */

#include "libtracer/core/frame.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "libtracer/core/grammar.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::testing::check;

/**
 * @brief Build a tree whose leaf sits at @p leaf_depth: `leaf_depth` structured
 *        PATH wrappers (opt.PL=1) around one empty opaque VALUE leaf (root = 0).
 */
tr::wire::tlv_t build_nested(int leaf_depth) {
    tr::wire::tlv_t node;
    if (leaf_depth == 0) {
        node.type = tr::wire::type_t::VALUE;  // opaque leaf, empty payload
        return node;
    }
    node.type = tr::wire::type_t::PATH;
    node.opt.pl = true;
    node.children.push_back(build_nested(leaf_depth - 1));
    return node;
}

/** @brief Count nesting depth of a decoded tree (root = 0). */
int measured_depth(const tr::wire::tlv_t& t) {
    int d = 0;
    const tr::wire::tlv_t* cur = &t;
    while (!cur->children.empty()) {
        cur = &cur->children.front();
        ++d;
    }
    return d;
}

/** @brief A walk sink that models nothing — drives grammar::walk as a validator. */
struct null_sink_t {
    /** @brief A structured TLV opened — nothing to model. */
    void on_open(const tr::wire::grammar::header_t&, const tr::wire::grammar::span_cursor_t&) {}
    /** @brief An opaque TLV visited — nothing to model. */
    void on_leaf(const tr::wire::grammar::header_t&, const tr::wire::grammar::span_cursor_t&) {}
    /** @brief The open node's children completed — nothing to seal. */
    void on_close() {}
};

/**
 * @brief Run grammar::walk over @p bytes with a budget of exactly @p slots
 *        open-node records and NO spill — the receiver's whole decode resource.
 */
std::expected<void, tr::wire::err_t> walk_with_budget(
    const std::vector<std::byte>& bytes,
    std::span<tr::wire::grammar::walk_frame_t<tr::wire::grammar::span_cursor_t>> slots) {
    null_sink_t sink;
    tr::wire::grammar::walk_stack_t<tr::wire::grammar::span_cursor_t> stack(slots, nullptr);
    return tr::wire::grammar::walk(tr::wire::grammar::span_cursor_t{bytes}, sink, stack);
}

/**
 * @brief Read a frame's header length field straight off the wire — u16 LE, or u32 LE when
 *        the emitted `opt` byte carries the LL bit.
 *
 * Deliberately hand-rolled rather than routed through `grammar::parse_header`: the claim
 * under test is what `encode` WROTE, so reading it back through the decoder that also
 * interprets LL would let one bug hide the other.
 */
std::uint64_t wire_length(const std::vector<std::byte>& bytes) {
    const tr::wire::opt_t opt = tr::wire::opt_t::decode(std::to_integer<std::uint8_t>(bytes[1]));
    const std::size_t n = opt.ll ? 4u : 2u;
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < n; ++i) {
        v |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes[2 + i])) << (8u * i);
    }
    return v;
}

/** @brief True iff the emitted `opt` byte of @p bytes has the LL (u32 length) bit set. */
bool wire_ll(const std::vector<std::byte>& bytes) {
    return tr::wire::opt_t::decode(std::to_integer<std::uint8_t>(bytes[1])).ll;
}

}  // namespace

int main() {
    using namespace tr::wire;
    std::printf("Frame nesting (iterative parse, receiver-resource-bounded — RFC-0006):\n");

    // Far deeper than the old cap of 32: a heap-resourced receiver just parses it.
    {
        constexpr int kDeep = 500;
        const tlv_t built = build_nested(kDeep);
        const std::vector<std::byte> bytes = encode(built);
        const auto dec = decode(bytes);
        check(dec.has_value(), "deep nesting (leaf depth 500) decodes on a heap-resourced host");
        if (dec) {
            check(measured_depth(*dec) == kDeep, "decoded tree has depth 500");
            check(equal(*dec, built), "deep frame round-trips byte-exactly");
        }
    }

    // A null-spill walk stack: the inline slots are the receiver's whole budget.
    // A leaf at depth N opens N nodes, so N slots accept it and reject N+1 —
    // with TLV_NESTING_TOO_DEEP ("exceeds this receiver's decode resources").
    {
        constexpr int kBudget = 4;
        grammar::walk_frame_t<grammar::span_cursor_t> slots[kBudget];
        const std::vector<std::byte> fits = encode(build_nested(kBudget));
        const std::vector<std::byte> deeper = encode(build_nested(kBudget + 1));
        check(walk_with_budget(fits, slots).has_value(),
              "frame at the budget (4 open nodes / 4 slots) is accepted");
        const auto rejected = walk_with_budget(deeper, slots);
        check(!rejected.has_value(), "frame past the budget is rejected (no throw, no crash)");
        check(!rejected.has_value() && rejected.error() == err_t::TLV_NESTING_TOO_DEEP,
              "rejection reason is NESTING_TOO_DEEP (exceeds decode resources)");
    }

    std::printf("\nFrame length width (one auto-widen policy for both emitters — #924):\n");

    // A small body emits exactly the bytes it always did: `01 00 04 00 de ad be ef`. This is
    // the pin that the widen did not move the ordinary case.
    {
        const std::array<std::byte, 4> pay{std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE},
                                           std::byte{0xEF}};
        tlv_t small;
        small.type = type_t::VALUE;
        small.payload = pay;
        const std::vector<std::byte> got = encode(small);
        const std::array<std::uint8_t, 8> want{0x01, 0x00, 0x04, 0x00, 0xDE, 0xAD, 0xBE, 0xEF};
        const bool same =
            got.size() == want.size() &&
            std::equal(got.begin(), got.end(), want.begin(),
                       [](std::byte g, std::uint8_t w) { return std::to_integer<int>(g) == w; });
        check(same, "a 4-byte body still emits the pinned 8 bytes (u16 length, byte-identical)");
    }

    // The boundary is `>`, not `>=`: a body of EXACTLY 0xFFFF still fits a u16 and must not
    // widen — otherwise every frame within a byte of the limit would change on the wire.
    {
        const std::vector<std::byte> pay(0xFFFFu, std::byte{0x11});
        tlv_t edge;
        edge.type = type_t::VALUE;
        edge.payload = pay;
        const std::vector<std::byte> bytes = encode(edge);
        check(bytes.size() == 4u + 0xFFFFu && !wire_ll(bytes) && wire_length(bytes) == 0xFFFFu,
              "a body of exactly 0xFFFF keeps the 4-byte u16 header (widen is > not >=)");
    }

    // The defect: a default-opt tlv_t over a 70000-byte OPAQUE body used to serialize its
    // length as 70000 & 0xFFFF == 4464 — a frame a peer mis-frames. It now widens.
    {
        constexpr std::size_t kBig = 70000;  // > 0xFFFF
        std::vector<std::byte> pay(kBig);
        for (std::size_t i = 0; i < kBig; ++i) {
            pay[i] = static_cast<std::byte>((i * 31u + 7u) & 0xFFu);
        }
        tlv_t big;
        big.type = type_t::VALUE;
        big.payload = pay;  // default opt — ll = false, exactly as the defect report builds it
        const std::vector<std::byte> bytes = encode(big);

        check(wire_ll(bytes), "oversize opaque body: encode auto-set the LL bit on the wire");
        check(bytes.size() == 6u + kBig, "oversize opaque body: 6-byte header + the whole body");
        check(wire_length(bytes) == kBig,
              "oversize opaque body: the length field is 70000, not 70000 & 0xFFFF (4464)");

        // Encode/decode symmetry (the #886 sibling concern): the frame encode now emits must be
        // one its own decoder accepts and reconstructs whole.
        const auto dec = decode(bytes);
        check(dec.has_value(), "oversize opaque frame round-trips through decode");
        tlv_t widened = big;
        widened.opt.ll = true;  // the ONLY difference decode should report
        check(dec && equal(*dec, widened),
              "decoded tree == the source tlv_t with opt.ll set (payload intact, untruncated)");
    }

    // Same for a STRUCTURED body: the children each fit a u16, their concatenation does not.
    {
        constexpr std::size_t kSeg = 40000;
        const std::vector<std::byte> a(kSeg, std::byte{0xA5});
        const std::vector<std::byte> b(kSeg, std::byte{0x5A});
        tlv_t root;
        root.type = type_t::PATH;
        root.opt.pl = true;
        tlv_t first;
        first.type = type_t::NAME;
        first.payload = a;
        tlv_t second;
        second.type = type_t::NAME;
        second.payload = b;
        root.children.push_back(first);
        root.children.push_back(second);

        constexpr std::size_t kBody = 2u * (4u + kSeg);  // 80008 > 0xFFFF
        const std::vector<std::byte> bytes = encode(root);
        check(wire_ll(bytes) && wire_length(bytes) == kBody,
              "oversize structured body: LL set and the length field is 80008");
        check(bytes.size() == 6u + kBody, "oversize structured body: 6-byte header + children");

        const auto dec = decode(bytes);
        check(dec.has_value() && dec->children.size() == 2,
              "oversize structured frame decodes to its two NAME children");
        tlv_t widened = root;
        widened.opt.ll = true;
        check(dec && equal(*dec, widened),
              "structured tree round-trips (children keep their own u16 headers)");
    }

    // ---- #1109: the trailer-timestamp WRITER --------------------------------------------

    // stamp_ts + encode/decode round-trip: the writer half of the trailer TS the decoders
    // have always read. The clock is INJECTED — the library reads no ambient time source.
    {
        /** @brief A deterministic injected clock — proves the seam carries the value. */
        struct fake_clock_t final : tr::wire::wire_clock_t {
            std::int64_t t = 0; /**< @brief The instant `now_ns` answers. */
            [[nodiscard]] std::int64_t now_ns() noexcept override { return t; }
        };
        fake_clock_t clk;
        clk.t = 1'234'567'890'123LL;

        tlv_t v;
        v.type = type_t::VALUE;
        const std::array<std::byte, 2> pl{std::byte{0x01}, std::byte{0x02}};
        v.payload = pl;
        tr::wire::stamp_ts(v, clk);
        check(v.opt.ts && !v.opt.tf, "stamp_ts sets opt.TS and keeps TF=0 (absolute form only)");

        const std::vector<std::byte> bytes = encode(v);
        check(bytes.size() == 4u + 2u + 8u, "stamped VALUE = header + payload + 8-byte trailer");
        const auto dec = decode(bytes);
        check(dec.has_value() && dec->trailer.has_value() && dec->trailer->ts.has_value(),
              "stamped frame decodes with a trailer timestamp");
        check(dec && dec->trailer && dec->trailer->ts && !dec->trailer->ts->relative &&
                  dec->trailer->ts->value == clk.t,
              "the decoded stamp is the injected clock's value, absolute form");
    }

    // The silent-zero is LOUD (#1109): opt.TS claimed with no trailer value refuses the
    // encode outright — the old behaviour emitted a frame stamped 1970-01-01T00:00:00Z.
    {
        tlv_t v;
        v.type = type_t::VALUE;
        const std::array<std::byte, 1> pl{std::byte{0x7F}};
        v.payload = pl;
        v.opt.ts = true;  // ... and no trailer value anywhere
        check(encode(v).empty(), "opt.TS with no trailer value refuses the encode (loud)");

        // A value in the WRONG FORM is refused too: the bytes would be read in the other
        // form's width by every conforming receiver.
        v.trailer.emplace();
        v.trailer->ts = tr::wire::timestamp_t{.relative = true, .value = 5};  // TF says absolute
        check(encode(v).empty(), "a trailer value whose form contradicts opt.TF is refused");

        // Coherent again => encodes.
        v.trailer->ts = tr::wire::timestamp_t{.relative = false, .value = 5};
        check(!encode(v).empty(), "the coherent absolute stamp encodes");
    }

    // The emit_tlv trailer-claiming footgun is closed (#1109): emit_tlv writes header + body
    // and nothing after, so a trailer-bearing opt used to mint a frame CLAIMING bytes it did
    // not carry — decoded as truncation. The trailer bits are now structurally impossible
    // through that door.
    {
        std::vector<std::byte> out;
        const std::array<std::byte, 3> body{std::byte{1}, std::byte{2}, std::byte{3}};
        tr::wire::emit_tlv(out, type_t::VALUE, tr::wire::opt_t{.ts = true, .cr = true}, body);
        const auto dec = decode(out);
        check(dec.has_value(), "emit_tlv with a trailer-claiming opt still emits a VALID frame");
        check(dec && !dec->opt.ts && !dec->opt.cr && !dec->trailer.has_value(),
              "emit_tlv cleared the trailer bits it cannot honour (no phantom trailer)");
    }

    // plain_value_payload (#3286) runs the grammar's one header parse instead of over's walk, so
    // its acceptance must be over's: on any input, it accepts iff over accepts a VALUE with PL
    // clear, hands back the same payload span, and on an opaque refusal answers the same err_t.
    // A table of shaped frames seeds a deterministic mutation fuzz (flip, truncate, extend).
    {
        const auto agrees = [](std::span<const std::byte> in) {
            const auto node = tlv_node_t::over(in);
            const auto pay = plain_value_payload(in);
            const bool plain = node && node->type() == type_t::VALUE && !node->opt().pl;
            if (pay.has_value() != plain) return false;
            if (pay)
                return pay->data() == node->payload().data() &&
                       pay->size() == node->payload().size();
            if (node) return pay.error() == err_t::SCHEMA_TYPE_MISMATCH;
            // A structured input may be refused for a child the accessor never reads.
            const bool opaque =
                in.size() < 2 || !opt_t::decode(std::to_integer<std::uint8_t>(in[1])).pl;
            return !opaque || pay.error() == node.error();
        };
        std::vector<std::vector<std::byte>> seeds;
        for (const std::size_t n :
             {std::size_t{0}, std::size_t{4}, std::size_t{300}, std::size_t{70000}}) {
            for (const opt_t opt : {opt_t{}, opt_t{.cr = true}, opt_t{.cr = true, .cw = true},
                                    opt_t{.ts = true, .tf = true}, opt_t{.ts = true, .cr = true}}) {
                tlv_t v{.type = type_t::VALUE, .opt = opt};
                const std::vector<std::byte> body(n, std::byte{0x5A});
                v.payload = body;
                if (opt.ts)
                    v.trailer = trailer_t{.ts = timestamp_t{.relative = opt.tf, .value = 7},
                                          .crc = std::nullopt};
                seeds.push_back(encode(v));
                v.type = type_t::NAME;  // a well-formed opaque TLV that is not a VALUE
                seeds.push_back(encode(v));
            }
        }
        seeds.push_back(encode(build_nested(2)));  // structured
        seeds.push_back(
            {std::byte{0x01}, std::byte{0x40}, std::byte{0}, std::byte{0}});  // VALUE, PL
        bool table_ok = true;
        for (const auto& s : seeds) table_ok = table_ok && !s.empty() && agrees(s);
        check(table_ok, "plain_value_payload accepts exactly what over accepts as a plain VALUE");
        const std::vector<std::byte>& crc32 = seeds[2];  // VALUE, empty payload, CRC-32C
        auto bad_crc = crc32;
        bad_crc.back() ^= std::byte{1};
        const auto crc_fail = plain_value_payload(bad_crc);
        check(!crc_fail && crc_fail.error() == err_t::FRAME_CRC_FAIL,
              "a bad CRC trailer is refused as the grammar refuses it");
        auto trailing = crc32;
        trailing.push_back(std::byte{0});
        const auto trail = plain_value_payload(trailing);
        check(!trail && trail.error() == err_t::FRAME_INVALID,
              "a trailing byte is refused as over refuses it");

        std::uint64_t rng = 0x3286;
        const auto next = [&rng] {
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            return static_cast<std::size_t>(rng >> 33);
        };
        std::size_t disagreements = 0;
        for (int i = 0; i < 20000; ++i) {
            std::vector<std::byte> in = seeds[next() % seeds.size()];
            if (in.size() > 4096) in.resize(4096 + next() % 16);  // keep the fuzz fast
            switch (next() % 3) {
                case 0:  // flip bytes, biased toward the header and the tail
                    for (std::size_t k = 0, flips = 1 + next() % 3; k < flips && !in.empty(); ++k) {
                        const std::size_t at = next() % 2
                                                   ? next() % std::min<std::size_t>(in.size(), 8)
                                                   : next() % in.size();
                        in[at] ^= std::byte{static_cast<std::uint8_t>(1u << (next() % 8))};
                    }
                    break;
                case 1:
                    in.resize(in.empty() ? 0 : next() % in.size());
                    break;
                default:
                    in.resize(in.size() + 1 + next() % 8,
                              std::byte{static_cast<std::uint8_t>(next())});
                    break;
            }
            disagreements += agrees(in) ? 0 : 1;
        }
        check(disagreements == 0, "plain_value_payload agrees with over on 20000 mutated frames");
    }

    return tr::testing::summary("frame");
}
