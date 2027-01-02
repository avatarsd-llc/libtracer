/**
 * @file
 * @brief The control-loop arm set, on every target: what each hop of a sensor-to-actuator loop
 *        costs when every hop is a libtracer edge, split per step, over three block sources
 *        (#3562).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The target the set prices: a gyro sample relayed to the filter, the controller, the mixer and
 * the motor, every hop a subscription, four edges plus the maths in one 125 µs pass of an 8 kHz
 * loop on the ESP32-C6. Each arm times ONE owner write of a handle-addressed vertex, trusted
 * caller, at 16 B and at 64 B of payload. The value is lent: it is built once per run in one
 * persistent segment, and every write hands the graph a view of it (a refcount share, taken
 * before the timed span), so a write that copies or allocates shows in the columns.
 *
 * @section ctl_arms The arms
 *
 *   - `relay-0`: a write to a `retention_t::NONE` vertex (a pure relay) with no subscriber.
 *   - `relay-cb-1`: the same relay with one in-process callback edge.
 *   - `hdl-cb-1`: a write to a HANDLER vertex (`on_write` installed, `deliver_written` on) with
 *     one callback edge.
 *   - `write-hdl-1`: a write to a storing vertex (`LAST`) with one edge into a HANDLER target.
 *   - `relay-hdl-1`: the same HANDLER target behind a relay.
 *   - `chain-4`: the control loop. Four relays, `/bench/publish` then `/bench/c1` .. `/bench/c3`;
 *     the callback on each of the first three re-emits the value it was handed
 *     (`value_t::rope()`, no copy) to the next relay, and the fourth edge is the terminal
 *     callback (the motor). Four edges, one timed write. It ships the design budget of one
 *     125 µs pass on `max, all rounds`, in cycles at the CPU clock (sampler.hpp).
 *   - `chain-4-obs`: `chain-4` plus one edge from `/bench/c1` and one from `/bench/c3` into a
 *     STREAM target each (depth 1): an observer, such as telemetry, on two stages.
 *
 * @section ctl_sources The block sources
 *
 * Every arm runs over three sources, each the graph's one injected source (`graph_t(src)`):
 *
 *   - `heap`: the platform heap (`tr::mem::heap_source()`; `multi_heap` on ESP-IDF).
 *   - `pool`: a `tr::mem::pool_source_t` over a slab of its own.
 *   - `arena`: a static arena (`tr::mem::arena_root_t`) on the build's class table, as the MCU
 *     default root is.
 *
 * The pool's and the arena's regions are drawn once from the platform heap before the first row
 * and given back after the last. Each source sits behind a counting pass-through, so a row's
 * `allocs` and `frees` are every draw its writes made through the graph's source. The shim
 * separately counts every platform-heap draw (`target::heap_draws()`); over the pool and the
 * arena a row must read 0 there as well.
 *
 * @section ctl_limits Limits and proof
 *
 * `relay-0`, `relay-cb-1`, `relay-hdl-1`, `hdl-cb-1` and `chain-4` ship the hard limit
 * `zero-alloc-copy`: 0 allocations, 0 frees and 0 copies per write, on every source. Every row
 * over the pool and the arena also ships `no-heap`: 0 platform-heap draws per write (the row
 * reads `inconclusive` on that limit where the target cannot count them, or where one probe draw
 * through the platform heap before the first row does not move the count). A copy is a delivery
 * whose bytes do not lie inside the lent segment: every callback and every `on_write` checks
 * the address of what it was handed, and after a row's timed writes each STREAM observer's
 * value is checked the same way. A row is REFUSED when a write or a relay's re-emit failed or a
 * sink saw fewer deliveries than the row made.
 *
 * Each figure is the best of the rounds (p50, p99, mean, `max, best round`), except
 * `max, all rounds` and the alloc, free, copy and heap columns, which keep the worst round.
 * The derived table subtracts means: the fixed cost a fan-out adds (`relay-cb-1` minus
 * `relay-0`), the marginal cost of one more edge (`chain-4` minus `relay-cb-1`, over its three
 * extra edges), and `chain-4` per pass and per edge.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <new>
#include <optional>
#include <span>
#include <vector>

#include "libtracer/core/mem_arena.hpp"
#include "libtracer/core/mem_source_backend.hpp"
#include "libtracer/tracer.hpp"
#include "sampler.hpp"
#include "session_scene.hpp"
#include "table.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::retention_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;

/** @brief Timed writes per row per round. */
constexpr std::size_t kIters = 2000;
/** @brief Untimed writes before them: allocator, free lists and branch history warm. */
constexpr std::size_t kWarm = 200;
/** @brief Rounds; each figure is the best of them (contamination is one-sided). */
constexpr int kRounds = 5;
/** @brief The two payloads, in bytes. */
constexpr std::size_t kSizes[] = {16, 64};
constexpr std::size_t kSizeCount = std::size(kSizes);
/** @brief The design budget of `chain-4`: one 125 µs pass of an 8 kHz control loop. */
constexpr std::uint32_t kLoopBudgetUs = 125;

