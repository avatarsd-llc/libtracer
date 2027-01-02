/**
 * @file
 * @brief #3284: what one acknowledged field WRITE costs the terminus, request in and
 *        acknowledgement out, so `op_resolver_t::resolve` can be split by phase.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The node is a `graph_t` behind a `fwd_router_t` with one link attached, as in
 * `bench_write_spelling`. The link hands each request up whole through its delivery slot (one
 * link, so the router takes the contiguous terminus: `wire::decode_into`, then
 * `op_resolver_t::resolve`) and swallows the acknowledgement the router sends back.
 *
 * The target is `/dev/ctl`, a stored value that declares one read-write application field,
 * `kp`. Five arms, all with `dst` spelled as the canonical path:
 *
 *  - `field`       — `WRITE /dev/ctl :settings.app.kp`, acknowledged (`src = client/q1`);
 *  - `value`       — `WRITE /dev/ctl`, acknowledged: the same request with no selector, the
 *                    control that prices what the field path adds;
 *  - `field-noack` — the `field` request with an empty `src`: no acknowledgement is built or
 *                    sent, so the difference to `field` is the reply's whole cost;
 *  - `field-peer`  — the `field` request over a session server's link, which names each
 *                    frame's writer, so the terminus derives a per-writer ACL subject;
 *  - `field-read`  — `READ /dev/ctl :settings.app.kp` with the same `src`, `kp` holding the
 *                    point's payload: request in, the RESULT carrying the field's value out.
 *
 * With no arguments it times every arm at 64 B, 1 KiB, 4 KiB and 16 KiB and prints one RESULT
 * row per point plus a `NOTE` with the retired instructions per write (`instr_count.hpp`; zero
 * where the host refuses the counter). Read those rows best-of-rounds (`best_of_rounds.py`),
 * never a median of rounds. Every point is checked outside its timed window: one request must
 * produce exactly one RESULT acknowledgement (none for `field-noack`), else a `WARN` line says
 * the point is not the one it names.
 *
 * `bench_field_write <arm>` times that arm alone at the four sizes (the form an A/B of one arm
 * runs). `bench_field_write <arm> <bytes> <writes>` runs one point only: the warm-up, the check,
 * then exactly @p writes requests inside `measured_writes`, and nothing else. That is the form
 * `run_resolve_profile.sh` runs under callgrind, toggling collection on that one function so
 * the profile holds those writes and no set-up.
 *
 * The node, the requests and the checks are `tr_bench_arms/session_scene.hpp`'s, which every
 * target's per-request arms (`tr_bench_arms/field_write_arms.cpp`) use too (#3560).
 */

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "bench_common.hpp"
#include "instr_count.hpp"
#include "tr_bench_arms/session_scene.hpp"

namespace {

using tr::bench::session::bytes_t;
using tr::bench::session::request_t;
using tr::bench::session::session_link_t;
using tr::graph::graph_t;
using tr::net::fwd_router_t;

constexpr double kDefaultBudgetSeconds = 1.0;

/** @brief Per-point time budget; `LIBTRACER_BENCH_SECONDS` shortens a local run. */
[[nodiscard]] double budget_seconds() {
    const char* const env = std::getenv("LIBTRACER_BENCH_SECONDS");
    if (env == nullptr) return kDefaultBudgetSeconds;
    const double v = std::strtod(env, nullptr);
    return v > 0.0 ? v : kDefaultBudgetSeconds;
}

enum class arm_t : std::uint8_t { FIELD, VALUE, FIELD_NOACK, FIELD_PEER, FIELD_READ };

[[nodiscard]] const char* arm_name(arm_t a) {
    switch (a) {
        case arm_t::FIELD:
            return "field";
        case arm_t::VALUE:
            return "value";
        case arm_t::FIELD_NOACK:
            return "field-noack";
        case arm_t::FIELD_PEER:
            return "field-peer";
        case arm_t::FIELD_READ:
            return "field-read";
    }
    return "?";
}

/** @brief What @p a asks the node for. */
[[nodiscard]] request_t request_of(arm_t a) {
    switch (a) {
        case arm_t::VALUE:
            return request_t::VALUE_WRITE;
        case arm_t::FIELD_NOACK:
            return request_t::FIELD_NOACK;
        case arm_t::FIELD_READ:
            return request_t::FIELD_READ;
        case arm_t::FIELD:
        case arm_t::FIELD_PEER:
            break;
    }
    return request_t::FIELD_WRITE;
}

/** @brief One node with the target declared (`tr_bench_arms/session_scene.hpp`), and the request
 * one arm sends it. */
struct point_t {
    graph_t g;
    session_link_t link;  // before the router, so the router is destroyed first
    fwd_router_t router{g, tr::net::boot_epoch_t{1}};
    std::size_t payload;
    bytes_t request{tr::mem::heap_source()};

    point_t(arm_t arm, std::size_t payload) : payload(payload) {
        (void)tr::bench::session::field_request(request, request_of(arm), payload);
        link.peer = arm == arm_t::FIELD_PEER;
        (void)router.attach_link(tr::bench::session::kLink, link);
        (void)tr::bench::session::declare_target(g);
        // A read point reads a field that holds its payload.
        if (arm == arm_t::FIELD_READ) {
            bytes_t write(tr::mem::heap_source());
            if (tr::bench::session::field_request(write, request_t::FIELD_WRITE, payload))
                (void)link.arrive(tr::mem::as_span(write));
        }
    }

