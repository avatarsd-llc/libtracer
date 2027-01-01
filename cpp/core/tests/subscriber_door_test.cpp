/**
 * @file
 * @brief #3447 — one door for subscriber edges: a target under a mount binds the mount whichever
 *        door names it, every door's edge reads back alike, and every door reports to the
 *        observer with the approved subject and the entry's generation (#3459).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A subscriber edge used to differ by the door that made it. The owner's `:subscribers[]` write
 * had no mount lookup, so a target under `/net/<link>/…` bound a local edge to a path no vertex
 * holds, and `fwd_router_t::subscribe_toward` stored a bare SUBSCRIBER that read back with no
 * target, gated as the mount's name rather than as the owner. Now `subscribe_wire` and the field
 * write share one tail (`graph_t::admit_record`), `graph_t::subscribe(src, target)` is the
 * owner's spelling of it, and `subscribe_toward` is gone.
 *
 * The delivery observable is unchanged from #739: after the bind, a producer write emits a
 * full-route `FWD{ WRITE, dst=<residual>, src=<empty> }` on the matched link, with the residual
 * spelled exactly as the target's suffix below the mount — including the nested multi-hop form,
 * where the residual itself begins with the NEXT node's mount run.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::field_path_t;
using tr::graph::field_step_t;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::sub_event_t;
using tr::graph::subscriber_entry_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::view::view_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::check;

/** @brief A span link recording every send — the delivery egress under observation. */
class fake_link_t : public transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        sent_.emplace_back(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte> whole;
        for (const auto s : iov) whole.insert(whole.end(), s.begin(), s.end());
        sent_.push_back(std::move(whole));
    }
    std::vector<std::vector<std::byte>>& sent() { return sent_; }

   private:
    std::vector<std::vector<std::byte>> sent_;
};

/** @brief A view_t over fresh owned bytes. */
view_t owned(std::initializer_list<std::uint8_t> bytes) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(bytes.size());
    std::size_t i = 0;
    for (const std::uint8_t b : bytes) seg->bytes[i++] = std::byte{b};
    return view_t::over(std::move(seg));
}

/** @brief The canonical PATH TLV over the given segments (the expected dst spelling). */
std::vector<std::byte> b_path(std::initializer_list<std::string_view> segs) {
    std::vector<std::byte> body;
    for (const std::string_view s : segs) (void)tr::wire::emit_path_segment(body, s);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/** @brief Decode a sent frame; true iff it is FWD{WRITE} whose dst equals @p want_dst.
 *
 * The dst is compared as RAW RECORD BYTES at its position in the body (right after the
 * 5-byte op TLV) — `decode` parses a PL composite's body into `.children`, so a re-encode
 * from `.payload` would compare an empty shell. Byte-position comparison also pins the
 * child ORDER the spec fixes (op, dst, src, payload).
 */
bool is_write_toward(std::span<const std::byte> frame, const std::vector<std::byte>& want_dst) {
    const auto dec = tr::wire::decode(frame);
    if (!dec || dec->type != type_t::FWD || dec->children.size() < 3) return false;
    const auto& op = dec->children[0];
    if (op.type != type_t::VALUE || op.payload.size() != 1 ||
        op.payload[0] != std::byte{std::to_underlying(fwd_op_t::WRITE)})
        return false;
    // Outer FWD header is 4 bytes (u16 length), op TLV is 5 — dst records start at 9.
    constexpr std::size_t kDstAt = 4 + 5;
    if (frame.size() < kDstAt + want_dst.size()) return false;
    return std::equal(want_dst.begin(), want_dst.end(), frame.begin() + kDstAt);
}

/** @brief A SUBSCRIBER TLV whose PATH child spells @p target — the wire mount-routed form. */
std::vector<std::byte> b_subscriber_toward(std::initializer_list<std::string_view> target) {
    std::vector<std::byte> body;
    std::vector<std::byte> segs;
    for (const std::string_view s : target) (void)tr::wire::emit_path_segment(segs, s);
    tr::wire::emit_tlv(body, type_t::PATH, opt_t{}, segs);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, body);
    return out;
}