/** @brief What the written vertex is. */
enum class source_role_t : std::uint8_t {
    RELAY,   /**< @brief `STORED_VALUE` with `retention_t::NONE`. */
    STORE,   /**< @brief `STORED_VALUE` keeping the last value. */
    HANDLER, /**< @brief `HANDLER` with `on_write` and `deliver_written`. */
};

/** @brief One arm's shape. */
struct arm_t {
    const char* name;
    const char* what;
    source_role_t source;
    std::uint8_t callbacks;  /**< @brief Terminal callback edges on the written vertex. */
    bool handler_target;     /**< @brief One edge into a HANDLER target vertex. */
    bool chain;              /**< @brief The four-edge relay chain. */
    bool observers;          /**< @brief STREAM observers on `/bench/c1` and `/bench/c3`. */
    bool hard;               /**< @brief Ships `zero-alloc-copy`. */
    std::uint32_t budget_us; /**< @brief Design budget on `max, all rounds`; 0 for none. */
};

constexpr arm_t kArms[] = {
    {"relay-0", "relay, no subscriber", source_role_t::RELAY, 0, false, false, false, true, 0},
    {"relay-cb-1", "relay -> 1 callback", source_role_t::RELAY, 1, false, false, false, true, 0},
    {"hdl-cb-1", "HANDLER -> 1 callback", source_role_t::HANDLER, 1, false, false, false, true, 0},
    {"write-hdl-1", "storing -> 1 HANDLER target", source_role_t::STORE, 0, true, false, false,
     false, 0},
    {"relay-hdl-1", "relay -> 1 HANDLER target", source_role_t::RELAY, 0, true, false, false, true,
     0},
    {"chain-4", "4-edge relay chain", source_role_t::RELAY, 0, false, true, false, true,
     kLoopBudgetUs},
    {"chain-4-obs", "chain-4 + 2 STREAM observers", source_role_t::RELAY, 0, false, true, true,
     false, 0},
};
constexpr std::size_t kArmCount = std::size(kArms);

/** @brief The index of the arm named @p name in @ref kArms. */
consteval std::size_t arm_index(std::string_view name) {
    for (std::size_t a = 0; a < kArmCount; ++a)
        if (name == kArms[a].name) return a;
    return kArmCount;
}

/** @brief A pass-through source that counts every draw and every release it forwards. */
class counted_source_t final : public tr::mem::block_source_t {
   public:
    explicit counted_source_t(tr::mem::block_source_t& inner) noexcept
        : block_source_t("counted"), inner_(inner) {}
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        ++allocs;
        return inner_.try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        ++frees;
        inner_.release(p, bytes, align);
    }
    [[nodiscard]] tr::mem::source_stats_t stats() const noexcept override { return inner_.stats(); }
    std::uint64_t allocs = 0; /**< @brief `try_alloc` calls forwarded. */
    std::uint64_t frees = 0;  /**< @brief `release` calls forwarded. */

   private:
    tr::mem::block_source_t& inner_;
};

/** @brief Bytes of the pool's slab and of the arena: a 64-bit graph is about twice a 32-bit one. */
constexpr std::size_t kRegionBytes = sizeof(void*) > 4 ? 65536 : 32768;
/** @brief Rows of the build's class table the arena keeps: those no larger than its region. */
constexpr std::size_t kArenaClasses = static_cast<std::size_t>(
    std::upper_bound(std::begin(tr::graph::config_t::kSizeClasses),
                     std::end(tr::graph::config_t::kSizeClasses), kRegionBytes) -
    std::begin(tr::graph::config_t::kSizeClasses));
