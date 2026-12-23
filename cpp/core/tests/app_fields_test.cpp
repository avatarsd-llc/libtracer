/**
 * @file
 * @brief RFC-0010 owner app fields: the field descriptor table, `:settings.app.*`
 *        read/write gating, the two-part `:schema`, container reads, the owner apply
 *        seam, and the announce-write convention (§C — a field write never wakes
 *        `await` and never propagates).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Mirrors the RFC's conformance-vector sketches 1–7 as host tests (the declaration
 * surface is a local host API, so the behavior pairs — owner vs caller-attributed —
 * are exercised through graph_t directly; the remote FWD terminus reaches the same
 * field_write/read doors with the inbound link as the caller, covered by acl_test's
 * remote-path pattern).
 */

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
#include <utility>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_await.hpp"
#include "test_history.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::acl_right_t;
using tr::graph::app_access_t;
using tr::graph::app_field_t;
using tr::graph::graph_t;
using tr::graph::handlers_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::view::rope_t;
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

/** @brief A VALUE TLV over @p payload bytes — the shape an app-field write carries. */
std::vector<std::byte> value_tlv(std::string_view payload) {
    std::vector<std::byte> out;
    const std::vector<std::byte> p = as_bytes(payload);
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, p);
    return out;
}

/** @brief A rope, whether held directly or behind a @ref tr::graph::value_ref_t. */
inline rope_t deref_rope(const rope_t& r) { return r; }
/** @brief Overload for the reference form a value read returns. */
inline rope_t deref_rope(const tr::graph::value_ref_t& r) { return r->rope(); }

/**
 * @brief Flatten a read result and compare against the exact expected bytes.
 *
 * Generic over the result's value type because the two read surfaces now differ: a value read
 * hands back a `value_ref_t` (a reference to the PUBLISHED value), while a `:field` read is
 * rope-valued because it composes one. Both dereference to a rope, so the helper only needs
 * `*` — spelling the parameter concretely would force every caller to pick a surface.
 */
template <class T>
bool reads_back(const tr::graph::result_t<T>& r, std::span<const std::byte> expect) {
    if (!r) return false;
    const tr::view::view_t flat = deref_rope(*r).flatten();
    const std::span<const std::byte> got = flat.bytes();
    return got.size() == expect.size() && std::equal(got.begin(), got.end(), expect.begin());
}

template <class T>
bool fails_with(const tr::graph::result_t<T>& r, status_t s) {
    return !r.has_value() && r.error() == s;
}
bool fails_with(const tr::graph::result_t<void>& r, status_t s) {
    return !r.has_value() && r.error() == s;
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

constexpr std::uint32_t bit(acl_right_t r) { return static_cast<std::uint32_t>(r); }

/** @brief An ALLOW ACE list granting @p mask to @p subject, encoded as `:acl` bytes. */
std::vector<std::byte> allow_acl(std::string_view subject, std::uint32_t mask) {
    const std::vector<tr::graph::ace_t> aces{
        tr::graph::ace_t{.subject = tr::graph::subject_of(subject), .access_mask = mask}};
    return tr::graph::encode_acl(aces);
}

/** @brief The §B.1 descriptor-record members for tests: `NAME "dtype" NAME <tag>`. */
std::vector<std::byte> dtype_desc(std::string_view tag) {
    std::vector<std::byte> out;
    tr::wire::emit_name(out, "dtype");
    tr::wire::emit_name(out, tag);
    return out;
}

/** @brief Decoded child at @p idx is a NAME with payload @p text. */
bool name_at(const tlv_t& parent, std::size_t idx, std::string_view text) {
    if (idx >= parent.children.size()) return false;
    const tlv_t& c = parent.children[idx];
    return c.type == type_t::NAME && tr::detail::as_string_view(c.payload) == text;
}

/** @brief A decoded read result that OWNS its bytes — `tlv_t` payloads are spans into
 *         the decoded buffer, so the buffer must outlive every structural assertion
 *         (a move keeps the vector's heap block, so returning by value is safe). */
struct decoded_t {
    std::vector<std::byte> bytes; /**< @brief The flattened TLV (owning copy). */
    tlv_t tlv;                    /**< @brief Decoded structure; spans point into @ref bytes. */
};

/** @brief Flatten + decode a read result into an owning @ref decoded_t (nullopt on failure). */
template <class T>
std::optional<decoded_t> decode_read(const tr::graph::result_t<T>& r) {
    if (!r) return std::nullopt;
    const tr::view::view_t flat = deref_rope(*r).flatten();
    std::optional<decoded_t> out(std::in_place);
    const std::span<const std::byte> b = flat.bytes();
    out->bytes.assign(b.begin(), b.end());
    const auto dec = tr::wire::decode(out->bytes);
    if (!dec) return std::nullopt;
    out->tlv = *dec;
    return out;
}

// ---------------------------------------------------------------------------
// RFC-0010 sketch 1 — declare + read + write, initial value, verbatim bytes.
void test_declare_read_write() {
    std::printf("declare / read / write (RFC-0010 sketch 1):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/ctrl/pid"), role_t::STORED_VALUE);

    const std::vector<std::byte> initial = value_tlv("kp0");
    const std::vector<std::byte> f32 = dtype_desc("f32");
    std::vector<app_field_t> table;
    table.push_back(
        app_field_t{.name = "kp", .access = app_access_t::RW, .descriptor = f32, .value = initial});
    (void)g.set_policy(v, {.app_fields = std::move(table)});

    check(reads_back(g.read(path_t("/ctrl/pid:settings.app.kp")), initial),
          "initial value reads back verbatim");

    const std::vector<std::byte> updated = value_tlv("kp1");
    check(g.write(path_t("/ctrl/pid:settings.app.kp"), make_value(updated)).has_value(),
          "owner (local) write to the declared field succeeds");
    check(reads_back(g.read(path_t("/ctrl/pid:settings.app.kp")), updated),
          "written bytes read back verbatim");

    // The handle+field form (the FWD-terminus door) serves the identical bytes.
    const path_t p("/ctrl/pid:settings.app.kp");
    check(reads_back(g.read(v, p.field()), updated), "handle-form field read: same bytes");
}

