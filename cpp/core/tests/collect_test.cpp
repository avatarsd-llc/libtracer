/**
 * @file
 * @brief graph_t::collect() / parked_seam_count() — the explicit end of retirement's
 *        value-seam park (#576, the direction-3 ruling that supersedes ADR-0072).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `retire()` detaches a vertex's value seam and parks it, because the seam is read lock-free
 * and the retiring thread cannot free a block a reader may still hold. Until #576 the park
 * had ONE append site and ZERO release sites, so a BUS node's connection teardown
 * (`transport_vertex_t::remove_connection` retires the `/net/<module>/<name>` identity
 * vertex) leaked its seam block (then ~96 B of `std::function`) permanently. Four properties are
 * asserted here:
 *
 *   (a) the park is BOUNDED and OBSERVABLE — N retired seam-bearing vertices show as N
 *       parked seams, and `collect()` takes that to 0;
 *   (b) the free runs NO user code. Three earlier design rounds each died on a free that put
 *       arbitrary user destructor code (a `std::function`'s captures) inside the graph's map
 *       lock; since RFC-0028 slice 7 a seam is a `{fn, ctx}` hook that owns nothing, so the
 *       parked block is trivially destructible and the caller's context is never touched.
 *   (c) the population is keyed on handler PRESENCE, never on `role_t`: `adopt_identity`
 *       allocates the seam iff `on_read || on_write || on_children`. `STORED_VALUE` +
 *       `{on_read}` parks 1; `HANDLER` + an empty `handlers_t` parks 0 — the exact inverse
 *       of a role-keyed reading. `STORED_VALUE` + `{on_children}` is the PRODUCTION shape
 *       (the `/net/<module>/<name>` identity vertex of a bus link);
 *   (d) `transport_vertex_t::remove_connection` end to end, over both link shapes: a
 *       bus-capable link (the `peer_named = true` / CAN shape, `bus() != nullptr`) parks one
 *       seam per teardown and `collect()` drains it, while the point-to-point control
 *       (`bus() == nullptr` — every dial link, UDP, loopback, a default-wired server) parks
 *       ZERO. Both halves matter: a default-transport embedder needs no quiescent point, and
 *       a bus node is the one that leaks without one;
 *   (e) the graph keeps ONE park for every kind (#2118): seams, a removed link's block, a
 *       creator endpoint's context and an embedder's release, all drained by one collect();
 *   (f) collect() gives the park's own capacity back once a call's peak use is at most a
 *       quarter of it (so on the call after the one that drains a burst), keeps the
 *       room a reservation promised, and keeps its block when the smaller one is refused;
 *   (g) the park is bounded at compile time (kParkEntries): past it, growth is refused and
 *       counted; collect() makes room; a reserved teardown still succeeds at the bound, and
 *       one that needs more than it reserved is refused whole and can be asked again.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "peer_link_by_name.hpp"
#include "test_support.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::handlers_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::net::bus_link_t;
using tr::net::fwd_router_t;
using tr::net::transport_vertex_t;

using tr::testing::check;

/** @brief An inert `on_read` seam — enough to make a vertex allocate a `value_handlers_t`. */
tr::graph::result_t<tr::graph::value_ref_t> inert_read() {
    return std::unexpected(status_t::NOT_FOUND);
}

/** @brief Register `/dev/h<i>` as a HANDLER bearing an inert value seam. */
vertex_handle_t make_handler_vertex(graph_t& g, const std::string& path) {
    handlers_t h;
    auto h_on_read = [] { return inert_read(); };
    h.on_read = tr::graph::thunk(h_on_read);
    return g.register_vertex(path_t(path), role_t::HANDLER, std::move(h));
}

/**
 * @brief Register @p path in the PRODUCTION shape: `role_t::STORED_VALUE` bearing an
 *        `on_children` seam.
 *
 * This is exactly what `transport_vertex_t::add_connection` builds for a bus link's
 * `/net/<module>/<name>` identity vertex — a synthesized `:children[]` listing on a
 * STORED_VALUE vertex (ADR-0044). It is the shape a role-keyed reading of the park
 * excludes, and the only one #576 exists for.
 */
