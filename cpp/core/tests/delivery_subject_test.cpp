/**
 * @file
 * @brief Whom a subscription edge's delivery is judged as (#3285): the writer's own subject
 *        for every edge a link carried, nobody for an edge the owner wired.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Each delivery into a local target passes the target's WRITE gate under the subject the edge
 * was admitted under (docs/reference/05 §`0x0A`, the two-ACL gate of ADR-0026). The empty
 * caller context is the owner's, which every gate trusts. So the one property that keeps a
 * peer from minting an edge that is never judged is that no door a link drives stores an
 * empty subject. The oracle here is the subject hook itself: a delivery that is judged calls
 * it with the edge's stored subject, and a trusted one does not call it at all. Assertions:
 *
 *   - the `:subscribers[]` append, the `:subscribers[N]` replace and the remote subscribe a
 *     link carried each store the writer's subject, by link name and by a per-peer subject a
 *     terminus derived, and never an empty one;
 *   - a SUBSCRIBER record that carries a forged capability ACL or a `subscriber_id` naming
 *     another party, or an empty one, changes nothing: the record has no subject field;
 *   - the router refuses a link with an empty name, so no frame reaches the terminus as the
 *     owner, and a frame through a router link is judged under that link's name;
 *   - an edge the owner wired with `subscribe(src, target)` is delivered N times with the hook
 *     installed and the hook is called zero times;
 *   - after the target's and the producer's ACLs change, that edge is judged again nowhere:
 *     it still delivers, and `expire_subscriptions` leaves it alone, while an edge admitted
 *     under a peer's subject is dropped by the same change (the check is not vacuous);
 *   - a trusted delivery that overlaps `set_hook` republishes of the subject hook is never
 *     dropped (a TSan target).
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <initializer_list>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::acl_right_t;
using tr::graph::fwd_op_t;
using tr::graph::graph_hooks_t;
using tr::graph::graph_t;
using tr::graph::op_resolver_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::view::rope_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::b_fwd;
using tr::testing::b_path;
using tr::testing::check;
using tr::testing::make_value;

using bytes_t = std::vector<std::byte>;

/** @brief Every caller context the subject hook was asked to name, in order. */
struct hook_log_t {
    std::mutex m;                      /**< @brief Guards @ref callers. */
    std::vector<std::string> callers;  /**< @brief The contexts, in call order. */
    std::atomic<std::size_t> calls{0}; /**< @brief How many times the hook ran. */

    /** @brief Forget everything logged so far. */
    void reset() {
        const std::lock_guard lock(m);
        callers.clear();
        calls.store(0, std::memory_order_relaxed);
    }
    /** @brief The logged contexts. */
    std::vector<std::string> taken() {
        const std::lock_guard lock(m);
        return callers;
    }
};

/** @brief The identity hook (the caller context is the subject), logging each call. */
std::expected<void, tr::wire::err_t> logging_hook(void* ctx, std::string_view caller,
                                                  tr::mem::bytes_t& out, std::uint64_t&) {
    auto* log = static_cast<hook_log_t*>(ctx);
    log->calls.fetch_add(1, std::memory_order_relaxed);
    {
        const std::lock_guard lock(log->m);
        log->callers.emplace_back(caller);
    }
    return tr::testing::subject_into(out, caller);
}

/** @brief One ACE: @p subject granted @p mask. */
struct ace_spec_t {
    std::string_view subject;
    std::uint32_t mask;
};

/** @brief An ACL TLV of ALLOW ACEs, through the typed surface the `:acl` door parses. */
bytes_t make_acl(std::initializer_list<ace_spec_t> aces) {
    std::vector<tr::graph::ace_t> typed;
    for (const ace_spec_t& a : aces)
        typed.push_back(tr::graph::ace_t{.type = tr::graph::ace_type_t{},
                                         .flags = 0,
                                         .subject = tr::graph::subject_of(a.subject),
                                         .access_mask = a.mask,
                                         .expires_ns = 0});
    return tr::graph::encode_acl(typed);
}

constexpr std::uint32_t kRead = static_cast<std::uint32_t>(acl_right_t::READ);
constexpr std::uint32_t kWrite = static_cast<std::uint32_t>(acl_right_t::WRITE);