// ---------------------------------------------------------------------------
// RFC-0010 sketch 2 — undeclared stays ENOTTY, before and after the table lands.
void test_undeclared_enotty() {
    std::printf("undeclared stays ENOTTY (RFC-0010 sketch 2):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/dev/x"), role_t::STORED_VALUE);
    (void)v;
    const std::vector<std::byte> val = value_tlv("v");

    check(fails_with(g.write(path_t("/dev/x:settings.app.kp"), make_value(val)),
                     status_t::SCHEMA_NOT_FOUND),
          "app-field write before any table: SCHEMA_NOT_FOUND");
    check(fails_with(g.read(path_t("/dev/x:settings.app.kp")), status_t::SCHEMA_NOT_FOUND),
          "app-field read before any table: SCHEMA_NOT_FOUND");

    std::vector<app_field_t> table;
    table.push_back(app_field_t{.name = "kp", .access = app_access_t::RW});
    (void)g.set_policy(v, {.app_fields = std::move(table)});

    check(fails_with(g.write(path_t("/dev/x:settings.app.undeclared"), make_value(val)),
                     status_t::SCHEMA_NOT_FOUND),
          "undeclared sibling after install: SCHEMA_NOT_FOUND (the table opens only its names)");
    check(fails_with(g.read(path_t("/dev/x:settings.app.undeclared")), status_t::SCHEMA_NOT_FOUND),
          "undeclared sibling read: SCHEMA_NOT_FOUND");
    check(fails_with(g.write(path_t("/dev/x:frobnicate"), make_value(val)),
                     status_t::SCHEMA_NOT_FOUND),
          "bare unknown field unchanged: SCHEMA_NOT_FOUND");
    check(fails_with(g.write(path_t("/dev/x:settings.nope"), make_value(val)),
                     status_t::SCHEMA_NOT_FOUND),
          "unknown protocol knob unchanged: SCHEMA_NOT_FOUND");
    check(fails_with(g.write(path_t("/dev/x:settings.app"), make_value(val)),
                     status_t::SCHEMA_NOT_FOUND),
          "bare :settings.app container write has no surface");
}

// ---------------------------------------------------------------------------
/**
 * @brief The `:`-field set is CLOSED, and these are its members (#583).
 *
 * Three documents — one of them normative — taught `<vertex>:status` and per-transport
 * `:stats` as real facets for three months. Neither was ever implemented. Nothing caught it
 * because nothing asserted the field set by NAME: the cases above test one *generic* unknown
 * field (`:frobnicate`), which passes whether the set has six members or eight.
 *
 * So this pins both directions of the closed set positively, and pins the two phantoms
 * negatively. If `:status` or `:stats` ever land, this test is the thing that has to change,
 * which is exactly the notice the docs did not get.
 */
void test_field_set_is_closed() {
    std::printf("the `:`-field set is closed (#583):\n");
    graph_t g;
    const auto v = g.register_vertex(path_t("/dev/closed"), role_t::STORED_VALUE);
    const std::vector<std::byte> val = {std::byte{0x01}};
    (void)g.write(v, make_value(val));

    // The phantoms. Both spellings appeared in reference/05 (normative), reference/04,
    // reference/14, RFC-0004 §A and ADR-0027's worked example.
    for (const char* phantom : {"/dev/closed:status", "/dev/closed:stats"}) {
        check(fails_with(g.read(path_t(phantom)), status_t::SCHEMA_NOT_FOUND),
              std::string("read ") + phantom + " -> SCHEMA_NOT_FOUND (never implemented)");
        check(fails_with(g.write(path_t(phantom), make_value(val)), status_t::SCHEMA_NOT_FOUND),
              std::string("write ") + phantom + " -> SCHEMA_NOT_FOUND");
    }

    // The positive namespace. Pinned per SPELLING, because "is `x` in the field set" is not a
    // yes/no question: a recognised name still answers SCHEMA_NOT_FOUND for a spelling it does
    // not accept, and NOT_FOUND when the facet is simply empty. Writing this test is what
    // caught the first draft of the #583 erratum claiming a flat list of six readable names.
    check(g.read(path_t("/dev/closed:children")).has_value(), ":children reads");
    check(g.read(path_t("/dev/closed:schema")).has_value(), ":schema reads");
    check(g.read(path_t("/dev/closed:settings")).has_value(), ":settings reads");
    // Recognised, and NOT_FOUND rather than SCHEMA_NOT_FOUND is the proof of that: this vertex
    // has no ACEs and no subscriber in slot 0, but the dispatcher knows both names.
    check(fails_with(g.read(path_t("/dev/closed:acl")), status_t::NOT_FOUND),
          ":acl is recognised and empty -> NOT_FOUND, not SCHEMA_NOT_FOUND");
    check(fails_with(g.read(path_t("/dev/closed:subscribers[0]")), status_t::NOT_FOUND),
          ":subscribers[0] is recognised and empty -> NOT_FOUND");
    // BARE `:subscribers` is not a spelling the read side accepts — an index is required.
    check(fails_with(g.read(path_t("/dev/closed:subscribers")), status_t::SCHEMA_NOT_FOUND),
          "bare :subscribers is NOT readable — `[N]` is required");
    // `:identity` is in the namespace but ABSENT until a keypair is installed, deliberately:
    // RFC-0011 C.3 rejected an empty record because it would fabricate an "identity exists but
    // is vacant" state. So it answers SCHEMA_NOT_FOUND with no keypair and reads once there is
    // one — which is the only way to tell it apart from a phantom.
    check(fails_with(g.read(path_t("/dev/closed:identity")), status_t::SCHEMA_NOT_FOUND),
          ":identity with no keypair -> SCHEMA_NOT_FOUND (absent, not empty)");
    const std::vector<std::byte> key(32, std::byte{0xA5});
    check(g.set_identity(1, key).has_value(), "install a node identity");
    check(g.read(path_t("/dev/closed:identity")).has_value(),
          ":identity reads once installed — so it IS in the namespace, unlike :status/:stats");
    check(fails_with(g.read(path_t("/dev/closed:status")), status_t::SCHEMA_NOT_FOUND),
          ":status is still absent — it is not in the namespace at all");
}

