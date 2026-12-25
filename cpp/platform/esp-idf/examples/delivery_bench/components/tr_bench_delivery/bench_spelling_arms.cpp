/**
 * @file
 * @brief The remote-write arms (#3186): what one remote write costs the node when its `dst` is
 *        the canonical path, and when it is the PAIR element the client learned (RFC-0029 §6.2).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The on-target twin of `cpp/bench/bench_write_spelling.cpp`, with the same frames. One timed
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
 * The cycle counter is read in this file only; the library reads no clock. The node (graph,
 * router, link) is in static storage, off the caller's stack (tr_bench_delivery.h).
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

#include "esp_cpu.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "tr_bench_table.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;
using bytes_t = tr::mem::bytes_t;

/** @brief Payload bytes, as the per-delivery arms and the host bench. */
constexpr std::size_t kPayload = 64;
/** @brief Timed writes per row per round. */
constexpr std::size_t kIters = 2000;
/** @brief Untimed writes before the timed ones. */
constexpr std::size_t kWarm = 200;
/** @brief Rounds; each figure is the best of them (contamination is one-sided). */
constexpr int kRounds = 5;

/** @brief The session's link name, which is also the subject the `-acl` rows grant. */
constexpr std::string_view kSession = "session";

/** @brief The cycle counter. Read in this file only. */
[[gnu::always_inline]] inline std::uint32_t cycles() { return esp_cpu_get_cycle_count(); }

/** @brief Cycles two back-to-back counter reads cost (the minimum of many). */
std::uint32_t measure_bracket() {
    std::uint32_t best = UINT32_MAX;
    for (int i = 0; i < 1000; ++i) {
        const std::uint32_t t0 = cycles();
        const std::uint32_t t1 = cycles();
        best = std::min(best, t1 - t0);
    }
    return best;
}

/** @brief Subject lookups run, counted by @ref caller_is_subject (one task). */
std::uint32_t g_lookups = 0;

/** @brief The `-acl` rows' subject lookup: the caller's own bytes are its token. */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller, bytes_t& out,
                                                       std::uint64_t&) {
    ++g_lookups;
    if (!out.append(reinterpret_cast<const std::byte*>(caller.data()), caller.size()))
        return std::unexpected(tr::wire::err_t::ACCESS_DENIED);
    return {};
}

/** @brief A view owning a copy of @p b. */
tr::view::view_t own(std::span<const std::byte> b) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(b.size());
    if (!seg) return {};
    std::memcpy(seg->bytes.data(), b.data(), b.size());
    return tr::view::view_t::over(std::move(seg));
}

/**
 * @brief A session's link: a request goes up through the transport's own delivery slot, as the
 *        WebSocket server hands up a whole message; the replies the router sends back are
 *        counted, and the last one is kept only when asked.
 *
 * A reply counts as a RESULT when it is exactly as long as the RESULT the row verified before
 * its timed writes (@ref result_bytes): every write of a row is the same frame, and an ERROR
 * reply to it carries a STATUS a RESULT does not, so the two never share a length. A length
 * compare keeps a parse out of the timed span.
 */
struct session_link_t final : tr::net::transport_t {
    std::uint32_t sends = 0;
    std::uint32_t results = 0;
    std::size_t result_bytes = 0;
    bool keep = false;
    bytes_t last{tr::mem::heap_source()};

    void send(std::span<const std::byte> frame) override {
        ++sends;
        results += frame.size() == result_bytes ? 1 : 0;
        if (!keep) return;
        last.clear();
        (void)last.append(frame.data(), frame.size());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        ++sends;
        std::size_t n = 0;
        for (const auto part : iov) n += part.size();
        results += n == result_bytes ? 1 : 0;
        if (!keep) return;
        last.clear();
        for (const auto part : iov) (void)last.append(part.data(), part.size());
    }
    /** @brief Hand one whole request up. */
    bool arrive(std::span<const std::byte> request) {
        return rx_.deliver_rope(
            tr::view::rope_t{tr::view::view_t::over(tr::view::borrow_const(request))});
    }
};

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

/** @brief `FWD{ op=WRITE, dst=PATH(dst_body), src=client/q1, VALUE of 64 B filled with @p fill }`.
 */