/** @brief A view_t over an owned copy of @p bytes. */
view_t owned_bytes(const std::vector<std::byte>& bytes) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(bytes.size());
    for (std::size_t i = 0; i < bytes.size(); ++i) seg->bytes[i] = bytes[i];
    return view_t::over(std::move(seg));
}

void test_single_hop() {
    std::printf("owner subscribe — direct peer, dst is the residual below the mount:\n");
    graph_t g;
    fwd_router_t router(g);
    fake_link_t b;
    (void)router.attach_link("net/ws-client/b", b);
    (void)g.register_vertex(path_t("/light/rgb"), role_t::STORED_VALUE);

    // Negative control FIRST: an unbound producer write emits nothing.
    (void)g.write(path_t("/light/rgb"), owned({0x01, 0x00, 0x01, 0x00, 0x2A}));
    check(b.sent().empty(), "before the bind, a producer write emits nothing");

    const auto s = g.subscribe(path_t("/light/rgb"), path_t("/net/ws-client/b/display/val"));
    check(s.has_value(), "the bind resolves the mount and admits the subscription");

    (void)g.write(path_t("/light/rgb"), owned({0x01, 0x00, 0x01, 0x00, 0x2A}));
    check(b.sent().size() == 1, "the producer write emitted exactly one delivery on the link");
    check(!b.sent().empty() && is_write_toward(b.sent().back(), b_path({"display", "val"})),
          "the delivery is FWD{WRITE} with dst = /display/val (the residual, B-rooted)");
}

void test_multi_hop_residual() {
    std::printf("owner subscribe — nested target, the residual is the NEXT hop's route:\n");
    graph_t g;
    fwd_router_t router(g);
    fake_link_t b;
    (void)router.attach_link("net/ws-client/b", b);
    (void)g.register_vertex(path_t("/s/t"), role_t::STORED_VALUE);

    const auto s = g.subscribe(path_t("/s/t"), path_t("/net/ws-client/b/net/can/c/leaf"));
    check(s.has_value(), "a nested /net/A/net/.../x target binds");
    (void)g.write(path_t("/s/t"), owned({0x01, 0x00, 0x01, 0x00, 0x07}));
    check(
        !b.sent().empty() && is_write_toward(b.sent().back(), b_path({"net", "can", "c", "leaf"})),
        "dst carries the whole residual — B's own descent resolves the next mount");
}

void test_rejections() {
    std::printf("owner subscribe — rejections, by value:\n");
    graph_t g;
    fwd_router_t router(g);
    fake_link_t b;
    (void)router.attach_link("net/ws-client/b", b);
    (void)g.register_vertex(path_t("/p"), role_t::STORED_VALUE);

    const auto no_vertex = g.subscribe(path_t("/nope"), path_t("/net/ws-client/b/x"));
    check(!no_vertex.has_value() && no_vertex.error() == status_t::NOT_FOUND,
          "an unknown producer => NOT_FOUND");

    const auto no_mount = g.subscribe(path_t("/p"), path_t("/local/thing"));
    check(no_mount.has_value(),
          "a target that routes through no mount binds a local edge, as it always did");

    // A target naming a mount EXACTLY (nothing below it) names a mount no delivery can be bound
    // through: refused by every door, never degraded (RFC-0021 §4.B.3, §F). The other unroutable
    // case, a bus listener's own name with a residual (RFC-0020), is pinned against a real
    // peer-named listener by peer_push_tenancy_test.
    const auto exact = g.subscribe(path_t("/p"), path_t("/net/ws-client/b"));
    check(!exact.has_value() && exact.error() == status_t::INVALID_PATH,
          "the owner's subscribe naming the mount exactly => INVALID_PATH (RFC-0021 §4.B.3)");
    const auto p = g.find(path_t("/p").key());
    const auto wire =
        p ? g.subscribe_wire(*p, owned_bytes(b_subscriber_toward({"net", "ws-client", "b"})),
                             owned_bytes(b_path({"reply"})), "net/ws-client/b", view_t{}, {}, {},
                             tr::testing::test_link(g, "net/ws-client/b"))
          : tr::graph::result_t<void>{};
    check(p && !wire && wire.error() == status_t::INVALID_PATH,
          "a wire subscribe naming the mount exactly => INVALID_PATH, not the arrival session");
    (void)g.write(path_t("/p"), owned({0x01, 0x00, 0x01, 0x00, 0x2A}));
    check(b.sent().empty(), "...and nothing binds, so nothing is sent over the link");
}

