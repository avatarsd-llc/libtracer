/**
 * @file
 * @brief The Noise link arms (#2064, #3336): what one frame costs inside a Noise session over
 *        UDP, sender's seal to the receiver's delivery, what an XXpsk3 first contact and an
 *        IKpsk2 link-up each cost, and the RAM a link holds at rest and per handshake, on the
 *        chip.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Two Noise links (`noise_link_t` over `udp_transport_t`, reference/23 as RFC-0038 amends it) in
 * this one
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
 * **Handshake.** Two rows, `xxpsk3-handshake` (the dialer holds no key for its peer, so it makes
 * a first contact) and `ikpsk2-handshake` (it holds the responder's static key). One sample runs
 * from `dial` on a fresh pair until the initiator holds the session: after the second message
 * on IKpsk2, after its third message on XXpsk3, by which point the responder has verified the
 * initiator and holds its own transport keys. Both sides' verifier calls are inside the sample;
 * the verifier here accepts every key, so it costs what a no-op policy costs, and a real policy
 * adds its own (typically one or two ed25519 verifications, RFC-0038 §10.3). Each node key is a
 * bare X25519 key installed untimed when the pair is built. Each sample's pair is then checked by
 * one request echoed back byte for byte, untimed; a pair that fails it refuses the row.
 *
 * **RAM.** Each link's `memory.state` is a counting source over the net sub-pool, so the table
 * reports, per pattern and per role, the bytes a link holds at rest (its one block, once the
 * session is promoted and the handshake slot returned) and its peak during the handshake (that
 * block plus the handshake slot and the messages it keeps), against RFC-0038 §10.2.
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
#include <optional>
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
#include "libtracer/core/mem_source.hpp"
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

/** @brief A block source over the net sub-pool that counts the bytes it holds and their peak. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() : block_source_t("bench-noise-state") {}
    /** @brief Draw from the net sub-pool, counting. */
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        void* const p = tr::mem::net_source().try_alloc(bytes, align);
        live += p != nullptr ? bytes : 0;
        peak = std::max(peak, live);
        return p;
    }
    /** @brief Return to the net sub-pool, counting. */
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        live -= bytes;
        tr::mem::net_source().release(p, bytes, align);
    }
    std::size_t live = 0; /**< @brief Bytes held now. */
    std::size_t peak = 0; /**< @brief The most held at once. */
};

/**
 * @brief The application's seams (`noise::link_host`) for one end: one PSK, a node key, the
 *        peer key when the dialer is told it, a verifier that accepts every key (a no-op
 *        policy), the link list, PSA's random source and a boot counter.
 */
struct bench_host_t {
    noise::boot_counter_t counter{.boot = 1};       /**< @brief The initiator counter. */
    noise::node_key_t<noise::default_crypto_t> key; /**< @brief This end's static key. */
    noise::link_list_t links;                       /**< @brief The list `revoke` walks. */
    noise::psk_t psk_store{};                       /**< @brief The key store's one entry. */
    const noise::key32_t* peer = nullptr;           /**< @brief The peer key, when told it. */
    counting_source_t state;                        /**< @brief This end's `memory.state`. */

    /** @brief Install a fresh X25519 node key from PSA's random source (untimed). */
    bench_host_t() {
        noise::key32_t priv{};
        if (ephemeral(priv)) (void)key.install_x25519(priv);
        noise::wipe(priv);
    }
    /** @brief The key store: one PSK, named `bench-psk`, and its MAC key, at a stable address. */
    const noise::psk_t* psk(std::string_view ref) {
        noise::key32_t k{};
        std::memcpy(k.data(), kBenchPsk, k.size());
        const bool ok = ref == "bench-psk" && psk_store.set<noise::default_crypto_t>(k);
        noise::wipe(k);
        return ok ? &psk_store : nullptr;
    }
    /** @brief This end's static key. */
    const noise::node_key_t<noise::default_crypto_t>& node_key() const { return key; }
    /** @brief The responder's key for an IKpsk2 link-up, when this end holds it. */
    bool peer_key(std::uint64_t, noise::key32_t& out) {
        if (peer == nullptr) return false;
        out = *peer;
        return true;
    }
    /** @brief The no-op policy: every key is accepted under one subject. */
    std::optional<noise::subject_t> verify(const noise::key32_t&, std::span<const std::byte>) {
        return noise::subject_t::of("bench-peer");
    }
    /** @brief The list `revoke` walks. */
    noise::link_list_t& link_list() { return links; }
    /** @brief A fresh ephemeral private key from PSA's random source. */
    bool ephemeral(noise::key32_t& out) {
        return psa_generate_random(reinterpret_cast<std::uint8_t*>(out.data()), out.size()) ==
               PSA_SUCCESS;
    }
    /** @brief The initiator counter. */
    std::uint64_t next_counter() { return counter.next(); }
};

