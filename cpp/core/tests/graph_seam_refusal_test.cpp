/**
 * @file
 * @brief #1778 — every growth site of the graph core, driven to exhaustion of its table source.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The graph core's own state draws from the graph's table source (ADR-0083). Each operation
 * below is run against a source that serves `n` more blocks and then refuses, for `n = 0, 1,
 * 2, …` until the operation completes, on a fresh graph each time. At every refusal the
 * operation must answer by value (BACKPRESSURE, `false`, a counted drop), leave nothing
 * half-made, and succeed once the source has room again; and destroying the graph must give
 * every block back. A site that never refused (it completed at `n = 0`) would mean the
 * operation does not draw from the source at all, so each site also checks it was reached.
 *
 * The two abort paths — setup-time exhaustion in the constructor, `register_vertex` and
 * `register_child_type` (the ADR-0056 amendment) — run in a forked child, and the parent checks
 * the message names the call, the source and the bytes it was asked for.
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

#if defined(__unix__)
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#endif

namespace {

using tr::graph::app_access_t;
using tr::graph::app_field_t;
using tr::graph::delivery_mode_t;
using tr::graph::emission_mode_t;
using tr::graph::graph_t;
using tr::graph::handlers_t;
using tr::graph::path_t;
using tr::graph::result_t;
using tr::graph::retention_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::graph::vertex_policy_t;
using tr::testing::check;
using tr::testing::check_quiet;
using tr::testing::make_value;

/**
 * @brief A source that serves from the heap until armed, then serves `allow` more blocks and
 *        refuses every request after them. Counts live blocks so a leak is visible.
 */
class gate_source_t final : public tr::mem::block_source_t {
   public:
    gate_source_t() noexcept : tr::mem::block_source_t("gate") {}

    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (armed_ && allow_ == 0) {
            ++refused_;
            if (bytes > largest_refused_) largest_refused_ = bytes;
            return nullptr;
        }
        if (armed_) --allow_;
        void* const p = ::operator new(bytes, std::align_val_t{align}, std::nothrow);
        if (p != nullptr) {
            ++live_;
            in_use_ += bytes;
        }
        return p;
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        --live_;
        in_use_ -= bytes;
        ::operator delete(p, bytes, std::align_val_t{align});
    }
    [[nodiscard]] tr::mem::source_stats_t stats() const noexcept override {
        tr::mem::source_stats_t s;
        s.in_use = in_use_;
        s.refused = refused_;
        s.largest_refused = largest_refused_;
        return s;
    }

    /** @brief Serve @p allow more blocks, then refuse. */
    void arm(std::size_t allow) noexcept {
        armed_ = true;
        allow_ = allow;
        refused_ = 0;
    }
    /** @brief Serve everything again. */
    void disarm() noexcept { armed_ = false; }

    std::size_t refused_ = 0; /**< @brief Requests refused since the last @ref arm. */
    long live_ = 0;           /**< @brief Blocks handed out and not returned. */

   private:
    bool armed_ = false;
    std::size_t allow_ = 0;
    std::size_t in_use_ = 0;
    std::size_t largest_refused_ = 0;
};

/** @brief What one exhaustion sweep of a site found. */
struct sweep_t {
    std::size_t refusals = 0; /**< @brief Budgets at which the operation was refused. */
    bool clean = true;        /**< @brief Every refusal answered by value and left no trace. */
    bool retried = true;      /**< @brief Every refused operation succeeded with room. */
    bool no_leak = true;      /**< @brief Every graph gave back all it drew. */
    bool completed = false;   /**< @brief Some budget sufficed. */
};

/**
 * @brief Drive one operation to exhaustion: for each budget, build a graph on a fresh gate,
 *        prepare it with room (`setup`), arm, run `op`, and judge the outcome.
 *
 * `op(g, ctx)` answers 1 when it completed, 0 when it was refused by value, and -1 when it
 * answered something else (a failure). `untouched(g, ctx)` checks a refused op left nothing.
 */
template <class Ctx, class Setup, class Op, class Untouched>
sweep_t drive(Setup setup, Op op, Untouched untouched) {
    sweep_t s;
    for (std::size_t allow = 0; allow < 4096 && !s.completed; ++allow) {
        gate_source_t src;
        {
            graph_t g{src};
            Ctx ctx = setup(g);
            src.arm(allow);
            const int r = op(g, ctx);
            src.disarm();
            if (r > 0) {
                s.completed = true;
            } else {
                ++s.refusals;
                s.clean = s.clean && r == 0 && src.refused_ > 0 && untouched(g, ctx);
                s.retried = s.retried && op(g, ctx) > 0;
            }
        }
        s.no_leak = s.no_leak && src.live_ == 0;
    }
    return s;
}

/** @brief Report one site's sweep. */
void report(const sweep_t& s, std::string_view site) {
    std::printf("%.*s: refused at %zu budget(s)\n", static_cast<int>(site.size()), site.data(),
                s.refusals);
    check(s.completed && s.refusals > 0, "the site draws from the table source and completes");
    check(s.clean, "every refusal answers by value and leaves nothing half-made");
    check(s.retried, "every refused operation succeeds once the source has room");
    check(s.no_leak, "the graph gives back every block it drew");
}

/** @brief The status a result answered, or SUCCESS. */
template <class T>
int verdict(const result_t<T>& r) {
    if (r) return 1;
    return r.error() == status_t::BACKPRESSURE ? 0 : -1;
}

/** @brief An empty context for sites that need none. */
struct none_t {};

/** @brief Whether @p p resolves to a registered vertex. */
bool found(const graph_t& g, std::string_view p) {
    return g.find(path_t::parse(p)->key()).has_value();
}

/** @brief A canonical key for @p p, owned. */
std::vector<std::byte> key_of(std::string_view p) {
    const auto parsed = path_t::parse(p);
    const auto k = parsed->key();
    return {k.begin(), k.end()};
}

/**
 * @brief A policy-less registration at @p p (a plain `register_vertex_key`, which applies none)
 *        inherits nothing a refused one left on the placeholder: no app field (`gain` is
 *        undeclared), `LAST` retention and the default share hint. It retires the vertex
 *        again, so the sweep's retry finds a placeholder.
 */
bool inherits_nothing(graph_t& g, std::string_view p) {
    if (found(g, p)) return false;
    const std::vector<std::byte> key = key_of(p);
    const auto h = g.register_vertex_key(key, role_t::STORED_VALUE);  // no policy of its own
    if (!h) return false;
    const std::string field = std::string(p) + ":settings.app.gain";
    const bool clean = !g.write(*path_t::parse(field), make_value({0x01})) &&
                       g.retention(*h) == retention_t::LAST &&
                       g.share_hint(*h) == tr::graph::share_hint_t::DEFAULT;
    return g.retire(*h).has_value() && clean;
}

