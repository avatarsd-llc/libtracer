/**
 * @file
 * @brief The Noise link arms (#2064): what one frame costs inside a
 *        `Noise_NNpsk0_25519_ChaChaPoly_SHA256` session over UDP, sender's seal to the
 *        receiver's delivery, and what one handshake costs, on the chip.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Two Noise links (`noise_link_t` over `udp_transport_t`, RFC-0033, reference/23) in this one
 * image talk over 127.0.0.1 through lwIP's loopback interface: a DIAL link, the initiator, and
 * a LISTEN link, the responder, as in the `noise_link` concept example. Both links put their
 * sockets on one `wait_module_t` that this file drives from the calling task with `run_once`,
 * so no library thread runs and every callback (the responder's handshake step, a receive, a
 * delivery) runs on the caller's task. The crypto is the build's backend, PSA over ESP-IDF's
 * mbedTLS (`CONFIG_LIBTRACER_NOISE_CRYPTO_PSA`); the bench gives no clock to the links, and
 * every deadline is configured as 0 (never due), so nothing is retransmitted while it runs.
 *
 * **Per frame.** One sample is one frame from `send` on the DIAL link (draw, seal, `sendto`)
 * through lwIP's loopback and the wait to the LISTEN link's receive, open and delivery into its
 * receiver, where the second cycle-counter read is taken. The frame is a VALUE TLV whose
 * payload is the row's payload size; the wire figure is the UDP datagram, that frame plus the
 * 25 bytes of type, nonce and tag. Each row runs on a fresh pair: one untimed handshake, one
 * request echoed back as the reply (so the session is acknowledged and the link is `UP`), then
 * untimed warm frames and the timed ones. A row is REFUSED unless the handshake completed, the
 * echo came back byte for byte, every frame was delivered exactly once with the bytes sent, and
 * neither link counted a refused handshake or a failed decrypt.
 *
 * **Handshake.** One sample runs from `dial` on a fresh pair (the initiator's ephemeral key and
 * first message) until the initiator holds the session after the second message, by which point
 * the responder already holds its own transport keys. Each sample's pair is then checked by one
 * request echoed back byte for byte, untimed; a pair that fails it refuses the row.
 *
 * Each figure is the best p50 and p99 of the rounds (contamination is one-sided); the frame
 * rows alternate within a round, and the 64 B row is repeated as an A/A row whose distance from
 * the first is the run's noise floor. The cycle counter is read in this file only. The links,
 * their hosts and the wait module are in static storage, off the caller's stack
 * (tr_bench_delivery.h); the X25519 steps run on the caller's stack.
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
#include <vector>

#include "esp_cpu.h"
#include "esp_idf_version.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "tr_bench_table.hpp"

#if CONFIG_LIBTRACER_NOISE_CRYPTO_PSA
#include "esp_netif.h"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/noise/transport_noise.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "psa/crypto.h"
#endif

namespace {

/** @brief Timed frames per row per round. */
constexpr std::size_t kIters = 2000;
/** @brief Untimed frames before the timed ones. */
constexpr std::size_t kWarm = 200;
/** @brief Timed handshakes per round. */
constexpr std::size_t kHandshakes = 20;
/** @brief Rounds; each figure is the best of them (contamination is one-sided). */
constexpr int kRounds = 5;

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

/** @brief One row's shape. */
struct row_t {
    const char* name;
    std::size_t payload;
};

constexpr row_t kRows[] = {
    {"noise-frame-64", 64},
    {"noise-frame-64-aa", 64},
    {"noise-frame-1k", 1024},
};
constexpr std::size_t kRowCount = sizeof(kRows) / sizeof(kRows[0]);

/** @brief One row's figures for one round, in cycles, and its datagram's size. */
struct cell_t {
    bool ran = false;
    std::uint32_t p50 = 0, p99 = 0;
    std::size_t wire_bytes = 0;
};

#if CONFIG_LIBTRACER_NOISE_CRYPTO_PSA

/** @brief Sort @p lat and fold its p50 and p99 into @p c. */
void percentiles(std::vector<std::uint32_t>& lat, cell_t& c) {
    std::sort(lat.begin(), lat.end());
    c.p50 = lat[lat.size() / 2];
    c.p99 = lat[std::min(lat.size() - 1, lat.size() * 99 / 100)];
    c.ran = true;
}

