/**
 * @file
 * @brief The per-delivery arm set, on every target: what ONE delivery costs, in counter units
 *        (CPU cycles on the ESP32-C6 at 160 MHz), and where they go: ACL check, platform-heap
 *        allocation, refcount and ring (#3185, #3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The per-write counterpart of `cpp/bench/bench_publish_leg.cpp`, over the same graph set-up
 * (delivery_scene.hpp), timed on the shim's counter (target.hpp). It measures and changes nothing:
 * the figures it prints are the profile that decides which part of the per-delivery path is worth
 * working on.
 *
 * @section db_arms The arms
 *
 * Every arm times ONE verb on `/bench/publish`, a 64 B VALUE, and nothing else; building the
 * value happens before the timed span. A fresh `graph_t` per arm per pass (see below).
 *
 *   - `assign-0` — `graph_t::assign`, no subscriber: the state transition alone.
 *   - `write-0` — `graph_t::write`, no subscriber: the state transition plus asking for edges.
 *   - `direct-call-1` — no graph: the handler `write-cb-1` delivers to, called directly (not
 *     inlined) with a value built once before the timed spans. The floor a delivery to one
 *     in-process handler cannot go below (#3556).
 *   - `fnptr-call-1` — the same handler called through a function pointer the compiler cannot
 *     see through: the floor for a callback table (#3556).
 *   - `write-cb-1` — a write delivered to one in-process callback edge.
 *   - `write-tgt-1` — a write delivered to one LOCAL TARGET VERTEX
 * (`graph_t::dispatch_edge_target`), a STORED_VALUE, with ACL enforcement off.
 *   - `write-tgt-acl` — the same edge with enforcement on: the subject lookup is installed and
 *     the edge's caller holds one inherited ALLOW ACE on the parent, so every delivery runs the
 *     whole judge.
 *   - `write-tgt-stream` — the same edge into a STREAM target (keep-last ring, depth 1), so the
 *     delivery also admits a ring entry and sheds the one it replaces.
 *   - `fan-cb-4`, `fan-cb-16` — the write fanned out to 4 and 16 callback edges.
 *   - `chain-4` — one write relayed through a chain of four edges: `/bench/publish` to
 *     `/bench/c1` to ... `/bench/c4`, each edge a callback that re-emits the value it was handed
 *     (`value_t::rope()`, no copy) to the next vertex, as a controller re-emits on its own
 *     execution (a delivery terminates at its target, ADR-0051). The whole chain runs inside
 *     the one timed write. It ships the design budget of one 125 µs pass of an 8 kHz loop on
 *     `max, all rounds`, as a cycle budget the run computes from the CPU clock: 125 x MHz
 *     cycles, `budget-20000cyc` at 160 MHz (sampler.hpp).
 *   - `fan-tgt-4`, `fan-tgt-16` — the write fanned out to 4 and 16 target vertices.
 *
 * Fan-out to 1 is `write-cb-1` and `write-tgt-1`; the two call arms sit beside them in the
 * table, so a reader prices the graph's delivery against a bare call on the same image. Every
 * target edge is made by a `:subscribers[]` write under the caller `peer`, so it stores a
 * non-empty caller: an owner's edge carries the empty context, which the gate admits before the
 * lookup, and the ACL-on arm would then time no judge at all.
 *
 * @section db_clock The clock
 *
 * The shim's counter (target.hpp): the core's cycle counter on the ESP32-C6 (ns = cycles x 1000
 * / MHz, at the MHz the ROM reports for this boot), PMU `cycles:u` or TSC ticks on the host. The
 * library reads no clock (CLAUDE.md), and the arms add none to it. The cost of the bracket
 * itself (two back-to-back reads) is measured at start and subtracted from every sample.
 *
 * Each row prints p50, p99 and mean as the best of the rounds, and the slowest single timed
 * write twice: `max, best round` (the lowest of the rounds' maxima, the best-of-rounds rule,
 * since contamination is one-sided) and `max, all rounds` (the worst write of every round: the
 * tail a deadline has to hold). Only a design budget judges `max, all rounds` (`chain-4`).
 *
 * @section db_attr How the cycles are attributed
 *
 * The four spans sit inside the library, which takes no clock read, so each is attributed by
 * the equivalent that needs none. All are MEAN cycles per write, so they add up against the
 * arm's mean.
 *
 * Each arm runs twice per round, each time on a fresh graph. The TIMING pass opens no bracket
 * inside the library's calls, so p50, p99 and mean carry no instrument cost. The TALLY pass
 * then brackets the heap and the subject lookup and supplies only the attribution columns;
 * its whole-write times are discarded.
 *
 *   - **platform-heap allocation** — measured directly, in the tally pass. The graph is built
 *     over @ref timed_source_t, a `block_source_t` that forwards to `tr::mem::heap_source()`
 *     (`malloc` / `aligned_alloc` on this build, which ESP-IDF serves from `multi_heap`) and
 *     brackets each `try_alloc` and `release` with the cycle counter. The graph's values,
 *     tables and rings draw through it; the LKV hazard and retire nodes do not (they come from
 *     the process node slab pool), so their cost sits in "rest". `frees/write` exceeds
 *     `allocs/write` by design: it includes freeing the producer's segment, whose allocation
 *     happens before the timed span. Its own bracket cost is subtracted per call.
 *   - **ACL check** — the difference `write-tgt-acl` minus `write-tgt-1`: the same edge, the
 *     same write, with only the gate's lookup installed. The part spent inside the subject
 *     lookup (application code, so timed directly) is printed beside it.
 *   - **ring** — the difference `write-tgt-stream` minus `write-tgt-1`: the same edge into a
 *     STREAM target, which differs from the STORED_VALUE one by the ring admission.
 *   - **refcount, target adopt + drop only** — one retain plus one non-final release of a
 *     value block (`value_ref_t::share` then its destructor), calibrated on this chip, times
 *     the ONE pair the target leg takes: the target ADOPTS the published block (one retain)
 *     and drops the value it replaces (one release), RFC-0028 D2. It does NOT count the source
 *     LKV swap's release, any retain the dispatch scope takes, or the segment refcounts a
 *     value's destruction drops; those sit in "rest", so this row is a floor on refcount, not
 *     its total. An atomic increment is one instruction; bracketing each one inside the
 *     library would cost more than the operation, so a calibrated unit is the closer figure.
 *
 * @section db_proof Proof the hot path ran
 *
 * The ESP32-C6 image binds `kInstrumentCounters` (sdkconfig.defaults), so `graph_t` counts every
 * target delivery that fell back to the canonical `find_ptr` resolve (the `tick_resolve`
 * counter) and every ancestor walk. Each row prints both deltas over its timed spans. A
 * correct run reads 0 and 0 on every row: the bound leg ran and nothing re-resolved. Both are
 * the MAXIMUM over every round and both passes, as is `dropped`, so one bad round shows
 * whichever round's times are kept. Zero re-resolves only means something if deliveries
 * happened, so they are observed: callbacks count themselves, and after each timing pass
 * every target vertex is read once and must hold the very block the source published last; a
 * row whose sink is empty or stale is refused. `lookups/write` reads 1.00 on `write-tgt-acl`
 * and 0 elsewhere: the judge ran once per delivery.
 */

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "delivery_scene.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source_backend.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "sampler.hpp"
#include "table.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;
using bytes_t = tr::mem::bytes_t;

