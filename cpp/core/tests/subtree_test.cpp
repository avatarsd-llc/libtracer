/**
 * @file
 * @brief RFC-0005 — subtree subscriptions (vertical bubbling), branch-write decomposition, and
 *        write-creates.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Every subscription observes writes to its
 * vertex AND to any descendant: a write at V fans out to subscribers at V and
 * at each ancestor of V, delivering the written TLV as-is. The idle write path
 * never walks ancestors (asserted via graph_t::ancestor_walks()). A POINT
 * payload written to V decomposes: each value-carrying node lands at the
 * corresponding descendant vertex as a refcount SUBVIEW of the written frame
 * (zero copy), creating missing vertices mkdir-p style (WRITE-gated at the parent), and each
 * covered subscription point is notified once with its slice. A data write to a
 * nonexistent path creates it. The branch is NOT a transaction: admission
 * (ACL/creation) is all-or-nothing, application is per-leaf (each leaf a
 * consistent refcounted snapshot) — the atomicity non-promise of RFC-0005.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <initializer_list>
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
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using tr::graph::acl_right_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::view::rope_t;
using tr::view::view_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::make_value;

// --- branch-write (POINT tree) byte builders --------------------------------

/** @brief A VALUE TLV over raw payload bytes. */
std::vector<std::byte> value_tlv(std::initializer_list<std::uint8_t> payload) {
    std::vector<std::byte> body;
    for (const std::uint8_t b : payload) body.push_back(std::byte{b});
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, body);
    return out;
}

/**
 * @brief A POINT TLV: NAME `name` first, then the pre-encoded `children` bytes (concatenated VALUE
 *        / nested POINT TLVs).
 */
std::vector<std::byte> point_tlv(std::string_view name, std::span<const std::byte> children) {
    std::vector<std::byte> body;
    tr::wire::emit_name(body, name);
    body.insert(body.end(), children.begin(), children.end());
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::POINT, opt_t{.pl = true}, body);
    return out;
}

std::vector<std::byte> cat(std::initializer_list<std::vector<std::byte>> parts) {
    std::vector<std::byte> out;
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

bool same_bytes(const view_t& v, std::span<const std::byte> expect) {
    const std::span<const std::byte> got = v.bytes();
    return got.size() == expect.size() && std::memcmp(got.data(), expect.data(), got.size()) == 0;
}

/**
 * @brief True iff `v`'s bytes live INSIDE `frame`'s segment window — the zero-copy (refcount
 *        subview, no byte copy) assertion.
 */
bool is_subview_of(const view_t& v, const view_t& frame) {
    const std::span<const std::byte> f = frame.bytes();
    const std::span<const std::byte> s = v.bytes();
    return s.data() >= f.data() && s.data() + s.size() <= f.data() + f.size();
}

// --- tests -------------------------------------------------------------------

void test_bubbling_and_idle_walk() {
    std::printf("vertical bubbling + near-free-when-idle (RFC-0005):\n");
    graph_t g;
    vertex_handle_t a = g.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/a/b"), role_t::STORED_VALUE);
    vertex_handle_t abc = g.register_vertex(path_t("/a/b/c"), role_t::STORED_VALUE);
    vertex_handle_t x = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);

    // Idle: nobody listens above — a write never walks ancestors.
    check(g.write(abc, make_value({0x01})).has_value(), "leaf write with no subscribers");
    if constexpr (tr::graph::kInstrumentCounters)
        check(g.ancestor_walks() == 0, "no subscriber anywhere => no ancestor walk");

    std::vector<std::vector<std::byte>> at_a;
    std::vector<std::vector<std::byte>> at_x;
    auto on_a = [&](const tr::graph::value_t& v) {
        at_a.emplace_back(v.only().bytes().begin(), v.only().bytes().end());
    };
    auto on_x = [&](const tr::graph::value_t& v) {
        at_x.emplace_back(v.only().bytes().begin(), v.only().bytes().end());
    };
    check(g.subscribe(path_t("/a"), on_a).has_value(), "subscribe callback at ancestor /a");
    check(g.subscribe(path_t("/x"), on_x).has_value(), "subscribe callback at unrelated /x");

    const std::vector<std::byte> written{std::byte{0x01}, std::byte{0x00}, std::byte{0x02},
                                         std::byte{0x00}, std::byte{0xAB}, std::byte{0xCD}};
    check(g.write(abc, make_value(written)).has_value(), "leaf write under a subscribed ancestor");
    if constexpr (tr::graph::kInstrumentCounters)
        check(g.ancestor_walks() == 1, "listening ancestor => exactly one walk");
    check(at_a.size() == 1, "ancestor subscriber notified once");
    check(at_a.size() == 1 && std::ranges::equal(at_a[0], written),
          "ancestor receives the written TLV as-is");
    check(at_x.empty(), "unrelated subtree's subscriber sees nothing");

    // A write at the subscription point itself is the trivial (leaf) case.
    check(g.write(a, make_value({0x09, 0x00, 0x00, 0x00})).has_value(), "write at /a itself");
    check(at_a.size() == 2, "subscriber at /a also observes writes to /a");
    if constexpr (tr::graph::kInstrumentCounters)
        check(g.ancestor_walks() == 1, "write at /a (nothing above) does not walk");

    // Unsubscribe (clear the slot) => the walk stops.
    check(g.write(path_t("/a:subscribers[0]"), make_value({0x09, 0x00, 0x00, 0x00})).has_value(),
          "clear /a:subscribers[0] (unsubscribe)");
    check(g.write(abc, make_value({0x05})).has_value(), "leaf write after unsubscribe");
    if constexpr (tr::graph::kInstrumentCounters)
        check(g.ancestor_walks() == 1, "unsubscribed => the walk stops again");
    check(at_a.size() == 2, "cleared slot no longer delivers");
    (void)x;
}