// ---------------------------------------------------------------------------
// RFC-0010 sketch 3 — access gating: ro / rw / wo, remote vs owner, gate order.
void test_gating() {
    std::printf("access gating (RFC-0010 sketch 3):\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const vertex_handle_t v = g.register_vertex(path_t("/dev/y"), role_t::STORED_VALUE);

    std::vector<app_field_t> table;
    table.push_back(app_field_t{.name = "label", .access = app_access_t::RO});
    table.push_back(app_field_t{.name = "kp", .access = app_access_t::RW});
    table.push_back(app_field_t{.name = "secret", .access = app_access_t::WO});
    (void)g.set_policy(v, {.app_fields = std::move(table)});

    const path_t p_label("/dev/y:settings.app.label");
    const path_t p_kp("/dev/y:settings.app.kp");
    const path_t p_secret("/dev/y:settings.app.secret");
    const std::vector<std::byte> val = value_tlv("v");

    // ro: the remote write has NO surface. The vertex is ACL-open here, so the caller is
    // ADMITTED and gets the honest ENOTTY; per the RFC-0010 §A erratum (2026-08-12, #435)
    // the answer is settled BELOW the WRITE gate, so a caller the ACL denies would get
    // PERMISSION_DENIED instead (owner-name existence never leaks — acl_test's
    // test_denied_caller_disclosure_parity pins that half).
    check(fails_with(g.write(v, p_label.field(), make_value(val), "linkA"),
                     status_t::SCHEMA_NOT_FOUND),
          "remote write to ro field: SCHEMA_NOT_FOUND for an admitted caller");
    check(g.write(v, p_label.field(), make_value(val), {}).has_value(),
          "owner write to ro field succeeds (ro constrains remote callers only)");

    // rw under an ACL: linkA holds WRITE+READ, linkB holds nothing.
    check(g.write(path_t("/dev/y:acl"),
                  make_value(allow_acl("linkA", bit(acl_right_t::READ) | bit(acl_right_t::WRITE))))
              .has_value(),
          ":acl granting linkA READ|WRITE lands");
    check(
        fails_with(g.write(v, p_kp.field(), make_value(val), "linkB"), status_t::PERMISSION_DENIED),
        "remote rw write without the WRITE right: PERMISSION_DENIED (the ACL gate)");
    check(g.write(v, p_kp.field(), make_value(val), "linkA").has_value(),
          "remote rw write with the WRITE right succeeds");
    check(reads_back(g.read(v, p_kp.field(), "linkA"), val),
          "remote read of the rw field serves the written bytes");

    // wo: writable remotely (with the right), but no read surface anywhere.
    check(g.write(v, p_secret.field(), make_value(val), "linkA").has_value(),
          "remote wo write with the WRITE right succeeds");
    check(fails_with(g.read(v, p_secret.field(), "linkA"), status_t::SCHEMA_NOT_FOUND),
          "remote wo read: SCHEMA_NOT_FOUND (the secret never mirrors back)");
    check(fails_with(g.read(p_secret), status_t::SCHEMA_NOT_FOUND),
          "local wo read: SCHEMA_NOT_FOUND (no read surface, unqualified)");
}

// ---------------------------------------------------------------------------
// RFC-0010 sketch 4 — the two-part :schema; no table => today's shape.
void test_schema_merge() {
    std::printf(":schema merge (RFC-0010 sketch 4):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/dev/z"), role_t::STORED_VALUE);

    const std::optional<decoded_t> before = decode_read(g.read(path_t("/dev/z:schema")));
    check(before.has_value() && before->tlv.type == type_t::POINT &&
              before->tlv.children.size() == 2 && name_at(before->tlv, 0, "z") &&
              before->tlv.children[1].type == type_t::SETTINGS,
          "no table: POINT{NAME, SETTINGS} — today's synthesized shape, no app member");

    const std::vector<std::byte> f32 = dtype_desc("f32");
    std::vector<app_field_t> table;
    table.push_back(app_field_t{.name = "kp", .access = app_access_t::RW, .descriptor = f32});
    table.push_back(app_field_t{.name = "secret", .access = app_access_t::WO});
    (void)g.set_policy(v, {.app_fields = std::move(table)});

    const std::optional<decoded_t> after = decode_read(g.read(path_t("/dev/z:schema")));
    check(after.has_value() && after->tlv.children.size() == 4,
          "with table: two more members (NAME \"app\" + SETTINGS)");
    if (!after || after->tlv.children.size() != 4) return;
    // The synthesized protocol part is byte-stable: same first two members as before.
    check(after->tlv.children[1].type == type_t::SETTINGS &&
              tr::wire::encode(after->tlv.children[1]) == tr::wire::encode(before->tlv.children[1]),
          "protocol part unchanged by the owner part (precedence by position)");
    check(name_at(after->tlv, 2, "app") && after->tlv.children[3].type == type_t::SETTINGS,
          "owner part: NAME \"app\" then SETTINGS");
    const tlv_t& app = after->tlv.children[3];
    // app = { NAME "kp" SETTINGS{...}, NAME "secret" SETTINGS{...} } — install order.
    check(app.children.size() == 4 && name_at(app, 0, "kp") &&
              app.children[1].type == type_t::SETTINGS && name_at(app, 2, "secret"),
          "one NAME+SETTINGS descriptor pair per declared field, install order");
    if (app.children.size() != 4) return;
    const tlv_t& kp_desc = app.children[1];
    // Leading runtime-projected access, then the owner descriptor bytes verbatim.
    check(kp_desc.children.size() == 4 && name_at(kp_desc, 0, "access") &&
              kp_desc.children[1].type == type_t::VALUE &&
              tr::detail::as_string_view(kp_desc.children[1].payload) == "rw" &&
              name_at(kp_desc, 2, "dtype") && name_at(kp_desc, 3, "f32"),
          "descriptor: runtime-projected access=rw, then owner bytes verbatim");
    const tlv_t& secret_desc = app.children[3];
    check(secret_desc.children.size() == 2 && name_at(secret_desc, 0, "access") &&
              tr::detail::as_string_view(secret_desc.children[1].payload) == "wo",
          "wo field is DESCRIBED in :schema (only its value has no read surface)");

    // Uninstall (empty table) restores today's shape byte-for-byte.
    (void)g.set_policy(v, {.app_fields = tr::graph::app_fields_decl_t{}});
    const std::optional<decoded_t> cleared = decode_read(g.read(path_t("/dev/z:schema")));
    check(cleared.has_value() && tr::wire::encode(cleared->tlv) == tr::wire::encode(before->tlv),
          "empty table uninstalls: schema byte-identical to the pre-install read");
}