/** @brief A one-byte VALUE TLV. */
bytes_t value_u8(std::uint8_t v) {
    const std::byte b{v};
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::span<const std::byte>(&b, 1));
    return out;
}

/** @brief SUBSCRIBER{ PATH @p target, @p extra... } — @p extra is appended to the body, and an
 *         empty @p target is no PATH at all: the writer itself. */
bytes_t subscriber(std::string_view target, std::span<const std::byte> extra = {}) {
    bytes_t body = target.empty() ? bytes_t{} : b_path({target});
    body.insert(body.end(), extra.begin(), extra.end());
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, body);
    return out;
}

/** @brief FIELD{ NAME "subscribers", [VALUE u32 index], VALUE u8 ELEMENT }. */
bytes_t subscribers_field(bool indexed, std::uint32_t n = 0) {
    bytes_t body;
    tr::wire::emit_name(body, "subscribers");
    if (indexed) {
        const std::byte idx[4] = {std::byte(n & 0xFFU), std::byte((n >> 8) & 0xFFU),
                                  std::byte((n >> 16) & 0xFFU), std::byte((n >> 24) & 0xFFU)};
        tr::wire::emit_tlv(body, type_t::VALUE, opt_t{}, idx);
    }
    const std::byte mode[1] = {std::byte{1}};  // ELEMENT: `[]`, or `[N]` with an index
    tr::wire::emit_tlv(body, type_t::VALUE, opt_t{}, mode);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

/** @brief The flat bytes stored at @p p, empty when there are none. */
bytes_t stored(graph_t& g, const char* p) {
    const auto r = g.read(path_t(p));
    if (!r) return {};
    bytes_t out;
    for (const tr::view::view_t& l : (*r)->links())
        out.insert(out.end(), l.bytes().begin(), l.bytes().end());
    return out;
}

/** @brief Write one byte to @p p as the owner. */
bool owner_write(graph_t& g, const char* p, std::uint8_t x) {
    return g.write(path_t(p), rope_t{make_value(value_u8(x))}).has_value();
}

/** @brief Decode @p fwd and resolve it as arriving over @p inbound. */
bool resolve(op_resolver_t& r, std::span<const std::byte> fwd, tr::graph::inbound_ref_t inbound) {
    const auto arena = tr::wire::decode_into(fwd, tr::mem::heap_source());
    if (!arena) return false;
    const auto reply = r.resolve(*arena, inbound);
    if (!reply) return false;
    // The reply is a FWD{REPLY} whose fourth child is the reply kind (RFC-0002 §C).
    const tr::view::view_t flat = reply->flatten();
    const auto dec = tr::wire::decode(flat.bytes());
    if (!dec || dec->children.size() < 4) return false;
    return static_cast<tr::graph::reply_kind_t>(tr::detail::load_le<std::uint8_t>(
               dec->children[3].payload)) == tr::graph::reply_kind_t::RESULT;
}

/** @brief The links a router-less resolver carries: all over one connection vertex. */
struct conn_t {
    std::uint32_t slot = 0; /**< @brief The connection vertex's graph slot. */
};

/** @brief Install on @p r a link supplier that answers @p c's one connection vertex. */
void carry_conn(op_resolver_t& r, const conn_t& c) {
    r.on_link_id(
        [](void* ctx, const tr::graph::inbound_ref_t&) {
            return tr::graph::carried_link_t{
                .link = {.conn = static_cast<const conn_t*>(ctx)->slot, .peer = {}}};
        },
        const_cast<conn_t*>(&c));
}

/**
 * @brief Write the producer as the owner and return the contexts the hook judged the
 *        resulting deliveries under (the owner's write itself calls no hook).
 */
std::vector<std::string> judged_on_write(graph_t& g, hook_log_t& log, std::uint8_t x) {
    log.reset();
    check(owner_write(g, "/p", x), "the owner writes the producer");
    return log.taken();
}

/** @brief True iff every entry of @p got equals @p want and there is at least one. */
bool all_are(const std::vector<std::string>& got, std::string_view want) {
    if (got.empty()) return false;
    for (const std::string& s : got)
        if (s != want) return false;
    return true;
}

/**
 * @brief The subjects the graph's edges were admitted under, in slot order: each edge that a
 *        link carried is judged once by `expire_subscriptions`, under its stored subject. An
 *        edge stored with the empty context would call no hook, so an exact compare also
 *        proves no edge is stored empty. Nothing is cleared: no producer here has an ACL.
 */
std::vector<std::string> admitted_subjects(graph_t& g, hook_log_t& log) {
    log.reset();
    const auto cleared = g.expire_subscriptions();
    check(cleared.has_value() && *cleared == 0, "expire_subscriptions judges and clears nothing");
    return log.taken();
}

/** @brief A router-less node: the logging hook, a resolver and one open connection vertex. */
struct node_t {
    hook_log_t log;            /**< @brief What the subject hook was asked. */
    graph_t g;                 /**< @brief The node's graph. */
    op_resolver_t resolver{g}; /**< @brief The FWD terminus every link feeds. */
    conn_t conn;               /**< @brief The connection vertex every link arrives over. */

    node_t() {
        g.set_hook(&graph_hooks_t::subject_lookup, {logging_hook, &log});
        carry_conn(resolver, conn);
        conn.slot = g.vertex_slot(g.register_vertex(path_t("/net/l"), role_t::STORED_VALUE))->index;
        (void)g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    }
    /** @brief A `:subscribers[]` append of a SUBSCRIBER{@p extra} over @p from, from `/<back>`. */
    bool append(std::string_view back, tr::graph::inbound_ref_t from,
                std::span<const std::byte> extra = {}) {
        return resolve(resolver,
                       b_fwd(fwd_op_t::WRITE, b_path({"p"}), b_path({back}),
                             subscribers_field(false), subscriber({}, extra)),
                       from);
    }
    /** @brief A `:subscribers[@p n]` replace with an edge into the LOCAL vertex @p target. */
    bool replace(std::uint32_t n, std::string_view target, tr::graph::inbound_ref_t from,
                 std::span<const std::byte> extra = {}) {
        const std::string p = "/" + std::string(target);
        (void)g.register_vertex(path_t(p.c_str()), role_t::STORED_VALUE);
        return resolve(resolver,
                       b_fwd(fwd_op_t::WRITE, b_path({"p"}), b_path({"ret"}),
                             subscribers_field(true, n), subscriber(target, extra)),
                       from);
    }
};

using strings_t = std::vector<std::string>;

void test_wire_doors_store_the_writers_subject() {
    std::printf("every door a link drives stores the writer's subject, never an empty one:\n");
    node_t n;

    // The remote subscribe: a `:subscribers[]` append a link carried, delivering back over it.
    check(n.append("sink", "link-a"), "a remote :subscribers[] append from link-a is admitted");
    check(admitted_subjects(n.g, n.log) == strings_t{"link-a"},
          "…and its edge is stored under link-a, the writer's subject");

    // The `:subscribers[0]` replace a link carried, into a local target: the new edge is the
    // replacing writer's, and its deliveries are judged under that writer.
    check(n.replace(0, "u", "link-b"), "a remote :subscribers[0] replace from link-b is admitted");
    check(admitted_subjects(n.g, n.log) == strings_t{"link-b"},
          "…and the replacing edge is stored under link-b, the replacing writer's subject");
    const strings_t judged = judged_on_write(n.g, n.log, 2);
    check(stored(n.g, "/u") == value_u8(2), "…and it delivers into /u");
    check(all_are(judged, "link-b"), "…each delivery judged under link-b");

    // A per-peer subject a terminus derived (a bus or a FLAT listener's writer): the edge
    // stores the derived subject; a supplier that names nobody falls back to the link name.
    struct supplier_t {
        std::string_view answer;
    } supplier{"peer-7"};
    n.resolver.on_peer_subject(
        [](void* ctx, const tr::graph::inbound_ref_t&, std::span<char>) {
            return static_cast<const supplier_t*>(ctx)->answer;
        },
        &supplier);
    tr::graph::inbound_ref_t from_peer{"bus-a"};
    from_peer.peer = tr::net::peer_handle_t{7, 1};
    check(n.append("sink7", from_peer), "a per-peer append over bus-a is admitted");
    check(admitted_subjects(n.g, n.log) == strings_t{"link-b", "peer-7"},
          "…and is stored under the derived subject peer-7");
    supplier.answer = {};
    check(n.append("sink8", from_peer), "an append whose supplier names nobody is admitted");
    check(admitted_subjects(n.g, n.log) == strings_t{"link-b", "peer-7", "bus-a"},
          "…and is stored under the link name bus-a, never empty");
    n.resolver.on_peer_subject(nullptr, nullptr);
}

void test_forged_record_fields_change_nothing() {
    std::printf("a SUBSCRIBER record cannot name the edge's subject:\n");
    // The optional children a writer controls: a capability ACL whose ACE names another
    // party, and a subscriber_id spelling that party or nothing. None is the edge's subject.
    const bytes_t cap = make_acl({{.subject = "link-owner", .mask = kRead | kWrite}});
    bytes_t forged_named = cap;
    tr::wire::emit_name(forged_named, "link-owner");
    bytes_t forged_empty;
    tr::wire::emit_tlv(forged_empty, type_t::NAME, opt_t{}, std::span<const std::byte>{});
    for (const bytes_t* extra : {&forged_named, &forged_empty}) {
        node_t n;
        const bool appended = n.append("sink", "link-x", *extra);
        check(!appended || admitted_subjects(n.g, n.log) == strings_t{"link-x"},
              "a forged append is refused, or stored under link-x alone");
        if (!appended) check(n.append("sink", "link-x"), "…a plain one seeds the slot");
        const bool replaced = n.replace(0, "t", "link-x", *extra);
        if (!replaced) {
            check(true, "a forged replace is refused outright");
            continue;
        }
        check(admitted_subjects(n.g, n.log) == strings_t{"link-x"},
              "a forged replace is stored under link-x alone");
        const strings_t judged = judged_on_write(n.g, n.log, 9);
        check(stored(n.g, "/t") == value_u8(9) && all_are(judged, "link-x"),
              "…and its deliveries are judged under link-x alone");
    }
}

/** @brief An in-memory point-to-point link that records sends and injects frames. */
class p2p_link_t final : public transport_t {
   public:
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    /** @brief Poke one inbound frame into the router-installed receiver. */
    void inject(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }
};

void test_router_links_carry_a_name() {
    std::printf("the router names every link, so no frame reaches the terminus as the owner:\n");
    hook_log_t log;
    graph_t g;
    g.set_hook(&graph_hooks_t::subject_lookup, {logging_hook, &log});
    fwd_router_t router(g);
    p2p_link_t nameless;
    check(!router.add_child("", nameless), "add_child refuses a link with an empty name");
    check(!router.attach_link("", nameless), "attach_link refuses it too");

    p2p_link_t cli;
    check(router.attach_link("cli", cli), "a named link attaches");
    (void)g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t2"), role_t::STORED_VALUE);
    // Seed slot 0 with an append, then replace it with an edge into a local target (the
    // field-write door), each frame arriving over the link.
    cli.inject(b_fwd(fwd_op_t::WRITE, b_path({"p"}), b_path({"cli"}), subscribers_field(false),
                     subscriber("t")));
    cli.inject(b_fwd(fwd_op_t::WRITE, b_path({"p"}), b_path({"cli"}), subscribers_field(true, 0),
                     subscriber("t2")));
    const std::vector<std::string> judged = judged_on_write(g, log, 5);
    check(stored(g, "/t2") == value_u8(5), "the edge the link installed delivers into /t2");
    check(all_are(judged, "cli"), "…judged under the link's name, cli");
}

void test_owner_edge_is_never_judged() {
    std::printf("an owner-wired edge is delivered without calling the subject hook:\n");
    hook_log_t log;
    graph_t g;
    g.set_hook(&graph_hooks_t::subject_lookup, {logging_hook, &log});
    (void)g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    // The target admits one writer, and it is not the owner's edge.
    check(
        g.write(path_t("/t:acl"), rope_t{make_value(make_acl({{.subject = "w", .mask = kWrite}}))})
            .has_value(),
        "the owner restricts /t to the writer w");
    check(g.subscribe(path_t("/p"), path_t("/t")).has_value(), "the owner wires /p -> /t");
    log.reset();
    const auto denied_before = g.delivery_drops().denied;
    constexpr std::uint8_t kDeliveries = 64;
    bool all = true;
    for (std::uint8_t n = 1; n <= kDeliveries; ++n)
        all &= owner_write(g, "/p", n) && stored(g, "/t") == value_u8(n);
    check(all, "every one of 64 writes is delivered into /t");
    check(log.calls.load() == 0, "…and the subject hook ran zero times");
    check(g.delivery_drops().denied == denied_before, "…and no delivery was denied");
}

void test_owner_edge_is_not_rejudged_after_acl_change() {
    std::printf("an ACL change re-judges no owner-wired edge, at the change or at delivery:\n");
    node_t n;
    (void)n.g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    // The control first, in slot 0: an edge link-a placed into the local /peer, which the
    // same change withdraws. Then the owner's edge, in slot 1.
    check(n.append("sink", "link-a") && n.replace(0, "peer", "link-a"),
          "link-a subscribes /p -> /peer");
    check(n.g.subscribe(path_t("/p"), path_t("/t")).has_value(), "the owner wires /p -> /t");
    check(owner_write(n.g, "/p", 1) && stored(n.g, "/t") == value_u8(1) &&
              stored(n.g, "/peer") == value_u8(1),
          "both edges deliver before the change");

    // The change: both targets and the producer now name only a party neither edge is.
    const bytes_t nobody = make_acl({{.subject = "nobody", .mask = kRead | kWrite}});
    check(n.g.write(path_t("/t:acl"), rope_t{make_value(nobody)}).has_value() &&
              n.g.write(path_t("/peer:acl"), rope_t{make_value(nobody)}).has_value() &&
              n.g.write(path_t("/p:acl"), rope_t{make_value(nobody)}).has_value(),
          "the owner rewrites /t, /peer and /p to admit only `nobody`");

    n.log.reset();
    check(owner_write(n.g, "/p", 2) && stored(n.g, "/t") == value_u8(2),
          "the owner-wired edge still delivers into /t");
    check(stored(n.g, "/peer") == value_u8(1), "…while link-a's edge into /peer is dropped");
    check(n.log.taken() == strings_t{"link-a"},
          "…and the hook judged link-a's delivery alone, never the owner's");

    n.log.reset();
    const auto cleared = n.g.expire_subscriptions();
    check(cleared.has_value() && *cleared == 1,
          "expire_subscriptions clears link-a's edge (READ on /p withdrawn) and only that one");
    check(n.log.taken() == strings_t{"link-a"}, "…judging link-a's edge alone");
    n.log.reset();
    check(owner_write(n.g, "/p", 3) && stored(n.g, "/t") == value_u8(3),
          "the owner-wired edge still delivers after expire_subscriptions");
    check(n.log.calls.load() == 0, "…with the hook not called at all");
}

/** @brief A second identity hook, so a republish swaps the function, not only the ctx. */
std::expected<void, tr::wire::err_t> other_hook(void* ctx, std::string_view caller,
                                                tr::mem::bytes_t& out, std::uint64_t& now) {
    return logging_hook(ctx, caller, out, now);
}

void test_trusted_delivery_survives_hook_republish() {
    std::printf("a trusted delivery that overlaps subject-hook republishes is never dropped:\n");
    hook_log_t log;
    graph_t g;
    g.set_hook(&graph_hooks_t::subject_lookup, {logging_hook, &log});
    (void)g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    check(g.subscribe(path_t("/p"), path_t("/t")).has_value(), "the owner wires /p -> /t");
    const auto denied_before = g.delivery_drops().denied;

    std::atomic<bool> stop{false};
    std::thread republisher([&] {
        bool flip = false;
        while (!stop.load(std::memory_order_acquire)) {
            g.set_hook(&graph_hooks_t::subject_lookup, {flip ? logging_hook : other_hook, &log});
            flip = !flip;
        }
    });
    constexpr int kWrites = 20000;
    bool all = true;
    for (int n = 0; n < kWrites; ++n) {
        const auto x = static_cast<std::uint8_t>(n & 0xFF);
        all &= owner_write(g, "/p", x) && stored(g, "/t") == value_u8(x);
    }
    stop.store(true, std::memory_order_release);
    republisher.join();
    check(all, "every write overlapping the republishes is delivered into /t");
    check(g.delivery_drops().denied == denied_before, "…and none was counted denied");
}

}  // namespace

int main() {
    test_wire_doors_store_the_writers_subject();
    test_forged_record_fields_change_nothing();
    test_router_links_carry_a_name();
    test_owner_edge_is_never_judged();
    test_owner_edge_is_not_rejudged_after_acl_change();
    test_trusted_delivery_survives_hook_republish();
    return tr::testing::summary("delivery_subject");
}
