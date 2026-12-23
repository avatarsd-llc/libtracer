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
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bench_common.hpp"
#include "instr_count.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"

namespace {

using tr::graph::graph_t;
using tr::net::fwd_router_t;
using tr::wire::opt_t;
using tr::wire::type_t;
using bytes_t = std::vector<std::byte>;

/** @brief The link's name, which is also the subject the `-acl` arm grants. */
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
 * @brief The session's link: requests go up through the transport's delivery slot, and the
 *        acknowledgements the router sends back are counted, and kept only when asked.
 */
struct session_link_t : tr::net::transport_t {
    std::size_t sends = 0;
    bool keep = false;
    bytes_t last;

    void send(std::span<const std::byte> frame) override {
        ++sends;
        if (keep) last.assign(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        ++sends;
        if (!keep) return;
        last.clear();
        for (const auto part : iov) last.insert(last.end(), part.begin(), part.end());
    }
    /** @brief Hand one whole request up, as the WebSocket server hands up a message. */
    bool arrive(std::span<const std::byte> request) {
        return rx_.deliver_rope(
            tr::view::rope_t{tr::view::view_t::over(tr::view::borrow_const(request))});
    }
};

/** @brief The `-acl` arm's subject resolver: the caller context is the subject token. */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller,
                                                       tr::mem::bytes_t& out, std::uint64_t&) {
    if (!out.append(reinterpret_cast<const std::byte*>(caller.data()), caller.size()))
        return std::unexpected(tr::wire::err_t::ACCESS_DENIED);
    return {};
}

/** @brief Make @p g ACL-enforcing and grant the link WRITE on @p path. */
void grant_write(graph_t& g, const std::string& path) {
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    const auto* sp = reinterpret_cast<const std::byte*>(kLink.data());
    const tr::graph::ace_t ace{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = 0,
        .subject = std::span<const std::byte>(sp, kLink.size()),
        .access_mask = static_cast<std::uint32_t>(tr::graph::acl_right_t::WRITE),
        .expires_ns = 0,
    };
    const bytes_t acl = tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1));
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(acl.size());
    std::copy(acl.begin(), acl.end(), seg->bytes.begin());
    (void)g.write(tr::graph::path_t(path + ":acl"), tr::view::view_t::over(std::move(seg)));
}

/** @brief A TLV of @p type over @p body. */
bytes_t tlv(type_t type, std::span<const std::byte> body, opt_t opt = {}) {
    bytes_t out;
    tr::wire::emit_tlv(out, type, opt, body);
    return out;
}

/** @brief A WRITE request: `FWD{ op=WRITE, dst, src=client/q1, VALUE payload }`. */
bytes_t write_request(std::span<const std::byte> dst_body, std::size_t payload) {
    bytes_t src_body;
    (void)tr::wire::emit_path_segment(src_body, "client");
    (void)tr::wire::emit_path_segment(src_body, "q1");
    const std::byte op{static_cast<std::uint8_t>(tr::graph::fwd_op_t::WRITE)};
    bytes_t children = tlv(type_t::VALUE, std::span<const std::byte>(&op, 1));
    for (const bytes_t& child : {tlv(type_t::PATH, dst_body), tlv(type_t::PATH, src_body),
                                 tlv(type_t::VALUE, bytes_t(payload, std::byte{0xAB}))})
        children.insert(children.end(), child.begin(), child.end());
    return tlv(type_t::FWD, children, opt_t{.pl = true});
}

/** @brief The PAIR an acknowledgement's `src` names, when it is RESULT and names exactly one. */
std::optional<tr::wire::path_pair_t> acked_pair(std::span<const std::byte> reply) {
    const auto root = tr::wire::tlv_node_t::over(reply, tr::mem::heap_source());
    if (!root) return std::nullopt;
    // REPLY children: op, dst, src, kind, payload (RFC-0004 §B).
    std::vector<std::span<const std::byte>> c;
    for (const tr::wire::tlv_node_t n : root->children()) c.push_back(n.payload());
    if (c.size() < 4 || c[3].empty() ||
        std::to_integer<std::uint8_t>(c[3][0]) !=
            static_cast<std::uint8_t>(tr::graph::reply_kind_t::RESULT))
        return std::nullopt;
    if (c[2].size() != tr::wire::kPathPairRecordBytes) return std::nullopt;
    return tr::wire::path_pair_at(c[2], 0);
}

/** @brief Time one spelling at one point and print its rows. */
void run_point(std::size_t depth, std::size_t payload, bool acl, bool pair) {
    graph_t g;
    fwd_router_t router(g);
    session_link_t link;
    (void)router.attach_link(kLink, link);

    std::string path;
    bytes_t canonical;
    for (std::size_t i = 0; i < depth; ++i) {
        char seg[16];
        std::snprintf(seg, sizeof seg, "seg%05zu", i);
        path += '/';
        path += seg;
        (void)tr::wire::emit_path_segment(canonical, seg);
    }
    const auto v = g.register_vertex(tr::graph::path_t(path), tr::graph::role_t::STORED_VALUE);
    if (acl) grant_write(g, path);

    // The PAIR the client would hold is the one the canonical write's acknowledgement taught.
    const bytes_t teach = write_request(canonical, payload);
    link.keep = true;
    (void)link.arrive(teach);
    link.keep = false;
    const std::optional<tr::wire::path_pair_t> taught = acked_pair(link.last);
    const auto slot = g.vertex_slot(v);
    char mode[48];
    std::snprintf(mode, sizeof mode, "write-%s-d%zu%s", pair ? "pair" : "path", depth,
                  acl ? "-acl" : "");
    if (!taught || !slot || taught->index != slot->index) {
        std::printf("WARN mode=%s size=%zu the canonical write taught no PAIR — point skipped\n",
                    mode, payload);
        return;
    }
    bytes_t pair_body;
    pair_body.insert(pair_body.end(), {std::byte{0x00}, std::byte{0x16}, std::byte{0x08}});
    for (const std::uint32_t f : {taught->index, taught->generation})
        for (int i = 0; i < 4; ++i)
            pair_body.push_back(static_cast<std::byte>((f >> (8 * i)) & 0xFFu));

    const bytes_t& dst = pair ? pair_body : canonical;
    const bytes_t request = write_request(dst, payload);
    const auto write_once = [&] { (void)link.arrive(request); };
    for (int i = 0; i < 64; ++i) write_once();  // warm the slot, the LKV and the caches

    // Checked outside the timed window: one request, one RESULT, which re-teaches the PAIR.
    link.sends = 0;
    link.keep = true;
    write_once();
    link.keep = false;
    const std::size_t acks = link.sends;
    const std::optional<tr::wire::path_pair_t> again = acked_pair(link.last);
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