/** @brief Fold one round's @p c into the best-of-rounds @p best. */
void keep_best(cell_t& best, bool& refused, const cell_t& c) {
    refused = refused || !c.ran;
    best.p50 = best.ran ? std::min(best.p50, c.p50) : c.p50;
    best.p99 = best.ran ? std::min(best.p99, c.p99) : c.p99;
    best.wire_bytes = std::max(best.wire_bytes, c.wire_bytes);
    best.ran = best.ran || c.ran;
}

namespace noise = tr::net::noise;

/** @brief The bench's PSK. A node resolves its key from its own key store. */
constexpr std::uint8_t kBenchPsk[32] = {
    0x64, 0x65, 0x6c, 0x69, 0x76, 0x65, 0x72, 0x79, 0x2d, 0x62, 0x65, 0x6e, 0x63, 0x68, 0x2d, 0x6e,
    0x6f, 0x69, 0x73, 0x65, 0x2d, 0x70, 0x73, 0x6b, 0x2d, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36};

/** @brief The application's seams (`noise::link_host`): one PSK, PSA's random source. */
struct bench_host_t {
    noise::boot_counter_t counter{.boot = 1};
    bool resolve_psk(std::string_view ref, noise::key32_t& out) {
        if (ref != "bench-psk") return false;
        std::memcpy(out.data(), kBenchPsk, out.size());
        return true;
    }
    bool ephemeral(noise::key32_t& out) {
        return psa_generate_random(reinterpret_cast<std::uint8_t*>(out.data()), out.size()) ==
               PSA_SUCCESS;
    }
    std::uint64_t next_counter() { return counter.next(); }
};

using link_t =
    tr::net::noise_link_t<noise::default_crypto_t, bench_host_t, tr::net::udp_transport_t>;

/** @brief The largest frame a row sends, plus room: the UDP carrier's receive cap. */
constexpr std::size_t kMaxDatagram = 1024 + 64 + noise::kTransportOverhead;

/**
 * @brief A link's receiver: takes the delivery's cycle reading first, then checks the frame
 *        against the one sent and, while @ref echo is set, sends it back.
 */
struct sink_t {
    std::uint32_t t1 = 0;
    std::uint32_t got = 0;
    std::uint32_t bad = 0;
    std::span<const std::byte> expect{};
    tr::net::transport_t* back = nullptr;
    bool echo = false;
    void operator()(std::span<const std::byte> f) {
        t1 = cycles();
        ++got;
        bad += f.size() == expect.size() && std::memcmp(f.data(), expect.data(), f.size()) == 0 ? 0
                                                                                                : 1;
        if (echo) back->send(f);
    }
};

/** @brief The node's wait module, in static storage; built and torn down around the arm. */
alignas(tr::net::wait_module_t) std::byte g_wait_store[sizeof(tr::net::wait_module_t)];
tr::net::wait_module_t* g_wait = nullptr;

/** @brief A pair of links: the responder first, so the initiator can dial its port. */
struct pair_t {
    bench_host_t host_listen;
    bench_host_t host_dial;
    link_t listen;
    link_t dial;
    sink_t at_listen;
    sink_t at_dial;

    static tr::net::noise_config_t config() {
        return tr::net::noise_config_t{.psk_ref = "bench-psk"};
    }
    static tr::net::udp_config_t carrier() {
        return tr::net::udp_config_t{.max_frame = kMaxDatagram, .wait = g_wait};
    }
    pair_t()
        : listen(tr::net::conn_role_t::LISTEN, host_listen, config(), std::uint16_t{0},
                 std::string_view{}, std::uint16_t{0}, carrier()),
          dial(tr::net::conn_role_t::DIAL, host_dial, config(), std::uint16_t{0},
               std::string_view{"127.0.0.1"}, listen.ok() ? listen.carrier().local_port() : 0,
               carrier()) {
        at_listen.back = &listen;
        listen.set_receiver(at_listen);
        dial.set_receiver(at_dial);
    }
    bool ok() const { return listen.ok() && dial.ok(); }
    /** @brief Neither end refused a handshake or failed a decrypt. */
    bool clean() const {
        return listen.count(noise::counter_t::HANDSHAKE_FAILED) == 0 &&
               listen.count(noise::counter_t::DECRYPT_FAILED) == 0 &&
               dial.count(noise::counter_t::HANDSHAKE_FAILED) == 0 &&
               dial.count(noise::counter_t::DECRYPT_FAILED) == 0;
    }
};