void test_bubbling_to_late_created_descendant() {
    std::printf("bubbling from a vertex created AFTER the subscription:\n");
    graph_t g;
    (void)g.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    std::size_t hits = 0;
    auto on_hit = [&](const tr::graph::value_t&) { ++hits; };
    check(g.subscribe(path_t("/a"), on_hit).has_value(), "subscribe at /a first");
    // The descendant is created afterwards — its creation-time ancestor-listener sum must
    // still route its writes up. (A registration two levels down, so a placeholder level is
    // created on the way.)
    check(g.try_register_vertex(path_t("/a/new/leaf"), role_t::STORED_VALUE).has_value(),
          "/a/new/leaf is registered under the live subscription");
    check(g.write(path_t("/a/new/leaf"), make_value({0x42})).has_value(), "and written");
    check(hits == 1, "the late-created descendant's write bubbles to /a");
}

void test_remote_ancestor_subscriber() {
    std::printf("remote ancestor subscriber (fan-out via return_route):\n");
    graph_t g;
    vertex_handle_t a = g.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    vertex_handle_t ab = g.register_vertex(path_t("/a/b"), role_t::STORED_VALUE);

    std::vector<std::byte> route{std::byte{0x06}, std::byte{0x00}, std::byte{0x00},
                                 std::byte{0x00}};
    std::size_t deliveries = 0;
    tr::graph::link_pair_t seen_link{};
    std::vector<std::byte> seen_value;
    std::vector<std::byte> seen_route;
    const tr::testing::remote_sink_guard_t sink_guard(
        g, [&](const tr::graph::remote_delivery_t& d, const tr::graph::value_t& v) {
            ++deliveries;
            seen_link = d.link;
            seen_value.assign(v.only().bytes().begin(), v.only().bytes().end());
            seen_route.assign(d.return_route.bytes().begin(), d.return_route.bytes().end());
        });
    check(g.subscribe_wire(a, make_value({0x04, 0x40, 0x00, 0x00}), make_value(route), "lnk0", {},
                           {}, {}, tr::testing::test_link(g, "lnk0"))
              .has_value(),
          "bind a REMOTE subscriber at the ancestor /a");

    const std::vector<std::byte> written{std::byte{0x01}, std::byte{0x00}, std::byte{0x01},
                                         std::byte{0x00}, std::byte{0x7F}};
    check(g.write(ab, make_value(written)).has_value(), "write at the descendant /a/b");
    check(deliveries == 1, "remote sink fired once (bubbled to /a's remote edge)");
    check(seen_link == tr::testing::test_link(g, "lnk0"), "delivery carries the subscriber's link");
    check(std::ranges::equal(seen_value, written), "delivery payload is the written TLV as-is");
    check(std::ranges::equal(seen_route, route), "delivery retraces the stored return_route");
}

