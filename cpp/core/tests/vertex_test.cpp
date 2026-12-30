/**
 * @file
 * @brief vertex_t verb-interface unit tests — a BARE vertex, no graph_t (the point of the verb
 *        seam: the vertex's storage/readiness/edge/ACL state is testable in isolation).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Covers: the #867 / #1300 visibility guard (the map-lock mutators AND the storage funnel are
 * graph_t's, enforced by `static_assert` because no runtime test can observe access control),
 * the wake_waiters/read_stored readiness verbs, wait_for_change wake/timeout, snapshot_edges
 * under a concurrent add_edge storm (inline→heap crossover included), clear_edge, the edge slot
 * table, and set_acl/with_acl/with_aces.
 *
 * NOT here since #1300: the LKV publish, the STREAM ring keep-last trim, the RFC-0008 §E drain
 * cursor and the transient-local latch all need a stored value, and `vertex_t::store()` is
 * `graph_t`'s alone now. They live in `graph_test.cpp` — `test_assign_lkv_and_seq_bump`,
 * `test_stream`, `test_stream_drain_cursor`, `test_admission_door_uniformity` — driven through
 * `vertex_handle_t`, plus `qos_policy_test.cpp` §5.1/§5.2 for the per-subscriber latch ablation.
 */

#include "libtracer/core/vertex.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/core/view.hpp"
#include "test_await.hpp"
#include "test_support.hpp"

namespace {

using namespace std::chrono_literals;
using tr::graph::ace_t;
using tr::graph::delivery_policy_t;
using tr::graph::edge_latch_t;
using tr::graph::edge_snapshot_t;
using tr::graph::edge_view_t;
using tr::graph::role_t;
using tr::graph::subscriber_t;
using tr::graph::vertex_t;
using tr::view::rope_t;

using tr::graph::handlers_t;
using tr::testing::check;

// -- #867 ruling 2 (+ #1300): the graph-owned mutators, and the COMPILER enforces it ------
//
// Access checking happens during substitution, so an inaccessible member makes a
// requires-expression FALSE rather than ill-formed: these assertions observe the visibility
// itself, which no runtime test can. Reverting the `private:` hunk in `vertex.hpp` re-satisfies
// every concept below and turns this TU into four compile errors — that ablation IS the
// evidence, since a green suite says nothing about an encapsulation the compiler owns.

/** @brief True iff a caller outside `graph_t` can stamp a registration's identity onto a vertex. */
template <typename V>
concept fills_identity = requires(V& v) { v.fill(role_t::STORED_VALUE, handlers_t{}); };

/** @brief True iff a caller outside `graph_t` can flip a vertex back to a placeholder. */
template <typename V>
concept unregisters = requires(V& v) { v.mark_unregistered(); };

/** @brief True iff a caller outside `graph_t` can splice a node into the Composite child list. */
template <typename V>
concept adopts_child = requires(V& v, std::unique_ptr<V> c) { v.add_child(std::move(c)); };

/** @brief True iff a caller outside `graph_t` can publish a value into a vertex's LKV. */
template <typename V>
concept publishes_value = requires(V& v) { v.store(rope_t{}); };

static_assert(!fills_identity<vertex_t>,
              "#867: fill() is unique-map-lock state — only graph_t may stamp an identity");
static_assert(!unregisters<vertex_t>,
              "#867: mark_unregistered() is unique-map-lock state — only graph_t may retire");
static_assert(!adopts_child<vertex_t>,
              "#867: add_child() mutates the Composite tree — only graph_t may splice it");
static_assert(!publishes_value<vertex_t>,
              "#1300: store() is graph_t's storage funnel — only graph_t may publish an LKV");

/** @brief What deliberately STAYS public on a bare vertex: the read + verb surface the
 *         readiness/edge/ACL tests below drive with no graph_t in sight. */
static_assert(requires(vertex_t& v) {
    v.role();
    v.registered();
    v.has_registered_child();
    v.child_by_record(std::span<const std::byte>{});
});

/** @brief A single-link rope over a fresh owned heap segment holding one byte `b`. */
rope_t make_value(std::uint8_t b) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(1);
    seg->bytes[0] = std::byte{b};
    return rope_t{tr::view::view_t::over(std::move(seg))};
}

/** @brief Name bytes that outlive every vertex built here: a vertex references its name and
 *         copies nothing (#2672), so a temporary would dangle. One byte, @p b itself. */