/**
 * @brief #1437 — the two un-carried subscribe doors now carry the MOUNT's token.
 *
 * The observable is `graph_t::link_index_name_lookups`, the carry's own counter: it counts
 * index inserts that had to fall back to the graph's NAME door, which is a linear scan of the
 * live link slots. Both doors here key the index on a mount's name — the owner's subscribe
 * because that is the only link it binds, the wire door because RFC-0021 §4.B.1 REBINDS the
 * key from the arrival link to the mount — so before this change both scanned, once per
 * subscribe, and the count rose by one every time.
 *
 * Driven at a link count on the wrong side of the crossover the trade was argued at (the door
 * is cheaper than the hash it replaced up to ~32 live links and ~2x dearer at 65), and driven
 * REPEATEDLY, because the complaint is a steady-state per-subscribe cost and not a one-off.
 * The arrival link is deliberately a DIFFERENT mount from the delivery one, which is the whole
 * shape of §4.B.1: a correct carried token that names the wrong key must not be trusted, and
 * before the mount's own token was plumbed through there was nothing to replace it with.
 */
void test_mount_carry_never_scans() {
    std::printf("owner subscribe / mount-routed wire door — the mount's token is carried:\n");
    constexpr std::size_t kLinks = 64;  // past the ~32-link crossover the scan is priced at
    graph_t g;
    fwd_router_t router(g);
    std::deque<fake_link_t> links(kLinks);
    std::vector<std::string> names(kLinks);
    for (std::size_t i = 0; i < kLinks; ++i) {
        names[i] = "net/ws-client/p" + std::to_string(i);
        (void)router.attach_link(names[i], links[i]);
    }
    (void)g.register_vertex(path_t("/light/rgb"), role_t::STORED_VALUE);
    const std::optional<tr::graph::vertex_handle_t> prod = g.find(path_t("/light/rgb").key());
    check(prod.has_value(), "the producer resolves");

    // Every mount is interned up front, so the counter below cannot be flattered by a link the
    // index has simply never heard of: all 64 slots are live and a scan would have work to do.
    for (std::size_t i = 0; i < kLinks; ++i) (void)g.intern_link(names[i]);
    const std::size_t before_toward = g.link_index_name_lookups();

    // Door 1: the host-side bind, over every mount, twice — a fresh subscribe and a repeat.
    bool bound = true;
    for (int round = 0; round < 2; ++round)
        for (std::size_t i = 0; i < kLinks; ++i)
            bound = bound &&
                    g.subscribe(path_t("/light/rgb"), path_t("/net/" + names[i].substr(4) + "/d/v"))
                        .has_value();
    check(bound, "every owner subscribe bound through its mount");
    check(g.link_index_name_lookups() == before_toward,
          "the owner subscribe indexed under the mount with NO name-door scan, at any link count");

    // Door 2: the wire `:subscribers[]` append whose PATH child routes through a mount. The
    // subscribe ARRIVES over p0 and carries p0's token, correctly — and the index is keyed on
    // the mount the TARGET names, so that token is the wrong one and is rightly rejected.
    // Before the mount's own token was plumbed through, there was nothing to put in its place.
    const tr::graph::link_id_t arrival = g.intern_link(names[0]);
    check(arrival.valid(), "the arrival link is interned, so a real token is carried in");
    const std::vector<std::byte> route = b_path({"d", "v"});
    const std::size_t before_wire = g.link_index_name_lookups();
    bool admitted = true;
    for (std::size_t i = 1; i < kLinks; ++i) {
        const std::vector<std::byte> sub =
            b_subscriber_toward({"net", "ws-client", "p" + std::to_string(i), "d", "v"});
        admitted =
            admitted && g.subscribe_wire(*prod, owned_bytes(sub), owned_bytes(route), names[0],
                                         view_t{}, {}, arrival, tr::testing::test_link(g, names[0]))
                            .has_value();
    }
    check(admitted, "every mount-routed wire subscribe is admitted");
    check(g.link_index_name_lookups() == before_wire,
          "the §4.B.1 rebind swapped in the MOUNT's token instead of degrading to the scan");
}

