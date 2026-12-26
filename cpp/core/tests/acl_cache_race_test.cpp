/**
 * @file
 * @brief ACL-cache coherence under a concurrent subtree invalidation (#880, ADR-0078).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The per-vertex effective-ACE merge is invalidated LOCK-FREE from an ancestor `:acl`
 * write (`graph_t::mark_subtree_acl_dirty` → `vertex_t::mark_acl_cache_dirty`, under only
 * `shared_lock(map_mutex_)`) while it is rebuilt under the vertex stripe lock. The
 * predecessor protocol expressed validity as a `{acl_gen, acl_cache_dirty}` PAIR whose
 * boolean the rebuilder cleared: an invalidation landing between the rebuilder's
 * generation recheck and that clear was overwritten, leaving the merge flagged CLEAN over
 * PRE-WRITE ancestor ACEs — a revoked policy still enforced, silently, until the next
 * `:acl` mutation anywhere in the chain. ADR-0078 folds validity into the counter itself
 * (odd ⇒ stale) and makes the publish a CAS, so recheck and publish are ONE atomic step.
 *
 * This is a race, so the instrument is a genuine racer, not a sequence of calls:
 *
 * - **Thread A (writer)** rewrites ONE chain ancestor's `:acl` epoch by epoch, alternating
 *   which subject its one inheritable grant names, and brackets each write with `pending`
 *   (stored BEFORE) and `committed` (stored AFTER).
 * - **Thread B (prober, the main thread)** evaluates `graph_t::read` — i.e. `acl_allows` —
 *   on a DESCENDANT that carries its own ACL, so that descendant is the BEARING vertex and
 *   its merge is invalidated only by the lock-free subtree mark, never by its own
 *   `set_acl` (which takes the very stripe lock the rebuilder holds, and so cannot
 *   interleave into the window at all).
 *
 * The claim B makes is bracketed: when `committed == pending == e` around one evaluation,
 * epoch e's write happened-before it and epoch e+1's had not begun, so the verdict MUST be
 * epoch e's. Reading a stale merge there is the defect, directly observed. A quiescent
 * re-check after the writer joins then confirms the PERSISTENCE that makes it severe.
 *
 * Two shape choices decide whether the window is reachable at all, and both are asymmetric
 * on purpose (see @ref kChainDepth and @ref kSweepSteps): the merge is made EXPENSIVE while
 * the write that invalidates it is made CHEAP, and the writer's inter-epoch delay is SWEPT.
 *
 * A third decides whether the instrument is LIVE, and it belongs to B, not to A: the run
 * ends when B has banked @ref kClaimsPerParity brackets of each parity (and A has raced at
 * least @ref kRaceEpochsMin epochs), never when a clock runs out — @ref kQuietEpochStride
 * has A hold still until B can bank one. Both counts are reached in a bounded number of turns
 * whatever the host's load, so no wall clock bounds the run (#2769): a slow host takes longer,
 * and a wedge is named by the test's own ctest deadline, not by a ceiling inside it.
 *
 * A fourth decides WHICH lost update is reachable, and it is the level A rewrites (#1043).
 * `graph_t::acl_allows`'s rebuild lambda walks the parent chain from the bearer UPWARD, so
 * that level fixes where in the walk the rewritten ACEs are read, and therefore which side of
 * the read gets all the filler work:
 *
 * - **TOP** (`/anc`, read LAST) puts the whole walk BEFORE the read, leaving the interval
 *   AFTER the publish decision — `eff_aces = std::move(merged)` — as the wide one. That is
 *   exactly the predecessor `{acl_gen, acl_cache_dirty}` protocol's lost-update window, which
 *   is the shape ADR-0078 measured (~4–5 k stale verdicts per run against it).
 * - **NEAREST** (the bearer's own parent, read FIRST) puts the filler walk, the merge release
 *   and the stripe re-acquire BETWEEN the read and the publish. That is the SHIPPED CAS's
 *   window. A lost-update mutant of the publish (`compare_exchange_strong` → an unconditional
 *   `store`) reported 0 stale on TOP in every run measured for #1043, and reddens NEAREST on
 *   every one of them — 1 089–2 575 stale per run over 10 RelWithDebInfo runs, 3 420 on the
 *   TSan/`hazard_slot_t` leg, both pinned to two cores.
 *
 * Both shapes are run, because neither subsumes the other. And because a racer's exposure is
 * still the host's to grant, @ref test_mark_inside_rebuild_defeats_the_publish pins that same
 * interleaving deterministically on `vertex_t` itself first.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/vertex.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using tr::graph::ace_t;
using tr::graph::ace_type_t;
using tr::graph::acl_right_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;
using tr::graph::vertex_t;

using tr::testing::check;
using tr::testing::make_value;

/** @brief The bytes of @p s, the opaque-token spelling this test uses for subjects. */
std::vector<std::byte> as_bytes(std::string_view s) {
    std::vector<std::byte> out(s.size());
    if (!s.empty()) std::memcpy(out.data(), s.data(), s.size());
    return out;
}

/** @brief The test resolver (ADR-0018): the caller context IS the subject token. */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller,
                                                       tr::mem::bytes_t& out, std::uint64_t&) {
    return tr::testing::subject_into(out, caller);
}

/** @brief The subject the prober presents; an EVEN epoch grants it READ, an ODD one does not. */
constexpr std::string_view kProbe = "probe";
/** @brief The subject an ODD epoch grants instead — never the prober. */
constexpr std::string_view kOther = "other";
/** @brief The bearer's own (never-rewritten) grant, which is what makes it BEARING. */
constexpr std::string_view kKeeper = "keeper";