/** @brief Registration: a deep STREAM with every per-vertex declaration that allocates. */
void test_register() {
    std::printf("register_vertex — descent, index, extension, policy, catalog, admission:\n");
    const std::byte catalog[] = {std::byte{0x01}, std::byte{0x02}};
    const auto op = [&catalog](graph_t& g, none_t&) {
        handlers_t h;
        auto admit = [](const tr::graph::value_t&,
                        const tr::graph::write_ctx_t&) -> tr::graph::admission_t {
            return std::nullopt;
        };
        static auto keep = admit;
        h.on_admit = tr::graph::thunk(keep);
        vertex_policy_t p;
        p.retention = retention_t::N;
        p.depth = 4;
        p.app_fields = {app_field_t{.name = "gain", .access = app_access_t::RW}};
        return verdict(
            g.register_vertex_key(key_of("/a/b/c"), role_t::STREAM, h, std::move(p), catalog));
    };
    const auto untouched = [](graph_t& g, none_t&) { return inherits_nothing(g, "/a/b/c"); };
    report(drive<none_t>([](graph_t&) { return none_t{}; }, op, untouched), "register");
}

/** @brief Registration whose policy drops retention and moves the share hint: a refusal after
 *         the policy landed leaves the placeholder with none of it (#1778 review). */
void test_register_policy_reset() {
    std::printf("register_vertex — a refused registration leaves no policy on the placeholder:\n");
    const std::byte catalog[] = {std::byte{0x01}};
    const auto op = [&catalog](graph_t& g, none_t&) {
        vertex_policy_t p;
        p.retention = retention_t::NONE;
        p.share_hint = tr::graph::share_hint_t::SHARE;
        p.ring_reliable = true;
        p.app_fields = {app_field_t{.name = "gain", .access = app_access_t::RW}};
        return verdict(
            g.register_vertex_key(key_of("/n/v"), role_t::STORED_VALUE, {}, std::move(p), catalog));
    };
    const auto untouched = [](graph_t& g, none_t&) { return inherits_nothing(g, "/n/v"); };
    report(drive<none_t>([](graph_t&) { return none_t{}; }, op, untouched), "register policy");
}

/**
 * @brief Registration that lands the vertex in the UNCONDITIONAL sweep set (#1920): the mode
 *        and its set entry land inside the registration, so a refusal at the entry, or at the
 *        value seam drawn after it, registers nothing. A policy-less registration at the same
 *        address afterwards is IF_NEWER, and a covering sweep does not deliver it.
 */
void test_register_unconditional() {
    std::printf("register_vertex — UNCONDITIONAL mode and its sweep-set entry:\n");
    static auto on_write = [](const tr::graph::value_t&,
                              const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
        return {};
    };
    const auto op = [](graph_t& g, none_t&) {
        handlers_t h;
        h.on_write = tr::graph::thunk(on_write);  // a value seam, drawn after the set entry
        vertex_policy_t p;
        p.delivery_mode = delivery_mode_t::UNCONDITIONAL;
        return verdict(
            g.try_register_vertex(*path_t::parse("/u/v"), role_t::STORED_VALUE, h, std::move(p)));
    };
    const auto untouched = [](graph_t& g, none_t&) {
        if (found(g, "/u/v")) return false;
        const auto h = g.register_vertex_key(key_of("/u/v"), role_t::STORED_VALUE);  // no policy
        if (!h) return false;
        std::size_t delivered = 0;
        const auto count = [](void* ctx, const tr::graph::value_t&) {
            ++*static_cast<std::size_t*>(ctx);
        };
        const bool if_newer =
            std::bit_cast<std::array<tr::graph::vertex_t*, 2>>(*h)[0]->delivery_mode() ==
            delivery_mode_t::IF_NEWER;
        const auto sub = g.subscribe(*path_t::parse("/u"), +count, &delivered);
        const bool stored = g.write(*h, make_value({0x01})).has_value();
        delivered = 0;  // the write's own bubbled delivery
        const bool swept = g.propagate(*g.find(path_t::parse("/u")->key())).has_value();
        const bool clean = if_newer && sub && stored && swept && delivered == 0;
        if (sub) (void)g.unsubscribe(*sub);
        return g.retire(*h).has_value() && clean;
    };
    report(drive<none_t>(
               [](graph_t& g) {
                   (void)g.register_vertex(*path_t::parse("/u"), role_t::STORED_VALUE);
                   return none_t{};
               },
               op, untouched),
           "register UNCONDITIONAL");
}

/**
 * @brief The creation hook (RFC-0030 §7.2), both of its draws: installing one takes a
 *        declaration node from the table source, and a write the hook creates for registers
 *        the child from it. A refused install leaves no hook; a refused creation leaves no
 *        child (or, refused after the hook registered it, an empty one), and its BACKPRESSURE
 *        reaches the writer.
 */
void test_creation_hook() {
    std::printf("set_creation_hook, and a write the hook creates for:\n");
    if (!tr::graph::kCreationHooks) {
        std::printf("  (skipped: this build binds kCreationHooks = false)\n");
        return;
    }
    const auto parent = [](graph_t& g) {
        return g.register_vertex(*path_t::parse("/p"), role_t::STORED_VALUE);
    };
    const auto install = [](graph_t& g, vertex_handle_t& p) {
        return verdict(g.set_creation_hook(p, {&tr::testing::create_stored_value, &g}));
    };
    const auto no_hook = [](graph_t& g, vertex_handle_t&) {
        const auto w = g.write(*path_t::parse("/p/x"), make_value({0x01}));
        return !w && w.error() == status_t::NOT_FOUND && !found(g, "/p/x");
    };
    report(drive<vertex_handle_t>(parent, install, no_hook), "set_creation_hook");

    const auto hooked = [](graph_t& g) {
        const vertex_handle_t p = g.register_vertex(*path_t::parse("/p"), role_t::STORED_VALUE);
        (void)tr::testing::allow_creation(g, p);
        return p;
    };
    const auto create = [](graph_t& g, vertex_handle_t&) {
        return verdict(g.write(*path_t::parse("/p/x"), make_value({0x01})));
    };
    // A refusal before the hook registered leaves no child. One after it (the value's own
    // block) leaves the child the hook made, holding nothing: the registration is the app's
    // and stands, as any registration does when a later write to it is refused.
    const auto no_child = [](graph_t& g, vertex_handle_t&) {
        return !found(g, "/p/x") || !g.read(*path_t::parse("/p/x")).has_value();
    };
    report(drive<vertex_handle_t>(hooked, create, no_child), "hook-created write");
}

