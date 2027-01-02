/**
 * @file
 * @brief The session-admission seam (#1841): a per-session subscribe check before the edge is
 *        added, and a per-session teardown event.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Before this, an embedder could not hold each session to its own subscription budget: the
 * subscription observer runs after the edge is admitted and is keyed by the caller context,
 * which collapses to the bound subject, so every session of one subject shared one key. Here
 * an embedder installs a budget of `kBudget` subscriptions per session, entirely in its own
 * state, and:
 *
 * 1. a session that subscribes `kBudget + 1` times has the last refused with `BACKPRESSURE`,
 *    and the first `kBudget` stay — each one still delivers;
 * 2. a second session of the SAME subject gets its own `kBudget`;
 * 3. the session's departure (`evict_link_edges`, which `fwd_router_t::link_down` and a bus
 *    peer's departure both run) fires one `END`, the embedder refunds all `kBudget` there, and
 *    the session can subscribe again;
 * 4. every edge that ends one at a time gives its charge back with one `RELEASE`: an admission
 *    the graph then refused (a `:subscribers[N]` replace whose slot was cleared and reused after
 *    the slot gate), a clear, a replace's
 *    displaced edge and the producer's retirement — so subscribe/unsubscribe
 *    churn and repeated `[0]` replaces never exhaust the budget;
 * 5. a local subscription has no session and is never offered;
 * 6. with no hook installed every subscription is admitted, exactly as before;
 * 7. the subscription observer names, beside the link the op arrived over, the session the edge
 *    is charged to (#3376): an `ADDED` and the later `REMOVED` carry the string the `ADMIT`
 *    and the `END` carry, and an owner's edge, which has no session, is removed with an empty
 *    one.
 *
 * Every vector fails with the production change reverted: the seam does not exist, so this file
 * does not compile. In a build without `kSessionAdmission` the vectors are skipped, and the
 * `static_assert` below pins that installing the hook there does not compile. The no-hook build's
 * cost is a compile-time claim (`config_t:: kSessionAdmission` off folds every read away) and
 * `edge_view_t`'s size is pinned by the `static_assert` in subscriber.hpp, which this change leaves
 * alone.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using tr::graph::field_path_t;
using tr::graph::field_step_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::session_event_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::make_value;

/** @brief The per-session budget the embedder enforces. */
constexpr int kBudget = 3;

/** @brief A SUBSCRIBER TLV whose PATH names the producer's own vertex @p marker. */
std::vector<std::byte> b_subscriber(std::string_view marker) {
    std::vector<std::byte> path_body;
    (void)tr::wire::emit_path_segment(path_body, marker);
    std::vector<std::byte> body;
    tr::wire::emit_tlv(body, type_t::PATH, opt_t{}, path_body);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, body);
    return out;
}

