/**
 * @file
 * @brief #3186 (WS writer fast path): what one remote write costs the node when its `dst` is
 *        the canonical path, and when it is the compact PAIR element the client learned
 *        (RFC-0029 §6.2).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The node is the one a WebSocket client meets: a `graph_t` behind a `fwd_router_t`, with one
 * link attached. The link hands each request up through the transport's own delivery slot,
 * the way the WebSocket server hands up a whole message, and swallows the acknowledgement the
 * router sends back. No socket and no framing are timed: both spellings pay the same for those,
 * less the bytes the shorter `dst` saves on the wire, which the `NOTE` line states.
 *
 * One timed operation is one request in and its acknowledgement out:
 *
 *  - `write-path` — `dst` is the canonical path: the router walks the names to the vertex;
 *  - `write-pair` — `dst` is one PAIR record: the router dereferences the slot
 *    (`fwd_router_t::route_pair_forward`, `graph_t::deref_vertex_slot`).
 *
 * Axes: the target's depth (2, 4, 8 segments of 8 bytes), the payload (64 B, 1 KiB, 4 KiB,
 * 16 KiB, the sizes the perf reports track above 1 KiB), and an ACL-enforcing graph (`-acl`)
 * whose target grants the link WRITE. The two spellings alternate at each point, so a drifting
 * machine drifts through both.
 *
 * Every point is checked outside its timed window: one request must produce exactly one
 * acknowledgement, of kind RESULT, whose `src` is the target's PAIR, else a `WARN` line says the
 * point is not the one it names. The `NOTE` line carries the retired instructions per write
 * (`instr_count.hpp`; absent where the host refuses the counter) and the `dst` bytes.
 *
 * The request bytes are borrowed and stable for the whole run, so the receive buffer a real
 * server draws per message is not in the timed cost of either spelling. Read the rows with
 * best-of-rounds (`best_of_rounds.py`), never a median of rounds.
 *
 * The node, the frames and the checks are `tr_bench_arms/session_scene.hpp`'s, which every target's
 * per-request arms (`tr_bench_arms/spelling_arms.cpp`) use too (#3560).
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "bench_common.hpp"
#include "instr_count.hpp"
#include "tr_bench_arms/session_scene.hpp"

namespace {

using tr::bench::session::bytes_t;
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

/** @brief The `-acl` arm's subject resolver: the caller context is the subject token. */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller,
                                                       tr::mem::bytes_t& out, std::uint64_t&) {
    return tr::bench::session::caller_bytes(caller, out);
}

/** @brief Time one spelling at one point and print its rows. */
void run_point(std::size_t depth, std::size_t payload, bool acl, bool pair) {
    graph_t g;
    session_link_t link;  // before the router, so the router is destroyed first
    fwd_router_t router(g, tr::net::boot_epoch_t{1});
    (void)router.attach_link(tr::bench::session::kLink, link);

    std::string path;
    bytes_t canonical(tr::mem::heap_source());
    for (std::size_t i = 0; i < depth; ++i) {
        char seg[16];
        std::snprintf(seg, sizeof seg, "seg%05zu", i);
        path += '/';
        path += seg;
        (void)tr::wire::emit_path_segment(canonical, seg);
    }
    const auto v = g.register_vertex(tr::graph::path_t(path), tr::graph::role_t::STORED_VALUE);
    if (acl) {
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
        (void)tr::bench::session::grant_session(g, path);
    }

    // The PAIR the client would hold is the one the canonical write's acknowledgement taught.
    bytes_t teach(tr::mem::heap_source());
    (void)tr::bench::session::write_request(teach, tr::mem::as_span(canonical), payload);
    (void)link.arrive_kept(tr::mem::as_span(teach));
    const std::optional<tr::wire::path_pair_t> taught =
        tr::bench::session::acked_pair(tr::mem::as_span(link.last));
    const auto slot = g.vertex_slot(v);
    char mode[48];
    std::snprintf(mode, sizeof mode, "write-%s-d%zu%s", pair ? "pair" : "path", depth,
                  acl ? "-acl" : "");
    if (!taught || !slot || taught->index != slot->index) {
        std::printf("WARN mode=%s size=%zu the canonical write taught no PAIR — point skipped\n",
                    mode, payload);
        return;
    }
    bytes_t pair_body(tr::mem::heap_source());
    (void)tr::wire::emit_path_pair(pair_body, *taught);

    const bytes_t& dst = pair ? pair_body : canonical;
    bytes_t request(tr::mem::heap_source());
    (void)tr::bench::session::write_request(request, tr::mem::as_span(dst), payload);
    const auto write_once = [&] { (void)link.arrive(tr::mem::as_span(request)); };
    for (int i = 0; i < 64; ++i) write_once();  // warm the slot, the LKV and the caches

    // Checked outside the timed window: one request, one RESULT, which re-teaches the PAIR.
    const std::size_t acks = link.arrive_kept(tr::mem::as_span(request));
    const std::optional<tr::wire::path_pair_t> again =
        tr::bench::session::acked_pair(tr::mem::as_span(link.last));
    if (acks != 1 || !again || again->index != taught->index)
        std::printf("WARN mode=%s size=%zu acks=%zu result=%d — not the point it names\n", mode,
                    payload, acks, again.has_value() ? 1 : 0);

    bench::instr_counter_t instr;
    constexpr std::size_t kInstrWrites = 1000;
    std::uint64_t instr_per_write = 0;
    if (instr.available()) {
        instr.start();
        for (std::size_t i = 0; i < kInstrWrites; ++i) write_once();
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
        for (std::size_t i = 0; i < batch; ++i) write_once();
        lat.add((bench::now_ns() - a) / batch);
        ++batches;
        total = bench::now_ns() - t0;
    }
    const double ops = static_cast<double>(batches) * static_cast<double>(batch);
    const double writes_per_s = total == 0 ? 0.0 : ops * 1e9 / static_cast<double>(total);
    bench::emit("libtracer", mode, payload, 1, 1, writes_per_s, writes_per_s,
                writes_per_s * static_cast<double>(payload) / 1e6, lat.summarize());
    std::printf(
        "NOTE mode=%s size=%zu batch=%zu batches=%zu instr_per_write=%llu dst_bytes=%zu "
        "request_bytes=%zu\n",
        mode, payload, batch, batches, static_cast<unsigned long long>(instr_per_write), dst.size(),
        request.size());
}

}  // namespace

int main() {
    std::printf("# bench_write_spelling — one remote write, canonical path vs PAIR (#3186)\n");
    for (const bool acl : {false, true})
        for (const std::size_t depth : {2U, 4U, 8U})
            for (const std::size_t payload : {64U, 1024U, 4096U, 16384U}) {
                run_point(depth, payload, acl, false);
                run_point(depth, payload, acl, true);
            }
    return 0;
}