// ---------------------------------------------------------------------------
// RFC-0010 sketch 5 / §C — a field write is silent; the owner announce delivers.
void test_announce_flow() {
    std::printf("announce-write convention (RFC-0010 sketch 5, §C):\n");
    graph_t g;
    const vertex_handle_t unit = g.register_vertex(path_t("/unit"), role_t::STORED_VALUE);
    (void)unit;
    const vertex_handle_t temp = g.register_vertex(path_t("/unit/temp"), role_t::STORED_VALUE);

    std::vector<app_field_t> table;
    table.push_back(app_field_t{.name = "offset", .access = app_access_t::RW});
    (void)g.set_policy(temp, {.app_fields = std::move(table)});

    int deliveries = 0;
    check(g.subscribe(
               path_t("/unit"),
               [](void* ctx, const tr::graph::value_t&) { ++*static_cast<int*>(ctx); }, &deliveries)
              .has_value(),
          "subtree subscriber above the vertex lands");

    const path_t p("/unit/temp:settings.app.offset");
    [[maybe_unused]] const std::uint64_t walks0 = g.ancestor_walks();
    check(g.write(temp, p.field(), make_value(value_tlv("42")), "linkA").has_value(),
          "caller-attributed app-field write lands (ACL open)");
    check(deliveries == 0, "the field write delivered NOTHING (no propagation)");
    if constexpr (tr::graph::kInstrumentCounters)
        check(g.ancestor_walks() == walks0, "the field write never walked ancestors");
    check(fails_with(tr::testing::await_within(g, temp, std::chrono::milliseconds(30)),
                     status_t::TIMEOUT),
          "await did not wake on the field write (a field write wakes no `await`)");

    // The owner applies the change and announces with an ordinary data write (§C).
    check(g.write(temp, rope_t{make_value(value_tlv("announced"))}).has_value(),
          "owner announce write lands");
    check(deliveries == 1, "subscriber received exactly ONE ordinary delivery (the announce)");
    check(reads_back(g.read(p), value_tlv("42")),
          "re-read of the app field after the announce shows the written value");
}