/** @brief A PATH TLV naming @p link, then @p at — the return route a subscribe arrives with. */
std::vector<std::byte> b_route(std::string_view link, std::string_view at) {
    std::vector<std::byte> body;
    (void)tr::wire::emit_path_segment(body, link);
    (void)tr::wire::emit_path_segment(body, at);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/**
 * @brief One wire subscribe at @p v over session @p link, as subject @p subject.
 *
 * The record names no target, so it means the return route. Each call has one of its own, so it is
 * a new subscription and not a retry of an earlier one (a retry installs nothing, RFC-0030 §9.7
 * rule 2); @p target names one instead.
 * @return The admission's status; `nullopt` for an admitted subscription.
 */
std::optional<status_t> wire_sub(graph_t& g, vertex_handle_t v, std::string_view link,
                                 std::string_view subject, std::string target = {}) {
    static int next = 0;
    if (target.empty()) target = "t" + std::to_string(next++);
    const auto r =
        g.subscribe_wire(v, make_value({0x04, 0x40, 0x00, 0x00}), make_value(b_route(link, target)),
                         link, {}, subject, {}, tr::testing::test_link(link));
    if (r) return std::nullopt;
    return r.error();
}

/** @brief The embedder: a per-session budget kept in its own state, and what it was told. */
struct budget_t {
    std::map<std::string, int> charged; /**< @brief Charges per session. */
    std::vector<std::string> ends;      /**< @brief Every `END`'s session, in order. */
    std::vector<std::string> callers;   /**< @brief Every `ADMIT`'s caller, in order. */
    std::vector<std::string> admits;    /**< @brief Every `ADMIT`'s session, in order. */
    std::vector<std::string> producers; /**< @brief Every `ADMIT`'s producer key, in order. */
    int underflows = 0;                 /**< @brief `RELEASE`s with nothing charged. */
    int releases = 0;                   /**< @brief How many `RELEASE`s arrived. */
    /** @brief Run on another thread, and waited for, inside the `ADMIT` numbered @ref race_at
     *         (1-based). The hook itself must not re-enter the graph; this thread may. */
    std::function<void()> race;
    std::size_t race_at = 0; /**< @brief Which `ADMIT` runs @ref race; 0 for none. */

    /** @brief The installed hook. */
    static bool hook(void* ctx, const session_event_t& e) {
        auto& self = *static_cast<budget_t*>(ctx);
        const std::string session(e.session);
        switch (e.kind) {
            case session_event_t::kind_t::ADMIT:
                self.callers.emplace_back(e.caller);
                self.admits.push_back(session);
                if (self.race && self.callers.size() == self.race_at) std::thread(self.race).join();
                self.producers.emplace_back(
                    reinterpret_cast<const char*>(e.producer.bytes().data()),
                    e.producer.bytes().size());
                if (self.charged[session] >= kBudget) return false;
                ++self.charged[session];
                return true;
            case session_event_t::kind_t::RELEASE:
                // Floored at zero, as the contract asks: a RELEASE may trail its session's END.
                ++self.releases;
                if (self.charged[session] == 0)
                    ++self.underflows;
                else
                    --self.charged[session];
                return true;
            case session_event_t::kind_t::END:
                self.ends.push_back(session);
                self.charged.erase(session);
                return true;
        }
        return true;
    }
};

/** @brief Whether @p H's session-admission member has a `fn` to install. */
template <class H>
concept has_session_hook = requires(H h) { h.session_admission.fn; };

/** @brief A build without the seam has no `fn` to install: naming it does not compile. */
static_assert(tr::graph::kSessionAdmission == has_session_hook<tr::graph::graph_hooks_t>,
              "graph_hooks_t::session_admission has a fn exactly when kSessionAdmission is on");

/**
 * @brief Install @p b's hook on @p g (or clear the seam, for null).
 *
 * The member is only a `{fn, ctx}` pair when the build has the seam, so the assignment sits in
 * a generic lambda's `if constexpr`: it is compiled where the member has a `fn`, and this file
 * still builds (and skips) where it does not.
 */
void install(graph_t& g, budget_t* b) {
    // The sessions this file's edges name, by the pair each stores (#1941).
    static const std::vector<std::string> kSessions{"s1", "s2", "s3"};
    tr::testing::name_test_links(g, kSessions);
    [&g, b](const auto& hook) {
        using hook_t = std::remove_cvref_t<decltype(hook)>;
        if constexpr (requires { hook.fn; })
            g.set_hook(&tr::graph::graph_hooks_t::session_admission,
                       hook_t{b != nullptr ? &budget_t::hook : nullptr, b});
    }(tr::graph::graph_hooks_t{}.session_admission);
}

/** @brief An empty `STATUS` — the `:subscribers[N]` clear sentinel. */
std::vector<std::byte> b_clear() {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::STATUS, opt_t{}, std::span<const std::byte>{});
    return out;
}

/** @brief The `:subscribers[N]` field, or the `:subscribers[]` append for no @p slot. */
field_path_t subscribers(std::optional<std::uint16_t> slot) {
    field_path_t f;
    (void)f.steps.push_back(field_step_t{.name = "subscribers",
                                         .indexed = true,
                                         .append = !slot.has_value(),
                                         .index = slot.value_or(0)});
    return f;
}