/** @brief Registration over a placeholder: a refusal leaves no extension block on it. */
void test_register_placeholder() {
    std::printf("register_vertex — a value seam over an existing placeholder:\n");
    static auto on_read = []() -> tr::graph::result_t<tr::graph::value_ref_t> {
        return std::unexpected(status_t::NOT_FOUND);
    };
    handlers_t h;
    h.on_read = tr::graph::thunk(on_read);
    bool clean = true;
    bool completed = false;
    for (std::size_t allow = 0; allow < 64 && !completed; ++allow) {
        gate_source_t src;
        graph_t g{src};
        (void)g.register_vertex(*path_t::parse("/p/v/c"),
                                role_t::STORED_VALUE);  // "/p/v" is a placeholder
        const long before = src.live_;
        src.arm(allow);
        const auto r = g.try_register_vertex(*path_t::parse("/p/v"), role_t::STORED_VALUE, h);
        src.disarm();
        completed = r.has_value();
        clean = clean && (completed || (r.error() == status_t::BACKPRESSURE &&
                                        src.live_ == before && !found(g, "/p/v")));
    }
    check(completed, "the registration completes once the source has room");
    check(clean, "a refused one leaves the placeholder as it was: no block drawn stays behind");
}

/** @brief A session anchor: its record, the slot and the vertex. */
void test_anchor() {
    std::printf("register_session_anchor:\n");
    const auto op = [](graph_t& g, none_t&) {
        return verdict(g.register_session_anchor(":mount/peer"));
    };
    const auto untouched = [](graph_t& g, none_t&) {
        return !g.find_session_anchor(":mount/peer");
    };
    report(drive<none_t>([](graph_t&) { return none_t{}; }, op, untouched), "anchor");
}

/** @brief The delivery sink the subscribe sites install. */
void sink(void*, const tr::graph::value_t&) {}

/** @brief A subscriber edge: the edge block, its slot table and the published array. */
void test_subscribe() {
    std::printf("subscribe — edge block, slot table, published edge array:\n");
    const auto setup = [](graph_t& g) {
        return g.register_vertex(*path_t::parse("/s"), role_t::STORED_VALUE);
    };
    const auto op = [](graph_t& g, vertex_handle_t&) {
        return verdict(g.subscribe(*path_t::parse("/s"), &sink, nullptr));
    };
    const auto untouched = [](graph_t& g, vertex_handle_t& v) { return g.own_subs(v) == 0; };
    report(drive<vertex_handle_t>(setup, op, untouched), "subscribe");
}

/** @brief `POINT{NAME b, POINT{NAME x, VALUE 0xCC}}`: a branch write landing on `/b/x`. */
std::vector<std::byte> branch_b_x() {
    using tr::wire::opt_t;
    using tr::wire::type_t;
    const std::byte cc{0xCC};
    std::vector<std::byte> x_body;
    tr::wire::emit_name(x_body, "x");
    tr::wire::emit_tlv(x_body, type_t::VALUE, opt_t{}, std::span<const std::byte>(&cc, 1));
    std::vector<std::byte> b_body;
    tr::wire::emit_name(b_body, "b");
    tr::wire::emit_tlv(b_body, type_t::POINT, opt_t{.pl = true}, x_body);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::POINT, opt_t{.pl = true}, b_body);
    return out;
}

/** @brief `POINT{NAME b, VALUE 0xCC, VALUE 0xCC}`: two VALUEs on one node, a shape refusal. */
std::vector<std::byte> branch_two_values() {
    using tr::wire::opt_t;
    using tr::wire::type_t;
    const std::byte cc{0xCC};
    std::vector<std::byte> body;
    tr::wire::emit_name(body, "b");
    tr::wire::emit_tlv(body, type_t::VALUE, opt_t{}, std::span<const std::byte>(&cc, 1));
    tr::wire::emit_tlv(body, type_t::VALUE, opt_t{}, std::span<const std::byte>(&cc, 1));
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::POINT, opt_t{.pl = true}, body);
    return out;
}

/**
 * @brief A branch write: the decode arena, the root key, the plan and the landing sites all
 *        draw from the table source, not a stack array (#2879). A refused draw anywhere in it
 *        answers BACKPRESSURE and is counted once; a shape refusal is TYPE_MISMATCH and counts
 *        nothing.
 */
void test_branch_write() {
    std::printf("branch write — decode arena, root key, plan, landing sites:\n");
    const std::vector<std::byte> branch = branch_b_x();
    const auto setup = [](graph_t& g) {
        (void)g.register_vertex(*path_t::parse("/b/x"), role_t::STORED_VALUE);
        return g.register_vertex(*path_t::parse("/b"), role_t::STORED_VALUE);
    };
    const auto op = [&branch](graph_t& g, vertex_handle_t& b) {
        return verdict(g.write(b, make_value(branch)));
    };
    const auto untouched = [](graph_t& g, vertex_handle_t&) {
        return !g.read(*path_t::parse("/b/x")).has_value();
    };
    report(drive<vertex_handle_t>(setup, op, untouched), "branch write");

    gate_source_t src;
    graph_t g{src};
    const vertex_handle_t b = setup(g);
    const std::uint64_t oom0 = g.delivery_drops().out_of_memory;
    src.arm(0);
    const auto r = g.write(b, make_value(branch));
    src.disarm();
    check(!r && r.error() == status_t::BACKPRESSURE,
          "an exhausted branch decode refuses with BACKPRESSURE, not TYPE_MISMATCH");
    check(g.delivery_drops().out_of_memory == oom0 + 1, "...and counts the drop");

    // Every budget short of the write's need, whichever draw it stops at, counts exactly once.
    std::size_t refused = 0;
    bool counted_once = true;
    bool fits = false;
    for (std::size_t n = 0; n < 64; ++n) {
        gate_source_t s;
        graph_t gn{s};
        const vertex_handle_t bn = setup(gn);
        const std::uint64_t before = gn.delivery_drops().out_of_memory;
        s.arm(n);
        const auto rn = gn.write(bn, make_value(branch));
        s.disarm();
        fits = rn.has_value();
        if (fits) break;
        ++refused;
        counted_once = counted_once && rn.error() == status_t::BACKPRESSURE &&
                       gn.delivery_drops().out_of_memory == before + 1;
    }
    check(refused > 1 && counted_once,
          "every refused draw answers BACKPRESSURE and counts out_of_memory once");
    check(fits, "...and the first budget that covers the write lands it");

    const std::uint64_t oom1 = g.delivery_drops().out_of_memory;
    const auto shape = g.write(b, make_value(branch_two_values()));
    check(!shape && shape.error() == status_t::TYPE_MISMATCH,
          "a branch with two VALUEs on one node answers TYPE_MISMATCH");
    check(g.delivery_drops().out_of_memory == oom1, "...and counts no out_of_memory drop");
}

