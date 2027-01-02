/**
 * @file
 * @brief Per-endpoint :acl — storage (#81-A) + core-subset enforcement (#81, ADR-0018/ 0020/0026).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The graph parses an ACL TLV into ALLOW-only ACEs at write time and stores THAT
 * LIST ALONE (a DENY ACE or unsupported flag bits are rejected with TYPE_MISMATCH
 * so subset evaluation never silently weakens the written semantics; a read
 * re-encodes the list, so it cannot describe a different policy — #907).
 * Enforcement is opt-in twice over: no subject resolver =>
 * everything allowed (today's behavior); an empty effective ACL => open. With a
 * resolver installed the gates are READ (reads, `:` field reads, subscribe) and WRITE
 * (writes, `:` field writes, creation); `:acl` writes are the owner's alone and
 * every `:subscribers` write needs READ on the producer and WRITE on a local target, or READ
 * on the connection vertex a remote one delivers through, for every party (RFC-0036
 * Amendment 1, RFC-0014 Amendment 6); denial = PERMISSION_DENIED, and fan-in
 * re-dispatch is gated by the TARGET's WRITE right under the edge's stored
 * caller context. The remote path (op_resolver_t with an inbound_link) replies
 * ERROR{VALUE 0x0050 tr::access::denied}.
 *
 * The resolver's ERROR arm is a DENY at every one of those gates (#905): the
 * trusted channel is the EMPTY caller context and nothing else, settled before
 * the resolver is invoked at all.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <initializer_list>
#include <iterator>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_await.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "test_vectors.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::acl_right_t;
using tr::graph::delivery_mode_t;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::op_resolver_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::wire::opt_t;
using tr::wire::tlv_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::make_value;

std::vector<std::byte> as_bytes(std::string_view s) {
    std::vector<std::byte> out(s.size());
    std::memcpy(out.data(), s.data(), s.size());
    return out;
}

/** @brief A VALUE TLV carrying @p payload verbatim. */
std::vector<std::byte> value_tlv(std::span<const std::byte> payload) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, payload);
    return out;
}

// --- ACL builders (docs/reference/05 §0x0A ACE byte layout) ------------------
struct ace_spec_t {
    std::uint8_t type = 0; /**< ALLOW=0, DENY=1 */
    std::uint8_t flags = 0;
    std::string_view subject;
    std::uint32_t mask = 0;
    std::uint64_t expires_ns = 0; /**< 0 => omit the field */
};

tlv_t u_value(std::uint64_t v, std::size_t width, std::vector<std::vector<std::byte>>& keep) {
    std::vector<std::byte> payload(width);
    tr::detail::store_le(payload, v, width);
    keep.push_back(std::move(payload));
    return tlv_t{.type = type_t::VALUE, .payload = keep.back()};
}

tlv_t name_tlv(std::string_view s, std::vector<std::vector<std::byte>>& keep) {
    keep.push_back(as_bytes(s));
    return tlv_t{.type = type_t::NAME, .payload = keep.back()};
}

/**
 * @brief Encode ACL{ ACL{...ACE...}* } via the typed ADR-0050 surface (encode_acl) — replaces the
 *        hand-rolled byte builder; deliberately-invalid ACLs (a DENY ACE under the ALLOW-only
 *        profile) still encode, since parse_acl is the gate.
 */
std::vector<std::byte> make_acl(std::initializer_list<ace_spec_t> aces) {
    std::vector<tr::graph::ace_t> typed;
    typed.reserve(aces.size());
    for (const ace_spec_t& a : aces) {
        typed.push_back(tr::graph::ace_t{.type = static_cast<tr::graph::ace_type_t>(a.type),
                                         .flags = a.flags,
                                         .subject = tr::graph::subject_of(a.subject),
                                         .access_mask = a.mask,
                                         .expires_ns = a.expires_ns});
    }
    return tr::graph::encode_acl(typed);
}

constexpr std::uint32_t bit(acl_right_t r) { return static_cast<std::uint32_t>(r); }

/** @brief Bytes of a TLV's outer envelope `<type><opt><u16 length>` — what @ref primitive_acl
 *         strips off an `encode_acl` result to recover the ACE collection alone. */
constexpr std::size_t kTlvEnvelope = 4;

/**
 * @brief @p canonical's ACE collection re-headed as a PRIMITIVE ACL — `opt.pl` cleared (#907).
 *
 * The decoder populates children only under `opt.pl`, so every one of those ACE bytes lands in
 * the node's opaque `payload` and the tree has ZERO children — which `parse_acl` reads as an
 * empty ACE list. One bit apart from a real ACL, and the whole difference between "this vertex
 * is closed to everyone but peer-a" and "this vertex is wide open".
 */
std::vector<std::byte> primitive_acl(std::span<const std::byte> canonical) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::ACL, opt_t{}, canonical.subspan(kTlvEnvelope));
    return out;
}

/** @brief A container ACL whose single child is a VALUE, not an ACE — the outer is structured,
 *         but what it collects is not an ACE collection. */
std::vector<std::byte> acl_with_non_ace_child() {
    const std::byte junk[1] = {std::byte{0x01}};
    std::vector<std::byte> body;
    tr::wire::emit_tlv(body, type_t::VALUE, opt_t{}, junk);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::ACL, opt_t{.pl = true}, body);
    return out;
}

/**
 * @brief One ALLOW ACE with `access_mask` spelled in TWO bytes and no `flags` child at all.
 *
 * Both are legal: `parse_acl` accepts a payload narrower than the parsed width (little-endian
 * zero-extension is exact — the canonical width is u32 per RFC-0026, but the pre-amendment
 * two-byte spelling stays readable) and `flags` is optional. Neither is what `encode_acl` emits,
 * which makes this the witness that an `:acl` read RE-ENCODES the parsed ACEs rather than
 * echoing the written bytes (#907).
 */
std::vector<std::byte> acl_narrow_mask(std::string_view subject, std::uint32_t mask) {
    std::vector<std::vector<std::byte>> keep;
    tlv_t ace{.type = type_t::ACL, .opt = opt_t{.pl = true}};
    ace.children.push_back(name_tlv("type", keep));
    ace.children.push_back(u_value(0, 1, keep));
    ace.children.push_back(name_tlv("subject", keep));
    keep.push_back(as_bytes(subject));
    ace.children.push_back(tlv_t{.type = type_t::VALUE, .payload = keep.back()});
    ace.children.push_back(name_tlv("access_mask", keep));
    ace.children.push_back(u_value(mask, 2, keep));
    tlv_t acl{.type = type_t::ACL, .opt = opt_t{.pl = true}};
    acl.children.push_back(std::move(ace));
    return tr::wire::encode(acl);
}

/** @brief The bytes an `:acl` read served under the trusted local context, or `nullopt` if the
 *         read failed (which for `:acl` means NOT_FOUND — no ACL was ever written). */
std::optional<std::vector<std::byte>> acl_readback(graph_t& g, const path_t& p) {
    const auto r = g.read(p);
    if (!r) return std::nullopt;
    const std::span<const std::byte> b = (*r)->only().bytes();
    return std::vector<std::byte>(b.begin(), b.end());
}

/**
 * @brief The test resolver (ADR-0018): the caller context IS the subject token.
 *
 * The empty (local) context never reaches a resolver — `graph_t::acl_allows` settles it
 * as trusted before invoking one (#905) — so the error arm here means DENY, nothing else.
 */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller,
                                                       tr::mem::bytes_t& out, std::uint64_t&) {
    return tr::testing::subject_into(out, caller);
}

/** @brief @ref caller_is_subject that also supplies the application's `now` from `ctx` (RFC-0037).
 */
std::expected<void, tr::wire::err_t> caller_is_subject_at(void* ctx, std::string_view caller,
                                                          tr::mem::bytes_t& out,
                                                          std::uint64_t& now_ns) {
    now_ns = *static_cast<const std::uint64_t*>(ctx);
    return tr::testing::subject_into(out, caller);
}

/** @brief The one caller @ref resolver_cannot_name_ghost refuses to name (#905). */
constexpr std::string_view kUnnameable = "ghost";

/**
 * @brief A resolver whose ERROR arm is reachable: it cannot name @ref kUnnameable.
 *
 * The shape an integrator writes for "this caller presented an identity I do not recognise
 * — a stale link name, a revoked peer, a lookup that failed." Under the predecessor
 * `std::optional` signature the only spelling for that was `nullopt`, which the graph read
 * as FULLY TRUSTED and waved through every gate, `:acl` writes and creation included (#905).
 */
std::expected<void, tr::wire::err_t> resolver_cannot_name_ghost(void*, std::string_view caller,
                                                                tr::mem::bytes_t& out,
                                                                std::uint64_t&) {
    if (caller == kUnnameable) return std::unexpected(tr::wire::err_t::ACCESS_DENIED);
    return tr::testing::subject_into(out, caller);
}

/** @brief Write `text` bytes as a VALUE TLV to `v` under `caller`. */
tr::graph::result_t<void> write_u8(graph_t& g, vertex_handle_t v, std::uint8_t x,
                                   std::string_view caller = {}) {
    std::vector<std::byte> out;
    const std::byte payload[1] = {std::byte{x}};
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, payload);
    return g.write(v, make_value(out), caller);
}

// --- FWD builders (the op_resolve_test idiom) --------------------------------
std::vector<std::byte> b_path(std::initializer_list<std::string_view> segs) {
    std::vector<std::byte> body;
    for (std::string_view s : segs) (void)tr::wire::emit_path_segment(body, s);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/** @brief A `:children[]` SPEC creating a STORED_VALUE child named @p name (ADR-0017). */
std::vector<std::byte> child_spec(std::string_view name) {
    std::vector<std::byte> body;
    tr::wire::emit_name(body, "type");
    tr::wire::emit_name(body, "stored_value");
    tr::wire::emit_name(body, "name");
    tr::wire::emit_name(body, name);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SPEC, opt_t{.pl = true}, body);
    return out;
}

using tr::testing::b_fwd;

tr::graph::result_t<tr::view::rope_t> resolve_bytes(op_resolver_t& resolver,
                                                    std::span<const std::byte> fwd,
                                                    std::string_view inbound_link = {}) {
    const auto arena = tr::wire::decode_into(fwd, tr::mem::heap_source());
    if (!arena) return std::unexpected(status_t::INVALID_PATH);
    return resolver.resolve(*arena, inbound_link);
}

/** @brief How a reply write answered (RFC-0030 §8.3): a result, or a top-level `ERROR`. */
enum class outcome_t : std::uint8_t { NONE, RESULT, ERROR };

/**
 * @brief The reply's outcome and — for an `ERROR` — the registered u16 code of its top-level
 *        `ERROR{VALUE u16 LE}` payload (RFC-0030 §8.6). A frame that is not a reply write is
 *        `NONE`.
 */
struct reply_info_t {
    outcome_t kind = outcome_t::NONE;
    std::uint16_t code = 0;
};
reply_info_t reply_info(const tr::view::rope_t& reply) {
    const tr::view::view_t flat = reply.flatten();
    const tr::testing::reply_t r = tr::testing::read_reply(flat.bytes());
    reply_info_t out;
    if (!r.ok) return out;
    out.kind = r.error ? outcome_t::ERROR : outcome_t::RESULT;
    out.code = r.error.value_or(0);
    return out;
}

bool denied(const tr::graph::result_t<void>& r) {
    return !r.has_value() && r.error() == status_t::PERMISSION_DENIED;
}
template <class T>
bool denied(const tr::graph::result_t<T>& r) {
    return !r.has_value() && r.error() == status_t::PERMISSION_DENIED;
}

/** @brief True iff @p r failed with exactly @p s — the discriminating form: a gate-order
 *         assertion must distinguish SCHEMA_NOT_FOUND from PERMISSION_DENIED, which a bare
 *         "it failed" check cannot. */
bool fails_with(const tr::graph::result_t<void>& r, status_t s) {
    return !r.has_value() && r.error() == s;
}
template <class T>
bool fails_with(const tr::graph::result_t<T>& r, status_t s) {
    return !r.has_value() && r.error() == s;
}

// ---------------------------------------------------------------------------
void test_storage_roundtrip() {
    std::printf(":acl storage + round-trip (#81-A):\n");
    graph_t g;
    const auto path = path_t::parse("/x");
    (void)g.register_vertex(*path, role_t::STORED_VALUE);

    {
        const auto r = g.read(path_t("/x:acl"));
        check(!r.has_value() && r.error() == status_t::NOT_FOUND, "unset :acl reads NOT_FOUND");
    }

    const std::vector<std::byte> acl =
        make_acl({{.subject = "peer-a", .mask = bit(acl_right_t::READ)}});
    {
        const auto w = g.write(path_t("/x:acl"), make_value(acl));
        check(w.has_value(), "writing a valid ALLOW-only ACL TLV to :acl succeeds");
        const auto r = g.read(path_t("/x:acl"));
        const bool eq = r.has_value() && (*r)->only().bytes().size() == acl.size() &&
                        std::equal(acl.begin(), acl.end(), (*r)->only().bytes().begin());
        check(eq, "read :acl returns the written bytes (they are already canonical)");
    }

    {  // a non-ACL TLV is rejected; storage unchanged
        tlv_t value{.type = type_t::VALUE, .payload = std::span<const std::byte>(acl).first(0)};
        const std::vector<std::byte> not_acl = tr::wire::encode(value);
        const auto w = g.write(path_t("/x:acl"), make_value(not_acl));
        check(!w.has_value() && w.error() == status_t::TYPE_MISMATCH,
              "writing a non-ACL TLV to :acl returns TYPE_MISMATCH");
        const auto r = g.read(path_t("/x:acl"));
        const bool unchanged = r.has_value() && (*r)->only().bytes().size() == acl.size() &&
                               std::equal(acl.begin(), acl.end(), (*r)->only().bytes().begin());
        check(unchanged, "rejected write leaves the stored ACL unchanged");
    }
}

