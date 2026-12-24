/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Downstream consumer of the INSTALLED udp and noise modules alone (#3254): links
 * `libtracer::udp` and `libtracer::noise` and nothing else (see the sibling CMakeLists.txt). Two
 * Noise links over UDP on the loopback interface, one dialling the other, complete their
 * handshake and carry one frame, so the link fails if an exported module archive, or the crypto
 * library the package was configured with, is not found, and the run fails if the two do not
 * work together. The application's own steady clock drives both links' deadlines; the links read
 * none.
 */
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <libtracer/core/tlv_emit.hpp>
#include <libtracer/noise/transport_noise.hpp>
#include <libtracer/udp/transport_udp.hpp>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace noise = tr::net::noise;

/** @brief The application's key store, random source and counter: one pre-shared key. */
struct host_t {
    std::uint64_t state = 0x9E3779B97F4A7C15; /**< @brief The (test-grade) generator's state. */
    std::uint64_t counter = 0;                /**< @brief The last counter handed out. */

    /** @brief The key store: the one key, under the name "link-psk". */
    bool resolve_psk(std::string_view ref, noise::key32_t& out) {
        if (ref != "link-psk") return false;
        out.fill(std::byte{0x5A});
        return true;
    }
    /** @brief The ephemeral source. A real node draws these from its platform's entropy. */
    bool ephemeral(noise::key32_t& out) {
        for (std::size_t i = 0; i < out.size(); i += 8) {
            state += 0x9E3779B97F4A7C15;
            std::uint64_t z = state;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EB;
            z ^= z >> 31;
            std::memcpy(out.data() + i, &z, 8);
        }
        return true;
    }
    /** @brief The initiator counter. */
    std::uint64_t next_counter() { return ++counter; }
};

using link_t = tr::net::noise_link_t<noise::default_crypto_t, host_t, tr::net::udp_transport_t>;

/** @brief The application's clock: steady nanoseconds. */
std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

/** @brief What the listening end received. */
std::atomic<int> g_frames{0};

/** @brief The listening end's receiver. */
void on_frame(void*, std::span<const std::byte>) { g_frames.fetch_add(1); }

}  // namespace

int main() {
    const tr::net::noise_config_t config{.psk_ref = "link-psk",
                                         .retry = 20'000'000,
                                         .retry_cap = 200'000'000,
                                         .attempt = 2'000'000'000,
                                         .pending_expiry = 2'000'000'000};
    host_t host_a;
    host_t host_b;
    host_b.state = 0x2545F4914F6CDD1D;
    link_t b(tr::net::conn_role_t::LISTEN, host_b, config, std::uint16_t{0}, std::string_view{},
             std::uint16_t{0});
    link_t a(tr::net::conn_role_t::DIAL, host_a, config, std::uint16_t{0},
             std::string_view{"127.0.0.1"}, b.carrier().local_port());
    if (!a.ok() || !b.ok()) {
        std::puts("FAIL a Noise link over UDP did not come up");
        return 1;
    }
    b.set_receiver(&on_frame, nullptr);
    // A Noise link carries whole Tracer frames: one VALUE TLV.
    std::vector<std::byte> frame;
    constexpr std::string_view kPayload = "21.5";
    tr::wire::emit_tlv(frame, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::as_bytes(std::span(kPayload)));
    for (int i = 0; i < 300 && g_frames.load() == 0; ++i) {
        const std::uint64_t now = now_ns();
        (void)a.sweep(now, 0);
        (void)b.sweep(now, 0);
        a.send(std::span<const std::byte>(frame));  // the first one asks for the handshake
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const bool ok = g_frames.load() > 0;
    std::printf("find_package(libtracer) udp + noise consume %s\n", ok ? "OK" : "FAILED");
    return ok ? 0 : 1;
}