vertex_handle_t make_stored_value_children_vertex(graph_t& g, const std::string& path) {
    handlers_t h;
    auto h_on_children = []() -> tr::graph::result_t<tr::view::view_t> {
        return std::unexpected(status_t::NOT_FOUND);
    };
    h.on_children = tr::graph::thunk(h_on_children);
    return g.register_vertex(path_t(path), role_t::STORED_VALUE, std::move(h));
}

// ---------------------------------------------------------------------------
// (a) The park is bounded and observable: N retirements => N parked => collect => 0.
void test_parked_count_and_collect() {
    std::printf("#576(a): the parked-seam count tracks retirement, and collect() drains it:\n");
    graph_t g;
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);

    check(g.parked_seam_count() == 0, "a fresh graph parks nothing");

    constexpr int kN = 5;
    std::vector<vertex_handle_t> handlers;
    for (int i = 0; i < kN; ++i)
        handlers.push_back(make_handler_vertex(g, "/dev/h" + std::to_string(i)));
    check(g.parked_seam_count() == 0, "registering handler vertices parks nothing");

    // A vertex with NO value seam parks nothing when retired — the park counts seams, not
    // retirements (a leaf/app-field vertex never allocated a value_handlers_t).
    const vertex_handle_t plain = g.register_vertex(path_t("/dev/plain"), role_t::STORED_VALUE);
    check(g.retire(plain).has_value(), "retire a seamless STORED_VALUE vertex");
    check(g.parked_seam_count() == 0, "retiring a seamless vertex parks nothing");

    for (int i = 0; i < kN; ++i)
        check(g.retire(handlers[static_cast<std::size_t>(i)]).has_value(),
              "retire /dev/h" + std::to_string(i));
    check(g.parked_seam_count() == static_cast<std::size_t>(kN),
          "N retired handler-bearing vertices == N parked seams (the leak, made observable)");

    g.collect();
    check(g.parked_seam_count() == 0, "collect() drained the park to 0");

    g.collect();
    check(g.parked_seam_count() == 0, "collect() on an empty park is a no-op (idempotent)");

    // The cycle repeats — collect() does not disable parking, it empties it.
    const vertex_handle_t again = make_handler_vertex(g, "/dev/again");
    check(g.retire(again).has_value(), "retire a freshly registered handler vertex");
    check(g.parked_seam_count() == 1, "the park refills after a collect");
    g.collect();
    check(g.parked_seam_count() == 0, "and drains again");

    // The live graph is untouched by a collect.
    (void)g.register_vertex(path_t("/dev/live"), role_t::STORED_VALUE);
    g.collect();
    check(g.find(path_t("/dev/live").key()).has_value(), "collect() leaves live vertices alone");
}

// ---------------------------------------------------------------------------
// (b) The free runs no user code at all, so no lock placement can make it deadlock.
void test_free_runs_no_user_code() {
    std::printf("#576(b): freeing a parked seam runs NO user code (RFC-0028 D10):\n");
    // The hazard (b) used to guard — a parked `std::function` whose captured state's DESTRUCTOR
    // re-enters the graph from inside `collect()` — is gone by construction: a seam is a
    // `{fn, ctx}` hook that owns nothing, so the block `collect()` frees has a trivial
    // destructor and the caller's context is never touched by the free.
    static_assert(std::is_trivially_destructible_v<tr::graph::value_handlers_t>,
                  "a parked seam block must free without running user code");
    struct ctx_t {
        int reads = 0;
    } ctx;

    graph_t g;
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    handlers_t h;
    h.on_read = {[](void* c) -> tr::graph::result_t<tr::graph::value_ref_t> {
                     ++static_cast<ctx_t*>(c)->reads;
                     return inert_read();
                 },
                 &ctx};
    const vertex_handle_t v = g.register_vertex(path_t("/dev/seam"), role_t::HANDLER, h);
    check(g.retire(v).has_value(), "retire the vertex bearing the seam");
    check(g.parked_seam_count() == 1, "its seam block is parked, not yet freed");
    g.collect();
    check(g.parked_seam_count() == 0, "collect() freed it");
    check(ctx.reads == 0, "and the caller's context was never called or touched by the free");
}