// ---------------------------------------------------------------------------
/**
 * @brief The OUTER `:acl` container's shape, and a read-back that cannot misdescribe it (#907).
 *
 * The severe direction of a lenient ACL parse is not a rejected write — it is an ACCEPTED one
 * that enforces nothing. A PRIMITIVE ACL carries its whole ACE collection as opaque payload, so
 * it decoded with zero children and stored as an EMPTY ACE list: enforcement CLEARED, the most
 * permissive outcome the field has, on a write that reads like it installs a policy. And
 * because the raw bytes were kept beside the parsed list and served back verbatim, an auditor
 * reading `:acl` saw a non-empty ACL — ACEs present, which under the any-present-ACE-closes
 * rule means CLOSED — on a vertex that was wide open. Stored and evaluated disagreed.
 *
 * Both halves are closed here, and the second is the one that generalises: read-back is a
 * RE-ENCODE of the stored ACEs, so there is no second copy left to disagree with the list
 * `acl_allows` walks — not for this shape, and not for the next one.
 */
void test_outer_acl_shape() {
    std::printf("outer :acl container shape + canonical read-back (#907):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
    const auto acl_field = path_t::parse("/x:acl");
    // A stored value, so a READ that is ALLOWED answers OK rather than NOT_FOUND — the gate
    // rows below distinguish permitted from denied, which an empty vertex cannot show.
    check(write_u8(g, v, 7).has_value(), "the target holds a value (local write, no ACL yet)");

    // A CLOSING policy: peer-a reads the vertex; peer-b gets nothing. The owner writes every
    // shape below: a remote `:acl` write is refused before its shape is looked at (RFC-0036).
    const std::vector<std::byte> closed = make_acl({{
        .subject = "peer-a",
        .mask = bit(acl_right_t::READ),
    }});
    check(g.write(*acl_field, make_value(closed)).has_value(), "installed a closing :acl");
    check(g.read(v, "peer-a").has_value(), "peer-a may read under it");
    check(denied(g.read(v, "peer-b")), "peer-b may not — the vertex is CLOSED");

    {  // The body's repro: the same ACE collection under a primitive outer header.
        const auto w = g.write(*acl_field, make_value(primitive_acl(closed)));
        check(fails_with(w, status_t::TYPE_MISMATCH),
              "a PRIMITIVE outer ACL is rejected with TYPE_MISMATCH");
        check(denied(g.read(v, "peer-b")),
              "…enforcement is UNCHANGED — the rejected write did not open the vertex");
        check(acl_readback(g, *acl_field) == closed,
              "…and :acl still reads back exactly the policy that is enforced");
    }
    {  // An empty primitive decodes to the same zero children — same clearing, no payload.
        std::vector<std::byte> bare;
        tr::wire::emit_tlv(bare, type_t::ACL, opt_t{}, std::span<const std::byte>{});
        check(fails_with(g.write(*acl_field, make_value(bare)), status_t::TYPE_MISMATCH),
              "an EMPTY primitive ACL is rejected too — the builder never emits a primitive one");
        check(denied(g.read(v, "peer-b")), "…enforcement unchanged");
    }
    {  // A STRUCTURED outer whose child is not an ACE. #906's per-entry rule already refuses
       // this, and the row is here because the outer-shape guard must not be mistaken for the
       // whole of the collection's validity — it stays green with that rule in place.
        check(fails_with(g.write(*acl_field, make_value(acl_with_non_ace_child())),
                         status_t::TYPE_MISMATCH),
              "a container ACL whose child is not an ACE is rejected");
        check(acl_readback(g, *acl_field) == closed, "…storage untouched by all three");
    }
    {  // Read-back is a re-encode, not an echo: a legal-but-non-canonical write comes back
       // CANONICAL, which is only possible if the read projects the parsed ACE list.
        const std::uint32_t mask = bit(acl_right_t::READ) | bit(acl_right_t::WRITE);
        const std::vector<std::byte> narrow = acl_narrow_mask("peer-a", mask);
        const std::vector<std::byte> canonical = make_acl({{.subject = "peer-a", .mask = mask}});
        check(narrow != canonical, "the narrow spelling differs from encode_acl's, byte-wise");
        check(g.write(*acl_field, make_value(narrow)).has_value(),
              "a narrower-but-legal ACE spelling is accepted");
        const auto back = acl_readback(g, *acl_field);
        check(back == canonical, ":acl reads back CANONICAL — the parsed ACEs re-encoded");
        bool reparses = false;
        if (back) {
            if (const auto dec = tr::wire::tlv_node_t::over(*back); dec) {
                tr::mem::block_array_t<tr::graph::ace_t> aces(tr::mem::heap_source());
                reparses = tr::graph::parse_acl(*dec, aces).has_value() && aces.size() == 1 &&
                           aces[0].access_mask == mask;
            }
        }
        check(reparses, "…and re-parsing it yields exactly the ACE list evaluation walks");
        check(g.read(v, "peer-a").has_value() && denied(g.read(v, "peer-b")),
              "…which is the policy actually enforced");
    }
    {  // The sanctioned clear: a container with zero children. Enforcement goes off, and the
       // field keeps reading back as an ACL that grants nothing — NOT the same fact as a
       // vertex that never had one, which is why the presence bit outlives the ACE list.
        const std::vector<std::byte> empty = tr::graph::encode_acl({});
        check(g.write(*acl_field, make_value(empty)).has_value(),
              "an EMPTY CONTAINER :acl is accepted — clearing stays expressible");
        check(g.read(v, "peer-b").has_value(), "…enforcement is off (no ACE ⇒ open)");
        check(acl_readback(g, *acl_field) == empty,
              "…and :acl reads back as the empty container, not NOT_FOUND");
    }
    (void)g.register_vertex(path_t("/never"), role_t::STORED_VALUE);
    check(fails_with(g.read(path_t("/never:acl")), status_t::NOT_FOUND),
          "a vertex that never had an :acl still reads NOT_FOUND — the two stay distinct");
}

void test_subset_rejections() {
    std::printf("core-subset :acl write rejections (ADR-0020 subset, never weakened):\n");
    graph_t g;
    const auto path = path_t::parse("/x");
    (void)g.register_vertex(*path, role_t::STORED_VALUE);
    const auto acl_field = path_t::parse("/x:acl");

    {  // DENY handling depends on the compiled policy (ADR-0020 subset vs full)
        const auto w = g.write(*acl_field, make_value(make_acl({
                                               {.type = 1,  // DENY
                                                .subject = "peer-a",
                                                .mask = bit(acl_right_t::READ)},
                                           })));
        if constexpr (tr::graph::acl_policy_t::kAcceptsDeny) {
            // full host policy (full_acl_policy_t): DENY is a first-class ACE, stored + evaluated
            check(w.has_value(), "the full policy stores an ACL carrying a DENY ACE");
        } else {
            // ALLOW-only subset: DENY is beyond the profile — rejected at write, not
            // parse-but-ignored
            check(!w.has_value() && w.error() == status_t::TYPE_MISMATCH,
                  "an ACL carrying a DENY ACE is rejected with TYPE_MISMATCH");
        }
    }
    {  // flags beyond the single INHERIT bit (e.g. INHERIT_ONLY=0x2) — rejected
        const auto w = g.write(
            *acl_field, make_value(make_acl({
                            {.flags = 0x2, .subject = "peer-a", .mask = bit(acl_right_t::READ)},
                        })));
        check(!w.has_value() && w.error() == status_t::TYPE_MISMATCH,
              "an ACE with flag bits beyond INHERIT is rejected with TYPE_MISMATCH");
    }
    {  // a structurally incomplete ACE (no access_mask) — rejected
        std::vector<std::vector<std::byte>> keep;
        tlv_t ace{.type = type_t::ACL, .opt = opt_t{.pl = true}};
        ace.children.push_back(name_tlv("type", keep));
        ace.children.push_back(u_value(0, 1, keep));
        ace.children.push_back(name_tlv("subject", keep));
        keep.push_back(as_bytes("peer-a"));
        ace.children.push_back(tlv_t{.type = type_t::VALUE, .payload = keep.back()});
        tlv_t acl{.type = type_t::ACL, .opt = opt_t{.pl = true}};
        acl.children.push_back(std::move(ace));
        const auto w = g.write(*acl_field, make_value(tr::wire::encode(acl)));
        check(!w.has_value() && w.error() == status_t::TYPE_MISMATCH,
              "an ACE missing access_mask is rejected with TYPE_MISMATCH");
    }
    {  // rejected writes never installed anything (the DENY write only stores under the full
       // policy)
        const auto r = g.read(*acl_field);
        if constexpr (tr::graph::acl_policy_t::kAcceptsDeny) {
            check(r.has_value(), "the full policy stored the DENY-carrying ACL on :acl");
        } else {
            check(!r.has_value() && r.error() == status_t::NOT_FOUND,
                  "no rejected ACL was stored (:acl still NOT_FOUND)");
        }
    }

    if constexpr (tr::graph::acl_policy_t::kAcceptsDeny) {
        // the full policy actually EVALUATES DENY: an ordered [DENY, ALLOW] on the same bit
        // denies (first-match-per-bit), proving a DENY overrides a later ALLOW — not just parse
        // acceptance but real ADR-0020 evaluation coverage for the full_acl_policy_t config.
        graph_t gf;
        const vertex_handle_t v = gf.register_vertex(path_t("/d"), role_t::STORED_VALUE);
        gf.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
        const auto w = gf.write(
            path_t("/d:acl"),
            make_value(make_acl({
                {.type = 1, .subject = "peer-a", .mask = bit(acl_right_t::READ)},  // DENY first
                {.type = 0, .subject = "peer-a", .mask = bit(acl_right_t::READ)},  // then ALLOW
            })));
        check(w.has_value(), "the full policy stores an ordered DENY-before-ALLOW ACL");
        check(denied(gf.read(v, "peer-a")),
              "a first-match DENY overrides a later ALLOW on the same bit (READ denied)");
    }
}

void test_open_by_default() {
    std::printf("open by default — no resolver / trusted caller / empty ACL:\n");

    {  // no resolver installed => a restrictive ACL is stored but not enforced
        graph_t g;
        vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
        (void)g.write(
            path_t("/x:acl"),
            make_value(make_acl({{.subject = "only-peer-z", .mask = bit(acl_right_t::READ)}})));
        check(write_u8(g, v, 1, "peer-a").has_value(),
              "no resolver => WRITE allowed despite a non-granting ACL");
        check(g.read(v, "peer-a").has_value(), "no resolver => READ allowed");
    }
    {  // resolver installed, vertex has no ACL => open
        graph_t g;
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
        vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
        check(write_u8(g, v, 1, "peer-a").has_value(), "resolver + no ACL => WRITE allowed");
        check(g.read(v, "peer-a").has_value(), "resolver + no ACL => READ allowed");
    }
    {  // resolver installed, trusted (local, empty-context) caller => allowed
        graph_t g;
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
        vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
        (void)g.write(
            path_t("/x:acl"),
            make_value(make_acl({{.subject = "only-peer-z", .mask = bit(acl_right_t::READ)}})));
        check(write_u8(g, v, 1).has_value(),
              "the empty-context (local) caller bypasses a non-granting ACL");
    }
}

/**
 * @brief An await by a caller is judged exactly as that caller's own `:subscribers[]` append is
 *        (#3713): READ on the vertex with its inheritance, and the same subtree scope.
 */
void test_await_is_gated_as_a_subscription() {
    std::printf("an await by a caller is judged as its subscription is (#3713):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    (void)g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    const vertex_handle_t c = g.register_vertex(path_t("/p/c"), role_t::STORED_VALUE);
    const vertex_handle_t sink = g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    check(g.write(path_t("/p:acl"),
                  make_value(make_acl({{.subject = "peer-r", .mask = bit(acl_right_t::READ)}})))
              .has_value(),
          "peer-r may READ /p");
    check(
        g.write(path_t("/p/c:acl"),
                make_value(make_acl({{.subject = "someone-else", .mask = bit(acl_right_t::READ)}})))
            .has_value(),
        "... and not /p/c");
    check(g.write(path_t("/sink:acl"),
                  make_value(make_acl({{.subject = "peer-r", .mask = bit(acl_right_t::WRITE)}})))
              .has_value(),
          "peer-r may WRITE its own /sink");

    // The caller's subscription on /p, into /sink, and its await on /p.
    std::vector<std::byte> sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({"sink"}));
    const auto append = path_t::parse("/p:subscribers[]");
    check(g.write(*g.find(path_t("/p").key()), append->field(), make_value(sub), "peer-r")
              .has_value(),
          "peer-r's subscription on /p is admitted");
    struct ended_t {
        int calls = 0;
    } ended;
    const auto on_end = [](void* ctx, const tr::graph::pending_outcome_t&) {
        ++static_cast<ended_t*>(ctx)->calls;
    };
    const auto p = g.make_path("/p");
    tr::graph::await_t a{on_end, &ended};
    check(g.await(*p, a, "peer-r").has_value(), "peer-r's await on /p is admitted too");
    tr::graph::await_t denied_await{on_end, &ended};
    const auto cp = g.make_path("/p/c");
    // reference/05 §`0x0A` Inheritance: the effective ACL is a vertex's own ACEs plus its
    // ancestors' INHERIT ones. /p's grant carries no INHERIT, so peer-r has no READ on /p/c,
    // and a `:subscribers[]` append there is refused for READ on the producer.
    const auto refused = g.await(*cp, denied_await, "peer-r");
    check(!refused && refused.error() == status_t::PERMISSION_DENIED,
          "an await on /p/c is refused PERMISSION_DENIED (no READ there, §0x0A)");
    const auto child_append = path_t::parse("/p/c:subscribers[]");
    check(denied(g.write(c, child_append->field(), make_value(sub), "peer-r")),
          "... exactly as peer-r's subscription there is");

    // Delivery into a subtree follows the subscription's admission (reference/05 §`0x0A` "Where a
    // subscription is authorized", RFC-0005 bubbling), and the await is that subscription, so both
    // observe a write below /p alike.
    check(write_u8(g, c, 9).has_value(), "the owner writes /p/c");
    check(g.read(sink).has_value(), "the subscription on /p received the write below it");
    check(ended.calls == 1 && !a.armed(), "and the await on /p ended with it, once");
}

/**
 * @brief A caller whose READ is revoked while its await waits gets no write: the expiry pass
 *        ends the await PERMISSION_DENIED, as it clears the caller's subscription (#3713).
 */
void test_await_ends_when_its_read_is_revoked() {
    std::printf("a revoked caller's await ends PERMISSION_DENIED, and no write reaches it:\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const vertex_handle_t v = g.register_vertex(path_t("/q"), role_t::STORED_VALUE);
    check(g.write(path_t("/q:acl"),
                  make_value(make_acl({{.subject = "peer-r", .mask = bit(acl_right_t::READ)}})))
              .has_value(),
          "peer-r may READ /q");
    struct ended_t {
        int calls = 0;
        std::optional<status_t> error;
    } ended;
    const auto on_end = [](void* ctx, const tr::graph::pending_outcome_t& out) {
        auto& e = *static_cast<ended_t*>(ctx);
        ++e.calls;
        e.error = out.error;
    };
    const auto p = g.make_path("/q");
    tr::graph::await_t a{on_end, &ended};
    check(g.await(*p, a, "peer-r").has_value(), "peer-r awaits /q");
    check(
        g.write(path_t("/q:acl"),
                make_value(make_acl({{.subject = "someone-else", .mask = bit(acl_right_t::READ)}})))
            .has_value(),
        "the owner withdraws peer-r's READ");
    const auto expired = g.expire_subscriptions();
    check(expired.has_value() && *expired == 1, "the expiry pass clears the await's edge");
    check(ended.calls == 1 && ended.error == status_t::PERMISSION_DENIED && !a.armed(),
          "and the await ended once, PERMISSION_DENIED");
    check(write_u8(g, v, 5).has_value(), "the owner writes /q");
    check(ended.calls == 1, "the write reaches nobody");
}

void test_gated_ops() {
    std::printf("every gated op, allow + deny (resolver installed):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
    (void)write_u8(g, v, 7);  // seed an LKV (trusted local write)

    // peer-a: READ+WRITE; peer-r: READ; peer-w: WRITE. Installed by the trusted local caller.
    const auto install = [&] {
        return g.write(
            path_t("/x:acl"),
            make_value(make_acl({
                {.subject = "peer-a", .mask = bit(acl_right_t::READ) | bit(acl_right_t::WRITE)},
                {.subject = "peer-r", .mask = bit(acl_right_t::READ)},
                {.subject = "peer-w", .mask = bit(acl_right_t::WRITE)},
            })));
    };
    check(install().has_value(), "trusted local caller installs the :acl");

    // READ
    check(g.read(v, "peer-a").has_value(), "READ allowed for a READ-granted subject");
    check(denied(g.read(v, "peer-w")), "READ denied without the READ bit");
    // WRITE
    check(write_u8(g, v, 1, "peer-a").has_value(), "WRITE allowed for a WRITE-granted subject");
    check(denied(write_u8(g, v, 2, "peer-r")), "WRITE denied without the WRITE bit");
    // AWAIT rides the READ right (checked up front)
    {
        const auto r = tr::testing::await_within(g, v, std::chrono::nanoseconds(1), "peer-w");
        check(!r.has_value() && r.error() == status_t::PERMISSION_DENIED,
              "AWAIT denied without the READ bit");
    }
    // The producer-side :subscribers[] append gate is READ (RFC-0036 §3.4)
    {
        std::vector<std::byte> sub;
        tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({"sink"}));
        (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
        const auto field = path_t::parse("/x:subscribers[]");
        check(g.write(v, field->field(), make_value(sub), "peer-r").has_value(),
              ":subscribers[] append allowed for a READ-granted subject");
        check(denied(g.write(v, field->field(), make_value(sub), "peer-w")),
              ":subscribers[] append denied without the READ bit");
    }
    // Creation is a write to the parent: the :children[] gate is WRITE (RFC-0036 §3.2)
    {
        std::vector<std::byte> body;
        tr::wire::emit_name(body, "type");
        tr::wire::emit_name(body, "stored_value");
        tr::wire::emit_name(body, "name");
        tr::wire::emit_name(body, "kid");
        std::vector<std::byte> spec;
        tr::wire::emit_tlv(spec, type_t::SPEC, opt_t{.pl = true}, body);
        const auto field = path_t::parse("/x:children[]");
        check(denied(g.write(v, field->field(), make_value(spec), "peer-r")),
              ":children[] create denied without the WRITE bit");
        check(g.write(v, field->field(), make_value(spec), "peer-w").has_value(),
              ":children[] create allowed for a WRITE-granted subject");
        check(g.find(path_t::parse("/x/kid")->key()).has_value(), "the child was created");
    }
    // An :acl read is READ, like every field (RFC-0036 §3.3)
    {
        const auto acl_field = path_t::parse("/x:acl");
        check(g.read(v, acl_field->field(), "peer-r").has_value(),
              ":acl read allowed for a READ-granted subject");
        check(denied(g.read(v, acl_field->field(), "peer-w")), ":acl read denied without READ");
    }
    // An :acl write is the owner's: no ACE grants it, READ|WRITE included (RFC-0036 §3.3)
    {
        const auto acl_field = path_t::parse("/x:acl");
        const std::vector<std::byte> next =
            make_acl({{.subject = "peer-a", .mask = bit(acl_right_t::READ)}});
        check(denied(g.write(v, acl_field->field(), make_value(next), "peer-a")),
              ":acl write denied to a READ|WRITE-granted remote subject");
        check(g.write(*acl_field, make_value(next)).has_value(), ":acl write allowed to the owner");
    }
    // EVERYONE@ matches any resolved subject
    {
        (void)g.write(
            path_t("/x:acl"),
            make_value(make_acl({{.subject = "EVERYONE@", .mask = bit(acl_right_t::READ)}})));
        check(g.read(v, "some-random-peer").has_value(),
              "EVERYONE@ grants the bit to any resolved subject");
        check(denied(write_u8(g, v, 3, "some-random-peer")),
              "EVERYONE@ grant is still bit-scoped (WRITE stays denied)");
    }
}

/**
 * @brief The flat protocol-knob surface is withdrawn CALLER-INDEPENDENTLY on BOTH halves
 *        (RFC-0022 §3.B / §4): every core-namespace `settings.<name>` answers
 *        SCHEMA_NOT_FOUND to a read AND to a write, for every caller, granted or denied.
 *
 * The normative rule is the docs/reference/05 §`0x0B` validation clause — "unknown NAMEs
 * MUST be ... rejected with `ERROR{tr::schema::not_found}` if in the core namespace" —
 * which carries no caller qualifier. With `settings_t` deleted the core namespace is
 * EMPTY, so every name in it is an unknown name and the clause covers the whole branch:
 * a denied caller may not convert the answer into PERMISSION_DENIED, and a granted one
 * may not convert it into a write.
 *
 * The discriminating case is a caller the ACL DENIES: only a name-first answer gives
 * SCHEMA_NOT_FOUND there. The ABLATION is the `settings.app.` branch beside it — same
 * vertex, same two callers, same door — which still gates a DECLARED field on the WRITE
 * right. Without it this test would pass just as well against a `:settings` write door
 * that had been deleted wholesale, app fields and all.
 *
 * The READ half is checked at the SAME three callers, because the two doors used to
 * disagree: the read gate ran BEFORE name resolution, so one removed name answered
 * PERMISSION_DENIED on read and SCHEMA_NOT_FOUND on write — a caller-DEPENDENT split
 * across the halves of one name, which is precisely what §3.B and docs/reference/05
 * §`0x0B` forbid. Its ablation is the same `settings.app.` branch: a declared `rw` field
 * still answers a denied caller PERMISSION_DENIED on read, so the loop below measures the
 * withdrawn namespace and not a read door that stopped gating.
 */
void test_flat_knob_surface_is_withdrawn() {
    std::printf("flat protocol knobs: withdrawn, caller-independently (RFC-0022 §3.B):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
    // peer-a holds WRITE; peer-none holds nothing. Installed by the trusted local caller.
    check(g.write(path_t("/x:acl"),
                  make_value(make_acl({{.subject = "peer-a", .mask = bit(acl_right_t::WRITE)}})))
              .has_value(),
          "trusted local caller installs the :acl");

    const std::array<std::byte, 8> le{std::byte{0x88}, std::byte{0x13}};  // 5000 LE

    // Every name the protocol ever minted under `settings.`, plus one that never existed —
    // all seven RFC-0022 removed, and `bogus`. The answer must not depend on the caller.
    for (const char* name :
         {"history_keep_last", "store_ref_min_bytes", "durability", "reliability", "priority",
          "deadline_ns", "queue_max_bytes", "bogus"}) {
        const auto knob = path_t::parse(std::string("/x:settings.") + name);
        const bool all_three =
            fails_with(g.write(v, knob->field(), make_value(value_tlv(le)), "peer-none"),
                       status_t::SCHEMA_NOT_FOUND) &&
            fails_with(g.write(v, knob->field(), make_value(value_tlv(le)), "peer-a"),
                       status_t::SCHEMA_NOT_FOUND) &&
            fails_with(g.write(v, knob->field(), make_value(value_tlv(le)), {}),
                       status_t::SCHEMA_NOT_FOUND);
        check(all_three, std::string("`:settings.") + name +
                             "`: SCHEMA_NOT_FOUND for denied, granted AND local callers");
        // The READ half of the SAME name, at the SAME three callers. `peer-none` holds
        // nothing at all — not even READ — so it is the caller a gate-first read answers
        // PERMISSION_DENIED, and the one that discriminates a name-first read from a
        // gated one.
        const bool read_all_three =
            fails_with(g.read(v, knob->field(), "peer-none"), status_t::SCHEMA_NOT_FOUND) &&
            fails_with(g.read(v, knob->field(), "peer-a"), status_t::SCHEMA_NOT_FOUND) &&
            fails_with(g.read(v, knob->field(), {}), status_t::SCHEMA_NOT_FOUND);
        check(read_all_three, std::string("`:settings.") + name +
                                  "` READ: SCHEMA_NOT_FOUND for the same three callers");
    }

    // A trailing step / an indexed selector name nothing either — they never did, and the
    // answer stays the same shape now that the bare name names nothing either.
    check(fails_with(g.write(v, path_t::parse("/x:settings.store_ref_min_bytes.bogus")->field(),
                             make_value(value_tlv(le)), "peer-a"),
                     status_t::SCHEMA_NOT_FOUND),
          "a trailing step names nothing: SCHEMA_NOT_FOUND");
    check(fails_with(g.write(v, path_t::parse("/x:settings.store_ref_min_bytes[2]")->field(),
                             make_value(value_tlv(le)), "peer-a"),
                     status_t::SCHEMA_NOT_FOUND),
          "a selector step names nothing: SCHEMA_NOT_FOUND");

    // THE ABLATION. The `settings.app.` branch is untouched by RFC-0022, so on the SAME
    // vertex the SAME two callers still get the RFC-0010 §A.3 answers: a declared `rw`
    // field is PERMISSION_DENIED for the denied caller and lands for the granted one.
    // This is what proves the loop above measured the knob namespace and not a dead door.
    std::vector<tr::graph::app_field_t> table;
    table.push_back(tr::graph::app_field_t{.name = "kp", .access = tr::graph::app_access_t::RW});
    (void)g.set_policy(v, {.app_fields = std::move(table)});
    const auto field = path_t::parse("/x:settings.app.kp");
    check(denied(g.write(v, field->field(), make_value(value_tlv(le)), "peer-none")),
          "ablation: a declared app field is still PERMISSION_DENIED for a denied caller");
    check(g.write(v, field->field(), make_value(value_tlv(le)), "peer-a").has_value(),
          "ablation: ... and still LANDS for a granted one (the door is alive)");
    // The READ ablation. `peer-none` holds no rights at all, so a READ of the app field it
    // is NOT allowed must still be PERMISSION_DENIED — that is what proves the loop's
    // read half measured the withdrawn core namespace and not a read gate that vanished.
    check(denied(g.read(v, field->field(), "peer-none")),
          "ablation: a declared app field READ is still PERMISSION_DENIED for a denied caller");
    // And the bare `:settings` container stays gated too: it is a KNOWN name, so the
    // name-first arm must not have swallowed it.
    const auto container = path_t::parse("/x:settings");
    check(denied(g.read(v, container->field(), "peer-none")),
          "ablation: the bare `:settings` container READ is still gated (a KNOWN name)");
}

/**
 * @brief Namespace-governed disclosure, identical on read AND write (#435, RFC-0010 §A
 *        erratum 2026-08-12): a PROTOCOL-OWNED name that exists on no node answers
 *        SCHEMA_NOT_FOUND caller-independently on both doors, while an OWNER-DEFINED
 *        `settings.app.` spelling answers a denied caller PERMISSION_DENIED whether it
 *        exists or not — on both doors.
 *
 * The principle: disclosure of a name's existence is governed by whether the name set is a
 * published protocol constant (the `{subscribers, acl, children, settings, schema,
 * identity}` namespace — resolve-before-gate, name-validity only) or an owner secret
 * (`settings.app.*` — gate-before-resolve). The gate always protects the VALUE: a denied
 * caller against an EXISTENT surface stays PERMISSION_DENIED in every case.
 *
 * The rows marked NEW are the erratum's two code moves and redden if either is reverted:
 * the READ door used to answer a denied caller PERMISSION_DENIED for `:status` / bare
 * `:subscribers` (gate above unknown-name resolution), and the WRITE door used to answer
 * SCHEMA_NOT_FOUND for an undeclared or `ro` app field BEFORE its WRITE gate (#430's
 * hoist, over-extended to owner names).
 */
void test_denied_caller_disclosure_parity() {
    std::printf("namespace-governed disclosure — read/write parity (#435):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
    check(
        g.write(path_t("/x:acl"),
                make_value(make_acl({{.subject = "peer-a",
                                      .mask = bit(acl_right_t::READ) | bit(acl_right_t::WRITE)}})))
            .has_value(),
        "trusted local caller installs the :acl (peer-a READ|WRITE, peer-none nothing)");
    std::vector<tr::graph::app_field_t> table;
    table.push_back(tr::graph::app_field_t{.name = "kp", .access = tr::graph::app_access_t::RW});
    table.push_back(tr::graph::app_field_t{.name = "label", .access = tr::graph::app_access_t::RO});
    (void)g.set_policy(v, {.app_fields = std::move(table)});
    const std::array<std::byte, 2> raw{std::byte{0x2a}, std::byte{0x00}};
    const auto val = make_value(value_tlv(raw));

    // (a) Protocol-owned NONEXISTENT names — SCHEMA_NOT_FOUND for denied, granted and
    // local callers, on BOTH doors. The valid-name set is published spec text
    // (docs/reference/05: the namespace a dispatcher recognises), so the answer leaks
    // nothing; the denied caller's READ rows are NEW (the gate used to answer first).
    for (const char* spelling : {"/x:status", "/x:subscribers"}) {
        const auto p = path_t::parse(spelling);
        for (const std::string_view caller : {"peer-none", "peer-a", ""}) {
            check(fails_with(g.read(v, p->field(), caller), status_t::SCHEMA_NOT_FOUND),
                  std::string("read ") + spelling + " is SCHEMA_NOT_FOUND for every caller");
            check(fails_with(g.write(v, p->field(), tr::view::rope_t{val}, caller),
                             status_t::SCHEMA_NOT_FOUND),
                  std::string("write ") + spelling + " is SCHEMA_NOT_FOUND for every caller");
        }
    }

    // (b) Owner-defined UNDECLARED name, denied caller — PERMISSION_DENIED on BOTH doors
    // (the WRITE row is NEW: the undeclared SCHEMA_NOT_FOUND moved below the WRITE gate),
    // while a caller the ACL admits — and the owner — still gets the honest ENOTTY.
    const auto nope = path_t::parse("/x:settings.app.nope");
    check(denied(g.write(v, nope->field(), tr::view::rope_t{val}, "peer-none")),
          "denied caller's WRITE of an undeclared app field is PERMISSION_DENIED (NEW)");
    check(denied(g.read(v, nope->field(), "peer-none")),
          "denied caller's READ of an undeclared app field is PERMISSION_DENIED");
    check(fails_with(g.write(v, nope->field(), tr::view::rope_t{val}, "peer-a"),
                     status_t::SCHEMA_NOT_FOUND),
          "granted caller's WRITE of the same name is SCHEMA_NOT_FOUND (ENOTTY survives)");
    check(fails_with(g.read(v, nope->field(), "peer-a"), status_t::SCHEMA_NOT_FOUND),
          "granted caller's READ of the same name is SCHEMA_NOT_FOUND");
    check(fails_with(g.write(v, nope->field(), tr::view::rope_t{val}, {}),
                     status_t::SCHEMA_NOT_FOUND),
          "owner write of the same name is SCHEMA_NOT_FOUND");
    // Declared-`ro` existence is not disclosed either: the no-write-surface answer is for
    // ADMITTED callers; a denied one cannot tell `ro` from undeclared (NEW).
    const auto label = path_t::parse("/x:settings.app.label");
    check(denied(g.write(v, label->field(), tr::view::rope_t{val}, "peer-none")),
          "denied caller's WRITE of a declared-ro field is PERMISSION_DENIED (NEW)");
    check(fails_with(g.write(v, label->field(), tr::view::rope_t{val}, "peer-a"),
                     status_t::SCHEMA_NOT_FOUND),
          "granted caller's WRITE of the ro field stays SCHEMA_NOT_FOUND (no write surface)");

    // (c) The must-not-regress controls — a denied caller against an EXISTING surface
    // stays PERMISSION_DENIED everywhere: the hoist is name-validity only, never the value.
    const auto kp = path_t::parse("/x:settings.app.kp");
    check(denied(g.read(v, path_t::parse("/x:schema")->field(), "peer-none")),
          "control: denied caller's :schema READ stays PERMISSION_DENIED");
    check(denied(g.read(v, path_t::parse("/x:settings")->field(), "peer-none")),
          "control: denied caller's bare :settings READ stays PERMISSION_DENIED");
    check(denied(g.read(v, kp->field(), "peer-none")),
          "control: denied caller's READ of a declared app field stays PERMISSION_DENIED");
    check(denied(g.write(v, kp->field(), tr::view::rope_t{val}, "peer-none")),
          "control: denied caller's WRITE of a declared app field stays PERMISSION_DENIED");
    check(g.write(v, kp->field(), tr::view::rope_t{val}, "peer-a").has_value(),
          "control: the granted caller still lands the declared rw field (door alive)");
    // `:identity` remains the sole facet that resolves FULLY above the gate (RFC-0011).
    const std::vector<std::byte> key(32, std::byte{0x11});
    check(g.set_identity(1, key).has_value(), "a keypair is installed");
    check(g.read(v, path_t::parse("/x:identity")->field(), "peer-none").has_value(),
          "control: :identity still serves a denied caller (pre-auth by design)");
}

/**
 * @brief The `:acl` and `:schema` field surfaces are addressed WHOLE — a trailing step or
 *        an `[N]`/`[]` selector names nothing, on read and on write.
 *
 * The write half is the one that bites: `set_acl` REPLACES, so an unresolved shape is not a
 * harmless no-op. Before the bound, `write :acl.bogus` reached `set_acl` and silently
 * swapped the vertex's entire access-control list for the payload — a caller with
 * write access to `:acl` who typoed the field name, or emitted a stray selector, overwrote the ACL
 * and (if the new list did not grant them) locked themselves out. That lockout is also what makes
 * the bug easy to misdiagnose: reading `:acl` back as the ORIGINAL admin fails BECAUSE the defect
 * fired, which reads like "the write did nothing". This test reads back as the subject the bogus
 * payload grants, which is the only caller who can still see it.
 */
void test_acl_and_schema_are_addressed_whole() {
    std::printf(":acl / :schema are addressed whole — no member or slot addressing:\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);

    const std::vector<std::byte> original =
        make_acl({{.subject = "admin", .mask = bit(acl_right_t::READ)}});
    check(g.write(path_t("/x:acl"), make_value(original)).has_value(), "the real :acl lands");

    // A DIFFERENT acl, granting someone else — if a bogus shape reaches set_acl, this
    // replaces the list and hands /x to `usurper`.
    const std::vector<std::byte> usurping =
        make_acl({{.subject = "usurper", .mask = bit(acl_right_t::READ)}});

    for (const char* p : {"/x:acl.bogus", "/x:acl[0]", "/x:acl[]"}) {
        const auto fp = path_t::parse(p);
        check(fp.has_value(), "the malformed :acl path parses (so the branch is reachable)");
        if (!fp) continue;
        check(fails_with(g.write(v, fp->field(), make_value(usurping), "admin"),
                         status_t::SCHEMA_NOT_FOUND),
              "a non-whole :acl write names nothing: SCHEMA_NOT_FOUND (it must NOT replace)");
        // The decisive assertion: `usurper` was never granted anything, so if it can read
        // the :acl, the bogus write replaced the list.
        check(denied(g.read(v, path_t::parse("/x:acl")->field(), "usurper")),
              "... and the usurping ACL did NOT take effect");
    }
    check(g.read(v, path_t::parse("/x:acl")->field(), "admin").has_value(),
          "the original admin still holds READ — the list is intact");

    // The read half: whole or nothing, for both fields.
    check(fails_with(g.read(v, path_t::parse("/x:acl[7]")->field(), "admin"),
                     status_t::SCHEMA_NOT_FOUND),
          ":acl[7] is SCHEMA_NOT_FOUND — an ACE is not separately addressable");
    check(fails_with(g.read(v, path_t::parse("/x:schema[7]")->field(), "admin"),
                     status_t::SCHEMA_NOT_FOUND),
          ":schema[7] is SCHEMA_NOT_FOUND — the schema is one POINT, not an array");
    check(g.read(v, path_t::parse("/x:schema")->field(), "admin").has_value(),
          "the bare :schema read still works");
}

void test_expiry() {
    std::printf("ACE expiry (expires_ns, on the application's clock):\n");
    graph_t g;
    std::uint64_t app_now = 2;  // after peer-stale's deadline, before peer-live's
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject_at, &app_now});
    vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
    (void)write_u8(g, v, 7);

    const std::uint64_t far_future = ~std::uint64_t{0} >> 1;  // ~year 2262
    (void)g.write(
        path_t("/x:acl"),
        make_value(make_acl({
            {.subject = "peer-live", .mask = bit(acl_right_t::READ), .expires_ns = far_future},
            {.subject = "peer-stale", .mask = bit(acl_right_t::READ), .expires_ns = 1},
        })));
    check(g.read(v, "peer-live").has_value(), "a non-expired ACE grants");
    check(denied(g.read(v, "peer-stale")), "an expired ACE grants nothing (denied)");
}

void test_inheritance() {
    std::printf("inheritance — effective ACL = own + INHERIT-flagged ancestor ACEs:\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    vertex_handle_t child = g.register_vertex(path_t("/dev/temp"), role_t::STORED_VALUE);
    vertex_handle_t grandchild = g.register_vertex(path_t("/dev/temp/raw"), role_t::STORED_VALUE);
    (void)write_u8(g, child, 7);
    (void)write_u8(g, grandchild, 7);

    // The composite ACL: peer-i READ with INHERIT (covers the subtree);
    // peer-l WRITE without INHERIT (that vertex only).
    (void)g.write(
        path_t("/dev:acl"),
        make_value(make_acl({
            {.flags = tr::graph::kAceInherit, .subject = "peer-i", .mask = bit(acl_right_t::READ)},
            {.subject = "peer-l", .mask = bit(acl_right_t::WRITE)},
        })));

    check(g.read(child, "peer-i").has_value(), "child READ allowed via the INHERIT ACE");
    check(g.read(grandchild, "peer-i").has_value(),
          "grandchild READ allowed via the INHERIT ACE (whole subtree)");
    check(denied(write_u8(g, child, 1, "peer-i")),
          "the inherited grant is bit-scoped — child WRITE denied");
    check(write_u8(g, *g.find(path_t::parse("/dev")->key()), 1, "peer-l").has_value(),
          "the non-INHERIT WRITE ACE applies on /dev itself");
    check(denied(write_u8(g, child, 1, "peer-l")),
          "the non-INHERIT WRITE ACE does NOT travel to the child (closed by the "
          "inherited ACE, no matching grant)");

    // Non-INHERIT ancestor ACEs do NOT propagate: a child whose effective ACL would be
    // ONLY the parent's non-INHERIT ACE stays open.
    (void)g.register_vertex(path_t("/base"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/base/leaf"), role_t::STORED_VALUE);
    (void)g.write(path_t("/base:acl"),
                  make_value(make_acl({{.subject = "peer-x", .mask = bit(acl_right_t::READ)}})));
    const auto leaf = *g.find(path_t::parse("/base/leaf")->key());
    check(write_u8(g, leaf, 1, "anyone").has_value(),
          "non-INHERIT parent ACE does not propagate — the leaf stays open");
    // ... while the parent itself is closed by that same ACE.
    check(denied(write_u8(g, *g.find(path_t::parse("/base")->key()), 1, "anyone")),
          "the same ACE closes the parent itself (WRITE denied)");

    // Own ACEs + inherited ACEs combine: the child grants peer-o WRITE; peer-i keeps
    // its inherited READ.
    (void)g.write(path_t("/dev/temp:acl"),
                  make_value(make_acl({{.subject = "peer-o", .mask = bit(acl_right_t::WRITE)}})));
    check(write_u8(g, child, 2, "peer-o").has_value(), "own ACE grants WRITE on the child");
    check(g.read(child, "peer-i").has_value(),
          "inherited READ still applies alongside the child's own ACL");
}

void test_two_acl_fan_in() {
    std::printf(
        "two-ACL gating (ADR-0026, RFC-0036 Amendment 1) — READ + WRITE at the create, "
        "WRITE at fan-in:\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    vertex_handle_t dst = g.register_vertex(path_t("/dst"), role_t::STORED_VALUE);
    vertex_handle_t dst2 = g.register_vertex(path_t("/dst2"), role_t::STORED_VALUE);

    // The producer authorizes its subscribers: /src:acl grants READ to link-a.
    (void)g.write(path_t("/src:acl"),
                  make_value(make_acl({{.subject = "link-a", .mask = bit(acl_right_t::READ)}})));
    // The target authorizes its writers: /dst:acl grants WRITE to link-b ONLY.
    (void)g.write(path_t("/dst:acl"),
                  make_value(make_acl({{.subject = "link-b", .mask = bit(acl_right_t::WRITE)}})));

    std::vector<std::byte> sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({"dst"}));
    const auto sub_field = path_t::parse("/src:subscribers[]");
    check(denied(g.write(src, sub_field->field(), make_value(sub), "link-a")),
          "the create needs WRITE on the target: link-a has READ on /src but not WRITE on /dst");
    check(denied(g.write(src, sub_field->field(), make_value(sub), "link-z")),
          "fan-out gate: link-z may not subscribe");

    // Open the target to link-a: the create is admitted, and the delivery lands.
    (void)g.write(path_t("/dst:acl"),
                  make_value(make_acl({{.subject = "link-a", .mask = bit(acl_right_t::WRITE)}})));
    check(g.write(src, sub_field->field(), make_value(sub), "link-a").has_value(),
          "with READ on /src and WRITE on /dst, link-a subscribes");
    check(write_u8(g, src, 43).has_value(), "a write to the producer succeeds");
    check(g.read(dst).has_value(), "fan-in gate: the delivery lands under link-a's WRITE");

    // The fan-in gate still runs per delivery: WRITE withdrawn after the create drops it.
    std::vector<std::byte> sub2;
    tr::wire::emit_tlv(sub2, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({"dst2"}));
    (void)g.write(path_t("/dst2:acl"),
                  make_value(make_acl({{.subject = "link-a", .mask = bit(acl_right_t::WRITE)}})));
    check(g.write(src, sub_field->field(), make_value(sub2), "link-a").has_value(),
          "link-a subscribes /src -> /dst2 while it may write /dst2");
    (void)g.write(path_t("/dst2:acl"),
                  make_value(make_acl({{.subject = "link-b", .mask = bit(acl_right_t::WRITE)}})));
    check(write_u8(g, src, 44).has_value() && !g.read(dst2).has_value(),
          "fan-in gate: once /dst2 withdraws link-a's WRITE, its delivery is dropped");

    // The local subscribe() sugar passes as the trusted local caller.
    check(g.subscribe(path_t("/src"), path_t("/dst")).has_value(),
          "local subscribe() sugar passes as the trusted local caller");
}

/** @brief The links a router-less test's resolver carries: every name arrives over one
 *         connection vertex, whose graph slot the test registers and stores here. */
struct conn_links_t {
    std::uint32_t ok_conn = 0; /**< @brief The connection vertex slot every link arrives over. */
};

/** @brief Install on @p r a link supplier that answers @p links's one connection vertex. */
void carry_conn_links(op_resolver_t& r, const conn_links_t& links) {
    r.on_link_id(
        [](void* ctx, const tr::graph::inbound_ref_t&) {
            return tr::graph::carried_link_t{
                .link = {.conn = static_cast<const conn_links_t*>(ctx)->ok_conn, .peer = {}}};
        },
        const_cast<conn_links_t*>(&links));
}

void test_remote_path() {
    std::printf("remote path — FWD terminus consults the ACL (0x0050 tr::access::denied):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    op_resolver_t resolver(g);
    // A remote subscribe needs its link's pairs (#1941), and its create is judged on the
    // connection vertex they name (RFC-0036 Amendment 1): an open one here.
    conn_links_t links;
    carry_conn_links(resolver, links);
    links.ok_conn = g.vertex_slot(g.register_vertex(path_t("/net/l"), role_t::STORED_VALUE))->index;
    vertex_handle_t v = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
    (void)write_u8(g, v, 7);
    (void)g.write(
        path_t("/x:acl"),
        make_value(make_acl({
            {.subject = "link-ok", .mask = bit(acl_right_t::READ) | bit(acl_right_t::WRITE)},
        })));

    std::vector<std::byte> payload;
    const std::byte one[1] = {std::byte{1}};
    tr::wire::emit_tlv(payload, type_t::VALUE, opt_t{}, one);

    {  // FWD WRITE denied => ERROR{VALUE 0x0050}
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"x"}), b_path({"ret"}), {}, payload);
        const auto reply = resolve_bytes(resolver, fwd, "link-bad");
        const reply_info_t info = reply_info(*reply);
        check(reply.has_value() && info.kind == outcome_t::ERROR && info.code == 0x0050,
              "denied FWD WRITE replies ERROR{VALUE 0x0050}");
    }
    {  // the same WRITE from the granted link succeeds
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"x"}), b_path({"ret"}), {}, payload);
        const auto reply = resolve_bytes(resolver, fwd, "link-ok");
        check(reply.has_value() && reply_info(*reply).kind == outcome_t::RESULT,
              "granted FWD WRITE replies a result");
    }
    {  // FWD READ denied the same way
        const auto fwd = b_fwd(fwd_op_t::READ, b_path({"x"}), b_path({"ret"}));
        const auto reply = resolve_bytes(resolver, fwd, "link-bad");
        const reply_info_t info = reply_info(*reply);
        check(reply.has_value() && info.kind == outcome_t::ERROR && info.code == 0x0050,
              "denied FWD READ replies ERROR{VALUE 0x0050}");
    }
    {  // a remote subscribe (SUBSCRIBER into :subscribers[]) — denied vs granted link.
        // Build FWD WRITE with a FIELD selector: NAME "subscribers" + index_mode=ELEMENT.
        std::vector<std::byte> field_body;
        tr::wire::emit_name(field_body, "subscribers");
        const std::byte mode[1] = {std::byte{1}};  // index_mode ELEMENT (append)
        tr::wire::emit_tlv(field_body, type_t::VALUE, opt_t{}, mode);
        std::vector<std::byte> field;
        tr::wire::emit_tlv(field, type_t::FIELD, opt_t{.pl = true}, field_body);

        std::vector<std::byte> sub;
        tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, {});

        const std::vector<std::byte> fwd =
            b_fwd(fwd_op_t::WRITE, b_path({"x"}), b_path({"ret"}), field, sub);

        const auto denied_reply = resolve_bytes(resolver, fwd, "link-bad");
        const reply_info_t info = reply_info(*denied_reply);
        check(denied_reply.has_value() && info.kind == outcome_t::ERROR && info.code == 0x0050,
              "denied remote subscribe replies ERROR{VALUE 0x0050}");
        const auto ok_reply = resolve_bytes(resolver, fwd, "link-ok");
        check(ok_reply.has_value() && reply_info(*ok_reply).kind == outcome_t::RESULT,
              "granted remote subscribe replies a result");
    }
}

/**
 * @brief The ACL gates a mutation sweep found NO test defends.
 *
 * Disabling each `acl_allows` call site in `cpp/core/src/graph.cpp` one at a time — turning
 * `if (!acl_allows(...))` into `if (false && !acl_allows(...))` — and running the whole
 * suite caught **14 of 20**. The six that survived meant the gate could be deleted
 * outright and every test would still pass. Five were real; this covers them.
 *
 * (The sixth, `history()`'s gate at `graph.cpp:1255`, passes a hardcoded EMPTY caller
 * because it is a local-only helper with no wire path. Since #905 that is STRUCTURALLY
 * un-deniable — the empty context is the trusted channel, settled before any resolver is
 * consulted — rather than a property of the resolvers we happen to ship. Correct by
 * design, and deliberately not tested here.)
 *
 * Each gate is asserted in BOTH directions. A one-sided "denied" check would pass just as
 * well against a gate wired to refuse everyone, which is the failure this file exists to
 * catch on the other side.
 */
void test_gates_no_test_defended() {
    std::printf("the ACL gates a mutation sweep found undefended:\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const vertex_handle_t v = g.register_vertex(path_t("/g"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/g/kid"), role_t::STORED_VALUE);
    (void)write_u8(g, v, 7);  // trusted local write seeds an LKV

    check(
        g.write(path_t("/g:acl"),
                make_value(make_acl({{.subject = "peer-a",
                                      .mask = bit(acl_right_t::READ) | bit(acl_right_t::WRITE)}})))
            .has_value(),
        "installed an ALLOW-only :acl granting peer-a READ+WRITE");

    // graph.cpp:973 — assign() is RFC-0008's STATE half. It is a full write of the
    // last-known value and carries its own WRITE gate, separate from write_impl's.
    {
        std::vector<std::byte> one;
        tr::wire::emit_tlv(one, type_t::VALUE, opt_t{}, as_bytes("1"));
        std::vector<std::byte> two;
        tr::wire::emit_tlv(two, type_t::VALUE, opt_t{}, as_bytes("2"));
        check(g.assign(v, tr::view::rope_t{make_value(one)}, "peer-a").has_value(),
              "assign() allowed for a WRITE-granted subject");
        check(denied(g.assign(v, tr::view::rope_t{make_value(two)}, "peer-b")),
              "assign() DENIED without the WRITE bit");
    }

    // The `:subscribers[N]` INDEXED write (RFC-0009 D.1 clear/replace). Distinct from the
    // `[]` append gate, which is already covered: this one is READ on the producer plus WRITE on
    // the slot's target (RFC-0036 Amendment 1), and it is what stops an unauthorized peer from
    // clearing a subscriber slot.
    {
        std::vector<std::byte> sub;
        tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({"sink"}));
        (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
        check(g.write(v, path_t::parse("/g:subscribers[]")->field(), make_value(sub), "peer-a")
                  .has_value(),
              "peer-a appends slot 0");
        const auto slot = path_t::parse("/g:subscribers[0]");
        std::vector<std::byte> evict;  // the empty-STATUS eviction sentinel
        tr::wire::emit_tlv(evict, type_t::STATUS, opt_t{}, std::span<const std::byte>{});
        check(denied(g.write(v, slot->field(), make_value(evict), "peer-b")),
              "an indexed :subscribers[N] write is DENIED without the READ bit");
        check(!denied(g.write(v, slot->field(), make_value(evict), "peer-a")),
              "and is not denied for a READ-granted caller (its target carries no :acl, so open)");
    }

    // graph.cpp:1945 — read_subtree_folded's ROOT gate. The composed branch read walks
    // descendants and prunes per-child (that inner gate at :2012 was already covered);
    // nothing covered the root itself, so the whole subtree was readable without READ.
    check(g.read_subtree_folded(v, "peer-a").has_value(),
          "a folded subtree read is allowed for a READ-granted subject");
    check(denied(g.read_subtree_folded(v, "peer-b")),
          "a folded subtree read is DENIED at the ROOT without the READ bit");

    // graph.cpp:2087 — the `:children` folded-read gate. It sits ABOVE the shared field
    // gate at :2124 because the folded rope bypasses the single-view wrap, so it needs
    // its own check and had none.
    {
        const auto kids = path_t::parse("/g:children");
        check(g.read(v, kids->field(), "peer-a").has_value(),
              ":children readable by a READ-granted subject");
        check(denied(g.read(v, kids->field(), "peer-b")), ":children DENIED without the READ bit");
    }

    // graph.cpp:2191 — read_subscribers()'s gate. Its own comment calls it "a
    // control-surface read, like `:schema`", but unlike `:schema` it is a DIRECT API, not
    // a field path, so it never passes the :2124 gate above — it is the only thing
    // standing between an unauthorized caller and the whole subscriber list, which is a
    // topology disclosure (who is listening to this vertex, and at what return route).
    //
    // This one was nearly missed: the FIRST mutation run reported it caught. Re-running
    // the mutation alone, three times, showed it survives deterministically — the earlier
    // result was a flake in that run, not a property of the code.
    check(tr::testing::read_subscribers(g, v, "peer-a").has_value(),
          "read_subscribers allowed for a READ-granted subject");
    check(denied(tr::testing::read_subscribers(g, v, "peer-b")),
          "read_subscribers DENIED without the READ bit (topology disclosure)");

    // graph.cpp:2124 — the shared field-read gate, below the pre-auth `:identity` arm.
    // Everything after it (:schema, :settings, :subscribers[N]) depends on it alone.
    {
        const auto schema = path_t::parse("/g:schema");
        check(g.read(v, schema->field(), "peer-a").has_value(),
              ":schema readable by a READ-granted subject");
        check(denied(g.read(v, schema->field(), "peer-b")),
              ":schema DENIED without the READ bit (the shared field-read gate)");
    }
}