/** @brief Vectors 1-3 and 6: the budget per session, its refund at departure, and no hook. */
void test_budget_per_session() {
    graph_t g;
    const vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    std::map<std::uint32_t, int> delivered;
    const tr::testing::remote_sink_guard_t sink(
        g, [&](const tr::graph::remote_delivery_t& d, const tr::graph::value_t&) {
            ++delivered[d.link.conn];
        });
    budget_t budget;
    install(g, &budget);

    // 1. kBudget admitted on one session, the next refused, the first kBudget stay.
    for (int i = 0; i < kBudget; ++i)
        check(!wire_sub(g, p, "s1", "alice"), "session s1: a subscription within budget");
    check(wire_sub(g, p, "s1", "alice") == status_t::BACKPRESSURE,
          "session s1: the subscription past the budget is refused BACKPRESSURE");
    check(budget.charged["s1"] == kBudget, "the refusal charged nothing");
    check(!budget.callers.empty() && budget.callers.back() == "alice",
          "the check sees the subject as the caller");
    check(!budget.producers.empty() && !budget.producers.back().empty(),
          "the check sees the producer's key");

    // 2. The same subject on a second session has its own budget.
    for (int i = 0; i < kBudget; ++i)
        check(!wire_sub(g, p, "s2", "alice"), "session s2 of the same subject: its own budget");
    check(wire_sub(g, p, "s2", "alice") == status_t::BACKPRESSURE,
          "session s2: past its own budget is refused");

    check(g.write(p, make_value({0x01})).has_value(), "write the producer");
    check(delivered[tr::testing::test_link("s1").conn] == kBudget,
          "s1's admitted subscriptions all stayed and deliver");
    check(delivered[tr::testing::test_link("s2").conn] == kBudget,
          "s2's admitted subscriptions all stayed and deliver");

    // 3. The session departs: one END, the whole charge refunded, and the budget is whole again.
    check(tr::testing::evict_test_link(g, "s1") == static_cast<std::size_t>(kBudget),
          "s1's departure evicts its edges");
    check(budget.ends == std::vector<std::string>{"s1"}, "one END, for the departed session");
    check(budget.charged.count("s1") == 0, "the END refunded all of s1's charges");
    check(budget.charged["s2"] == kBudget, "s2's charges are untouched");
    for (int i = 0; i < kBudget; ++i)
        check(!wire_sub(g, p, "s1", "alice"), "s1's name subscribes again after the refund");
    check(budget.releases == 0, "nothing was released: every admitted edge landed");

    // 6. No hook: the seam admits everything, as before #1841.
    install(g, nullptr);
    for (int i = 0; i < kBudget + 2; ++i)
        check(!wire_sub(g, p, "s3", "alice"), "with no hook every subscription is admitted");
    check(budget.charged.count("s3") == 0, "an uninstalled hook is told nothing");
    (void)tr::testing::evict_test_link(g, "s3");
    check(budget.ends.size() == 1, "nor of a departure");
}

/** @brief Vector 4: a granted admission whose slot verb refuses is RELEASEd. */
void test_refused_landing_is_released() {
    graph_t g;
    const vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    budget_t budget;
    install(g, &budget);
    const auto sub = [&](std::optional<std::uint16_t> slot, std::string_view caller) {
        return g.write(p, subscribers(slot), tr::view::rope_t{make_value(b_subscriber("t"))},
                       caller);
    };

    // A peer's `:subscribers[99]` replace passes the open `[N]` gate (no resolver, RFC-0036
    // Amendment 1) and names a slot the vertex never handed out: the edgeless vertex refuses it
    // at the block, before the hook is offered anything.
    const auto none = sub(99, "peer");
    check(!none && none.error() == status_t::INVALID_PATH,
          "a replace naming no slot is refused at the block");
    check(budget.callers.empty(), "…and never offered to the hook");

    // The peer made the edge in slot 0 and replaces it. Inside the replace's ADMIT, after the slot
    // gate, the owner clears slot 0 and another peer's append reuses it: the replace is checked
    // against the edge it lands on, refused, and its charge given back.
    check(sub(std::nullopt, "peer").has_value(), "the peer's append lands in slot 0");
    budget.race_at = 2;
    budget.race = [&] {
        (void)g.write(p, subscribers(0), tr::view::rope_t{make_value(b_clear())}, {});
        (void)sub(std::nullopt, "other");
    };
    const auto r = sub(0, "peer");
    check(!r && r.error() == status_t::PERMISSION_DENIED,
          "a replace whose slot was reused after the check is refused");
    check(budget.callers.size() == 3, "the replace was offered to the hook");
    check(budget.releases == 2, "the cleared edge's charge and the refused replace's came back");
    check(budget.charged[""] == 1, "the edge that reused the slot keeps its charge, and only it");
    check(budget.underflows == 0, "no RELEASE without its ADMIT");
}

