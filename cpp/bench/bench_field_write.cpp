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
#include "libtracer/core/frame.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"

namespace {

using tr::graph::graph_t;
using tr::net::fwd_router_t;
using tr::wire::opt_t;
using tr::wire::type_t;
using bytes_t = std::vector<std::byte>;

constexpr std::string_view kLink = "session";
constexpr double kDefaultBudgetSeconds = 1.0;

/** @brief Per-point time budget; `LIBTRACER_BENCH_SECONDS` shortens a local run. */
[[nodiscard]] double budget_seconds() {
    const char* const env = std::getenv("LIBTRACER_BENCH_SECONDS");
    if (env == nullptr) return kDefaultBudgetSeconds;
    const double v = std::strtod(env, nullptr);
    return v > 0.0 ? v : kDefaultBudgetSeconds;
}

/**
 * @brief The session's link: requests go up through its delivery slot, acknowledgements are
 *        counted and kept.
 *
 * @ref peer makes it a FLAT session server's link: every frame is delivered as one writer's,
 * whose subject the link spells `p<slot>~<gen>` as the stream servers do, so the terminus
 * derives a per-writer subject (`op_resolver_t::subject_for`) on every request.
 */
struct session_link_t : tr::net::transport_t {
    std::size_t sends = 0;
    bytes_t last;
    bool peer = false;

    [[nodiscard]] tr::net::peer_handle_t inbound_peer() const noexcept override {
        return peer ? tr::net::peer_handle_t{{.index = 3, .generation = 1}}
                    : tr::net::peer_handle_t{};
    }
    [[nodiscard]] std::string_view peer_subject(tr::net::peer_handle_t h,
                                                std::span<char> scratch) const override {
        if (!h.valid() || scratch.size() < 2) return {};
        char* const end = scratch.data() + scratch.size();
        scratch[0] = 'p';
        auto r = std::to_chars(scratch.data() + 1, end, h.index);
        if (r.ec != std::errc{} || r.ptr == end) return {};
        *r.ptr = '~';
        r = std::to_chars(r.ptr + 1, end, h.generation);
        if (r.ec != std::errc{}) return {};
        return {scratch.data(), static_cast<std::size_t>(r.ptr - scratch.data())};
    }

    void send(std::span<const std::byte> frame) override {
        ++sends;
        last.assign(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        ++sends;
        last.clear();
        for (const auto part : iov) last.insert(last.end(), part.begin(), part.end());
    }
    /** @brief Hand one whole request up, as a message-framed server does. */
    bool arrive(std::span<const std::byte> request) {
        return rx_.deliver_rope(
            tr::view::rope_t{tr::view::view_t::over(tr::view::borrow_const(request))});
    }
};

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

bytes_t tlv(type_t type, std::span<const std::byte> body, opt_t opt = {}) {
    bytes_t out;
    tr::wire::emit_tlv(out, type, opt, body);
    return out;
}

/** @brief `FWD{ op=WRITE, dst=/dev/ctl, [FIELD settings.app.kp], src, VALUE payload }`; for
 *         `field-read`, `FWD{ op=READ, dst=/dev/ctl, FIELD settings.app.kp, src }`. */
bytes_t write_request(arm_t arm, std::size_t payload) {
    bytes_t dst_body;
    (void)tr::wire::emit_path_segment(dst_body, "dev");
    (void)tr::wire::emit_path_segment(dst_body, "ctl");
    bytes_t src_body;
    if (arm != arm_t::FIELD_NOACK) {
        (void)tr::wire::emit_path_segment(src_body, "client");
        (void)tr::wire::emit_path_segment(src_body, "q1");
    }
    const bool read = arm == arm_t::FIELD_READ;
    const std::byte op{
        static_cast<std::uint8_t>(read ? tr::graph::fwd_op_t::READ : tr::graph::fwd_op_t::WRITE)};
    // Children in wire order: op, dst, the optional FIELD selector, src, payload.
    bytes_t children = tlv(type_t::VALUE, std::span<const std::byte>(&op, 1));
    const auto add = [&](const bytes_t& child) {
        children.insert(children.end(), child.begin(), child.end());
    };
    add(tlv(type_t::PATH, dst_body));
    if (arm != arm_t::VALUE) {
        bytes_t names;
        for (const char* n : {"settings", "app", "kp"}) tr::wire::emit_name(names, n);
        add(tlv(type_t::FIELD, names, opt_t{.pl = true}));
    }
    add(tlv(type_t::PATH, src_body));
    if (!read) add(tlv(type_t::VALUE, bytes_t(payload, std::byte{0xAB})));
    return tlv(type_t::FWD, children, opt_t{.pl = true});
}

/** @brief True when @p reply is a REPLY whose kind is RESULT (RFC-0004 §B: op, dst, src, kind). */
[[nodiscard]] bool is_result(std::span<const std::byte> reply) {
    const auto root = tr::wire::tlv_node_t::over(reply, tr::mem::heap_source());
    if (!root) return false;
    std::size_t i = 0;
    for (const tr::wire::tlv_node_t n : root->children()) {
        if (i++ != 3) continue;
        const auto p = n.payload();
        return !p.empty() && std::to_integer<std::uint8_t>(p[0]) ==
                                 static_cast<std::uint8_t>(tr::graph::reply_kind_t::RESULT);
    }
    return false;
}

/** @brief One node with the target declared, and the request one arm sends it. */
struct point_t {
    graph_t g;
    fwd_router_t router{g};
    session_link_t link;
    std::size_t payload;
    bytes_t request;