std::span<const std::byte> key_of(std::uint8_t b) {
    static std::byte names[256];
    names[b] = std::byte{b};
    return {&names[b], 1};
}

/**
 * @brief The readiness verb on a BARE vertex: @ref wake_waiters publishes nothing.
 *
 * `store()` is `graph_t`'s alone since #1300, so what remains testable here is the readiness
 * half. The LKV facts this suite used to assert on `store()` are restated through the handle
 * in `graph_test.cpp::test_assign_lkv_and_seq_bump`.
 */
void test_wake_and_empty_lkv() {
    std::printf("wake_waiters / read_stored — a wake publishes nothing:\n");
    vertex_t v{role_t::STORED_VALUE, key_of({0x01}), {}};
    check(v.read_stored() == nullptr, "a never-assigned vertex holds no LKV");
    v.wake_waiters();
    v.wake_waiters();
    check(v.read_stored() == nullptr, "a waiterless wake publishes nothing");
}

void test_await_wake_and_timeout() {
    std::printf("wait_for_change — wake on a write, timeout when idle:\n");
    vertex_t v{role_t::STORED_VALUE, key_of({0x03}), {}};
    tr::graph::graph_t g;  // owns the waits' deadlines; its expire_awaits ends them
    check(!tr::testing::wait_for_change_within(g, v, 20ms), "no writer => timeout (returns false)");

    // EDGE-triggered: the wait sees a write ordered after its arm, so the waker re-wakes until
    // the waiter is out (#1418), with a backstop past the 2 s deadline.
    std::atomic<bool> woke{false};
    std::atomic<bool> done{false};
    std::thread waiter([&] {
        if (tr::testing::wait_for_change_within(g, v, 2s)) woke.store(true);
        done.store(true, std::memory_order_release);
    });
    const auto backstop = std::chrono::steady_clock::now() + 30s;
    while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < backstop) {
        v.wake_waiters();
        std::this_thread::sleep_for(2ms);
    }
    waiter.join();
    check(woke.load(), "a write's wake ends a blocked waiter (returns true)");
}

/**
 * @brief The edge slot table on a bare vertex: add / snapshot / clear, and the one latch fact a
 *        vertex with NO last-known-value can still state.
 *
 * The LATCHED half of RFC-0022 §3.A — a `durability_request` subscriber replayed with the
 * producer's current value, and the ablation next to it — needs an LKV, and since #1300 only
 * `graph_t` can publish one. It is asserted at graph level instead: `graph_test.cpp` §admission
 * door (callback door latches, default subscription does not, a durability_request on the SAME
 * vertex does) and `qos_policy_test.cpp` §5.1/§5.2 (the per-subscriber ablation, both edges
 * still live afterwards).
 */
void test_edges_snapshot_clear_latch() {
    std::printf("edges — add/snapshot/clear + the no-LKV latch floor:\n");
    // RFC-0022 §3.A: the latch predicate is the SUBSCRIBER's request, not a vertex flag.
    vertex_t v{role_t::STORED_VALUE, key_of({0x04}), {}};

    int hits = 0;
    // subscriber_t is move-only (#380 §3 cold-half unique_ptr): mint a fresh edge per add.
    const auto mk_edge = [&hits](std::uint16_t policy_bits = 0) {
        subscriber_t s;
        s.callback = [](void* ctx, const tr::graph::value_t&) { ++*static_cast<int*>(ctx); };
        s.callback_ctx = &hits;
        s.policy.bits = policy_bits;
        return s;
    };
    edge_latch_t latch;
    check(v.add_edge(mk_edge(delivery_policy_t::kDurabilityRequest), &latch) == 0,
          "the first edge lands in slot 0");
    check(latch.value == nullptr, "no LKV yet => no latch");

    edge_latch_t latch2;
    check(v.add_edge(mk_edge(delivery_policy_t::kDurabilityRequest), &latch2) == 1,
          "the second edge lands in slot 1");
    edge_latch_t latch3;
    check(v.add_edge(mk_edge(), &latch3) == 2, "the third edge lands in slot 2");

    edge_snapshot_t buf;
    tr::mem::block_array_t<edge_view_t> heap(tr::mem::heap_source());
    vertex_t::snapshot_drops_t drops;
    check(v.snapshot_edges(buf, heap, drops) == 3 && heap.empty(),
          "3 active edges snapshot into the inline buffer (no heap)");
    check(!drops.any(), "an unpressured snapshot sheds nothing (#896)");
    // The dispatch view stands on its own: the value handed to a snapshotted edge is the
    // caller's, never something the vertex had to be holding.
    const tr::graph::value_storage_t<1> dispatched{make_value(0x11)};
    buf[0].callback(buf[0].callback_ctx, dispatched.get());
    check(hits == 1, "a snapshotted edge dispatches through its {fn, ctx} pair");

    check(v.clear_edge(0, 0), "clearing an active slot reports true");
    check(!v.clear_edge(0, 0), "re-clearing the same slot reports false");
    check(!v.clear_edge(99, 0), "clearing an out-of-range slot reports false");
    check(v.snapshot_edges(buf, heap, drops) == 2, "a cleared edge vanishes from the snapshot");
    check(!drops.any(), "a cleared edge is not a DROPPED delivery — nothing shed");

    for (int i = 0; i < 11; ++i) (void)v.add_edge(mk_edge());
    const std::size_t n = v.snapshot_edges(buf, heap, drops);
    check(n == 13 && heap.size() == 13, "a >kInlineFanout subscriber list overflows to the heap");
    check(!drops.any(), "a heap-backed wide snapshot sheds nothing either");
}