// ---------------------------------------------------------------------------
// RFC-0010 sketch 6 / §D — fields ride the vertex: no vertices, no edges minted.
void test_storage_shape() {
    std::printf("storage shape (RFC-0010 sketch 6, §D):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/dev/n"), role_t::STORED_VALUE);

    // The fields view these until the install copies them (#2288).
    const std::vector<std::byte> u32 = dtype_desc("u32");
    std::vector<std::string> names;
    for (int i = 0; i < 16; ++i) names.push_back("f" + std::to_string(i));
    std::vector<app_field_t> table;
    for (const std::string& n : names)
        table.push_back(app_field_t{.name = n, .access = app_access_t::RW, .descriptor = u32});
    (void)g.set_policy(v, {.app_fields = std::move(table)});
    bool all_writes_ok = true;
    for (int i = 0; i < 16; ++i) {
        const path_t p("/dev/n:settings.app.f" + std::to_string(i));
        all_writes_ok = all_writes_ok && g.write(p, make_value(value_tlv("x"))).has_value();
    }
    check(all_writes_ok, "all 16 declared fields are writable");

    const std::optional<decoded_t> members = decode_read(g.read(path_t("/dev/n:children")));
    check(members.has_value() && members->tlv.children.empty(),
          "declaring+writing 16 fields minted NO child vertices (member listing empty)");
    check(!g.find(path_t("/dev/n/f0").key()).has_value(),
          "an app field name is not an addressable vertex");
    check(tr::testing::read_subscribers(g, v).has_value() &&
              tr::testing::read_subscribers(g, v)->empty(),
          "no subscriber slots appeared");
}

// ---------------------------------------------------------------------------
// RFC-0010 sketch 7 — container reads: :settings (the app record alone, since RFC-0022
// §4 emptied the core knob namespace) and :settings.app.
void test_container_reads() {
    std::printf("container reads (RFC-0010 sketch 7):\n");
    graph_t g;
    const vertex_handle_t bare = g.register_vertex(path_t("/dev/bare"), role_t::STORED_VALUE);
    (void)bare;
    const vertex_handle_t v = g.register_vertex(path_t("/dev/c"), role_t::STORED_VALUE);

    check(fails_with(g.read(path_t("/dev/bare:settings.app")), status_t::SCHEMA_NOT_FOUND),
          ":settings.app on a table-less vertex stays closed (SCHEMA_NOT_FOUND)");
    const std::optional<decoded_t> bare_settings =
        decode_read(g.read(path_t("/dev/bare:settings")));
    check(bare_settings.has_value() && bare_settings->tlv.type == type_t::SETTINGS &&
              bare_settings->tlv.children.empty(),
          ":settings on a table-less vertex: an EMPTY container (RFC-0022 §4) — present, "
          "not absent, and carrying no knobs");

    const std::vector<std::byte> w = value_tlv("w");
    const std::vector<std::byte> s = value_tlv("s");
    std::vector<app_field_t> table;
    table.push_back(app_field_t{.name = "written", .access = app_access_t::RW, .value = w});
    table.push_back(app_field_t{.name = "unwritten", .access = app_access_t::RW});
    table.push_back(app_field_t{.name = "secret", .access = app_access_t::WO, .value = s});
    (void)g.set_policy(v, {.app_fields = std::move(table)});

    const std::optional<decoded_t> app = decode_read(g.read(path_t("/dev/c:settings.app")));
    check(app.has_value() && app->tlv.type == type_t::SETTINGS && app->tlv.children.size() == 2 &&
              name_at(app->tlv, 0, "written") && app->tlv.children[1].type == type_t::VALUE,
          ":settings.app: the written rw field only — unset omitted, wo never mirrored");

    check(fails_with(g.read(path_t("/dev/c:settings.app.unwritten")), status_t::NOT_FOUND),
          "a declared-but-unset field reads NOT_FOUND (distinct from SCHEMA_NOT_FOUND)");

    const std::optional<decoded_t> full = decode_read(g.read(path_t("/dev/c:settings")));
    check(full.has_value() && full->tlv.children.size() == 2 && name_at(full->tlv, 0, "app") &&
              full->tlv.children[1].type == type_t::SETTINGS &&
              full->tlv.children[1].children.size() == 2,
          ":settings: `SETTINGS{ NAME \"app\" SETTINGS{…} }` — the container keeps its shape "
          "and the single-traversal contract, with nothing ahead of the app record");
}

// ---------------------------------------------------------------------------
// §A.3 — the owner apply seam fires with the key and the written TLV, post-store.
void test_apply_seam() {
    std::printf("owner apply seam (RFC-0010 §A.3):\n");
    graph_t g;

    struct seen_t {
        std::string name;
        std::vector<std::byte> bytes;
        int fired = 0;
    } seen;
    handlers_t h;
    auto h_on_app_field_write = [&seen](std::string_view name, const tr::view::view_t& value) {
        seen.name.assign(name);
        const std::span<const std::byte> b = value.bytes();
        seen.bytes.assign(b.begin(), b.end());
        ++seen.fired;
    };
    h.on_app_field_write = tr::graph::thunk(h_on_app_field_write);
    const vertex_handle_t v =
        g.register_vertex(path_t("/dev/h"), role_t::STORED_VALUE, std::move(h));

    std::vector<app_field_t> table;
    table.push_back(app_field_t{.name = "mode", .access = app_access_t::RW});
    (void)g.set_policy(v, {.app_fields = std::move(table)});

    const std::vector<std::byte> val = value_tlv("eco");
    check(g.write(path_t("/dev/h:settings.app.mode"), make_value(val)).has_value(),
          "owner write to the handled field lands");
    check(seen.fired == 1 && seen.name == "mode" && seen.bytes == val,
          "seam fired once with the field key and the written TLV");
    // By the time the seam fires the bytes are already stored (apply reads them back).
    check(seen.fired == 1 && reads_back(g.read(path_t("/dev/h:settings.app.mode")), val),
          "store happens BEFORE the seam (the applied value is readable inside it)");

    const path_t p("/dev/h:settings.app.mode");
    check(g.write(v, p.field(), make_value(value_tlv("max")), "linkA").has_value() &&
              seen.fired == 2 && seen.bytes == value_tlv("max"),
          "seam fires for a caller-attributed write too");
    check(fails_with(g.write(path_t("/dev/h:settings.app.off"), make_value(val)),
                     status_t::SCHEMA_NOT_FOUND) &&
              seen.fired == 2,
          "a rejected write never fires the seam");
}