/**
 * @brief The resolver's ERROR arm is a DENY at EVERY gate, not a trusted fallback (#905).
 *
 * The vertex here grants `EVERYONE@` both rights — the most permissive policy the core
 * subset can express — and the unnameable caller is refused anyway, because the refusal
 * happens BEFORE any ACE is looked at. That ordering is the whole fix: the predecessor
 * signature's only non-token answer (`nullopt`) meant "fully trusted", so an integrator's
 * honest "I cannot name this caller" granted administration and creation.
 *
 * Every gate is asserted with an ABLATION on the same door in the same graph — "peer-ok",
 * which the resolver CAN name, must pass it. Without that half a gate wired to refuse
 * everyone would score identically, and a 2026-07-31 mutation sweep found most of these
 * gates carried no test at all. Each is exercised individually: READ, WRITE, subscribe,
 * creation (both doors — `:children[]` and a creation hook), the `:acl` read and the
 * owner-only `:acl` write.
 */
void test_resolver_deny_arm_is_denied_at_every_gate() {
    std::printf("the resolver's ERROR arm DENIES at every gate (#905):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {resolver_cannot_name_ghost, nullptr});
    const vertex_handle_t v = g.register_vertex(path_t("/g"), role_t::STORED_VALUE);
    (void)write_u8(g, v, 7);  // trusted local write seeds an LKV

    const std::vector<std::byte> open_to_everyone = make_acl(
        {{.subject = "EVERYONE@", .mask = bit(acl_right_t::READ) | bit(acl_right_t::WRITE)}});
    check(g.write(path_t("/g:acl"), make_value(open_to_everyone)).has_value(),
          "installed an :acl granting EVERYONE@ both rights");

    // READ (graph.cpp:809)
    check(g.read(v, "peer-ok").has_value(), "READ: the nameable caller is allowed");
    check(denied(g.read(v, kUnnameable)), "READ: the UNNAMEABLE caller is DENIED");

    // WRITE (graph.cpp:1045)
    check(write_u8(g, v, 1, "peer-ok").has_value(), "WRITE: the nameable caller is allowed");
    check(denied(write_u8(g, v, 2, kUnnameable)), "WRITE: the UNNAMEABLE caller is DENIED");

    // AWAIT rides the READ right, checked before the condvar (graph.cpp:1353).
    {
        const auto ok = tr::testing::await_within(g, v, std::chrono::nanoseconds(1), "peer-ok");
        check(!denied(ok), "AWAIT: the nameable caller is not denied (it times out instead)");
        check(denied(tr::testing::await_within(g, v, std::chrono::nanoseconds(1), kUnnameable)),
              "AWAIT: the UNNAMEABLE caller is DENIED before it can camp on the condvar");
    }

    // Subscribe — the producer-side `:subscribers[]` append gate, on READ.
    {
        std::vector<std::byte> sub;
        tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({"sink"}));
        (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
        const auto field = path_t::parse("/g:subscribers[]");
        check(g.write(v, field->field(), make_value(sub), "peer-ok").has_value(),
              "subscribe: the nameable caller may append an edge");
        check(denied(g.write(v, field->field(), make_value(sub), kUnnameable)),
              "subscribe: the UNNAMEABLE caller is DENIED");
    }

    // Creation, door 1 — the in-band `:children[]` append, on WRITE.
    {
        const auto field = path_t::parse("/g:children[]");
        check(denied(g.write(v, field->field(), make_value(child_spec("ghostkid")), kUnnameable)),
              "create(:children[]): the UNNAMEABLE caller is DENIED");
        check(!g.find(path_t{"/g/ghostkid"}.key()).has_value(),
              "create(:children[]): the denied create made no vertex");
        check(g.write(v, field->field(), make_value(child_spec("okkid")), "peer-ok").has_value(),
              "create(:children[]): the nameable caller may create");
        check(g.find(path_t{"/g/okkid"}.key()).has_value(),
              "create(:children[]): the allowed create really made the vertex");
    }

    // Creation, door 2 — a creation hook (RFC-0030 §7.2), gated on the PARENT's WRITE right
    // before the hook runs. A different door from `:children[]`, on the same right. Skipped in
    // a build without creation hooks, where every miss is NOT_FOUND whoever the caller is.
    if (tr::testing::allow_creation(g, v)) {
        const path_t ghost_made{"/g/ghostmade"};
        const path_t ok_made{"/g/okmade"};
        const tr::view::rope_t payload = make_value({0x01});
        const auto shown = [&]() -> const tr::view::rope_t& { return payload; };
        check(denied(g.find_or_create(ghost_made.key(), kUnnameable, shown)),
              "create(hook): the UNNAMEABLE caller is DENIED");
        check(!g.find(ghost_made.key()).has_value(),
              "create(hook): the denied create made no vertex");
        check(g.find_or_create(ok_made.key(), "peer-ok", shown).has_value(),
              "create(hook): the nameable caller may create");
    }

    // The `:acl` read, on READ like every field (RFC-0036 §3.3).
    {
        const auto acl_field = path_t::parse("/g:acl");
        check(g.read(v, acl_field->field(), "peer-ok").has_value(),
              ":acl read: the nameable caller may read :acl");
        check(denied(g.read(v, acl_field->field(), kUnnameable)),
              ":acl read: the UNNAMEABLE caller is DENIED");
    }

    // The `:acl` write — what the fail-open handed out, and since RFC-0036 the owner's alone.
    // Last, because a successful write REPLACES the policy every check above rode on.
    {
        const auto acl_field = path_t::parse("/g:acl");
        const std::vector<std::byte> hijack =
            make_acl({{.subject = "ghost", .mask = bit(acl_right_t::WRITE)}});
        check(denied(g.write(v, acl_field->field(), make_value(hijack), kUnnameable)),
              ":acl write: the UNNAMEABLE caller may NOT rewrite the policy");
        check(denied(g.write(v, acl_field->field(), make_value(hijack), "peer-ok")),
              ":acl write: nor may the nameable one — no ACE grants it");
        const auto still = g.read(v, acl_field->field(), "peer-ok");
        check(still.has_value() && (*still)->flatten().bytes().size() == open_to_everyone.size(),
              ":acl write: the denied writes left the stored ACL in place");
        check(g.write(*acl_field, make_value(open_to_everyone)).has_value(),
              ":acl write: the owner may rewrite the policy");
    }
}

/**
 * @brief The ERROR arm also stops REMOTE-EDGE FAN-IN delivery (`graph.cpp:876`, #905).
 *
 * The seventh gate, and the only one no caller can drive directly: a stored edge carries
 * the caller context its subscribe ran under, and every delivery it makes is re-gated at
 * the TARGET under that context. So the interesting moment is an edge that was admitted
 * while its peer was nameable and keeps delivering after it stops being — a revoked link,
 * a resolver that lost its session table. Fail-open made that edge MORE trusted than any
 * live one: it delivered into the target unconditionally.
 *
 * The before/after pair inside one graph is the ablation — the same edge, the same
 * producer write, the only change being the resolver's answer.
 */
void test_deny_arm_stops_remote_fan_in() {
    std::printf("the resolver's ERROR arm stops remote-edge fan-in delivery (#905):\n");
    graph_t g;
    bool revoked = false;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
               {[](void* ctx, std::string_view caller, tr::mem::bytes_t& out,
                   std::uint64_t&) -> std::expected<void, tr::wire::err_t> {
                    if (*static_cast<const bool*>(ctx) && caller == "link-a")
                        return std::unexpected(tr::wire::err_t::ACCESS_DENIED);
                    return tr::testing::subject_into(out, caller);
                },
                &revoked});
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    const vertex_handle_t sink = g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);

    // The edge stores "link-a" as its delivery caller. Neither vertex carries an :acl, so
    // nothing but the resolver can refuse anything here.
    std::vector<std::byte> sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({"sink"}));
    const auto sub_field = path_t::parse("/src:subscribers[]");
    check(g.write(src, sub_field->field(), make_value(sub), "link-a").has_value(),
          "link-a subscribes /src -> /sink while it is still nameable");

    check(write_u8(g, src, 0x11).has_value(), "producer write while link-a is nameable");
    check(g.read(sink).has_value(), "fan-in: the delivery LANDED (the edge really works)");
    check(g.delivery_drops().denied == 0, "fan-in: nothing was dropped as denied yet");

    // The peer's identity stops resolving; the edge outlives it.
    revoked = true;
    check(write_u8(g, src, 0x22).has_value(),
          "the producer write itself still succeeds (only the leg drops)");
    check(g.delivery_drops().denied == 1,
          "fan-in: the delivery under the now-UNNAMEABLE caller is DROPPED and counted");
    const auto landed = g.read(sink);
    check(landed.has_value() && (*landed)->only().bytes().back() != std::byte{0x22},
          "fan-in: the second value never reached the target");
}