/**
 * @brief Chain vertices between `/anc` and the bearer. Every level EXCEPT the one the writer
 *        rewrites is loaded with @ref kFillerAces inheritable ACEs.
 *
 * The asymmetry is the whole instrument. A lost update is a mark landing inside the
 * rebuilder's vulnerable interval; if the invalidating WRITE costs as much as the rebuild it
 * invalidates, the next mark always arrives long after that interval has closed and the
 * window is simply never sampled. Loading the levels the writer never touches makes the
 * rebuild expensive while the rewrite stays a single-ACE write, so consecutive marks straddle
 * the window instead of overshooting it.
 *
 * WHICH interval gets the load is decided by the rewritten level, because the walk reads the
 * chain bearer-first — see the file header's TOP / NEAREST split (#1043). The filler levels
 * always number @ref kChainDepth whichever shape runs, so the two are comparable.
 */
constexpr std::size_t kChainDepth = 4;
/** @brief Inheritable ACEs each intermediate carries — see @ref kChainDepth. */
constexpr std::size_t kFillerAces = 48;
/**
 * @brief Distinct inter-epoch delays the writer cycles through, and how far the sweep runs
 *        (in units of one measured invalidate-plus-rebuild cycle).
 *
 * The writer does NOT delay by a constant. The mark that gets lost has to land inside a
 * publish sitting at a roughly fixed offset after the PREVIOUS mark, so a constant period
 * either always misses that offset or always hits it — and which one is an accident of the
 * host, not a property of the protocol. Sweeping walks the next mark's phase across the
 * whole rebuild, so one run covers the window instead of sampling a single point of it. The
 * long end of the sweep also yields quiescent brackets (`committed == pending`) in which the
 * prober's verdict becomes a claim — plentifully on an unloaded build, and not at all on a
 * loaded one, which is why brackets are not left to it (see @ref kQuietEpochStride).
 */
constexpr std::uint32_t kSweepSteps = 96;
/** @brief Cycles the sweep spans — see @ref kSweepSteps. */
constexpr std::uint32_t kSweepCycles = 2;
/** @brief Sequential invalidate-then-evaluate cycles timed to size the sweep. */
constexpr int kCalibrationCycles = 32;
/** @brief Spin iterations timed to convert the measured cycle into spin units. */
constexpr std::uint32_t kSpinCalibration = 200000;
/**
 * @brief Bracketed claims of EACH parity the prober must bank before the writer stops.
 *
 * This is the run's TERMINATION condition, not a threshold checked afterwards, and that is
 * the whole point (#1036). A wall-clock writer budget adapts the WRITER to the host and
 * leaves the PROBER to luck: on the loaded runner that produced #1036 the writer got its
 * full 4000 epochs while the prober ran 35 probes and bracketed NONE of them, because the
 * writer's longest idle (the sweep's long end, ~2 cycles) was orders of magnitude shorter
 * than one contended walk. Counting writer epochs cannot fix that — the thing being counted
 * is prober brackets. So the prober counts them, and the writer runs until it has enough:
 * a fast host finishes early, a slow one takes longer, and neither can finish vacuous.
 */
constexpr std::uint64_t kClaimsPerParity = 8;
/**
 * @brief Epochs the writer races through between two RENDEZVOUS windows.
 *
 * A bracket cannot be waited for from the prober's side alone: it exists only when the
 * writer happens to be idle across a whole walk. So the writer manufactures one every
 * @ref kQuietEpochStride epochs — it stops writing, holds the graph at that epoch, and does
 * not resume until the prober has completed one evaluation entirely inside the window. What
 * the claim asserts is unchanged (a verdict observed while `committed == pending == e` MUST
 * be epoch e's); only its EXISTENCE stops being an accident of the host. Natural brackets
 * off the sweep's long end still count and, on an unloaded build, still dominate.
 *
 * ODD on purpose: the parked epoch's parity then alternates window to window, so the two
 * halves of @ref kClaimsPerParity both fill even when not one natural bracket occurs.
 */
constexpr std::uint32_t kQuietEpochStride = 127;
/**
 * @brief Racing epochs the writer must complete regardless of how fast the claims arrive.
 *
 * The claims quota proves the instrument is LIVE; it does not buy exposure. On an unloaded
 * release build the prober banks its quota within a few dozen epochs, which would leave the
 * detector a fraction of the invalidations that catch #880 (ADR-0078 measured ~4–5 k stale
 * verdicts per run against the predecessor protocol). Racing epochs, not seconds, are what
 * the exposure scales with, so the floor is denominated in epochs — and set at the epoch
 * CEILING the wall-clock budget it replaces used to reach, so no run races less than before.
 */
constexpr std::uint32_t kRaceEpochsMin = 4096;
/** @brief True iff epoch @p e's ancestor ACL grants @ref kProbe the READ right. */
constexpr bool grants_probe(std::uint32_t e) { return (e % 2) == 0; }

/** @brief Busy-spin for @p n units — a sub-microsecond delay a sleep cannot express. */
void spin(std::uint32_t n) {
    volatile std::uint32_t sink = 0;
    for (std::uint32_t i = 0; i < n; ++i) sink = sink + i;
}