/** @brief The pair in static storage; one at a time. */
class pair_holder_t {
   public:
    pair_holder_t() noexcept : p_(*new(store_) pair_t()) {}
    ~pair_holder_t() { p_.~pair_t(); }
    pair_holder_t(const pair_holder_t&) = delete;
    pair_holder_t& operator=(const pair_holder_t&) = delete;
    pair_t& get() noexcept { return p_; }

   private:
    alignas(pair_t) static inline std::byte store_[sizeof(pair_t)];
    pair_t& p_;
};

/** @brief Drive the wait until @p done holds; false after 50 passes of up to 20 ms find nothing. */
template <class Pred>
bool drive(Pred done) {
    for (int idle = 0; !done(); ++idle) {
        if (idle >= 50) return false;
        (void)g_wait->run_once(20);
    }
    return true;
}

/** @brief Handshake on @p p (untimed unless the caller times it). */
bool handshake(pair_t& p) {
    p.dial.dial();
    return drive([&p] { return p.dial.link_up(); });
}

/** @brief One request from the initiator, echoed back by the responder, byte for byte. */
bool round_trip(pair_t& p, std::span<const std::byte> frame) {
    p.at_listen.expect = frame;
    p.at_dial.expect = frame;
    p.at_listen.echo = true;
    const std::uint32_t before = p.at_dial.got;
    p.dial.send(frame);
    const bool back = drive([&p, before] { return p.at_dial.got != before; });
    p.at_listen.echo = false;
    return back && p.at_dial.bad == 0 && p.at_listen.bad == 0;
}

/** @brief A VALUE TLV of @p n bytes of @p fill. */
std::vector<std::byte> value_frame(std::size_t n, std::uint8_t fill) {
    std::vector<std::byte> payload(n, std::byte{fill});
    std::vector<std::byte> frame;
    tr::wire::emit_tlv(frame, tr::wire::type_t::VALUE, tr::wire::opt_t{}, payload);
    return frame;
}

/** @brief One frame row once: a fresh pair, @ref kWarm untimed frames, @ref kIters timed. */
cell_t run_frame_row(const row_t& row, std::vector<std::uint32_t>& lat, std::uint32_t bracket) {
    cell_t c;
    pair_holder_t holder;
    pair_t& p = holder.get();
    const std::vector<std::byte> frame = value_frame(row.payload, 0xA5);
    if (!p.ok() || !handshake(p) || !round_trip(p, frame)) return c;
    if (p.dial.state() != tr::net::link_state_t::UP) return c;

    sink_t& rx = p.at_listen;
    rx.got = 0;
    for (std::size_t i = 0; i < kWarm; ++i) {
        const std::uint32_t before = rx.got;
        p.dial.send(frame);
        if (!drive([&rx, before] { return rx.got != before; })) return c;
    }
    lat.clear();
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t before = rx.got;
        const std::uint32_t t0 = cycles();
        p.dial.send(frame);
        if (!drive([&rx, before] { return rx.got != before; })) return c;
        lat.push_back(rx.t1 - t0 - bracket);
    }
    if (rx.got != kWarm + kIters || rx.bad != 0 || !p.clean()) return c;
    percentiles(lat, c);
    c.wire_bytes = frame.size() + noise::kTransportOverhead;
    return c;
}

/** @brief The handshake row once: @ref kHandshakes fresh pairs, each timed and then checked. */
cell_t run_handshake_row(std::vector<std::uint32_t>& lat, std::uint32_t bracket) {
    cell_t c;
    const std::vector<std::byte> frame = value_frame(64, 0x5A);
    lat.clear();
    for (std::size_t i = 0; i < kHandshakes; ++i) {
        pair_holder_t holder;
        pair_t& p = holder.get();
        if (!p.ok()) return c;
        const std::uint32_t t0 = cycles();
        const bool held = handshake(p);
        const std::uint32_t t1 = cycles();
        if (!held || !round_trip(p, frame) || !p.clean()) return c;
        lat.push_back(t1 - t0 - bracket);
    }
    percentiles(lat, c);
    return c;
}

