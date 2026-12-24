/**
 * @file
 * @brief The field surface's READ/WRITE dispatch parity guards (#869).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The per-field selector-shape rules used to exist as two independently hand-written
 * if-chains — `graph_t::field_write` and the IIFE inside `graph_t::read`'s field overload —
 * spelling the same rule three different ways and, in places, already answering differently.
 * The shapes are now ONE classification (`field_selector` / `whole_field` / `app_field_sel`
 * in graph.cpp) that both doors switch on; the per-side ANSWERS stay separate because they
 * are genuinely asymmetric.
 *
 * This file is the characterization net that makes that dedup safe, and the record of the
 * divergences it deliberately did NOT close. Every answer below is the answer main gave at
 * `fea04a58`, whether or not it is the answer it SHOULD give: three of them are marked
 * DIVERGENCE and are pinned precisely so that changing one is a deliberate, RFC-shaped act
 * (each changes an error code that leaves the device — docs/spec/v1.md §3 incorporates
 * docs/reference/05-protocol-tlvs.md in full, including the `:`-field control surface).
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <initializer_list>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::acl_right_t;
using tr::graph::app_access_t;
using tr::graph::app_field_t;
using tr::graph::field_path_t;
using tr::graph::field_step_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;

/** @brief The test resolver (ADR-0018): the caller context IS the subject token. */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller,
                                                       tr::mem::bytes_t& out, std::uint64_t&) {
    return tr::testing::subject_into(out, caller);
}

using tr::testing::check;
using tr::testing::make_value;

/** @brief A SUBSCRIBER TLV naming a single-segment target path. */
tr::view::view_t subscriber_tlv(std::string_view target_segment) {
    std::vector<std::byte> body;
    (void)tr::wire::emit_path_segment(body, target_segment);
    tr::wire::tlv_t path{.type = tr::wire::type_t::PATH, .payload = body};  // packed, PL = 0
    tr::wire::tlv_t sub{.type = tr::wire::type_t::SUBSCRIBER};
    sub.opt.pl = true;
    sub.children.push_back(path);
    return make_value(tr::wire::encode(sub));
}

/** @brief A SUBSCRIBER TLV with NO PATH child — the shape the two `field_write` doors refuse
 *         for want of a `target_key` and `subscribe_wire` accepts (it clears the key). */
tr::view::view_t subscriber_tlv_no_target() {
    tr::wire::tlv_t sub{.type = tr::wire::type_t::SUBSCRIBER};
    sub.opt.pl = true;
    return make_value(tr::wire::encode(sub));
}

/**
 * @brief A POINT carrying the SAME `PATH{NAME}` child a SUBSCRIBER would — everything a door
 *        needs EXCEPT the type code.
 *
 * The plain VALUE payload is not enough to guard the shared type check: it has no PATH child,
 * so the two `field_write` doors would refuse it downstream on the missing `target_key` and
 * answer TYPE_MISMATCH either way. (Measured: deleting the type check from
 * `parse_wire_subscriber` leaves a VALUE-based row green at both of them.) This shape has a
 * target, so only the type code can refuse it.
 */
tr::view::view_t non_subscriber_with_path(std::string_view target_segment) {
    std::vector<std::byte> body;
    (void)tr::wire::emit_path_segment(body, target_segment);
    tr::wire::tlv_t path{.type = tr::wire::type_t::PATH, .payload = body};  // packed, PL = 0
    tr::wire::tlv_t point{.type = tr::wire::type_t::POINT};
    point.opt.pl = true;
    point.children.push_back(path);
    return make_value(tr::wire::encode(point));
}

/** @brief The selector spellings a field step can carry. */
enum class sel_t : std::uint8_t { BARE, APPEND, SLOT, WILDCARD };

/**
 * @brief Build a field path `<head>[<sel>]` optionally followed by plain `tail` steps.
 *
 * `[*]` is NOT text-path syntax (RFC-0004 §C makes it a FIELD TLV with index_mode=WILDCARD),
 * so it is built the way the wire decoder builds it — `indexed` set, `wildcard` set, `index`
 * left at 0. That is exactly #579's shape.
 */