using link_t =
    tr::net::noise_link_t<noise::default_crypto_t, bench_host_t, tr::net::udp_transport_t>;

// The RAM pin of a Noise link at rest (RFC-0038 §10.2; the NARROW budget is 256 B per link at
// rest on rv32). On ESP32-C6 with the psa backend the block is one session (two 4-byte PSA key
// ids, three u64 counters and three flag bytes: 35 B, padded to 40 at the u64's 8-byte
// alignment), the remote static key (32 B) and the subject (33 B): 105 B, padded to 112,
// computed and asserted at compile time (maintainer decision 2026-12-25, recorded on #3336). The
// pin is that figure with no headroom, a tripwire: any growth fails this build and needs a ruling.
static_assert(link_t::state_bytes() <= 112,
              "a Noise link at rest grew past its RFC-0038 §10.2 pin of 112 B on esp32c6 psa "
              "(NARROW budget: 256 B per link at rest on rv32); growth needs a ruling");


// LAYOUT PROBE (scratch branch only, never merged): every check fails on purpose so the compiler
// prints the value it compared.
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
namespace tr::net {
struct noise_link_test_door_t {
    template <class L> static constexpr std::size_t o_role_() { return offsetof(L, role_); }
    template <class L> static constexpr std::size_t o_host_() { return offsetof(L, host_); }
    template <class L> static constexpr std::size_t o_retry_() { return offsetof(L, retry_); }
    template <class L> static constexpr std::size_t o_retry_cap_() { return offsetof(L, retry_cap_); }
    template <class L> static constexpr std::size_t o_attempt_() { return offsetof(L, attempt_); }
    template <class L> static constexpr std::size_t o_pending_expiry_() { return offsetof(L, pending_expiry_); }
    template <class L> static constexpr std::size_t o_rekey_after_() { return offsetof(L, rekey_after_); }
    template <class L> static constexpr std::size_t o_reject_after_() { return offsetof(L, reject_after_); }
    template <class L> static constexpr std::size_t o_state_src_() { return offsetof(L, state_src_); }
    template <class L> static constexpr std::size_t o_io_src_() { return offsetof(L, io_src_); }
    template <class L> static constexpr std::size_t o_max_frame_() { return offsetof(L, max_frame_); }
    template <class L> static constexpr std::size_t o_mu_() { return offsetof(L, mu_); }
    template <class L> static constexpr std::size_t o_st_() { return offsetof(L, st_); }
    template <class L> static constexpr std::size_t o_hs_() { return offsetof(L, hs_); }
    template <class L> static constexpr std::size_t o_current_() { return offsetof(L, current_); }
    template <class L> static constexpr std::size_t o_next_() { return offsetof(L, next_); }
    template <class L> static constexpr std::size_t o_psk_() { return offsetof(L, psk_); }
    template <class L> static constexpr std::size_t o_delivering_() { return offsetof(L, delivering_); }
    template <class L> static constexpr std::size_t o_stage_() { return offsetof(L, stage_); }
    template <class L> static constexpr std::size_t o_mark_() { return offsetof(L, mark_); }
    template <class L> static constexpr std::size_t o_addr_() { return offsetof(L, addr_); }
    template <class L> static constexpr std::size_t o_now_() { return offsetof(L, now_); }
    template <class L> static constexpr std::size_t o_retry_step_() { return offsetof(L, retry_step_); }
    template <class L> static constexpr std::size_t o_retry_at_() { return offsetof(L, retry_at_); }
    template <class L> static constexpr std::size_t o_attempt_at_() { return offsetof(L, attempt_at_); }
    template <class L> static constexpr std::size_t o_pending_at_() { return offsetof(L, pending_at_); }
    template <class L> static constexpr std::size_t o_born_() { return offsetof(L, born_); }
    template <class L> static constexpr std::size_t o_counts_() { return offsetof(L, counts_); }
    template <class L> static constexpr std::size_t o_drops_() { return offsetof(L, drops_); }
    template <class L> static constexpr std::size_t o_carrier_() { return offsetof(L, carrier_); }
    template <class L> static constexpr std::size_t s_state() { return sizeof(typename L::state_t); }
    template <class L> static constexpr std::size_t s_hs() { return sizeof(typename L::hs_block_t); }
    template <class L> static constexpr std::size_t o_sub() { return offsetof(typename L::state_t, subject); }
    template <class L> static constexpr std::size_t o_rem() { return offsetof(typename L::state_t, remote); }
};
}  // namespace tr::net
using probe_door_t = tr::net::noise_link_test_door_t;
static_assert(probe_door_t::o_role_<link_t>() == 99999, "PROBE offsetof role_");
static_assert(probe_door_t::o_host_<link_t>() == 99999, "PROBE offsetof host_");
static_assert(probe_door_t::o_retry_<link_t>() == 99999, "PROBE offsetof retry_");
static_assert(probe_door_t::o_retry_cap_<link_t>() == 99999, "PROBE offsetof retry_cap_");
static_assert(probe_door_t::o_attempt_<link_t>() == 99999, "PROBE offsetof attempt_");
static_assert(probe_door_t::o_pending_expiry_<link_t>() == 99999, "PROBE offsetof pending_expiry_");
static_assert(probe_door_t::o_rekey_after_<link_t>() == 99999, "PROBE offsetof rekey_after_");
static_assert(probe_door_t::o_reject_after_<link_t>() == 99999, "PROBE offsetof reject_after_");
static_assert(probe_door_t::o_state_src_<link_t>() == 99999, "PROBE offsetof state_src_");
static_assert(probe_door_t::o_io_src_<link_t>() == 99999, "PROBE offsetof io_src_");
static_assert(probe_door_t::o_max_frame_<link_t>() == 99999, "PROBE offsetof max_frame_");
static_assert(probe_door_t::o_mu_<link_t>() == 99999, "PROBE offsetof mu_");
static_assert(probe_door_t::o_st_<link_t>() == 99999, "PROBE offsetof st_");
static_assert(probe_door_t::o_hs_<link_t>() == 99999, "PROBE offsetof hs_");
static_assert(probe_door_t::o_current_<link_t>() == 99999, "PROBE offsetof current_");
static_assert(probe_door_t::o_next_<link_t>() == 99999, "PROBE offsetof next_");
static_assert(probe_door_t::o_psk_<link_t>() == 99999, "PROBE offsetof psk_");
static_assert(probe_door_t::o_delivering_<link_t>() == 99999, "PROBE offsetof delivering_");
static_assert(probe_door_t::o_stage_<link_t>() == 99999, "PROBE offsetof stage_");
static_assert(probe_door_t::o_mark_<link_t>() == 99999, "PROBE offsetof mark_");
static_assert(probe_door_t::o_addr_<link_t>() == 99999, "PROBE offsetof addr_");
static_assert(probe_door_t::o_now_<link_t>() == 99999, "PROBE offsetof now_");
static_assert(probe_door_t::o_retry_step_<link_t>() == 99999, "PROBE offsetof retry_step_");
static_assert(probe_door_t::o_retry_at_<link_t>() == 99999, "PROBE offsetof retry_at_");
static_assert(probe_door_t::o_attempt_at_<link_t>() == 99999, "PROBE offsetof attempt_at_");
static_assert(probe_door_t::o_pending_at_<link_t>() == 99999, "PROBE offsetof pending_at_");
static_assert(probe_door_t::o_born_<link_t>() == 99999, "PROBE offsetof born_");
static_assert(probe_door_t::o_counts_<link_t>() == 99999, "PROBE offsetof counts_");
static_assert(probe_door_t::o_drops_<link_t>() == 99999, "PROBE offsetof drops_");
static_assert(probe_door_t::o_carrier_<link_t>() == 99999, "PROBE offsetof carrier_");
static_assert(sizeof(link_t) == 99999, "PROBE sizeof link_t");
static_assert(sizeof(tr::net::transport_t) == 99999, "PROBE sizeof transport_t");
static_assert(sizeof(tr::net::udp_transport_t) == 99999, "PROBE sizeof udp_transport_t");
static_assert(sizeof(std::optional<tr::net::udp_transport_t>) == 99999, "PROBE sizeof optional carrier");
static_assert(sizeof(tr::net::noise::revocable_link_t) == 99999, "PROBE sizeof revocable_link_t");
static_assert(sizeof(tr::mutex_t) == 99999, "PROBE sizeof mutex_t");
static_assert(probe_door_t::s_state<link_t>() == 99999, "PROBE sizeof state_t");
static_assert(probe_door_t::s_hs<link_t>() == 99999, "PROBE sizeof hs_block_t");
static_assert(probe_door_t::o_rem<link_t>() == 99999, "PROBE offsetof state remote");
static_assert(probe_door_t::o_sub<link_t>() == 99999, "PROBE offsetof state subject");
static_assert(sizeof(tr::net::noise::session_t<noise::default_crypto_t>) == 99999, "PROBE sizeof session_t");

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

