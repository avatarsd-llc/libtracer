/**
 * @file
 * @brief graph_t::retire() — RFC-0009 §B/§C/§E.6 vertex retirement (#407).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Asserts the properties retirement exists for, and the ones a NAIVE retire (just
 * flip registered_) would get wrong:
 *   - §B.2 the vertex becomes invisible to find / read / :children[];
 *   - §C.2 a revived-but-unwritten path reads not_found, NOT the retired owner's value;
 *   - §B.6 re-virginize: a revived vertex inherits NONE of the retired owner's state —
 *     the confused-deputy (stale ACEs) and the stale-handler (a lock-free UAF) are the
 *     two the panel proved a flag-flip alone would ship;
 *   - §B.3 retiring a vertex retires its whole subtree;
 *   - §B.4 idempotent; §B.5 delivers nothing.
 *
 * Two ordering cases hold a write inside its admission filter, after it resolved the vertex
 * and before its store, while the vertex is retired (and revived): the store must not survive
 * into the next registration (§B.6.1, §C.2).
 *
 * Three cases keep an await armed across a retire and a new registration: the first write
 * after it wakes the await, which answers not_found (§B.6.2, §C.2).
 *
 * The final test races a lock-free :children reader against a retire on the same vertex
 * — the case the atomic-swap-and-park handler machinery exists for. It carries its own
 * weight under ThreadSanitizer (core-ci.yml `tsan` gate).
 */

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_await.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::ace_t;
using tr::graph::ace_type_t;
using tr::graph::acl_right_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::make_value;

std::vector<std::byte> as_bytes(std::string_view s) {
    std::vector<std::byte> out(s.size());
    if (!s.empty()) std::memcpy(out.data(), s.data(), s.size());
    return out;
}