/**
 * @brief The EMPTY caller context stays trusted, and is settled WITHOUT the resolver (#905).
 *
 * The resolver installed here names nobody at all — every caller it sees is refused. Local
 * (empty-context) operations must still succeed, which they can only do if `acl_allows`
 * short-circuits the empty caller BEFORE invoking it. A remote op always carries its
 * inbound link NAME, so it cannot spell this context.
 */
void test_empty_caller_is_trusted_without_the_resolver() {
    std::printf("the empty (local) caller is trusted without consulting the resolver (#905):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
               {[](void*, std::string_view, tr::mem::bytes_t& /*out*/,
                   std::uint64_t&) -> std::expected<void, tr::wire::err_t> {
                    return std::unexpected(tr::wire::err_t::ACCESS_DENIED);
                },
                nullptr});
    const vertex_handle_t v = g.register_vertex(path_t("/l"), role_t::STORED_VALUE);

    check(write_u8(g, v, 5).has_value(), "local WRITE succeeds under a name-nobody resolver");
    check(g.read(v).has_value(), "local READ succeeds");
    check(g.write(path_t("/l:acl"),
                  make_value(make_acl({{.subject = "peer-a", .mask = bit(acl_right_t::READ)}})))
              .has_value(),
          "local :acl write succeeds");
    check(g.read(path_t("/l:acl")).has_value(), "local :acl read succeeds");
    // The local owner creates by registering (a creation hook is the app's own logic, and the
    // gate it runs behind is the parent's WRITE, which the empty context passes).
    check(g.try_register_vertex(path_t{"/l/kid"}, role_t::STORED_VALUE).has_value(),
          "local creation succeeds");
    check(g.subscribe(path_t("/l"), path_t("/l/kid")).has_value(),
          "local subscribe succeeds (the subscribe() sugar runs under the empty context)");

    // The ablation: the very same resolver refuses every ATTRIBUTED caller.
    check(denied(g.read(v, "peer-a")), "an attributed caller is refused by the same resolver");
    check(denied(write_u8(g, v, 6, "peer-a")), "…on the WRITE gate too");
}