/**
 * @brief A pair of links: the responder first, so the initiator can dial its port. With @p ik
 *        the dialer holds the responder's static key and links up with IKpsk2; without, it
 *        makes an XXpsk3 first contact.
 */
struct pair_t {
    bench_host_t host_listen;
    bench_host_t host_dial;
    link_t listen;
    link_t dial;
    sink_t at_listen;
    sink_t at_dial;

    /** @brief The link config: every deadline 0, `memory.state` the host's counting source. */
    static tr::net::noise_config_t config(bench_host_t& h) {
        tr::net::noise_config_t c{.psk_ref = "bench-psk"};
        c.memory.state = &h.state;
        return c;
    }
    /** @brief The carrier config. */
    static tr::net::udp_config_t carrier() {
        return tr::net::udp_config_t{.max_frame = kMaxDatagram, .wait = g_wait};
    }
    /** @brief Build both ends. */
    explicit pair_t(bool ik)
        : listen(tr::net::conn_role_t::LISTEN, host_listen, config(host_listen), std::uint16_t{0},
                 std::string_view{}, std::uint16_t{0}, carrier()),
          dial(tr::net::conn_role_t::DIAL, host_dial, config(host_dial), std::uint16_t{0},
               std::string_view{"127.0.0.1"}, listen.ok() ? listen.carrier().local_port() : 0,
               carrier()) {
        host_dial.peer = ik ? &host_listen.key.public_key() : nullptr;
        at_listen.back = &listen;
        listen.set_receiver(at_listen);
        dial.set_receiver(at_dial);
    }
    bool ok() const { return listen.ok() && dial.ok(); }
    /** @brief Neither end refused a handshake, a peer or a decrypt. */
    bool clean() const {
        return listen.count(noise::counter_t::HANDSHAKE_FAILED) == 0 &&
               listen.count(noise::counter_t::DECRYPT_FAILED) == 0 &&
               listen.count(noise::counter_t::IDENTITY_REFUSED) == 0 &&
               dial.count(noise::counter_t::HANDSHAKE_FAILED) == 0 &&
               dial.count(noise::counter_t::DECRYPT_FAILED) == 0 &&
               dial.count(noise::counter_t::IDENTITY_REFUSED) == 0;
    }
};