tr::view::view_t val_u8(std::uint8_t b) {
    const std::byte one[1] = {std::byte{b}};
    return make_value(one);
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

std::vector<std::byte> acl_granting(std::string_view subject, std::uint32_t mask,
                                    std::uint8_t flags = 0) {
    std::vector<ace_t> a;
    a.push_back(ace_t{.type = ace_type_t::ALLOW,
                      .flags = flags,
                      .subject = tr::graph::subject_of(subject),
                      .access_mask = mask});
    return tr::graph::encode_acl(a);
}

constexpr std::uint32_t bit(acl_right_t r) { return static_cast<std::uint32_t>(r); }

// ---------------------------------------------------------------------------
// §B.2 — a retired vertex is invisible to find / read / :children[].
void test_retire_hides_vertex() {
    std::printf("§B.2: a retired vertex is invisible (find / read / :children):\n");
    graph_t g;
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    vertex_handle_t b = g.register_vertex(path_t("/dev/b"), role_t::STORED_VALUE);
    (void)g.write(b, val_u8(0x55));

    check(g.read(path_t("/dev/b")).has_value(), "before retire: /dev/b reads");
    check(g.find(path_t("/dev/b").key()).has_value(), "before retire: /dev/b resolves via find");

    check(g.retire(b).has_value(), "retire(/dev/b) succeeds");

    const auto r = g.read(path_t("/dev/b"));
    check(!r.has_value() && r.error() == status_t::NOT_FOUND,
          "after retire: /dev/b reads NOT_FOUND (0x0020, as never-built)");
    check(!g.find(path_t("/dev/b").key()).has_value(), "after retire: /dev/b no longer resolves");
    // The parent's :children[] no longer lists it (the enumerated children exclude
    // unregistered nodes).
    const auto kids = g.read(path_t("/dev:children"));
    check(kids.has_value(), "/dev:children still reads");
    if (kids.has_value()) {
        const tr::view::view_t flat = (*kids)->flatten();
        const auto dec = tr::wire::decode(flat.bytes());
        const bool lists_b = dec && [&] {
            for (const auto& m : dec->children)
                for (const auto& gc : m.children)
                    if (gc.type == type_t::NAME && tr::detail::as_string_view(gc.payload) == "b")
                        return true;
            return false;
        }();
        check(!lists_b, "/dev:children no longer lists the retired child 'b'");
    }
}

// ---------------------------------------------------------------------------
// §B.4 / §C.2 / §E.1 — revive succeeds (not PATH_IN_USE), and is a fresh vertex.
void test_revive_is_fresh() {
    std::printf("§E.1: a registration revives a retired path as a FRESH vertex:\n");
    graph_t g;
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    vertex_handle_t b = g.register_vertex(path_t("/dev/b"), role_t::STORED_VALUE);
    (void)g.write(b, val_u8(0x55));
    check(g.retire(b).has_value(), "retire(/dev/b)");

    // §B.4: re-registering the same path succeeds — it is not PATH_IN_USE anymore.
    const auto revived = g.try_register_vertex(path_t("/dev/b"), role_t::STORED_VALUE);
    check(revived.has_value(), "revive: re-register /dev/b succeeds (NOT PATH_IN_USE)");

    // §C.2: the revived path is valueless — the retired owner's 0x55 is GONE.
    const auto r = g.read(path_t("/dev/b"));
    check(!r.has_value() && r.error() == status_t::NOT_FOUND,
          "revived /dev/b reads NOT_FOUND — the retired LKV did not survive");

    // And it accepts a fresh write.
    if (revived.has_value()) {
        (void)g.write(*revived, val_u8(0x22));
        const auto r2 = g.read(path_t("/dev/b"));
        bool ok = false;
        if (r2.has_value()) {
            const tr::view::view_t f = (*r2)->flatten();
            ok = f.bytes().size() == 1 && f.bytes()[0] == std::byte{0x22};
        }
        check(ok, "revived /dev/b takes a fresh write (reads 0x22)");
    }
}

// ---------------------------------------------------------------------------
// §B.6 — the confused deputy: a revived path inherits its PARENT's ACL, never the
// retired owner's. This is the security core of retirement.
void test_confused_deputy() {
    std::printf("§B.6: revived path inherits the PARENT ACL, not the retired owner's:\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    (void)g.register_vertex(path_t("/net"), role_t::STORED_VALUE);
    vertex_handle_t b = g.register_vertex(path_t("/net/b"), role_t::STORED_VALUE);

    // Parent grants READ to "alice", INHERIT-flagged so descendants pick it up. The child
    // /net/b is locked to "xavier" ALONE (its own ACE shadows the inherited one).
    check(g.write(path_t("/net:acl"),
                  make_value(acl_granting("alice", bit(acl_right_t::READ), tr::graph::kAceInherit)))
              .has_value(),
          "/net:acl grants alice READ (INHERIT)");
    check(g.write(path_t("/net/b:acl"), make_value(acl_granting("xavier", bit(acl_right_t::READ))))
              .has_value(),
          "/net/b:acl grants xavier READ (its own ACE, atop the inherited alice grant)");
    (void)g.write(b, val_u8(0x01), {});  // trusted local seed

    // Baseline: /net/b's effective grants are {xavier (own), alice (inherited)} — an
    // unrelated subject is denied. xavier is the discriminating one: its access comes
    // SOLELY from the child's own ACE, which retirement must not let survive.
    check(g.read(b, "xavier").has_value(), "before retire: xavier reads /net/b (its own ACE)");
    check(!g.read(b, "mallory").has_value(), "before retire: an unrelated subject is denied");

    // Retire, then a DIFFERENT owner revives /net/b.
    check(g.retire(b).has_value(), "retire(/net/b)");
    const auto y = g.try_register_vertex(path_t("/net/b"), role_t::STORED_VALUE);
    check(y.has_value(), "revive /net/b");
    if (!y.has_value()) return;
    (void)g.write(*y, val_u8(0x02), {});  // trusted local seed on the revived vertex

    // The revived /net/b has NO own ACE → it inherits /net's policy: alice YES, xavier NO.
    check(g.read(*y, "alice").has_value(),
          "revived /net/b: alice READS — it inherited the PARENT policy");
    check(!g.read(*y, "xavier").has_value(),
          "revived /net/b: xavier DENIED — the retired owner's ACE did NOT survive (no deputy)");
}

// ---------------------------------------------------------------------------
// §B.6 — no stale handler: a revived vertex runs none of the retired owner's value seam.
void test_no_stale_handler() {
    std::printf("§B.6: a revived vertex runs none of the retired owner's handlers:\n");
    graph_t g;
    auto ran = std::make_shared<std::atomic<int>>(0);

    tr::graph::handlers_t h;
    auto h_on_children = [ran]() -> tr::graph::result_t<tr::view::view_t> {
        ran->fetch_add(1, std::memory_order_relaxed);
        // A recognisable synthesized listing (an empty POINT is enough to tell it ran).
        std::vector<std::byte> pt;
        tr::wire::emit_tlv(pt, type_t::POINT, opt_t{.pl = true}, std::span<const std::byte>{});
        const auto v = tr::view::over_bytes(pt);
        if (!v) return std::unexpected(status_t::BACKPRESSURE);
        return *v;
    };
    h.on_children = tr::graph::thunk(h_on_children);
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    vertex_handle_t handler = g.register_vertex(path_t("/dev/h"), role_t::HANDLER, std::move(h));

    (void)g.read(path_t("/dev/h:children"));  // exercises the handler once
    check(ran->load() >= 1, "the HANDLER's on_children ran before retire");

    check(g.retire(handler).has_value(), "retire(/dev/h)");
    const int before = ran->load();
    // Revive as a PLAIN stored_value (supplies NO handlers).
    const auto revived = g.try_register_vertex(path_t("/dev/h"), role_t::STORED_VALUE);
    check(revived.has_value(), "revive /dev/h as a plain stored_value");
    (void)g.read(path_t("/dev/h:children"));  // must NOT reach the retired handler
    check(ran->load() == before,
          "the retired owner's on_children did NOT run on the revived vertex (no stale seam)");
}

// ---------------------------------------------------------------------------
// §B.3 — retiring a vertex retires its whole subtree.
void test_subtree() {
    std::printf("§B.3: retire takes the whole subtree:\n");
    graph_t g;
    (void)g.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    vertex_handle_t a = g.find(path_t("/a").key()).value();
    (void)g.register_vertex(path_t("/a/b"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/a/b/c"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/a/d"), role_t::STORED_VALUE);

    check(g.retire(a).has_value(), "retire(/a)");
    for (const char* p : {"/a", "/a/b", "/a/b/c", "/a/d"}) {
        const auto r = g.read(path_t(p));
        check(!r.has_value() && r.error() == status_t::NOT_FOUND,
              std::string("subtree member gone: ") + p);
    }
    // The subtree is revivable afterwards.
    check(g.try_register_vertex(path_t("/a/b/c"), role_t::STORED_VALUE).has_value(),
          "a retired subtree member re-registers (revive through revived intermediates)");
}

// ---------------------------------------------------------------------------
// §B.4 — idempotent; §B.5 — delivers nothing.
void test_idempotent_and_silent() {
    std::printf("§B.4/§B.5: idempotent, and retirement delivers nothing:\n");
    graph_t g;
    (void)g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    vertex_handle_t leaf = g.register_vertex(path_t("/p/leaf"), role_t::STORED_VALUE);

    // A subtree subscriber above the retired vertex, to catch any spurious delivery.
    auto deliveries = std::make_shared<std::atomic<int>>(0);
    auto on_deliver = [deliveries](const tr::graph::value_t&) {
        deliveries->fetch_add(1, std::memory_order_relaxed);
    };
    (void)g.subscribe(path_t("/p"), on_deliver);
    const int before = deliveries->load();

    check(g.retire(leaf).has_value(), "retire(/p/leaf)");
    check(deliveries->load() == before, "retirement delivered nothing to the ancestor subscriber");

    // §B.4: a second retire on the same (now unregistered) vertex is a no-op success.
    check(g.retire(leaf).has_value(), "retiring an already-retired vertex succeeds (idempotent)");
    check(deliveries->load() == before, "the idempotent retire also delivered nothing");
}

// ---------------------------------------------------------------------------
// The concurrency case the atomic-swap-and-park handler machinery exists for: lock-free
// :children readers racing a retire on the same vertex. This must survive both the DATA
// race (TSAN) and the logical race a naive caller has — a check-then-call across two
// seam loads, where a swap between them throws std::bad_function_call. The window is
// widened deliberately (many concurrent readers hammering with NO gating sleep, retire
// mid-flight) so a regression aborts here rather than intermittently in CI.
void test_concurrent_read_vs_retire() {
    std::printf("TSAN: lock-free :children readers race retire on the same vertex:\n");
    auto make_handler = [] {
        tr::graph::handlers_t h;
        auto h_on_children2 = []() -> tr::graph::result_t<tr::view::view_t> {
            std::vector<std::byte> pt;
            tr::wire::emit_tlv(pt, type_t::POINT, opt_t{.pl = true}, std::span<const std::byte>{});
            const auto v = tr::view::over_bytes(pt);
            if (!v) return std::unexpected(status_t::BACKPRESSURE);
            return *v;
        };
        h.on_children = tr::graph::thunk(h_on_children2);
        return h;
    };
    graph_t g;
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/dev/h"), role_t::HANDLER, make_handler());

    std::atomic<bool> stop{false};
    std::atomic<long> reads{0};
    std::atomic<long> churns{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                (void)g.read(path_t("/dev/h:children"));  // lock-free seam load inside
                reads.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    // A churner that retires AND revives /dev/h in a tight loop: each cycle swaps the
    // seam pointer to null (retire) then to a fresh block (revive), so thousands of swaps
    // race the readers' seam loads. A between-loads swap on a naive check-then-call caller
    // throws bad_function_call — this widens the window far past the single-retire form
    // that only surfaced intermittently in CI.
    std::thread churner([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            if (auto vh = g.find(path_t("/dev/h").key()); vh.has_value()) (void)g.retire(*vh);
            (void)g.try_register_vertex(path_t("/dev/h"), role_t::HANDLER, make_handler());
            churns.fetch_add(1, std::memory_order_relaxed);
        }
    });
    while (reads.load() < 20000 || churns.load() < 2000) { /* spin until well-mixed */
    }
    stop.store(true, std::memory_order_relaxed);
    for (std::thread& r : readers) r.join();
    churner.join();
    check(true, "read-vs-retire/revive churn completed without a crash / bad_function_call / UAF");
}

/**
 * @brief The ADR-0062 stamp: retirement is OBSERVABLE to a holder of a cached resolution.
 *
 * A vertex_handle_t never dangles, so a cached handle stays *usable* across a retire —
 * which is exactly the hazard: the revived path may belong to a DIFFERENT owner. The
 * generation is what lets a holder tell "same vertex" from "same address, new occupant".
 */
void test_retire_generation() {
    std::printf("ADR-0062: a retire is observable through the generation stamp\n");
    graph_t g;
    const vertex_handle_t vh =
        g.register_vertex(*path_t::parse("/dev/sensor"), role_t::STORED_VALUE);

    const std::uint32_t before = g.retire_generation(vh);
    check(g.write(vh, make_value(as_bytes("v1"))).has_value(), "wrote a value");
    check(g.retire_generation(vh) == before,
          "an ordinary write does NOT move the generation — only retirement does");

    check(g.retire(vh).has_value(), "retired it");
    const std::uint32_t after = g.retire_generation(vh);
    check(after != before, "retiring MOVED the generation — a cached resolution is now stale");

    // Revive the same path: a fresh owner, the SAME vertex object, and a handle cached
    // before the retire compares unequal — which is the confused deputy this prevents.
    const vertex_handle_t revived =
        g.register_vertex(*path_t::parse("/dev/sensor"), role_t::STORED_VALUE);
    check(!(revived == vh),
          "revival reuses the same vertex object, and its handle names the new registration: it "
          "compares unequal to the one kept from before the retire (#3428)");
    check(g.retire_generation(revived) == after,
          "reviving does not move it again — the stamp marks the retirement, not the refill");
    check(g.retire_generation(revived) != before,
          "so a resolution cached before the retire is detectably stale AFTER revival — "
          "the case a bare cached handle would silently deliver into");

    check(g.retire(revived).has_value(), "retire it again");
    check(g.retire_generation(revived) != after, "each retirement moves it again");
}

// ---------------------------------------------------------------------------
// §B.6.1 / §C.2 — a store that a retire overtook does not survive into the next registration.

/** @brief An admission filter that holds one write inside it, after the write resolved. */
struct admit_park_t {
    std::mutex m;               /**< @brief Guards the two flags. */
    std::condition_variable cv; /**< @brief Signals each flag change. */
    bool parked = false;        /**< @brief The write is inside the filter. */
    bool released = false;      /**< @brief The write may go on. */

    /** @brief The filter: park until released, then admit unchanged. */
    tr::graph::admission_t operator()(const tr::graph::value_t&, const tr::graph::write_ctx_t&) {
        std::unique_lock lk(m);
        parked = true;
        cv.notify_all();
        cv.wait(lk, [this] { return released; });
        return std::nullopt;
    }
};

/**
 * @brief Write 0x0A to `/dev/b` with the write held in its filter while @p meanwhile runs, then
 *        @p after; answer whether the next registration at `/dev/b` reads NOT_FOUND.
 */
void store_overtaken_by_retire(const char* what, const std::function<void(graph_t&)>& meanwhile,
                               const std::function<void(graph_t&)>& after) {
    std::printf("§B.6.1: a store overtaken by a retire, %s:\n", what);
    graph_t g;
    const path_t at("/dev/b");
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    admit_park_t park;
    tr::graph::handlers_t h;
    h.on_admit = tr::graph::thunk(park);
    const vertex_handle_t b = g.register_vertex(at, role_t::STORED_VALUE, std::move(h));
    tr::graph::result_t<void> r{};
    std::thread t([&] { r = g.write(b, val_u8(0x0A)); });
    {
        std::unique_lock lk(park.m);
        park.cv.wait(lk, [&park] { return park.parked; });
    }
    meanwhile(g);
    {
        const std::lock_guard lk(park.m);
        park.released = true;
    }
    park.cv.notify_all();
    t.join();
    after(g);
    check(r.has_value(), "the overtaken write answers success (ordered before the retire)");
    const auto read = g.read(at);
    check(!read.has_value() && read.error() == status_t::NOT_FOUND,
          "the next registration reads NOT_FOUND, not the overtaken store");
    check(g.delivery_drops().no_target == 1, "the overtaken store is counted once");
}

void test_store_overtaken_by_retire() {
    const auto retire = [](graph_t& g) {
        const auto v = g.find(path_t("/dev/b").key());
        check(v.has_value() && g.retire(*v).has_value(), "retired /dev/b under the held write");
    };
    const auto revive = [](graph_t& g) {
        check(g.try_register_vertex(path_t("/dev/b"), role_t::STORED_VALUE).has_value(),
              "registered /dev/b again");
    };
    store_overtaken_by_retire(
        "landing after the next registration",
        [&](graph_t& g) {
            retire(g);
            revive(g);
        },
        [](graph_t&) {});
    store_overtaken_by_retire("landing before the next registration", retire, revive);
}

/**
 * @brief `POINT{NAME b, POINT{NAME <leaf>, VALUE byte}...}`: a branch write to `/dev/b` landing
 *        @p byte on each of @p leaves, in order.
 */
std::vector<std::byte> branch_to(std::initializer_list<std::string_view> leaves,
                                 std::uint8_t byte) {
    const std::byte one{byte};
    std::vector<std::byte> b_body;
    tr::wire::emit_name(b_body, "b");
    for (const std::string_view leaf : leaves) {
        std::vector<std::byte> leaf_body;
        tr::wire::emit_name(leaf_body, leaf);
        tr::wire::emit_tlv(leaf_body, type_t::VALUE, opt_t{}, std::span<const std::byte>(&one, 1));
        tr::wire::emit_tlv(b_body, type_t::POINT, opt_t{.pl = true}, leaf_body);
    }
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::POINT, opt_t{.pl = true}, b_body);
    return out;
}

/**
 * @brief Branch-write 0x0A to `/dev/b/x` and `/dev/b/y`, held inside `x`'s admission filter while
 *        the site @p overtaken is retired, registered again and subscribed; then check that the
 *        overtaken slice reached nobody there, and that a later branch write notifies once.
 *
 * Holding `x` while `y` is retired puts the retire between `y`'s admission and its store, which
 * is the window a generation read only at the store would miss.
 */
void branch_site_overtaken(const char* overtaken) {
    std::printf("§B.6.1: a branch landing-site store overtaken by a retire (/dev/b/%s):\n",
                overtaken);
    graph_t g;
    const path_t site(std::string("/dev/b/") + overtaken);
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    const vertex_handle_t b = g.register_vertex(path_t("/dev/b"), role_t::STORED_VALUE);
    admit_park_t park;
    tr::graph::handlers_t h;
    h.on_admit = tr::graph::thunk(park);
    (void)g.register_vertex(path_t("/dev/b/x"), role_t::STORED_VALUE, std::move(h));
    (void)g.register_vertex(path_t("/dev/b/y"), role_t::STORED_VALUE);
    std::size_t seen = 0;
    auto on_value = [&seen](const tr::graph::value_t&) { ++seen; };
    std::optional<tr::graph::subscription_t> sub;
    const std::vector<std::byte> first = branch_to({"x", "y"}, 0x0A);
    tr::graph::result_t<void> r{};
    std::thread t([&] { r = g.write(b, make_value(first)); });
    {
        std::unique_lock lk(park.m);
        park.cv.wait(lk, [&park] { return park.parked; });
    }
    const auto v = g.find(site.key());
    check(v.has_value() && g.retire(*v).has_value(), "retired the site under the held write");
    check(g.try_register_vertex(site, role_t::STORED_VALUE).has_value(), "registered it again");
    auto s = g.subscribe(site, on_value);
    check(s.has_value(), "subscribed to the next registration");
    if (s) sub.emplace(std::move(*s));
    {
        const std::lock_guard lk(park.m);
        park.released = true;
    }
    park.cv.notify_all();
    t.join();
    check(r.has_value(), "the branch write answers success");
    check(seen == 0, "the overtaken slice reached nobody at the next registration");
    const auto read = g.read(site);
    check(!read.has_value() && read.error() == status_t::NOT_FOUND,
          "the next registration reads NOT_FOUND");
    check(g.delivery_drops().no_target == 1, "the overtaken store is counted once");
    // Control: a branch write after the revive lands and notifies as usual.
    check(g.write(b, make_value(branch_to({std::string_view(overtaken)}, 0x0B))).has_value(),
          "a later branch write succeeds");
    check(seen == 1, "and notifies the next registration once");
}

void test_branch_site_store_overtaken_by_retire() {
    branch_site_overtaken("x");  // retired while its own store is held
    branch_site_overtaken("y");  // retired between its admission and its store
}

// ---------------------------------------------------------------------------
// §B.6.1 — a write that began against one registration does not run against the next.

/** @brief Holds the first lookup of `p0` until released; the caller IS the subject. */
struct lookup_park_t {
    std::mutex m;               /**< @brief Guards the two flags. */
    std::condition_variable cv; /**< @brief Signals each flag change. */
    bool parked = false;        /**< @brief A lookup is parked. */
    bool released = false;      /**< @brief The parked lookup may go on. */
};

std::expected<void, tr::wire::err_t> park_then_name(void* ctx, std::string_view caller,
                                                    tr::mem::bytes_t& out, std::uint64_t&) {
    auto& p = *static_cast<lookup_park_t*>(ctx);
    {
        std::unique_lock lk(p.m);
        if (!p.parked && caller == "p0") {
            p.parked = true;
            p.cv.notify_all();
            p.cv.wait(lk, [&p] { return p.released; });
        }
    }
    return tr::testing::subject_into(out, caller);
}

void test_handler_write_across_retire() {
    std::printf("§B.6.1: a handler write that began against one registration:\n");
    graph_t g;
    lookup_park_t park;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {park_then_name, &park});
    const path_t at("/dev/h");
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    std::size_t first = 0;
    std::size_t next = 0;
    auto first_write = [&first](const tr::graph::value_t&,
                                const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
        ++first;
        return {};
    };
    auto next_write = [&next](const tr::graph::value_t&,
                              const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
        ++next;
        return {};
    };
    tr::graph::handlers_t h1;
    h1.on_write = tr::graph::thunk(first_write);
    const vertex_handle_t h = g.register_vertex(at, role_t::HANDLER, std::move(h1));
    std::size_t seen = 0;
    auto on_value = [&seen](const tr::graph::value_t&) { ++seen; };
    std::optional<tr::graph::subscription_t> sub;
    tr::graph::result_t<void> r{};
    std::thread t([&] { r = g.write(h, val_u8(0x0A), "p0"); });
    {
        std::unique_lock lk(park.m);
        park.cv.wait(lk, [&park] { return park.parked; });
    }
    check(g.retire(h).has_value(), "retired /dev/h while the write was held");
    tr::graph::handlers_t h2;
    h2.on_write = tr::graph::thunk(next_write);
    check(g.try_register_vertex(at, role_t::HANDLER, std::move(h2)).has_value(),
          "registered /dev/h again with a handler of its own");
    auto s = g.subscribe(at, on_value);
    check(s.has_value(), "subscribed to the next registration");
    if (s) sub.emplace(std::move(*s));
    {
        const std::lock_guard lk(park.m);
        park.released = true;
    }
    park.cv.notify_all();
    t.join();
    check(!r.has_value(), "the write is refused");
    check(first == 0 && next == 0, "neither registration's handler ran it");
    check(seen == 0, "and the next registration's subscriber got nothing");
}