using arena_root_t = tr::mem::arena_root_t<tr::graph::guard_t, kArenaClasses>;
using pool_t = tr::mem::pool_source_t<tr::graph::guard_t>;

/** @brief The pool and the arena, drawn from the platform heap once per run. */
struct regions_t {
    alignas(64) std::byte pool_slab[kRegionBytes];
    std::array<tr::mem::size_class_t, 96> pool_classes{};
    pool_t pool{std::span<std::byte>(pool_slab), std::span<tr::mem::size_class_t>(pool_classes)};
    alignas(64) std::byte arena_region[kRegionBytes];
    std::array<void*, arena_root_t::kHeads> heads{};
    arena_root_t arena{std::span<std::byte>(arena_region),
                       std::span<const std::size_t, kArenaClasses>(
                           std::data(tr::graph::config_t::kSizeClasses), kArenaClasses),
                       std::span<void*, arena_root_t::kHeads>(heads)};
};

/** @brief The three sources' names, in column order. */
constexpr const char* kSourceNames[] = {"heap", "pool", "arena"};
constexpr std::size_t kSourceCount = std::size(kSourceNames);

/** @brief Where a delivery's bytes must lie, and what the sinks saw. */
struct lent_t {
    std::uintptr_t lo = 0, hi = 0; /**< @brief The lent segment's bytes. */
    std::uint64_t seen = 0;        /**< @brief Deliveries to terminal sinks. */
    std::uint64_t copies = 0;      /**< @brief Of them, ones whose bytes lie elsewhere. */

    /** @brief Whether every link of @p v lies inside the lent segment. */
    [[nodiscard]] bool inside(const tr::graph::value_t& v) const noexcept {
        for (const tr::view::view_t& l : v.links()) {
            const auto b = l.bytes();
            const auto at = reinterpret_cast<std::uintptr_t>(b.data());
            if (at < lo || at + b.size() > hi) return false;
        }
        return true;
    }
    /** @brief Count one delivery to a sink. */
    void see(const tr::graph::value_t& v) noexcept {
        ++seen;
        if (!inside(v)) ++copies;
    }
};

/** @brief The terminal callback: count the delivery and check where its bytes are. */
void on_delivery(void* ctx, const tr::graph::value_t& v) { static_cast<lent_t*>(ctx)->see(v); }

/** @brief A HANDLER's `on_write`: the same check, and accept. */
tr::graph::result_t<void> on_write(void* ctx, const tr::graph::value_t& v,
                                   const tr::graph::write_ctx_t&) {
    static_cast<lent_t*>(ctx)->see(v);
    return {};
}

/** @brief The `on_write` of the HANDLER source: it accepts, and its own count is not a sink's. */
tr::graph::result_t<void> accept(void* ctx, const tr::graph::value_t&,
                                 const tr::graph::write_ctx_t&) {
    ++*static_cast<std::uint64_t*>(ctx);
    return {};
}

/** @brief One relay stage of the chain: the vertex it re-emits to, and how its writes went. */
struct stage_t {
    graph_t* g = nullptr;
    std::optional<vertex_handle_t> next;
    std::uint64_t ok = 0, failed = 0;
    lent_t* lent = nullptr;
};

/** @brief Re-emit the delivered value to the next stage, sharing its bytes. */
void relay(void* ctx, const tr::graph::value_t& v) {
    stage_t& s = *static_cast<stage_t*>(ctx);
    if (!s.lent->inside(v)) ++s.lent->copies;
    if (s.g->write(*s.next, v.rope()).has_value())
        ++s.ok;
    else
        ++s.failed;
}

/** @brief One row's figures for one round. */
struct cell_t {
    bool ran = false;
    tr::bench::spread_t sp;
    std::uint64_t mean = 0;
    std::uint64_t allocs = 0, frees = 0, copies = 0, heap = 0; /**< @brief Over the timed writes. */
};

/**
 * @brief The row's graph, in static storage rather than on the caller's stack (one row runs at a
 *        time); constructed on entry over the row's source and destroyed on every exit.
 */
