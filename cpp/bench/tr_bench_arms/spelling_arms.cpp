/**
 * @file
 * @brief The remote-write arms (#3186) on every target: what one remote write costs the node when
 * its `dst` is the canonical path, and when it is the PAIR element the client learned (RFC-0029
 * §6.2).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `cpp/bench/bench_write_spelling.cpp`'s arms, timed per request on the shim's counter
 * (target.hpp, #3560), over the same node, frames and checks (session_scene.hpp). One timed
 * operation is one request in and its acknowledgement out, as the node meets it from a
 * WebSocket session: a `FWD{ WRITE }` handed up through a link's own delivery slot into a
 * `fwd_router_t`, applied at the terminus, and acknowledged back over the link, which swallows
 * the acknowledgement. No socket and no framing are timed.
 *
 *   - `write-path-d*`: `dst` is the canonical path of `d` 8-byte segments;
 *   - `write-pair-d*`: `dst` is the one PAIR element the canonical write's acknowledgement
 *     taught;
 *   - `-acl`: the subject lookup is installed and the target grants the link WRITE.
 *
 * The payload is a 64 B VALUE and `src` is `client/q1`. Each figure is the best p50 and p99 of
 * the rounds; the rows alternate within a round. A row is REFUSED unless the canonical write
 * taught a PAIR, every timed write was answered by a RESULT (an ERROR reply refuses the row),
 * and the target holds the written value afterwards (it is reset to a different value before
 * the timed writes). `lookups/write` counts the subject lookups the timed writes ran: 1.00 on
 * an `-acl` row proves the gate judged every write, and 0 elsewhere.
 *
 * The counter is the shim's; the library reads no clock. The node (graph, router, link) is in
 * static storage, off the caller's stack.
 */

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "sampler.hpp"
#include "session_scene.hpp"
#include "table.hpp"

namespace {

using tr::bench::session::bytes_t;
using tr::bench::session::session_link_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;

/** @brief Payload bytes, as the per-delivery arms and the host bench. */
constexpr std::size_t kPayload = 64;
/** @brief Timed writes per row per round. */
constexpr std::size_t kIters = 2000;
/** @brief Untimed writes before the timed ones. */
constexpr std::size_t kWarm = 200;
/** @brief Rounds; each figure is the best of them (contamination is one-sided). */
constexpr int kRounds = 5;

/** @brief Subject lookups run, counted by @ref caller_is_subject (one task). */
std::uint32_t g_lookups = 0;

/** @brief The `-acl` rows' subject lookup: the caller's own bytes are its token. */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller, bytes_t& out,
                                                       std::uint64_t&) {
    ++g_lookups;
    return tr::bench::session::caller_bytes(caller, out);
}

/** @brief The node one row runs against: graph, router, and the session's link. */
struct node_t {
    graph_t graph;
    session_link_t link;  // before the router, so the router is destroyed first
    tr::net::fwd_router_t router{graph};
};

/**
 * @brief The row's node, in static storage rather than on the caller's stack. One row runs at
 *        a time, so one slot is enough; the holder constructs on entry and destroys on exit.
 */
class node_holder_t {
   public:
    node_holder_t() noexcept : n_(*new(store_) node_t()) {}
    ~node_holder_t() { n_.~node_t(); }
    node_holder_t(const node_holder_t&) = delete;
    node_holder_t& operator=(const node_holder_t&) = delete;
    node_t& get() noexcept { return n_; }

   private:
    alignas(node_t) static inline std::byte store_[sizeof(node_t)];
    node_t& n_;
};

/** @brief One row's shape. */
struct row_t {
    const char* name;
    std::uint8_t depth;
    bool acl;
    bool pair;
};

constexpr row_t kRows[] = {
    {"write-path-d2", 2, false, false},    {"write-pair-d2", 2, false, true},
    {"write-path-d4", 4, false, false},    {"write-pair-d4", 4, false, true},
    {"write-path-d8", 8, false, false},    {"write-pair-d8", 8, false, true},
    {"write-path-d4-acl", 4, true, false}, {"write-pair-d4-acl", 4, true, true},
};
constexpr std::size_t kRowCount = sizeof(kRows) / sizeof(kRows[0]);

/** @brief One row's figures for one round, in cycles, and its `dst` bytes. */
struct cell_t {
    bool ran = false;
    tr::bench::spread_t spread;
    std::size_t dst_bytes = 0;
    std::uint32_t lookups_x100 = 0; /**< @brief Subject lookups per timed write, x100. */
};