void test_relay_write_across_retire() {
    std::printf("§B.6.1: a relay write overtaken by a retire and a new registration:\n");
    graph_t g;
    const path_t at("/dev/r");
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    admit_park_t park;
    tr::graph::handlers_t h;
    h.on_admit = tr::graph::thunk(park);
    const vertex_handle_t r_v = g.register_vertex(at, role_t::STORED_VALUE, std::move(h));
    check(g.set_policy(r_v, {.retention = tr::graph::retention_t::NONE}).has_value(),
          "/dev/r retains nothing");
    std::size_t seen = 0;
    auto on_value = [&seen](const tr::graph::value_t&) { ++seen; };
    std::optional<tr::graph::subscription_t> sub;
    tr::graph::result_t<void> r{};
    std::thread t([&] { r = g.write(r_v, val_u8(0x0A)); });
    {
        std::unique_lock lk(park.m);
        park.cv.wait(lk, [&park] { return park.parked; });
    }
    check(g.retire(r_v).has_value(), "retired /dev/r under the held write");
    check(g.try_register_vertex(at, role_t::STORED_VALUE).has_value(), "registered it again");
    auto s = g.subscribe(at, on_value);
    check(s.has_value(), "subscribed to the next registration");
    if (s) sub.emplace(std::move(*s));
    {
        const std::lock_guard lk(park.m);
        park.released = true;
    }
    park.cv.notify_all();
    t.join();
    check(!r.has_value() && r.error() == status_t::NOT_FOUND, "the write answers NOT_FOUND");
    check(seen == 0, "the next registration's subscriber got nothing");
    check(g.delivery_drops().no_target == 1, "the refused write is counted once");
}