// ---------------------------------------------------------------------------
// §A.2 — declaration is not one-shot: replacement is atomic and complete.
void test_table_replace() {
    std::printf("table replacement (RFC-0010 §A.2):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/dev/r"), role_t::STORED_VALUE);

    std::vector<app_field_t> t1;
    t1.push_back(app_field_t{.name = "old", .access = app_access_t::RW});
    (void)g.set_policy(v, {.app_fields = std::move(t1)});
    check(g.write(path_t("/dev/r:settings.app.old"), make_value(value_tlv("1"))).has_value(),
          "field of the first table is writable");

    std::vector<app_field_t> t2;
    t2.push_back(app_field_t{.name = "new", .access = app_access_t::RW});
    (void)g.set_policy(v, {.app_fields = std::move(t2)});
    check(fails_with(g.write(path_t("/dev/r:settings.app.old"), make_value(value_tlv("2"))),
                     status_t::SCHEMA_NOT_FOUND),
          "a replaced-away name reverts to SCHEMA_NOT_FOUND");
    check(fails_with(g.read(path_t("/dev/r:settings.app.old")), status_t::SCHEMA_NOT_FOUND),
          "its stored value is gone with the entry (values ride the table)");
    check(g.write(path_t("/dev/r:settings.app.new"), make_value(value_tlv("3"))).has_value(),
          "the replacement table's field is live");
}

/** @brief A source that refuses every block: the copy an owning declaration makes fails. */
class refusing_source_t final : public tr::mem::block_source_t {
   public:
    /** @brief Name it so a census can tell it apart from the process heap. */
    refusing_source_t() noexcept : tr::mem::block_source_t("refusing") {}
    /** @brief Refuse. */
    [[nodiscard]] void* try_alloc(std::size_t, std::size_t) noexcept override { return nullptr; }
    /** @brief Nothing was ever drawn, so nothing comes back. */
    void release(void*, std::size_t, std::size_t) noexcept override {}
};

// ---------------------------------------------------------------------------
// #2288 part B — a declaration whose owning copy was refused is refused whole: set_policy
// answers by value and the table already installed stays, values and all.
void test_refused_copy_keeps_table() {
    std::printf("refused declaration copy keeps the installed table (#2288):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/dev/q"), role_t::STORED_VALUE);
    std::vector<app_field_t> t1;
    t1.push_back(app_field_t{.name = "kept", .access = app_access_t::RW});
    (void)g.set_policy(v, {.app_fields = std::move(t1)});
    const std::vector<std::byte> val = value_tlv("k1");
    check(g.write(path_t("/dev/q:settings.app.kept"), make_value(val)).has_value(),
          "the installed table's field takes a write");

    refusing_source_t refuse;
    const std::array<app_field_t, 1> t2{app_field_t{.name = "new", .access = app_access_t::RW}};
    tr::graph::app_fields_decl_t decl(std::span<const app_field_t>(t2), &refuse);
    check(decl.failed(), "the owning copy from a refusing source reads failed()");
    check(!g.set_policy(v, {.app_fields = std::move(decl)}).has_value(),
          "set_policy refuses the declaration, by value");
    check(reads_back(g.read(path_t("/dev/q:settings.app.kept")), val),
          "the installed field and its stored value are untouched");
    check(fails_with(g.read(path_t("/dev/q:settings.app.new")), status_t::SCHEMA_NOT_FOUND),
          "the refused table's field never appeared");
}

/** @brief Every draw counted, then served by the process root. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : tr::mem::block_source_t("counting") {}
    [[nodiscard]] void* try_alloc(std::size_t n, std::size_t a) noexcept override {
        ++draws;
        return tr::mem::default_root().try_alloc(n, a);
    }
    void release(void* p, std::size_t n, std::size_t a) noexcept override {
        tr::mem::default_root().release(p, n, a);
    }
    std::size_t draws = 0; /**< @brief try_alloc calls so far. */
};

// ---------------------------------------------------------------------------
// #2453 — an empty borrowed table is the null one whatever its pointer, so declaring it on a
// vertex with no table moves nothing and draws nothing (two empties compare equal).
void test_empty_borrowed_moves_nothing() {
    std::printf("an empty borrowed table on a vertex with none draws nothing (#2453):\n");
    counting_source_t src;
    graph_t g(src);
    const vertex_handle_t v = g.register_vertex(path_t("/dev/e"), role_t::STORED_VALUE);
    const std::array<tr::graph::app_field_static_t, 1> backing{};
    const std::size_t before = src.draws;
    check(g.set_policy(v, {.app_fields = tr::graph::borrowed_fields_t::unchecked(
                               std::span<const tr::graph::app_field_static_t>(backing.data(), 0))})
              .has_value(),
          "set_policy takes the empty, non-null table");
    check(src.draws == before, "and draws no block for it");
    const tr::graph::app_fields_decl_t d = tr::graph::borrowed_fields_t::unchecked(
        std::span<const tr::graph::app_field_static_t>(backing.data(), 0));
    const tr::graph::app_fields_decl_t copied(d);
    check(copied.borrowed().slots().data() == nullptr && copied.empty(),
          "a copied declaration holds the empty table as the null span");
    tr::graph::app_fields_decl_t m = d;
    m = tr::graph::app_fields_decl_t(tr::graph::borrowed_fields_t::unchecked(
        std::span<const tr::graph::app_field_static_t>(backing.data(), 0)));
    check(m.borrowed().slots().data() == nullptr, "and so does a moved-into one");
}

}  // namespace