field_path_t fp(std::string_view head, sel_t sel, std::initializer_list<const char*> tail = {}) {
    field_path_t f;
    field_step_t s;
    s.name = head;  // a view: every caller passes a literal
    switch (sel) {
        case sel_t::BARE:
            break;
        case sel_t::APPEND:
            s.indexed = true;
            s.append = true;
            break;
        case sel_t::SLOT:
            s.indexed = true;
            s.index = 0;
            break;
        case sel_t::WILDCARD:
            s.indexed = true;
            s.wildcard = true;
            break;
    }
    (void)f.steps.push_back(std::move(s));
    for (const char* t : tail) {
        field_step_t ts;
        ts.name = t;
        (void)f.steps.push_back(std::move(ts));
    }
    return f;
}

/**
 * @brief The outcome of one door call: the failing `status_t`, or `nullopt` for success.
 *
 * `status_t` has no OK member — success is the value side of `result_t` — so the guards
 * below compare optionals, and `kOk` is the empty one.
 */
using outcome_t = std::optional<status_t>;
constexpr outcome_t kOk{};

/** @brief The outcome of a field read. */
outcome_t read_status(const graph_t& g, vertex_handle_t v, const field_path_t& f,
                      std::string_view caller) {
    const auto r = g.read(v, f, caller);
    if (r) return kOk;
    return r.error();
}

/** @brief The outcome of a field write. */
outcome_t write_status(graph_t& g, vertex_handle_t v, const field_path_t& f,
                       const tr::view::view_t& value, std::string_view caller) {
    const auto r = g.write(v, f, tr::view::rope_t{value}, caller);
    if (r) return kOk;
    return r.error();
}

const char* name_of(outcome_t o) {
    if (!o) return "OK";
    switch (*o) {
        case status_t::NOT_FOUND:
            return "NOT_FOUND";
        case status_t::INVALID_PATH:
            return "INVALID_PATH";
        case status_t::PERMISSION_DENIED:
            return "PERMISSION_DENIED";
        case status_t::SCHEMA_NOT_FOUND:
            return "SCHEMA_NOT_FOUND";
        case status_t::TYPE_MISMATCH:
            return "TYPE_MISMATCH";
        default:
            return "OTHER";
    }
}

/**
 * @brief `check`, but a mismatch names the two outcomes rather than only the claim.
 *
 * @p loc is defaulted and forwarded, so the FAIL line still points at the CALLER's row of the
 * matrix below and not at this wrapper.
 */
void expect(outcome_t got, outcome_t want, std::string_view what,
            const std::source_location loc = std::source_location::current()) {
    if (got == want) {
        check(true, what, loc);
        return;
    }
    std::string detail(what);
    detail += " — got ";
    detail += name_of(got);
    detail += ", want ";
    detail += name_of(want);
    check(false, detail, loc);
}

/**
 * @brief The full field × selector matrix, both doors, for a caller with no ACL restriction.
 *
 * This is the net: any shape rule the #869 dedup moved to a shared classifier must keep
 * answering exactly what it answered before. Rows marked DIVERGENCE are the read/write
 * disagreements found while doing it — pinned, not fixed.
 */