// ---------------------------------------------------------------------------
// §B.6.1 — a read that began against one registration does not read the next.

/**
 * @brief Run @p op (a read as `p0`) on a thread, held while `/dev/s` is retired
 *        and registered again as a HANDLER whose seams count their calls; then check the read is
 *        refused and the new registration's seams never ran.
 */
void read_across_retire(
    const char* what,
    const std::function<tr::graph::result_t<tr::graph::value_ref_t>(graph_t&, vertex_handle_t)>&
        op) {
    std::printf("§B.6.1: %s that began against one registration:\n", what);
    graph_t g;
    lookup_park_t park;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {park_then_name, &park});
    const path_t at("/dev/s");
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    auto old_read = [] { return tr::graph::value_ref_t::composed(val_u8(0x0A)); };
    auto old_children = []() -> tr::graph::result_t<tr::view::view_t> { return val_u8(0x0A); };
    tr::graph::handlers_t h1;
    h1.on_read = tr::graph::thunk(old_read);
    h1.on_children = tr::graph::thunk(old_children);
    const vertex_handle_t s = g.register_vertex(at, role_t::HANDLER, std::move(h1));
    std::size_t next = 0;
    auto next_read = [&next] {
        ++next;
        return tr::graph::value_ref_t::composed(val_u8(0x0B));
    };
    auto next_children = [&next]() -> tr::graph::result_t<tr::view::view_t> {
        ++next;
        return val_u8(0x0B);
    };
    tr::graph::result_t<tr::graph::value_ref_t> r{};
    std::thread t([&] { r = op(g, s); });
    {
        std::unique_lock lk(park.m);
        park.cv.wait(lk, [&park] { return park.parked; });
    }
    check(g.retire(s).has_value(), "retired /dev/s while the read was held");
    tr::graph::handlers_t h2;
    h2.on_read = tr::graph::thunk(next_read);
    h2.on_children = tr::graph::thunk(next_children);
    check(g.try_register_vertex(at, role_t::HANDLER, std::move(h2)).has_value(),
          "registered /dev/s again with seams of its own");
    {
        const std::lock_guard lk(park.m);
        park.released = true;
    }
    park.cv.notify_all();
    t.join();
    check(!r.has_value(), "the read is refused");
    check(next == 0, "the next registration's seam never ran for it");
}