/** @brief The `:subscribers[N]` field, or the `:subscribers[]` append for no @p slot. */
field_path_t subscribers(std::optional<std::uint32_t> slot) {
    field_path_t f;
    (void)f.steps.push_back(field_step_t{.name = "subscribers",
                                         .indexed = true,
                                         .append = !slot.has_value(),
                                         .index = slot.value_or(0)});
    return f;
}

/** @brief The RFC-0009 §D.1 eviction sentinel — an empty STATUS (`09 00 00 00`). */
std::vector<std::byte> b_clear() {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::STATUS, opt_t{}, std::span<const std::byte>{});
    return out;
}

/** @brief The record bytes of every live entry of @p v's `:subscribers[]`, in slot order. */
std::vector<std::vector<std::byte>> records_of(const graph_t& g, vertex_handle_t v) {
    std::vector<std::vector<std::byte>> out;
    const auto views = tr::testing::read_subscribers(g, v);
    if (!views) return out;
    for (const view_t& r : *views) out.emplace_back(r.bytes().begin(), r.bytes().end());
    return out;
}

/** @brief What a test keeps of one observer event (its views are call-scoped). */
struct seen_t {
    sub_event_t::kind_t kind = sub_event_t::kind_t::ADDED;
    std::size_t slot = 0;
    std::uint32_t generation = 0;
    std::string subject;
    std::string link;
    std::vector<std::byte> target;
};

/** @brief One node with one mount `net/ws-client/b`, an arrival link `net/ws-client/a`, and
 *         three producers. */
struct node_t {
    graph_t g;
    fwd_router_t router{g};
    fake_link_t a;
    fake_link_t b;
    vertex_handle_t p[3];
    node_t()
        : p{g.register_vertex(path_t("/p0"), role_t::STORED_VALUE),
            g.register_vertex(path_t("/p1"), role_t::STORED_VALUE),
            g.register_vertex(path_t("/p2"), role_t::STORED_VALUE)} {
        (void)router.attach_link("net/ws-client/a", a);
        (void)router.attach_link("net/ws-client/b", b);
    }
    /** @brief The owner's own `:subscribers[]` append of @p record to producer @p i. */
    tr::graph::result_t<void> owner_append(std::size_t i, const std::vector<std::byte>& record,
                                           subscriber_entry_t* entry) {
        return g.write(p[i], subscribers(std::nullopt), tr::view::rope_t{owned_bytes(record)}, {},
                       nullptr, {}, {}, entry);
    }
    /** @brief A peer's subscribe of @p record to producer @p i, arriving over `a` as @p subject. */
    tr::graph::result_t<void> wire_append(std::size_t i, const std::vector<std::byte>& record,
                                          std::string_view subject, subscriber_entry_t* entry) {
        return g.subscribe_wire(p[i], owned_bytes(record), owned_bytes(b_path({"reply-ep"})),
                                "net/ws-client/a", view_t{}, subject, {},
                                tr::testing::test_link(g, "net/ws-client/a"), entry);
    }
    /** @brief A `:subscribers[N]` clear of producer @p i under @p subject, named by @p gen. */
    tr::graph::result_t<void> clear(std::size_t i, std::uint32_t slot, std::uint32_t gen,
                                    std::string_view subject) {
        field_path_t f = subscribers(slot);
        f.steps.set_generation(gen);
        return g.write(p[i], f, tr::view::rope_t{owned_bytes(b_clear())}, subject);
    }
};