/**
 * @brief The wildcard spelling is RESERVED in the subject-token space (#908): a caller whose
 *        resolver returns `EVERYONE@` is refused, at a guarded vertex and at a bare one.
 *
 * The wire carries ONE spelling for a subject token — the `acl/acl-aces` vector sends `peer-a`
 * and `EVERYONE@` as the same opaque VALUE — so a deployment whose resolver passes a
 * caller-supplied identity through (a username, a cert CN, a peer name) could mint a principal
 * that IS the wildcard, and an ACE meant for that one principal would grant everyone. Nothing
 * used to stop it: `parse_acl` accepts any non-empty subject bytes and no check constrained what
 * a resolver returned, so the reservation existed only in prose. `graph_t::acl_allows` now
 * refuses the token itself — fail closed, like the resolver's own error arm (#905) — so an
 * integrator does not have to know to blacklist it.
 *
 * Two ablations keep the refusals honest: an ORDINARY caller still reads and writes the guarded
 * vertex through the very same wildcard ACE (so this is not a wildcard that stopped working),
 * and an ordinary caller still reads the BARE vertex (so it is not open-by-default breaking).
 */
void test_reserved_wildcard_subject_is_refused() {
    std::printf("the EVERYONE@ spelling is reserved against a resolved subject (#908):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const vertex_handle_t guarded = g.register_vertex(path_t("/w"), role_t::STORED_VALUE);
    const vertex_handle_t bare = g.register_vertex(path_t("/o"), role_t::STORED_VALUE);
    (void)write_u8(g, guarded, 7);  // trusted local writes seed both LKVs
    (void)write_u8(g, bare, 7);
    check(
        g.write(path_t("/w:acl"),
                make_value(make_acl({{.subject = "EVERYONE@",
                                      .mask = bit(acl_right_t::READ) | bit(acl_right_t::WRITE)}})))
            .has_value(),
        "installed a wildcard :acl granting EVERYONE@ READ|WRITE");

    // Ablations: the wildcard ACE still grants, and the bare vertex is still open by default.
    check(g.read(guarded, "peer-a").has_value(),
          "an ordinary caller READS the guarded vertex through the wildcard ACE");
    check(write_u8(g, guarded, 1, "peer-a").has_value(), "…and WRITES it");
    check(g.read(bare, "peer-a").has_value(),
          "an ordinary caller READS the bare vertex (open by default)");

    // The reserved token itself, at both gates and at both vertices.
    check(denied(g.read(guarded, "EVERYONE@")),
          "a caller resolving to EVERYONE@ is DENIED READ on the guarded vertex");
    check(denied(write_u8(g, guarded, 2, "EVERYONE@")), "…DENIED WRITE on it too");
    check(denied(g.read(bare, "EVERYONE@")),
          "…and DENIED on the BARE vertex, before the bearing-ancestor walk");
}

// --- RFC-0036: two rights, `:acl` is the owner's, `:subscribers` takes READ + target WRITE ----

/** @brief The `:subscribers[N]` clear sentinel: an empty STATUS (`09 00 00 00`). */
std::vector<std::byte> empty_status() {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::STATUS, opt_t{}, std::span<const std::byte>{});
    return out;
}

