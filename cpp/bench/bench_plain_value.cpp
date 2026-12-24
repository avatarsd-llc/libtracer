/**
 * @file
 * @brief #3286 (plain VALUE payload accessor): what reading a plain `VALUE` TLV's payload from a
 *        span costs through `wire::plain_value_payload` and through `wire::tlv_node_t::over`.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * One timed operation reads the payload of one `VALUE` TLV (no trailer) held in a stable buffer:
 *
 *  - `plain-value-over` — `tlv_node_t::over(bytes)`, then `payload()`: the grammar walk with
 *    its inline walk slots, for a TLV that has no children;
 *  - `plain-value-accessor` — `plain_value_payload(bytes)`: the grammar's one header parse;
 *  - `plain-value-over-aa` — the `over` arm again, the A/A row that shows the instrument's
 *    own spread at each point.
 *
 * Payloads are 4 B (a scalar), 64 B, 1 KiB, 4 KiB and 16 KiB. Neither arm reads a payload byte
 * without a CRC trailer, so both should be flat across sizes; the rows above 1 KiB are there to
 * show that. Every arm is checked outside its timed window to return the payload the frame
 * holds, else a `WARN` line says so. The `NOTE` line carries the retired instructions per read
 * (`instr_count.hpp`; absent where the host refuses the counter), which is load-independent;
 * the two arms are `noinline` so callgrind attributes each read to one function.
 * Read the RESULT rows with best-of-rounds (`best_of_rounds.py`), never a median of rounds.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "bench_common.hpp"
#include "instr_count.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/tlv_emit.hpp"

namespace {

using bytes_view = std::span<const std::byte>;

/** @brief The `over` arm: validate the frame as a node, then take its payload. */
[[nodiscard, gnu::noinline]] bytes_view via_over(bytes_view in) {
    const auto node = tr::wire::tlv_node_t::over(in);
    return node ? node->payload() : bytes_view{};
}

/** @brief The accessor arm. */
[[nodiscard, gnu::noinline]] bytes_view via_accessor(bytes_view in) {
    const auto p = tr::wire::plain_value_payload(in);
    return p ? *p : bytes_view{};
}

/** @brief Reads per instruction-count sample. */
constexpr std::size_t kInstrReads = 100'000;

/** @brief Time and report one arm at one payload size. */
template <typename Read>
void run_arm(const char* mode, bytes_view frame, std::size_t payload, Read read) {
    const bytes_view got = read(frame);
    if (got.size() != payload || got.data() != frame.data() + (frame.size() - payload))
        std::printf("WARN mode=%s size=%zu read the wrong payload\n", mode, payload);

    const auto op = [&] {
        bytes_view in = frame;
        bench::do_not_optimize(in);
        bytes_view out = read(in);
        bench::do_not_optimize(out);
    };
    const bench::batch_timing_t t = bench::time_batches(op, 100'000'000);
    bench::emit_batch("libtracer", mode, payload, 1, 1, t.ops_per_s, t.ops_per_s,
                      t.ops_per_s * static_cast<double>(payload) / 1e6, t);

    bench::instr_counter_t instr;
    if (!instr.available()) return;
    instr.start();
    for (std::size_t i = 0; i < kInstrReads; ++i) op();
    const std::uint64_t n = instr.stop();
    std::printf("NOTE mode=%s size=%zu batch=%zu instr_per_read=%llu\n", mode, payload, t.batch,
                static_cast<unsigned long long>(n / kInstrReads));
}

}  // namespace

int main() {
    for (const std::size_t payload : {std::size_t{4}, std::size_t{64}, std::size_t{1024},
                                      std::size_t{4096}, std::size_t{16384}}) {
        const std::vector<std::byte> body(payload, std::byte{0xAB});
        std::vector<std::byte> frame;
        tr::wire::emit_tlv(frame, tr::wire::type_t::VALUE, {}, body);
        // Alternate the arms at each point, so a drifting machine drifts through all three.
        run_arm("plain-value-over", frame, payload, via_over);
        run_arm("plain-value-accessor", frame, payload, via_accessor);
        run_arm("plain-value-over-aa", frame, payload, via_over);
    }
    return 0;
}