using tr::bench::delivery::kPayload;
/** @brief Timed writes per arm per round. */
constexpr std::size_t kIters = 2000;
/** @brief Untimed writes before the timed ones: allocator and branch history warm. */
constexpr std::size_t kWarm = 200;
/** @brief Rounds; each figure is the best of them (contamination is one-sided). */
constexpr int kRounds = 5;

/** @brief The shim's counter (target.hpp). */
[[gnu::always_inline]] inline std::uint32_t cycles() { return tr::bench::target::read(); }

/** @brief Cycles two back-to-back counter reads cost, subtracted from every bracket. */
std::uint32_t g_bracket = 0;

/**
 * @brief The platform heap with a cycle bracket around every call made while a span is open.
 *
 * Forwards to `tr::mem::heap_source()`: `malloc` / `aligned_alloc` on this build, which
 * ESP-IDF serves from `multi_heap`. Outside a tally pass it forwards and counts nothing.
 */
class timed_source_t final : public tr::mem::block_source_t {
   public:
    timed_source_t() noexcept : block_source_t("timed_heap") {}

    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (!open) return inner_.try_alloc(bytes, align);
        const std::uint32_t t0 = cycles();
        void* p = inner_.try_alloc(bytes, align);
        spent += cycles() - t0 - g_bracket;
        ++allocs;
        return p;
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        if (!open) return inner_.release(p, bytes, align);
        const std::uint32_t t0 = cycles();
        inner_.release(p, bytes, align);
        spent += cycles() - t0 - g_bracket;
        ++frees;
    }

    bool open = false;        /**< @brief A tally pass's write is running. */
    std::uint64_t spent = 0;  /**< @brief Cycles inside the heap while open. */
    std::uint32_t allocs = 0; /**< @brief `try_alloc` calls while open. */
    std::uint32_t frees = 0;  /**< @brief `release` calls while open. */

    /** @brief Zero the tallies. */
    void reset() noexcept { spent = 0, allocs = 0, frees = 0; }

   private:
    tr::mem::block_source_t& inner_ = tr::mem::heap_source();
};