// ---------------------------------------------------------------------------
// (c) The park is keyed on handler PRESENCE, not on role_t. The published contract used to
// say "HANDLER-role vertex", which is the exact inverse of what adopt_identity does — and
// excluded the one production site the collector exists for.
void test_park_is_keyed_on_handler_presence_not_role() {
    std::printf("#576(c): the park is keyed on handler PRESENCE, never on role_t:\n");
    graph_t g;
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);

    // STORED_VALUE + {on_read}: the role says "not a handler", the seam exists anyway.
    handlers_t sv_read;
    auto sv_read_on_read = [] { return inert_read(); };
    sv_read.on_read = tr::graph::thunk(sv_read_on_read);
    const vertex_handle_t sv =
        g.register_vertex(path_t("/dev/sv_read"), role_t::STORED_VALUE, std::move(sv_read));
    check(g.retire(sv).has_value(), "retire a STORED_VALUE vertex carrying {on_read}");
    check(g.parked_seam_count() == 1, "STORED_VALUE + {on_read} PARKS ONE (role is not consulted)");
    g.collect();

    // HANDLER + an empty handlers_t: the role says "handler", no seam was ever allocated.
    const vertex_handle_t bare =
        g.register_vertex(path_t("/dev/bare_handler"), role_t::HANDLER, handlers_t{});
    check(g.retire(bare).has_value(), "retire a HANDLER-role vertex with an EMPTY handlers_t");
    check(g.parked_seam_count() == 0, "HANDLER + {} parks NOTHING (the inverse of the old text)");

    // The production shape: STORED_VALUE + {on_children} — the /net/<module>/<name> identity
    // vertex of a bus link. A role-keyed quiescent point excludes exactly this.
    const vertex_handle_t prod = make_stored_value_children_vertex(g, "/dev/identity");
    check(g.retire(prod).has_value(), "retire a STORED_VALUE vertex carrying {on_children}");
    check(g.parked_seam_count() == 1,
          "STORED_VALUE + {on_children} PARKS ONE — the production identity-vertex shape");
    g.collect();
    check(g.parked_seam_count() == 0, "collect() drains the production shape too");

    // And the third seam, for completeness: presence of ANY of the three allocates.
    handlers_t sv_write;
    auto sv_write_on_write = [](const tr::graph::value_t&,
                                const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
        return {};
    };
    sv_write.on_write = tr::graph::thunk(sv_write_on_write);
    const vertex_handle_t w =
        g.register_vertex(path_t("/dev/sv_write"), role_t::STORED_VALUE, std::move(sv_write));
    check(g.retire(w).has_value(), "retire a STORED_VALUE vertex carrying {on_write}");
    check(g.parked_seam_count() == 1, "STORED_VALUE + {on_write} parks one as well");
    g.collect();
}

// ---------------------------------------------------------------------------
// (d) transport_vertex_t::remove_connection END TO END, over both link shapes.
//
// A transport that records nothing and opens nothing — the point-to-point control. Its
// bus() keeps transport_t's default nullptr, which is every dial link, UDP, loopback and a
// default-wired tcp/ws server.
class p2p_link_t : public tr::net::transport_t {
   public:
    void send(std::span<const std::byte> frame) override { (void)frame; }
    void send(std::span<const std::span<const std::byte>>) override {}
};

/**
 * @brief A bus-capable link: `bus()` returns its own facet, exactly as `can_transport_t`
 *        does unconditionally and as tcp/ws do when wired `peer_named = true`.
 *
 * That single property is what makes `add_connection` install an `on_children` on the
 * identity vertex — and therefore what makes the teardown park a seam.
 */
class bus_capable_link_t : public tr::net::transport_t, public bus_link_t {
   public:
    void send(std::span<const std::byte> frame) override { (void)frame; }
    void send(std::span<const std::span<const std::byte>>) override {}
    [[nodiscard]] bus_link_t* bus() override { return this; }