/** @brief Vector 4: subscribe/unsubscribe churn never exhausts the budget. */
void test_churn_gives_back() {
    graph_t g;
    const vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    budget_t budget;
    install(g, &budget);
    for (int i = 0; i < 2 * kBudget; ++i) {
        check(!wire_sub(g, p, "s1", "alice"), "churn: the subscribe is admitted");
        // The freed slot is reused, so the one live edge is always at [0]. `alice` clears it, as
        // any party may on a node with no resolver (RFC-0036 Amendment 1).
        check(g.write(p, subscribers(0), tr::view::rope_t{make_value(b_clear())}, "alice")
                  .has_value(),
              "churn: the :subscribers[0] clear lands");
    }
    check(budget.charged["s1"] == 0, "churn: every clear gave its charge back");
    check(budget.releases == 2 * kBudget, "churn: one RELEASE per cleared edge");
    check(budget.underflows == 0, "churn: no RELEASE without its ADMIT");
}

/** @brief Vector 4: a `[0]` replace is net zero — the displaced edge is RELEASEd. */
void test_replace_is_net_zero() {
    graph_t g;
    const vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    budget_t budget;
    install(g, &budget);
    const auto sub = [] { return tr::view::rope_t{make_value(b_subscriber("t"))}; };
    check(g.write(p, subscribers(std::nullopt), sub(), "peer").has_value(),
          "replace: the first edge is appended");
    for (int i = 0; i < kBudget + 1; ++i)
        check(g.write(p, subscribers(0), sub(), "peer").has_value(),
              "replace: every [0] write is admitted");
    check(budget.charged[""] == 1, "replace: one live edge, one charge");
    check(budget.releases == kBudget + 1, "replace: each displaced edge was RELEASEd");
}

/** @brief Vector 4: the producer's retirement gives back per edge. */
void test_retire_gives_back() {
    graph_t g;
    const vertex_handle_t q = g.register_vertex(path_t("/q"), role_t::STORED_VALUE);
    budget_t budget;
    install(g, &budget);

    for (int i = 0; i < kBudget; ++i) check(!wire_sub(g, q, "s1", "alice"), "retire: admitted");
    check(g.retire(q).has_value(), "retire: the producer retires");
    check(budget.charged["s1"] == 0 && budget.releases == kBudget,
          "retire: one RELEASE per edge the retirement dropped");
    check(budget.ends.empty(), "a retirement is not a session departure");
    check(budget.underflows == 0, "no RELEASE without its ADMIT");
}

/** @brief Vector 5: the owner's local subscription is never offered. */
void test_local_subscription_is_not_offered() {
    graph_t g;
    (void)g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    budget_t budget;
    install(g, &budget);
    for (int i = 0; i < kBudget + 2; ++i)
        check(g.subscribe(
                   path_t("/p"), [](void*, const tr::graph::value_t&) {}, nullptr)
                  .has_value(),
              "a local subscribe is admitted whatever the budget");
    check(budget.callers.empty(), "and never offered to the hook");
}

/** @brief A retry of an admitted subscription answers its entry, even past the budget. */
void test_retry_past_budget_answers_its_entry() {
    graph_t g;
    const vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    budget_t budget;
    install(g, &budget);
    check(!wire_sub(g, p, "s1", "alice", "kept"), "retry: the subscription is admitted");
    check(!wire_sub(g, p, "s1", "alice", "kept"), "retry: a retry within budget answers its entry");
    check(budget.charged["s1"] == 1 && budget.releases == 1,
          "retry: the retry's charge went back, one live charge stays");
    for (int i = 1; i < kBudget; ++i) check(!wire_sub(g, p, "s1", "alice"), "retry: fill");
    check(wire_sub(g, p, "s1", "alice") == status_t::BACKPRESSURE, "retry: the budget is spent");
    check(!wire_sub(g, p, "s1", "alice", "kept"),
          "retry: the retried subscription answers its entry, not BACKPRESSURE");
    check(budget.charged["s1"] == kBudget, "retry: the retry past the budget charged nothing");
    check(tr::testing::evict_test_link(g, "s1") == static_cast<std::size_t>(kBudget),
          "retry: no second edge was installed");
}