/** @brief Retirement: the cleanup key, the moved-out slot tables and the seam park. */
void test_retire() {
    std::printf("retire — cleanup key, slot-table list, seam park:\n");
    const auto setup = [](graph_t& g) {
        handlers_t h;
        auto on_write = [](const tr::graph::value_t&,
                           const tr::graph::write_ctx_t&) -> result_t<void> { return {}; };
        static auto keep = on_write;
        h.on_write = tr::graph::thunk(keep);
        const vertex_handle_t v = g.register_vertex(*path_t::parse("/r"), role_t::HANDLER, h);
        (void)g.register_vertex(*path_t::parse("/r/x"), role_t::STORED_VALUE);
        (void)g.subscribe(*path_t::parse("/r/x"), &sink, nullptr);
        return v;
    };
    const auto op = [](graph_t& g, vertex_handle_t& v) { return verdict(g.retire(v)); };
    const auto untouched = [](graph_t& g, vertex_handle_t&) {
        return found(g, "/r") && found(g, "/r/x");
    };
    report(drive<vertex_handle_t>(setup, op, untouched), "retire");
}

/** @brief Every policy member a vertex reports — what a refused `set_policy` must leave. */
struct policy_state_t {
    tr::mem::block_source_t* ring_source = nullptr;   /**< @brief The bound ring source. */
    bool ring_reliable = false;                       /**< @brief The §4.4 arm. */
    retention_t retention = retention_t::NONE;        /**< @brief What the vertex retains. */
    std::uint32_t depth = 0;                          /**< @brief The ring depth. */
    tr::graph::share_hint_t hint{};                   /**< @brief The share hint. */
    std::size_t fields = 0;                           /**< @brief Installed app-field slots. */
    delivery_mode_t mode = delivery_mode_t::IF_NEWER; /**< @brief The delivery mode. */

    /** @brief Read every member off @p v. */
    static policy_state_t of(vertex_handle_t v) {
        const tr::graph::vertex_t* const x =
            std::bit_cast<std::array<tr::graph::vertex_t*, 2>>(v)[0];
        return {x->ring_source(),     x->ring_reliable(), x->retention(),
                x->retention_depth(), x->share_hint(),    x->app_field_slots().size(),
                x->delivery_mode()};
    }
    /** @brief Member-wise equality. */
    bool operator==(const policy_state_t&) const = default;
};

/** @brief A vertex and the policy state it had before the operation. */
struct policy_ctx_t {
    vertex_handle_t v;     /**< @brief The vertex the policy lands on. */
    policy_state_t before; /**< @brief Its members before the operation. */
};

/**
 * @brief A policy change on a live vertex is all-or-nothing (#1883): a refusal at any of its
 *        allocations (the extension block, the ring state, the owned field table and its
 *        group, the UNCONDITIONAL sweep-set entry) leaves every member as it was.
 */
void test_set_policy() {
    std::printf("set_policy — every member, all-or-nothing:\n");
    // A STORED_VALUE has no extension block yet, so the first member that moves draws one.
    const auto leaf = [](graph_t& g) {
        const vertex_handle_t v = g.register_vertex(*path_t::parse("/p"), role_t::STORED_VALUE);
        return policy_ctx_t{v, policy_state_t::of(v)};
    };
    const auto leaf_op = [](graph_t& g, policy_ctx_t& c) {
        vertex_policy_t p;
        p.share_hint = tr::graph::share_hint_t::COPY;
        p.app_fields = {app_field_t{.name = "k", .access = app_access_t::RW}};
        p.delivery_mode = delivery_mode_t::UNCONDITIONAL;
        return verdict(g.set_policy(c.v, std::move(p)));
    };
    const auto untouched = [](graph_t&, policy_ctx_t& c) {
        return policy_state_t::of(c.v) == c.before;
    };
    report(drive<policy_ctx_t>(leaf, leaf_op, untouched), "set_policy on a leaf");
    // A STREAM has its extension block but no ring state yet; the policy moves every member.
    const auto stream = [](graph_t& g) {
        const vertex_handle_t v = g.register_vertex(*path_t::parse("/s"), role_t::STREAM);
        return policy_ctx_t{v, policy_state_t::of(v)};
    };
    const auto stream_op = [](graph_t& g, policy_ctx_t& c) {
        vertex_policy_t p;
        p.ring_source = &tr::mem::heap_source();
        p.ring_reliable = true;
        p.retention = retention_t::N;
        p.depth = 4;
        p.share_hint = tr::graph::share_hint_t::COPY;
        static constexpr std::byte kOne[]{std::byte{1}};
        p.app_fields = {app_field_t{.name = "k", .access = app_access_t::RW, .value = kOne}};
        p.delivery_mode = delivery_mode_t::UNCONDITIONAL;
        return verdict(g.set_policy(c.v, std::move(p)));
    };
    report(drive<policy_ctx_t>(stream, stream_op, untouched), "set_policy on a stream");
}

/** @brief An app-field write: the table's value slots and the stored bytes. */
void test_app_field_store() {
    std::printf("app field write — value slots, stored bytes:\n");
    const auto setup = [](graph_t& g) {
        vertex_policy_t p;
        p.app_fields = {app_field_t{.name = "k", .access = app_access_t::RW}};
        return g.register_vertex(*path_t::parse("/f"), role_t::STORED_VALUE, {}, std::move(p));
    };
    const auto op = [](graph_t& g, vertex_handle_t&) {
        return verdict(g.write(*path_t::parse("/f:settings.app.k"), make_value({0x01, 0x02})));
    };
    // Declared, never written: a refused write leaves it unset, which reads as an error.
    const auto untouched = [](graph_t& g, vertex_handle_t&) {
        return !g.read(*path_t::parse("/f:settings.app.k"));
    };
    report(drive<vertex_handle_t>(setup, op, untouched), "app field write");
}

/** @brief An intent document's first install draws the extension block and the app-field
 *         group (#2107): a refusal is BACKPRESSURE and leaves `:schema` as it was. */
void test_intent_document() {
    std::printf("set_intent_document — the extension block and the group:\n");
    const auto setup = [](graph_t& g) {
        return g.register_vertex(*path_t::parse("/d"), role_t::STORED_VALUE);
    };
    const auto op = [](graph_t& g, vertex_handle_t& v) {
        return verdict(g.set_intent_document(v, "contract: \"urn:example:d\"\n"));
    };
    // The document is not installed: the schema read is the 13-byte doc-less record.
    const auto untouched = [](graph_t& g, vertex_handle_t&) {
        const auto r = g.read(*path_t::parse("/d:schema"));
        return r && (*r)->rope().flatten().bytes().size() == 13;
    };
    report(drive<vertex_handle_t>(setup, op, untouched), "set_intent_document");
}

