/**
 * @file
 * @brief The acknowledged field-write arms (#3284): what one `WRITE /dev/ctl :settings.app.kp`
 *        costs the node, request in and acknowledgement out, at several payload sizes.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The on-target twin of the `field` arm of `cpp/bench/bench_field_write.cpp`, with the same
 * request. The node is a `graph_t` behind a `fwd_router_t` with one link attached, as in the
 * remote-write arms (bench_spelling_arms.cpp): the link hands each request up whole through
 * its own delivery slot, so the router takes the contiguous terminus (`wire::decode_into`,
 * then `op_resolver_t::resolve`), and it swallows the acknowledgement the router sends back.
 * No socket and no framing are timed.
 *
 * The target is `/dev/ctl`, a stored value that declares one read-write application field,
 * `kp`. The request is `FWD{ op=WRITE, dst=/dev/ctl, FIELD settings.app.kp, src=client/q1,
 * VALUE }`, so the terminus builds and sends a RESULT acknowledgement for every write.
 *
 * One row per payload size, plus an A/A repeat of the 64 B row whose distance from the first
 * is the run's noise floor. Each figure is the best p50 and p99 of the rounds; the rows
 * alternate within a round. A row is REFUSED unless, before its timed writes, one write was
 * answered by exactly one RESULT, landed in `kp` and left the vertex's own value unwritten;
 * and, after them, every timed write was answered by a RESULT and `kp` holds the written
 * payload (it is reset to a different payload before the timed writes). A row whose checked
 * write was answered by exactly one ERROR says so, with the ERROR's status: that is the node
 * refusing the write (a refused draw answers `tr::flow::backpressure`), not a wrong reply count.
 *
 * The node draws from the build's default root, the static arena on this target, as a node
 * built without a source does. The arena's census closes the section, so a refused size says
 * whether the arena was what refused it. The rows stop at 4 KiB: a 16 KiB field write holds at
 * least two blocks of the arena's 18 KiB class at once (the payload's copy into a value block
 * and the field's own copy), more than the default 32 KiB arena (`CONFIG_LIBTRACER_ARENA_BYTES`)
 * holds.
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
#include <new>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "esp_cpu.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "tr_bench_table.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::path_t;
using bytes_t = tr::mem::bytes_t;

/** @brief Timed writes per row per round. */
constexpr std::size_t kIters = 2000;
/** @brief Untimed writes before the timed ones. */
constexpr std::size_t kWarm = 200;
/** @brief Rounds; each figure is the best of them (contamination is one-sided). */
constexpr int kRounds = 5;

/** @brief The session's link name. */
constexpr std::string_view kSession = "session";
/** @brief The target vertex and its field, as the host driver names them. */
constexpr std::string_view kTarget = "/dev/ctl";
constexpr std::string_view kField = "/dev/ctl:settings.app.kp";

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
 * its timed writes (@ref result_bytes), as in the remote-write arms: every write of a row is the
 * same frame, and an ERROR reply carries a STATUS a RESULT does not. A length compare keeps a
 * parse out of the timed span.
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

/** @brief A VALUE TLV of @p n bytes, every one @p fill. */
bool value_of(bytes_t& out, std::size_t n, std::uint8_t fill) {
    bytes_t payload(tr::mem::heap_source());
    if (!payload.resize_for_overwrite(n)) return false;
    std::memset(payload.data(), fill, n);
    return tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, {}, tr::mem::as_span(payload));
}

/**
 * @brief `FWD{ op=WRITE, dst=/dev/ctl, FIELD settings.app.kp, src=client/q1, VALUE }`, the
 *        payload @p n bytes of 0xAB: the host driver's `field` request, children in its order.
 */
bool field_write_request(bytes_t& out, std::size_t n) {
    bytes_t dst(tr::mem::heap_source()), names(tr::mem::heap_source()), src(tr::mem::heap_source()),
        body(tr::mem::heap_source());
    const std::byte op{static_cast<std::uint8_t>(tr::graph::fwd_op_t::WRITE)};
    return tr::wire::emit_path_segment(dst, "dev") && tr::wire::emit_path_segment(dst, "ctl") &&
           tr::wire::emit_name(names, "settings") && tr::wire::emit_name(names, "app") &&
           tr::wire::emit_name(names, "kp") && tr::wire::emit_path_segment(src, "client") &&
           tr::wire::emit_path_segment(src, "q1") &&
           tr::wire::emit_tlv(body, tr::wire::type_t::VALUE, {},
                              std::span<const std::byte>(&op, 1)) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::PATH, {}, tr::mem::as_span(dst)) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::FIELD, {.pl = true},
                              tr::mem::as_span(names)) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::PATH, {}, tr::mem::as_span(src)) &&
           value_of(body, n, 0xAB) &&
           tr::wire::emit_tlv(out, tr::wire::type_t::FWD, {.pl = true}, tr::mem::as_span(body));
}