/**
 * @brief Past the budget, a retry that came back another way under another subject is refused
 *        `PERMISSION_DENIED`, not answered the entry (RFC-0021 Amendment 5); the same subject's
 *        plain retry still answers it.
 */
void test_moved_way_back_past_budget() {
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
               {&tr::testing::caller_is_subject_into, nullptr});
    const vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    // A node that judges subjects reads a remote entry's right on the connection it delivers
    // through, so the session is a real connection vertex, named `s1` for the budget.
    static std::uint32_t conn = 0;
    const auto slot = g.vertex_slot(g.register_vertex(path_t("/net/s1"), role_t::STORED_VALUE));
    conn = slot ? slot->index : 0u;
    budget_t budget;
    install(g, &budget);
    g.set_hook(&tr::graph::graph_hooks_t::link_name,
               {[](void*, tr::graph::link_pair_t link, std::span<char>) -> std::string_view {
                    return link.conn == conn ? std::string_view("s1") : std::string_view{};
                },
                nullptr});
    const auto sub = [&](std::string_view subject, std::string_view target,
                         std::string_view chain) -> std::optional<status_t> {
        const auto r = g.subscribe_wire(
            p, make_value({0x04, 0x40, 0x00, 0x00}), make_value(b_route("s1", target)), "s1",
            make_value(b_route("via", chain)), subject, {}, tr::graph::link_pair_t{.conn = conn});
        if (r) return std::nullopt;
        return r.error();
    };
    check(!sub("alice", "kept", "c1"), "moved: alice's entry is admitted");
    int filled = 0;
    while (filled < 64 && !sub("alice", "t" + std::to_string(filled), "c1")) ++filled;
    check(filled < 64 && budget.charged["s1"] == kBudget, "moved: the session's budget is spent");
    check(sub("mallory", "kept", "c2") == status_t::PERMISSION_DENIED,
          "moved: another subject's retry with a new chain is refused PERMISSION_DENIED");
    check(!sub("alice", "kept", "c1"), "moved: alice's plain retry still answers her entry");
    check(budget.charged["s1"] == kBudget, "moved: nothing was charged past the budget");
}

/** @brief A peer's edge into a vertex of this node has no connection in its target: it is
 *         offered with an empty session, and no session's departure ends it. */
void test_peer_local_edge_has_no_session() {
    graph_t g;
    const vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    budget_t budget;
    install(g, &budget);
    const auto append = [&](std::string_view session) {
        return g.write(p, subscribers(std::nullopt),
                       tr::view::rope_t{make_value(b_subscriber("t"))}, session, nullptr, session);
    };
    check(append("s1").has_value() && budget.admits == std::vector<std::string>{""} &&
              budget.charged[""] == 1,
          "local: s1's append is offered, with no session");
    check(append("s2").has_value() && budget.charged[""] == 1 && budget.releases == 1,
          "local: s2's append of the same target answers that entry");
    check(tr::testing::evict_test_link(g, "s1") == 0 && budget.charged[""] == 1,
          "local: s1's departure ends nothing");
    check(g.write(p, subscribers(0), tr::view::rope_t{make_value(b_clear())}, "s2").has_value() &&
              budget.charged[""] == 0 && budget.underflows == 0,
          "local: a clear gives the charge back");
}

/** @brief One observer event, copied out of the callback (its views are call-scoped). */
struct seen_t {
    tr::graph::sub_event_t::kind_t kind; /**< @brief ADDED or REMOVED. */
    std::string link;                    /**< @brief The link the op arrived over. */
    std::string session;                 /**< @brief The session the edge is charged to. */
};