    void enumerate_peers(const peer_visitor_t& visit) const override { visit("p0"); }
    tr::net::transport_t* peer_link_of(tr::net::peer_handle_t p) override {
        return tr::testing::peer_link_by_name(*this, p);
    }
    [[nodiscard]] tr::net::transport_t* peer_link(std::string_view peer) override {
        return peer == "p0" ? this : nullptr;
    }
    /** @brief One census peer, so every valid handle resolves to its name (#1294). */
    [[nodiscard]] std::string_view peer_name(tr::net::peer_handle_t peer,
                                             std::span<char>) const override {
        return peer.valid() ? "p0" : std::string_view{};
    }
};

/** @brief A bus-capable link the plane owns, counting its shut-downs. */
class counted_bus_link_t final : public bus_capable_link_t {
   public:
    void shut_down() override { ++shut_downs; }
    static inline int shut_downs = 0; /**< @brief `shut_down` calls, all instances. */
};

/** @brief SPEC{ name } with no config — the provide_link-staged connection form. */
tr::view::view_t conn_spec(std::string_view name) { return tr::net::conn_spec_t(name).view(); }

/** @brief The module staged connections mount under here. */
constexpr std::string_view kModule = "ws-client";

/** @brief The qualified key of connection @p name (RFC-0014 §1 / ADR-0061, #605). */
std::string mount_of(std::string_view name) {
    return "net/" + std::string(kModule) + "/" + std::string(name);
}

/**
 * @brief Create connection @p name over the staged @p link through the module's CREATOR
 *        ENDPOINT — `/net/<module>/conn`, the one creation door since RFC-0014 S7.
 *
 * The module is declared with an EMPTY kind: a staged link bypasses the transport factory, so
 * there is no kind to name, and the kind-less SPEC below resolves to this single declaration.
 * `register_module` deduplicates on (kind, role), so repeating it per create declares once.
 */
bool create_conn(graph_t& g, transport_vertex_t& net, tr::net::transport_t& link,
                 std::string_view name) {
    if (!net.register_module(std::string(kModule), "", tr::net::conn_role_t::DIAL)) return false;
    net.provide_link(std::string(kModule), std::string(name), link);
    const auto p = path_t::parse("/net/" + std::string(kModule) + "/conn");
    if (!p) return false;
    return g.write(*p, conn_spec(name)).has_value();
}

void test_remove_connection_parks_only_over_a_bus_link() {
    std::printf("#576(d): remove_connection parks over a BUS link and NOT point-to-point:\n");

    // --- the control: a point-to-point link. bus() == nullptr, so add_connection installs
    // no on_children, so the identity vertex bears no seam, so teardown parks nothing.
    {
        graph_t g;
        fwd_router_t router(g, tr::net::boot_epoch_t{1});
        transport_vertex_t net(g, router);
        p2p_link_t link;
        check(create_conn(g, net, link, "p2p"), "created /net/ws-client/p2p over a p2p link");
        check(g.parked_seam_count() == 0, "creating it parks nothing");
        check(net.remove_connection(mount_of("p2p")).has_value(), "remove_connection succeeds");
        check(g.parked_seam_count() == 0,
              "a POINT-TO-POINT teardown parks ZERO — no quiescent point is owed");
        const auto after = g.read(*path_t::parse("/net/ws-client/p2p"));
        check(!after && after.error() == status_t::NOT_FOUND, "and the identity vertex is retired");
    }

    // --- the leaking case: a bus-capable link (the CAN / peer_named=true shape).
    {
        graph_t g;
        fwd_router_t router(g, tr::net::boot_epoch_t{1});
        transport_vertex_t net(g, router);
        bus_capable_link_t link;
        check(create_conn(g, net, link, "bus"), "created /net/ws-client/bus over a BUS link");
        check(g.parked_seam_count() == 0, "creating it parks nothing");
        check(net.remove_connection(mount_of("bus")).has_value(), "remove_connection succeeds");
        check(g.parked_seam_count() == 1,
              "a BUS-link teardown parks ONE seam — the ~96 B that leaked before #576");
        g.collect();
        check(g.parked_seam_count() == 0, "collect() drains it");

        // Churn: the leak was unbounded growth, so prove the cycle is now bounded.
        std::size_t high_water = 0;
        bool every_cycle_ok = true;
        for (int i = 0; i < 16; ++i) {
            every_cycle_ok = every_cycle_ok && create_conn(g, net, link, "bus") &&
                             net.remove_connection(mount_of("bus")).has_value();
            high_water = std::max(high_water, g.parked_seam_count());
            g.collect();
        }
        check(every_cycle_ok, "16 further bus connect/teardown cycles each completed");
        check(high_water == 1, "and never exceed 1 parked seam with collect() in the loop");
        check(g.parked_seam_count() == 0, "and end at 0");
    }
}