timed_source_t g_heap;
/** @brief Segments for the values the example builds, drawn from the same timed heap. */
tr::mem::source_backend_t g_values{g_heap};

/** @brief Cycles spent inside the subject lookup, and how many lookups ran (one task). */
std::uint64_t g_lookup_cycles = 0;
std::uint32_t g_lookups = 0;

/**
 * @brief The subject lookup: the caller's own bytes are its token. It is app code, so a tally
 *        pass times it; a timing pass only counts it, which costs one add.
 */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller, bytes_t& out,
                                                       std::uint64_t&) {
    ++g_lookups;
    if (!g_heap.open) return tr::bench::session::caller_bytes(caller, out);
    const std::uint32_t t0 = cycles();
    auto r = tr::bench::session::caller_bytes(caller, out);
    g_lookup_cycles += cycles() - t0 - g_bracket;
    return r;
}

/** @brief A view owning a copy of @p b, drawn from the timed heap. */
tr::view::view_t own(std::span<const std::byte> b) {
    tr::view::segment_ptr_t seg = tr::view::segment_alloc(g_values, b.size());
    if (!seg) return {};
    std::memcpy(seg->bytes.data(), b.data(), b.size());
    return tr::view::view_t::over(std::move(seg));
}

/** @brief Which verb an arm times. */
enum class verb_t : std::uint8_t {
    ASSIGN,      /**< @brief `graph_t::assign`. */
    WRITE,       /**< @brief `graph_t::write`. */
    DIRECT_CALL, /**< @brief The callback handler, called directly; no graph verb. */
    FNPTR_CALL,  /**< @brief The callback handler, called through a function pointer. */
};

/** @brief One arm's shape. */
struct arm_t {
    const char* name;
    const char* what;
    verb_t verb;
    std::uint8_t callbacks; /**< @brief In-process callback edges. */
    std::uint8_t targets;   /**< @brief Local target-vertex edges. */
    bool acl;               /**< @brief Enforcement on (the subject lookup installed). */
    role_t target_role;
    std::uint8_t chain = 0;      /**< @brief Relay edges after the source; 0 for none. */
    std::uint32_t budget_us = 0; /**< @brief The design budget on `max, all rounds`, in µs of CPU
                                  *         clock; 0 for none. */
};

/** @brief The chain arm's design budget: one 125 µs pass of an 8 kHz control loop. */
constexpr std::uint32_t kChainBudgetUs = 125;

constexpr arm_t kArms[] = {
    {"assign-0", "assign, no subscriber", verb_t::ASSIGN, 0, 0, false, role_t::STORED_VALUE},
    {"write-0", "write, no subscriber", verb_t::WRITE, 0, 0, false, role_t::STORED_VALUE},
    {"direct-call-1", "the handler called directly, no graph", verb_t::DIRECT_CALL, 0, 0, false,
     role_t::STORED_VALUE},
    {"fnptr-call-1", "the handler called through a function pointer, no graph", verb_t::FNPTR_CALL,
     0, 0, false, role_t::STORED_VALUE},
    {"write-cb-1", "write -> 1 callback edge", verb_t::WRITE, 1, 0, false, role_t::STORED_VALUE},
    {"write-tgt-1", "write -> 1 target vertex, ACL off", verb_t::WRITE, 0, 1, false,
     role_t::STORED_VALUE},
    {"write-tgt-acl", "write -> 1 target vertex, ACL on", verb_t::WRITE, 0, 1, true,
     role_t::STORED_VALUE},
    {"write-tgt-stream", "write -> 1 STREAM target, ACL off", verb_t::WRITE, 0, 1, false,
     role_t::STREAM},
    {"fan-cb-4", "write -> 4 callback edges", verb_t::WRITE, 4, 0, false, role_t::STORED_VALUE},
    {"fan-cb-16", "write -> 16 callback edges", verb_t::WRITE, 16, 0, false, role_t::STORED_VALUE},
    {"fan-tgt-4", "write -> 4 target vertices, ACL off", verb_t::WRITE, 0, 4, false,
     role_t::STORED_VALUE},
    {"fan-tgt-16", "write -> 16 target vertices, ACL off", verb_t::WRITE, 0, 16, false,
     role_t::STORED_VALUE},
    {"chain-4", "write relayed through a 4-edge callback chain", verb_t::WRITE, 0, 0, false,
     role_t::STORED_VALUE, 4, kChainBudgetUs},
};
constexpr std::size_t kArmCount = sizeof(kArms) / sizeof(kArms[0]);