/** @brief One ALLOW ACE granting @p subject the @p right, inheritable per @p inherit. */
ace_t grant(std::string_view subject, acl_right_t right, bool inherit) {
    return ace_t{.type = ace_type_t::ALLOW,
                 .flags = inherit ? tr::graph::kAceInherit : std::uint8_t{0},
                 .subject = tr::graph::subject_of(subject),
                 .access_mask = static_cast<std::uint32_t>(right),
                 .expires_ns = 0};
}

/**
 * @brief `/anc` followed by @p depth intermediate segments (`/anc/m0/m1/…`) — also how a
 *        chain LEVEL is spelled: 0 is `/anc` (read LAST by the rebuild's upward walk) and
 *        @ref kChainDepth is the bearer's own parent (read FIRST).
 */
std::string chain_path(std::size_t depth) {
    std::string p = "/anc";
    for (std::size_t i = 0; i < depth; ++i) {
        p += "/m";
        p += static_cast<char>('0' + static_cast<char>(i));
    }
    return p;
}

/** @brief @ref kFillerAces inheritable ACEs naming subjects no caller ever presents. */
std::vector<std::byte> filler_acl(std::size_t level) {
    // An ACE views its subject (#2287), so the names outlive the ACEs until they are encoded.
    std::array<std::array<char, 24>, kFillerAces> names{};
    std::vector<ace_t> aces;
    aces.reserve(kFillerAces);
    for (std::size_t i = 0; i < kFillerAces; ++i) {
        const int n = std::snprintf(names[i].data(), names[i].size(), "filler-%zu-%02zu", level, i);
        aces.push_back(grant(std::string_view(names[i].data(), static_cast<std::size_t>(n)),
                             acl_right_t::READ, true));
    }
    return tr::graph::encode_acl(aces);
}

/**
 * @brief The rewritten ancestor's `:acl` for @p epoch: ONE inheritable READ grant, naming
 *        @ref kProbe on an EVEN epoch and @ref kOther on an ODD one.
 */
std::vector<std::byte> ancestor_acl(std::uint32_t epoch) {
    const std::vector<ace_t> one = {
        grant(grants_probe(epoch) ? kProbe : kOther, acl_right_t::READ, true)};
    return tr::graph::encode_acl(one);
}

/** @brief Nanoseconds since @p start on the steady clock. */
std::int64_t ns_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                start)
        .count();
}

/**
 * @brief CPU time this thread has run, in nanoseconds.
 *
 * The calibration's clock, not the steady one (#2769). On a loaded host a wall-clock sample
 * counts every preemption: the 32-cycle sample spans many, the short spin sample often none,
 * so the ratio came out tens of times too large, the writer's swept delay grew with the load,
 * and then ran at the load's share of a CPU. CPU time counts only the work, so the delay is
 * the same number of cycles on a loaded host as on an idle one.
 */
std::int64_t thread_cpu_ns() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (static_cast<std::int64_t>(ts.tv_sec) * 1000000000) + ts.tv_nsec;
}

/** @brief What one invalidate-plus-rebuild-plus-evaluate cycle costs on THIS build. */
struct calibration_t {
    std::int64_t cycle_ns = 1;     /**< @brief CPU time of one cycle. */
    std::uint32_t cycle_spins = 1; /**< @brief @ref spin units that take about as long. */
};

/**
 * @brief Time one cycle single-threaded, before the racer starts.
 *
 * Times the cycle, times @ref spin (both in this thread's CPU time, see
 * @ref thread_cpu_ns), and returns both, so the writer's swept delay is
 * expressed in CYCLES instead of in a spin count that only means something on one host and
 * one instrumentation level. A TSan build evaluates two orders of magnitude slower than a
 * release one; the first draft of this test hard-coded the delay and completed FIVE probes
 * under TSan, every guard vacuous.
 */
calibration_t calibrate(graph_t& g, vertex_handle_t bearer, std::string_view rewritten_acl,
                        std::span<const std::byte> acl_a, std::span<const std::byte> acl_b) {
    const std::int64_t cycle_start = thread_cpu_ns();
    for (int i = 0; i < kCalibrationCycles; ++i) {
        (void)g.write(path_t(rewritten_acl), make_value((i % 2) == 0 ? acl_a : acl_b));
        (void)g.read(bearer, kProbe);
    }
    const std::int64_t cycle_ns =
        std::max<std::int64_t>(1, (thread_cpu_ns() - cycle_start) / kCalibrationCycles);
    const std::int64_t spin_start = thread_cpu_ns();
    spin(kSpinCalibration);
    const std::int64_t spin_ns = std::max<std::int64_t>(1, thread_cpu_ns() - spin_start);
    return calibration_t{.cycle_ns = cycle_ns,
                         .cycle_spins = static_cast<std::uint32_t>(
                             std::max<std::int64_t>(1, (cycle_ns * kSpinCalibration) / spin_ns))};
}

/** @brief The subject the LAST ACE of @p merged names (the one the rebuild appended after the
 *         bearer's own), or empty when there is none. */
std::vector<std::byte> merged_subject(std::span<const ace_t> merged) {
    if (merged.empty()) return {};
    return {merged.back().subject.begin(), merged.back().subject.end()};
}