/** @brief Vector 7: the observer's `link` and `session` (#3376). */
void test_observer_names_link_and_session() {
    using kind_t = tr::graph::sub_event_t::kind_t;
    graph_t g;
    const vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    budget_t budget;
    install(g, &budget);
    std::vector<seen_t> seen;
    const tr::testing::sub_observer_guard_t observer(g, [&seen](const tr::graph::sub_event_t& e) {
        seen.push_back({e.kind, std::string(e.link), std::string(e.session)});
    });
    const auto clear = [&](std::uint16_t slot, std::string_view subject, std::string_view link) {
        return g.write(p, subscribers(slot), tr::view::rope_t{make_value(b_clear())}, subject,
                       nullptr, link);
    };

    // A peer-named session: the link is the peer's own name, and the peer writes as a subject
    // of its own, which is not that name. The event used to report the subject as the link.
    check(!wire_sub(g, p, "s1", "alice"), "observer: alice subscribes over s1");
    check(seen.size() == 1 && seen[0].kind == kind_t::ADDED, "observer: one ADDED");
    check(seen.size() == 1 && seen[0].link == "s1",
          "observer: the ADDED names the link the subscribe arrived over, not its subject");
    check(seen.size() == 1 && budget.admits.size() == 1 && seen[0].session == budget.admits[0] &&
              seen[0].session == "s1",
          "observer: the ADDED names the session its ADMIT charged");

    // The edge's removal names the same session, and so does the session's END.
    check(clear(0, "alice", "s1").has_value(), "observer: alice clears the edge over s1");
    check(seen.size() == 2 && seen[1].kind == kind_t::REMOVED && seen[1].link == "s1" &&
              seen[1].session == "s1",
          "observer: the REMOVED names the session the edge was charged to");
    (void)tr::testing::evict_test_link(g, "s1");
    check(budget.ends == std::vector<std::string>{"s1"}, "observer: s1 departs with one END");

    // The name subscribes again after its END (a bus peer's successor): its events still carry
    // the session the END named, and the departure itself stays silent.
    check(!wire_sub(g, p, "s1", "alice"), "observer: s1 subscribes again after its END");
    check(clear(0, "alice", "s1").has_value(), "observer: and clears it");
    check(seen.size() == 4 && seen[2].session == budget.ends[0] &&
              seen[3].kind == kind_t::REMOVED && seen[3].session == budget.ends[0],
          "observer: the ADDED and the REMOVED after END carry the END's session");

    // A REMOVED names the edge's session, not the clearer's: bob clears an s1 edge over s2.
    check(!wire_sub(g, p, "s1", "alice"), "observer: s1 subscribes once more");
    check(clear(0, "bob", "s2").has_value(), "observer: bob clears it over s2");
    check(seen.size() == 6 && seen[5].link == "s2" && seen[5].session == "s1",
          "observer: the REMOVED reports bob's link and the edge's own session");

    // The owner's local append has no session: its ADDED names no link and no session
    // (#3447), and a peer's clear of it reports an empty session.
    check(g.subscribe(path_t("/p"), path_t("/t")).has_value(),
          "observer: the owner's local append");
    check(seen.size() == 7 && seen[6].kind == kind_t::ADDED && seen[6].link.empty() &&
              seen[6].session.empty(),
          "observer: a local append reports ADDED with no link and no session");
    check(clear(0, "bob", "s2").has_value(), "observer: bob clears the owner's edge");
    check(seen.size() == 8 && seen[7].kind == kind_t::REMOVED && seen[7].link == "s2" &&
              seen[7].session.empty(),
          "observer: the local edge's REMOVED names no session");
}

}  // namespace

int main() {
    if constexpr (!tr::graph::kSessionAdmission) {
        std::printf("  (skipped: this build binds kSessionAdmission = false)\n");
        return tr::testing::summary("session_admission");
    } else {
        test_budget_per_session();
        test_refused_landing_is_released();
        test_churn_gives_back();
        test_replace_is_net_zero();
        test_retire_gives_back();
        test_local_subscription_is_not_offered();
        test_retry_past_budget_answers_its_entry();
        test_moved_way_back_past_budget();
        test_peer_local_edge_has_no_session();
        test_observer_names_link_and_session();
        return tr::testing::summary("session_admission");
    }
}
