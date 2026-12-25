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
 * The `field-read-*` rows time `READ /dev/ctl :settings.app.kp` with the same `src` against
 * the same node, `kp` holding the row's payload: request in, the RESULT carrying the field's
 * value out. A read row is REFUSED unless one read was answered by exactly one RESULT longer
 * than the payload, and every timed read by a RESULT of that length.
 *
 * The rows up to 4 KiB draw from the build's default root, the static arena on this target, as
 * a node built without a source does. The arena's census closes the section, so a refused size
 * says whether the arena was what refused it. The 16 KiB rows draw from a source of their own,
 * a 64 KiB arena root of the same class table (#3284): their 18 KiB-class blocks (the field's
 * stored copy and the value block a read answers with) are then carved there and released with
 * it, rather than staying carved in the default root, whose classes never return what they
 * carved, and starving the sections after this one. Its census, the 16 KiB section's peak, is
 * printed too.
 *
 * The cycle counter is read in this file only; the library reads no clock. The node (graph,
 * router, link) is in static storage, off the caller's stack (tr_bench_delivery.h).
 */

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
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
#include "libtracer/core/mem_arena.hpp"
#include "libtracer/core/mem_source_backend.hpp"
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

/** @brief The node one row runs against: graph, router, and the session's link, the graph on
 *         @p src and the router on @p planes. */
struct node_t {
    node_t(tr::mem::block_source_t& src, const tr::net::router_planes_t& planes)
        : graph(src), router(graph, planes) {}
    graph_t graph;
    session_link_t link;  // before the router, so the router is destroyed first
    tr::net::fwd_router_t router;
};

/** @brief The 16 KiB rows' own source: an arena root of this size, on the build's class table. */
constexpr std::size_t kOwnBytes = 65536;
/** @brief Rows of the class table that root keeps: those no larger than @ref kOwnBytes. */
constexpr std::size_t kOwnClasses = static_cast<std::size_t>(
    std::upper_bound(std::begin(tr::graph::config_t::kSizeClasses),
                     std::end(tr::graph::config_t::kSizeClasses), kOwnBytes) -
    std::begin(tr::graph::config_t::kSizeClasses));
using own_root_t = tr::mem::arena_root_t<tr::graph::guard_t, kOwnClasses>;

/** @brief The 16 KiB rows' own source, drawn from the heap for one row run and freed after it,
 *         so its census is that run's peak. */
struct own_source_t {
    alignas(64) std::byte region[kOwnBytes];
    std::array<void*, own_root_t::kHeads> heads{};
    own_root_t root{std::span<std::byte>(region),
                    std::span<const std::size_t, kOwnClasses>(
                        std::data(tr::graph::config_t::kSizeClasses), kOwnClasses),
                    std::span<void*, own_root_t::kHeads>(heads)};
    tr::mem::source_backend_t net{root.net()};
    /** @brief Router planes that draw nothing from the default root. */
    [[nodiscard]] tr::net::router_planes_t planes() noexcept {
        return {.link_src = &root, .rx = &root, .flat = &net, .egress = &net};
    }
};

/**
 * @brief The row's node, in static storage rather than on the caller's stack. One row runs at
 *        a time, so one slot is enough; the holder constructs on entry and destroys on exit.
 */