/**
 * @brief An invalidation landing INSIDE the rebuild is never lost — the ADR-0078 publish CAS
 *        itself, pinned rather than sampled (#1043).
 *
 * The racer below leaves that interleaving to the host, and against the SHIPPED encoding it
 * is narrow: the vulnerable interval runs from the rebuild's read of the rewritten ancestor's
 * ACEs to its publish, so a lost-update mutant of the CAS (an unconditional `store`) went
 * undetected across 39 293 bracketed claims until the chain shape was fixed. Here the order
 * is not hoped for. `vertex_t::with_effective_aces` takes the rebuild as a CALLABLE and runs
 * it with the stripe lock RELEASED, and `mark_acl_cache_dirty` is lock-free and takes no
 * vertex lock — so firing the mark from inside the rebuild reproduces exactly what a
 * concurrent `:acl` write's subtree mark does to the protocol. Thread identity is not part of
 * that protocol; only the ORDER is, and this fixes it, which is what makes the guard hold on
 * a loaded CI host too.
 *
 * The rebuild answers a PRE-mark merge the first time and the POST-mark one after, so the
 * published merge names which side of the mark it was built on. Correct: the publish CAS
 * fails, the loop re-runs the rebuild, and the merge evaluated is the post-mark one. Under an
 * unconditional store the pre-mark merge is stamped CURRENT, the mark is lost, and nothing
 * later re-raises it — so the stale merge is served forever, which the follow-up call checks.
 */
void test_mark_inside_rebuild_defeats_the_publish() {
    std::printf("an invalidation inside the rebuild defeats the publish (ADR-0078, #1043):\n");
    static const std::vector<std::byte> name = as_bytes("bearer");  // outlives v (#2672)
    vertex_t v{role_t::STORED_VALUE, name, {}};
    // Allocates the extension block and leaves the counter ODD, so the next gated evaluation
    // rebuilds — the state a first-ever `acl_allows` on a freshly written vertex is in.
    const ace_t keeper[] = {grant(kKeeper, acl_right_t::WRITE, false)};
    (void)v.set_acl(keeper, tr::mem::table_source());

    const std::vector<ace_t> pre_mark = {grant(kOther, acl_right_t::READ, true)};
    const std::vector<ace_t> post_mark = {grant(kProbe, acl_right_t::READ, true)};

    int rebuilds = 0;
    int rebuilds_at_mark = 0;
    std::vector<std::byte> published;
    (void)v.with_effective_aces(
        tr::mem::table_source(),
        [&](tr::graph::ace_table_t& merged) {
            if (rebuilds++ != 0) return merged.append(post_mark);
            // The ancestor ACEs this walk read are now one `:acl` write out of date, and the
            // mark that write fans out lands HERE — after the read, before the publish.
            rebuilds_at_mark = rebuilds;
            v.mark_acl_cache_dirty();
            return merged.append(pre_mark);
        },
        [&](std::span<const ace_t> merged) {
            published = merged_subject(merged);
            return 0;
        });

    check(rebuilds > rebuilds_at_mark,
          "the rebuild re-ran after an invalidation landed inside it (the publish CAS failed)");
    check(published == as_bytes(kProbe),
          "the merge evaluated is the one built AFTER that invalidation, not the pre-mark one");

    // Persistence — the severe half, and the same claim the racer's post-join check makes: a
    // lost mark leaves the counter EVEN over a pre-mark merge and nothing re-raises it.
    std::vector<std::byte> served;
    int later_rebuilds = 0;
    (void)v.with_effective_aces(
        tr::mem::table_source(),
        [&](tr::graph::ace_table_t& merged) {
            ++later_rebuilds;
            return merged.append(post_mark);
        },
        [&](std::span<const ace_t> merged) {
            served = merged_subject(merged);
            return 0;
        });
    check(served == as_bytes(kProbe),
          "a later evaluation still sees the post-mark merge (no lost mark pinned it stale)");
    check(later_rebuilds == 0, "and answers it from the cache — the publish stamped it current");
}

/**
 * @brief A CURRENT merge is evaluated with no lock (#3281), asserted rather than inspected.
 *
 * A second thread holds this vertex's stripe mutex across the whole evaluation. A verb that
 * still took the lock on the current-merge path would block on it, and the holder releases
 * only once the evaluation has returned, so that regression is a hang the test's ctest
 * deadline names. The holder's release then lets the stale case below take the lock normally.
 */
void test_current_merge_takes_no_lock() {
    std::printf("a current merge is evaluated with no lock (#3281):\n");
    static const std::vector<std::byte> name = as_bytes("lockless");  // outlives v (#2672)
    vertex_t v{role_t::STORED_VALUE, name, {}};
    const ace_t keeper[] = {grant(kKeeper, acl_right_t::WRITE, false)};
    (void)v.set_acl(keeper, tr::mem::table_source());
    const std::vector<ace_t> inherited = {grant(kProbe, acl_right_t::READ, true)};
    int rebuilds = 0;
    const auto rebuild = [&](tr::graph::ace_table_t& merged) {
        ++rebuilds;
        return merged.append(inherited);
    };
    const auto last_subject = [](std::span<const ace_t> merged) { return merged_subject(merged); };
    (void)v.with_effective_aces(tr::mem::table_source(), rebuild, last_subject);  // builds it

    std::atomic<int> phase{0};  // 1: the holder has the lock; 2: the evaluation returned
    std::thread holder([&] {
        auto& m = tr::graph::vertex_stripe_of(&v).m;
        m.lock();
        phase.store(1, std::memory_order_release);
        while (phase.load(std::memory_order_acquire) != 2) std::this_thread::yield();
        m.unlock();
    });
    while (phase.load(std::memory_order_acquire) != 1) std::this_thread::yield();
    const auto served = v.with_effective_aces(tr::mem::table_source(), rebuild, last_subject);
    phase.store(2, std::memory_order_release);
    holder.join();
    check(served.has_value() && *served == as_bytes(kProbe),
          "the evaluation returned the cached merge while another thread held the stripe lock");
    check(rebuilds == 1, "and answered it from the cache, with no rebuild");
}