void test_branch_write_decomposition() {
    std::printf("branch-write (POINT) decomposition:\n");
    graph_t g;
    vertex_handle_t s = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    vertex_handle_t st = g.register_vertex(path_t("/s/t"), role_t::STORED_VALUE);

    std::vector<std::vector<std::byte>> at_s;
    std::vector<view_t> at_st;
    auto on_s = [&](const tr::graph::value_t& v) {
        at_s.emplace_back(v.only().bytes().begin(), v.only().bytes().end());
    };
    auto on_st = [&](const tr::graph::value_t& v) { at_st.push_back(v.only()); };
    check(g.subscribe(path_t("/s"), on_s).has_value(), "subscribe at the branch root /s");
    check(g.subscribe(path_t("/s/t"), on_st).has_value(), "subscribe at the leaf /s/t");

    // POINT{ NAME "s", VALUE 07, POINT{ NAME "t", VALUE AA BB },
    //                            POINT{ NAME "u", VALUE CC } }  — /s/u not yet registered,
    // so /s opts in to creating it (RFC-0030 §7.2). A build without creation hooks registers
    // it instead: the decomposition under test is the same either way.
    if (!tr::testing::allow_creation(g, s))
        (void)g.register_vertex(path_t("/s/u"), role_t::STORED_VALUE);
    const std::vector<std::byte> t_val = value_tlv({0xAA, 0xBB});
    const std::vector<std::byte> branch = point_tlv(
        "s", cat({value_tlv({0x07}), point_tlv("t", t_val), point_tlv("u", value_tlv({0xCC}))}));
    const view_t frame = make_value(branch);
    check(g.write(s, frame).has_value(), "branch write at /s succeeds");

    // Values are the truth at the vertices where they land (one store per vertex). A
    // branch read serves the COMPOSED SUBTREE SNAPSHOT (RFC-0005 §C follow-on): the
    // written tree minus the root's leading NAME (the target's identity is the addressed
    // vertex), the root's own VALUE TLV leading the root body.
    const auto r_s = g.read(s);
    std::vector<std::byte> snap;
    tr::wire::emit_tlv(
        snap, type_t::POINT, opt_t{.pl = true},
        cat({value_tlv({0x07}), point_tlv("t", t_val), point_tlv("u", value_tlv({0xCC}))}));
    check(r_s.has_value() && same_bytes((*r_s)->flatten(), snap),
          "read /s serves the composed subtree snapshot (own VALUE TLV leading)");
    const auto r_t = g.read(st);
    check(r_t.has_value() && same_bytes((*r_t)->only(), t_val),
          "read /s/t returns the leaf's VALUE TLV");
    check(r_t.has_value() && is_subview_of((*r_t)->only(), frame),
          "leaf store is a refcount SUBVIEW of the written frame (zero copy)");
    const auto r_u = g.read(path_t("/s/u"));
    check(r_u.has_value() && same_bytes((*r_u)->only(), value_tlv({0xCC})),
          "the created /s/u holds its decomposed VALUE");

    // Notifications: one per covered subscription point, with its slice.
    check(at_s.size() == 1, "root subscriber notified once for the whole branch");
    check(at_s.size() == 1 && std::ranges::equal(at_s[0], branch),
          "root subscriber receives the written branch TLV as-is");
    check(at_st.size() == 1, "leaf subscriber notified once");
    check(at_st.size() == 1 && same_bytes(at_st[0], t_val),
          "leaf subscriber receives its VALUE slice");
    check(at_st.size() == 1 && is_subview_of(at_st[0], frame),
          "leaf notification is a subview of the written frame (zero copy)");

    // Read-after-notify invariant: the LKV a read serves is never behind what the
    // subscriber just saw (it IS the same refcounted slice here).
    check(r_t.has_value() && at_st.size() == 1 &&
              (*r_t)->only().bytes().data() == at_st[0].bytes().data(),
          "read and notification serve the same stored slice");
}

