/**
 * @file
 * @brief fwd_frame_view unit test — drives the FWD offset-dispatch cluster directly (no router, no
 *        transports), the point of extracting it from fwd_router.cpp (the length_prefix_framer
 *        precedent): first-dst-seg / op / control peeks over BOTH cursors (contiguous span +
 *        adversarially split rope), the shrunk-dst / grown-src head rebuild proved BYTE-EXACT
 *        against a reference re-encode, stack_writer_t clamp-to-empty overflow, and malformed
 *        rejects.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#include "libtracer/core/fwd_frame_view.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/rope_decode.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/view.hpp"
#include "route_frame_builder.hpp"  // host-only frame builders (#1779)
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::fwd_op_t;
using tr::wire::opt_t;
using tr::wire::type_t;
using tr::wire::grammar::rope_cursor_t;
using tr::wire::grammar::span_cursor_t;

using tr::testing::check;
using tr::testing::make_value;

using bytes_t = std::vector<std::byte>;

/** @brief One NAME TLV over @p s (canonical bytes via the production emitter). */
bytes_t b_name(std::string_view s) {
    bytes_t out;
    tr::wire::emit_name(out, s);
    return out;
}

/** @brief One structured PATH TLV whose children are the given segment NAMEs. */
bytes_t b_path(std::initializer_list<std::string_view> segs) {
    bytes_t body;
    for (std::string_view s : segs) {
        (void)tr::wire::emit_path_segment(body, s);
    }
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/** @brief One opaque VALUE TLV holding a LE u32. */
bytes_t b_value_u32(std::uint32_t v) {
    bytes_t p(4);
    tr::detail::store_le<std::uint32_t>(p, v);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, p);
    return out;
}

/** @brief Append @p src to @p dst. */
void append(bytes_t& dst, const bytes_t& src) { dst.insert(dst.end(), src.begin(), src.end()); }

/** @brief The 5-byte op VALUE TLV. */
bytes_t b_op(fwd_op_t op) {
    bytes_t out;
    const std::byte ob{static_cast<std::uint8_t>(op)};
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::span<const std::byte>(&ob, 1));
    return out;
}

using tr::testing::b_fwd;

/** @brief A rope over @p bytes split at the given cut points (each cut a link boundary). */
tr::view::rope_t rope_split(std::span<const std::byte> bytes, std::span<const std::size_t> cuts) {
    tr::view::rope_t r;
    std::size_t prev = 0;
    const auto add = [&](std::size_t from, std::size_t to) {
        if (to > from) r.append(make_value(bytes.subspan(from, to - from)));
    };
    for (const std::size_t c : cuts) {
        const std::size_t cut = c > bytes.size() ? bytes.size() : c;
        add(prev, cut);
        prev = cut;
    }
    add(prev, bytes.size());
    return r;
}

/**
 * @brief The first `dst` segment's `[off, len)` as the routing peek reads it, or `nullopt` when
 *        the peek does not answer a canonical `PATH`.
 */
template <class Cursor>
std::optional<std::pair<std::size_t, std::size_t>> first_dst_seg(const Cursor& cur) {
    tr::net::fwd_pre_t pre;
    if (tr::net::peek_fwd_dst_any(cur, pre) != tr::net::fwd_dst_kind_t::PATH) return std::nullopt;
    return std::pair{pre.seg0_off, pre.seg0_len};
}

/** @brief Does the routing peek open a canonical `dst` the mount descent can walk? */
template <class Cursor>
bool opens_path(const Cursor& cur, tr::net::fwd_pre_t& pre) {
    return tr::net::peek_fwd_dst_any(cur, pre) == tr::net::fwd_dst_kind_t::PATH;
}

/**
 * @brief The rebuilt forward-hop frame gathered into one contiguous byte vector — a flat,
 *        one-segment mount (strip-1) named @p inbound_name.
 *
 * The router's own sequence, which is the only one the rebuild has (#1794): the peek reads the
 * frame's headers once, the routing decision records where the consumed segment ends, and the
 * rebuild reuses both. A frame the peek refuses leaves `pre` invalid, which the rebuild refuses.
 */
template <class Cursor>
std::optional<bytes_t> forward_bytes(const Cursor& cur, std::string_view inbound_name) {
    tr::net::fwd_pre_t pre;
    (void)tr::net::peek_fwd_dst_any(cur, pre);
    pre.strip_at = pre.seg0_off + pre.seg0_len;  // consume the one leading segment
    const auto r = tr::net::rebuild_fwd_forward(cur, pre, {}, inbound_name);
    if (!r || !r->ok()) return std::nullopt;
    bytes_t out;
    r->gather(cur,
              [&](std::span<const std::byte> s) { out.insert(out.end(), s.begin(), s.end()); });
    return out;
}