/** @brief Every draw counted by size, then served by the process root. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : tr::mem::block_source_t("counting") {}
    [[nodiscard]] void* try_alloc(std::size_t n, std::size_t a) noexcept override {
        ++live;
        merge_draws += std::size_t{n == sizeof(tr::graph::acl_merge_t)};
        return tr::mem::default_root().try_alloc(n, a);
    }
    void release(void* p, std::size_t n, std::size_t a) noexcept override {
        --live;
        tr::mem::default_root().release(p, n, a);
    }
    std::ptrdiff_t live = 0;     /**< @brief Blocks drawn and not yet released. */
    std::size_t merge_draws = 0; /**< @brief Draws the size of one published merge. */
};

/**
 * @brief The published merge is drawn from the graph's injected source, never the platform
 *        heap, and every merge a rebuild displaces goes back to it (#3281).
 */
void test_merge_block_draws_from_the_injected_source() {
    std::printf("the merge block is drawn from the graph's injected source (#3281):\n");
    counting_source_t src;
    {
        graph_t g(src);
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
        (void)g.register_vertex(path_t("/anc"), role_t::STORED_VALUE);
        const vertex_handle_t bearer =
            g.register_vertex(path_t("/anc/bearer"), role_t::STORED_VALUE);
        const std::vector<ace_t> own = {grant(kKeeper, acl_right_t::WRITE, false)};
        (void)g.write(path_t("/anc/bearer:acl"), make_value(tr::graph::encode_acl(own)));
        (void)g.write(path_t("/anc:acl"), make_value(ancestor_acl(0)));  // both states exist
        const std::size_t before = src.merge_draws;
        (void)g.read(bearer, kProbe);  // the first gate builds and publishes the merge
        check(src.merge_draws == before + 1, "the first gate drew one merge block from it");
        // Each rewrite displaces the published merge, and each rebuild runs inside a router
        // frame bracket, as one reached from an inbound frame does. The displaced merge must
        // be freed at once all the same: the live count never climbs past its first level.
        std::ptrdiff_t first = 0;
        bool bounded = true;
        for (std::uint32_t e = 1; e <= 8; ++e) {
            (void)g.write(path_t("/anc:acl"), make_value(ancestor_acl(e)));
            {
                const tr::graph::detail_qsbr::frame_scope_t frame;
                (void)g.read(bearer, kProbe);
            }
            if (e == 1) first = src.live;
            bounded &= src.live <= first;
        }
        check(src.merge_draws == before + 9, "and one per rebuild after that");
        check(bounded, "a rebuild inside a QSBR bracket frees the merge it displaced at once");
    }
    check(src.live == 0, "every block, displaced merges included, went back to it");
}

/**
 * @brief A merge another thread is evaluating when a rebuild displaces it survives that
 *        rebuild, and the next gate on the vertex frees it (#3281).
 *
 * The other thread parks INSIDE `eval`, under its pin, while this one invalidates and
 * rebuilds. The displaced merge must not be freed under it (ASan names that) and must not
 * outlive the next gate either: the live count returns to its level before the rebuild.
 */
void test_pinned_merge_is_freed_by_the_next_gate() {
    std::printf("a merge pinned across its displacement is freed by the next gate (#3281):\n");
    counting_source_t src;
    static const std::vector<std::byte> name = as_bytes("pinned");  // outlives v (#2672)
    vertex_t v{role_t::STORED_VALUE, name, {}};
    const ace_t keeper[] = {grant(kKeeper, acl_right_t::WRITE, false)};
    (void)v.set_acl(keeper, src);
    const std::vector<ace_t> inherited = {grant(kProbe, acl_right_t::READ, true)};
    const auto rebuild = [&](tr::graph::ace_table_t& merged) { return merged.append(inherited); };
    const auto subject = [](std::span<const ace_t> merged) { return merged_subject(merged); };
    (void)v.with_effective_aces(src, rebuild, subject);  // builds the first merge
    const std::ptrdiff_t steady = src.live;

    std::atomic<int> phase{0};  // 1: the reader is inside eval; 2: the rebuild is done
    std::vector<std::byte> seen;
    std::thread reader([&] {
        (void)v.with_effective_aces(src, rebuild, [&](std::span<const ace_t> merged) {
            phase.store(1, std::memory_order_release);
            while (phase.load(std::memory_order_acquire) != 2) std::this_thread::yield();
            seen = merged_subject(merged);  // still readable: the rebuild kept it
            return 0;
        });
    });
    while (phase.load(std::memory_order_acquire) != 1) std::this_thread::yield();
    v.mark_acl_cache_dirty();
    (void)v.with_effective_aces(src, rebuild, subject);  // rebuilds and displaces the pinned one
    const std::ptrdiff_t during = src.live;
    phase.store(2, std::memory_order_release);
    reader.join();
    check(during > steady, "the rebuild kept the merge the other thread had pinned");
    check(seen == as_bytes(kProbe), "which that thread read whole after the rebuild");
    (void)v.with_effective_aces(src, rebuild, subject);  // the next gate finds it unpinned
    check(src.live == steady, "and the next gate freed it: one merge per vertex again");
}

/** @brief Gates that found this thread's edge-pin cell already announced, and gates seen. */
std::atomic<std::uint64_t> g_pinned_at_gate{0};
std::atomic<std::uint64_t> g_gates_seen{0};