class graph_slot_t {
   public:
    explicit graph_slot_t(tr::mem::block_source_t& src) noexcept : g_(*new(store_) graph_t(src)) {}
    ~graph_slot_t() { g_.~graph_t(); }
    graph_slot_t(const graph_slot_t&) = delete;
    graph_slot_t& operator=(const graph_slot_t&) = delete;
    graph_t& get() noexcept { return g_; }

   private:
    alignas(graph_t) static inline std::byte store_[sizeof(graph_t)];
    graph_t& g_;
};

/** @brief Run one row once: a fresh graph over @p src, @ref kWarm untimed writes, @ref kIters
 *         timed; @ref cell_t::ran stays false when the row is refused. */
cell_t run_row(const arm_t& arm, std::size_t payload, tr::mem::block_source_t& inner,
               std::vector<std::uint32_t>& lat, std::uint32_t bracket) {
    cell_t c;
    counted_source_t src(inner);
    // The lent value: one segment, built once, outside every span. Declared before the graph,
    // so the graph (which may hold a share of it) is destroyed first.
    tr::mem::source_backend_t backend(src);
    tr::mem::bytes_t tlv(tr::mem::heap_source());
    if (!tr::bench::session::value_of(tlv, payload, 0xAB)) return c;
    const std::span<const std::byte> bytes = tr::mem::as_span(tlv);
    tr::view::segment_ptr_t seg = tr::view::segment_alloc(backend, bytes.size());
    if (!seg) return c;
    std::memcpy(seg->bytes.data(), bytes.data(), bytes.size());
    const tr::view::view_t lent_view = tr::view::view_t::over(std::move(seg));
    lent_t lent;
    lent.lo = reinterpret_cast<std::uintptr_t>(lent_view.bytes().data());
    lent.hi = lent.lo + lent_view.bytes().size();

    graph_slot_t slot(src);
    graph_t& g = slot.get();
    (void)g.register_vertex(path_t("/bench"), role_t::STORED_VALUE);
    std::uint64_t accepted = 0;
    tr::graph::handlers_t source_handlers;
    if (arm.source == source_role_t::HANDLER) source_handlers.on_write = {&accept, &accepted};
    const role_t role =
        arm.source == source_role_t::HANDLER ? role_t::HANDLER : role_t::STORED_VALUE;
    tr::graph::vertex_policy_t policy;
    if (arm.source == source_role_t::RELAY) policy.retention = retention_t::NONE;
    const vertex_handle_t v =
        g.register_vertex(path_t("/bench/publish"), role, std::move(source_handlers), policy);
    for (unsigned i = 0; i < arm.callbacks; ++i)
        if (!g.subscribe(path_t("/bench/publish"), &on_delivery, &lent)) return c;
    if (arm.handler_target) {
        tr::graph::handlers_t h;
        h.on_write = {&on_write, &lent};
        (void)g.register_vertex(path_t("/bench/sink"), role_t::HANDLER, std::move(h));
        if (!g.subscribe(path_t("/bench/publish"), path_t("/bench/sink"))) return c;
    }
    // The chain: stage h re-emits what its relay was handed to /bench/c<h+1>; the fourth edge
    // is the terminal callback on /bench/c3.
    static stage_t stages[3];
    static constexpr const char* kStage[] = {"/bench/publish", "/bench/c1", "/bench/c2",
                                             "/bench/c3"};
    std::optional<vertex_handle_t> observers[2];
    if (arm.chain) {
        for (unsigned h = 0; h < 3; ++h) {
            stages[h] = stage_t{&g,
                                g.register_vertex(path_t(kStage[h + 1]), role_t::STORED_VALUE, {},
                                                  {.retention = retention_t::NONE}),
                                0, 0, &lent};
            if (!g.subscribe(path_t(kStage[h]), &relay, &stages[h])) return c;
        }
        if (!g.subscribe(path_t(kStage[3]), &on_delivery, &lent)) return c;
    }
    if (arm.observers) {
        static constexpr const char* kObs[] = {"/bench/obs1", "/bench/obs2"};
        static constexpr const char* kObserved[] = {"/bench/c1", "/bench/c3"};
        for (unsigned o = 0; o < 2; ++o) {
            observers[o] = g.register_vertex(path_t(kObs[o]), role_t::STREAM);
            if (!g.subscribe(path_t(kObserved[o]), path_t(kObs[o]))) return c;
        }
    }

    const auto once = [&]() -> std::uint32_t {
        tr::view::view_t value = lent_view;  // a share of the lent segment, untimed
        const std::uint32_t t0 = tr::bench::target::read();
        const bool ok = g.write(v, std::move(value)).has_value();
        const std::uint32_t t1 = tr::bench::target::read();
        // Below the bracket reads 0, never a wrapped figure or the refusal sentinel.
        return ok ? std::max(t1 - t0, bracket) - bracket : UINT32_MAX;
    };
    for (std::size_t i = 0; i < kWarm; ++i)
        if (once() == UINT32_MAX) return c;

    lent.seen = 0, lent.copies = 0, accepted = 0;
    for (stage_t& s : stages) s.ok = 0, s.failed = 0;
    src.allocs = 0, src.frees = 0;
    const std::uint64_t heap0 = tr::bench::target::heap_draws();
    lat.clear();
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t t = once();
        if (t == UINT32_MAX) return c;  // a refused write: no row rather than a fast nothing
        lat.push_back(t);
        sum += t;
    }
    c.heap = tr::bench::target::heap_draws() - heap0;
    c.allocs = src.allocs, c.frees = src.frees;

    // Observed, outside any span: every sink took every write, every stage re-emitted it.
    const std::uint64_t sinks = arm.callbacks + (arm.handler_target ? 1 : 0) + (arm.chain ? 1 : 0);
    if (lent.seen != sinks * kIters) return c;
    if (arm.source == source_role_t::HANDLER && accepted != kIters) return c;
    if (arm.chain)
        for (const stage_t& s : stages)
            if (s.ok != kIters || s.failed != 0) return c;
    for (unsigned o = 0; arm.observers && o < 2; ++o) {
        const auto got = g.read(*observers[o]);
        if (!got) return c;
        if (!lent.inside(*got->get())) ++lent.copies;
    }
    c.copies = lent.copies;
    c.sp = tr::bench::spread_of(lat);
    c.mean = sum / kIters;
    c.ran = true;
    return c;
}

