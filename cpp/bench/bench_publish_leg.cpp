/**
 * @file
 * @brief The PRODUCER-SIDE PUBLISH leg, isolated: `assign` (state only) against `write`
 *        (state then deliver), at 0 and 1 subscribers — the in-tree instrument for the two
 *        legs RFC-0025 §4.6.2 banked from a throwaway harness (#1485, #1495).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * @section why Why this bench exists
 *
 * RFC-0025 §4.6.2 quoted a **53 ns / 71 ns** baseline write at 0 / 1 subscribers as the basis
 * for its **+54 %** producer-ring premium. The 2026-08-24 erratum to that section demoted both
 * absolutes to a host-stamped basis, because the host, governor and compiler behind them were
 * never recorded and are not recoverable — and because **no bench in this tree measured that
 * leg at all**. Every gated point runs a whole `graph_t::write`; none of them isolates the
 * state half. This file is that missing instrument, so the parenthetical can be re-banked from
 * something a reader can re-run.
 *
 * @section arms The four arms, and what separates them
 *
 * The erratum's other correction was definitional: two figures were read as the same quantity
 * when they time different operations. So the two operations are run side by side here, in one
 * process, over the same value and the same vertex:
 *
 *   - `publish-assign` — @ref tr::graph::graph_t::assign. RFC-0008's STATE transition and
 *     nothing else: swap the LKV (lock-free), wake awaiters, mark the
 *     vertex for the next covering sweep. **Sends nothing.** This is the `vertex_t::store` leg
 *     the RFC's 53 ns names; `store()` itself is private to `graph_t`, and `assign` is the
 *     public verb that reaches it without fanning out.
 *   - `publish-write` — @ref tr::graph::graph_t::write. `assign` **then deliver**: the same
 *     state transition plus the fan-out loop. At fan 0 the loop finds no edges, so the
 *     `write` − `assign` difference at fan 0 is the cost of *asking*; at fan 1 it is the cost
 *     of one real delivery.
 *
 * Each arm runs at fan 0 (no subscriber at all) and fan 1 (one in-process callback), which is
 * the 0/1-subscriber axis the RFC's pair of numbers sweeps. Note that a subscriber changes
 * `assign` too, and not by accident: with nobody observing at or above the vertex, `assign`
 * skips marking it pending, so `publish-assign` fan 0 → fan 1 prices exactly that bookkeeping.
 *
 * @section target The target-vertex-edge arms (#3185)
 *
 * Two more `write` arms deliver to ONE local target vertex instead of a callback: the edge a
 * wire `SUBSCRIBER{PATH}` makes, served by `graph_t::dispatch_edge_target`. They are the host
 * twin of the on-chip `delivery_bench` example (`cpp/integrations/esp-idf/examples/`), so host and
 * chip time the same leg:
 *
 *   - `publish-target` — the edge is made by a `:subscribers[]` write under the caller
 *     `"peer"`, so it stores that caller. No subject lookup is installed: the ACL gate is the
 *     one presence test that answers "enforcement off".
 *   - `publish-target-acl` — the same edge, with the subject lookup installed and one inherited
 *     ALLOW ACE for `"peer"` on the parent. Every delivery runs the full judge: the lookup call
 *     and the cached-merge evaluation. The row minus `publish-target` is the gate's price.
 *
 *   - `publish-target-handler` — an owner-wired `subscribe(src, target)` to a HANDLER sink:
 *     the trusted edge (empty caller context) whose leg is the slot deref, the registration
 *     check and `on_write` (#3287 (slim HANDLER-target leg)). The sink's `on_write` counts the
 *     deliveries.
 *
 * The target rows carry fan 1 and run at 64 B, 1 KiB, 4 KiB and 16 KiB; the delivery adopts or
 * borrows the source's block, so the size axis checks that no leg copies the payload.
 * `target_canonical_resolves()` is printed in the NOTE line; it answers
 * 0 on this (lean) build because the counter is compiled out, and the on-chip example, which
 * compiles it in, is where it proves the bound leg ran.
 *
 * @section reading What the RESULT columns mean here
 *
 *     RESULT libtracer publish-assign 64 <fan> 1 <ops/s> <deliv/s> <MB/s> p50 p99 mean
 *
 * `deliv/s` is **0 on every `assign` row and on `publish-write` at fan 0**, following the #553
 * latency-only convention: those arms deliver nothing, and publishing the store rate in a
 * column named "deliveries" is how a definitional confusion of exactly this kind starts. The
 * operation rate is in the `pub/s` column for every arm. Latency is per-op over a
 * window-floored calibrated batch (`calibrate_batch_for_window`, #1358) — the op runs near
 * 80 ns on a pinned x86 host, which is inside the clock's own grain if timed one at a time.
 *
 * @section gating Registered, charted, NOT gated — and why
 *
 * This is a **registered instrument** (`cpp/bench/gen_results_page.py`'s `INSTRUMENTS`), run on
 * demand, with its provenance stamped by `cpp/bench/host_guard.py`. It is deliberately **not** in
 * `perf_gate.py`'s `POINTS`: every arm here is a strict subset of `inproc/64/1/1`, which is
 * already gated, so a pullback in the publish leg fails that point too. The registry's own
 * rule for admitting a point — that it not be a re-emission of an already-gated path — is what
 * keeps it out. What this bench is for is *attribution*: which half of a write moved.
 *
 * Nothing here is a cap. RFC-0025 §4.6.2's absolutes are a basis for percentages on one host,
 * never a conformance bar, and the "53–55 ns" acceptance range that once circulated appears in
 * no RFC — see that document's 2026-08-24 erratum, §Caps that never existed here.
 */
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "bench_common.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"