// ---------------------------------------------------------------------------
// The reported symptom: a retire/revive churn cycle no longer grows the park without bound.
void test_churn_is_bounded_by_collect() {
    std::printf("#576: peer churn no longer grows the park without bound:\n");
    graph_t g;
    (void)g.register_vertex(path_t("/net"), role_t::STORED_VALUE);

    std::size_t high_water = 0;
    bool every_retire_ok = true;
    for (int i = 0; i < 64; ++i) {
        // The graph-level churn shape (the end-to-end transport drive lives in (d)): register
        // an identity vertex in the production shape — STORED_VALUE bearing an on_children,
        // as a bus link's /net/<module>/<name> is — then retire it on teardown.
        const vertex_handle_t conn = make_stored_value_children_vertex(g, "/net/peer");
        every_retire_ok = every_retire_ok && g.retire(conn).has_value();
        const std::size_t parked = g.parked_seam_count();
        if (parked > high_water) high_water = parked;
        g.collect();
    }
    check(every_retire_ok, "64 connect/teardown cycles each retired cleanly");
    check(high_water <= 1, "with collect() in the teardown loop the park never exceeds 1");
    check(g.parked_seam_count() == 0, "and ends empty after 64 connect/teardown cycles");
}

// ---------------------------------------------------------------------------
// (e) ONE park for every kind (#2118): value seams, a removed link's block, a creator
// endpoint's context and an embedder's own release all wait in the same park and leave at
// the same collect().

/** @brief A heap source that counts the blocks it has out, so a drain is a number. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : tr::mem::block_source_t("counting") {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (refuse) return nullptr;
        void* const p = ::operator new(bytes, std::align_val_t{align}, std::nothrow);
        live += p != nullptr;
        return p;
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        --live;
        ::operator delete(p, bytes, std::align_val_t{align});
    }
    [[nodiscard]] tr::mem::source_stats_t stats() const noexcept override { return {}; }
    std::size_t live = 0; /**< @brief Blocks handed out and not given back. */
    bool refuse = false;  /**< @brief Refuse every request while set. */
};

/** @brief A release that counts its runs. */
void count_runs(void* c) { ++*static_cast<int*>(c); }

void test_one_park_drains_every_kind() {
    std::printf("#2118(e): one park holds every kind, and one collect() drains them all:\n");
    counting_source_t src;
    graph_t g(src);
    int runs = 0;
    std::size_t before = 0;
    std::size_t seams = 0;
    {
        fwd_router_t router(g, tr::net::boot_epoch_t{1});
        transport_vertex_t net(g, router);
        bus_capable_link_t link;
        // A bus connection's teardown parks a seam AND its link block.
        check(create_conn(g, net, link, "bus"), "created a bus connection");
        check(net.remove_connection(mount_of("bus")).has_value(), "and removed it");
        // An embedder's own release, and a seam vertex of its own.
        check(g.park_release({&runs, &count_runs}).has_value(), "park an embedder release");
        check(g.retire(make_handler_vertex(g, "/dev/mixed")).has_value(), "retire a seam vertex");
        seams = g.parked_seam_count();
        std::printf("  %zu seams parked beside 2 releases, %zu blocks out\n", seams, src.live);
        check(seams == 2, "the identity and handler seams are parked");
        check(runs == 0, "and nothing has run before collect()");
        before = src.live;
        // The plane's destructor parks its creator endpoint's seam AND its context, then runs
        // the collect() that frees them all, as its links' join (#2813).
    }
    check(g.parked_seam_count() == 0, "one collect() frees every seam");
    check(runs == 1, "and runs the embedder release exactly once");
    // The two seam blocks, the link's park block and the endpoint's context (its module
    // string included) are back in the source.
    check(before - src.live >= seams + 2, "and frees the link block and the endpoint context");
    // The first collect() drained the park, the second gives its unused block back.
    const std::size_t after = src.live - std::size_t{g.park_capacity() != 0};
    g.collect();
    check(src.live == after && g.park_capacity() == 0 && runs == 1,
          "a second collect() finds nothing left but the park's own block");
}