    point_t(arm_t arm, std::size_t payload)
        : payload(payload), request(write_request(arm, payload)) {
        link.peer = arm == arm_t::FIELD_PEER;
        (void)router.attach_link(kLink, link);
        const auto v =
            g.register_vertex(tr::graph::path_t("/dev/ctl"), tr::graph::role_t::STORED_VALUE);
        std::vector<tr::graph::app_field_t> table;
        table.push_back(
            tr::graph::app_field_t{.name = "kp", .access = tr::graph::app_access_t::RW});
        (void)g.set_policy(v, {.app_fields = table});
        // A read point reads a field that holds its payload.
        if (arm == arm_t::FIELD_READ) (void)link.arrive(write_request(arm_t::FIELD, payload));
    }

    /** @brief Warm the node, then check one write answers as the arm says; false if not. */
    [[nodiscard]] bool warm_and_check(arm_t arm) {
        for (int i = 0; i < 64; ++i) (void)link.arrive(request);
        link.sends = 0;
        link.last.clear();
        (void)link.arrive(request);
        const std::size_t want = arm == arm_t::FIELD_NOACK ? 0 : 1;
        // The write landed where the arm says: the field arms in `kp`, leaving the vertex's
        // own value unwritten; the value arm in the value, leaving `kp` unwritten.
        const bool field = arm != arm_t::VALUE;
        const bool in_kp = g.read(tr::graph::path_t("/dev/ctl:settings.app.kp")).has_value();
        const bool in_value = g.read(tr::graph::path_t("/dev/ctl")).has_value();
        // A read's RESULT carries the value, so it is longer than the payload.
        const bool carries = arm != arm_t::FIELD_READ || link.last.size() > payload;
        return link.sends == want && (want == 0 || is_result(link.last)) && carries &&
               in_kp == field && in_value != field;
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
        std::printf("WARN mode=%s size=%zu acks=%zu — not the point it names\n", arm_name(arm),
                    payload, p.link.sends);
        return;
    }
    const auto write_once = [&] { (void)p.link.arrive(p.request); };

    bench::instr_counter_t instr;
    constexpr std::size_t kInstrWrites = 1000;
    std::uint64_t instr_per_write = 0;
    if (instr.available()) {
        instr.start();
        measured_writes(p.link, p.request, kInstrWrites);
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
        measured_writes(p.link, p.request, batch);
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
            measured_writes(p.link, p.request, n);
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