void test_field_shape_matrix() {
    std::printf("field shape matrix — read and write, one row per (field, selector):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    std::vector<app_field_t> table;
    table.push_back(app_field_t{.name = "kp", .access = app_access_t::RW});
    (void)g.set_policy(v, {.app_fields = std::move(table)});
    const tr::view::view_t val = make_value({0x01, 0x00, 0x01, 0x00, 0x2a});
    constexpr std::string_view kOwner{};  // the empty (owner) caller — no ACL is installed

    // `:acl` — served whole. The write door resolves an unaccepted shape ABOVE its gate.
    // A recognised name with an EMPTY facet is NOT_FOUND, not SCHEMA_NOT_FOUND — which is
    // also what proves the bare shape RESOLVED (it reached `read_acl`) rather than falling
    // through to the terminal answer, as every unaccepted shape below it does.
    expect(read_status(g, v, fp("acl", sel_t::BARE), kOwner), status_t::NOT_FOUND,
           "read :acl on a vertex with no ACL is NOT_FOUND (the shape resolved)");
    expect(read_status(g, v, fp("acl", sel_t::SLOT), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :acl[0]");
    expect(read_status(g, v, fp("acl", sel_t::APPEND), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :acl[]");
    expect(read_status(g, v, fp("acl", sel_t::BARE, {"bogus"}), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :acl.bogus");
    expect(write_status(g, v, fp("acl", sel_t::SLOT), val, kOwner), status_t::SCHEMA_NOT_FOUND,
           "write :acl[0]");
    expect(write_status(g, v, fp("acl", sel_t::BARE, {"bogus"}), val, kOwner),
           status_t::SCHEMA_NOT_FOUND, "write :acl.bogus");

    // `:identity` — whole namespace resolves above the READ gate; no write surface at all.
    // A keypair has to be installed first: a keyless node answers SCHEMA_NOT_FOUND for the
    // BARE spelling too, which would make the indexed row pass without the shape rule.
    const std::vector<std::byte> key(32, std::byte{0x11});
    check(g.set_identity(1, key).has_value(), "a keypair is installed");
    expect(read_status(g, v, fp("identity", sel_t::BARE), kOwner), kOk, "read :identity");
    expect(read_status(g, v, fp("identity", sel_t::SLOT), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :identity[0]");
    expect(read_status(g, v, fp("identity", sel_t::BARE, {"pubkey"}), kOwner),
           status_t::SCHEMA_NOT_FOUND, "read :identity.pubkey");
    expect(write_status(g, v, fp("identity", sel_t::BARE), val, kOwner), status_t::SCHEMA_NOT_FOUND,
           "write :identity");

    // `:schema` — one synthesized POINT, served whole; read-only.
    expect(read_status(g, v, fp("schema", sel_t::BARE), kOwner), kOk, "read :schema");
    expect(read_status(g, v, fp("schema", sel_t::SLOT), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :schema[0]");
    expect(read_status(g, v, fp("schema", sel_t::WILDCARD), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :schema[*]");
    expect(write_status(g, v, fp("schema", sel_t::BARE), val, kOwner), status_t::SCHEMA_NOT_FOUND,
           "write :schema");

    // `:children` — read enumerates (bare and `[]`), write CREATES (`[]` only). The
    // read/write asymmetry that a single shape table must NOT flatten.
    expect(read_status(g, v, fp("children", sel_t::BARE), kOwner), kOk, "read :children");
    expect(read_status(g, v, fp("children", sel_t::APPEND), kOwner), kOk, "read :children[]");
    expect(read_status(g, v, fp("children", sel_t::SLOT), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :children[0]");
    expect(read_status(g, v, fp("children", sel_t::WILDCARD), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :children[*]");
    expect(read_status(g, v, fp("children", sel_t::APPEND, {"bogus"}), kOwner),
           status_t::SCHEMA_NOT_FOUND, "read :children[].bogus");
    expect(write_status(g, v, fp("children", sel_t::BARE), val, kOwner), status_t::SCHEMA_NOT_FOUND,
           "write :children");
    expect(write_status(g, v, fp("children", sel_t::SLOT), val, kOwner), status_t::SCHEMA_NOT_FOUND,
           "write :children[0]");
    expect(write_status(g, v, fp("children", sel_t::WILDCARD), val, kOwner),
           status_t::SCHEMA_NOT_FOUND, "write :children[*]");
    expect(write_status(g, v, fp("children", sel_t::APPEND, {"bogus"}), val, kOwner),
           status_t::SCHEMA_NOT_FOUND, "write :children[].bogus (#581)");
    // A `[]` write with a non-SPEC payload reaches create_child and is refused there — which
    // is what proves the shape gate above let it through rather than short-circuiting.
    expect(write_status(g, v, fp("children", sel_t::APPEND), val, kOwner), status_t::TYPE_MISMATCH,
           "write :children[] reaches create_child (TYPE_MISMATCH on a non-SPEC)");

    // `:settings` — the core namespace is EMPTY (RFC-0022 §3.B); `settings.app.` is the
    // owner surface.
    expect(read_status(g, v, fp("settings", sel_t::BARE), kOwner), kOk, "read :settings");
    expect(read_status(g, v, fp("settings", sel_t::BARE, {"app"}), kOwner), kOk,
           "read :settings.app");
    expect(read_status(g, v, fp("settings", sel_t::BARE, {"deadline_ns"}), kOwner),
           status_t::SCHEMA_NOT_FOUND, "read :settings.deadline_ns");
    expect(write_status(g, v, fp("settings", sel_t::BARE, {"deadline_ns"}), val, kOwner),
           status_t::SCHEMA_NOT_FOUND, "write :settings.deadline_ns");
    expect(write_status(g, v, fp("settings", sel_t::BARE, {"app"}), val, kOwner),
           status_t::SCHEMA_NOT_FOUND, "write :settings.app (container has no write surface)");
    expect(write_status(g, v, fp("settings", sel_t::BARE, {"app", "kp"}), val, kOwner), kOk,
           "write :settings.app.kp");
    expect(read_status(g, v, fp("settings", sel_t::BARE, {"app", "kp"}), kOwner), kOk,
           "read :settings.app.kp reads it back");
    expect(read_status(g, v, fp("settings", sel_t::BARE, {"app", "nope"}), kOwner),
           status_t::SCHEMA_NOT_FOUND, "read :settings.app.nope (undeclared)");
    expect(write_status(g, v, fp("settings", sel_t::BARE, {"app", "nope"}), val, kOwner),
           status_t::SCHEMA_NOT_FOUND, "write :settings.app.nope (undeclared)");

    // DIVERGENCE (#869) — `:settings[0].app.kp`. The read door tests `plain_step(steps[0])`
    // and the write door does not, so an INDEXED `:settings` selector writes the field and
    // then cannot be read back. Pinned, not fixed: tightening the write changes what leaves
    // the device for that spelling.
    field_path_t indexed_settings = fp("settings", sel_t::SLOT, {"app", "kp"});
    expect(write_status(g, v, indexed_settings, val, kOwner), kOk,
           "DIVERGENCE: write :settings[0].app.kp SUCCEEDS");
    expect(read_status(g, v, indexed_settings, kOwner), status_t::SCHEMA_NOT_FOUND,
           "DIVERGENCE: read :settings[0].app.kp is SCHEMA_NOT_FOUND");

    // `:subscribers` — the slot read; `[]` and bare have no single-view read surface here
    // (the whole-array read is `read_subscribers`, a separate entry point).
    expect(read_status(g, v, fp("subscribers", sel_t::SLOT), kOwner), status_t::NOT_FOUND,
           "read :subscribers[0] on an empty slot is NOT_FOUND");
    expect(read_status(g, v, fp("subscribers", sel_t::BARE), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :subscribers");
    expect(read_status(g, v, fp("subscribers", sel_t::SLOT, {"liveness"}), kOwner),
           status_t::SCHEMA_NOT_FOUND, "read :subscribers[0].liveness (#580)");
    expect(write_status(g, v, fp("subscribers", sel_t::BARE), val, kOwner),
           status_t::SCHEMA_NOT_FOUND, "write :subscribers");
    expect(write_status(g, v, fp("subscribers", sel_t::SLOT, {"liveness"}), val, kOwner),
           status_t::SCHEMA_NOT_FOUND, "write :subscribers[0].liveness (#580)");

    // An unknown field name is SCHEMA_NOT_FOUND on both doors, with no gate involved.
    expect(read_status(g, v, fp("status", sel_t::BARE), kOwner), status_t::SCHEMA_NOT_FOUND,
           "read :status (not in the namespace)");
    expect(write_status(g, v, fp("status", sel_t::BARE), val, kOwner), status_t::SCHEMA_NOT_FOUND,
           "write :status (not in the namespace)");
}

/**
 * @brief The pinned `:subscribers[*]` divergence (#869's headline).
 *
 * A `[*]` write is `INVALID_PATH` — RFC-0009/#579: the WRITE grammar has no wildcard axis and
 * the marker must never be silently resolved as `[0]`. The READ of the byte-identical
 * selector is `SCHEMA_NOT_FOUND`, and it is decided BELOW the READ gate, so a denied caller is
 * told `PERMISSION_DENIED` instead. Unifying the two is a wire question and needs an RFC:
 * docs/reference/03-addressing.md §`[*]` treated as `[0]` calls `[*]` "legal only where the
 * field chain's first step is subscribers" and reads it as "every slot", which points at an
 * enumerating READ rather than at either error code, while docs/reference/05 §0x09 permits
 * `SCHEMA_NOT_FOUND` "for a spelling it does not accept".
 */
void test_field_wildcard_divergence() {
    std::printf(":subscribers[*] — the read/write divergence, pinned:\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink_a"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink_b"), role_t::STORED_VALUE);
    const field_path_t star = fp("subscribers", sel_t::WILDCARD);
    const field_path_t slot0 = fp("subscribers", sel_t::SLOT);

    // Slot 0 must be LIVE before the wildcard write. On an EMPTY slot vector an index-0
    // replace is refused OUT_OF_RANGE, which is ALSO `INVALID_PATH` — so a guard written
    // against an empty vertex passes even when the wildcard marker is ignored entirely.
    // (Measured: dropping the WILDCARD arm from `field_selector` leaves that weaker form
    // green.) Seeding the slot removes the accident and makes the row bite.
    expect(write_status(g, v, fp("subscribers", sel_t::APPEND), subscriber_tlv("sink_a"), {}), kOk,
           "seed: slot 0 holds a live subscriber to /sink_a");
    const auto seeded = g.read(v, slot0, {});
    check(seeded.has_value(), "seed reads back");
    const std::vector<std::byte> seeded_bytes =
        seeded ? std::vector<std::byte>((*seeded)->only().bytes().begin(),
                                        (*seeded)->only().bytes().end())
               : std::vector<std::byte>{};

    expect(write_status(g, v, star, subscriber_tlv("sink_b"), {}), status_t::INVALID_PATH,
           "write :subscribers[*] is INVALID_PATH");
    expect(read_status(g, v, star, {}), status_t::SCHEMA_NOT_FOUND,
           "read :subscribers[*] is SCHEMA_NOT_FOUND — DIVERGES from the write");
    // The decisive half of #579: the LIVE slot 0 must be byte-identical afterwards — a
    // wildcard resolved as `[0]` would have replaced it with the /sink_b record.
    const auto after = g.read(v, slot0, {});
    check(after.has_value(), "slot 0 still reads back after the refused wildcard write");
    if (after) {
        const std::vector<std::byte> after_bytes((*after)->only().bytes().begin(),
                                                 (*after)->only().bytes().end());
        check(!seeded_bytes.empty() && seeded_bytes == after_bytes,
              "... and it is BYTE-IDENTICAL — no wildcard write landed in slot 0 (#579)");
    }

    // The caller-dependence half: the write resolves the shape ABOVE its gate, the read
    // BELOW its own, so one spelling has two answers split by who is asking.
    graph_t gated;
    const vertex_handle_t gv = gated.register_vertex(path_t("/g"), role_t::STORED_VALUE);
    gated.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    // A non-empty ACL that grants "peer-a" nothing at all (an empty effective ACL would be
    // unrestricted, so the ACE has to exist and name someone else).
    std::vector<tr::graph::ace_t> closed;
    closed.push_back(
        tr::graph::ace_t{.subject = tr::graph::subject_of("peer-z"),
                         .access_mask = static_cast<std::uint32_t>(acl_right_t::READ)});
    (void)gated.write(gv, fp("acl", sel_t::BARE),
                      tr::view::rope_t{make_value(tr::graph::encode_acl(closed))}, {});
    expect(write_status(gated, gv, star, subscriber_tlv("sink"), "peer-a"), status_t::INVALID_PATH,
           "a DENIED caller's :subscribers[*] write is still INVALID_PATH (ungated)");
    expect(read_status(gated, gv, star, "peer-a"), status_t::PERMISSION_DENIED,
           "DIVERGENCE: a DENIED caller's :subscribers[*] read is PERMISSION_DENIED");
    expect(read_status(gated, gv, fp("acl", sel_t::SLOT), "peer-a"), status_t::PERMISSION_DENIED,
           "DIVERGENCE: and :acl[0] READ is PERMISSION_DENIED where the WRITE is "
           "SCHEMA_NOT_FOUND");
    expect(write_status(gated, gv, fp("acl", sel_t::SLOT), subscriber_tlv("sink"), "peer-a"),
           status_t::SCHEMA_NOT_FOUND, "... the write half of that same pair");
}

/**
 * @brief The three doors that admit a wire SUBSCRIBER share one parse — and keep their own
 *        pre- and post-conditions (#869 round 3).
 *
 * `parse_wire_subscriber` is the shared middle: type-check, parse, zero-copy retain. What is
 * NOT shared is what the doors disagree about — the `[N]` arm's WRITE gate and its eviction
 * sentinel run before it, the two `field_write` arms REQUIRE a `target_key` after it, and
 * `subscribe_wire` CLEARS that same key.
 */
void test_subscriber_door_parity() {
    std::printf("the three subscriber doors share one parse and keep their own conditions:\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    // A POINT that carries the very PATH child a SUBSCRIBER would: only the TYPE code
    // separates it from an admissible record, so it isolates the shared type check.
    const tr::view::view_t junk = non_subscriber_with_path("sink");

    // (1) The shared type check — a non-SUBSCRIBER payload is TYPE_MISMATCH at all three.
    expect(write_status(g, v, fp("subscribers", sel_t::APPEND), junk, {}), status_t::TYPE_MISMATCH,
           "append arm: a non-SUBSCRIBER payload is TYPE_MISMATCH");
    expect(write_status(g, v, fp("subscribers", sel_t::SLOT), junk, {}), status_t::TYPE_MISMATCH,
           "[N] arm: a non-SUBSCRIBER payload is TYPE_MISMATCH");
    // The route is non-empty at both `subscribe_wire` call sites below so that the PAYLOAD is
    // the only defect under test — an empty one is its own refusal since #1055.
    const auto wire_junk = g.subscribe_wire(v, junk, make_value({0x06, 0x00, 0x00, 0x00}), "link-a",
                                            {}, {}, {}, tr::testing::test_link("link-a"));
    expect(wire_junk ? kOk : outcome_t{wire_junk.error()}, status_t::TYPE_MISMATCH,
           "subscribe_wire: a non-SUBSCRIBER payload is TYPE_MISMATCH");

    // (2) The UNSHARED half. A SUBSCRIBER with no PATH child leaves `target_key` unset: the
    //     two field_write doors refuse it, and subscribe_wire — which resets the key anyway,
    //     because a wire consumer is named by the return route — accepts it.
    expect(write_status(g, v, fp("subscribers", sel_t::APPEND), subscriber_tlv_no_target(), {}),
           status_t::TYPE_MISMATCH, "append arm: a SUBSCRIBER with no target is TYPE_MISMATCH");
    expect(write_status(g, v, fp("subscribers", sel_t::SLOT), subscriber_tlv_no_target(), {}),
           status_t::TYPE_MISMATCH, "[N] arm: a SUBSCRIBER with no target is TYPE_MISMATCH");
    const auto wire_ok =
        g.subscribe_wire(v, subscriber_tlv_no_target(), make_value({0x06, 0x00, 0x00, 0x00}),
                         "link-a", {}, {}, {}, tr::testing::test_link("link-a"));
    expect(wire_ok ? kOk : outcome_t{wire_ok.error()}, kOk,
           "subscribe_wire: the SAME record is ACCEPTED (it clears target_key itself)");

    // (3) The zero-copy retain the shared parse performs — the stored record reads back.
    graph_t g2;
    const vertex_handle_t v2 = g2.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    (void)g2.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    expect(write_status(g2, v2, fp("subscribers", sel_t::APPEND), subscriber_tlv("sink"), {}), kOk,
           "append arm: a well-formed SUBSCRIBER is admitted");
    const auto back = g2.read(v2, fp("subscribers", sel_t::SLOT), {});
    check(back.has_value(), "the retained record reads back from :subscribers[0]");
    if (back) {
        const auto decoded = tr::wire::decode((*back)->only());
        check(decoded && decoded->type == tr::wire::type_t::SUBSCRIBER,
              "... and it is the SUBSCRIBER TLV, verbatim");
    }
    // The [N] arm's own pre-condition, unaffected by the shared parse: the sentinel still
    // clears, and it is discriminated BEFORE the type check.
    expect(write_status(g2, v2, fp("subscribers", sel_t::SLOT),
                        make_value({0x09, 0x00, 0x00, 0x00}), {}),
           kOk, "[N] arm: the empty-STATUS sentinel still clears");
    expect(read_status(g2, v2, fp("subscribers", sel_t::SLOT), {}), status_t::NOT_FOUND,
           "... and the slot is empty afterwards");
}

/**
 * @brief A step carrying BOTH the append and the wildcard marker is refused, not silently
 *        treated as an append (#579's rule, applied once in `field_selector`).
 *
 * Neither producer of a `field_step_t` can build this: `path_t::parse` never sets `wildcard`,
 * and the wire decoder's `index_mode` ELEMENT and WILDCARD are exclusive switch arms. Only an
 * in-process caller hand-mutating a step reaches it — so this is an API-level answer, not a
 * wire one. Before #869 the write door tested `append` first and subscribed/created anyway.
 */
void test_append_plus_wildcard_is_refused() {
    std::printf("a hand-built append+wildcard step is refused, not resolved as an append:\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);

    field_path_t both = fp("subscribers", sel_t::APPEND);
    both.steps[0].wildcard = true;
    expect(write_status(g, v, both, subscriber_tlv("sink"), {}), status_t::INVALID_PATH,
           "write :subscribers[]+[*] is INVALID_PATH (the wildcard wins)");
    expect(read_status(g, v, fp("subscribers", sel_t::SLOT), {}), status_t::NOT_FOUND,
           "... and nothing was admitted");

    field_path_t both_children = fp("children", sel_t::APPEND);
    both_children.steps[0].wildcard = true;
    expect(write_status(g, v, both_children, make_value({0x0e, 0x40, 0x00, 0x00}), {}),
           status_t::SCHEMA_NOT_FOUND, "write :children[]+[*] does not create");
    expect(read_status(g, v, both_children, {}), status_t::SCHEMA_NOT_FOUND,
           "read :children[]+[*] does not enumerate either");
}

/**
 * @brief `subscribe_wire` refuses an EMPTY return route, so no edge can carry a link with
 *        nothing to deliver over (#1055).
 *
 * The remote leg of `graph_t::dispatch_edge` was gated on `!e.link.empty()` (on the route
 * since #2135), while the field it hands the sink is the return route — so an edge holding a link
 * and an empty route emitted one routeless `FWD{WRITE}` per publish, its `dst` a zero-byte PATH.
 * Neither in-tree wire door can build that state (the resolver rejects a failed route copy as
 * BACKPRESSURE; the router's `subscribe_toward` refuses an empty residual as INVALID_PATH), but
 * this door is public API and validated neither argument, so an embedder driving it directly
 * reached it.
 *
 * The ruling on #1055 put the gate at the door rather than in the fan-out body: `dispatch_edge`
 * is the wide fan-out loop's per-edge cost and is kept inlinable on purpose, and the door now
 * narrows to exactly what every in-tree caller already produces, and the invariant that makes
 * one per-edge test sufficient is established here.
 */
void test_subscribe_wire_requires_return_route() {
    std::printf("subscribe_wire refuses an empty return route (#1055):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);

    std::size_t deliveries = 0;
    const tr::testing::remote_sink_guard_t sink_guard(
        g, [&](const tr::graph::remote_delivery_t&, const tr::graph::value_t&) { ++deliveries; });

    // The defective state, admitted through the public door: a link to deliver over, and no
    // route to deliver to.
    const auto routeless = g.subscribe_wire(v, subscriber_tlv_no_target(), make_value({}), "link-a",
                                            {}, {}, {}, tr::testing::test_link("link-a"));
    expect(routeless ? kOk : outcome_t{routeless.error()}, status_t::INVALID_PATH,
           "a non-empty link with an EMPTY return route is INVALID_PATH at the door");
    expect(read_status(g, v, fp("subscribers", sel_t::SLOT), {}), status_t::NOT_FOUND,
           "... and no edge was admitted");

    // The second half of the witness: before the fix the door accepted, and this write turned
    // into one remote delivery carrying a zero-byte route.
    check(g.write(v, make_value({0x01, 0x00, 0x01, 0x00, 0x7F})).has_value(),
          "the producer still takes a write");
    check(deliveries == 0, "no remote delivery fired for the refused subscribe");

    // The same record WITH a route is still admitted and still delivers — the door narrowed,
    // it did not close.
    const auto routed =
        g.subscribe_wire(v, subscriber_tlv_no_target(), make_value({0x06, 0x00, 0x00, 0x00}),
                         "link-a", {}, {}, {}, tr::testing::test_link("link-a"));
    check(routed.has_value(), "the SAME record with a non-empty route is admitted");
    check(g.write(v, make_value({0x01, 0x00, 0x01, 0x00, 0x7F})).has_value(), "write again");
    check(deliveries == 1, "... and that edge delivers exactly once");
}

/**
 * @brief `subscribe_wire` refuses an EMPTY link too, so a routed edge always has both (#2135).
 *
 * Since #2135 the remote leg is gated on the return route, not the link, because a
 * `:subscribers[N]` replace stores its arrival link with no route. A route with no link would
 * then take the remote leg and hand the sink a delivery with an empty link. No in-tree caller
 * passes one; this door is public API, so the refusal is pinned here.
 */
void test_subscribe_wire_requires_link() {
    std::printf("subscribe_wire refuses an empty link (#2135):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);

    std::size_t deliveries = 0;
    const tr::testing::remote_sink_guard_t sink_guard(
        g, [&](const tr::graph::remote_delivery_t&, const tr::graph::value_t&) { ++deliveries; });

    const auto linkless =
        g.subscribe_wire(v, subscriber_tlv_no_target(), make_value({0x06, 0x00, 0x00, 0x00}), "");
    expect(linkless ? kOk : outcome_t{linkless.error()}, status_t::INVALID_PATH,
           "a non-empty route with an EMPTY link is INVALID_PATH at the door");
    expect(read_status(g, v, fp("subscribers", sel_t::SLOT), {}), status_t::NOT_FOUND,
           "... and no edge was admitted");
    check(g.write(v, make_value({0x01, 0x00, 0x01, 0x00, 0x7F})).has_value(),
          "the producer still takes a write");
    check(deliveries == 0, "no remote delivery fired for the refused subscribe");
}

}  // namespace

/**
 * @brief No field door keeps a view of the value it is handed (#3297).
 *
 * The terminus lends a field write its payload's own bytes for the call, so a door that
 * stores must copy what it stores. Each write here hands a door a view of bytes the test
 * owns and then scribbles over: the test's own reference must be the segment's only one
 * after the call, and what each door stored must read back as written.
 */
void test_field_doors_keep_no_view_of_the_value() {
    std::printf("no field door keeps a view of the value it is handed (#3297):\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink_a"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink_b"), role_t::STORED_VALUE);
    std::vector<app_field_t> table;
    table.push_back(app_field_t{.name = "kp", .access = app_access_t::RW});
    check(g.set_policy(v, {.app_fields = std::move(table)}).has_value(),
          "the vertex declares :settings.app.kp");
    const auto bytes_of = [](const tr::view::view_t& view) {
        const std::span<const std::byte> b = view.bytes();
        return std::vector<std::byte>(b.begin(), b.end());
    };
    std::vector<std::byte> spec;
    tr::wire::emit_name(spec, "type");
    tr::wire::emit_name(spec, "stored_value");
    tr::wire::emit_name(spec, "name");
    tr::wire::emit_name(spec, "made");
    std::vector<std::byte> spec_tlv;
    tr::wire::emit_tlv(spec_tlv, tr::wire::type_t::SPEC, tr::wire::opt_t{.pl = true}, spec);
    std::vector<std::byte> acl_tlv;  // no entries: no restrictions
    tr::wire::emit_tlv(acl_tlv, tr::wire::type_t::ACL, tr::wire::opt_t{.pl = true}, {});
    const std::vector<std::byte> setting =
        bytes_of(make_value({0x02, 0x00, 0x02, 0x00, 0x2A, 0x00}));
    const std::vector<std::byte> sub_a = bytes_of(subscriber_tlv("sink_a"));
    const std::vector<std::byte> sub_b = bytes_of(subscriber_tlv("sink_b"));
    struct write_t {
        const char* what;
        field_path_t field;
        const std::vector<std::byte>* bytes;
    };
    const write_t writes[] = {
        {":settings.app.kp", fp("settings", sel_t::BARE, {"app", "kp"}), &setting},
        {":acl", fp("acl", sel_t::BARE), &acl_tlv},
        {":subscribers[]", fp("subscribers", sel_t::APPEND), &sub_a},
        {":subscribers[0]", fp("subscribers", sel_t::SLOT), &sub_b},
        {":children[]", fp("children", sel_t::APPEND), &spec_tlv},
    };
    for (const write_t& w : writes) {
        std::vector<std::byte> lent = *w.bytes;
        const tr::view::segment_ptr_t seg = tr::view::borrow_const(lent);
        expect(write_status(g, v, w.field, tr::view::view_t::over(seg), {}), kOk, w.what);
        check(seg.get()->refcount.load_acquire() == 1, "... and the door keeps no view of it");
        std::fill(lent.begin(), lent.end(), std::byte{0xEE});
    }
    const auto reads_back = [&](const field_path_t& f, const std::vector<std::byte>& want) {
        const auto r = g.read(v, f, {});
        return r && std::ranges::equal((*r)->only().bytes(), want);
    };
    check(reads_back(fp("settings", sel_t::BARE, {"app", "kp"}), setting),
          ":settings.app.kp reads back as written, not as the scribbled bytes");
    check(reads_back(fp("subscribers", sel_t::SLOT), sub_b),
          ":subscribers[0] reads back the replacing record, not the scribbled bytes");
    check(g.find(path_t("/dev/made").key()).has_value(), ":children[] made the child");
}

int main() {
    std::printf("field dispatch parity (#869)\n");
    test_field_shape_matrix();
    test_field_wildcard_divergence();
    test_subscriber_door_parity();
    test_append_plus_wildcard_is_refused();
    test_subscribe_wire_requires_return_route();
    test_subscribe_wire_requires_link();
    test_field_doors_keep_no_view_of_the_value();
    return tr::testing::summary("field_dispatch");
}