/**
 * @brief A slot write is checked against the edge it lands on (RFC-0036 §3.4): the generation
 *        @ref vertex_t::edge_at hands back is what `replace_edge` and `clear_edge` compare
 *        under their own lock (#3429), so a slot cleared and reused between the check and the
 *        write refuses the write and keeps the edge that now occupies it, whatever kind of edge
 *        reused it.
 */
void test_slot_write_checked_against_its_edge() {
    std::printf("a slot write is checked against the edge it lands on:\n");
    vertex_t v{role_t::STORED_VALUE, key_of({0x05}), {}};
    using tr::graph::edge_view_t;
    std::uint32_t next = 1;  // the admission's mint, which this vertex-level test stands in for
    const auto mk_edge = [&next](std::string_view caller) {
        subscriber_t s;
        (void)s.make_remote(tr::mem::heap_source(), caller);
        s.generation = next++;
        return s;
    };
    check(v.add_edge(mk_edge("a")) == 0, "a's edge lands in slot 0");
    std::uint32_t seen = 0;
    check(v.edge_at(0, seen).remote->caller() == "a" && seen == 1, "the check sees a's edge");
    check(v.clear_edge(0, seen), "a clears its own slot");
    check(v.add_edge(mk_edge("b")) == 0, "b's append reuses the cleared slot 0");

    check(v.replace_edge(0, mk_edge("a"), seen) == vertex_t::edge_replace_t::EDGE_CHANGED,
          "a replace checked against a's edge does not land on b's");
    check(!v.clear_edge(0, seen), "…and neither does a clear");
    std::uint32_t now = 0;
    check(v.edge_at(0, now).remote->caller() == "b" && now != seen, "b's edge still holds slot 0");

    check(v.replace_edge(0, mk_edge("b"), now) == vertex_t::edge_replace_t::REPLACED_ACTIVE,
          "a replace checked against the edge it lands on proceeds");
    std::uint32_t after = 0;
    (void)v.edge_at(0, after);
    check(v.clear_edge(0, after), "…and so does a clear");
    std::uint32_t empty = 1;
    check(v.edge_at(0, empty).empty() && empty == 0, "a cleared slot has no edge, generation 0");
    check(v.edge_at(9, empty).empty() && empty == 0, "nor does a slot past the end");

    // The generation is the whole identity: an edge with no cold half (an in-process callback,
    // a local target the owner made) reusing the slot is not the edge seen, and neither is a
    // slot the check saw cleared.
    subscriber_t cb;
    cb.callback = [](void*, const tr::graph::value_t&) {};
    cb.generation = next++;
    check(v.add_edge(std::move(cb)) == 0, "an in-process callback reuses slot 0");
    check(v.replace_edge(0, mk_edge("c"), 0) == vertex_t::edge_replace_t::EDGE_CHANGED,
          "a replace checked against a cleared slot does not land on the callback");
    check(!v.clear_edge(0, seen), "a clear checked against a remote edge does not land on it");
    std::uint32_t cb_seen = 0;
    check(v.edge_at(0, cb_seen).callback != nullptr, "the callback still holds slot 0");
    check(v.clear_edge(0, cb_seen), "the callback, seen, clears");
    subscriber_t local;
    local.target_key = tr::graph::try_make_target_key(tr::mem::heap_source(), key_of({0x07}));
    local.generation = next++;
    check(v.add_edge(std::move(local)) == 0, "a local-target edge reuses slot 0");
    check(!v.clear_edge(0, cb_seen),
          "a clear checked against the callback does not land on the local edge");
    std::uint32_t local_seen = 0;
    (void)v.edge_at(0, local_seen);
    check(v.clear_edge(0, local_seen), "the local edge, seen, clears");
    check(v.replace_edge(0, mk_edge("d"), 0) == vertex_t::edge_replace_t::FILLED_EMPTY,
          "a replace checked against a slot still cleared fills it");
}