/** @brief The acceptance rows: an owner's field write under a mount reaches the remote, and the
 *         three doors read back byte-identically, deliver alike and clear alike. */
void test_three_doors_one_edge() {
    std::printf("three doors, one edge — read-back, delivery, entry and clear:\n");
    node_t n;
    const std::vector<std::byte> record =
        b_subscriber_toward({"net", "ws-client", "b", "display", "val"});

    // Door 1: graph_t::subscribe(src, target), the owner's sugar.
    const auto e0 = n.g.subscribe(path_t("/p0"), path_t("/net/ws-client/b/display/val"));
    check(e0.has_value(), "door 1 (subscribe sugar) binds through the mount");
    // Door 2: the owner's own `:subscribers[]` field write.
    subscriber_entry_t e1{};
    check(n.owner_append(1, record, &e1).has_value(),
          "door 2 (owner field write) binds through the mount");
    // Door 3: a network write, arriving over another link.
    subscriber_entry_t e2{};
    check(n.wire_append(2, record, "peer", &e2).has_value(),
          "door 3 (wire subscribe) binds through the mount");

    const auto r0 = records_of(n.g, n.p[0]);
    const auto r1 = records_of(n.g, n.p[1]);
    const auto r2 = records_of(n.g, n.p[2]);
    check(r0.size() == 1 && r1.size() == 1 && r2.size() == 1, "each producer holds one entry");
    check(r0.size() == 1 && r0[0] == record,
          "door 1 reads back SUBSCRIBER{PATH <target>}, the target named in full");
    check(r0 == r1 && r1 == r2, "the three doors read back byte-identically");

    check(n.b.sent().empty() && n.a.sent().size() == 0, "nothing was sent before a write");
    for (const vertex_handle_t v : n.p) (void)n.g.write(v, owned({0x01, 0x00, 0x01, 0x00, 0x2A}));
    check(n.b.sent().size() == 3, "each producer write reached the mount, one delivery per door");
    check(std::all_of(n.b.sent().begin(), n.b.sent().end(),
                      [](const std::vector<std::byte>& f) {
                          return is_write_toward(f, b_path({"display", "val"}));
                      }),
          "every delivery is FWD{WRITE} to the residual /display/val");
    check(n.a.sent().empty(), "the network write delivers over the mount, not its arrival link");

    check(e1.slot == 0 && e1.generation != 0, "door 2 answers its slot and a generation");
    check(e2.slot == 0 && e2.generation != 0, "door 3 answers its slot and a generation");
    check(n.clear(1, e1.slot, e1.generation, {}).has_value() &&
              n.clear(2, e2.slot, e2.generation, {}).has_value(),
          "the owner clears doors 2 and 3 by :subscribers[N] with their generations");
    check(e0 && e0->slot == 0 && e0->generation != 0 &&
              n.clear(0, e0->slot, e0->generation, {}).has_value(),
          "door 1 answers its slot and generation, and clears by them alike");
    check(records_of(n.g, n.p[0]).empty() && records_of(n.g, n.p[1]).empty() &&
              records_of(n.g, n.p[2]).empty(),
          "every door's edge is gone after its clear");
    const std::size_t before = n.b.sent().size();
    for (const vertex_handle_t v : n.p) (void)n.g.write(v, owned({0x01, 0x00, 0x01, 0x00, 0x2B}));
    check(n.b.sent().size() == before, "and nothing delivers after the clears");
}

/** @brief Every door reports ADDED or REMOVED, with the approved subject and the entry's
 *         generation (#3447 + #3459). */
