/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief ONE CONCEPT: a Noise link (reference/23, RFC-0038) carries one request and its reply
 *        between two devices, first after an XXpsk3 first contact and then after an IKpsk2
 *        link-up, with every seam the application's own.
 *
 * Two links in one image talk over 127.0.0.1: a DIAL link (the initiator) and a LISTEN link
 * (the responder), each over its own `udp_transport_t`, each with its own node key. The DIAL
 * side holds no key for its peer yet, so its first handshake is an XXpsk3 first contact. Its
 * verifier records the responder's static key, and the application then hands that key to the
 * link (`peer_key`), so its next handshake after the session ends is an IKpsk2 link-up. The
 * responder echoes the request as the reply; the initiator confirms each new session at once and
 * reports `UP` when the responder's first message on it arrives (reference/23 §4).
 *
 * The library holds no key, no entropy, no clock and no peer store. The application gives it:
 *  - the key store (`psk`), here one compiled-in fleet PSK and its MAC key, held by the
 *    application at a stable address. A real node keeps it in its own secure storage;
 *  - the node key (`node_key`): a device installs its `:identity` ed25519 key with
 *    `install_ed25519(seed, public_key)`. This example has no ed25519 signer, so each end
 *    installs a bare X25519 key drawn from PSA's random source;
 *  - the peer key for an IKpsk2 link-up (`peer_key`), here what the first contact recorded;
 *  - the verifier policy (`verify`): here it accepts every key and names the peer by the first
 *    bytes of it, which is no access control at all. A real policy checks the credential and
 *    its own peer list (RFC-0038 §6.9), and the library ships none;
 *  - the link list `revoke` walks (`link_list`);
 *  - the random source (`ephemeral`), here PSA's, which ESP-IDF backs with the hardware RNG;
 *  - the initiator counter (`next_counter`), here a `boot_counter_t`. A real node raises and
 *    persists the boot number once per boot (in NVS, for example) before its first attempt;
 *  - the clock, as the `now` passed to `sweep`;
 *  - the task that reads: both carriers wait on the application's wait module, which the
 *    loop below drives between its sweeps (#2148), so no link runs a task of its own.
 *
 * Board-only step, not run here: to reach a host or a second board instead, give the DIAL link
 * that peer's address and run a LISTEN link with the same PSK there, once the board has joined a
 * network (Wi-Fi or Ethernet bring-up, which is the application's and not libtracer's).
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/noise/transport_noise.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "psa/crypto.h"
#include "sdkconfig.h"
#if CONFIG_EXAMPLE_OVER_WEBSOCKET
#include "libtracer/noise/transport_noise_ws.hpp"
#include "libtracer/ws/transport_ws.hpp"
#endif
#if CONFIG_EXAMPLE_CWT_VERIFIER
#include "cwt_vector.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/cwt/cwt_verifier.hpp"
#endif
#if !CONFIG_IDF_TARGET_LINUX
#include "esp_netif.h"
#endif

namespace {

namespace noise = tr::net::noise;

/** @brief An example PSK. Never ship a key in source: a node resolves it from its key store. */
constexpr std::array<std::uint8_t, 32> kExamplePsk = {
    0x6e, 0x6f, 0x69, 0x73, 0x65, 0x2d, 0x6c, 0x69, 0x6e, 0x6b, 0x2d, 0x65, 0x78, 0x61, 0x6d, 0x70,
    0x6c, 0x65, 0x2d, 0x6b, 0x65, 0x79, 0x2d, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38};

/** @brief The application's seams (`noise::link_host`) for one end. */
struct app_host_t {
    noise::boot_counter_t counter{.boot = 1};       /**< @brief Boot 1: a real node persists it. */
    noise::node_key_t<noise::default_crypto_t> key; /**< @brief This end's static key. */
    noise::link_list_t links;                       /**< @brief The list `revoke` walks. */
    noise::psk_t psk_store{};                       /**< @brief The key store's one entry. */
    noise::key32_t seen{};                          /**< @brief The last key `verify` accepted. */
    bool know_peer = false; /**< @brief The application has handed the link @ref seen. */

    /** @brief Install a fresh X25519 static key from PSA's random source. */
    bool install() {
        noise::key32_t priv{};
        const bool ok = ephemeral(priv) && key.install_x25519(priv);
        noise::wipe(priv);
        return ok;
    }
    /** @brief The key store: one PSK, named `example-psk`, and its MAC key, at a stable address. */
    const noise::psk_t* psk(std::string_view ref) {
        noise::key32_t k{};
        std::memcpy(k.data(), kExamplePsk.data(), k.size());
        const bool ok = ref == "example-psk" && psk_store.set<noise::default_crypto_t>(k);
        noise::wipe(k);
        return ok ? &psk_store : nullptr;
    }
    /** @brief This end's static key. */
    const noise::node_key_t<noise::default_crypto_t>& node_key() const { return key; }
    /** @brief The peer's key, once the application decided to keep it: IKpsk2 from then on. */
    bool peer_key(std::uint64_t, noise::key32_t& out) {
        if (!know_peer) return false;
        out = seen;
        return true;
    }
    /** @brief The example policy: accept, record the key, name the peer by its first bytes. */
    std::optional<noise::subject_t> verify(const noise::key32_t& remote,
                                           std::span<const std::byte>) {
        seen = remote;
        char name[12];
        std::snprintf(name, sizeof(name), "peer-%02x%02x%02x", std::to_integer<unsigned>(remote[0]),
                      std::to_integer<unsigned>(remote[1]), std::to_integer<unsigned>(remote[2]));
        return noise::subject_t::of(name);
    }
    /** @brief The list `revoke` walks. */
    noise::link_list_t& link_list() { return links; }
    /** @brief A fresh ephemeral private key from PSA's random source. */
    bool ephemeral(noise::key32_t& out) {
        return psa_generate_random(reinterpret_cast<std::uint8_t*>(out.data()), out.size()) ==
               PSA_SUCCESS;
    }
    /** @brief Strictly increasing across attempts, and across reboots once `boot` persists. */
    std::uint64_t next_counter() { return counter.next(); }
    /** @brief The links' deadlines, in milliseconds: retries from 20 ms up to 200 ms, a 2 s
     *         attempt and handshake. One constant set for every link, folded at build time. */
    [[nodiscard]] const noise::timing_t& timing() const {
        static constexpr noise::timing_t kTiming{
            .retry = 20, .retry_cap = 200, .attempt = 2'000, .pending_expiry = 2'000};
        return kTiming;
    }
};

/** @brief A Noise link over UDP, on the build's backend (PSA here). */
using link_t = tr::net::noise_link_t<noise::default_crypto_t, app_host_t, tr::net::udp_transport_t>;

/** @brief The inbound datagram cap: every receive block is this size (see one_link). */
constexpr std::size_t kMaxDatagram = 1024;

/** @brief The application's monotonic clock, in nanoseconds. */
std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

/** @brief The `now` every sweep takes, in milliseconds: the unit of the host's `timing()`, and of
 *         the WebSocket server's own windows (`config_t::kWsAuthWindow`). */
std::uint64_t now_ms() { return now_ns() / 1'000'000; }

/** @brief The links' config; their deadlines are the host's (`app_host_t::timing`). */
tr::net::noise_config_t noise_config() { return tr::net::noise_config_t{.psk_ref = "example-psk"}; }

/** @brief The carrier's config: datagrams up to @ref kMaxDatagram , read on @p wait . */
tr::net::udp_config_t udp_config(tr::net::wait_module_t& wait) {
    return tr::net::udp_config_t{.max_frame = kMaxDatagram, .wait = &wait};
}

/** @brief Failed checks so far. */
int g_failures = 0;

/** @brief Print @p what with its verdict and count a failure. */
void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

/** @brief Print the verdict; on the `linux` target also exit with it, so CI can run this. */
void finish() {
    std::printf("RESULT %s\n", g_failures == 0 ? "ok" : "FAIL");
#if CONFIG_IDF_TARGET_LINUX
    std::exit(g_failures == 0 ? 0 : 1);
#endif
}

#if CONFIG_EXAMPLE_CWT_VERIFIER
#if !CONFIG_EXAMPLE_CWT_BASELINE
/** @brief The application's clock for `exp`: a fixed date before the vector's `exp`. */
std::uint64_t cwt_now(void*) { return tr::testing::cwt_vector::kExp - 1; }
#endif

/**
 * @brief The CWT verifier policy module (#1995) on this build's Noise backend: the fixed
 *        credential yields its role, and a revocation write refuses it. Prints the verify time.
 */
void check_cwt() {
    namespace vec = tr::testing::cwt_vector;
    tr::graph::graph_t g;
    const auto issuers =
        g.register_vertex(tr::graph::path_t("/cwt/issuers"), tr::graph::role_t::STORED_VALUE);
    const auto revoked =
        g.register_vertex(tr::graph::path_t("/cwt/revoked"), tr::graph::role_t::STORED_VALUE);
    const auto write = [&](tr::graph::vertex_handle_t v, std::span<const std::byte> bytes) {
        const auto value = tr::view::over_bytes(bytes, g.value_backend());
        return value && g.write(v, *value).has_value();
    };
    std::array<std::byte, 40> record{};  // "owner", zero-padded to 8 bytes, then its key
    std::memcpy(record.data(), "owner", 5);
    std::memcpy(record.data() + 8, vec::kIssuerKey.data(), 32);
    check(write(issuers, record), "write the CWT issuer set");

#if CONFIG_EXAMPLE_CWT_BASELINE
    // The size baseline: the same graph work, no verifier.
    check(write(revoked, std::as_bytes(std::span{vec::kStaticKey})),
          "write the key to the CWT revocation list");
    check(g.read(issuers).has_value() && g.read(revoked).has_value(), "read both CWT lists");
#else
    const tr::net::cwt::verifier_t<noise::default_crypto_t> verifier{
        {&g, issuers, revoked, {&cwt_now, nullptr}, nullptr}};
    noise::key32_t key{};
    std::memcpy(key.data(), vec::kStaticKey.data(), 32);
    const auto token = std::as_bytes(std::span{vec::kToken});
    const auto r = verifier.verify(key, token);
    check(r.has_value() && r->view() == "sensor", "the CWT credential yields the role sensor");

    std::uint64_t best = ~std::uint64_t{0};
    for (int round = 0; round < 5; ++round) {
        const std::uint64_t t0 = now_ns();
        (void)verifier.verify(key, token);
        best = std::min(best, now_ns() - t0);
    }
    std::printf("cwt verify: %llu us, best of 5, %zu B credential\n",
                static_cast<unsigned long long>(best / 1000), token.size());

    check(write(revoked, std::as_bytes(std::span{vec::kStaticKey})),
          "write the key to the CWT revocation list");
    const auto refused = verifier.judge(key, token);
    check(!refused && refused.error() == tr::net::cwt::refusal_t::REVOKED,
          "the same credential is refused as revoked");
#endif
}
#endif

/** @brief Read on @p wait and sweep both links with the clock until @p done holds or 3 s
 *         pass: each pass waits up to 1 ms on this task's own clock for something to read. */
template <class A, class B, class Pred>
bool drive(tr::net::wait_module_t& wait, A& a, B& b, Pred done) {
    const std::uint64_t start = now_ms();
    while (now_ms() - start < 3'000) {
        const std::uint64_t now = now_ms();
        (void)a.sweep(now, 0);
        (void)b.sweep(now, 0);
        if (done()) return true;
        (void)wait.run_once(1);
    }
    return done();
}

#if CONFIG_EXAMPLE_OVER_WEBSOCKET
/** @brief The same request and reply over a WebSocket (reference/23 §13): the hosts, the
 *         policy and the PSK are the UDP links', only the carrier differs. */
void check_websocket(tr::net::wait_module_t& wait, app_host_t& host_a, app_host_t& host_b,
                     std::span<const std::byte> request) {
    using server_t = tr::net::noise_ws_link_t<noise::default_crypto_t, app_host_t,
                                              tr::net::ws_server_transport_t>;
    using client_t = tr::net::noise_ws_link_t<noise::default_crypto_t, app_host_t,
                                              tr::net::ws_client_transport_t>;
    server_t server(host_b, "example-psk", 0, {.wait = &wait});
    client_t client(host_a, "example-psk", "127.0.0.1", server.local_port(), {.wait = &wait});
    std::printf(
        "over a WebSocket: %zu B client object (%zu B plain), %zu B server object (%zu B "
        "plain)\n",
        sizeof(client_t), sizeof(tr::net::ws_client_transport_t), sizeof(server_t),
        sizeof(tr::net::ws_server_transport_t));
    std::printf("per connection: %zu B, and %zu B more while a handshake runs\n",
                client_t::state_bytes(), client_t::handshake_bytes());
    auto echo = [&server](std::span<const std::byte> frame) { server.send(frame); };
    server.set_receiver(echo);
    int replies = 0;
    auto on_reply = [&](std::span<const std::byte> frame) {
        replies += std::ranges::equal(frame, request);
    };
    client.set_receiver(on_reply);
    check(server.ok() && client.ok() && client.start_receiving(), "the WebSocket links came up");
    const std::uint64_t t0 = now_ns();
    check(drive(wait, client, server, [&] { return client.link_up(); }),
          "the upgrade and the handshake inside it end in a session");
    std::printf("dial, upgrade and handshake: %llu us\n",
                static_cast<unsigned long long>((now_ns() - t0) / 1000));
    client.send(request);
    check(drive(wait, client, server, [&] { return replies == 1; }), "the reply arrives");
}
#endif

}  // namespace

extern "C" void app_main(void) {
#if !CONFIG_IDF_TARGET_LINUX
    ESP_ERROR_CHECK(esp_netif_init());  // starts lwIP; the links' sockets need it
#endif
    const psa_status_t init = psa_crypto_init();  // the links call it too; it is idempotent
    check(init == PSA_SUCCESS, "PSA crypto starts: the backend and the random source are ready");
    tr::mem::block_source_t& pool = tr::mem::net_source();
    // The node's wait module: this task drives it in `drive`, between the links' sweeps.
    tr::net::wait_module_t wait;

    // What a link's state costs: a Noise link draws one block from `memory.state` (the net
    // sub-pool by default) beyond what its UDP carrier draws, and one more per handshake, which
    // it returns when the session is promoted.
    std::size_t carrier_bytes = 0;
    {
        const std::size_t before = pool.stats().in_use;
        tr::net::udp_transport_t plain(0, {}, 0, udp_config(wait));
        carrier_bytes = pool.stats().in_use - before;
    }
    app_host_t host_a;
    app_host_t host_b;
    check(host_a.install() && host_b.install(), "each end installs its node key");
    std::size_t before = pool.stats().in_use;
    link_t b(tr::net::conn_role_t::LISTEN, host_b, noise_config(), std::uint16_t{0},
             std::string_view{}, std::uint16_t{0}, udp_config(wait));
    const std::size_t listen_bytes = pool.stats().in_use - before - carrier_bytes;
    before = pool.stats().in_use;
    link_t a(tr::net::conn_role_t::DIAL, host_a, noise_config(), std::uint16_t{0},
             std::string_view{"127.0.0.1"}, b.carrier().local_port(), udp_config(wait));
    const std::size_t dial_bytes = pool.stats().in_use - before - carrier_bytes;
    check(a.ok() && b.ok(), "both links came up: PSK resolved, state drawn, carriers bound");
    // The link object holds its UDP carrier, so the carrier is counted once, inside it.
    std::printf(
        "per link: %zu B object (%zu B of it the UDP carrier); state at rest %zu B on DIAL, "
        "%zu B on LISTEN\n",
        sizeof(link_t), sizeof(tr::net::udp_transport_t), dial_bytes, listen_bytes);

    // The responder echoes each frame back as the reply; the initiator records it.
    auto echo = [&b](std::span<const std::byte> frame) { b.send(frame); };
    b.set_receiver(echo);
    std::atomic<int> replies{0};
    auto on_reply = [&replies](std::span<const std::byte>) { replies.fetch_add(1); };
    a.set_receiver(on_reply);

    std::vector<std::byte> request;
    const std::string_view text = "hello over Noise";
    tr::wire::emit_tlv(request, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::as_bytes(std::span(text)));

    // One session: dial, a request on the unacknowledged session, the reply, UP.
    const auto one_session = [&](const char* pattern) {
        (void)a.sweep(now_ms(), 0);  // deadlines count from the last `now` a link was given
        (void)b.sweep(now_ms(), 0);
        const int want = replies.load() + 1;
        const std::uint64_t t0 = now_ns();
        a.dial();
        const bool held = drive(wait, a, b, [&a] { return a.link_up(); });
        const std::uint64_t t1 = now_ns();
        std::printf("%s handshake, both ends in this image: %llu us\n", pattern,
                    static_cast<unsigned long long>((t1 - t0) / 1000));
        a.send(request);
        const bool replied = drive(wait, a, b, [&] { return replies.load() == want; });
        return held && replied && a.state() == tr::net::link_state_t::UP;
    };

    check(one_session("XXpsk3"), "a first contact: the reply arrives and the initiator is UP");
    check(a.remote_static() == host_b.key.public_key(),
          "the session is bound to the responder's static key, which the verifier recorded");

    // The application keeps the key the first contact proved. To show a link-up it then ends
    // the session through `revoke` on its own list (a policy calls it for a key it stopped
    // trusting), which holds the dialer refused, and releases it: the next handshake is IKpsk2.
    host_a.know_peer = true;
    host_a.links.revoke(host_b.key.public_key());
    check(a.held_refused() && a.state() == tr::net::link_state_t::DORMANT,
          "revoke ends the session and holds the dialer refused");
    a.release_refused();
    check(one_session("IKpsk2"), "a link-up with the stored key: the reply arrives, UP again");
    check(b.count(noise::counter_t::HANDSHAKE_FAILED) == 0 &&
              b.count(noise::counter_t::DECRYPT_FAILED) == 0 &&
              b.count(noise::counter_t::IDENTITY_REFUSED) == 0,
          "nothing was refused");
#if CONFIG_EXAMPLE_OVER_WEBSOCKET
    // The UDP sessions end first, which frees the PSA key slots the new ones take.
    host_a.links.revoke(host_b.key.public_key());
    host_b.links.revoke(host_a.key.public_key());
    check_websocket(wait, host_a, host_b, request);
#endif
#if CONFIG_EXAMPLE_CWT_VERIFIER
    check_cwt();
#endif
    finish();
}