void test_branch_write_strictness() {
    std::printf("branch-write strictness (shape / addressing errors):\n");
    graph_t g;
    vertex_handle_t s = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);

    // Root NAME must equal the target vertex's leaf segment.
    const auto wrong = g.write(s, make_value(point_tlv("zz", value_tlv({0x01}))));
    check(!wrong.has_value() && wrong.error() == status_t::INVALID_PATH,
          "root NAME mismatch => INVALID_PATH");

    // At most one VALUE per node.
    const auto two = g.write(s, make_value(point_tlv("s", cat({value_tlv({1}), value_tlv({2})}))));
    check(!two.has_value() && two.error() == status_t::TYPE_MISMATCH,
          "two VALUE children on one node => TYPE_MISMATCH");

    // Only NAME / VALUE / POINT children are admitted in a branch write.
    std::vector<std::byte> alien;
    tr::wire::emit_tlv(alien, type_t::TIME, opt_t{}, std::vector<std::byte>(8));
    const auto bad = g.write(s, make_value(point_tlv("s", alien)));
    check(!bad.has_value() && bad.error() == status_t::TYPE_MISMATCH,
          "a non-{NAME,VALUE,POINT} child => TYPE_MISMATCH");

    // A value-free branch is a no-op write (nothing stored, nothing delivered).
    std::size_t hits = 0;
    auto on_hit = [&](const tr::graph::value_t&) { ++hits; };
    check(g.subscribe(path_t("/s"), on_hit).has_value(), "subscribe at /s");
    check(g.write(s, make_value(point_tlv("s", point_tlv("t", {})))).has_value(),
          "value-free branch write is accepted");
    check(hits == 0, "value-free branch delivers nothing");
    check(!g.read(path_t("/s/t")).has_value(), "value-free branch stores nothing");
}

void test_write_creates() {
    std::printf("creation: refused by default, opt-in per parent (RFC-0030 §7):\n");
    graph_t g;
    const std::vector<std::byte> val{std::byte{0x01}, std::byte{0x00}, std::byte{0x01},
                                     std::byte{0x00}, std::byte{0x2A}};
    // A data write to a nonexistent path is NOT_FOUND and creates nothing, intermediates
    // included: the `mkdir -p` walk is gone.
    const auto refused = g.write(path_t("/new/deep/leaf"), make_value(val));
    check(!refused.has_value() && refused.error() == status_t::NOT_FOUND,
          "write to a nonexistent path is NOT_FOUND");
    check(!g.find(path_t::parse("/new")->key()).has_value(), "and no intermediate was created");

    // A branch write whose landing site is missing is refused whole: nothing lands.
    const vertex_handle_t b = g.register_vertex(path_t("/b"), role_t::STORED_VALUE);
    const std::vector<std::byte> branch = point_tlv("b", point_tlv("x", value_tlv({0x11})));
    const auto miss = g.write(b, make_value(branch));
    check(!miss.has_value() && miss.error() == status_t::NOT_FOUND,
          "a branch write to a missing landing site is NOT_FOUND");
    check(!g.find(path_t::parse("/b/x")->key()).has_value(), "no landing vertex was created");

    // Opted in at /b, the same branch lands: the hook creates /b/x.
    if (tr::testing::allow_creation(g, b)) {
        check(g.write(b, make_value(branch)).has_value(), "the hook lets the branch land");
        check(g.read(path_t("/b/x")).has_value(), "the created landing site serves its slice");
    }

    // A :field write to a nonexistent vertex does NOT create.
    const auto f = g.write(path_t("/nope:settings.history_keep_last"), make_value({1, 0, 1, 0, 1}));
    check(!f.has_value() && f.error() == status_t::NOT_FOUND,
          "field write to a nonexistent vertex stays NOT_FOUND");
    check(!g.find(path_t::parse("/nope")->key()).has_value(), "field write created nothing");
}

void test_write_creates_acl_gate() {
    std::printf("creation WRITE-ACL gate at the parent (denied => PERMISSION_DENIED):\n");
    graph_t g;
    const vertex_handle_t parent = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    if (!tr::testing::allow_creation(g, parent)) return;  // no hook slot: every miss refuses
    // Enforcement is on for the ATTRIBUTED caller "peer"; the empty (local) context stays
    // trusted without consulting the resolver (#905), which is what the setup writes use.
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
               {[](void*, std::string_view, tr::mem::bytes_t& out,
                   std::uint64_t&) -> std::expected<void, tr::wire::err_t> {
                    return tr::testing::subject_into(out, "u");
                },
                nullptr});
    std::vector<std::byte> everyone;
    for (const char c : std::string_view("EVERYONE@")) everyone.push_back(std::byte(c));
    // Built via the typed ADR-0050 surface (encode_acl) — no hand-rolled ACE bytes.
    const auto grant = [&](acl_right_t right) {
        const std::vector<tr::graph::ace_t> aces{
            {.flags = tr::graph::kAceInherit,
             .subject = everyone,
             .access_mask = static_cast<std::uint32_t>(right)}};
        return g.write(path_t("/p:acl"), make_value(tr::graph::encode_acl(aces))).has_value();
    };

    // /p grants READ (with INHERIT) but not WRITE — creating below /p is denied.
    check(grant(acl_right_t::READ), "install a READ-only ACL on /p");
    // The creation door, under an ATTRIBUTED caller — the empty context is the local owner's
    // and is trusted by convention, so the gate is only meaningful for a named one. The hook
    // never runs: the parent's WRITE right is checked first (RFC-0030 §7.2 step 1, RFC-0036
    // §3.2: creating is a write to the parent).
    const path_t child{"/p/child"};
    const tr::view::rope_t payload = make_value({0x01});
    const auto create = [&] {
        return g.find_or_create(child.key(), "peer",
                                [&]() -> const tr::view::rope_t& { return payload; });
    };
    const auto denied = create();
    check(!denied.has_value() && denied.error() == status_t::PERMISSION_DENIED,
          "creation under /p without the WRITE right => PERMISSION_DENIED");
    check(!g.find(child.key()).has_value(), "denied create made no vertex");

    // WRITE on /p is what creation needs (RFC-0036 §12: CREATE is retired into WRITE).
    check(grant(acl_right_t::WRITE), "install a WRITE ACL on /p");
    check(create().has_value(), "creation under /p with the WRITE right succeeds");
    check(g.find(child.key()).has_value(), "and the child exists");
}