void test_every_door_is_observed() {
    std::printf("observer — every door reports, with subject and generation:\n");
    node_t n;
    std::vector<seen_t> seen;
    const tr::testing::sub_observer_guard_t guard(n.g, [&seen](const sub_event_t& e) {
        const auto t = e.target.bytes();
        seen.push_back(seen_t{e.kind, e.slot, e.generation, std::string(e.subject),
                              std::string(e.link), std::vector<std::byte>(t.begin(), t.end())});
    });
    const std::vector<std::byte> mount_rec =
        b_subscriber_toward({"net", "ws-client", "b", "display", "val"});
    using kind_t = sub_event_t::kind_t;

    check(n.g.subscribe(path_t("/p0"), path_t("/net/ws-client/b/display/val")).has_value() &&
              seen.size() == 1 && seen.back().kind == kind_t::ADDED &&
              seen.back().subject.empty() && seen.back().link.empty(),
          "subscribe(src, target) fires ADDED, the owner's empty subject and no link");
    check(!seen.empty() && seen.back().generation != 0,
          "...and the mount-routed owner edge reports a non-zero generation");

    subscriber_entry_t own{};
    check(n.owner_append(1, mount_rec, &own).has_value() && seen.size() == 2 &&
              seen.back().kind == kind_t::ADDED && seen.back().subject.empty() &&
              seen.back().generation == own.generation,
          "the owner's field write fires ADDED with the generation its door answered");

    subscriber_entry_t peer{};
    check(n.wire_append(2, mount_rec, "peer", &peer).has_value() && seen.size() == 3 &&
              seen.back().kind == kind_t::ADDED && seen.back().subject == "peer" &&
              seen.back().link == "net/ws-client/a" && seen.back().generation == peer.generation,
          "a network write fires ADDED with the peer's subject, its link and its generation");

    // An explicit-caller field write of a local edge.
    (void)n.g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    subscriber_entry_t alice{};
    check(n.g.write(n.p[0], subscribers(std::nullopt),
                    tr::view::rope_t{owned_bytes(b_subscriber_toward({"t"}))}, "alice", nullptr, {},
                    {}, &alice)
                  .has_value() &&
              seen.size() == 4 && seen.back().subject == "alice" &&
              seen.back().generation == alice.generation && alice.generation != 0,
          "an explicit-caller write fires ADDED with that subject and its generation");

    auto sink = [](const tr::graph::value_t&) {};
    const auto cb = n.g.subscribe(path_t("/p1"), sink);
    check(cb.has_value() && seen.size() == 5 && seen.back().kind == kind_t::ADDED &&
              seen.back().generation != 0 && seen.back().generation == cb->entry().generation,
          "the callback sugar fires ADDED with the owner edge's own generation (#3429)");
    check(cb.has_value() && n.g.unsubscribe(*cb).has_value() && seen.size() == 6 &&
              seen.back().kind == kind_t::REMOVED && seen.back().subject.empty() &&
              seen.back().generation == cb->entry().generation,
          "unsubscribe() fires REMOVED under the owner's empty subject, with that generation");

    check(n.clear(2, peer.slot, peer.generation, "peer").has_value() && seen.size() == 7 &&
              seen.back().kind == kind_t::REMOVED && seen.back().subject == "peer" &&
              seen.back().generation == peer.generation,
          "a peer's [N] clear fires REMOVED with its subject and the generation the clear named");
    check(n.clear(1, own.slot, own.generation, {}).has_value() && seen.size() == 8 &&
              seen.back().kind == kind_t::REMOVED && seen.back().subject.empty() &&
              seen.back().generation == own.generation,
          "the owner's [N] clear fires REMOVED with the cleared entry's generation");
}

/** @brief The owner's subscribe through a mount is trusted (ADR-0049); a network write of the
 *         same record is still gated. */