/** @brief The node identity record. */
void test_identity() {
    std::printf("set_identity — the record copy:\n");
    const auto op = [](graph_t& g, none_t&) {
        const std::vector<std::byte> key(32, std::byte{0x5a});
        return verdict(g.set_identity(1, key));
    };
    const auto untouched = [](graph_t& g, none_t&) {
        return !g.read(*path_t::parse("/i:identity"));
    };
    const auto setup = [](graph_t& g) {
        (void)g.register_vertex(*path_t::parse("/i"), role_t::STORED_VALUE);
        return none_t{};
    };
    report(drive<none_t>(setup, op, untouched), "identity");
}

/** @brief The sorted vertex walk's snapshot. */
void test_for_each_vertex() {
    std::printf("for_each_vertex — the key snapshot:\n");
    const auto setup = [](graph_t& g) {
        (void)g.register_vertex(*path_t::parse("/w/a"), role_t::STORED_VALUE);
        (void)g.register_vertex(*path_t::parse("/w/b"), role_t::STORED_VALUE);
        return none_t{};
    };
    std::size_t visited = 0;
    const auto op = [&visited](graph_t& g, none_t&) {
        visited = 0;
        return g.for_each_vertex([&visited](tr::wire::key_view_t, vertex_handle_t) { ++visited; })
                   ? 1
                   : 0;
    };
    const auto untouched = [&visited](graph_t&, none_t&) { return visited == 0; };
    report(drive<none_t>(setup, op, untouched), "for_each_vertex");
}

/** @brief An assign's pending mark and the covering sweep's key snapshot. */
void test_sweep() {
    std::printf("assign + propagate — the pending mark and the sweep snapshot:\n");
    std::size_t delivered = 0;
    const auto count = [](void* ctx, const tr::graph::value_t&) {
        ++*static_cast<std::size_t*>(ctx);
    };
    // The mark: an observed IF_NEWER assign whose value fits but whose mark does not lands,
    // and sheds the mark as a counted drop. The injected root also serves the value, so the
    // budget is swept until the store fits and the mark is what runs dry.
    bool shed_counted = false;
    bool no_leak = true;
    for (std::size_t allow = 0; allow < 64 && !shed_counted; ++allow) {
        gate_source_t src;
        {
            graph_t g{src};
            const vertex_handle_t v =
                g.register_vertex(*path_t::parse("/q/x"), role_t::STORED_VALUE);
            (void)g.subscribe(*path_t::parse("/q/x"), +count, &delivered);
            const auto before = g.delivery_drops().out_of_memory;
            src.arm(allow);
            const bool assigned = g.assign(v, tr::view::rope_t{make_value({0x07})}).has_value();
            src.disarm();
            shed_counted = assigned && g.delivery_drops().out_of_memory > before;
        }
        no_leak = no_leak && src.live_ == 0;
    }
    check(shed_counted, "a refused pending mark is a counted OUT_OF_MEMORY drop, the assign lands");
    check(no_leak, "and the graph gives back every block it drew");
    // The sweep: its scratch is a stack frame first, so only a snapshot that outgrows the
    // frame reaches the source. Refused there, the sweep delivers what it collected and keeps
    // the rest of the marks, and the next sweep delivers them.
    {
        constexpr std::size_t kMarks = 64;  // 64 keys of ~26 B: past the 512 B frame
        gate_source_t src;
        {
            graph_t g{src};
            const vertex_handle_t q = g.register_vertex(*path_t::parse("/q"), role_t::STORED_VALUE);
            bool marked = true;
            for (std::size_t i = 0; i < kMarks; ++i) {
                char p[48];
                std::snprintf(p, sizeof p, "/q/a-long-child-name-%04zu", i);
                const vertex_handle_t x =
                    g.register_vertex(*path_t::parse(p), role_t::STORED_VALUE);
                (void)g.subscribe(*path_t::parse(p), +count, &delivered);
                marked = g.assign(x, tr::view::rope_t{make_value({0x07})}).has_value() && marked;
            }
            check(marked, "assign marks");
            delivered = 0;
            src.arm(0);
            (void)g.propagate(q);
            const bool deferred = delivered < kMarks;
            const bool folded_refused = !g.propagate(q, emission_mode_t::FOLD);
            src.disarm();
            check(deferred, "a sweep refused past its frame defers what it could not collect");
            check(folded_refused, "a refused FOLD sweep answers BACKPRESSURE");
            (void)g.propagate(q);
            check(delivered == kMarks, "every retained mark is delivered by the next sweep");
        }
        check(src.live_ == 0, "and the graph gives back every block it drew");
    }
}

/** @brief A SUBSCRIBER{SETTINGS{delivery_compact 1}} record's bytes, its PATH @p target first when
 * one is named. */
std::vector<std::byte> subscriber_record(std::string_view target = {}) {
    std::vector<std::byte> settings;
    tr::wire::emit_name(settings, "delivery_compact");
    tr::wire::emit_value_le(settings, std::uint8_t{1}, 1);
    std::vector<std::byte> body;
    if (!target.empty())
        tr::wire::emit_tlv(body, tr::wire::type_t::PATH, tr::wire::opt_t{}, key_of(target));
    tr::wire::emit_tlv(body, tr::wire::type_t::SETTINGS, tr::wire::opt_t{.pl = true}, settings);
    std::vector<std::byte> rec;
    tr::wire::emit_tlv(rec, tr::wire::type_t::SUBSCRIBER, tr::wire::opt_t{.pl = true}, body);
    return rec;
}

/** @brief The local target sugar (#1885): the record's staging and the edge's target key. */
void test_subscribe_target() {
    std::printf("subscribe to a local target — record staging, target key:\n");
    const auto setup = [](graph_t& g) {
        (void)g.register_vertex(*path_t::parse("/t/dst"), role_t::STORED_VALUE);
        return g.register_vertex(*path_t::parse("/t"), role_t::STORED_VALUE);
    };
    const auto op = [](graph_t& g, vertex_handle_t&) {
        return verdict(g.subscribe(*path_t::parse("/t"), *path_t::parse("/t/dst")));
    };
    const auto untouched = [](graph_t& g, vertex_handle_t& v) { return g.own_subs(v) == 0; };
    report(drive<vertex_handle_t>(setup, op, untouched), "subscribe target");
}