/**
 * @brief The test resolver, plus a check that this thread's edge-pin cell is EMPTY when the
 *        gate is entered. The resolver runs inside the gate, before the gate takes its own pin,
 *        so a cell still announced here is a pin the caller leaked into the gate. A plain load,
 *        so it holds with `NDEBUG` set, where `pin_t`'s own assertion compiles out.
 */
std::expected<void, tr::wire::err_t> subject_checking_pin(void*, std::string_view caller,
                                                          tr::mem::bytes_t& out, std::uint64_t&) {
    const std::size_t cell = tr::graph::detail_ep::index();
    if (cell != tr::graph::detail_ep::kNoIndex &&
        tr::graph::detail_ep::registry().cells[cell].pinned.load(std::memory_order_relaxed) !=
            nullptr)
        g_pinned_at_gate.fetch_add(1, std::memory_order_relaxed);
    g_gates_seen.fetch_add(1, std::memory_order_relaxed);
    return tr::testing::subject_into(out, caller);
}

/**
 * @brief A fan-out delivering to a local target that bears its own `:acl` takes the edge pin
 *        and the gate's pin on ONE thread, in sequence, while an ancestor `:acl` writer forces
 *        rebuilds of the target's merge (#3281).
 *
 * The sequence is `snapshot_edges` (pin, copy-out, release) → `dispatch_edge_target` → the
 * WRITE gate on the target (`with_effective_aces`: pin, eval, release). The pin does not
 * nest, so the gate must find the cell empty; the resolver checks that at every gate entry.
 * The ASan and TSan legs check the rest: a merge or an edge array freed under either pin is a
 * use-after-free there.
 */
void test_fan_out_gate_after_edge_pin() {
    std::printf("fan-out: edge pin, then the target's gate pin, under rebuilds (#3281):\n");
    {
        // The instrument is live: with this thread's pin held, the resolver counts it.
        int target = 0;
        const std::atomic<int*> published{&target};
        tr::graph::detail_ep::pin_t pin;
        if (pin.valid()) {
            (void)pin.acquire(published);
            tr::mem::bytes_t token(tr::mem::table_source());
            std::uint64_t now = 0;
            (void)subject_checking_pin(nullptr, "peer", token, now);
            check(g_pinned_at_gate.exchange(0) == 1, "the resolver sees a held pin when one is");
        }
    }
    constexpr std::uint32_t kEpochs = 1024;
    constexpr std::uint32_t kPublishesMin = 4096;
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_checking_pin, nullptr});
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/anc"), role_t::STORED_VALUE);
    const vertex_handle_t sink = g.register_vertex(path_t("/anc/sink"), role_t::STORED_VALUE);
    const std::vector<ace_t> src_acl = {grant("peer", acl_right_t::READ, false)};
    (void)g.write(path_t("/src:acl"), make_value(tr::graph::encode_acl(src_acl)));
    const std::vector<ace_t> sink_acl = {grant("peer", acl_right_t::WRITE, false)};
    (void)g.write(path_t("/anc/sink:acl"), make_value(tr::graph::encode_acl(sink_acl)));
    std::vector<std::byte> sub;
    tr::wire::emit_tlv(sub, tr::wire::type_t::SUBSCRIBER, tr::wire::opt_t{.pl = true},
                       tr::testing::b_path({"anc", "sink"}));
    const auto field = path_t::parse("/src:subscribers[]");
    check(g.write(src, field->field(), make_value(sub), "peer").has_value(),
          "peer wires /src to the local target /anc/sink, which bears its own :acl");

    std::vector<std::byte> datum;
    const std::byte payload[1] = {std::byte{9}};
    tr::wire::emit_tlv(datum, tr::wire::type_t::VALUE, tr::wire::opt_t{}, payload);
    const std::vector<std::byte> even_acl = ancestor_acl(0);
    const std::vector<std::byte> odd_acl = ancestor_acl(1);
    const std::uint64_t gates_before = g_gates_seen.load();
    std::atomic<std::uint32_t> written{0};
    std::thread writer([&] {
        for (std::uint32_t e = 1; e <= kEpochs; ++e) {
            (void)g.write(path_t("/anc:acl"), make_value(grants_probe(e) ? even_acl : odd_acl));
            written.store(e, std::memory_order_release);
        }
    });
    std::uint32_t publishes = 0;
    while (written.load(std::memory_order_acquire) < kEpochs || publishes < kPublishesMin) {
        (void)g.write(src, make_value(datum));  // the owner's write fans out to the sink
        ++publishes;
    }
    writer.join();
    const std::uint64_t gates = g_gates_seen.load() - gates_before;
    std::printf("  %u publishes, %llu target gates under %u ancestor rewrites\n", publishes,
                static_cast<unsigned long long>(gates), kEpochs);
    check(gates >= publishes, "every publish reached the target's WRITE gate");
    check(g_pinned_at_gate.load() == 0, "no gate was entered with the thread's edge pin held");
    check(g.read(sink).has_value(), "and the deliveries landed on the target");
}

/**
 * @brief Readers evaluate a bearer's merge while rebuilds replace it and an ancestor `:acl`
 *        writer invalidates it (#3281) — the reclamation half of the lock-free read.
 *
 * Every reader may trigger a rebuild, and every rebuild displaces the merge the other readers
 * may be evaluating with no lock. The ASan and TSan legs are the instrument: a merge freed under
 * a reader is a use-after-free there. The run ends on counts, never a clock (#2769), and the
 * quiescent read after the join checks that the final merge is the final epoch's.
 */