namespace {

using bench::calibrate_batch_for_window;
using bench::emit;
using bench::Latency;
using bench::now_ns;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;
using tr::view::view_t;

/** @brief Payload bytes, matching the reference point every other bench reports at. */
constexpr std::size_t kSize = 64;

/** @brief Operations in the bulk-timed throughput window. */
constexpr std::size_t kBulkOps = 400'000;

/** @brief How long each arm's latency window runs, in nanoseconds. */
constexpr std::uint64_t kLatencyWindowNs = 300'000'000;

/** @brief A VALUE TLV carrying @p payload bytes — the same shape `bench_libtracer` writes. */
[[nodiscard]] std::vector<std::byte> value_tlv(std::size_t payload) {
    std::vector<std::byte> p(payload, std::byte{0xAB});
    tr::wire::tlv_t t{};
    t.type = tr::wire::type_t::VALUE;
    t.payload = p;
    return tr::wire::encode(t);
}

/** @brief Per-op owned heap view — the allocating publish path, as `inproc` runs it. */
[[nodiscard]] view_t owned_view(std::span<const std::byte> bytes) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(bytes.size());
    std::memcpy(seg->bytes.data(), bytes.data(), bytes.size());
    return view_t::over(std::move(seg));
}

/** @brief Which half of a write an arm drives, and where a write delivers. */
enum class verb_t { ASSIGN, WRITE, TARGET, TARGET_ACL, TARGET_HANDLER };

/** @brief The RESULT `mode` string for @p v. */
[[nodiscard]] const char* verb_name(verb_t v) {
    constexpr const char* kNames[] = {"publish-assign", "publish-write", "publish-target",
                                      "publish-target-acl", "publish-target-handler"};
    return kNames[static_cast<int>(v)];
}

/** @brief A view owning a copy of @p b — the value an owner write hands the graph. */
[[nodiscard]] view_t owned_bytes(const tr::mem::bytes_t& b) {
    return owned_view(std::span<const std::byte>(b.data(), b.size()));
}

/** @brief Subject lookups the gate made — proof the ACL-on arm ran the judge. One thread. */
std::uint64_t g_lookups = 0;

/** @brief The subject lookup: a non-empty caller's own bytes are its token. */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller,
                                                       tr::mem::bytes_t& out, std::uint64_t&) {
    ++g_lookups;
    if (!out.append(reinterpret_cast<const std::byte*>(caller.data()), caller.size()))
        return std::unexpected(tr::wire::err_t::ACCESS_DENIED);
    return {};
}

/**
 * @brief Make `/bench/publish` deliver to the local target `/bench/sink`, as the caller `peer`.
 *
 * The edge is written into `:subscribers[]` under a NON-EMPTY caller so it stores one: an
 * owner's edge carries the empty context, which the gate waves through before the lookup, and
 * the ACL-on arm would then time nothing. One inherited ALLOW of READ and WRITE for `peer` on
 * `/bench` lets the subscribe and every delivery pass. @p acl installs the subject lookup;
 * without it the ACE is stored and never read.
 *
 * @return Whether the edge was admitted.
 */