void test_branch_write_acl_admission() {
    std::printf("branch-write admission is all-or-nothing under ACL:\n");
    graph_t g;
    vertex_handle_t s = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    vertex_handle_t st = g.register_vertex(path_t("/s/t"), role_t::STORED_VALUE);
    vertex_handle_t su = g.register_vertex(path_t("/s/u"), role_t::STORED_VALUE);
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
               {[](void*, std::string_view, tr::mem::bytes_t& out,
                   std::uint64_t&) -> std::expected<void, tr::wire::err_t> {
                    return tr::testing::subject_into(out, "u");
                },
                nullptr});
    // Close /s/u to writes (an ACL granting only READ — any present ACE closes it),
    // built via the typed ADR-0050 surface (encode_acl).
    std::vector<std::byte> everyone;
    for (const char c : std::string_view("EVERYONE@")) everyone.push_back(std::byte(c));
    const std::vector<tr::graph::ace_t> aces{
        {.subject = everyone, .access_mask = static_cast<std::uint32_t>(acl_right_t::READ)}};
    const std::vector<std::byte> acl = tr::graph::encode_acl(aces);
    check(g.write(path_t("/s/u:acl"), make_value(acl)).has_value(), "close /s/u to writes");

    const std::vector<std::byte> branch =
        point_tlv("s", cat({point_tlv("t", value_tlv({0x11})), point_tlv("u", value_tlv({0x22}))}));
    const auto denied = g.write(s, make_value(branch), "peer");
    check(!denied.has_value() && denied.error() == status_t::PERMISSION_DENIED,
          "one denied landing site rejects the whole branch");
    check(!g.read(st).has_value() && !g.read(su).has_value(),
          "nothing landed anywhere (admission is atomic)");
}

/**
 * @brief A branch write's landing sites are CHARGED against the vertex-slot census (#1314).
 *
 * Decomposition below an already-resolved, already-WRITE-gated `dst` creates a missing landing
 * vertex only through its parent's creation hook (RFC-0030 §7), whose registration goes through
 * the same door as any other. They were governed
 * (each passes WRITE) but uncounted: nothing charged them, so "write more, write wider"
 * grew the node's vertex population without a bound. With a ceiling in force the creation
 * answers BACKPRESSURE and the refusal is tallied.
 */