/** @brief The index of the arm named @p name in @ref kArms, or @ref kArmCount if none is. */
consteval std::size_t arm_index(std::string_view name) {
    for (std::size_t a = 0; a < kArmCount; ++a)
        if (name == kArms[a].name) return a;
    return kArmCount;
}

/** @brief One arm's figures for one round. */
struct cell_t {
    bool ran = false;               /**< @brief A timing pass produced times. */
    bool tallied = false;           /**< @brief A tally pass produced the attribution columns. */
    std::uint32_t p50 = 0, p99 = 0; /**< @brief Cycles. */
    std::uint32_t max_best = 0;     /**< @brief Cycles: lowest of the rounds' slowest writes. */
    std::uint32_t max_all = 0;      /**< @brief Cycles: the slowest write of every round. */
    std::uint32_t mean = 0;         /**< @brief Cycles. */
    std::uint32_t heap = 0;         /**< @brief Mean cycles per write inside the heap. */
    std::uint32_t allocs_x100 = 0, frees_x100 = 0;
    std::uint32_t lookup = 0; /**< @brief Mean cycles per write inside the subject lookup. */
    std::uint32_t lookups_x100 = 0;
    std::uint64_t delivered = 0, dropped = 0, resolves = 0, walks = 0;
};

/** @brief Count each callback delivery. Never inlined, so `direct-call-1` times a real call. */
[[gnu::noinline]] void on_delivery(void* ctx, const tr::graph::value_t&) {
    ++*static_cast<std::uint64_t*>(ctx);
}

/** @brief One relay edge of `chain-4`: the vertex it re-emits to, and how its writes went. */
struct relay_t {
    graph_t* g = nullptr;
    std::optional<vertex_handle_t> next; /**< @brief Set before the edge is made. */
    std::uint64_t ok = 0;                /**< @brief Re-emits the next vertex accepted. */
    std::uint64_t failed = 0;            /**< @brief Re-emits it refused. */
};

/** @brief Re-emit the delivered value to the next vertex of the chain, sharing its bytes. */
void relay(void* ctx, const tr::graph::value_t& value) {
    relay_t& r = *static_cast<relay_t*>(ctx);
    if (r.g->write(*r.next, value.rope()).has_value())
        ++r.ok;
    else
        ++r.failed;
}

/** @brief @ref on_delivery behind a pointer the compiler must load: `fnptr-call-1`'s call. */
void (*volatile g_handler)(void*, const tr::graph::value_t&) = &on_delivery;

/**
 * @brief Run one arm once: a fresh graph, @ref kWarm untimed writes, @ref kIters timed.
 *
 * @param tally false for the TIMING pass (no bracket inside the library's calls: p50, p99,
 *              mean), true for the TALLY pass (heap and lookup bracketed: the attribution
 *              columns). Both passes fill the proof columns.
 */
/**
 * @brief The arm's graph, in static storage rather than on the caller's stack.
 *
 * The bench runs in a task the embedding application owns, so a `graph_t` (about a kilobyte)
 * is kept off that task's stack. One arm runs at a time, so one slot is enough; the holder
 * constructs on entry and destroys on every exit.
 */
class arm_graph_t {
   public:
    arm_graph_t() noexcept : g_(*new(store_) graph_t(g_heap)) {}
    ~arm_graph_t() { g_.~graph_t(); }
    arm_graph_t(const arm_graph_t&) = delete;
    arm_graph_t& operator=(const arm_graph_t&) = delete;
    graph_t& get() noexcept { return g_; }

   private:
    alignas(graph_t) static inline std::byte store_[sizeof(graph_t)];
    graph_t& g_;
};