// ---------------------------------------------------------------------------
// (f) collect() gives the park's capacity back: a burst of retirements does not keep its
// high-water block, the room a reservation promised survives, and a refused smaller block
// changes nothing but the capacity.
void test_collect_gives_capacity_back() {
    std::printf("(f): collect() gives the park's capacity back:\n");
    counting_source_t src;
    graph_t g(src);
    int runs = 0;
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    check(g.park_capacity() == 0, "a fresh graph's park holds no block");

    // Half the build's park bound at most, so the burst fits a NARROW park too.
    const int kBurst = static_cast<int>(std::min<std::size_t>(100, tr::graph::kParkEntries / 2));
    const auto burst = [&g, kBurst] {
        bool ok = true;
        for (int i = 0; i < kBurst; ++i)
            ok = ok && g.retire(make_handler_vertex(g, "/dev/b" + std::to_string(i))).has_value();
        return ok;
    };

    check(burst(), "a burst of seam-bearing retirements");
    const std::size_t high = g.park_capacity();
    check(g.parked_seam_count() == static_cast<std::size_t>(kBurst) &&
              high >= static_cast<std::size_t>(kBurst),
          "parks every one of their seams");
    g.collect();
    check(g.parked_seam_count() == 0 && g.park_capacity() == high,
          "collect() drains the park; the interval used the block, so it is kept");
    g.collect();
    check(g.park_capacity() == 0, "the next collect() finds it unused and returns it");

    // A reservation is room the park must keep: collect() shrinks to twice it, not below.
    check(g.reserve_park().has_value(), "reserve one park slot");
    check(burst(), "a second burst beside the reservation");
    g.collect();
    const std::size_t again = g.park_capacity();
    check(g.parked_seam_count() == 0 && again >= static_cast<std::size_t>(kBurst),
          "drained, the block kept for one call");
    src.refuse = true;
    g.collect();
    check(g.park_capacity() == again, "a refused smaller block leaves the park as it is");
    src.refuse = false;
    g.collect();
    check(g.park_capacity() == 2, "the next collect() shrinks to twice the reservation");

    // The kept room is real: the reserved park cannot be refused, the source refusing or not.
    src.refuse = true;
    g.park_reserved({&runs, &count_runs});
    src.refuse = false;
    g.collect();
    check(runs == 1, "the reserved release ran");
    g.collect();
    check(g.park_capacity() == 0, "and with nothing reserved the block goes back");

    // A park that fills to the same level between calls keeps its block: no regrowth.
    check(g.reserve_park().has_value(), "reserve one park slot again");
    const auto cycle = [&g] {
        bool ok = true;
        for (int i = 0; i < 3; ++i)
            ok = ok && g.retire(make_handler_vertex(g, "/dev/c" + std::to_string(i))).has_value();
        g.collect();
        return ok;
    };
    check(cycle(), "one cycle of 3 retirements and a collect()");
    const std::size_t steady = g.park_capacity();
    bool same = true;
    for (int i = 0; i < 8; ++i) same = cycle() && same && g.park_capacity() == steady;
    check(same && steady >= 4, "eight more cycles keep the same block");
    g.unreserve_park();
}

// ---------------------------------------------------------------------------
// (g) The park is bounded at compile time (kParkEntries): past it, growth is refused and
// counted, never served by eviction; collect() makes room again; and a bus connection's
// teardown, whose entries were reserved at its creation, still succeeds at the bound.