/** @brief A SUBSCRIBER record whose PATH child names the local target @p target. */
std::vector<std::byte> subscriber_to(std::string_view target) {
    std::vector<std::byte> sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({target}));
    return sub;
}

/** @brief Write @p value to `/<vertex>:subscribers<sel>` under @p caller. */
tr::graph::result_t<void> write_subscribers(graph_t& g, vertex_handle_t v, std::string_view spelled,
                                            std::span<const std::byte> value,
                                            std::string_view caller) {
    const auto field = path_t::parse(spelled);
    return g.write(v, field->field(), make_value(value), caller);
}

/** @brief True iff slot @p n of @p v is active (the `:subscribers[N]` read answers it). */
bool slot_live(graph_t& g, vertex_handle_t v, std::size_t n) {
    const std::string spelled = "/s:subscribers[" + std::to_string(n) + "]";
    return g.read(v, path_t::parse(spelled)->field()).has_value();
}

/**
 * @brief RFC-0036 §3.4 as amended (Amendment 1) under the identity resolver: one gate for every
 *        party. A create, clear or replace needs READ on the producer and WRITE on the target,
 *        whoever made the edge, and READ is checked before slot N is looked up.
 */
void test_subscribers_slot_gate_is_the_same_for_every_party() {
    std::printf(
        ":subscribers[N] needs READ on the producer and WRITE on the target, for every party "
        "(RFC-0036 Amendment 1):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const vertex_handle_t v = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/other"), role_t::STORED_VALUE);
    check(g.write(path_t("/s:acl"),
                  make_value(make_acl({{.subject = "peer-r", .mask = bit(acl_right_t::READ)},
                                       {.subject = "peer-o", .mask = bit(acl_right_t::READ)},
                                       {.subject = "peer-x", .mask = bit(acl_right_t::READ)},
                                       {.subject = "peer-w", .mask = bit(acl_right_t::WRITE)}})))
              .has_value(),
          "the owner installs READ for peer-r, peer-o and peer-x, WRITE alone for peer-w");
    check(g.write(path_t("/sink:acl"),
                  make_value(make_acl({{.subject = "peer-r", .mask = bit(acl_right_t::WRITE)},
                                       {.subject = "peer-o", .mask = bit(acl_right_t::WRITE)},
                                       {.subject = "peer-w", .mask = bit(acl_right_t::WRITE)}})))
              .has_value(),
          "…and WRITE on /sink for peer-r, peer-o and peer-w, not peer-x");
    check(g.write(path_t("/other:acl"),
                  make_value(make_acl({{.subject = "peer-o", .mask = bit(acl_right_t::WRITE)}})))
              .has_value(),
          "…and WRITE on /other for peer-o alone");
    const std::vector<std::byte> sub = subscriber_to("sink");
    const std::vector<std::byte> other = subscriber_to("other");
    const std::vector<std::byte> clear = empty_status();

    check(write_subscribers(g, v, "/s:subscribers[]", sub, {}).has_value(),
          "the owner wires slot 0");
    check(write_subscribers(g, v, "/s:subscribers[]", other, "peer-o").has_value(),
          "READ on /s and WRITE on /other: peer-o appends slot 1");
    check(denied(write_subscribers(g, v, "/s:subscribers[]", sub, "peer-w")),
          "WRITE on the target without READ on the producer does not append");
    check(denied(write_subscribers(g, v, "/s:subscribers[]", sub, "peer-x")),
          "READ on the producer without WRITE on the target does not append");

    check(denied(write_subscribers(g, v, "/s:subscribers[1]", clear, "peer-r")),
          "peer-r lacks WRITE on /other, so it cannot clear peer-o's slot");
    check(denied(write_subscribers(g, v, "/s:subscribers[0]", clear, "peer-x")),
          "peer-x lacks WRITE on /sink, so it cannot clear the owner's slot");
    check(denied(write_subscribers(g, v, "/s:subscribers[0]", clear, "peer-w")),
          "peer-w lacks READ on /s, so it cannot clear it either");
    check(denied(write_subscribers(g, v, "/s:subscribers[7]", clear, "peer-n")),
          "a caller without READ is refused before slot N is looked up");
    check(slot_live(g, v, 0) && slot_live(g, v, 1), "both slots survived every refusal");

    check(denied(write_subscribers(g, v, "/s:subscribers[0]", other, "peer-r")),
          "a replace needs WRITE on the new target too: peer-r may write /sink, not /other");
    check(write_subscribers(g, v, "/s:subscribers[0]", other, "peer-o").has_value(),
          "peer-o has WRITE on both targets, so it replaces the owner's slot 0");
    check(write_subscribers(g, v, "/s:subscribers[0]", clear, "peer-o").has_value(),
          "…and clears it");
    check(write_subscribers(g, v, "/s:subscribers[1]", clear, {}).has_value(),
          "the owner clears peer-o's slot 1");
    check(!slot_live(g, v, 0) && !slot_live(g, v, 1), "both slots are gone");
    check(fails_with(write_subscribers(g, v, "/s:subscribers[7]", sub, "peer-r"),
                     status_t::INVALID_PATH),
          "a replace past the end answers as the slot verb does, for any party with the rights");
}

