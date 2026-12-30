/**
 * @file
 * @brief Shared scaffolding for the TWO-PROCESS network benchmark (libtracer-UDP vs Zenoh-UDP).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The publisher and subscriber are separate processes on localhost;
 * each message's payload self-identifies its phase and carries a send timestamp,
 * so the subscriber needs no out-of-band coordination and tolerates UDP drops.
 *
 * payload = [ send_ts : 8 bytes LE bench::wire_stamp() ][ phase : 1 byte ][ filler ]
 *   phase 0 = latency  (publisher paces these → no queueing; one-way latency)
 *   phase 1 = throughput (publisher blasts these; rate = count / span)
 *   phase 2 = EOF      (end of this size; subscriber prints the RESULT)
 *
 * The stamp is the host's shared TSC (bench::wire_stamp), and the subscriber ages it with
 * bench::wire_ns at its own calibrated rate, so one-way latency is valid across the two
 * processes on one machine; a stamp later than its receipt refuses the run.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bench_common.hpp"

namespace bench::net {

/**
 * @brief The payload sizes of a datagram transport (UDP): every power of two from 64 B to
 *        32 KiB, and 16 B, so the published curve has a point at 1, 4 and 16 KiB (#3424).
 *
 * Every size is at least 9 bytes (timestamp and phase). 32 KiB is the largest power of two
 * under the IPv4 datagram limit of 65507 payload bytes; the bench's UDP links take
 * `kMaxDatagram` frames, so no size is refused.
 */
inline constexpr std::size_t kSizes[] = {16,   64,   128,  256,   512,  1024,
                                         2048, 4096, 8192, 16384, 32768};

/**
 * @brief The payload sizes of a stream transport (TCP, WebSocket): @ref kSizes, then 64 KiB.
 *
 * The 64 KiB row is the payload ladder's top (#1907), and the size where a per-byte cost on a
 * stream path, such as the WebSocket unmask, is most of a frame (#1927). It runs after every
 * @ref kSizes row, so no existing row moves. UDP keeps @ref kSizes: a 64 KiB datagram is over
 * the IPv4 limit of 65507 payload bytes, and the Zenoh UDP rows stay on the same sizes as
 * libtracer's.
 */
inline constexpr std::size_t kStreamSizes[] = {16,   64,   128,  256,   512,   1024,
                                               2048, 4096, 8192, 16384, 32768, 65536};

/**
 * @brief The payload sizes a `<proto>` run sweeps, on both engines.
 * @param proto `udp`, `tcp` or `ws`.
 * @return @ref kSizes for `udp`, @ref kStreamSizes otherwise.
 */
[[nodiscard]] inline std::span<const std::size_t> sizes_for(std::string_view proto) {
    if (proto == "udp") return kSizes;
    return kStreamSizes;
}

/**
 * @brief Paced latency probes per payload size — the sample count behind that size's percentiles.
 *
 * 4000 is the historical default and it is BELOW @ref bench::kTailSampleFloor: at n=4000 the
 * p999 is the 4th-largest sample of the run, which is a draw and not an estimate. The p50 and
 * p99 are unaffected (p99 at n=4000 still has 39 samples above it), so the default is left
 * alone and the knob below is what a tail measurement turns up.
 *
 * `LIBTRACER_BENCH_LAT_MSGS` overrides it. At @ref kPaceNs the cost is linear and cheap:
 * 4000 probes is 0.6 s per size, 10000 is 1.5 s, so clearing the floor adds about 0.9 s per
 * size: 9.9 s to a UDP publisher run (11 sizes), 10.8 s to a TCP or WebSocket one (12, see
 * @ref sizes_for). Raise `run_net.sh`'s `timeout` alongside it.
 */
[[nodiscard]] inline std::size_t latency_msgs() {
    const char* const env = std::getenv("LIBTRACER_BENCH_LAT_MSGS");
    if (env == nullptr) return 4000;
    const auto v = std::strtoull(env, nullptr, 10);
    return v > 0 ? static_cast<std::size_t>(v) : 4000;
}

/** @brief The fewest throughput messages a size's blast sends; the whole count at 1 KiB and up. */
inline constexpr std::size_t kThroughputMsgs = 20000;

/**
 * @brief The fewest payload bytes a size's throughput blast carries: @ref kThroughputMsgs at
 *        1 KiB (#2199).
 *
 * A fixed count made the small-size phases too short to time. 20000 messages of 16 B finish
 * in a few milliseconds, so one scheduling hiccup on either process was a large share of the
 * window, and the receiver's MB/s at 16 B and 256 B swung by about 24% between runs of one
 * binary while the 1 KiB and 8 KiB rows held within 1%. Every size now carries at least the
 * bytes the 1 KiB row always has, so no row's window is shorter than the shortest stable one.
 */
inline constexpr std::size_t kThroughputMinBytes = kThroughputMsgs * 1024;