void test_snapshot_under_concurrent_add() {
    std::printf("snapshot_edges under a concurrent add_edge storm:\n");
    vertex_t v{role_t::STORED_VALUE, key_of({0x05}), {}};
    std::atomic<int> dummy{0};
    const auto mk_proto = [&dummy] {
        subscriber_t s;
        s.callback = [](void* ctx, const tr::graph::value_t&) {
            static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
        };
        s.callback_ctx = &dummy;
        return s;
    };

    constexpr int kThreads = 4;
    constexpr int kPerThread = 64;
    std::atomic<bool> go{false};
    std::vector<std::thread> adders;
    adders.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        adders.emplace_back([&] {
            while (!go.load(std::memory_order_acquire)) {
            }
            for (int i = 0; i < kPerThread; ++i) (void)v.add_edge(mk_proto());
        });
    }
    bool monotonic = true;
    std::size_t last = 0;
    go.store(true, std::memory_order_release);
    edge_snapshot_t buf;
    tr::mem::block_array_t<edge_view_t> heap(tr::mem::heap_source());
    vertex_t::snapshot_drops_t drops;
    for (int i = 0; i < 2000; ++i) {
        const std::size_t n = v.snapshot_edges(buf, heap, drops);
        if (n < last) monotonic = false;
        last = n;
    }
    for (std::thread& t : adders) t.join();
    check(monotonic, "concurrent snapshots see a monotonically growing active-edge count");
    check(v.snapshot_edges(buf, heap, drops) == kThreads * kPerThread,
          "every concurrently added edge is snapshotted after the storm");
}

/** @brief The presence bit @ref vertex_t::with_acl reports, lifted out of the callback. */
bool acl_present(vertex_t& v) {
    return v.with_acl([](bool present, std::span<const ace_t>) { return present; });
}

/** @brief How many ACEs @ref vertex_t::with_acl reports (0 for an absent ACL too). */
std::size_t acl_ace_count(vertex_t& v) {
    return v.with_acl([](bool, std::span<const ace_t> aces) { return aces.size(); });
}

void test_acl_verbs() {
    std::printf("ACL verbs — set_acl / with_acl / with_aces:\n");
    vertex_t v{role_t::STORED_VALUE, key_of({0x06}), {}};
    check(!acl_present(v), "no :acl set => with_acl reports absent");
    check(v.with_aces([](std::span<const ace_t> aces) { return aces.empty(); }),
          "no :acl set => empty ACE list");

    ace_t ace;
    ace.access_mask = 0x3;
    check(v.set_acl(std::span<const ace_t>(&ace, 1), tr::mem::table_source()),
          "the ACE list fits the table source");
    check(acl_present(v) && acl_ace_count(v) == 1,
          "with_acl serves the presence bit and the stored ACE list together");
    check(v.with_aces([](std::span<const ace_t> aces) {
        return aces.size() == 1 && aces[0].access_mask == 0x3;
    }),
          "with_aces evaluates over the parsed ACE list under the lock");

    // #907: an empty store replaces the list, but the ACL stays PRESENT — the empty
    // container is a written policy that grants nothing, not the absence of one.
    check(v.set_acl({}, tr::mem::table_source()), "an empty store fits too");
    check(acl_ace_count(v) == 0, "storing replaces — an empty store clears the ACE list");
    check(acl_present(v), "an empty store leaves the :acl PRESENT (an ACL granting nothing)");
}