/** @brief The callback the owner's in-process subscriptions below deliver to; it counts. */
void count_delivery(void* ctx, const tr::graph::value_t&) { ++*static_cast<int*>(ctx); }

/**
 * @brief The issue's acceptance (#2253): the subscriber, the publisher and a third party each
 *        create and clear an edge through the same path, whoever made it; a principal without
 *        READ on the source or WRITE on the target is refused at both; an in-process callback
 *        edge is the owner's alone; and a target that does not exist yet is judged once it does.
 */
void test_any_party_creates_and_clears() {
    std::printf("any party creates and clears A->B with READ on A and WRITE on B (#2253):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const vertex_handle_t a = g.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    const vertex_handle_t b1 = g.register_vertex(path_t("/b1"), role_t::STORED_VALUE);
    const vertex_handle_t b2 = g.register_vertex(path_t("/b2"), role_t::STORED_VALUE);
    const vertex_handle_t b3 = g.register_vertex(path_t("/b3"), role_t::STORED_VALUE);
    const auto rw = bit(acl_right_t::READ) | bit(acl_right_t::WRITE);
    check(g.write(path_t("/a:acl"),
                  make_value(make_acl({{.subject = "subscriber", .mask = rw},
                                       {.subject = "publisher", .mask = rw},
                                       {.subject = "third", .mask = bit(acl_right_t::READ)},
                                       {.subject = "nowrite", .mask = bit(acl_right_t::READ)}})))
              .has_value(),
          "/a grants READ to the subscriber, the publisher, a third party and nowrite");
    for (const char* b : {"/b1:acl", "/b2:acl", "/b3:acl"})
        (void)g.write(
            path_t(b),
            make_value(make_acl({{.subject = "subscriber", .mask = rw},
                                 {.subject = "publisher", .mask = bit(acl_right_t::WRITE)},
                                 {.subject = "third", .mask = bit(acl_right_t::WRITE)},
                                 {.subject = "noread", .mask = bit(acl_right_t::WRITE)}})));
    const std::vector<std::byte> clear = empty_status();

    check(
        write_subscribers(g, a, "/a:subscribers[]", subscriber_to("b1"), "subscriber").has_value(),
        "the subscriber creates /a -> /b1 (slot 0)");
    check(write_subscribers(g, a, "/a:subscribers[]", subscriber_to("b2"), "publisher").has_value(),
          "the publisher creates /a -> /b2 (slot 1)");
    check(write_subscribers(g, a, "/a:subscribers[]", subscriber_to("b3"), "third").has_value(),
          "a third party creates /a -> /b3 (slot 2)");
    check(write_u8(g, a, 9).has_value() && g.read(b1).has_value() && g.read(b2).has_value() &&
              g.read(b3).has_value(),
          "each edge delivers under the subject it was admitted under");

    check(denied(write_subscribers(g, a, "/a:subscribers[]", subscriber_to("b1"), "noread")),
          "no READ on /a: the create is refused");
    check(denied(write_subscribers(g, a, "/a:subscribers[]", subscriber_to("b1"), "nowrite")),
          "no WRITE on /b1: the create is refused");
    check(denied(write_subscribers(g, a, "/a:subscribers[0]", clear, "noread")),
          "no READ on /a: the clear is refused");
    check(denied(write_subscribers(g, a, "/a:subscribers[0]", clear, "nowrite")),
          "no WRITE on /b1: the clear is refused");

    check(write_subscribers(g, a, "/a:subscribers[0]", clear, "third").has_value(),
          "the third party clears the subscriber's edge");
    check(write_subscribers(g, a, "/a:subscribers[1]", clear, "subscriber").has_value(),
          "the subscriber clears the publisher's edge");
    check(write_subscribers(g, a, "/a:subscribers[2]", clear, "publisher").has_value(),
          "the publisher clears the third party's edge");
    check(!slot_live(g, a, 0) && !slot_live(g, a, 1) && !slot_live(g, a, 2),
          "every edge is gone, whoever made it");

    // An in-process callback delivers into the owner's own process: no ACE names it.
    const vertex_handle_t cb = g.register_vertex(path_t("/cb"), role_t::STORED_VALUE);
    int calls = 0;
    const auto cb_sub = g.subscribe(path_t("/cb"), count_delivery, &calls);
    check(cb_sub.has_value(), "the owner subscribes /cb to an in-process callback (slot 0)");
    check(denied(write_subscribers(g, cb, "/cb:subscribers[0]", clear, "subscriber")),
          "a caller with READ and WRITE everywhere cannot clear the owner's callback edge");
    check(write_u8(g, cb, 1).has_value() && calls == 1, "…which still delivers");

    // A target that does not exist yet is the owner's to name (RFC-0021 Amendment 2 rule 3), and
    // the edge is judged on it once it does.
    check(fails_with(write_subscribers(g, a, "/a:subscribers[]", subscriber_to("later"), "third"),
                     status_t::NOT_FOUND),
          "subscribe-before-create: the third party may not subscribe /a -> /later");
    check(write_subscribers(g, a, "/a:subscribers[]", subscriber_to("later"), {}).has_value(),
          "…and the owner may");
    const vertex_handle_t later = g.register_vertex(path_t("/later"), role_t::STORED_VALUE);
    (void)g.write(path_t("/later:acl"),
                  make_value(make_acl({{.subject = "subscriber", .mask = rw}})));
    check(write_u8(g, a, 10).has_value() && g.read(later).has_value(),
          "…once /later exists, the owner's edge delivers into it");
    check(denied(write_subscribers(g, a, "/a:subscribers[0]", clear, "third")),
          "…and a clear is judged on /later now, so the third party cannot clear it");
    check(write_subscribers(g, a, "/a:subscribers[0]", clear, "subscriber").has_value(),
          "…while the subscriber, with WRITE on /later, can");
}

/**
 * @brief A remote target is judged on the connection vertex its edge delivers through
 *        (RFC-0036 Amendment 1), for READ (RFC-0014 Amendment 6), at the create and at a third
 *        party's clear: WRITE there alone admits neither.
 */
void test_remote_target_is_judged_on_its_connection_vertex() {
    std::printf(
        "a remote target is judged by READ on the connection vertex it delivers through:\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    op_resolver_t resolver(g);
    conn_links_t links;
    carry_conn_links(resolver, links);
    const vertex_handle_t conn = g.register_vertex(path_t("/net/l"), role_t::STORED_VALUE);
    links.ok_conn = g.vertex_slot(conn)->index;
    const vertex_handle_t x = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
    (void)g.write(
        path_t("/x:acl"),
        make_value(make_acl({{.subject = "link-ok", .mask = bit(acl_right_t::READ)},
                             {.subject = "link-other", .mask = bit(acl_right_t::READ)}})));
    (void)g.write(path_t("/net/l:acl"),
                  make_value(make_acl({{.subject = "link-ok", .mask = bit(acl_right_t::WRITE)}})));

    std::vector<std::byte> field_body;
    tr::wire::emit_name(field_body, "subscribers");
    const std::byte mode[1] = {std::byte{1}};  // index_mode ELEMENT (append)
    tr::wire::emit_tlv(field_body, type_t::VALUE, opt_t{}, mode);
    std::vector<std::byte> field;
    tr::wire::emit_tlv(field, type_t::FIELD, opt_t{.pl = true}, field_body);
    std::vector<std::byte> sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, {});
    const std::vector<std::byte> fwd =
        b_fwd(fwd_op_t::WRITE, b_path({"x"}), b_path({"ret"}), field, sub);

    const auto refused = resolve_bytes(resolver, fwd, "link-ok");
    const reply_info_t info = reply_info(*refused);
    check(refused.has_value() && info.kind == outcome_t::ERROR && info.code == 0x0050,
          "READ on /x and WRITE alone on its connection vertex: the remote subscribe is 0x0050");
    (void)g.write(path_t("/net/l:acl"),
                  make_value(make_acl({{.subject = "link-ok", .mask = bit(acl_right_t::READ)}})));
    const auto admitted = resolve_bytes(resolver, fwd, "link-ok");
    check(admitted.has_value() && reply_info(*admitted).kind == outcome_t::RESULT,
          "with READ on the connection vertex it is admitted");

    const std::vector<std::byte> clear = empty_status();
    (void)g.write(
        path_t("/net/l:acl"),
        make_value(make_acl({{.subject = "link-other", .mask = bit(acl_right_t::WRITE)}})));
    check(denied(write_subscribers(g, x, "/x:subscribers[0]", clear, "link-other")),
          "a third party with WRITE alone on that connection vertex cannot clear the edge");
    (void)g.write(
        path_t("/net/l:acl"),
        make_value(make_acl({{.subject = "link-other", .mask = bit(acl_right_t::READ)}})));
    check(write_subscribers(g, x, "/x:subscribers[0]", clear, "link-other").has_value(),
          "with READ on it, the third party clears the remote subscriber's edge");
    check(!slot_live(g, x, 0), "…and the edge is gone");

    (void)g.write(
        path_t("/net/l:acl"),
        make_value(make_acl({{.subject = "link-ok", .mask = bit(acl_right_t::READ)},
                             {.subject = "link-other", .mask = bit(acl_right_t::READ)}})));
    const auto again = resolve_bytes(resolver, fwd, "link-ok");
    check(again.has_value() && reply_info(*again).kind == outcome_t::RESULT && slot_live(g, x, 0),
          "the remote subscriber subscribes again");
    check(g.retire(conn).has_value(), "its connection vertex retires");
    check(denied(write_subscribers(g, x, "/x:subscribers[0]", clear, "link-other")),
          "a clear judged on a retired connection vertex is refused");
    check(slot_live(g, x, 0), "…and the edge stays");
}

/** @brief What @ref racing_subject does once, inside a gate's subject lookup. */
struct slot_race_t {
    graph_t* g = nullptr;
    std::optional<vertex_handle_t> v;
    std::string_view who;    /**< @brief The caller whose lookup triggers the race. */
    std::size_t slot = 0;    /**< @brief The slot the owner clears first. */
    bool clear_first = true; /**< @brief Clear @ref slot before subscribing the callback. */
    bool armed = false;
    int fired = 0;
    int calls = 0;      /**< @brief The callback edge's delivery count. */
    int* sink = &calls; /**< @brief The count the next callback the owner subscribes bumps. */
};

/**
 * @brief A subject resolver that, the first time it resolves @ref slot_race_t::who once armed,
 *        has the owner clear slot N and subscribe an in-process callback, which reuses the
 *        lowest cleared slot: the slot changes between a `:subscribers[N]` gate and its verb.
 */
std::expected<void, tr::wire::err_t> racing_subject(void* ctx, std::string_view caller,
                                                    tr::mem::bytes_t& out, std::uint64_t&) {
    auto* r = static_cast<slot_race_t*>(ctx);
    if (r->armed && caller == r->who) {
        r->armed = false;
        if (r->clear_first) {
            const std::string spelled = "/s:subscribers[" + std::to_string(r->slot) + "]";
            (void)write_subscribers(*r->g, *r->v, spelled, empty_status(), {});
        }
        r->fired += r->g->subscribe(path_t("/s"), count_delivery, r->sink).has_value();
    }
    return tr::testing::subject_into(out, caller);
}

/**
 * @brief A `:subscribers[N]` clear or replace lands only on the edge its gate judged
 *        (RFC-0036 Amendment 1): its whole identity is compared under the slot lock, so an edge
 *        the owner put in the slot between the gate and the verb, an in-process callback
 *        included, is left alone; and a slot the gate saw empty is cleared of nothing and
 *        filled only while still empty.
 */
void test_slot_verb_lands_only_on_the_edge_judged() {
    std::printf("a :subscribers[N] verb lands only on the edge its gate judged:\n");
    graph_t g;
    slot_race_t race;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {racing_subject, &race});
    const vertex_handle_t v = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/dst"), role_t::STORED_VALUE);
    race.g = &g;
    race.v = v;
    race.who = "peer-x";
    const auto rw = bit(acl_right_t::READ) | bit(acl_right_t::WRITE);
    (void)g.write(path_t("/s:acl"), make_value(make_acl({{.subject = "peer-a", .mask = rw},
                                                         {.subject = "peer-x", .mask = rw}})));
    (void)g.write(path_t("/dst:acl"), make_value(make_acl({{.subject = "peer-a", .mask = rw},
                                                           {.subject = "peer-x", .mask = rw}})));
    const std::vector<std::byte> clear = empty_status();
    const auto owner_clear = [&](std::size_t n) {
        const std::string spelled = "/s:subscribers[" + std::to_string(n) + "]";
        return write_subscribers(g, v, spelled, clear, {}).has_value();
    };
    const auto callback_delivers = [&] {
        const int before = race.calls;
        return write_u8(g, v, 1).has_value() && race.calls == before + 1;
    };

    // A slot holding peer-a's edge, reused by the owner's callback mid-verb.
    check(write_subscribers(g, v, "/s:subscribers[]", subscriber_to("dst"), "peer-a").has_value(),
          "peer-a creates /s -> /dst in slot 0");
    race.armed = true;
    check(write_subscribers(g, v, "/s:subscribers[0]", clear, "peer-x").has_value(),
          "peer-x's clear of slot 0 answers OK...");
    check(race.fired == 1, "the owner's clear and callback ran inside peer-x's gate");
    check(callback_delivers(), "...and leaves the owner's callback that reused slot 0 in place");
    check(owner_clear(0), "the owner clears its callback");
    check(write_subscribers(g, v, "/s:subscribers[]", subscriber_to("dst"), "peer-a").has_value(),
          "peer-a creates /s -> /dst in slot 0 again");
    race.armed = true;
    check(denied(write_subscribers(g, v, "/s:subscribers[0]", subscriber_to("dst"), "peer-x")),
          "peer-x's replace of slot 0 is refused once the slot changed under it...");
    check(race.fired == 2 && callback_delivers(), "...and the owner's callback stays in slot 0");

    // An owner-made local edge has no cold half, as the callback has none: the whole identity
    // is what tells them apart.
    check(owner_clear(0) && g.subscribe(path_t("/s"), path_t("/dst")).has_value(),
          "the owner replaces its callback with a local edge /s -> /dst in slot 0");
    race.armed = true;
    check(write_subscribers(g, v, "/s:subscribers[0]", clear, "peer-x").has_value(),
          "peer-x's clear of the owner's local edge answers OK...");
    check(race.fired == 3 && callback_delivers(),
          "...and leaves the owner's callback that replaced it in place");
    check(owner_clear(0) && g.subscribe(path_t("/s"), path_t("/dst")).has_value(),
          "the owner puts the local edge back in slot 0");
    race.armed = true;
    check(denied(write_subscribers(g, v, "/s:subscribers[0]", subscriber_to("dst"), "peer-x")),
          "peer-x's replace of the owner's local edge is refused once a callback replaced it...");
    check(race.fired == 4 && callback_delivers(), "...and the callback stays in slot 0");

    // A slot the gate saw cleared, filled by the owner's callback mid-verb.
    check(write_subscribers(g, v, "/s:subscribers[]", subscriber_to("dst"), "peer-a").has_value() &&
              owner_clear(1),
          "slot 1 exists and is cleared");
    int calls_1 = 0;
    race.sink = &calls_1;  // slot 0 keeps the first callback; slot 1's counts apart
    const auto slot_1_delivers = [&] {
        const int before = calls_1;
        return write_u8(g, v, 1).has_value() && calls_1 == before + 1;
    };
    race.clear_first = false;
    race.armed = true;
    check(write_subscribers(g, v, "/s:subscribers[1]", clear, "peer-x").has_value(),
          "peer-x's clear of slot 1, seen empty, answers OK...");
    check(race.fired == 5 && slot_1_delivers(), "...and clears nothing put there since");
    check(owner_clear(1), "the owner clears slot 1 again");
    race.armed = true;
    check(denied(write_subscribers(g, v, "/s:subscribers[1]", subscriber_to("dst"), "peer-x")),
          "peer-x's replace of slot 1, seen empty, is refused once something filled it...");
    check(race.fired == 6 && slot_1_delivers(), "...and the owner's callback stays in slot 1");
    check(owner_clear(1) &&
              write_subscribers(g, v, "/s:subscribers[1]", subscriber_to("dst"), "peer-x")
                  .has_value(),
          "with no race, peer-x fills the cleared slot 1");
}