void test_read_across_retire() {
    read_across_retire("a handler read",
                       [](graph_t& g, vertex_handle_t s) { return g.read(s, "p0"); });
    read_across_retire("a :children read", [](graph_t& g, vertex_handle_t s) {
        const path_t children("/dev/s:children");
        return g.read(s, children.field(), "p0");
    });
}

// ---------------------------------------------------------------------------
// §B.6.2 — an await is answered against the registration it was armed under.

/** @brief A one-shot waiter (ADR-0084) that counts its fires; it fires on the writer's thread. */
struct counted_waiter_t {
    int fired = 0; /**< @brief Times the waiter fired. */
    /** @brief The waiter: its ctx is @ref fired. */
    tr::graph::await_waiter_t w{
        .fire = [](void* ctx, tr::graph::await_waiter_t&) noexcept { ++*static_cast<int*>(ctx); },
        .ctx = &fired};
};

/** @brief Does @p r hold the one byte @p b? */
bool holds_u8(const tr::graph::result_t<tr::graph::value_ref_t>& r, std::uint8_t b) {
    if (!r.has_value()) return false;
    const tr::view::view_t f = (*r)->flatten();
    return f.bytes().size() == 1 && f.bytes()[0] == std::byte{b};
}

void test_armed_await_across_retire() {
    std::printf("§B.6.2: an armed await is answered against its registration:\n");
    graph_t g;
    const path_t at("/dev/a");
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    const vertex_handle_t a = g.register_vertex(at, role_t::STORED_VALUE);

    counted_waiter_t same;
    check(g.arm_await(a, same.w).has_value(), "armed on /dev/a");
    check(g.write(a, val_u8(0x11)).has_value(), "a write lands");
    check(same.fired == 1, "it wakes the waiter");
    check(holds_u8(g.await_value(a, same.w), 0x11),
          "the registration holds: the await answers the written value");

    counted_waiter_t across;
    check(g.arm_await(a, across.w).has_value(), "armed on /dev/a again");
    check(g.retire(a).has_value(), "retire(/dev/a)");
    check(across.fired == 0, "the retire wakes nothing (§B.5)");
    const auto next = g.try_register_vertex(at, role_t::STORED_VALUE);
    check(next.has_value(), "/dev/a is registered again");
    if (!next.has_value()) {
        (void)graph_t::disarm_await(across.w);
        return;
    }
    check(across.fired == 0, "the registration wakes nothing either");
    check(g.write(*next, val_u8(0x22)).has_value(), "the first write after it lands");
    check(across.fired == 1, "and wakes the waiter, still armed on the address");
    const auto answer = g.await_value(a, across.w);
    check(!answer.has_value() && answer.error() == status_t::NOT_FOUND,
          "the await answers NOT_FOUND: its registration was retired (§C.2)");
    check(holds_u8(g.read(*next), 0x22), "a read of the new registration sees the value");

    counted_waiter_t again;
    check(g.arm_await(*next, again.w).has_value(), "the caller awaits again");
    check(g.write(*next, val_u8(0x33)).has_value(), "the next write lands");
    check(again.fired == 1 && holds_u8(g.await_value(*next, again.w), 0x33),
          "that await answers the value");
}