cell_t run_arm(const arm_t& arm, std::vector<std::uint32_t>& lat, bool tally) {
    cell_t c;
    arm_graph_t holder;
    graph_t& g = holder.get();
    (void)g.register_vertex(path_t("/bench"), role_t::STORED_VALUE);
    const vertex_handle_t v = g.register_vertex(path_t("/bench/publish"), role_t::STORED_VALUE);
    std::uint64_t called = 0;
    for (unsigned i = 0; i < arm.callbacks; ++i)
        if (!g.subscribe(path_t("/bench/publish"), &on_delivery, &called)) return c;
    if (arm.targets != 0 && !tr::bench::delivery::grant_peer(g, own)) return c;
    std::vector<vertex_handle_t> sinks;
    for (unsigned i = 0; i < arm.targets; ++i) {
        const std::string leaf = "sink" + std::to_string(i);
        sinks.push_back(g.register_vertex(path_t("/bench/" + leaf), arm.target_role));
        if (!tr::bench::delivery::target_edge(g, v, leaf, own)) return c;
    }
    if (arm.acl)
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {&caller_is_subject, nullptr});
    // The chain: hop h re-emits what /bench/<from> was handed to /bench/c<h+1>.
    static relay_t relays[8];
    vertex_handle_t chain_end = v;
    for (unsigned h = 0; h < arm.chain; ++h) {
        const std::string from =
            h == 0 ? std::string("/bench/publish") : "/bench/c" + std::to_string(h);
        relays[h] = relay_t{&g, g.register_vertex(path_t("/bench/c" + std::to_string(h + 1)),
                                                  role_t::STORED_VALUE)};
        chain_end = *relays[h].next;
        if (!g.subscribe(path_t(from), &relay, &relays[h])) return c;
    }

    bytes_t tlv(tr::mem::heap_source());
    if (!tr::bench::delivery::value_tlv(tlv)) return c;
    // A call arm hands the handler one value built here, outside every span.
    const bool call = arm.verb == verb_t::DIRECT_CALL || arm.verb == verb_t::FNPTR_CALL;
    const tr::graph::value_ref_t held =
        call ? tr::graph::value_ref_t::copy(tr::mem::as_span(tlv), g_heap)
             : tr::graph::value_ref_t{};
    if (call && !held) return c;
    // The verb is chosen outside the span, so each span holds only its own call.
    const auto once = [&](bool timed) -> std::uint32_t {
        tr::view::view_t value = own(tr::mem::as_span(tlv));  // untimed: the producer's value
        g_heap.open = timed && tally;
        std::uint32_t t0 = 0, t1 = 0;
        bool ok = true;
        switch (arm.verb) {
            case verb_t::ASSIGN:
                t0 = cycles();
                ok = g.assign(v, std::move(value)).has_value();
                t1 = cycles();
                break;
            case verb_t::WRITE:
                t0 = cycles();
                ok = g.write(v, std::move(value)).has_value();
                t1 = cycles();
                break;
            case verb_t::DIRECT_CALL:
                t0 = cycles();
                on_delivery(&called, *held);
                t1 = cycles();
                break;
            case verb_t::FNPTR_CALL:
                t0 = cycles();
                g_handler(&called, *held);
                t1 = cycles();
                break;
        }
        g_heap.open = false;
        return ok ? t1 - t0 - g_bracket : UINT32_MAX;
    };
    for (std::size_t i = 0; i < kWarm; ++i) (void)once(false);

    const auto drops0 = g.delivery_drops();
    const std::uint64_t res0 = g.target_canonical_resolves(), walk0 = g.ancestor_walks();
    called = 0;
    for (unsigned h = 0; h < arm.chain; ++h) relays[h].ok = 0;
    g_heap.reset();
    g_lookup_cycles = 0, g_lookups = 0;
    lat.clear();
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t t = once(true);
        if (t == UINT32_MAX) return c;  // a refused write: no row rather than a fast nothing
        lat.push_back(t);
        sum += t;
    }
    const auto drops1 = g.delivery_drops();
    c.dropped = (drops1.no_target - drops0.no_target) + (drops1.denied - drops0.denied) +
                (drops1.out_of_memory - drops0.out_of_memory) +
                (drops1.fan_out_truncated - drops0.fan_out_truncated);
    c.resolves = g.target_canonical_resolves() - res0;
    c.walks = g.ancestor_walks() - walk0;
    // Observed, outside any span. A call arm wrote nothing, so its handler must have counted
    // every timed call. Otherwise every target vertex must hold the very block the source
    // published last; an empty or stale sink means the deliveries this row times did not land.
    if (call) {
        if (called != kIters) return c;
    } else if (!tr::bench::delivery::sinks_hold_last(g, v, sinks)) {
        return c;
    }
    // A chain row: every hop re-emitted every timed write, and the last vertex holds the bytes
    // the source published last, by address (the relay shares them; nothing copied).
    std::uint64_t relayed = 0;
    for (unsigned h = 0; h < arm.chain; ++h) {
        if (relays[h].ok != kIters || relays[h].failed != 0) return c;
        relayed += relays[h].ok;
    }
    if (arm.chain != 0) {
        const auto first = g.read(v);
        const auto last = g.read(chain_end);
        if (!first || !last ||
            first->get()->only().bytes().data() != last->get()->only().bytes().data())
            return c;
    }
    // Callbacks count themselves; a verified sink took every write its drops did not refuse.
    c.delivered = called + relayed + static_cast<std::uint64_t>(kIters) * sinks.size() - c.dropped;
    const tr::bench::spread_t sp = tr::bench::spread_of(lat);
    c.p50 = sp.p50, c.p99 = sp.p99, c.max_best = sp.max, c.max_all = sp.max;
    c.mean = static_cast<std::uint32_t>(sum / kIters);
    c.heap = static_cast<std::uint32_t>(g_heap.spent / kIters);
    c.allocs_x100 = static_cast<std::uint32_t>(g_heap.allocs * 100ULL / kIters);
    c.frees_x100 = static_cast<std::uint32_t>(g_heap.frees * 100ULL / kIters);
    c.lookup = static_cast<std::uint32_t>(g_lookup_cycles / kIters);
    c.lookups_x100 = static_cast<std::uint32_t>(g_lookups * 100ULL / kIters);
    c.ran = true;
    return c;
}