void test_owner_is_trusted_network_is_gated() {
    std::printf("gate — the owner is trusted through a mount, a network write is gated:\n");
    node_t n;
    n.g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
                 {&tr::testing::caller_is_subject_into, nullptr});
    const std::string_view admin = "admin";
    const tr::graph::ace_t ace{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = tr::graph::kAceInherit,
        .subject = std::as_bytes(std::span<const char>(admin.data(), admin.size())),
        .access_mask = tr::graph::kAceRights,
        .expires_ns = 0,
    };
    const auto acl = tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1));
    check(n.g.write(path_t("/p0:acl"), tr::testing::make_value(acl)).has_value(),
          "/p0 admits `admin` alone");
    check(n.g.subscribe(path_t("/p0"), path_t("/net/ws-client/b/display/val")).has_value(),
          "the owner subscribes through the mount: trusted, not gated as the mount's name");
    (void)n.g.write(path_t("/p0"), owned({0x01, 0x00, 0x01, 0x00, 0x2A}));
    check(n.b.sent().size() == 1 && is_write_toward(n.b.sent().back(), b_path({"display", "val"})),
          "and the producer's write reaches the mount under the admin-only ACL");
    const auto denied = n.wire_append(0, b_subscriber_toward({"net", "ws-client", "b", "other"}),
                                      "intruder", nullptr);
    check(!denied && denied.error() == status_t::PERMISSION_DENIED,
          "a network write of a mount target is still gated under its subject");
}

/** @brief `expire_subscriptions`, the owner's sweep of edges whose subject lost READ, reports
 *         each edge it clears as a `REMOVED` under the owner's empty subject (#3447). */
void test_expire_sweep_is_observed() {
    std::printf("observer — the owner's expiry sweep reports what it clears:\n");
    node_t n;
    n.g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
                 {&tr::testing::caller_is_subject_into, nullptr});
    (void)n.g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    const auto acl_for = [](std::string_view who) {
        const tr::graph::ace_t ace{
            .type = tr::graph::ace_type_t::ALLOW,
            .flags = tr::graph::kAceInherit,
            .subject = std::as_bytes(std::span<const char>(who.data(), who.size())),
            .access_mask = tr::graph::kAceRights,
            .expires_ns = 0,
        };
        return tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1));
    };
    check(n.g.write(path_t("/p0:acl"), tr::testing::make_value(acl_for("peer"))).has_value() &&
              n.g.write(path_t("/t:acl"), tr::testing::make_value(acl_for("peer"))).has_value(),
          "`peer` holds both rights on /p0 and /t");
    subscriber_entry_t e{};
    check(n.g.write(n.p[0], subscribers(std::nullopt),
                    tr::view::rope_t{owned_bytes(b_subscriber_toward({"t"}))}, "peer", nullptr, {},
                    {}, &e)
              .has_value(),
          "peer subscribes /p0 -> /t");
    std::vector<seen_t> seen;
    const tr::testing::sub_observer_guard_t guard(n.g, [&seen](const sub_event_t& ev) {
        seen.push_back(seen_t{
            ev.kind, ev.slot, ev.generation, std::string(ev.subject), std::string(ev.link), {}});
    });
    check(n.g.write(path_t("/p0:acl"), tr::testing::make_value(acl_for("admin"))).has_value(),
          "the owner takes READ on /p0 away from `peer`");
    const auto cleared = n.g.expire_subscriptions();
    check(cleared.has_value() && *cleared == 1, "the sweep clears peer's edge");
    check(seen.size() == 1 && seen[0].kind == sub_event_t::kind_t::REMOVED &&
              seen[0].subject.empty() && seen[0].generation == e.generation,
          "and reports one REMOVED, the owner's empty subject, the edge's generation");
}

/** @brief A source over the heap that keeps a running total of the bytes it has lent out. */
class live_bytes_source_t final : public tr::mem::block_source_t {
   public:
    live_bytes_source_t() noexcept : block_source_t("subscriber_door_live") {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        void* const p = tr::mem::heap_source().try_alloc(bytes, align);
        if (p != nullptr) live_ += static_cast<std::ptrdiff_t>(bytes);
        return p;
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        live_ -= static_cast<std::ptrdiff_t>(bytes);
        tr::mem::heap_source().release(p, bytes, align);
    }
    /** @brief The bytes lent out now. */
    [[nodiscard]] std::ptrdiff_t live() const noexcept { return live_; }

   private:
    std::ptrdiff_t live_ = 0;
};

/**
 * @brief The RAM row: what one owner edge costs, a local target against a target under a mount,
 *        with the graph AND every router plane drawing from one counting source, so a record
 *        drawn on either side of the seam is counted. Printed for the PR's before/after table;
 *        the mount-routed edge's stored record is `SUBSCRIBER{PATH <full key>}`, 8 B of headers
 *        plus the key.
 */