void test_await_on_retired_handle() {
    std::printf("§C.2: an await begun through a handle kept across a retire:\n");
    graph_t g;
    const path_t at("/dev/a");
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    const vertex_handle_t a = g.register_vertex(at, role_t::STORED_VALUE);
    (void)g.write(a, val_u8(0x11));
    check(g.retire(a).has_value(), "retire(/dev/a)");

    counted_waiter_t stale;
    const auto armed = g.arm_await(a, stale.w);
    check(!armed.has_value() && armed.error() == status_t::NOT_FOUND,
          "arm_await by the kept handle answers NOT_FOUND");
    check(!graph_t::disarm_await(stale.w), "and armed nothing");
    // A deadline of the suite's own, so a wait that did begin ends as TIMEOUT.
    const auto blocking = tr::testing::await_within(g, a, std::chrono::seconds(2));
    check(!blocking.has_value() && blocking.error() == status_t::NOT_FOUND,
          "a blocking await by it answers NOT_FOUND at once");

    const auto next = g.try_register_vertex(at, role_t::STORED_VALUE);
    check(next.has_value(), "/dev/a is registered again");
    if (!next.has_value()) return;
    counted_waiter_t fresh;
    check(g.arm_await(*next, fresh.w).has_value(), "an await on the new registration arms");
    check(g.write(*next, val_u8(0x22)).has_value(), "a write lands");
    check(fresh.fired == 1 && holds_u8(g.await_value(*next, fresh.w), 0x22),
          "and that await answers the value");
}