void test_readers_vs_rebuild_and_acl_write() {
    std::printf("lock-free readers vs rebuild vs ancestor :acl write (#3281):\n");
    constexpr int kReaders = 3;
    constexpr std::uint32_t kEpochs = 2048;
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    (void)g.register_vertex(path_t("/anc"), role_t::STORED_VALUE);
    const vertex_handle_t bearer = g.register_vertex(path_t("/anc/bearer"), role_t::STORED_VALUE);
    std::vector<std::byte> datum;
    const std::byte payload[1] = {std::byte{7}};
    tr::wire::emit_tlv(datum, tr::wire::type_t::VALUE, tr::wire::opt_t{}, payload);
    (void)g.write(bearer, make_value(datum));
    const std::vector<ace_t> own = {grant(kKeeper, acl_right_t::WRITE, false)};
    (void)g.write(path_t("/anc/bearer:acl"), make_value(tr::graph::encode_acl(own)));
    const std::vector<std::byte> even_acl = ancestor_acl(0);
    const std::vector<std::byte> odd_acl = ancestor_acl(1);

    std::atomic<std::uint32_t> written{0};
    std::atomic<int> started{0};
    std::atomic<std::uint64_t> reads{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < kReaders; ++r)
        readers.emplace_back([&] {
            started.fetch_add(1, std::memory_order_acq_rel);
            std::uint64_t n = 0;
            while (written.load(std::memory_order_acquire) < kEpochs) {
                (void)g.read(bearer, kProbe);
                ++n;
            }
            reads.fetch_add(n, std::memory_order_relaxed);
        });
    while (started.load(std::memory_order_acquire) != kReaders) std::this_thread::yield();
    for (std::uint32_t e = 1; e <= kEpochs; ++e) {
        (void)g.write(path_t("/anc:acl"), make_value(grants_probe(e) ? even_acl : odd_acl));
        written.store(e, std::memory_order_release);
    }
    for (std::thread& t : readers) t.join();
    std::printf("  %u epochs, %llu concurrent gated reads\n", kEpochs,
                static_cast<unsigned long long>(reads.load()));
    check(reads.load() != 0, "the readers ran while the writer raced them");
    check(g.read(bearer, kProbe).has_value() == grants_probe(kEpochs),
          "the merge is the final epoch's once the writer is gone");
}

/**
 * @brief One thread rewrites the chain vertex at @p rewritten_level; another evaluates a
 *        descendant's gate.
 *
 * Fails on either signature of #880: a stale verdict observed inside a quiescent bracket,
 * or — the severe form — a stale verdict that SURVIVES the writer, which is what a lost
 * invalidation produces (nothing later re-raises the flag the rebuilder cleared).
 *
 * @param rewritten_level Chain level the writer rewrites (0 = `/anc`, @ref kChainDepth = the
 *                        bearer's own parent) — the TOP / NEAREST choice the file header
 *                        explains. Every OTHER level carries the filler load.
 * @param shape           What to call that choice in the run's output.
 */