void test_bookkeeping_counters() {
    std::printf("RFC-0005 listener bookkeeping counters:\n");
    vertex_t v{role_t::STORED_VALUE, key_of({0x07}), {}};
    check(v.own_subs() == 0 && v.listeners_above() == 0, "counters start at zero");
    check(!v.has_edges() && v.own_subs_ordered() == 0, "no edge block, so the gate reads zero");
    check(v.reserve_edges(tr::mem::table_source()), "the count's edge block is reserved");
    check(v.own_subs_ordered() == 0, "a reserved block alone still reads zero");
    v.bump_own_subs(+1);
    v.bump_own_subs(+1);
    v.bump_own_subs(-1);
    check(v.own_subs() == 1, "own_subs tracks bump deltas");
    v.init_listeners_above(3);
    v.bump_listeners_above(-1);
    check(v.listeners_above() == 2, "listeners_above seeds then tracks deltas");
}

/** @brief A source that counts what it serves and takes back. */
struct tally_source_t final : tr::mem::block_source_t {
    tally_source_t() noexcept : block_source_t("tally") {}
    std::atomic<int> live{0};  /**< @brief Blocks out now. */
    std::atomic<int> drawn{0}; /**< @brief Blocks ever served. */
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        ++live;
        ++drawn;
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        --live;
        tr::mem::heap_source().release(p, bytes, align);
    }
};

/** @brief #2675: the edge block and the extension block share one pointer. Whichever is drawn
 *         first, both are found, neither is drawn twice, and both go back to the first's source. */
void test_cold_blocks_in_either_order() {
    std::printf("the two cold blocks behind one pointer:\n");
    for (const bool ext_first : {true, false}) {
        tally_source_t first;
        tally_source_t second;
        {
            vertex_t v{role_t::STORED_VALUE, key_of({0x08}), {}};
            const auto draw = [&v](bool ext, tr::mem::block_source_t& src) {
                return ext ? v.set_share_hint(tr::graph::share_hint_t::COPY, src)
                           : v.reserve_edges(src);
            };
            check(!v.has_edges() && !v.has_extension_block(), "a plain leaf has neither block");
            check(draw(ext_first, first), "the first block is drawn");
            check(v.has_extension_block() == ext_first && v.has_edges() == !ext_first,
                  "the first block is not mistaken for the other kind");
            check(draw(!ext_first, second), "the second block is drawn");
            check(v.has_extension_block() && v.has_edges(), "both blocks are found");
            v.bump_own_subs(+1);
            check(draw(true, second) && draw(false, second), "a second request finds the block");
            check(v.own_subs() == 1 && v.own_subs_ordered() == 1 &&
                      v.share_hint() == tr::graph::share_hint_t::COPY,
                  "each block keeps its own state");
            check(first.drawn == 2 && second.drawn == 0, "both came from the first one's source");
        }
        check(first.live == 0, "the vertex gives both blocks back");
    }
}

/** @brief #2675: a first subscribe racing a first declaration publishes both blocks. */
void test_cold_blocks_race() {
    std::printf("two first draws race for one pointer:\n");
    tally_source_t src;
    int lost = 0;
    for (int round = 0; round < 400; ++round) {
        vertex_t v{role_t::STORED_VALUE, key_of({0x09}), {}};
        std::atomic<int> ready{0};
        const auto start = [&ready] {
            ++ready;
            while (ready.load() < 3) std::this_thread::yield();
        };
        std::thread edges([&] {
            start();
            if (v.reserve_edges(src)) v.bump_own_subs(+1);
        });
        std::thread ext([&] {
            start();
            (void)v.set_share_hint(tr::graph::share_hint_t::COPY, src);
        });
        start();
        // A lock-free reader beside both: whatever it finds is whole.
        for (int i = 0; i < 16; ++i) {
            lost += v.own_subs_ordered() > 1;
            (void)v.share_hint();
        }
        edges.join();
        ext.join();
        lost += v.own_subs() != 1 || v.share_hint() != tr::graph::share_hint_t::COPY;
    }
    check(lost == 0, "neither block is lost to the other's publish");
    check(src.live == 0, "a candidate that lost its publish was given back");
}

}  // namespace

int main() {
    test_wake_and_empty_lkv();
    test_await_wake_and_timeout();
    test_edges_snapshot_clear_latch();
    test_slot_write_checked_against_its_edge();
    test_snapshot_under_concurrent_add();
    test_acl_verbs();
    test_bookkeeping_counters();
    test_cold_blocks_in_either_order();
    test_cold_blocks_race();
    return tr::testing::summary("vertex");
}