void test_armed_handler_await_across_retire() {
    std::printf("§B.6.2: an armed await on a handler vertex, across a retire:\n");
    graph_t g;
    const path_t at("/dev/h");
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    auto accept = [](const tr::graph::value_t&,
                     const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> { return {}; };
    auto first_read = [] { return tr::graph::value_ref_t::composed(val_u8(0x0A)); };
    std::size_t next = 0;
    auto next_read = [&next] {
        ++next;
        return tr::graph::value_ref_t::composed(val_u8(0x0B));
    };
    tr::graph::handlers_t h1;
    h1.on_read = tr::graph::thunk(first_read);
    h1.on_write = tr::graph::thunk(accept);
    const vertex_handle_t h = g.register_vertex(at, role_t::HANDLER, std::move(h1));

    counted_waiter_t across;
    check(g.arm_await(h, across.w).has_value(), "armed on /dev/h");
    check(g.retire(h).has_value(), "retire(/dev/h)");
    tr::graph::handlers_t h2;
    h2.on_read = tr::graph::thunk(next_read);
    h2.on_write = tr::graph::thunk(accept);
    const auto revived = g.try_register_vertex(at, role_t::HANDLER, std::move(h2));
    check(revived.has_value(), "/dev/h is registered again with seams of its own");
    if (!revived.has_value()) {
        (void)graph_t::disarm_await(across.w);
        return;
    }
    check(g.write(*revived, val_u8(0x01)).has_value(), "a write to it lands");
    check(across.fired == 1, "and wakes the waiter");
    const auto answer = g.await_value(h, across.w);
    check(!answer.has_value() && answer.error() == status_t::NOT_FOUND,
          "the await answers NOT_FOUND");
    check(next == 0, "the new registration's on_read never ran for it");
    check(holds_u8(g.read(*revived), 0x0B) && next == 1, "a read of the new registration runs it");
}

void test_blocking_await_across_retire() {
    std::printf("§B.6.2: a blocking await, across a retire:\n");
    graph_t g;
    const path_t at("/dev/b");
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    const vertex_handle_t b = g.register_vertex(at, role_t::STORED_VALUE);
    (void)g.write(b, val_u8(0x11));

    // The await arms before anything else it does, and every write after the arm ends it, so
    // "armed" is all this needs to see: the stripe's waiter count.
    const std::atomic<int>& waiters =
        tr::graph::vertex_stripe_of(std::bit_cast<std::array<const tr::graph::vertex_t*, 2>>(b)[0])
            .waiters;
    const int before = waiters.load();
    tr::graph::result_t<tr::graph::value_ref_t> r{};
    std::thread t([&] { r = g.await(b, 0, tr::graph::kNoDeadline); });
    while (waiters.load() == before) std::this_thread::yield();

    check(g.retire(b).has_value(), "retired /dev/b while the await was armed");
    const auto next = g.try_register_vertex(at, role_t::STORED_VALUE);
    check(next.has_value(), "/dev/b is registered again");
    // Ends the wait whether or not the registration succeeded: a write, else the teardown expiry.
    if (next.has_value()) {
        check(g.write(*next, val_u8(0x22)).has_value(), "the first write after it lands");
    } else {
        (void)g.expire_awaits(tr::graph::kNoDeadline);
    }
    t.join();
    check(!r.has_value() && r.error() == status_t::NOT_FOUND,
          "the await wakes and answers NOT_FOUND");
    if (next.has_value())
        check(holds_u8(g.read(*next), 0x22), "a read of the new registration sees the value");
}
}  // namespace