void test_ancestor_rewrite_vs_descendant_eval(std::size_t rewritten_level, std::string_view shape) {
    std::printf(
        "ACL cache vs lock-free subtree invalidation, %.*s ancestor rewritten"
        " (#880, ADR-0078, #1043):\n",
        static_cast<int>(shape.size()), shape.data());
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    (void)g.register_vertex(path_t("/anc"), role_t::STORED_VALUE);
    for (std::size_t d = 1; d <= kChainDepth; ++d)
        (void)g.register_vertex(path_t(chain_path(d)), role_t::STORED_VALUE);
    const std::string bearer_path = chain_path(kChainDepth) + "/bearer";
    const vertex_handle_t bearer = g.register_vertex(path_t(bearer_path), role_t::STORED_VALUE);

    // A value so an ALLOWED read is distinguishable from a denied one by `has_value` alone.
    std::vector<std::byte> datum;
    const std::byte payload[1] = {std::byte{7}};
    tr::wire::emit_tlv(datum, tr::wire::type_t::VALUE, tr::wire::opt_t{}, payload);
    (void)g.write(bearer, make_value(datum));

    // Every level except the rewritten one carries the static load — never rewritten, so it
    // costs the WRITER nothing and the rebuilder everything.
    for (std::size_t d = 0; d <= kChainDepth; ++d)
        if (d != rewritten_level)
            (void)g.write(path_t(chain_path(d) + ":acl"), make_value(filler_acl(d)));

    // The bearer's OWN, never-rewritten ACL. It is load-bearing for the instrument: with it,
    // the bearing vertex IS the descendant, so the only thing that invalidates the merge
    // under test is the lock-free mark fanned out from the top ancestor's write.
    const std::vector<ace_t> own = {grant(kKeeper, acl_right_t::WRITE, false)};
    (void)g.write(path_t(bearer_path + ":acl"), make_value(tr::graph::encode_acl(own)));

    const std::vector<std::byte> even_acl = ancestor_acl(0);
    const std::vector<std::byte> odd_acl = ancestor_acl(1);
    const std::string rewritten_acl = chain_path(rewritten_level) + ":acl";

    // The sweep's step is derived from one timed cycle; the RUN LENGTH is derived from the
    // prober (kClaimsPerParity) and the exposure floor (kRaceEpochsMin), never from a clock.
    const calibration_t cal = calibrate(g, bearer, rewritten_acl, even_acl, odd_acl);
    const std::uint32_t step_spins = (cal.cycle_spins * kSweepCycles) / kSweepSteps + 1;

    std::atomic<std::uint32_t> pending{0};      // epoch whose write may be IN FLIGHT
    std::atomic<std::uint32_t> committed{0};    // epoch whose write has fully landed
    std::atomic<std::uint32_t> quiet_epoch{0};  // epoch the writer is HELD at (0 ⇒ racing)
    std::atomic<std::uint32_t> quiet_ack{0};    // newest held epoch the prober bracketed
    std::atomic<bool> prober_done{false};       // quota banked and the epoch floor reached
    std::thread writer([&] {
        for (std::uint32_t e = 1; !prober_done.load(std::memory_order_acquire); ++e) {
            pending.store(e, std::memory_order_release);
            (void)g.write(path_t(rewritten_acl), make_value(grants_probe(e) ? even_acl : odd_acl));
            committed.store(e, std::memory_order_release);
            if ((e % kQuietEpochStride) == 0) {
                // Rendezvous (see kQuietEpochStride): hold epoch e until the prober has run a
                // whole evaluation inside the window. Every evaluation that STARTS here is
                // bracketed by construction, since pending cannot advance while we wait.
                quiet_epoch.store(e, std::memory_order_release);
                while (quiet_ack.load(std::memory_order_acquire) < e &&
                       !prober_done.load(std::memory_order_acquire))
                    std::this_thread::yield();
                quiet_epoch.store(0, std::memory_order_release);
            }
            spin((e % kSweepSteps) * step_spins);
        }
    });

    std::uint64_t probes = 0;  // evaluations run
    std::uint64_t claims = 0;  // evaluations inside a quiescent bracket
    std::uint64_t granted_claims = 0;
    std::uint64_t denied_claims = 0;
    std::uint64_t stale_hits = 0;
    std::uint32_t first_stale_epoch = 0;
    const auto race_start = std::chrono::steady_clock::now();
    while (granted_claims < kClaimsPerParity || denied_claims < kClaimsPerParity ||
           committed.load(std::memory_order_acquire) < kRaceEpochsMin) {
        const std::uint32_t before = committed.load(std::memory_order_acquire);
        if (before == 0) continue;  // no epoch has landed yet
        const bool allowed = g.read(bearer, kProbe).has_value();
        const std::uint32_t after = pending.load(std::memory_order_acquire);
        ++probes;
        // Unbracketed: a write was in flight across the evaluation, so BOTH verdicts are
        // legal and nothing is claimed.
        if (before != after) continue;
        ++claims;
        (allowed ? granted_claims : denied_claims)++;
        if (allowed != grants_probe(before)) {
            if (stale_hits == 0) first_stale_epoch = before;
            ++stale_hits;
        }
        // This evaluation ran entirely inside a held window, so release its writer.
        if (quiet_epoch.load(std::memory_order_acquire) == before)
            quiet_ack.store(before, std::memory_order_release);
    }
    const std::int64_t race_ms = ns_since(race_start) / 1000000;
    prober_done.store(true, std::memory_order_release);
    writer.join();

    // Quiescent: nothing is in flight, so the merge must be the last epoch's, full stop.
    const std::uint32_t final_epoch = committed.load(std::memory_order_acquire);
    const bool final_allowed = g.read(bearer, kProbe).has_value();

    std::printf(
        "  %u epochs in %lld ms @ %lld ns/cycle: %llu probes, %llu bracketed claims "
        "(%llu grant / %llu deny), %llu stale\n",
        final_epoch, static_cast<long long>(race_ms), static_cast<long long>(cal.cycle_ns),
        static_cast<unsigned long long>(probes), static_cast<unsigned long long>(claims),
        static_cast<unsigned long long>(granted_claims),
        static_cast<unsigned long long>(denied_claims),
        static_cast<unsigned long long>(stale_hits));
    if (stale_hits != 0)
        std::printf("  first stale verdict at epoch %u (expected %s, got %s)\n", first_stale_epoch,
                    grants_probe(first_stale_epoch) ? "ALLOW" : "DENY",
                    grants_probe(first_stale_epoch) ? "DENY" : "ALLOW");

    // Instrument liveness first. The loop above leaves only on the quota, so this restates
    // its exit condition; it stays so a future early exit cannot pass vacuously.
    char quota_msg[128];
    std::snprintf(quota_msg, sizeof(quota_msg),
                  "the prober banked %llu bracketed claims of EACH parity (instrument is live)",
                  static_cast<unsigned long long>(kClaimsPerParity));
    check(granted_claims >= kClaimsPerParity && denied_claims >= kClaimsPerParity, quota_msg);
    check(stale_hits == 0,
          "no evaluation saw a pre-write ancestor merge inside a quiescent bracket");
    check(final_allowed == grants_probe(final_epoch),
          "the merge is the final epoch's once the writer is gone (no cache pinned stale)");
}

}  // namespace

int main() {
    test_mark_inside_rebuild_defeats_the_publish();
    test_current_merge_takes_no_lock();
    test_merge_block_draws_from_the_injected_source();
    test_pinned_merge_is_freed_by_the_next_gate();
    test_fan_out_gate_after_edge_pin();
    test_readers_vs_rebuild_and_acl_write();
    // Both shapes, because neither subsumes the other — see the file header. TOP is the one
    // ADR-0078 measured against the predecessor protocol; NEAREST is the one that reaches the
    // shipped CAS's window (#1043).
    test_ancestor_rewrite_vs_descendant_eval(0, "TOP");
    test_ancestor_rewrite_vs_descendant_eval(kChainDepth, "NEAREST");
    return tr::testing::summary("acl_cache_race");
}