/** @brief A wire subscriber (#1885): its cold half and both names. */
void test_subscribe_wire() {
    std::printf("subscribe_wire — cold half, link and caller names:\n");
    const auto setup = [](graph_t& g) {
        (void)tr::testing::test_link(g, std::string(64, 'l'));  // its connection vertex, unarmed
        return g.register_vertex(*path_t::parse("/w"), role_t::STORED_VALUE);
    };
    const auto op = [](graph_t& g, vertex_handle_t& v) {
        const std::vector<std::byte> rec = subscriber_record();
        const std::string link(64, 'l');  // names longer than any inline buffer
        const std::string caller(64, 'c');
        return verdict(g.subscribe_wire(v, make_value(rec), make_value({0x06, 0x00, 0x00, 0x00}),
                                        link, {}, caller, {}, tr::testing::test_link(g, link)));
    };
    const auto untouched = [](graph_t& g, vertex_handle_t& v) { return g.own_subs(v) == 0; };
    report(drive<vertex_handle_t>(setup, op, untouched), "subscribe_wire");
}

/** @brief The colon-field reads that stage a TLV (#1885): children, schema, settings. */
void test_field_reads() {
    std::printf("field reads — :children, :schema, :settings staging:\n");
    const auto setup = [](graph_t& g) {
        vertex_policy_t p;
        p.app_fields = {app_field_t{.name = "gain", .access = app_access_t::RW}};
        const vertex_handle_t v =
            g.register_vertex(*path_t::parse("/r"), role_t::STORED_VALUE, {}, std::move(p));
        (void)g.register_vertex(*path_t::parse("/r/a"), role_t::STORED_VALUE);
        (void)g.register_vertex(*path_t::parse("/r/b"), role_t::STORED_VALUE);
        (void)g.write(*path_t::parse("/r:settings.app.gain"), make_value({0x01}));
        return v;
    };
    const auto nothing = [](graph_t&, vertex_handle_t&) { return true; };
    for (const char* field : {"/r:children", "/r:schema", "/r:settings", "/r:settings.app"}) {
        const auto op = [field](graph_t& g, vertex_handle_t&) {
            return verdict(g.read(*path_t::parse(field)));
        };
        report(drive<vertex_handle_t>(setup, op, nothing), field);
    }
}

/** @brief One ALLOW ACE for @p subject (whose bytes must outlive it). */
tr::graph::ace_t ace_for(std::string_view subject, std::uint32_t mask, std::uint8_t flags = 0) {
    return tr::graph::ace_t{.type = tr::graph::ace_type_t::ALLOW,
                            .flags = flags,
                            .subject = tr::graph::subject_of(subject),
                            .access_mask = mask};
}

/** @brief A right as its mask bit. */
constexpr std::uint32_t mask_of(tr::graph::acl_right_t r) { return static_cast<std::uint32_t>(r); }

/** @brief Whether the bytes @p r read are exactly @p want. */
template <class R>
bool reads_as(const R& r, std::span<const std::byte> want) {
    if (!r) return false;
    const auto got = (*r)->only().bytes();
    return got.size() == want.size() && std::equal(want.begin(), want.end(), got.begin());
}

/**
 * @brief A refused @ref tr::graph::ace_table_t::append answers false and leaves the table as it
 *        was (#2287): its size, every ACE, and the subject bytes each one views.
 */
void test_ace_table_append() {
    std::printf("ace_table_t::append — a refused append changes nothing:\n");
    gate_source_t src;
    {
        tr::graph::ace_table_t t(src);
        const std::uint32_t read = mask_of(tr::graph::acl_right_t::READ);
        const tr::graph::ace_t first[] = {ace_for("peer-a", read), ace_for("peer-bb", read)};
        check(t.append(first), "the first append fits");
        const tr::graph::ace_t* const before = t.data();
        const tr::graph::ace_t more[] = {ace_for("peer-ccc", read, tr::graph::kAceInherit)};
        src.arm(0);
        const bool held = !t.append(more);
        src.disarm();
        const auto subject_is = [](const tr::graph::ace_t& a, std::string_view s) {
            const auto want = tr::graph::subject_of(s);
            return a.subject.size() == want.size() &&
                   std::equal(want.begin(), want.end(), a.subject.begin());
        };
        check(held && src.refused_ > 0, "the append is refused and answers false");
        check(t.size() == 2 && t.data() == before && subject_is(t[0], "peer-a") &&
                  subject_is(t[1], "peer-bb") && t[0].access_mask == read && t[1].flags == 0,
              "the table keeps its block, its ACEs and their subject bytes");
        check(t.append(more) && t.size() == 3 && subject_is(t[2], "peer-ccc") &&
                  subject_is(t[0], "peer-a"),
              "the same append succeeds once the source has room");
    }
    check(src.live_ == 0, "the table gives back its block");
}

/**
 * @brief A refused `:acl` write (#2287): the parse table or the stored copy is refused, the
 *        write answers BACKPRESSURE, and `:acl` reads back the previous ACL.
 */
void test_acl_write() {
    std::printf(":acl write — the parsed and the stored ACE tables:\n");
    using tr::graph::acl_right_t;
    static const std::vector<tr::graph::ace_t> old_acl{
        ace_for("peer-old", mask_of(acl_right_t::READ))};
    static const std::vector<std::byte> old_wire = tr::graph::encode_acl(old_acl);
    const auto setup = [](graph_t& g) {
        const vertex_handle_t v = g.register_vertex(*path_t::parse("/s"), role_t::STORED_VALUE);
        (void)g.write(*path_t::parse("/s:acl"), make_value(old_wire));
        return v;
    };
    const auto op = [](graph_t& g, vertex_handle_t&) {
        const std::vector<tr::graph::ace_t> next{
            ace_for("peer-new-one", mask_of(acl_right_t::READ)),
            ace_for("peer-new-two", mask_of(acl_right_t::WRITE), tr::graph::kAceInherit)};
        return verdict(g.write(*path_t::parse("/s:acl"), make_value(tr::graph::encode_acl(next))));
    };
    const auto untouched = [](graph_t& g, vertex_handle_t&) {
        return reads_as(g.read(*path_t::parse("/s:acl")), old_wire);
    };
    report(drive<vertex_handle_t>(setup, op, untouched), ":acl write");
}

/**
 * @brief A refused merge rebuild (#2287): the bearer's cached merge (its own ACEs, then an
 *        ancestor's inheritable ones) cannot be drawn, so the gate denies and publishes
 *        nothing; once the source has room the next check rebuilds and allows. A merge stamped
 *        current over the own ACEs alone would deny `peer-i` for good, which the retry catches.
 */
