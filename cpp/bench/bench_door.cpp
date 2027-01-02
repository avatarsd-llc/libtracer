/**
 * @file
 * @brief #3441 (the door sends head and payload as spans): what one host-API WRITE through a
 *        door costs the writing node, from `graph_t::write` to the link's gathered send.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * One operation is `graph_t::write(path_object, payload)` on `/net/sink/b/x`, a path below the
 * connection vertex of a mounted link: the local walk misses, and the door finds its hop by
 * the forward path's descent over the key and hands the frame to a link whose gathered send
 * keeps nothing (#3714: no ingress re-entry). The path object never learns a chain here (the
 * link answers nothing), so every write is the canonical hop. The write asks for no reply, so
 * nothing is armed: the row prices the real-time door path (a control loop's write to a remote
 * vertex) and not a link's copy.
 *
 * Payloads are one `VALUE` TLV of 64 B, 1 KiB, 4 KiB, 16 KiB and 70 KiB (past the u16 length,
 * so the FWD header takes its u32 form). A door that copies the payload into its frame grows
 * with the size; one that gathers the caller's blocks stays flat. The source is the same on
 * both sides of #3441, so an A/B across it runs one file.
 *
 * The `NOTE` line carries the retired instructions per operation (`instr_count.hpp`; absent where
 * the host refuses the counter), which is load-independent and is the number to compare. The
 * RESULT row's rate is wall-clock and is only as good as the host's clock.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <vector>

#include "bench_common.hpp"
#include "instr_count.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/tlv_emit.hpp"

namespace {

using tr::net::fwd_router_t;

/** @brief A link whose sends keep nothing: it counts the frames and their bytes. */
class sink_link_t final : public tr::net::transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        ++frames;
        bytes += frame.size();
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        ++frames;
        for (const auto& s : iov) bytes += s.size();
    }
    std::size_t frames = 0; /**< @brief Frames handed down. */
    std::size_t bytes = 0;  /**< @brief Their bytes. */
};

/** @brief Operations per instruction-count sample. */
constexpr std::size_t kInstrOps = 20'000;

/** @brief Measure and report one payload size. */
void run_size(std::size_t body) {
    tr::graph::graph_t g;
    fwd_router_t r{g, tr::net::boot_epoch_t{1}};
    sink_link_t link;
    (void)r.attach_link("net/sink/b", link);
    auto dst = g.make_path("/net/sink/b/x");
    if (!dst) {
        std::printf("WARN mode=door-write size=%zu the path did not parse\n", body);
        return;
    }
    std::vector<std::byte> raw(body, std::byte{0xAB});
    std::vector<std::byte> tlv;
    tr::wire::emit_tlv(tlv, tr::wire::type_t::VALUE, {}, raw);
    const std::optional<tr::view::view_t> payload = tr::view::over_bytes(tlv);
    if (!payload) {
        std::printf("WARN mode=door-write size=%zu payload draw refused\n", body);
        return;
    }
    // Checked outside the measured window: one frame reaches the link, payload included.
    if (!g.write(*dst, *payload).has_value() || link.frames != 1 || link.bytes <= tlv.size())
        std::printf("WARN mode=door-write size=%zu the frame did not reach the link\n", body);

    const auto op = [&] {
        bool ok = g.write(*dst, *payload).has_value();
        bench::do_not_optimize(ok);
    };
    const bench::batch_timing_t t = bench::time_batches(op, 100'000'000);
    bench::emit_batch("libtracer", "door-write", tlv.size(), 1, 1, t.ops_per_s, t.ops_per_s,
                      t.ops_per_s * static_cast<double>(tlv.size()) / 1e6, t);

    bench::instr_counter_t instr;
    if (!instr.available()) return;
    instr.start();
    for (std::size_t i = 0; i < kInstrOps; ++i) op();
    const std::uint64_t n = instr.stop();
    std::printf("NOTE mode=door-write size=%zu instr_per_op=%llu\n", tlv.size(),
                static_cast<unsigned long long>(n / kInstrOps));
}

}  // namespace

int main() {
    for (const std::size_t body : {std::size_t{64}, std::size_t{1024}, std::size_t{4096},
                                   std::size_t{16384}, std::size_t{70000}})
        run_size(body);
    return 0;
}