// ---------------------------------------------------------------------------
// ADR-0058 — the borrowed (static-storage) install path is wire-invariant with the
// owning one (identical :schema and value bytes) while storing views, not copies.
void test_borrowed_static_install() {
    std::printf("borrowed static install, wire-invariant (ADR-0058):\n");

    // Declaration storage DECLARED FIRST so it outlives `g` — which is what the borrowed
    // contract requires and what this block used to get wrong: both were declared after the
    // graph, so they were destroyed BEFORE it while the comment asserted the opposite. Benign
    // then (nothing reads slots during ~graph_t) but never compliant, and now load-bearing:
    // the runtime views the ARRAY itself, not just the bytes it points at.
    const std::vector<std::byte> kp_desc = dtype_desc("f32");
    const std::array<tr::graph::app_field_static_t, 2> borrowed{{
        tr::graph::app_field_static_t{
            .name = "kp", .access = app_access_t::RW, .descriptor = kp_desc},
        tr::graph::app_field_static_t{.name = "secret", .access = app_access_t::WO},
    }};

    // ADR-0058 erratum 2 — the argument type is the whole guard, so assert what binds to it.
    // Erratum 1 tightened this install's lifetime contract while the parameter was a
    // std::span, so every stale caller kept compiling and started dangling (a function-local
    // vector in a downstream consumer, found only by its runtime suite). The container
    // rows below are the ones that must NOT bind; without them the guard could rot silently
    // back into a span and nothing here would notice.
    using guard_t = tr::graph::borrowed_fields_t;
    using decl_t = tr::graph::app_field_static_t;
    static_assert(std::is_constructible_v<guard_t, decl_t(&)[2]>,
                  "a C array of declarations must install implicitly");
    static_assert(std::is_constructible_v<guard_t, const std::array<decl_t, 2>&>,
                  "a std::array of declarations must install implicitly");
    static_assert(std::is_default_constructible_v<guard_t>,
                  "`{}` must remain the uninstall spelling");
    static_assert(!std::is_constructible_v<guard_t, std::vector<decl_t>&>,
                  "a vector must NOT install implicitly — it dangled in a downstream consumer");
    static_assert(!std::is_constructible_v<guard_t, std::span<const decl_t>>,
                  "a bare span must NOT install implicitly — use borrowed_fields_t::unchecked");

    graph_t g;
    const vertex_handle_t owning = g.register_vertex(path_t("/x/pid"), role_t::STORED_VALUE);
    const vertex_handle_t borrow = g.register_vertex(path_t("/y/pid"), role_t::STORED_VALUE);
    const vertex_handle_t escape = g.register_vertex(path_t("/z/pid"), role_t::STORED_VALUE);

    std::vector<app_field_t> owned;
    owned.push_back(app_field_t{.name = "kp", .access = app_access_t::RW, .descriptor = kp_desc});
    owned.push_back(app_field_t{.name = "secret", .access = app_access_t::WO});
    (void)g.set_policy(owning, {.app_fields = std::move(owned)});

    (void)g.set_policy(borrow, {.app_fields = borrowed});

    // The escape hatch a runtime-sized binding uses (the C shim's .bss slot array): same
    // install, lifetime asserted by the caller instead of checked by the argument's shape.
    (void)g.set_policy(escape, {.app_fields = guard_t::unchecked(borrowed)});

    // :schema is byte-identical across the two install paths (the ADR's wire-invariance).
    const std::optional<decoded_t> da = decode_read(g.read(path_t("/x/pid:schema")));
    const std::optional<decoded_t> db = decode_read(g.read(path_t("/y/pid:schema")));
    const std::optional<decoded_t> dc = decode_read(g.read(path_t("/z/pid:schema")));
    check(da.has_value() && db.has_value(), "borrowed: both :schema reads decode");
    check(da && db && da->bytes == db->bytes,
          "borrowed vs owning :schema bytes are identical (wire-invariant)");
    check(dc && db && dc->bytes == db->bytes,
          "borrowed via unchecked() is byte-identical to the checked spelling");

    // Declared-but-unset reads NOT_FOUND; a write lands in the lazily-allocated value store
    // and reads back verbatim; the undeclared sibling stays SCHEMA_NOT_FOUND.
    check(fails_with(g.read(path_t("/y/pid:settings.app.kp")), status_t::NOT_FOUND),
          "borrowed: declared-but-unwritten field reads NOT_FOUND");
    const std::vector<std::byte> written = value_tlv("kp1");
    check(g.write(path_t("/y/pid:settings.app.kp"), make_value(written)).has_value(),
          "borrowed: owner write to the RW field succeeds");
    check(reads_back(g.read(path_t("/y/pid:settings.app.kp")), written),
          "borrowed: written bytes read back verbatim (lazy value store)");
    check(fails_with(g.read(path_t("/y/pid:settings.app.nope")), status_t::SCHEMA_NOT_FOUND),
          "borrowed: undeclared sibling stays SCHEMA_NOT_FOUND");

    // Empty table uninstalls, reverting to the closed pre-RFC surface.
    (void)g.set_policy(borrow, {.app_fields = tr::graph::app_fields_decl_t{}});
    check(fails_with(g.read(path_t("/y/pid:settings.app.kp")), status_t::SCHEMA_NOT_FOUND),
          "borrowed: empty table uninstalls (back to SCHEMA_NOT_FOUND)");
}