void test_owner_edge_bytes() {
    std::printf("RAM — one owner edge, local target vs mount target, every plane counted:\n");
    live_bytes_source_t src;
    tr::mem::source_backend_t backend(src);
    graph_t g(src);
    fwd_router_t router(
        g,
        {.link_src = &src, .rx = &src, .flat = &backend, .egress = &backend, .retained = &backend});
    fake_link_t b;
    (void)router.attach_link("net/ws-client/b", b);
    const vertex_handle_t local = g.register_vertex(path_t("/pl"), role_t::STORED_VALUE);
    const vertex_handle_t mount = g.register_vertex(path_t("/pm"), role_t::STORED_VALUE);
    // A first edge on each producer pays its edge block and the link's interning; the second
    // is the per-edge cost.
    (void)g.subscribe(path_t("/pl"), path_t("/display/zero"));
    (void)g.subscribe(path_t("/pm"), path_t("/net/ws-client/b/display/zero"));
    const std::ptrdiff_t at0 = src.live();
    check(g.subscribe(path_t("/pl"), path_t("/display/val")).has_value(), "a local-target edge");
    const std::ptrdiff_t at1 = src.live();
    check(g.subscribe(path_t("/pm"), path_t("/net/ws-client/b/display/val")).has_value(),
          "a mount-routed edge");
    const std::ptrdiff_t at2 = src.live();
    const std::ptrdiff_t local_bytes = at1 - at0;
    const std::ptrdiff_t mount_bytes = at2 - at1;
    std::printf("  RAM-ROW local-target edge: %td B; mount-routed edge: %td B\n", local_bytes,
                mount_bytes);
    // The same fixture on the tree before #3447, through `subscribe_toward` for the mount edge,
    // measured 184 B and 307 B on x86-64 (core-ci run 52221322038), with a subscriber_t of 80 B.
    // The one-pointer target key (#3429) takes 8 B off subscriber_t, and so off each edge: 176 B
    // and 299 B on the same tree (this fixture measured 176 B and 316 B after #3447, core-ci run
    // 52618638581, the mount row 8 B under its 324 B before the rebase). The maintainer's budget
    // on #3447: a local-target edge unchanged, a mount-routed one at most 48 B more. The 48 B
    // published entry (#3509) takes 8 B off each edge: 168 B and 291 B on the same tree. One
    // edge record (#3564) puts the local target's graph, element 0 and caller length beside its
    // key, +24 B, and takes 16 B off its published entry: 176 B.
    if constexpr (sizeof(void*) == 8) {
        constexpr std::ptrdiff_t kBeforeLocal = 176;
        constexpr std::ptrdiff_t kBeforeMount = 291;
        check(local_bytes == kBeforeLocal, "a local-target edge costs exactly what it did (" +
                                               std::to_string(local_bytes) +
                                               " B, pinned at 176 B)");
        check(mount_bytes <= kBeforeMount + 48, "a mount-routed edge costs at most 48 B more (" +
                                                    std::to_string(mount_bytes) + " B, was 291 B)");
    }
    const auto recs = records_of(g, mount);
    const std::vector<std::byte> want =
        b_subscriber_toward({"net", "ws-client", "b", "display", "val"});
    check(recs.size() == 2 && recs[1] == want && want.size() == 8 + 28,
          "the mount-routed record is SUBSCRIBER{PATH <key>}: 8 B of headers + the 28 B key");
    check(records_of(g, local).size() == 2, "the local producer holds its two edges");
}

}  // namespace

int main() {
    std::printf("one door for subscriber edges (#3447, #3459):\n");
    test_single_hop();
    test_multi_hop_residual();
    test_rejections();
    test_mount_carry_never_scans();
    test_three_doors_one_edge();
    test_every_door_is_observed();
    test_owner_is_trusted_network_is_gated();
    test_expire_sweep_is_observed();
    test_owner_edge_bytes();
    return tr::testing::summary("subscriber_door");
}