bool write_request(bytes_t& out, std::span<const std::byte> dst_body, std::uint8_t fill) {
    bytes_t src(tr::mem::heap_source()), payload(tr::mem::heap_source()),
        body(tr::mem::heap_source());
    const std::byte op{static_cast<std::uint8_t>(tr::graph::fwd_op_t::WRITE)};
    if (!payload.resize_for_overwrite(kPayload)) return false;
    std::memset(payload.data(), fill, kPayload);
    return tr::wire::emit_path_segment(src, "client") && tr::wire::emit_path_segment(src, "q1") &&
           tr::wire::emit_tlv(body, tr::wire::type_t::VALUE, {},
                              std::span<const std::byte>(&op, 1)) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::PATH, {}, dst_body) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::PATH, {}, tr::mem::as_span(src)) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::VALUE, {}, tr::mem::as_span(payload)) &&
           tr::wire::emit_tlv(out, tr::wire::type_t::FWD, {.pl = true}, tr::mem::as_span(body));
}

/** @brief The PAIR a RESULT acknowledgement's `src` names, when it names exactly one. */
std::optional<tr::wire::path_pair_t> acked_pair(std::span<const std::byte> reply) {
    const auto root = tr::wire::tlv_node_t::over(reply, tr::mem::heap_source());
    if (!root) return std::nullopt;
    // REPLY children: op, dst, src, kind, payload (RFC-0004 §B).
    std::span<const std::byte> c[4];
    std::size_t n = 0;
    for (const tr::wire::tlv_node_t k : root->children())
        if (n < 4) c[n++] = k.payload();
    if (n < 4 || c[3].empty() ||
        std::to_integer<std::uint8_t>(c[3][0]) !=
            static_cast<std::uint8_t>(tr::graph::reply_kind_t::RESULT) ||
        c[2].size() != tr::wire::kPathPairRecordBytes)
        return std::nullopt;
    return tr::wire::path_pair_at(c[2], 0);
}

/** @brief Make @p g ACL-enforcing and grant the session WRITE on @p path. */
bool grant_session(graph_t& g, const std::string& path) {
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {&caller_is_subject, nullptr});
    const tr::graph::ace_t ace{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = 0,
        .subject = tr::graph::subject_of(kSession),
        .access_mask = static_cast<std::uint32_t>(tr::graph::acl_right_t::WRITE),
        .expires_ns = 0};
    bytes_t acl(tr::mem::heap_source());
    if (!tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1), acl)) return false;
    return g.write(path_t(path + ":acl"), own(tr::mem::as_span(acl))).has_value();
}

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
    std::uint32_t p50 = 0, p99 = 0;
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
    if (!node.router.attach_link(kSession, link)) return c;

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
    if (row.acl && !grant_session(g, path)) return c;

    // The PAIR the client holds is the one the canonical write's acknowledgement taught.
    bytes_t teach(tr::mem::heap_source());
    if (!write_request(teach, tr::mem::as_span(canonical), 0xAB)) return c;
    link.keep = true;
    (void)link.arrive(tr::mem::as_span(teach));
    link.keep = false;
    const std::optional<tr::wire::path_pair_t> taught = acked_pair(tr::mem::as_span(link.last));
    if (!taught) return c;
    bytes_t pair_body(tr::mem::heap_source());
    if (!tr::wire::emit_path_pair(pair_body, *taught)) return c;

    const bytes_t& dst = row.pair ? pair_body : canonical;
    bytes_t request(tr::mem::heap_source());
    if (!write_request(request, tr::mem::as_span(dst), 0xAB)) return c;
    const std::span<const std::byte> req = tr::mem::as_span(request);
    for (std::size_t i = 0; i < kWarm; ++i) (void)link.arrive(req);

    // The RESULT this row's writes must earn, verified once: its length is what the timed
    // replies are matched against.
    link.keep = true;
    (void)link.arrive(req);
    link.keep = false;
    if (!acked_pair(tr::mem::as_span(link.last))) return c;
    link.result_bytes = link.last.size();

    // Reset the target to a value the timed writes do not carry, so the read-back below sees
    // only what they applied.
    bytes_t reset(tr::mem::heap_source()), zeros(tr::mem::heap_source());
    if (!zeros.resize_for_overwrite(kPayload)) return c;
    std::memset(zeros.data(), 0x00, kPayload);
    if (!tr::wire::emit_tlv(reset, tr::wire::type_t::VALUE, {}, tr::mem::as_span(zeros)) ||
        !g.write(v, own(tr::mem::as_span(reset))).has_value())
        return c;

    link.sends = 0;
    link.results = 0;
    g_lookups = 0;
    lat.clear();
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t t0 = cycles();
        (void)link.arrive(req);
        const std::uint32_t t1 = cycles();
        lat.push_back(t1 - t0 - bracket);
    }
    const std::uint32_t lookups = g_lookups;
    // Every timed write answered by a RESULT, and applied: the target ends in the written 0xAB.
    if (link.sends != kIters || link.results != kIters) return c;
    const auto held = g.read(v);
    if (!held) return c;
    const tr::view::view_t flat = held->get()->flatten();
    if (flat.bytes().empty() || flat.bytes().back() != std::byte{0xAB}) return c;

    std::sort(lat.begin(), lat.end());
    c.p50 = lat[lat.size() / 2];
    c.p99 = lat[std::min(lat.size() - 1, lat.size() * 99 / 100)];
    c.dst_bytes = dst.size();
    c.lookups_x100 = static_cast<std::uint32_t>(lookups * 100ULL / kIters);
    c.ran = true;
    return c;
}

}  // namespace