/** @brief A row's figures over its rounds. */
struct row_t {
    bool refused = false;
    tr::bench::best_t best;
    std::uint64_t mean = 0;
    std::uint64_t allocs = 0, frees = 0, copies = 0, heap = 0; /**< @brief Worst round. */
};

/** @brief Fold one round into @p r. */
void fold(row_t& r, const cell_t& c) {
    if (!c.ran) {
        r.refused = true;
        return;
    }
    r.mean = r.best.ran ? std::min(r.mean, c.mean) : c.mean;
    r.best.fold(c.sp);
    r.allocs = std::max(r.allocs, c.allocs), r.frees = std::max(r.frees, c.frees);
    r.copies = std::max(r.copies, c.copies), r.heap = std::max(r.heap, c.heap);
}

/** @brief @p n per write, x100, rounded up (@ref tr::bench::per_op_x100). */
std::int32_t per_write_x100(std::uint64_t n) { return tr::bench::per_op_x100(n, kIters); }

/** @brief Whether @p r has figures. */
bool has_figures(const row_t& r) { return !r.refused && r.best.ran; }

/** @brief The mean of @p a, less that of @p b when given, over @p div; `-` when a row named has
 *         no figures. */
const char* mean_cell(char (&o)[24], const row_t& a, const row_t* b, std::int64_t div) {
    if (!has_figures(a) || (b != nullptr && !has_figures(*b))) {
        std::snprintf(o, sizeof o, "-");
        return o;
    }
    const std::int64_t base = b != nullptr ? static_cast<std::int64_t>(b->mean) : 0;
    std::snprintf(o, sizeof o, "%lld",
                  static_cast<long long>((static_cast<std::int64_t>(a.mean) - base) / div));
    return o;
}

}  // namespace