// ---------------------------------------------------------------------------
// #3428 — a handle kept across a retire and a new registration at the same path names the old
// registration: every door answers it NOT_FOUND and none touches the new tenant.
void test_stale_handle_never_reaches_the_next_tenant() {
    std::printf("#3428: a handle kept across retire and re-register acts on nothing:\n");
    graph_t g;
    const path_t at("/dev/a");
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    const vertex_handle_t old = g.register_vertex(at, role_t::STORED_VALUE);
    check(g.write(old, val_u8(0x11)).has_value(), "the first owner writes /dev/a");
    check(g.retire(old).has_value(), "retire(/dev/a)");
    const auto next = g.try_register_vertex(at, role_t::STORED_VALUE);
    check(next.has_value(), "/dev/a is registered again, reusing the vertex");
    if (!next.has_value()) return;
    check(g.write(*next, val_u8(0x22)).has_value(), "the new owner writes /dev/a");
    check(!(old == *next), "the two handles name different registrations");

    const auto read = g.read(old);
    check(!read.has_value() && read.error() == status_t::NOT_FOUND,
          "read through the old handle answers NOT_FOUND");
    const auto write = g.write(old, val_u8(0x33));
    check(!write.has_value() && write.error() == status_t::NOT_FOUND,
          "write through it answers NOT_FOUND");
    const auto assign = g.assign(old, tr::view::rope_t{val_u8(0x44)});
    check(!assign.has_value() && assign.error() == status_t::NOT_FOUND,
          "assign through it answers NOT_FOUND");
    const auto prop = g.propagate(old);
    check(!prop.has_value() && prop.error() == status_t::NOT_FOUND,
          "propagate through it answers NOT_FOUND");
    counted_waiter_t armed;
    const auto arm = g.arm_await(old, armed.w);
    check(!arm.has_value() && arm.error() == status_t::NOT_FOUND && !graph_t::disarm_await(armed.w),
          "arm_await through it answers NOT_FOUND and arms nothing");
    const auto blocking = tr::testing::await_within(g, old, std::chrono::seconds(2));
    check(!blocking.has_value() && blocking.error() == status_t::NOT_FOUND,
          "a blocking await through it answers NOT_FOUND at once");
    const auto sub = g.write(old, path_t("/dev/a:subscribers[]").field(), val_u8(0x55));
    check(!sub.has_value() && sub.error() == status_t::NOT_FOUND,
          "a subscribe through it (a :subscribers[] append) answers NOT_FOUND");
    const auto wire = g.subscribe_wire(old, tr::view::view_t{}, tr::view::view_t{}, "peer");
    check(!wire.has_value() && wire.error() == status_t::NOT_FOUND,
          "the wire subscribe door answers NOT_FOUND, ahead of its own address checks");
    const auto subtree = g.read_subtree_folded(old);
    check(!subtree.has_value() && subtree.error() == status_t::NOT_FOUND,
          "the subtree read answers NOT_FOUND");
    check(g.own_subs(old) == 0 && !g.has_subscribers(old) && !g.vertex_slot(old).has_value(),
          "the old handle counts no subscriber and mints no slot");
    check(g.retire(old).has_value() && g.find(at.key()).has_value(),
          "retire through it is the idempotent no-op: the new registration stays");

    check(g.own_subs(*next) == 0, "the new owner's vertex gained no subscriber");
    check(holds_u8(g.read(*next), 0x22),
          "and still holds its own value: nothing through the old handle reached it");
    check(g.vertex_slot(*next).has_value(), "the new handle mints a slot");

    // With a resolver installed the gate would judge the new tenant and deny an unknown caller:
    // the subtree read refuses the old handle before it reaches the gate, so it answers
    // NOT_FOUND and not PERMISSION_DENIED.
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const auto gated = g.read_subtree_folded(old, "mallory");
    check(!gated.has_value() && gated.error() == status_t::NOT_FOUND,
          "the subtree read answers NOT_FOUND before any gate judges the new tenant");
}

int main() {
    test_retire_hides_vertex();
    test_revive_is_fresh();
    test_confused_deputy();
    test_no_stale_handler();
    test_subtree();
    test_idempotent_and_silent();
    test_retire_generation();
    test_store_overtaken_by_retire();
    test_branch_site_store_overtaken_by_retire();
    test_handler_write_across_retire();
    test_relay_write_across_retire();
    test_read_across_retire();
    test_armed_await_across_retire();
    test_await_on_retired_handle();
    test_stale_handle_never_reaches_the_next_tenant();
    test_armed_handler_await_across_retire();
    test_blocking_await_across_retire();
    test_concurrent_read_vs_retire();

    return tr::testing::summary("retire");
}