void test_branch_write_vertex_ceiling() {
    std::printf("branch-write decomposition is charged against the vertex census (#1314):\n");
    graph_t g;
    check(g.vertex_ceiling() == graph_t::kNoVertexCeiling, "default is no ceiling");
    check(g.vertex_ceiling_refusals() == 0, "no refusals on a fresh graph");

    const vertex_handle_t s = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    // Landing sites are created only where /s opted in (RFC-0030 §7.2).
    if (!tr::testing::allow_creation(g, s)) return;  // no hook slot: every miss refuses
    // Pin the ceiling AT the current population: every further creation must be refused,
    // and the already-resolved /s must still take a plain write.
    const std::size_t at_rest = g.vertex_slot_count();
    g.set_vertex_ceiling(at_rest);
    check(g.vertex_ceiling() == at_rest, "the ceiling reads back");

    check(g.write(s, make_value({0x01, 0, 1, 0, 7})).has_value(),
          "a write to the EXISTING /s is unaffected — no creation, no charge");

    // The decomposing write: /s/t and /s/u are landing sites that do not exist yet.
    const std::vector<std::byte> branch =
        point_tlv("s", cat({point_tlv("t", value_tlv({0x11})), point_tlv("u", value_tlv({0x22}))}));
    const auto refused = g.write(s, make_value(branch));
    check(!refused.has_value() && refused.error() == status_t::BACKPRESSURE,
          "a landing site past the ceiling refuses the branch with BACKPRESSURE");
    check(g.vertex_ceiling_refusals() > 0, "the refusal is counted");
    check(g.vertex_slot_count() == at_rest, "the census did not grow — nothing was allocated");
    check(!g.find(path_t{"/s/t"}.key()).has_value(), "no landing vertex materialized");

    // A plain write the hook creates for is charged by the same check — one door, not two.
    const auto created = g.write(path_t("/s/v"), make_value({0x01}));
    check(!created.has_value() && created.error() == status_t::BACKPRESSURE,
          "a hook-created vertex is charged against the same census");

    // Lifting the ceiling lets the same branch land: the bound is the deployer's, not a
    // library-fixed limit.
    g.set_vertex_ceiling(graph_t::kNoVertexCeiling);
    check(g.write(s, make_value(branch)).has_value(), "the branch lands once the ceiling lifts");
    check(g.vertex_slot_count() > at_rest, "and the landing sites now show in the census");
}

}  // namespace

/**
 * @brief The demand-driven publisher's gate (#852): `has_subscribers` answers the two-sided
 *        question a publish must be gated on; `own_subs` answers only the near half.
 *
 * The whole point of RFC-0005 is that a subscription observes descendants, so at the vertex
 * being written the subtree subscriber contributes NOTHING to `own_subs` — it is counted by
 * `listeners_above` on the way up. A producer that skipped on `own_subs(vh) == 0` would drop
 * every delivery in this test while the graph happily routes them.
 */
void test_demand_driven_predicate() {
    std::printf("demand-driven publish gate — own_subs vs has_subscribers (#852):\n");
    graph_t g;
    (void)g.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/a/b"), role_t::STORED_VALUE);
    const vertex_handle_t abc = g.register_vertex(path_t("/a/b/c"), role_t::STORED_VALUE);

    check(g.own_subs(abc) == 0, "quiet graph: own_subs is zero");
    check(!g.has_subscribers(abc), "quiet graph: has_subscribers agrees — skipping is correct");

    std::vector<std::vector<std::byte>> at_a;
    auto on_a = [&](const tr::graph::value_t& v) {
        at_a.emplace_back(v.only().bytes().begin(), v.only().bytes().end());
    };
    check(g.subscribe(path_t("/a"), on_a).has_value(), "subscribe at the ANCESTOR /a");

    // The divergence this predicate exists for: the subscriber is real and will be fed, but
    // it is not counted at the vertex being written.
    check(g.own_subs(abc) == 0, "own_subs at the leaf is STILL zero — the subscriber is above it");
    check(g.has_subscribers(abc), "has_subscribers sees the subtree subscriber");

    const std::vector<std::byte> written{std::byte{0x01}, std::byte{0x00}, std::byte{0x02},
                                         std::byte{0x00}, std::byte{0xAB}, std::byte{0xCD}};
    check(g.write(abc, make_value(written)).has_value(), "write at the leaf");
    check(at_a.size() == 1,
          "the ancestor subscriber DID receive it — an own_subs gate would have dropped it");

    // And the near half still works: a subscriber ON the vertex shows up in both.
    std::vector<std::vector<std::byte>> at_c;
    auto on_c = [&](const tr::graph::value_t& v) {
        at_c.emplace_back(v.only().bytes().begin(), v.only().bytes().end());
    };
    check(g.subscribe(path_t("/a/b/c"), on_c).has_value(), "subscribe AT /a/b/c");
    check(g.own_subs(abc) == 1, "own_subs counts a subscriber on the vertex itself");
    check(g.has_subscribers(abc), "has_subscribers still true with both kinds present");
}

int main() {
    std::printf("libtracer subtree-subscription tests (RFC-0005):\n");
    test_bubbling_and_idle_walk();
    test_bubbling_to_late_created_descendant();
    test_remote_ancestor_subscriber();
    test_branch_write_decomposition();
    test_branch_write_strictness();
    test_write_creates();
    test_write_creates_acl_gate();
    test_branch_write_acl_admission();
    test_branch_write_vertex_ceiling();
    test_demand_driven_predicate();
    return tr::testing::summary("subtree");
}