/** @brief Reserve park slots until the bound refuses one; answers how many were taken. */
std::size_t fill_park(graph_t& g) {
    std::size_t taken = 0;
    while (g.reserve_park().has_value()) ++taken;
    return taken;
}

/** @brief Give back @p n reservations. */
void unfill_park(graph_t& g, std::size_t n) {
    for (; n != 0; --n) g.unreserve_park();
}

void test_park_is_bounded() {
    std::printf("(g): the park is bounded at kParkEntries = %zu:\n", tr::graph::kParkEntries);
    {
        graph_t g;
        (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
        const vertex_handle_t seam = make_handler_vertex(g, "/dev/seam");
        const std::size_t taken = fill_park(g);
        check(taken == tr::graph::kParkEntries, "exactly kParkEntries reservations fit");
        check(g.reclaim_refusals().park_refused == 1, "the one past it is refused and counted");
        check(g.park_capacity() <= tr::graph::kParkEntries, "the block never grows past the bound");
        const auto r = g.retire(seam);
        check(!r && r.error() == status_t::BACKPRESSURE, "a seam retire at the bound is refused");
        check(g.reclaim_refusals().retire_refused == 1, "and counted");
        check(g.find(path_t("/dev/seam").key()).has_value(), "and retires nothing");
        const vertex_handle_t plain = g.register_vertex(path_t("/dev/plain"), role_t::STORED_VALUE);
        check(g.retire(plain).has_value(), "a seamless retire needs no entry and still succeeds");

        unfill_park(g, 1);
        check(g.retire(seam).has_value(), "one slot given back: the seam retire fits");
        check(!g.reserve_park().has_value(), "and the park is full again");
        g.collect();
        check(g.parked_seam_count() == 0, "collect() frees the seam");
        check(g.reserve_park().has_value(), "and its room comes back");
        unfill_park(g, taken);
    }
    {
        // Filled with parked entries, not reservations: one path retired and revived with no
        // collect() until the bound refuses, then drained and given back.
        graph_t g;
        (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
        std::size_t parked = 0;
        while (g.retire(make_handler_vertex(g, "/dev/fill")).has_value()) ++parked;
        check(parked == tr::graph::kParkEntries, "exactly kParkEntries retirements park");
        check(g.parked_seam_count() == parked && g.reclaim_refusals().retire_refused == 1,
              "every one is parked, and the one past the bound is refused and counted");
        const std::size_t full = g.park_capacity();
        check(full >= parked && full <= tr::graph::kParkEntries,
              "the block holds them and is no larger than the bound");
        g.collect();
        check(g.parked_seam_count() == 0 && g.park_capacity() == full,
              "collect() drains the full park and keeps the block it used");
        g.collect();
        check(g.park_capacity() == 0, "and the next collect() returns it");
        const auto last = g.find(path_t("/dev/fill").key());
        check(last && g.retire(*last).has_value(), "the refused retirement fits now");
    }
    {
        // A plane destroyed with a connection whose retire does not fit collects once and
        // asks again: what was ripe makes room, and the connection is retired, not forced.
        graph_t g;
        fwd_router_t router(g, tr::net::boot_epoch_t{1});
        (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
        counted_bus_link_t::shut_downs = 0;
        {
            transport_vertex_t net(g, router);
            (void)net.register_module("own", "counted", tr::net::conn_role_t::DIAL);
            net.register_transport_type(
                "counted",
                [](const tr::net::conn_settings_t&, const tr::wire::tlv_node_t*,
                   tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
                    return tr::net::make_transport<counted_bus_link_t>(src);
                });
            check(g.write(path_t("/net/own/conn"), conn_spec("c")).has_value(),
                  "created an owned bus connection");
            (void)make_handler_vertex(g, "/net/own/c/app");
            while (g.retire(make_handler_vertex(g, "/dev/fill")).has_value()) {
            }
            check(g.reclaim_refusals().retire_refused == 1, "the park is full of parked seams");
        }
        check(g.reclaim_refusals().retire_refused == 2,
              "the destruction's first retire was refused, and no other");
        check(!g.find(path_t("/net/own/c").key()).has_value(),
              "after its collect() the connection's vertex was retired");
        check(counted_bus_link_t::shut_downs == 1, "and its link shut down once");
        g.collect();
        check(g.parked_seam_count() == 0, "a collect() drains what the destruction parked");
    }
    {
        graph_t g;
        fwd_router_t router(g, tr::net::boot_epoch_t{1});
        transport_vertex_t net(g, router);
        bus_capable_link_t link;
        p2p_link_t p2p;
        check(create_conn(g, net, link, "bus"), "created a bus connection");
        check(create_conn(g, net, p2p, "p2p"), "and a point-to-point one");
        const std::size_t taken = fill_park(g);
        bus_capable_link_t late;
        check(!create_conn(g, net, late, "late"), "at the bound a further create is refused");
        check(net.remove_connection(mount_of("bus")).has_value(),
              "a bus teardown at the bound still succeeds");
        check(g.parked_seam_count() == 1, "and parks its identity seam");
        check(net.remove_connection(mount_of("p2p")).has_value(),
              "a point-to-point teardown at the bound succeeds too");
        unfill_park(g, taken);
        g.collect();
        check(g.parked_seam_count() == 0, "collect() drains both teardowns");
        check(create_conn(g, net, late, "late"), "and a create fits again");
    }
    {
        // A retire takes one slot per value seam in the subtree and the plane reserves only
        // its own, so with an application seam beneath the connection and no room for it the
        // removal is refused whole: the connection stays as it was and can be removed later.
        graph_t g;
        fwd_router_t router(g, tr::net::boot_epoch_t{1});
        transport_vertex_t net(g, router);
        (void)net.register_module("own", "counted", tr::net::conn_role_t::DIAL);
        net.register_transport_type(
            "counted",
            [](const tr::net::conn_settings_t&, const tr::wire::tlv_node_t*,
               tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
                return tr::net::make_transport<counted_bus_link_t>(src);
            });
        const path_t endpoint("/net/own/conn");
        const std::string mount = "net/own/c";
        counted_bus_link_t::shut_downs = 0;
        check(g.write(endpoint, conn_spec("c")).has_value(), "created an owned bus connection");
        (void)make_handler_vertex(g, "/" + mount + "/app");
        const std::size_t taken = fill_park(g);
        const auto intact = [&] {
            return net.settings_of(mount).has_value() &&
                   router.registry().by_name(mount) != nullptr &&
                   g.find(path_t("/" + mount).key()).has_value() &&
                   g.find(path_t("/" + mount + "/app").key()).has_value() &&
                   counted_bus_link_t::shut_downs == 0 && g.parked_seam_count() == 0;
        };
        const auto first = net.remove_connection(mount);
        check(!first && first.error() == status_t::BACKPRESSURE,
              "a removal whose retire does not fit is refused");
        check(intact(), "and leaves the entry, the route, the link and the subtree in place");
        const auto again = g.write(endpoint, tr::net::conn_remove("c"));
        check(!again && again.error() == status_t::BACKPRESSURE,
              "asked again through the endpoint, it is refused again");
        check(intact(), "and still changes nothing");
        check(g.reserve_park().has_value() == false, "the connection's reservations are kept");
        unfill_park(g, 1);
        check(net.remove_connection(mount).has_value(), "with room for the seam it succeeds");
        check(!net.settings_of(mount).has_value() && router.registry().by_name(mount) == nullptr,
              "the entry and the route are gone");
        check(counted_bus_link_t::shut_downs == 1, "the link was shut down once");
        check(g.parked_seam_count() == 2, "the identity seam and the application's are parked");
        unfill_park(g, taken - 1);
        g.collect();
        check(g.parked_seam_count() == 0, "collect() drains the teardown");
    }
}

}  // namespace

int main() {
    test_parked_count_and_collect();
    test_free_runs_no_user_code();
    test_park_is_keyed_on_handler_presence_not_role();
    test_remove_connection_parks_only_over_a_bus_link();
    test_churn_is_bounded_by_collect();
    test_one_park_drains_every_kind();
    test_collect_gives_capacity_back();
    test_park_is_bounded();

    return tr::testing::summary("collect");
}