/** @brief A reply's kind and, for an ERROR, its registered status code. */
struct reply_read_t {
    int kind = -1;          /**< @brief The `kind` byte; -1 when the reply did not parse. */
    std::uint16_t code = 0; /**< @brief `STATUS{ERROR{code}}`'s code; 0 for a RESULT. */
};

/** @brief Read @p reply as a REPLY (RFC-0004 §B: op, dst, src, kind, then STATUS{ERROR{code}}). */
reply_read_t read_reply(std::span<const std::byte> reply) {
    reply_read_t out;
    const auto root = tr::wire::tlv_node_t::over(reply, tr::mem::heap_source());
    if (!root) return out;
    std::size_t i = 0;
    for (const tr::wire::tlv_node_t k : root->children()) {
        const auto p = k.payload();
        if (i == 3 && !p.empty()) out.kind = std::to_integer<std::uint8_t>(p[0]);
        if (i++ != 4) continue;
        for (const tr::wire::tlv_node_t err : k.children())
            for (const tr::wire::tlv_node_t code : err.children())
                if (code.payload().size() == 2)
                    out.code = static_cast<std::uint16_t>(
                        std::to_integer<std::uint16_t>(code.payload()[0]) |
                        std::to_integer<std::uint16_t>(code.payload()[1]) << 8);
    }
    return out;
}

/** @brief True when `kp` holds at least @p n bytes and its last byte is @p fill. */
bool kp_holds(const graph_t& g, std::size_t n, std::uint8_t fill) {
    const auto held = g.read(path_t(kField));
    if (!held) return false;
    const tr::view::view_t flat = held->get()->flatten();
    return flat.bytes().size() >= n && flat.bytes().back() == std::byte{fill};
}

/** @brief One row's shape. */
struct row_t {
    const char* name;
    std::size_t payload;
};

constexpr row_t kRows[] = {
    {"field-write-ack-64", 64},
    {"field-write-ack-64-aa", 64},
    {"field-write-ack-1k", 1024},
    {"field-write-ack-4k", 4096},
};
constexpr std::size_t kRowCount = sizeof(kRows) / sizeof(kRows[0]);

/** @brief One row's figures for one round, in cycles, and its request's size. */
struct cell_t {
    bool ran = false;
    std::uint32_t p50 = 0, p99 = 0;
    std::size_t request_bytes = 0;
    /** @brief The status of the one ERROR that answered the checked write; 0 when none did. */
    std::uint16_t error_code = 0;
};

/** @brief Run one row once: a fresh node, @ref kWarm untimed writes, @ref kIters timed. */
cell_t run_row(const row_t& row, std::vector<std::uint32_t>& lat, std::uint32_t bracket) {
    cell_t c;
    node_holder_t holder;
    node_t& node = holder.get();
    graph_t& g = node.graph;
    session_link_t& link = node.link;
    if (!node.router.attach_link(kSession, link)) return c;
    const auto v = g.register_vertex(path_t(kTarget), tr::graph::role_t::STORED_VALUE);
    if (!g.set_policy(v, {.app_fields =
                              tr::graph::app_fields_decl_t{
                                  {.name = "kp", .access = tr::graph::app_access_t::RW}}})
             .has_value())
        return c;

    bytes_t request(tr::mem::heap_source());
    if (!field_write_request(request, row.payload)) return c;
    const std::span<const std::byte> req = tr::mem::as_span(request);
    for (std::size_t i = 0; i < kWarm; ++i) (void)link.arrive(req);

    // One write, checked as the host driver checks it: exactly one RESULT, the payload in `kp`,
    // the vertex's own value unwritten. Its length is what the timed replies are matched
    // against.
    link.sends = 0;
    link.keep = true;
    (void)link.arrive(req);
    link.keep = false;
    const reply_read_t reply = read_reply(tr::mem::as_span(link.last));
    if (link.sends == 1 && reply.kind == static_cast<int>(tr::graph::reply_kind_t::ERROR))
        c.error_code = reply.code;  // answered once, and refused: the row says so
    if (link.sends != 1 || reply.kind != static_cast<int>(tr::graph::reply_kind_t::RESULT) ||
        !kp_holds(g, row.payload, 0xAB) || g.read(path_t(kTarget)).has_value())
        return c;
    link.result_bytes = link.last.size();

    // Reset `kp` to a payload the timed writes do not carry, so the read-back below sees only
    // what they applied.
    bytes_t reset(tr::mem::heap_source());
    if (!value_of(reset, row.payload, 0x00) ||
        !g.write(path_t(kField), own(tr::mem::as_span(reset))).has_value() ||
        !kp_holds(g, row.payload, 0x00))
        return c;

    link.sends = 0;
    link.results = 0;
    lat.clear();
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t t0 = cycles();
        (void)link.arrive(req);
        const std::uint32_t t1 = cycles();
        lat.push_back(t1 - t0 - bracket);
    }
    // Every timed write answered by a RESULT, and applied: `kp` ends in the written 0xAB.
    if (link.sends != kIters || link.results != kIters || !kp_holds(g, row.payload, 0xAB)) return c;

    std::sort(lat.begin(), lat.end());
    c.p50 = lat[lat.size() / 2];
    c.p99 = lat[std::min(lat.size() - 1, lat.size() * 99 / 100)];
    c.request_bytes = request.size();
    c.ran = true;
    return c;
}

}  // namespace