#endif  // CONFIG_LIBTRACER_NOISE_CRYPTO_PSA

}  // namespace

void tr::bench::noise_arms(table_t& out) {
    const std::uint32_t mhz = esp_rom_get_cpu_ticks_per_us();
    const std::uint32_t bracket = measure_bracket();
    const auto ns = [mhz](std::uint64_t cyc) { return static_cast<unsigned>(cyc * 1000 / mhz); };
    const auto us = [mhz](std::uint64_t cyc) { return static_cast<unsigned>(cyc / mhz); };

    // Static, not on the caller's task stack; reset for every run.
    static cell_t best[kRowCount];
    static bool refused[kRowCount];
    static cell_t hs_best;
    static bool hs_refused;
    std::fill(std::begin(best), std::end(best), cell_t{});
    std::fill(std::begin(refused), std::end(refused), false);
    hs_best = cell_t{};
    hs_refused = false;
    const char* why = "";

#if CONFIG_LIBTRACER_NOISE_CRYPTO_PSA
    // lwIP (the loopback interface the links talk over) and PSA; both calls are idempotent.
    (void)esp_netif_init();
    const bool started = psa_crypto_init() == PSA_SUCCESS;
    g_wait = new (g_wait_store) tr::net::wait_module_t();
    if (started && g_wait->ok()) {
        std::vector<std::uint32_t> lat;
        lat.reserve(kIters);
        for (int r = 0; r < kRounds; ++r) {
            for (std::size_t j = 0; j < kRowCount; ++j) {
                keep_best(best[j], refused[j], run_frame_row(kRows[j], lat, bracket));
                vTaskDelay(1);  // let the idle task run between rows
            }
            keep_best(hs_best, hs_refused, run_handshake_row(lat, bracket));
            vTaskDelay(1);
        }
        why =
            "in some round the handshake did not complete, the echo did not come back byte for "
            "byte, a frame was not delivered exactly once as sent, or a link counted a refused "
            "handshake or a failed decrypt; no figures";
    } else {
        std::fill(std::begin(refused), std::end(refused), true);
        hs_refused = true;
        why = "PSA crypto or the wait module did not start; no figures";
    }
    g_wait->~wait_module_t();
    g_wait = nullptr;
#else
    std::fill(std::begin(refused), std::end(refused), true);
    hs_refused = true;
    why = "this image is built without CONFIG_LIBTRACER_NOISE_CRYPTO_PSA; no figures";
#endif

    out.put("\n## Noise NNpsk0 over UDP (#2064): per-frame cost and handshake on ESP32-C6\n\n");
    out.put(
        "cpu %u MHz, ESP-IDF %s, crypto PSA, %d rounds x %u timed frames per row (best of "
        "rounds), cycle-counter bracket %" PRIu32 " cycles (subtracted)\n\n",
        static_cast<unsigned>(mhz), esp_get_idf_version(), kRounds, static_cast<unsigned>(kIters),
        bracket);
    out.put("| row | payload B | wire B | p50 cyc | p99 cyc | p50 ns | p99 ns |\n");
    out.put("|---|--:|--:|--:|--:|--:|--:|\n");
    for (std::size_t j = 0; j < kRowCount; ++j) {
        const cell_t& c = best[j];
        if (refused[j]) {
            out.put("| %s | %u | REFUSED: %s | | | | |\n", kRows[j].name,
                    static_cast<unsigned>(kRows[j].payload), why);
            continue;
        }
        out.put("| %s | %u | %u | %" PRIu32 " | %" PRIu32 " | %u | %u |\n", kRows[j].name,
                static_cast<unsigned>(kRows[j].payload), static_cast<unsigned>(c.wire_bytes), c.p50,
                c.p99, ns(c.p50), ns(c.p99));
    }
    out.put("\n| handshake | p50 cyc | p99 cyc | p50 us | p99 us |\n");
    out.put("|---|--:|--:|--:|--:|\n");
    if (hs_refused) {
        out.put("| nnpsk0-handshake | REFUSED: %s | | | |\n", why);
        return;
    }
    out.put("| nnpsk0-handshake | %" PRIu32 " | %" PRIu32 " | %u | %u |\n", hs_best.p50,
            hs_best.p99, us(hs_best.p50), us(hs_best.p99));
}