bool wire_target_edge(graph_t& g, vertex_handle_t src, bool acl) {
    using tr::graph::acl_right_t;
    tr::mem::bytes_t aces_tlv(tr::mem::heap_source());
    const tr::graph::ace_t ace{.type = tr::graph::ace_type_t::ALLOW,
                               .flags = tr::graph::kAceInherit,
                               .subject = tr::graph::subject_of("peer"),
                               .access_mask = static_cast<std::uint32_t>(acl_right_t::READ) |
                                              static_cast<std::uint32_t>(acl_right_t::WRITE),
                               .expires_ns = 0};
    if (!tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1), aces_tlv)) return false;
    (void)g.register_vertex(*path_t::parse("/bench"), role_t::STORED_VALUE);  // holds the :acl
    if (!g.write(*path_t::parse("/bench:acl"), owned_bytes(aces_tlv))) return false;
    if (acl) g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {&caller_is_subject, nullptr});

    tr::mem::bytes_t segs(tr::mem::heap_source());
    tr::mem::bytes_t path_tlv(tr::mem::heap_source());
    tr::mem::bytes_t sub(tr::mem::heap_source());
    const bool built =
        tr::wire::emit_path_segment(segs, "bench") && tr::wire::emit_path_segment(segs, "sink") &&
        tr::wire::emit_tlv(path_tlv, tr::wire::type_t::PATH, {}, tr::mem::as_span(segs)) &&
        tr::wire::emit_tlv(sub, tr::wire::type_t::SUBSCRIBER, {.pl = true},
                           tr::mem::as_span(path_tlv));
    if (!built) return false;
    const auto field = *path_t::parse("/bench/publish:subscribers[]");
    return g.write(src, field.field(), owned_bytes(sub), "peer").has_value();
}

/**
 * @brief Run one (verb, subscriber-count) arm and emit its RESULT row.
 *
 * A fresh `graph_t` per arm, so no arm inherits another's registry, edges or allocator state.
 * The non-vacuity check is the `published` count: an arm whose publishes were all declined would
 * otherwise report a very fast nothing.
 *
 * @param verb Which verb to time.
 * @param subs 0 or 1 in-process subscribers on the vertex under test.
 * @param size Payload bytes.
 */