void test_acl_merge() {
    std::printf("acl_allows — the cached effective-ACE merge:\n");
    using tr::graph::acl_right_t;
    struct ctx_t {
        vertex_handle_t leaf;
    };
    const auto setup = [](graph_t& g) {
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
                   {+[](void*, std::string_view caller, tr::mem::bytes_t& out,
                        std::uint64_t&) -> std::expected<void, tr::wire::err_t> {
                        return tr::testing::subject_into(out, caller);
                    },
                    nullptr});
        (void)g.register_vertex(*path_t::parse("/m"), role_t::STORED_VALUE);
        const vertex_handle_t leaf =
            g.register_vertex(*path_t::parse("/m/leaf"), role_t::STORED_VALUE);
        (void)g.write(leaf, make_value({0x01}));
        const std::vector<tr::graph::ace_t> up{
            ace_for("peer-i", mask_of(acl_right_t::READ), tr::graph::kAceInherit)};
        const std::vector<tr::graph::ace_t> own{ace_for("peer-x", mask_of(acl_right_t::WRITE))};
        (void)g.write(*path_t::parse("/m:acl"), make_value(tr::graph::encode_acl(up)));
        (void)g.write(*path_t::parse("/m/leaf:acl"), make_value(tr::graph::encode_acl(own)));
        return ctx_t{leaf};
    };
    // Allowed completes; a denial is the refusal answered by value; anything else fails.
    const auto op = [](graph_t& g, ctx_t& c) {
        const auto r = g.read(c.leaf, "peer-i");
        if (r) return 1;
        return r.error() == status_t::PERMISSION_DENIED ? 0 : -1;
    };
    const auto nothing = [](graph_t&, ctx_t&) { return true; };
    report(drive<ctx_t>(setup, op, nothing), "acl merge");
}

/** @brief The `now` the subject hook of @ref test_expire_subscriptions supplies. */
std::uint64_t g_expire_now = 0;

/**
 * @brief `expire_subscriptions`: a refused vertex list answers BACKPRESSURE, and a refused
 *        rebuild of the effective ACE list leaves the gate with no answer, so the door answers
 *        0. Either way the edge is kept, and the door clears it once the source has room.
 */
void test_expire_subscriptions() {
    std::printf("expire_subscriptions — the vertex list and the effective-ACE merge:\n");
    using tr::graph::acl_right_t;
    struct ctx_t {
        vertex_handle_t src;
    };
    static std::size_t refused_list = 0;  // BACKPRESSURE answers
    static std::size_t undecided = 0;     // 0 answers
    const auto setup = [](graph_t& g) {
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
                   {+[](void*, std::string_view caller, tr::mem::bytes_t& out,
                        std::uint64_t& now) -> std::expected<void, tr::wire::err_t> {
                        now = g_expire_now;
                        return tr::testing::subject_into(out, caller);
                    },
                    nullptr});
        const vertex_handle_t src = g.register_vertex(*path_t::parse("/src"), role_t::STORED_VALUE);
        (void)g.register_vertex(*path_t::parse("/sink"), role_t::STORED_VALUE);
        tr::graph::ace_t lease = ace_for("party", mask_of(acl_right_t::READ));
        lease.expires_ns = 100;
        const std::vector<std::byte> acl =
            tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&lease, 1));
        g_expire_now = 10;  // the lease is live: the subscribe is admitted
        (void)g.write(*path_t::parse("/src:acl"), make_value(acl));
        const auto field = path_t::parse("/src:subscribers[]");
        (void)g.write(src, field->field(), make_value(subscriber_record("/sink")), "party");
        // The lease has passed, and the `:acl` write leaves the cached merge to be rebuilt by
        // the door's own judgement.
        g_expire_now = 200;
        (void)g.write(*path_t::parse("/src:acl"), make_value(acl));
        return ctx_t{src};
    };
    // Clearing the one edge completes. BACKPRESSURE and a count of 0 are the two refusals.
    const auto op = [](graph_t& g, ctx_t&) {
        const auto r = g.expire_subscriptions();
        if (r) {
            undecided += *r == 0;
            return *r <= 1 ? static_cast<int>(*r) : -1;
        }
        refused_list += r.error() == status_t::BACKPRESSURE;
        return r.error() == status_t::BACKPRESSURE ? 0 : -1;
    };
    const auto kept = [](graph_t& g, ctx_t& c) { return g.own_subs(c.src) == 1; };
    report(drive<ctx_t>(setup, op, kept), "expire_subscriptions");
    check(refused_list > 0, "a refused vertex list answers BACKPRESSURE");
    check(undecided > 0, "a refused effective-ACE merge keeps the edge: the door answers 0");
}

/**
 * @brief A wide fan-out's snapshot (#1885): the writing call's stack frame first, the table
 *        source past it, and a counted truncation when that is dry. No thread keeps a buffer.
 */
void test_fan_out() {
    std::printf("fan_out — the wide snapshot past its stack frame:\n");
    // Past the frame (8 x kInlineFanout views), so the snapshot reaches the table source.
    constexpr std::size_t kSubs = 9 * tr::graph::kInlineFanout + 1;
    std::size_t delivered = 0;
    const auto count = [](void* ctx, const tr::graph::value_t&) {
        ++*static_cast<std::size_t*>(ctx);
    };
    gate_source_t src;
    {
        graph_t g{src};
        const vertex_handle_t v = g.register_vertex(*path_t::parse("/fan"), role_t::STORED_VALUE);
        for (std::size_t i = 0; i < kSubs; ++i)
            (void)g.subscribe(*path_t::parse("/fan"), +count, &delivered);
        check(g.own_subs(v) == kSubs, "the wide fan-out is subscribed");
        // The value is stored before the snapshot, so the budget is swept until the store
        // fits and the snapshot is what runs dry.
        bool truncated = false;
        for (std::size_t allow = 0; allow < 16 && !truncated; ++allow) {
            delivered = 0;
            const auto before = g.delivery_drops().fan_out_truncated;
            src.arm(allow);
            const bool wrote = g.write(*path_t::parse("/fan"), make_value({0x01})).has_value();
            src.disarm();
            const auto shed = g.delivery_drops().fan_out_truncated - before;
            truncated = wrote && shed != 0;
            if (truncated) {
                check(delivered == tr::graph::kInlineFanout && delivered + shed == kSubs,
                      "a refused snapshot delivers the inline prefix and counts the rest");
            }
        }
        check(truncated, "a dry table source truncates the wide fan-out by value");
        delivered = 0;
        check(g.write(*path_t::parse("/fan"), make_value({0x02})).has_value() && delivered == kSubs,
              "with room again every subscriber is delivered");
        // Inside the frame, the snapshot draws nothing at all.
        delivered = 0;
        (void)g.register_vertex(*path_t::parse("/mid"), role_t::STORED_VALUE);
        constexpr std::size_t kMid = 4 * tr::graph::kInlineFanout;
        for (std::size_t i = 0; i < kMid; ++i)
            (void)g.subscribe(*path_t::parse("/mid"), +count, &delivered);
        const auto before = g.delivery_drops().fan_out_truncated;
        bool framed = false;
        for (std::size_t allow = 0; allow < 16 && !framed; ++allow) {
            delivered = 0;
            src.arm(allow);
            framed = g.write(*path_t::parse("/mid"), make_value({0x03})).has_value();
            src.disarm();
        }
        check(framed && delivered == kMid && g.delivery_drops().fan_out_truncated == before,
              "a fan-out inside the stack frame is never truncated: it draws nothing");
    }
    check(src.live_ == 0, "and the graph gives back every block it drew");
}