/**
 * @brief The same frame stamped with a TF=0 absolute trailer: `opt.TS` patched into the
 *        header byte, the 8 LE nanosecond bytes appended (#1109).
 */
bytes_t with_ts(bytes_t frame, std::uint64_t ns) {
    opt_t o = opt_t::decode(std::to_integer<std::uint8_t>(frame[1]));
    o.ts = true;
    o.tf = false;
    frame[1] = static_cast<std::byte>(o.encode());
    tr::wire::emit_trailer_ts(frame, /*relative=*/false, static_cast<std::int64_t>(ns));
    return frame;
}

}  // namespace

int main() {
    std::printf("fwd_frame_view — the FWD offset-dispatch cluster, driven directly:\n");

    const bytes_t payload = b_value_u32(0xABCD1234u);

    // 1. The routing peek's segment 0 — span cursor: offsets name the first dst segment's bytes.
    {
        const bytes_t frame =
            b_fwd(fwd_op_t::WRITE, b_path({"child", "x"}), b_path({"c"}), {}, payload);
        const span_cursor_t cur{frame};
        const auto seg = first_dst_seg(cur);
        check(seg.has_value(), "first-dst-seg peek: a structured FWD yields the segment window");
        const std::string_view want = "child";
        check(seg && seg->second == want.size() &&
                  std::memcmp(frame.data() + seg->first, want.data(), want.size()) == 0,
              "first-dst-seg peek: [off, len) re-slices to the segment NAME bytes");
    }

    // 1b. The routing peek's segment 0 — rope cursor, split at EVERY byte boundary: the
    //     offsets must be identical to the contiguous read (they are source-agnostic).
    {
        const bytes_t frame =
            b_fwd(fwd_op_t::READ, b_path({"hop", "leaf"}), b_path({}), {}, payload);
        const auto span_seg = first_dst_seg(span_cursor_t{frame});
        bool all_equal = span_seg.has_value();
        for (std::size_t cut = 1; cut + 1 < frame.size() && all_equal; ++cut) {
            const std::size_t cuts[] = {cut};
            const tr::view::rope_t r = rope_split(frame, cuts);
            const auto rope_seg = first_dst_seg(rope_cursor_t{r});
            all_equal = rope_seg == span_seg;
        }
        check(all_equal, "first-dst-seg peek: every rope split reads the same window as the span");
    }

    // 3. Head rebuild — shrink dst, grow src: BYTE-EXACT vs a reference re-encode.
    {
        const bytes_t frame =
            b_fwd(fwd_op_t::WRITE, b_path({"child", "x"}), b_path({"c"}), {}, payload);
        const auto out = forward_bytes(span_cursor_t{frame}, "in");
        const bytes_t want =
            b_fwd(fwd_op_t::WRITE, b_path({"x"}), b_path({"in", "c"}), {}, payload);
        check(out.has_value(), "rebuild: a forwardable FWD rebuilds");
        check(out == want, "rebuild: shrunk-dst + grown-src bytes == the reference re-encode");
    }

    // 3b. A reply write keeps its EMPTY src and grows its PATH_REF_REVERSE child by this hop's
    //     element — its NAME run when it has no PAIR to give, never nothing (RFC-0030 §8.4).
    {
        bytes_t seed;
        (void)tr::wire::emit_path_segment(seed, "far");
        const bytes_t frame = tr::testing::b_fwd_reply(b_path({"back", "home"}), payload, seed);
        const auto out = forward_bytes(span_cursor_t{frame}, "in");
        bytes_t grown;
        (void)tr::wire::emit_path_segment(grown, "in");
        grown.insert(grown.end(), seed.begin(), seed.end());
        const bytes_t want = tr::testing::b_fwd_reply(b_path({"home"}), payload, grown);
        check(out == want,
              "rebuild: a reply write shrinks dst, keeps src empty and grows the reverse child");
    }

    // 3c. The optional FIELD selector rides through untouched, in position.
    {
        bytes_t sel;
        tr::wire::emit_tlv(sel, type_t::FIELD, opt_t{.pl = true}, b_name("mode"));
        const bytes_t frame =
            b_fwd(fwd_op_t::READ, b_path({"child", "x"}), b_path({"c"}), sel, payload);
        const auto out = forward_bytes(span_cursor_t{frame}, "up");
        const bytes_t want =
            b_fwd(fwd_op_t::READ, b_path({"x"}), b_path({"up", "c"}), sel, payload);
        check(out == want, "rebuild: the FIELD selector is carried byte-identically");
    }

    // 3d. A single-segment dst shrinks to an empty PATH (the next hop is the terminus), and an
    //     EMPTY src stays empty: it is the no-reply marker, which no hop grows (RFC-0030 §8.5).
    {
        const bytes_t frame = b_fwd(fwd_op_t::WRITE, b_path({"child"}), b_path({}), {}, payload);
        const auto out = forward_bytes(span_cursor_t{frame}, "in");
        const bytes_t want = b_fwd(fwd_op_t::WRITE, b_path({}), b_path({}), {}, payload);
        check(out == want,
              "rebuild: a single-segment dst shrinks to an empty PATH; the empty src stays empty");
        const bytes_t read = b_fwd(fwd_op_t::READ, b_path({"child", "x"}), b_path({}), {}, payload);
        check(forward_bytes(span_cursor_t{read}, "in") ==
                  b_fwd(fwd_op_t::READ, b_path({"x"}), b_path({}), {}, payload),
              "rebuild: whatever the op, an empty src crosses the hop empty");
    }

    // 3e. Rope cursor, split at EVERY byte: the gathered egress is byte-identical
    //     to the contiguous rebuild (the ADR-0053 ④b oracle, at the unit level).
    {
        bytes_t sel;
        tr::wire::emit_tlv(sel, type_t::FIELD, opt_t{.pl = true}, b_name("f"));
        const bytes_t frame =
            b_fwd(fwd_op_t::WRITE, b_path({"child", "leaf"}), b_path({"c0"}), sel, payload);
        const auto span_out = forward_bytes(span_cursor_t{frame}, "bus7");
        bool all_equal = span_out.has_value();
        for (std::size_t cut = 1; cut + 1 < frame.size() && all_equal; ++cut) {
            const std::size_t cuts[] = {cut};
            const tr::view::rope_t r = rope_split(frame, cuts);
            all_equal = forward_bytes(rope_cursor_t{r}, "bus7") == span_out;
        }
        check(all_equal, "rebuild: every rope split gathers byte-identical egress");
    }

    // 3f. #1109: an origin's TF=0 trailer stamp SURVIVES the forward hop — the TS/TF bits
    //     stay on the rebuilt head and the 8 stamp bytes are re-emitted verbatim as the
    //     outgoing frame's last bytes. (Before this fix the fresh head hardcoded
    //     `opt{.pl = true}` and gather stopped at body_end: the stamp was silently dropped
    //     at the first forwarder.)
    {
        constexpr std::uint64_t kNs = 0x1122334455667788ull;
        const bytes_t frame = with_ts(
            b_fwd(fwd_op_t::WRITE, b_path({"child", "x"}), b_path({"c"}), {}, payload), kNs);
        const auto out = forward_bytes(span_cursor_t{frame}, "in");
        const bytes_t want =
            with_ts(b_fwd(fwd_op_t::WRITE, b_path({"x"}), b_path({"in", "c"}), {}, payload), kNs);
        check(out == want, "rebuild: a TF=0 origin stamp survives the hop byte-exact");

        // The pre-carried path (the router's shape: peek fills the offsets, the caller sets
        // strip_at, the rebuild reuses them) must preserve the stamp identically — the peek
        // now carries the outer opt bits forward for exactly this.
        tr::net::fwd_pre_t pre;
        check(opens_path(span_cursor_t{frame}, pre), "stamped frame: dst peek accepts");
        pre.strip_at = pre.seg0_off + pre.seg0_len;  // consume the one leading segment
        const auto pre_r = tr::net::rebuild_fwd_forward(span_cursor_t{frame}, pre,
                                                        std::span<const std::byte>{}, "in");
        check(pre_r.has_value() && pre_r->ok(), "stamped frame: the pre-carried rebuild succeeds");
        if (pre_r) {
            bytes_t pre_out;
            pre_r->gather(span_cursor_t{frame}, [&](std::span<const std::byte> s) {
                pre_out.insert(pre_out.end(), s.begin(), s.end());
            });
            check(pre_out == want, "rebuild(pre): the peek-carried opt preserves the stamp too");
        }

        // Every rope split gathers the same stamped egress (source-agnostic, as ever).
        bool all_equal = true;
        for (std::size_t cut = 1; cut + 1 < frame.size() && all_equal; ++cut) {
            const std::size_t cuts[] = {cut};
            const tr::view::rope_t r = rope_split(frame, cuts);
            all_equal = forward_bytes(rope_cursor_t{r}, "in") == out;
        }
        check(all_equal, "rebuild: every rope split gathers the same stamped egress");
    }

    // 3g. #1109: an inbound CRC does NOT cross the hop (the rebuilt body invalidates it),
    //     while the stamp riding beside it still does.
    {
        constexpr std::int64_t kNs = 777'000'111LL;
        const bytes_t plain =
            b_fwd(fwd_op_t::WRITE, b_path({"child", "x"}), b_path({"c"}), {}, payload);
        auto dec = tr::wire::decode(plain);
        check(dec.has_value(), "CRC+TS source frame decodes");
        tr::wire::stamp_ts(*dec, kNs);
        dec->opt.cr = true;  // CRC-32C over body ++ ts, computed by encode
        const bytes_t frame = tr::wire::encode(*dec);
        check(!frame.empty(), "CRC+TS source frame re-encodes");
        const auto out = forward_bytes(span_cursor_t{frame}, "in");
        const bytes_t want =
            with_ts(b_fwd(fwd_op_t::WRITE, b_path({"x"}), b_path({"in", "c"}), {}, payload),
                    static_cast<std::uint64_t>(kNs));
        check(out == want, "rebuild: TS preserved, stale CRC dropped (CR never crosses)");
    }

    // 4. Malformed rejects — each structural precondition fails to nullopt.
    {
        const bytes_t good = b_fwd(fwd_op_t::WRITE, b_path({"a", "b"}), b_path({}), {}, payload);
        const bytes_t truncated(good.begin(), good.begin() + 3);
        check(!forward_bytes(span_cursor_t{truncated}, "in").has_value(),
              "reject: a truncated frame");
        check(!forward_bytes(span_cursor_t{b_path({"a"})}, "in").has_value(),
              "reject: a non-FWD frame");
        bytes_t no_dst_body = b_op(fwd_op_t::WRITE);  // FWD{ op, VALUE } — dst is not a PATH
        append(no_dst_body, payload);
        bytes_t no_dst;
        tr::wire::emit_tlv(no_dst, type_t::FWD, opt_t{.pl = true}, no_dst_body);
        check(!forward_bytes(span_cursor_t{no_dst}, "in").has_value(),
              "reject: child[1] is not a dst PATH");
        bytes_t no_src_body = b_op(fwd_op_t::WRITE);  // FWD{ op, dst } — src PATH missing
        append(no_src_body, b_path({"a"}));
        bytes_t no_src;
        tr::wire::emit_tlv(no_src, type_t::FWD, opt_t{.pl = true}, no_src_body);
        check(!forward_bytes(span_cursor_t{no_src}, "in").has_value(),
              "reject: a missing src PATH");
        // dst record[0] is the RFC-0018 §5.4 ESCAPE, not a literal segment — the packed
        // successor of "the first child is a VALUE, not a NAME". Nothing mints an escape,
        // and an address that LEADS with one names no transport child here, so the gate
        // must refuse it exactly as it refused a non-NAME leading child.
        bytes_t esc_body;
        const std::array<std::byte, 4> four{std::byte{1}, std::byte{0}, std::byte{2}, std::byte{0}};
        tr::testing::append_path_escape(esc_body, tr::wire::kPackedEscapeKindPair, four);
        (void)tr::wire::emit_path_segment(esc_body, "sensor");
        const bytes_t bad_dst = tr::testing::b_path_body(esc_body);
        const bytes_t frame = b_fwd(fwd_op_t::WRITE, bad_dst, b_path({}), {}, payload);
        // The refusal lives at the ROUTING GATE, which is the only tier that asks "is this an
        // address I can descend". `rebuild_fwd_forward` is frame-path context and steps over
        // an escape by design (§5.4), so a frame that reaches it has already been routed —
        // asserting a refusal THERE would put the key-context rule on the relay path.
        check(!first_dst_seg(span_cursor_t{frame}).has_value(),
              "reject: a dst whose FIRST record is the len==0 escape names no child");
        {
            tr::net::fwd_pre_t esc_pre;
            check(tr::net::peek_fwd_dst_any(span_cursor_t{frame}, esc_pre) ==
                      tr::net::fwd_dst_kind_t::PATH_ESCAPE,
                  "reject: the dst gate answers PATH_ESCAPE, never the descent's PATH");
            check(esc_pre.seg0_off == 0 && esc_pre.seg0_len == 0,
                  "...with no segment window a descent could read as a name");
        }
        // But an escape BEHIND a literal leading segment is STEPPED OVER, not refused —
        // that is the forward-plane half of §5.4, and the reason the skip path exists at
        // all before anything mints.
        bytes_t skip_body;
        (void)tr::wire::emit_path_segment(skip_body, "in");
        tr::testing::append_path_escape(skip_body, tr::wire::kPackedEscapeKindPair, four);
        (void)tr::wire::emit_path_segment(skip_body, "sensor");
        const bytes_t skip_dst = tr::testing::b_path_body(skip_body);
        const bytes_t skip_frame = b_fwd(fwd_op_t::WRITE, skip_dst, b_path({}), {}, payload);
        check(first_dst_seg(span_cursor_t{skip_frame}).has_value(),
              "an escape BEHIND the leading segment leaves the frame routable");
        {
            // The cursor is NAMED, not a temporary: `dst_seg_walk_t` borrows it and reads
            // through it on every `at()`, unlike the peek above, which consumes its cursor
            // within the call. (Its deleted rvalue constructors now refuse a temporary
            // outright — this line is what taught them to.)
            const span_cursor_t skip_cur{skip_frame};
            tr::net::fwd_pre_t pre;
            check(opens_path(skip_cur, pre), "...and the dst window still opens");
            tr::net::dst_seg_walk_t<span_cursor_t> walk(skip_cur, pre);
            const auto s0 = walk.at(0);
            const auto s1 = walk.at(1);
            check(s0 && s0->second == 2, "segment 0 is the two-byte literal `in`");
            check(s1 && s1->second == 6,
                  "segment 1 is `sensor` — the escape occupied no segment index");
            check(!walk.at(2).has_value(), "and there is no third segment");
        }
        // An empty dst PATH is not forwardable either.
        const bytes_t empty_dst = b_fwd(fwd_op_t::WRITE, b_path({}), b_path({}), {}, payload);
        check(!first_dst_seg(span_cursor_t{empty_dst}).has_value(),
              "reject: an empty dst PATH yields no segment window");
    }

    // 5. read_fwd_header — absolute offsets; out-of-range position rejected.
    {
        const bytes_t frame = b_fwd(fwd_op_t::READ, b_path({"a"}), b_path({}));
        const auto h = tr::net::read_fwd_header(span_cursor_t{frame}, 0);
        check(
            h && h->type == type_t::FWD && h->total == frame.size() && h->body_off == h->header_len,
            "read_fwd_header: absolute body_off + total over the whole frame");
        const auto op = tr::net::read_fwd_header(span_cursor_t{frame}, h->body_off);
        check(op && op->type == type_t::VALUE && op->body_off == h->body_off + op->header_len,
              "read_fwd_header: a child header reads at its absolute offset");
        check(!tr::net::read_fwd_header(span_cursor_t{frame}, frame.size() + 1).has_value(),
              "read_fwd_header: a past-the-end position yields nullopt");
    }

    // 6. stack_writer_t — clamp-to-empty overflow, never an overrun; ll auto-widening.
    {
        tr::net::stack_writer_t<8> w;
        w.header(type_t::FWD, 4);  // 4 bytes — fits
        check(w.ok() && w.span().size() == 4, "stack_writer_t: a fitting header is written");
        // A runtime-opaque length (volatile) keeps GCC from forking the guarded
        // overflow branch into a -Warray-bounds false positive.
        volatile std::size_t over_len = 19;
        const std::string overflow_name(over_len, 'x');
        w.path_seg(overflow_name);  // 4 + 1 + 19 > 8 — clamps
        check(!w.ok() && w.span().empty(), "stack_writer_t: overflow clamps to an empty span");

        tr::net::stack_writer_t<8> wide;
        wide.header(type_t::FWD, 0x10000);  // body > 0xFFFF => the 6-byte LL header
        check(wide.ok() && wide.span().size() == 6 &&
                  std::to_integer<std::uint8_t>(wide.span()[2]) == 0x00 &&
                  std::to_integer<std::uint8_t>(wide.span()[4]) == 0x01,
              "stack_writer_t: an oversize body auto-widens to the u32 LL header");
    }

    return tr::testing::summary("fwd_frame_view");
}