/** @brief The pair in static storage; one at a time. */
class pair_holder_t {
   public:
    /** @brief Build the pair, IKpsk2 with @p ik, else XXpsk3. */
    explicit pair_holder_t(bool ik = true) noexcept : p_(*new(store_) pair_t(ik)) {}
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

/** @brief A handshake row once: @ref kHandshakes fresh pairs, each timed and then checked; an
 *         IKpsk2 link-up with @p ik, else an XXpsk3 first contact. */
cell_t run_handshake_row(std::vector<std::uint32_t>& lat, std::uint32_t bracket, bool ik) {
    cell_t c;
    const std::vector<std::byte> frame = value_frame(64, 0x5A);
    lat.clear();
    for (std::size_t i = 0; i < kHandshakes; ++i) {
        pair_holder_t holder(ik);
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

/** @brief What one pattern's handshake holds in `memory.state`, per role, in bytes. */
struct ram_t {
    bool ran = false;            /**< @brief The pair came up and its handshake completed. */
    std::size_t dial_rest = 0;   /**< @brief DIAL at rest, the session promoted. */
    std::size_t dial_peak = 0;   /**< @brief DIAL at the handshake's peak. */
    std::size_t listen_rest = 0; /**< @brief LISTEN at rest. */
    std::size_t listen_peak = 0; /**< @brief LISTEN at the handshake's peak. */
};

/** @brief One pattern's RAM: a fresh pair, a handshake and one echoed request, then the counts. */
ram_t run_ram_row(bool ik) {
    ram_t r;
    pair_holder_t holder(ik);
    pair_t& p = holder.get();
    const std::vector<std::byte> frame = value_frame(64, 0x3C);
    if (!p.ok() || !handshake(p) || !round_trip(p, frame) || !p.clean()) return r;
    r = ram_t{.ran = true,
              .dial_rest = p.host_dial.state.live,
              .dial_peak = p.host_dial.state.peak,
              .listen_rest = p.host_listen.state.live,
              .listen_peak = p.host_listen.state.peak};
    return r;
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
    // The handshake rows: [0] XXpsk3 first contact, [1] IKpsk2 link-up.
    static constexpr const char* kHandshakeRows[2] = {"xxpsk3-handshake", "ikpsk2-handshake"};
    static cell_t hs_best[2];
    static bool hs_refused[2];
    static ram_t ram[2];
    std::fill(std::begin(best), std::end(best), cell_t{});
    std::fill(std::begin(refused), std::end(refused), false);
    std::fill(std::begin(hs_best), std::end(hs_best), cell_t{});
    std::fill(std::begin(hs_refused), std::end(hs_refused), false);
    std::fill(std::begin(ram), std::end(ram), ram_t{});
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
            for (int ik = 0; ik < 2; ++ik) {
                keep_best(hs_best[ik], hs_refused[ik], run_handshake_row(lat, bracket, ik != 0));
                vTaskDelay(1);
            }
        }
        for (int ik = 0; ik < 2; ++ik) ram[ik] = run_ram_row(ik != 0);
        why =
            "in some round the handshake did not complete, the echo did not come back byte for "
            "byte, a frame was not delivered exactly once as sent, or a link counted a refused "
            "handshake or a failed decrypt; no figures";
    } else {
        std::fill(std::begin(refused), std::end(refused), true);
        std::fill(std::begin(hs_refused), std::end(hs_refused), true);
        why = "PSA crypto or the wait module did not start; no figures";
    }
    g_wait->~wait_module_t();
    g_wait = nullptr;
#else
    std::fill(std::begin(refused), std::end(refused), true);
    std::fill(std::begin(hs_refused), std::end(hs_refused), true);
    why = "this image is built without CONFIG_LIBTRACER_NOISE_CRYPTO_PSA; no figures";
#endif

    out.put(
        "\n## Noise over UDP (#2064, #3336): per-frame cost, XXpsk3 and IKpsk2 handshakes and "
        "RAM on ESP32-C6\n\n");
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
    for (int k = 0; k < 2; ++k) {
        if (hs_refused[k]) {
            out.put("| %s | REFUSED: %s | | | |\n", kHandshakeRows[k], why);
            continue;
        }
        out.put("| %s | %" PRIu32 " | %" PRIu32 " | %u | %u |\n", kHandshakeRows[k], hs_best[k].p50,
                hs_best[k].p99, us(hs_best[k].p50), us(hs_best[k].p99));
    }
    out.put(
        "\n| memory.state, bytes | DIAL at rest | DIAL peak | LISTEN at rest | LISTEN peak |\n");
    out.put("|---|--:|--:|--:|--:|\n");
    for (int k = 0; k < 2; ++k) {
        const char* const name = k == 0 ? "xxpsk3" : "ikpsk2";
        if (!ram[k].ran) {
            out.put("| %s | REFUSED: %s | | | |\n", name, why);
            continue;
        }
        out.put("| %s | %u | %u | %u | %u |\n", name, static_cast<unsigned>(ram[k].dial_rest),
                static_cast<unsigned>(ram[k].dial_peak), static_cast<unsigned>(ram[k].listen_rest),
                static_cast<unsigned>(ram[k].listen_peak));
    }
}