// ---------------------------------------------------------------------------
/**
 * @brief The three shape gates a mutation sweep found no test defends — two of them
 *        silent MISROUTES.
 *
 * Wrapping each field-shape condition in `graph.cpp` as `if (false && (COND))` and running
 * the suite caught 6 of 9. Reassuringly, the two guards that exist because of shipped
 * data-loss bugs were both covered (`:1483`, the `[*]`-clears-slot-0 of #579, and `:1562`,
 * the `:children[].bogus` creation). These three were not:
 *
 *   - **`graph.cpp:59`** (`app_field_key`) returns an empty key when any step below
 *     `settings.app.` carries a `[...]` selector — no app field has an indexed surface.
 *     With it gone, `:settings.app.kp[0]` joins to the key `"kp"` and resolves to the
 *     SCALAR field. An indexed address silently reads and writes the unindexed field.
 *   - **`graph.cpp:1577`** rejects a selector on the `app` step itself. `app_field_key`
 *     starts at index 2, so it never inspects step 1 — with this gone,
 *     `:settings.app[0].kp` also resolves to `kp`.
 *   - **`graph.cpp:1254`** — `history()` is STREAM-only; on any other role the contract
 *     is SCHEMA_NOT_FOUND, not an empty snapshot.
 *
 * The misroute cases assert the declared field's value is UNCHANGED after the bogus write.
 * Asserting only that the write failed would pass against a guard that rejects everything;
 * the surviving bytes are what say the write went nowhere rather than somewhere wrong.
 */
void test_shape_gates_no_test_defended() {
    std::printf("the field-shape gates a mutation sweep found undefended:\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/ctrl/pid"), role_t::STORED_VALUE);

    const std::vector<std::byte> good = value_tlv("kp-original");
    const std::vector<std::byte> f32 = dtype_desc("f32");
    std::vector<app_field_t> table;
    table.push_back(
        app_field_t{.name = "kp", .access = app_access_t::RW, .descriptor = f32, .value = good});
    (void)g.set_policy(v, {.app_fields = std::move(table)});
    check(reads_back(g.read(path_t("/ctrl/pid:settings.app.kp")), good),
          "the declared field is readable to begin with");

    const std::vector<std::byte> poison = value_tlv("POISON");

    // graph.cpp:59 — an indexed step BELOW `settings.app.` has no surface.
    for (const char* addr : {"/ctrl/pid:settings.app.kp[0]", "/ctrl/pid:settings.app.kp[]"}) {
        const auto parsed = path_t::parse(addr);
        check(parsed.has_value(), std::string(addr) + " parses (the address is expressible)");
        if (!parsed) continue;
        check(fails_with(g.read(*parsed), status_t::SCHEMA_NOT_FOUND),
              std::string("read ") + addr + " -> SCHEMA_NOT_FOUND (not the scalar field)");
        check(fails_with(g.write(*parsed, make_value(poison)), status_t::SCHEMA_NOT_FOUND),
              std::string("write ") + addr + " -> SCHEMA_NOT_FOUND");
    }

    // graph.cpp:1577 — a selector on the `app` step itself. `app_field_key` starts at
    // index 2 and never sees step 1, so only this gate stands between it and `kp`.
    {
        const auto parsed = path_t::parse("/ctrl/pid:settings.app[0].kp");
        check(parsed.has_value(), ":settings.app[0].kp parses (the address is expressible)");
        if (parsed) {
            check(fails_with(g.read(*parsed), status_t::SCHEMA_NOT_FOUND),
                  "read :settings.app[0].kp -> SCHEMA_NOT_FOUND (not the scalar field)");
            check(fails_with(g.write(*parsed, make_value(poison)), status_t::SCHEMA_NOT_FOUND),
                  "write :settings.app[0].kp -> SCHEMA_NOT_FOUND");
        }
    }

    // The assertion that makes the two above mean something: none of those writes landed
    // ANYWHERE. A guard that merely rejected would satisfy the checks above; only the
    // original bytes prove nothing was misrouted into the scalar field.
    check(reads_back(g.read(path_t("/ctrl/pid:settings.app.kp")), good),
          "the declared field still holds its ORIGINAL bytes — no indexed form misrouted");

    // graph.cpp:1254 — history() is STREAM-only.
    check(fails_with(tr::testing::history_of(g, v), status_t::SCHEMA_NOT_FOUND),
          "history() on a STORED_VALUE -> SCHEMA_NOT_FOUND (STREAM-only)");
    {
        const vertex_handle_t s = g.register_vertex(path_t("/ctrl/stream"), role_t::STREAM);
        check(tr::testing::history_of(g, s).has_value(),
              "history() on a STREAM succeeds (the gate is not blanket)");
    }
}

int main() {
    test_declare_read_write();
    test_undeclared_enotty();
    test_field_set_is_closed();
    test_gating();
    test_schema_merge();
    test_announce_flow();
    test_storage_shape();
    test_container_reads();
    test_apply_seam();
    test_table_replace();
    test_refused_copy_keeps_table();
    test_empty_borrowed_moves_nothing();
    test_borrowed_static_install();
    test_shape_gates_no_test_defended();
    return tr::testing::summary("app_fields");
}