void tr::bench::field_write_arms(table_t& out) {
    const std::uint32_t mhz = esp_rom_get_cpu_ticks_per_us();
    const std::uint32_t bracket = measure_bracket();
    const auto ns = [mhz](std::uint64_t cyc) { return static_cast<unsigned>(cyc * 1000 / mhz); };

    // Static, not on the caller's task stack; reset for every run.
    static cell_t best[kRowCount];
    static bool refused[kRowCount];
    static std::uint16_t error_code[kRowCount];
    std::fill(std::begin(best), std::end(best), cell_t{});
    std::fill(std::begin(refused), std::end(refused), false);
    std::fill(std::begin(error_code), std::end(error_code), std::uint16_t{0});
    std::vector<std::uint32_t> lat;
    lat.reserve(kIters);
    for (int r = 0; r < kRounds; ++r) {
        for (std::size_t j = 0; j < kRowCount; ++j) {
            const cell_t c = run_row(kRows[j], lat, bracket);
            refused[j] = refused[j] || !c.ran;
            error_code[j] = c.error_code != 0 ? c.error_code : error_code[j];
            best[j].p50 = best[j].ran ? std::min(best[j].p50, c.p50) : c.p50;
            best[j].p99 = best[j].ran ? std::min(best[j].p99, c.p99) : c.p99;
            best[j].request_bytes = std::max(best[j].request_bytes, c.request_bytes);
            best[j].ran = best[j].ran || c.ran;
            vTaskDelay(1);  // let the idle task run between rows
        }
    }

    out.put(
        "\n## Acknowledged field write (#3284): WRITE /dev/ctl :settings.app.kp, request in, "
        "acknowledgement out\n\n");
    out.put(
        "cpu %u MHz, src client/q1, %d rounds x %u timed writes per row (best of rounds), "
        "cycle-counter bracket %" PRIu32 " cycles (subtracted)\n\n",
        static_cast<unsigned>(mhz), kRounds, static_cast<unsigned>(kIters), bracket);
    out.put("| row | payload B | request B | p50 cyc | p99 cyc | p50 ns | p99 ns |\n");
    out.put("|---|--:|--:|--:|--:|--:|--:|\n");
    for (std::size_t j = 0; j < kRowCount; ++j) {
        const cell_t& c = best[j];
        if (refused[j] && error_code[j] != 0) {
            out.put(
                "| %s | %u | REFUSED by the node: the checked write was answered by exactly one "
                "ERROR, status 0x%04x%s; no figures | | | | |\n",
                kRows[j].name, static_cast<unsigned>(kRows[j].payload),
                static_cast<unsigned>(error_code[j]),
                error_code[j] == std::to_underlying(tr::wire::err_t::FLOW_BACKPRESSURE)
                    ? " (tr::flow::backpressure)"
                    : "");
            continue;
        }
        if (refused[j]) {
            out.put(
                "| %s | %u | REFUSED: in some round a write was not answered by exactly one "
                "RESULT, or kp did not hold the written payload; no figures | | | | |\n",
                kRows[j].name, static_cast<unsigned>(kRows[j].payload));
            continue;
        }
        out.put("| %s | %u | %u | %" PRIu32 " | %" PRIu32 " | %u | %u |\n", kRows[j].name,
                static_cast<unsigned>(kRows[j].payload), static_cast<unsigned>(c.request_bytes),
                c.p50, c.p99, ns(c.p50), ns(c.p99));
    }
    const tr::mem::source_stats_t arena = tr::mem::default_root().stats();
    out.put(
        "\ndefault root: %u B, %u B carved, %u draws refused (largest %u B). A refused row "
        "with refused draws here did not fit this root.\n",
        static_cast<unsigned>(arena.capacity), static_cast<unsigned>(arena.in_use),
        static_cast<unsigned>(arena.refused), static_cast<unsigned>(arena.largest_refused));
}