/**
 * @brief Throughput messages a blast of @p size-byte payloads sends: @ref kThroughputMsgs, or
 *        more at a small size so the blast carries @ref kThroughputMinBytes (#2199).
 * @param size the payload size in bytes, at least 1.
 * @return 1280000 at 16 B, 80000 at 256 B, 20000 at 1 KiB and above.
 */
[[nodiscard]] constexpr std::size_t throughput_msgs(std::size_t size) {
    const std::size_t by_bytes = (kThroughputMinBytes + size - 1) / size;
    return by_bytes > kThroughputMsgs ? by_bytes : kThroughputMsgs;
}
static_assert(throughput_msgs(16) == 1280000 && throughput_msgs(256) == 80000 &&
              throughput_msgs(1024) == kThroughputMsgs && throughput_msgs(8192) == kThroughputMsgs);
inline constexpr std::uint64_t kPaceNs = 150000;  // 150 µs between latency sends
/**
 * @brief Pause after each size's throughput blast so its backlog fully drains before the next
 *        size's PACED latency probes — otherwise, on an ordered transport (TCP/WS), the latency
 *        samples queue behind the still-draining blast and read as milliseconds, not µs.
 */
inline constexpr std::uint64_t kDrainMs = 600;

enum Phase : std::uint8_t { kLatency = 0, kThroughput = 1, kEof = 2 };

/** @brief Fill `out` (size S) with a fresh message of the given phase. */
inline void make_payload(std::vector<std::uint8_t>& out, std::size_t S, Phase phase) {
    out.assign(S, 0xAB);
    const std::uint64_t ts = wire_stamp();
    for (int i = 0; i < 8; ++i) out[static_cast<std::size_t>(i)] = (ts >> (8 * i)) & 0xFF;
    out[8] = static_cast<std::uint8_t>(phase);
}

inline std::uint64_t read_ts(std::span<const std::byte> p) {
    std::uint64_t ts = 0;
    for (std::size_t i = 0; i < 8 && i < p.size(); ++i)
        ts |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[i])) << (8 * i);
    return ts;
}

/**
 * @brief Subscriber-side accumulator.
 *
 * Mutated only on the single receive thread. `mode`
 * tags the transport (e.g. `net-udp`) so the two-process transport benches share the
 * in-process RESULT parser; it defaults to `net` for the legacy single-transport use.
 */
struct SubState {
    explicit SubState(std::string sys, std::string mode = "net")
        : system(std::move(sys)), mode(std::move(mode)) {}
    std::string system;
    std::string mode;
    std::size_t cur_size = 0;
    Latency lat;
    std::uint64_t thru_first = 0, thru_last = 0, thru_count = 0;

    /**
     * @brief Feed one received payload (raw application bytes).
     *
     * Closes the size (@ref finish) on EOF, or when a payload of the next size arrives before
     * any of the current size's EOF markers did. A blast can overflow the receive buffer and
     * drop all eight markers; the size's samples were still taken at that size, so its row is
     * printed instead of being folded into the next size's row (#3424).
     */
    void on_payload(std::span<const std::byte> p) {
        if (p.size() < 9) return;
        const std::uint64_t now = now_ns();
        const std::uint64_t wire_now = wire_stamp();
        const std::uint64_t ts = read_ts(p);
        const auto phase = static_cast<Phase>(std::to_integer<std::uint8_t>(p[8]));
        if (phase == kEof || p.size() != cur_size) finish(phase == kEof);
        if (phase == kEof) return;
        cur_size = p.size();
        if (phase == kLatency) {
            lat.add(wire_ns(ts, wire_now));  // one-way
        } else {                             // throughput
            if (thru_count == 0) thru_first = now;
            thru_last = now;
            ++thru_count;
        }
    }

    /**
     * @brief Close the current size: print its RESULT and reset. Nothing to do when none is open.
     *
     * The subscriber also calls it once its stream has gone quiet: no later size follows the
     * last one, so when all eight of its EOF markers are lost only this prints its row (#3601).
     * @param eof an EOF marker closed the size; without one a NOTE on stderr names it.
     */
    void finish(bool eof = false) {
        if (cur_size == 0) return;
        if (!eof)
            std::fprintf(stderr, "NOTE %s %s size=%zu ended without an EOF marker\n",
                         system.c_str(), mode.c_str(), cur_size);
        if (thru_count) {
            const double secs = (thru_last - thru_first) / 1e9;
            const double mps = secs > 0 ? thru_count / secs : 0;
            // Summarize ONCE: summarize() sorts in place, and calling it twice would
            // re-sort an already-sorted vector for no reason and, worse, invite the two
            // lines to disagree if the collector were ever mutated between them.
            const Latency::Summary s = lat.summarize();
            emit(system.c_str(), mode.c_str(), cur_size, 1, 1, mps, mps,
                 thru_count * static_cast<double>(cur_size) / (secs > 0 ? secs : 1) / 1e6, s);
            emit_tail(system.c_str(), mode.c_str(), cur_size, 1, 1, s);
        }
        cur_size = 0;
        thru_first = thru_last = thru_count = 0;
        lat = Latency{};
    }
};

}  // namespace bench::net