#if defined(__unix__)
/** @brief Run @p body in a forked child with stderr captured; answer what it printed and
 *         whether it died of SIGABRT. */
template <class Body>
bool aborts_with(Body body, std::string& err) {
    int fds[2];
    if (pipe(fds) != 0) return false;
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 2);
        close(fds[0]);
        body();
        _exit(0);  // not reached when the body aborts
    }
    close(fds[1]);
    char buf[512];
    for (ssize_t n; (n = read(fds[0], buf, sizeof buf)) > 0;)
        err.append(buf, static_cast<std::size_t>(n));
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

/** @brief The setup-time exhaustion message (ADR-0056 amendment, ADR-0083). */
void test_init_exhaustion_message() {
    std::printf("setup-time exhaustion aborts with the source and the bytes:\n");
    std::string err;
    const bool ctor = aborts_with(
        [] {
            gate_source_t src;
            src.arm(0);
            graph_t g{src};
        },
        err);
    check(ctor && err.find("graph_t: the \"gate\" memory source refused") != std::string::npos &&
              err.find("bytes needed") != std::string::npos,
          "a graph whose source cannot hold its roots aborts naming the source and the bytes");

    err.clear();
    const bool reg = aborts_with(
        [] {
            gate_source_t src;
            graph_t g{src};
            src.arm(0);
            (void)g.register_vertex(*path_t::parse("/x/y"), role_t::STORED_VALUE);
        },
        err);
    check(
        reg && err.find("register_vertex: the \"gate\" memory source refused") != std::string::npos,
        "register_vertex on a dry source aborts naming the call and the source");
    unsigned long bytes = 0;
    const std::size_t at = err.find('(');
    check(at != std::string::npos &&
              std::sscanf(err.c_str() + at, "(%lu bytes needed", &bytes) == 1 && bytes > 0,
          "and the message carries the size it was refused");

    err.clear();
    const bool ceiling = aborts_with(
        [] {
            graph_t g;
            g.set_vertex_ceiling(g.vertex_slot_count());
            (void)g.register_vertex(*path_t::parse("/c"), role_t::STORED_VALUE);
        },
        err);
    check(ceiling && err.find("register_vertex: the vertex ceiling") != std::string::npos &&
              err.find("memory source") == std::string::npos,
          "register_vertex past the vertex ceiling aborts naming the ceiling, not a source");

    err.clear();
    const bool cat = aborts_with(
        [] {
            gate_source_t src;
            graph_t g{src};
            src.arm(0);
            g.register_child_type("thermostat", {});
        },
        err);
    check(cat && err.find("register_child_type: the \"gate\"") != std::string::npos,
          "register_child_type on a dry source aborts naming the call");

    // The runtime door answers instead of aborting.
    gate_source_t src;
    {
        graph_t g{src};
        src.arm(0);
        const auto r = g.try_register_vertex(*path_t::parse("/x/y"), role_t::STORED_VALUE);
        src.disarm();
        check(!r && r.error() == status_t::BACKPRESSURE,
              "try_register_vertex on a dry source answers BACKPRESSURE");
    }
}
#endif

/**
 * @brief #2286 — a path's block comes from the source it was parsed with, a refusal answers
 *        by value (`parse` with BACKPRESSURE), and a copy and a move keep to that source.
 */
void test_path_storage() {
    std::printf("path_t storage: drawn from the given source, refusals answered by value\n");
    gate_source_t src;
    {
        // The root with no field tail owns no block, so a dry source still parses it.
        src.arm(0);
        const auto root = path_t::parse("/", src);
        check(root && root->key().empty() && src.live_ == 0, "the root path draws no block");
        const auto dry = path_t::parse("/a/b:x.y[2]", src);
        check(!dry && dry.error() == status_t::BACKPRESSURE && src.live_ == 0,
              "parse on a dry source answers BACKPRESSURE and holds nothing");
        src.disarm();

        auto p = path_t::parse("/a/b:x.y[2]", src);
        check(p && src.live_ == 1, "a path with a field tail is ONE block");
        check(p->key().size() == 4 && p->segment_count() == 2, "the key is the packed address");
        check(p->field().steps.size() == 2 && p->field().steps[0].name == "x" &&
                  p->field().steps[1].name == "y" && p->field().steps[1].index == 2,
              "the field steps survive the text they were parsed from");
        {
            const path_t c(*p);
            check(
                std::ranges::equal(c.key(), p->key()) && c.field() == p->field() && src.live_ == 2,
                "a copy is one block from the source of the path it copies");
            check(c.field().steps[0].name.data() != p->field().steps[0].name.data(),
                  "the copy's step names view its own block");
        }
        check(src.live_ == 1, "the copy gave its block back");

        path_t m(std::move(*p));
        check(src.live_ == 1 && m.key().size() == 4 && p->key().empty() && p->field().empty(),
              "a move takes the block and leaves the empty path");
    }
    check(src.live_ == 0, "destroying the paths returns every block");
}

}  // namespace

int main() {
    test_path_storage();
    test_register();
    test_register_policy_reset();
    test_register_unconditional();
    test_register_placeholder();
    test_creation_hook();
    test_anchor();
    test_subscribe();
    test_retire();
    test_branch_write();
    test_set_policy();
    test_app_field_store();
    test_intent_document();
    test_identity();
    test_for_each_vertex();
    test_sweep();
    test_fan_out();
    test_subscribe_target();
    test_subscribe_wire();
    test_field_reads();
    test_ace_table_append();
    test_acl_write();
    test_acl_merge();
    test_expire_subscriptions();
#if defined(__unix__)
    test_init_exhaustion_message();
#endif
    return tr::testing::summary("graph_seam_refusal");
}