/** @brief Run one row once: a fresh node, @ref kWarm untimed writes, @ref kIters timed. */
cell_t run_row(const row_t& row, std::vector<std::uint32_t>& lat, std::uint32_t bracket) {
    cell_t c;
    node_holder_t holder;
    node_t& node = holder.get();
    graph_t& g = node.graph;
    session_link_t& link = node.link;
    if (!node.router.attach_link(tr::bench::session::kLink, link)) return c;

    std::string path;
    bytes_t canonical(tr::mem::heap_source());
    for (unsigned i = 0; i < row.depth; ++i) {
        char seg[16];
        std::snprintf(seg, sizeof seg, "seg%05u", i);
        path += '/';
        path += seg;
        if (!tr::wire::emit_path_segment(canonical, seg)) return c;
    }
    const vertex_handle_t v = g.register_vertex(path_t(path), role_t::STORED_VALUE);
    if (row.acl) {
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {&caller_is_subject, nullptr});
        if (!tr::bench::session::grant_session(g, path)) return c;
    }

    // The PAIR the client holds is the one the canonical write's acknowledgement taught.
    bytes_t teach(tr::mem::heap_source());
    if (!tr::bench::session::write_request(teach, tr::mem::as_span(canonical), kPayload)) return c;
    (void)link.arrive_kept(tr::mem::as_span(teach));
    const std::optional<tr::wire::path_pair_t> taught =
        tr::bench::session::acked_pair(tr::mem::as_span(link.last));
    if (!taught) return c;
    bytes_t pair_body(tr::mem::heap_source());
    if (!tr::wire::emit_path_pair(pair_body, *taught)) return c;

    const bytes_t& dst = row.pair ? pair_body : canonical;
    bytes_t request(tr::mem::heap_source());
    if (!tr::bench::session::write_request(request, tr::mem::as_span(dst), kPayload)) return c;
    const std::span<const std::byte> req = tr::mem::as_span(request);
    for (std::size_t i = 0; i < kWarm; ++i) (void)link.arrive(req);

    // The RESULT this row's writes must earn, verified once: its length is what the timed
    // replies are matched against.
    (void)link.arrive_kept(req);
    if (!tr::bench::session::acked_pair(tr::mem::as_span(link.last))) return c;
    link.result_bytes = link.last.size();

    // Reset the target to a value the timed writes do not carry, so the read-back below sees
    // only what they applied.
    bytes_t reset(tr::mem::heap_source()), zeros(tr::mem::heap_source());
    if (!zeros.resize_for_overwrite(kPayload)) return c;
    std::memset(zeros.data(), 0x00, kPayload);
    if (!tr::wire::emit_tlv(reset, tr::wire::type_t::VALUE, {}, tr::mem::as_span(zeros)) ||
        !g.write(v, tr::bench::session::own(tr::mem::as_span(reset))).has_value())
        return c;

    link.sends = 0;
    link.results = 0;
    g_lookups = 0;
    lat.clear();
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t t0 = tr::bench::target::read();
        (void)link.arrive(req);
        const std::uint32_t t1 = tr::bench::target::read();
        lat.push_back(t1 - t0 - bracket);
    }
    const std::uint32_t lookups = g_lookups;
    // Every timed write answered by a RESULT, and applied: the target ends in the written 0xAB.
    if (link.sends != kIters || link.results != kIters) return c;
    const auto held = g.read(v);
    if (!held) return c;
    const tr::view::view_t flat = held->get()->flatten();
    if (flat.bytes().empty() || flat.bytes().back() != std::byte{0xAB}) return c;

    c.spread = tr::bench::spread_of(lat);
    c.dst_bytes = dst.size();
    c.lookups_x100 = static_cast<std::uint32_t>(lookups * 100ULL / kIters);
    c.ran = true;
    return c;
}

}  // namespace

void tr::bench::spelling_arms(table_t& out) {
    const std::uint32_t bracket = measure_bracket();
    const char* const u = target::unit();

    // Static, not on the caller's task stack; reset for every run.
    static best_t best[kRowCount];
    static cell_t extra[kRowCount];  // dst bytes and lookups per write
    static bool refused[kRowCount];
    std::fill(std::begin(best), std::end(best), best_t{});
    std::fill(std::begin(extra), std::end(extra), cell_t{});
    std::fill(std::begin(refused), std::end(refused), false);
    std::vector<std::uint32_t> lat;
    lat.reserve(kIters);
    for (int r = 0; r < kRounds; ++r) {
        for (std::size_t j = 0; j < kRowCount; ++j) {
            const cell_t c = run_row(kRows[j], lat, bracket);
            refused[j] = refused[j] || !c.ran;
            if (c.ran) best[j].fold(c.spread);
            extra[j].dst_bytes = c.dst_bytes;
            extra[j].lookups_x100 = std::max(extra[j].lookups_x100, c.lookups_x100);
            target::yield();  // let the rest of the system run between rows
        }
    }

    out.put("\n## Remote write by dst spelling (#3186): request in, acknowledgement out\n\n");
    out.put(
        "cpu %u MHz, payload %u B, %d rounds x %u timed writes per row (best of rounds), "
        "cycle-counter bracket %" PRIu32 " cycles (subtracted)\n\n",
        static_cast<unsigned>(target::ticks_per_us()), static_cast<unsigned>(kPayload), kRounds,
        static_cast<unsigned>(kIters), bracket);
    out.put("| row | dst bytes | p50 %s | p99 %s | p50 ns | p99 ns | lookups/write |\n", u, u);
    out.put("|---|--:|--:|--:|--:|--:|--:|\n");
    char n50[16], n99[16];
    for (std::size_t j = 0; j < kRowCount; ++j) {
        const best_t& c = best[j];
        const cell_t& x = extra[j];
        if (refused[j]) {
            out.put(
                "| %s | REFUSED: in some round the canonical write taught no PAIR, a write was "
                "answered by anything but a RESULT, or the target did not hold the written "
                "value; no figures | | | | | |\n",
                kRows[j].name);
            continue;
        }
        out.put("| %s | %u | %" PRIu32 " | %" PRIu32 " | %s | %s | %" PRIu32 ".%02" PRIu32 " |\n",
                kRows[j].name, static_cast<unsigned>(x.dst_bytes), c.p50, c.p99,
                ns_cell(n50, c.p50), ns_cell(n99, c.p99), x.lookups_x100 / 100,
                x.lookups_x100 % 100);
    }
    out.put("\n");
    for (std::size_t j = 0; j < kRowCount; ++j) {
        result_t r;
        r.set = "spelling";
        r.row = kRows[j].name;
        r.refused = refused[j];
        r.best = best[j];
        put_result(out, r);
    }
}