/**
 * @brief Fold one pass into an arm's result.
 *
 * Times (timing pass) and tallies (tally pass) are each the best of their rounds: the lowest
 * p50, p99, mean and `max, best round`, and the tally columns of the tally round with the least
 * heap time. `max, all rounds` and the proof columns are the WORST over every round (the proof
 * columns over both passes), so one round that re-resolved, walked, dropped or stalled shows
 * whichever round's figures are kept. A refused pass marks the arm refused outright.
 */
void fold(cell_t& best, const cell_t& c, bool tally, bool& refused) {
    if (!c.ran) {
        refused = true;
        return;
    }
    best.resolves = std::max(best.resolves, c.resolves);
    best.walks = std::max(best.walks, c.walks);
    best.dropped = std::max(best.dropped, c.dropped);
    if (tally) {
        if (!best.tallied || c.heap < best.heap) {
            best.tallied = true;
            best.heap = c.heap, best.allocs_x100 = c.allocs_x100, best.frees_x100 = c.frees_x100;
            best.lookup = c.lookup, best.lookups_x100 = c.lookups_x100;
        }
        return;
    }
    best.max_all = std::max(best.max_all, c.max_all);
    if (!best.ran) {
        best.p50 = c.p50, best.p99 = c.p99, best.mean = c.mean, best.delivered = c.delivered;
        best.max_best = c.max_best;
        best.ran = true;
        return;
    }
    best.max_best = std::min(best.max_best, c.max_best);
    best.p50 = std::min(best.p50, c.p50);
    best.p99 = std::min(best.p99, c.p99);
    best.mean = std::min(best.mean, c.mean);
    best.delivered = std::min(best.delivered, c.delivered);
}

/** @brief Cycles of one retain + release pair on a value block, best of the rounds. */
std::uint32_t refcount_pair() {
    bytes_t tlv(tr::mem::heap_source());
    if (!tr::bench::delivery::value_tlv(tlv)) return 0;
    const tr::graph::value_ref_t held = tr::graph::value_ref_t::copy(tr::mem::as_span(tlv), g_heap);
    if (!held) return 0;
    std::vector<std::uint32_t> lat;
    lat.reserve(kIters);
    std::uint32_t best = UINT32_MAX;
    for (int r = 0; r < kRounds; ++r) {
        lat.clear();
        for (std::size_t i = 0; i < kIters; ++i) {
            const std::uint32_t t0 = cycles();
            {
                const tr::graph::value_ref_t s = tr::graph::value_ref_t::share(held.get());
                asm volatile("" : : "r"(s.get()) : "memory");
            }
            lat.push_back(cycles() - t0 - g_bracket);
        }
        std::sort(lat.begin(), lat.end());
        best = std::min(best, lat[lat.size() / 2]);
    }
    return best;
}

/** @brief A per-cent share, one decimal, of @p part in @p whole (signed: a difference can be). */
void share(char* out, std::size_t n, std::int64_t part, std::int64_t whole) {
    if (whole <= 0) {
        std::snprintf(out, n, "-");
        return;
    }
    const std::int64_t x10 = part * 1000 / whole;
    std::snprintf(out, n, "%s%lld.%lld %%", x10 < 0 ? "-" : "", std::llabs(x10) / 10,
                  std::llabs(x10) % 10);
}

}  // namespace