void tr::bench::spelling_arms(table_t& out) {
    const std::uint32_t mhz = esp_rom_get_cpu_ticks_per_us();
    const std::uint32_t bracket = measure_bracket();
    const auto ns = [mhz](std::uint64_t cyc) { return static_cast<unsigned>(cyc * 1000 / mhz); };

    // Static, not on the caller's task stack; reset for every run.
    static cell_t best[kRowCount];
    static bool refused[kRowCount];
    std::fill(std::begin(best), std::end(best), cell_t{});
    std::fill(std::begin(refused), std::end(refused), false);
    std::vector<std::uint32_t> lat;
    lat.reserve(kIters);
    for (int r = 0; r < kRounds; ++r) {
        for (std::size_t j = 0; j < kRowCount; ++j) {
            const cell_t c = run_row(kRows[j], lat, bracket);
            refused[j] = refused[j] || !c.ran;
            best[j].p50 = best[j].ran ? std::min(best[j].p50, c.p50) : c.p50;
            best[j].p99 = best[j].ran ? std::min(best[j].p99, c.p99) : c.p99;
            best[j].dst_bytes = c.dst_bytes;
            best[j].lookups_x100 = std::max(best[j].lookups_x100, c.lookups_x100);
            best[j].ran = best[j].ran || c.ran;
            vTaskDelay(1);  // let the idle task run between rows
        }
    }

    out.put("\n## Remote write by dst spelling (#3186): request in, acknowledgement out\n\n");
    out.put(
        "cpu %u MHz, payload %u B, %d rounds x %u timed writes per row (best of rounds), "
        "cycle-counter bracket %" PRIu32 " cycles (subtracted)\n\n",
        static_cast<unsigned>(mhz), static_cast<unsigned>(kPayload), kRounds,
        static_cast<unsigned>(kIters), bracket);
    out.put("| row | dst bytes | p50 cyc | p99 cyc | p50 ns | p99 ns | lookups/write |\n");
    out.put("|---|--:|--:|--:|--:|--:|--:|\n");
    for (std::size_t j = 0; j < kRowCount; ++j) {
        const cell_t& c = best[j];
        if (refused[j]) {
            out.put(
                "| %s | REFUSED: in some round the canonical write taught no PAIR, a write was "
                "answered by anything but a RESULT, or the target did not hold the written "
                "value; no figures | | | | | |\n",
                kRows[j].name);
            continue;
        }
        out.put("| %s | %u | %" PRIu32 " | %" PRIu32 " | %u | %u | %" PRIu32 ".%02" PRIu32 " |\n",
                kRows[j].name, static_cast<unsigned>(c.dst_bytes), c.p50, c.p99, ns(c.p50),
                ns(c.p99), c.lookups_x100 / 100, c.lookups_x100 % 100);
    }
}