/**
 * @brief A replace needs WRITE on the target it displaces as well as on the one it installs
 *        (RFC-0036 Amendment 1): WRITE on the new target alone is refused.
 */
void test_replace_needs_write_on_both_targets() {
    std::printf("a :subscribers[N] replace needs WRITE on both targets:\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const vertex_handle_t v = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/old"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/new"), role_t::STORED_VALUE);
    const auto rw = bit(acl_right_t::READ) | bit(acl_right_t::WRITE);
    (void)g.write(path_t("/s:acl"), make_value(make_acl({{.subject = "peer-a", .mask = rw},
                                                         {.subject = "peer-x", .mask = rw}})));
    (void)g.write(path_t("/old:acl"), make_value(make_acl({{.subject = "peer-a", .mask = rw}})));
    (void)g.write(path_t("/new:acl"), make_value(make_acl({{.subject = "peer-a", .mask = rw},
                                                           {.subject = "peer-x", .mask = rw}})));
    check(write_subscribers(g, v, "/s:subscribers[]", subscriber_to("old"), "peer-a").has_value(),
          "peer-a creates /s -> /old in slot 0");
    check(denied(write_subscribers(g, v, "/s:subscribers[0]", subscriber_to("new"), "peer-x")),
          "WRITE on /new but not on the displaced /old: the replace is refused");
    check(slot_live(g, v, 0), "...and slot 0 still holds /s -> /old");
    check(write_subscribers(g, v, "/s:subscribers[0]", subscriber_to("new"), "peer-a").has_value(),
          "with WRITE on both, peer-a replaces it");
}

/** @brief The last subscription event an observer saw, copied out of the callback. */
struct seen_event_t {
    int removed = 0;
    std::string link;
};

void record_removal(void* ctx, const tr::graph::sub_event_t& e) {
    auto* seen = static_cast<seen_event_t*>(ctx);
    if (e.kind != tr::graph::sub_event_t::kind_t::REMOVED) return;
    ++seen->removed;
    seen->link = std::string(e.link);
}

/**
 * @brief A third party's clear is reported as a removal attributed to the party that cleared it
 *        (RFC-0036 Amendment 1), not to the subject the edge was admitted under.
 */
void test_third_party_clear_is_reported_under_the_clearer() {
    std::printf("a third party's clear reports REMOVED under the clearer:\n");
    graph_t g;
    seen_event_t seen;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    g.set_hook(&tr::graph::graph_hooks_t::subscription_observer, {record_removal, &seen});
    const vertex_handle_t v = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/dst"), role_t::STORED_VALUE);
    const auto rw = bit(acl_right_t::READ) | bit(acl_right_t::WRITE);
    (void)g.write(path_t("/s:acl"), make_value(make_acl({{.subject = "peer-a", .mask = rw},
                                                         {.subject = "peer-x", .mask = rw}})));
    (void)g.write(path_t("/dst:acl"), make_value(make_acl({{.subject = "peer-a", .mask = rw},
                                                           {.subject = "peer-x", .mask = rw}})));
    check(write_subscribers(g, v, "/s:subscribers[]", subscriber_to("dst"), "peer-a").has_value(),
          "peer-a creates /s -> /dst");
    check(write_subscribers(g, v, "/s:subscribers[0]", empty_status(), "peer-x").has_value(),
          "peer-x clears it");
    check(seen.removed == 1 && seen.link == "peer-x",
          "the observer sees one REMOVED, attributed to peer-x");
}

/**
 * @brief RFC-0036 §3.3 holds with no resolver installed (§12 Q2): a remote `:acl` write is
 *        refused. The `:subscribers` gate does not (Amendment 1): every caller has READ and
 *        WRITE, so any peer clears any slot, the owner's included, except an in-process callback.
 */
void test_owner_rules_hold_without_a_resolver() {
    std::printf(
        "with no resolver installed, :acl stays the owner's and :subscribers is open "
        "(RFC-0036 §12 Q2, Amendment 1):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink2"), role_t::STORED_VALUE);
    const std::vector<std::byte> acl =
        make_acl({{.subject = "peer-a", .mask = bit(acl_right_t::READ)}});
    check(denied(g.write(v, path_t::parse("/s:acl")->field(), make_value(acl), "link-a")),
          "a remote :acl write is refused on a node with no resolver");
    check(!acl_readback(g, path_t("/s:acl")).has_value(), "…and nothing was stored");
    check(g.write(path_t("/s:acl"), make_value(acl)).has_value(), "the owner writes :acl");

    const std::vector<std::byte> sub = subscriber_to("sink");
    const std::vector<std::byte> clear = empty_status();
    check(write_subscribers(g, v, "/s:subscribers[]", sub, {}).has_value(),
          "the owner wires slot 0");
    check(write_subscribers(g, v, "/s:subscribers[]", subscriber_to("sink2"), "link-a").has_value(),
          "link-a appends slot 1");
    check(write_subscribers(g, v, "/s:subscribers[1]", clear, "link-b").has_value(),
          "link-b clears link-a's slot: who made it plays no part");
    check(write_subscribers(g, v, "/s:subscribers[0]", clear, "link-a").has_value(),
          "link-a clears the owner's slot");

    const vertex_handle_t cb = g.register_vertex(path_t("/cb"), role_t::STORED_VALUE);
    int calls = 0;
    check(g.subscribe(path_t("/cb"), count_delivery, &calls).has_value(),
          "the owner subscribes /cb to an in-process callback");
    check(denied(write_subscribers(g, cb, "/cb:subscribers[0]", clear, "link-a")),
          "an in-process callback edge stays the owner's alone, resolver or not");
}

/**
 * @brief RFC-0036 §3.1: an ACE with a bit outside READ|WRITE is refused at install with
 *        TYPE_MISMATCH, the six retired rights and the reserved range alike; a mask of 0 stays
 *        legal.
 */
void test_retired_bits_are_refused_at_install() {
    std::printf("a mask bit outside READ|WRITE is refused at install (RFC-0036 §3.1):\n");
    graph_t g;
    (void)g.register_vertex(path_t("/r"), role_t::STORED_VALUE);
    for (const std::uint32_t mask :
         {0x04U, 0x08U, 0x10U, 0x20U, 0x40U, 0x80U, 0x100U, 0x80000000U, 0x07U}) {
        const auto r =
            g.write(path_t("/r:acl"), make_value(make_acl({{.subject = "peer-a", .mask = 0x03},
                                                           {.subject = "peer-b", .mask = mask}})));
        check(fails_with(r, status_t::TYPE_MISMATCH), "a retired or reserved bit is refused");
    }
    check(!acl_readback(g, path_t("/r:acl")).has_value(), "…and nothing was stored");
    check(g.write(path_t("/r:acl"), make_value(make_acl({{.subject = "peer-a", .mask = 0x03},
                                                         {.subject = "peer-b", .mask = 0}})))
              .has_value(),
          "READ|WRITE and an empty mask install");

    // The two shared vectors (RFC-0036 §6), through the same `:acl` door: the retired bit is
    // refused on its own, and the repaired duplicate-key vector is still refused for its one
    // fault, with no retired bit left in it to refuse it for.
    for (const char* name : {"acl/ace-retired-bit", "acl/ace-duplicate-key"}) {
        const std::vector<std::byte> vec = tr::testing::vector_bytes(name);
        check(!vec.empty(), "the shared vector loads");
        graph_t h;
        (void)h.register_vertex(path_t("/r"), role_t::STORED_VALUE);
        check(fails_with(h.write(path_t("/r:acl"), make_value(vec)), status_t::TYPE_MISMATCH),
              "the shared vector is refused at install");
        check(!acl_readback(h, path_t("/r:acl")).has_value(), "…and nothing was stored");
    }
}

}  // namespace

int main() {
    test_storage_roundtrip();
    test_outer_acl_shape();
    test_subset_rejections();
    test_open_by_default();
    test_gated_ops();
    test_await_is_gated_as_a_subscription();
    test_await_ends_when_its_read_is_revoked();
    test_flat_knob_surface_is_withdrawn();
    test_denied_caller_disclosure_parity();
    test_acl_and_schema_are_addressed_whole();
    test_expiry();
    test_inheritance();
    test_two_acl_fan_in();
    test_remote_path();
    test_gates_no_test_defended();
    test_resolver_deny_arm_is_denied_at_every_gate();
    test_deny_arm_stops_remote_fan_in();
    test_empty_caller_is_trusted_without_the_resolver();
    test_reserved_wildcard_subject_is_refused();
    test_subscribers_slot_gate_is_the_same_for_every_party();
    test_any_party_creates_and_clears();
    test_remote_target_is_judged_on_its_connection_vertex();
    test_slot_verb_lands_only_on_the_edge_judged();
    test_replace_needs_write_on_both_targets();
    test_third_party_clear_is_reported_under_the_clearer();
    test_owner_rules_hold_without_a_resolver();
    test_retired_bits_are_refused_at_install();
    return tr::testing::summary("acl");
}