void tr::bench::delivery_arms(table_t& out) {
    const std::uint32_t mhz = target::ticks_per_us();
    g_bracket = measure_bracket();
    const char* const u = target::unit();
    // ns of a signed span, or `-` when the counter has no fixed rate.
    const auto sns = [mhz](char(&o)[16], std::int64_t cyc) -> const char* {
        if (mhz == 0)
            std::snprintf(o, sizeof o, "-");
        else
            std::snprintf(o, sizeof o, "%lld",
                          static_cast<long long>(cyc * 1000 / static_cast<std::int64_t>(mhz)));
        return o;
    };
    char n1[16], n2[16];

    out.put("\n## delivery_bench: per-delivery cost on %s (#3185)\n\n", target::chip());
    // Without the counters the proof columns read 0 by construction; say so in the table.
    out.put(tr::graph::kInstrumentCounters
                ? "instrument counters: compiled in (tick_resolve and ancestor_walks are live)\n\n"
                : "instrument counters: NOT compiled in. tick_resolve and ancestor_walks read 0 "
                  "by construction and prove nothing; rebuild with kInstrumentCounters on "
                  "(CONFIG_LIBTRACER_INSTRUMENT_COUNTERS=y on ESP-IDF)\n\n");
    out.put(
        "%s, %s, payload %u B, %d rounds x %u timed writes per arm "
        "(best of rounds), heap free %u B at start, counter bracket %" PRIu32
        " %s (subtracted), allocator: platform heap (%s)\n\n",
        cpu_text(), target::platform(), static_cast<unsigned>(kPayload), kRounds,
        static_cast<unsigned>(kIters), static_cast<unsigned>(target::heap_free()), g_bracket,
        unit_words(), target::heap_name());

    // Static, not on the caller's task stack (see arm_graph_t); reset for every run.
    static cell_t best[kArmCount];
    static bool refused[kArmCount];
    for (std::size_t a = 0; a < kArmCount; ++a) best[a] = cell_t{}, refused[a] = false;
    std::vector<std::uint32_t> lat;
    lat.reserve(kIters);
    for (int r = 0; r < kRounds; ++r) {
        for (std::size_t j = 0; j < kArmCount; ++j) {
            // Rotate the start so no arm always runs first on a fresh heap.
            const std::size_t a = (static_cast<std::size_t>(r) + j) % kArmCount;
            fold(best[a], run_arm(kArms[a], lat, false), false, refused[a]);  // timing pass
            fold(best[a], run_arm(kArms[a], lat, true), true, refused[a]);    // tally pass
            target::yield();  // let the rest of the system run between arms
        }
    }
    const std::uint32_t rc = refcount_pair();

    out.put(
        "| arm | what | p50 %s | p99 %s | max %s, best round | max %s, all rounds | p50 ns "
        "| p99 ns | mean %s | heap %s/write | allocs/write | frees/write | lookup %s/write "
        "| lookups/write | delivered | dropped | tick_resolve | ancestor_walks |\n",
        u, u, u, u, u, u, u);
    out.put("|---|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|\n");
    for (std::size_t a = 0; a < kArmCount; ++a) {
        const cell_t& c = best[a];
        if (refused[a] || !c.ran || !c.tallied) {
            out.put(
                "| %s | %s | REFUSED: in some round the arm's setup or a write failed, or a "
                "target vertex did not hold the last value; no figures "
                "| | | | | | | | | | | | | | | |\n",
                kArms[a].name, kArms[a].what);
            continue;
        }
        out.put(
            "| %s | %s | %" PRIu32 " | %" PRIu32 " | %" PRIu32 " | %" PRIu32 " | %s | %s | %" PRIu32
            " | %" PRIu32 " | %" PRIu32 ".%02" PRIu32 " | %" PRIu32 ".%02" PRIu32 " | %" PRIu32
            " | %" PRIu32 ".%02" PRIu32 " | %llu | %llu | %llu | %llu |\n",
            kArms[a].name, kArms[a].what, c.p50, c.p99, c.max_best, c.max_all, ns_cell(n1, c.p50),
            ns_cell(n2, c.p99), c.mean, c.heap, c.allocs_x100 / 100, c.allocs_x100 % 100,
            c.frees_x100 / 100, c.frees_x100 % 100, c.lookup, c.lookups_x100 / 100,
            c.lookups_x100 % 100, static_cast<unsigned long long>(c.delivered),
            static_cast<unsigned long long>(c.dropped), static_cast<unsigned long long>(c.resolves),
            static_cast<unsigned long long>(c.walks));
    }

    // The attribution, on the single target-vertex delivery (write-tgt-1 and its two twins).
    constexpr std::size_t kTgt = arm_index("write-tgt-1");
    constexpr std::size_t kAcl = arm_index("write-tgt-acl");
    constexpr std::size_t kRing = arm_index("write-tgt-stream");
    static_assert(kTgt < kArmCount && kAcl < kArmCount && kRing < kArmCount,
                  "the attribution names an arm kArms does not have");
    const cell_t& tgt = best[kTgt];
    const cell_t& acl = best[kAcl];
    const cell_t& ring = best[kRing];
    out.put("\n### Where a target-vertex delivery's %s go (mean per write)\n\n", unit_words());
    if (refused[kTgt] || refused[kAcl] || refused[kRing] || !tgt.tallied || !acl.tallied) {
        out.put("not computed: a target-vertex arm did not run\n");
    } else {
        const std::int64_t total = tgt.mean;
        const std::int64_t acl_d = static_cast<std::int64_t>(acl.mean) - tgt.mean;
        const std::int64_t ring_d = static_cast<std::int64_t>(ring.mean) - tgt.mean;
        const std::int64_t rc_d = rc;  // one pair per target delivery
        char s[24];
        out.put("| span | %s | ns | share of write-tgt-1 | how it is measured |\n", u);
        out.put("|---|--:|--:|--:|---|\n");
        out.put("| write-tgt-1, whole write | %lld | %s | 100 %% | mean of the timed writes |\n",
                static_cast<long long>(total), sns(n1, total));
        share(s, sizeof s, tgt.heap, total);
        out.put("| %s alloc + free | %" PRIu32
                " | %s | %s | counter bracket inside "
                "the graph's block source, %" PRIu32 ".%02" PRIu32 " allocs + %" PRIu32
                ".%02" PRIu32 " frees per write |\n",
                target::heap_name(), tgt.heap, sns(n1, tgt.heap), s, tgt.allocs_x100 / 100,
                tgt.allocs_x100 % 100, tgt.frees_x100 / 100, tgt.frees_x100 % 100);
        share(s, sizeof s, acl_d, total);
        out.put(
            "| ACL check (added by enforcement) | %lld | %s | %s | write-tgt-acl minus "
            "write-tgt-1; %" PRIu32 " of it inside the subject lookup |\n",
            static_cast<long long>(acl_d), sns(n1, acl_d), s, acl.lookup);
        share(s, sizeof s, rc_d, total);
        out.put(
            "| refcount, target adopt + drop only | %lld | %s | %s | one retain + non-final "
            "release pair, calibrated (%" PRIu32
            " %s), x the 1 pair the target leg takes "
            "(from the code); the source swap's release and segment refcounts are in rest, so "
            "this is a floor |\n",
            static_cast<long long>(rc_d), sns(n1, rc_d), s, rc, u);
        share(s, sizeof s, ring_d, total);
        out.put(
            "| ring (STREAM target only) | %lld | %s | %s | write-tgt-stream minus "
            "write-tgt-1; not part of write-tgt-1 |\n",
            static_cast<long long>(ring_d), sns(n1, ring_d), s);
        const std::int64_t rest = total - tgt.heap - rc_d;
        share(s, sizeof s, rest, total);
        out.put(
            "| rest of write-tgt-1 | %lld | %s | %s | whole minus heap and the refcount floor; "
            "holds the LKV node pool, the other refcounts, dispatch and store |\n",
            static_cast<long long>(rest), sns(n1, rest), s);
    }
    out.put(
        "\ntick_resolve must read 0 on every row: the bound target leg ran and no delivery "
        "fell back to the canonical resolve. dropped must read 0.\n");
    // The result lines. A row whose proof columns are not 0 did not time the path it names, so
    // its line fails like a refused one. The call arms ship the hard limit zero-alloc: their
    // tally pass counts every draw through the graph's block source (here the only source the
    // call could reach). On the write arms allocs and frees count those draws too; the LKV
    // nodes come from the node slab pool, which is not counted, so they are reported only.
    out.put("\n");
    for (std::size_t a = 0; a < kArmCount; ++a) {
        const cell_t& c = best[a];
        result_t r;
        r.set = "delivery";
        r.row = kArms[a].name;
        r.refused =
            refused[a] || !c.ran || !c.tallied || c.resolves != 0 || c.walks != 0 || c.dropped != 0;
        r.best.ran = c.ran;
        r.best.p50 = c.p50, r.best.p99 = c.p99, r.best.max_best = c.max_best;
        r.best.max_all = c.max_all;
        r.allocs_x100 = static_cast<std::int32_t>(c.allocs_x100);
        r.frees_x100 = static_cast<std::int32_t>(c.frees_x100);
        const bool call =
            kArms[a].verb == verb_t::DIRECT_CALL || kArms[a].verb == verb_t::FNPTR_CALL;
        r.limit = call ? limit_t::ZERO_ALLOC : limit_t::REPORT;
        r.budget_us = kArms[a].budget_us;
        put_result(out, r);
    }
    out.put("DELIVERY_BENCH_DONE heap free %u B, minimum free %u B\n",
            static_cast<unsigned>(target::heap_free()),
            static_cast<unsigned>(target::heap_min_free()));
}