    /** @brief Warm the node, then check one write answers as the arm says; false if not. */
    [[nodiscard]] bool warm_and_check(arm_t arm) {
        const std::span<const std::byte> req = tr::mem::as_span(request);
        for (int i = 0; i < 64; ++i) (void)link.arrive(req);
        const std::uint32_t answers = link.arrive_kept(req);
        const std::uint32_t want = arm == arm_t::FIELD_NOACK ? 0 : 1;
        // The write landed where the arm says: the field arms in `kp`, leaving the vertex's
        // own value unwritten; the value arm in the value, leaving `kp` unwritten.
        const bool field = arm != arm_t::VALUE;
        const bool in_kp = g.read(tr::graph::path_t(tr::bench::session::kField)).has_value();
        const bool in_value = g.read(tr::graph::path_t(tr::bench::session::kTarget)).has_value();
        // A read's RESULT carries the value, so it is longer than the payload.
        const bool carries = arm != arm_t::FIELD_READ || link.last.size() > payload;
        return answers == want &&
               (want == 0 ||
                tr::bench::session::read_reply(tr::mem::as_span(link.last)).result()) &&
               carries && in_kp == field && in_value != field;
    }
};

/** @brief The profiled region: exactly @p n requests, nothing else (callgrind toggles here). */
[[gnu::noinline]] void measured_writes(session_link_t& link, std::span<const std::byte> request,
                                       std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) (void)link.arrive(request);
}

void run_point(arm_t arm, std::size_t payload) {
    point_t p(arm, payload);
    if (!p.warm_and_check(arm)) {
        std::printf("WARN mode=%s size=%zu acks=%u — not the point it names\n", arm_name(arm),
                    payload, static_cast<unsigned>(p.link.sends));
        return;
    }
    const auto write_once = [&] { (void)p.link.arrive(tr::mem::as_span(p.request)); };

    bench::instr_counter_t instr;
    constexpr std::size_t kInstrWrites = 1000;
    std::uint64_t instr_per_write = 0;
    if (instr.available()) {
        instr.start();
        measured_writes(p.link, tr::mem::as_span(p.request), kInstrWrites);
        instr_per_write = instr.stop() / kInstrWrites;
    }

    const std::size_t batch = bench::calibrate_batch(write_once);
    bench::Latency lat;
    const std::uint64_t t0 = bench::now_ns();
    const auto deadline_ns = static_cast<std::uint64_t>(budget_seconds() * 1e9);
    std::size_t batches = 0;
    std::uint64_t total = 0;
    while (total < deadline_ns) {
        const std::uint64_t a = bench::now_ns();
        measured_writes(p.link, tr::mem::as_span(p.request), batch);
        lat.add((bench::now_ns() - a) / batch);
        ++batches;
        total = bench::now_ns() - t0;
    }
    const double ops = static_cast<double>(batches) * static_cast<double>(batch);
    const double writes_per_s = total == 0 ? 0.0 : ops * 1e9 / static_cast<double>(total);
    bench::emit("libtracer", arm_name(arm), payload, 1, 1, writes_per_s, writes_per_s,
                writes_per_s * static_cast<double>(payload) / 1e6, lat.summarize());
    std::printf(
        "NOTE mode=%s size=%zu batch=%zu batches=%zu instr_per_write=%llu "
        "request_bytes=%zu\n",
        arm_name(arm), payload, batch, batches, static_cast<unsigned long long>(instr_per_write),
        p.request.size());
}

}  // namespace

int main(int argc, char** argv) {
    constexpr arm_t kArms[] = {arm_t::FIELD, arm_t::VALUE, arm_t::FIELD_NOACK, arm_t::FIELD_PEER,
                               arm_t::FIELD_READ};
    constexpr std::size_t kSizes[] = {64U, 1024U, 4096U, 16384U};
    if (argc == 2) {
        const std::string_view name = argv[1];
        for (const arm_t arm : kArms) {
            if (name != arm_name(arm)) continue;
            for (const std::size_t payload : kSizes) run_point(arm, payload);
            return 0;
        }
        std::fprintf(stderr, "bench_field_write: unknown arm %s\n", name.data());
        return 2;
    }
    if (argc == 4) {
        const std::string_view name = argv[1];
        const std::size_t payload = std::strtoull(argv[2], nullptr, 10);
        const std::size_t n = std::strtoull(argv[3], nullptr, 10);
        for (const arm_t arm : kArms) {
            if (name != arm_name(arm)) continue;
            point_t p(arm, payload);
            if (!p.warm_and_check(arm)) {
                std::fprintf(stderr, "bench_field_write: %s at %zu B is not the point it names\n",
                             name.data(), payload);
                return 1;
            }
            measured_writes(p.link, tr::mem::as_span(p.request), n);
            return 0;
        }
        std::fprintf(stderr,
                     "bench_field_write: unknown arm %s (field, value, field-noack, field-peer, "
                     "field-read)\n",
                     name.data());
        return 2;
    }
    std::printf(
        "# bench_field_write — one acknowledged field write, request in, ack out (#3284)\n");
    for (const std::size_t payload : kSizes)
        for (const arm_t arm : kArms) run_point(arm, payload);
    return 0;
}