class node_holder_t {
   public:
    node_holder_t(tr::mem::block_source_t& src, const tr::net::router_planes_t& planes) noexcept
        : n_(*new(store_) node_t(src, planes)) {}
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
 *        With @p read, `FWD{ op=READ, dst=/dev/ctl, FIELD settings.app.kp, src=client/q1 }`.
 */
bool field_write_request(bytes_t& out, std::size_t n, bool read = false) {
    bytes_t dst(tr::mem::heap_source()), names(tr::mem::heap_source()), src(tr::mem::heap_source()),
        body(tr::mem::heap_source());
    const std::byte op{
        static_cast<std::uint8_t>(read ? tr::graph::fwd_op_t::READ : tr::graph::fwd_op_t::WRITE)};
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
           (read || value_of(body, n, 0xAB)) &&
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

/** @brief Set when a read of `kp` was refused for want of memory (BACKPRESSURE). */
bool g_readback_refused = false;

/** @brief True when `kp` holds at least @p n bytes and its last byte is @p fill. */
bool kp_holds(const graph_t& g, std::size_t n, std::uint8_t fill) {
    const auto held = g.read(path_t(kField));
    g_readback_refused =
        g_readback_refused || (!held && held.error() == tr::graph::status_t::BACKPRESSURE);
    if (!held) return false;
    const tr::view::view_t flat = held->get()->flatten();
    return flat.bytes().size() >= n && flat.bytes().back() == std::byte{fill};
}

/** @brief One row's shape. */
struct row_t {
    const char* name;
    std::size_t payload;
    bool read = false; /**< @brief Time field reads instead of writes. */
    bool own = false;  /**< @brief Draw from @ref own_source_t, not the default root. */
};

constexpr row_t kRows[] = {
    {"field-write-ack-64", 64},
    {"field-write-ack-64-aa", 64},
    {"field-write-ack-1k", 1024},
    {"field-write-ack-4k", 4096},
    {"field-write-ack-16k", 16384, false, true},
    {"field-read-64", 64, true},
    {"field-read-64-aa", 64, true},
    {"field-read-1k", 1024, true},
    {"field-read-4k", 4096, true},
    {"field-read-16k", 16384, true, true},
};
constexpr std::size_t kRowCount = sizeof(kRows) / sizeof(kRows[0]);

/** @brief One row's figures for one round, in cycles, and its request's size. */
struct cell_t {
    bool ran = false;
    std::uint32_t p50 = 0, p99 = 0;
    std::size_t request_bytes = 0;
    /** @brief The status of the one ERROR that answered the checked write; 0 when none did. */
    std::uint16_t error_code = 0;
    /** @brief A read of `kp` back was refused for want of memory. */
    bool readback_refused = false;
    /** @brief The row's own source could not be drawn from the heap. */
    bool no_own_source = false;
    /** @brief The own source's census at the end of the run (own rows only). */
    tr::mem::source_stats_t own{};
};

/** @brief Run one row once into @p c: a fresh node, @ref kWarm untimed writes, then @ref kIters
 *         timed writes (or reads). @p c is filled as the row's locals are torn down too. */
void run_row(const row_t& row, std::vector<std::uint32_t>& lat, std::uint32_t bracket, cell_t& c) {
    c = cell_t{};
    g_readback_refused = false;
    const std::unique_ptr<own_source_t> own_src(row.own ? new (std::nothrow) own_source_t
                                                        : nullptr);
    if (row.own && !own_src) {
        c.no_own_source = true;
        return;
    }
    node_holder_t holder(
        own_src ? static_cast<tr::mem::block_source_t&>(own_src->root) : tr::mem::default_root(),
        own_src ? own_src->planes() : tr::net::router_planes_t{});
    struct census_t {  // the own source's census, taken as the node is torn down
        cell_t& c;
        own_source_t* o;
        ~census_t() {
            c.readback_refused = g_readback_refused;
            if (o != nullptr) c.own = o->root.stats();
        }
    } census{c, own_src.get()};
    node_t& node = holder.get();
    graph_t& g = node.graph;
    session_link_t& link = node.link;
    if (!node.router.attach_link(kSession, link)) return;
    const auto v = g.register_vertex(path_t(kTarget), tr::graph::role_t::STORED_VALUE);
    if (!g.set_policy(v, {.app_fields =
                              tr::graph::app_fields_decl_t{
                                  {.name = "kp", .access = tr::graph::app_access_t::RW}}})
             .has_value())
        return;

    bytes_t request(tr::mem::heap_source());
    if (!field_write_request(request, row.payload)) return;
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
        return;
    link.result_bytes = link.last.size();

    // Reset `kp` to a payload the timed writes do not carry, so the read-back below sees only
    // what they applied.
    bytes_t reset(tr::mem::heap_source());
    if (!value_of(reset, row.payload, 0x00) ||
        !g.write(path_t(kField), own(tr::mem::as_span(reset))).has_value() ||
        !kp_holds(g, row.payload, 0x00))
        return;

    // A read row: `kp` holds the 0x00 payload; one read checked (exactly one RESULT, longer
    // than the payload, so it carries the value), and its length is what the timed replies
    // are matched against.
    bytes_t read_request(tr::mem::heap_source());
    if (row.read) {
        if (!field_write_request(read_request, row.payload, true)) return;
        link.sends = 0;
        link.keep = true;
        (void)link.arrive(tr::mem::as_span(read_request));
        link.keep = false;
        if (link.sends != 1 ||
            read_reply(tr::mem::as_span(link.last)).kind !=
                static_cast<int>(tr::graph::reply_kind_t::RESULT) ||
            link.last.size() <= row.payload)
            return;
        link.result_bytes = link.last.size();
    }
    const std::span<const std::byte> timed = row.read ? tr::mem::as_span(read_request) : req;

    link.sends = 0;
    link.results = 0;
    lat.clear();
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t t0 = cycles();
        (void)link.arrive(timed);
        const std::uint32_t t1 = cycles();
        lat.push_back(t1 - t0 - bracket);
    }
    // Every timed request answered by a RESULT; a write row's writes applied (`kp` ends in the
    // written 0xAB), a read row's left `kp` as it was.
    if (link.sends != kIters || link.results != kIters ||
        !kp_holds(g, row.payload, row.read ? 0x00 : 0xAB))
        return;

    std::sort(lat.begin(), lat.end());
    c.p50 = lat[lat.size() / 2];
    c.p99 = lat[std::min(lat.size() - 1, lat.size() * 99 / 100)];
    c.request_bytes = row.read ? read_request.size() : request.size();
    c.ran = true;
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
    static bool readback_refused[kRowCount];
    static bool no_own_source[kRowCount];
    static tr::mem::source_stats_t own[kRowCount];
    std::fill(std::begin(best), std::end(best), cell_t{});
    std::fill(std::begin(refused), std::end(refused), false);
    std::fill(std::begin(error_code), std::end(error_code), std::uint16_t{0});
    std::fill(std::begin(readback_refused), std::end(readback_refused), false);
    std::fill(std::begin(no_own_source), std::end(no_own_source), false);
    std::fill(std::begin(own), std::end(own), tr::mem::source_stats_t{});
    std::vector<std::uint32_t> lat;
    lat.reserve(kIters);
    for (int r = 0; r < kRounds; ++r) {
        for (std::size_t j = 0; j < kRowCount; ++j) {
            static cell_t c;
            run_row(kRows[j], lat, bracket, c);
            refused[j] = refused[j] || !c.ran;
            error_code[j] = c.error_code != 0 ? c.error_code : error_code[j];
            readback_refused[j] = readback_refused[j] || c.readback_refused;
            no_own_source[j] = no_own_source[j] || c.no_own_source;
            own[j].capacity = c.own.capacity;
            own[j].peak = std::max(own[j].peak, c.own.peak);
            own[j].refused += c.own.refused;
            own[j].largest_refused = std::max(own[j].largest_refused, c.own.largest_refused);
            best[j].p50 = best[j].ran ? std::min(best[j].p50, c.p50) : c.p50;
            best[j].p99 = best[j].ran ? std::min(best[j].p99, c.p99) : c.p99;
            best[j].request_bytes = std::max(best[j].request_bytes, c.request_bytes);
            best[j].ran = best[j].ran || c.ran;
            vTaskDelay(1);  // let the idle task run between rows
        }
    }

    out.put(
        "\n## Acknowledged field write and field read (#3284): WRITE / READ /dev/ctl "
        ":settings.app.kp, request in, reply out\n\n");
    out.put(
        "cpu %u MHz, src client/q1, %d rounds x %u timed requests per row (best of rounds), "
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
        if (refused[j] && no_own_source[j]) {
            out.put(
                "| %s | %u | NOT RUN: the heap could not serve the row's own %u B source; no "
                "figures | | | | |\n",
                kRows[j].name, static_cast<unsigned>(kRows[j].payload),
                static_cast<unsigned>(sizeof(own_source_t)));
            continue;
        }
        if (refused[j] && readback_refused[j]) {
            out.put(
                "| %s | %u | REFUSED: reading kp back was refused for want of memory "
                "(BACKPRESSURE), so the row could not be verified; no figures | | | | |\n",
                kRows[j].name, static_cast<unsigned>(kRows[j].payload));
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
    for (std::size_t j = 0; j < kRowCount; ++j) {
        if (!kRows[j].own) continue;
        out.put("%s, own source: %u B, peak %u B carved, %u draws refused (largest %u B).\n",
                kRows[j].name, static_cast<unsigned>(own[j].capacity),
                static_cast<unsigned>(own[j].peak), static_cast<unsigned>(own[j].refused),
                static_cast<unsigned>(own[j].largest_refused));
    }
}
