/**
 * @file
 * @brief #3552: what a whole `:subscribers[]` read costs, per call and per populated slot.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * One producer with P populated `:subscribers` slots (0, 1, 4, 8, 16), each a target-form edge that
 * stores its SUBSCRIBER record, alone or with 64 cleared slots interleaved, listed through
 * `graph_t::read_subscribers`. Two arms per point:
 *
 *   - `fresh`  — the table is a stack frame of 8 views, reserved up front and spilling to the heap,
 * built per call: what the FWD terminus does for a remote read.
 *   - `reused` — one caller-held table, warm: the copy without any table draw.
 *
 * Rows are `RESULT <arm> populated=<P> cleared=<C> ns_per_read=<best> spills=<n>`: the call's
 * latency, and the heap blocks one call draws once the frame is full. Each point is the BEST of
 * `kRounds` rounds, the arms interleaved within a round (contamination is one-sided, so the best
 * round is the instrument; see cpp/bench/README.md). A listing of the wrong length aborts. The
 * listing is compacted today, so a `cleared=64` row lists what its `cleared=0` twin does; it
 * becomes positional with #2092 (RFC-0035 §5.2), and the `cleared` rows then price the holes.
 *
 * The file builds on a pre-#3552 tree too, where the table was drawn under the stripe mutex.
 * Uncontended, so it prices the call and not the wait it causes. A diagnostic, not a gate.
 *
 * Usage: `bench_subscribers_read [reads]` — `reads` overrides the timed call count per round.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

#include "bench_common.hpp"
#include "libtracer/tracer.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;
using tr::view::view_t;
using table_t = tr::mem::block_array_t<view_t>;

constexpr int kRounds = 7;           /**< @brief Rounds per point; the best one is reported. */
constexpr std::size_t kCleared = 64; /**< @brief The cleared slots of a `cleared` row. */

/** @brief The heap, counting the blocks drawn: a table that outgrew its frame. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : tr::mem::block_source_t("bench-count") {}

    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        ++draws;
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        tr::mem::heap_source().release(p, bytes, align);
    }

    std::size_t draws = 0; /**< @brief Blocks drawn. */
};

/** @brief One point's fixture: a producer with @p populated live slots and @p cleared dead ones. */
struct fixture_t {
    graph_t g;           /**< @brief The graph. */
    vertex_handle_t src; /**< @brief The producer. */

    /** @brief Build the point, the cleared slots spread between the populated ones. */
    fixture_t(std::size_t populated, std::size_t cleared)
        : src(g.register_vertex(path_t("/bench/src"), role_t::STORED_VALUE)) {
        const std::size_t slots = populated + cleared;
        for (std::size_t i = 0; i < slots; ++i) {
            const path_t target("/bench/t" + std::to_string(i));
            (void)g.register_vertex(target, role_t::STORED_VALUE);
            const auto e = g.subscribe(path_t("/bench/src"), target);
            if (!e || e->slot != i) std::abort();
        }
        // Cleared only once every slot is out, or a later append would take a freed one. Slot
        // i stays iff the running share of populated slots steps at it: P of them, spread.
        for (std::size_t i = 0; i < slots; ++i)
            if ((i + 1) * populated / slots == i * populated / slots &&
                !g.unsubscribe(g.subscription_at(src, i)))
                std::abort();
    }
};

/** @brief List @p fx once into @p out; a listing of another length than @p want is a failure. */
void list(const fixture_t& fx, table_t& out, std::size_t want) {
    const auto n = fx.g.read_subscribers(fx.src, out);
    if (!n || *n != want) {
        std::fprintf(stderr, "a listing of the wrong length\n");
        std::abort();
    }
}

/** @brief Time @p reads listings, each into a fresh frame-first table; ns per read. */
double time_fresh(const fixture_t& fx, std::size_t want, std::size_t reads,
                  counting_source_t& heap) {
    const std::uint64_t t0 = bench::now_ns();
    for (std::size_t i = 0; i < reads; ++i) {
        alignas(view_t) std::array<std::byte, 8 * sizeof(view_t)> bytes;
        tr::mem::bump_source_t frame(bytes, heap);
        table_t out(frame);
        (void)out.reserve(8);
        list(fx, out, want);
    }
    return static_cast<double>(bench::now_ns() - t0) / static_cast<double>(reads);
}

/** @brief Time @p reads listings into one warm table; ns per read. */
double time_reused(const fixture_t& fx, std::size_t want, std::size_t reads,
                   counting_source_t& heap) {
    table_t out(heap);
    list(fx, out, want);
    heap.draws = 0;
    const std::uint64_t t0 = bench::now_ns();
    for (std::size_t i = 0; i < reads; ++i) list(fx, out, want);
    return static_cast<double>(bench::now_ns() - t0) / static_cast<double>(reads);
}

}  // namespace

int main(int argc, char** argv) {
    const std::size_t reads =
        argc > 1 ? std::max<std::size_t>(1, std::strtoull(argv[1], nullptr, 10)) : 100'000;
    for (const std::size_t populated : {0, 1, 4, 8, 16}) {
        for (const std::size_t cleared : {std::size_t{0}, kCleared}) {
            const fixture_t fx(populated, cleared);
            std::array<double, 2> best;
            std::array<std::size_t, 2> spills{};
            best.fill(std::numeric_limits<double>::infinity());
            for (int r = 0; r < kRounds; ++r) {
                for (std::size_t a = 0; a < best.size(); ++a) {
                    const auto timed = a == 0 ? time_fresh : time_reused;
                    counting_source_t warm;
                    (void)timed(fx, populated, reads / 10 + 1, warm);
                    counting_source_t heap;
                    best[a] = std::min(best[a], timed(fx, populated, reads, heap));
                    spills[a] = heap.draws / reads;
                }
            }
            for (std::size_t a = 0; a < best.size(); ++a)
                std::printf("RESULT %s populated=%zu cleared=%zu ns_per_read=%.1f spills=%zu\n",
                            a == 0 ? "fresh" : "reused", populated, cleared, best[a], spills[a]);
            std::fflush(stdout);
        }
    }
    return 0;
}