void tr::bench::control_arms(table_t& out) {
    const std::uint32_t bracket = measure_bracket();
    // The heap count is trusted only if it sees a draw: one probe through the platform heap must
    // move it, or `no-heap` reads inconclusive rather than passing blind (a hook not linked in).
    bool counted = target::heap_counted();
    if (counted) {
        const std::uint64_t before = target::heap_draws();
        void* const probe = tr::mem::heap_source().try_alloc(16, alignof(std::max_align_t));
        counted = probe != nullptr && target::heap_draws() != before;
        if (probe != nullptr) tr::mem::heap_source().release(probe, 16, alignof(std::max_align_t));
    }
    const char* const u = target::unit();

    void* const mem = tr::mem::heap_source().try_alloc(sizeof(regions_t), alignof(regions_t));
    regions_t* const regions = mem != nullptr ? new (mem) regions_t : nullptr;
    tr::mem::block_source_t* const sources[kSourceCount] = {&tr::mem::heap_source(),
                                                            regions ? &regions->pool : nullptr,
                                                            regions ? &regions->arena : nullptr};

    static row_t rows[kSizeCount][kSourceCount][kArmCount];
    std::fill(&rows[0][0][0], &rows[0][0][0] + kSizeCount * kSourceCount * kArmCount, row_t{});
    std::vector<std::uint32_t> lat;
    lat.reserve(kIters);
    for (int r = 0; r < kRounds; ++r) {
        for (std::size_t z = 0; z < kSizeCount; ++z)
            for (std::size_t s = 0; s < kSourceCount; ++s) {
                for (std::size_t j = 0; j < kArmCount; ++j) {
                    // Rotate the start so no arm always runs first on a fresh source.
                    const std::size_t a = (static_cast<std::size_t>(r) + j) % kArmCount;
                    if (sources[s] == nullptr)
                        rows[z][s][a].refused = true;
                    else
                        fold(rows[z][s][a],
                             run_row(kArms[a], kSizes[z], *sources[s], lat, bracket));
                }
                target::yield();  // let the rest of the system run between row groups
            }
    }

    out.put("\n## control_bench: a control loop's hops, per step, on %s (#3562)\n\n",
            target::chip());
    out.put(
        "%s, %s, %d rounds x %u timed writes per row (best of rounds), counter bracket %" PRIu32
        " %s (subtracted), lent value, owner writes by handle; sources: heap (%s), pool (%u B "
        "slab), arena (%u B); platform-heap draws %s\n\n",
        cpu_text(), target::platform(), kRounds, static_cast<unsigned>(kIters), bracket,
        unit_words(), target::heap_name(), static_cast<unsigned>(kRegionBytes),
        static_cast<unsigned>(kRegionBytes),
        counted
            ? "counted (probe seen)"
            : "NOT counted: no hook on this build, or its probe draw was not seen (heap column -)");
    out.put(
        "| arm | what | B | source | p50 %s | p99 %s | max %s, best round | max %s, all rounds "
        "| mean %s | allocs/write | frees/write | copies/write | heap draws/write |\n",
        u, u, u, u, u);
    out.put("|---|---|--:|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|\n");
    const auto x100 = [](char(&o)[16], std::int32_t v) -> const char* {
        if (v < 0)
            std::snprintf(o, sizeof o, "-");
        else
            std::snprintf(o, sizeof o, "%d.%02d", static_cast<int>(v / 100),
                          static_cast<int>(v % 100));
        return o;
    };
    char ca[16], cf[16], cc[16], ch[16];
    for (std::size_t z = 0; z < kSizeCount; ++z)
        for (std::size_t s = 0; s < kSourceCount; ++s)
            for (std::size_t a = 0; a < kArmCount; ++a) {
                const row_t& w = rows[z][s][a];
                if (w.refused || !w.best.ran) {
                    out.put(
                        "| %s | %s | %u | %s | REFUSED: a write, a re-emit or a delivery did "
                        "not happen | | | | | | | | |\n",
                        kArms[a].name, kArms[a].what, static_cast<unsigned>(kSizes[z]),
                        kSourceNames[s]);
                    continue;
                }
                out.put("| %s | %s | %u | %s | %" PRIu32 " | %" PRIu32 " | %" PRIu32 " | %" PRIu32
                        " | %llu | %s | %s | %s | %s |\n",
                        kArms[a].name, kArms[a].what, static_cast<unsigned>(kSizes[z]),
                        kSourceNames[s], w.best.p50, w.best.p99, w.best.max_best, w.best.max_all,
                        static_cast<unsigned long long>(w.mean), x100(ca, per_write_x100(w.allocs)),
                        x100(cf, per_write_x100(w.frees)), x100(cc, per_write_x100(w.copies)),
                        x100(ch, counted ? per_write_x100(w.heap) : -1));
            }

    // The per-step split, from the means.
    constexpr std::size_t kRelay0 = arm_index("relay-0");
    constexpr std::size_t kRelayCb = arm_index("relay-cb-1");
    constexpr std::size_t kChain = arm_index("chain-4");
    constexpr std::size_t kChainObs = arm_index("chain-4-obs");
    static_assert(
        kRelay0 < kArmCount && kRelayCb < kArmCount && kChain < kArmCount && kChainObs < kArmCount,
        "the per-step split names an arm kArms does not have");
    out.put("\n### Per step (mean %s per write)\n\n", unit_words());
    out.put(
        "| B | source | fan-out entry: relay-cb-1 - relay-0 | one more edge: (chain-4 - "
        "relay-cb-1) / 3 | chain-4 per pass | chain-4 per edge | 2 observers: chain-4-obs - "
        "chain-4 |\n");
    out.put("|--:|---|--:|--:|--:|--:|--:|\n");
    char d1[24], d2[24], d3[24], d4[24], d5[24];
    for (std::size_t z = 0; z < kSizeCount; ++z)
        for (std::size_t s = 0; s < kSourceCount; ++s) {
            const row_t(&w)[kArmCount] = rows[z][s];
            out.put("| %u | %s | %s | %s | %s | %s | %s |\n", static_cast<unsigned>(kSizes[z]),
                    kSourceNames[s], mean_cell(d1, w[kRelayCb], &w[kRelay0], 1),
                    mean_cell(d2, w[kChain], &w[kRelayCb], 3), mean_cell(d3, w[kChain], nullptr, 1),
                    mean_cell(d4, w[kChain], nullptr, 4),
                    mean_cell(d5, w[kChainObs], &w[kChain], 1));
        }
    if (regions != nullptr) {
        const tr::mem::source_stats_t p = regions->pool.stats(), ar = regions->arena.stats();
        out.put(
            "\npool: %u B slab, %u B carved, %u draws refused, %u blocks lost to a full class "
            "table; arena: %u B, %u B carved, %u draws refused\n",
            static_cast<unsigned>(kRegionBytes), static_cast<unsigned>(regions->pool.used()),
            static_cast<unsigned>(p.refused), static_cast<unsigned>(regions->pool.overflowed()),
            static_cast<unsigned>(ar.capacity), static_cast<unsigned>(ar.in_use),
            static_cast<unsigned>(ar.refused));
    } else {
        out.put("\npool and arena: their regions could not be drawn from the heap\n");
    }

    out.put("\n");
    char row[40];
    for (std::size_t z = 0; z < kSizeCount; ++z)
        for (std::size_t s = 0; s < kSourceCount; ++s)
            for (std::size_t a = 0; a < kArmCount; ++a) {
                const row_t& w = rows[z][s][a];
                std::snprintf(row, sizeof row, "%s-%u-%s", kArms[a].name,
                              static_cast<unsigned>(kSizes[z]), kSourceNames[s]);
                result_t r;
                r.set = "control";
                r.row = row;
                r.refused = w.refused;
                r.best = w.best;
                r.allocs_x100 = per_write_x100(w.allocs);
                r.frees_x100 = per_write_x100(w.frees);
                r.copies_x100 = per_write_x100(w.copies);
                r.heap_x100 = counted ? per_write_x100(w.heap) : -1;
                r.limit = kArms[a].hard ? limit_t::ZERO_ALLOC_COPY : limit_t::REPORT;
                r.no_heap = s != 0;  // over the pool and the arena
                r.budget_us = kArms[a].budget_us;
                put_result(out, r);
            }

    if (regions != nullptr) {
        regions->~regions_t();
        tr::mem::heap_source().release(mem, sizeof(regions_t), alignof(regions_t));
    }
}