void run(verb_t verb, std::size_t subs, std::size_t size = kSize) {
    graph_t g;
    const path_t path = *path_t::parse("/bench/publish");
    const vertex_handle_t v = g.register_vertex(path, role_t::STORED_VALUE);
    const bool to_target = verb == verb_t::TARGET || verb == verb_t::TARGET_ACL;
    // The sink exists only in the target rows, so the older rows keep their graph shape.
    std::optional<vertex_handle_t> sink;
    if (to_target) sink = g.register_vertex(*path_t::parse("/bench/sink"), role_t::STORED_VALUE);
    if (to_target && !wire_target_edge(g, v, verb == verb_t::TARGET_ACL)) {
        std::printf("WARN %s the target edge was refused — no row\n", verb_name(verb));
        return;
    }

    std::atomic<std::uint64_t> received{0};
    // The HANDLER sink's `on_write` counts what it is handed; function scope, because `thunk`
    // binds it by reference for the life of the registration.
    auto on_write = [&](const tr::graph::value_t&,
                        const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
        received.fetch_add(1, std::memory_order_relaxed);
        return {};
    };
    if (verb == verb_t::TARGET_HANDLER) {
        tr::graph::handlers_t h;
        h.on_write = tr::graph::thunk(on_write);
        const path_t at = *path_t::parse("/bench/sink");
        (void)g.register_vertex(at, role_t::HANDLER, std::move(h));
        if (!g.subscribe(path, at)) {
            std::printf("WARN %s the owner-wired edge was refused — no row\n", verb_name(verb));
            return;
        }
    }
    // Function scope, NOT the `if` below: the `F&` subscribe overload binds the callback by
    // reference, so a lambda declared inside the branch would be destroyed while the edge
    // still pointed at it — and the arm would time a dangling call rather than a delivery.
    auto cb = [&](const tr::graph::value_t&) { received.fetch_add(1, std::memory_order_relaxed); };
    if (subs != 0 && !to_target) (void)g.subscribe(path, cb);

    const std::vector<std::byte> tlv = value_tlv(size);
    std::atomic<std::uint64_t> ok{0};
    const auto op = [&] {
        const bool good = verb == verb_t::ASSIGN ? g.assign(v, owned_view(tlv)).has_value()
                                                 : g.write(v, owned_view(tlv)).has_value();
        if (good) ok.fetch_add(1, std::memory_order_relaxed);
    };

    for (std::size_t i = 0; i < 10'000; ++i) op();  // warm the allocator and the branch history

    // Bulk window first: one timer around many operations, which is the instrument that is
    // independent of the clock's per-sample cost.
    const std::uint64_t before = ok.load(std::memory_order_relaxed);
    const std::uint64_t t0 = now_ns();
    for (std::size_t i = 0; i < kBulkOps; ++i) op();
    const std::uint64_t bulk_ns = now_ns() - t0;
    const std::uint64_t published = ok.load(std::memory_order_relaxed) - before;
    const double ops_per_s =
        bulk_ns == 0 ? 0.0 : static_cast<double>(kBulkOps) * 1e9 / static_cast<double>(bulk_ns);

    // Then the per-op distribution, sampled over a window-floored batch.
    const std::size_t batch = calibrate_batch_for_window(op);
    Latency lat;
    const std::uint64_t l0 = now_ns();
    while (now_ns() - l0 < kLatencyWindowNs) {
        const std::uint64_t a = now_ns();
        for (std::size_t i = 0; i < batch; ++i) op();
        lat.add((now_ns() - a) / batch);
    }

    // `assign` delivers nothing, and neither does a `write` with no edges: publishing the
    // operation rate under a column named "deliveries" is the definitional confusion the
    // §4.6.2 erratum corrects. Zero means "this row does not measure throughput" (#553).
    const bool delivers = verb != verb_t::ASSIGN && subs != 0;
    const double deliv_s = delivers ? ops_per_s : 0.0;
    const double mb_s = deliv_s * static_cast<double>(size) / 1e6;
    emit("libtracer", verb_name(verb), size, subs, 1, ops_per_s, deliv_s, mb_s, lat.summarize());

    // A target delivery lands as the sink's stored value, so it has no callback to count it:
    // every write that published delivered unless a drop counter says otherwise (a denial
    // would leave the arm timing the refusal).
    const auto drops = g.delivery_drops();
    // Observed, not assumed: the sink must hold the very block the source published last.
    if (sink && g.read(*sink).has_value() && g.read(*sink)->get() == g.read(v)->get())
        received.store(ok.load() - drops.no_target - drops.denied - drops.out_of_memory);
    std::printf(
        "NOTE %s size=%zu fan=%zu batch=%zu published=%llu delivered=%llu denied=%llu "
        "resolves=%llu "
        "lookups=%llu\n",
        verb_name(verb), size, subs, batch, static_cast<unsigned long long>(published),
        static_cast<unsigned long long>(received.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(drops.denied),
        static_cast<unsigned long long>(g.target_canonical_resolves()),
        static_cast<unsigned long long>(std::exchange(g_lookups, 0)));
    if (to_target && drops.denied != 0)
        std::printf("WARN %s denied %llu deliveries — the arm timed the refusal\n", verb_name(verb),
                    static_cast<unsigned long long>(drops.denied));
    if (published != kBulkOps) {
        std::printf("WARN %s fan=%zu published %llu of %zu — the arm measured a DECLINED path\n",
                    verb_name(verb), subs, static_cast<unsigned long long>(published), kBulkOps);
    }
    if (delivers && received.load(std::memory_order_relaxed) == 0) {
        std::printf("WARN %s fan=%zu delivered NOTHING — the subscriber never fired\n",
                    verb_name(verb), subs);
    }
}

}  // namespace

/**
 * @brief Both verbs at both subscriber counts, then the target rows at each payload size; one
 *        process, arms interleaved by verb.
 *
 * `bench_publish_leg <mode> [<size>]` runs only the rows of that RESULT mode (and size), so a
 * profiler such as callgrind sees one row's operations and nothing else.
 */
int main(int argc, char** argv) {
    const std::string_view only = argc > 1 ? argv[1] : "";
    const std::size_t only_size = argc > 2 ? std::strtoul(argv[2], nullptr, 10) : 0;
    const auto row = [&](verb_t verb, std::size_t subs, std::size_t size) {
        if ((only.empty() || only == verb_name(verb)) && (only_size == 0 || only_size == size))
            run(verb, subs, size);
    };
    for (std::size_t subs : {std::size_t{0}, std::size_t{1}}) {
        row(verb_t::ASSIGN, subs, kSize);
        row(verb_t::WRITE, subs, kSize);
    }
    for (std::size_t size :
         {std::size_t{64}, std::size_t{1024}, std::size_t{4096}, std::size_t{16384}}) {
        row(verb_t::TARGET, 1, size);
        row(verb_t::TARGET_ACL, 1, size);
        row(verb_t::TARGET_HANDLER, 1, size);
    }
    return 0;
}
