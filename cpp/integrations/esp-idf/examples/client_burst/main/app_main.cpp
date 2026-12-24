/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief client_burst: a UDP, a TCP and a WebSocket client link on the application's wait
 *        module, each fed bursts by a host peer, counting how often the driving task wakes per
 *        inbound burst (#2148).
 *
 * The links wait on one `tr::net::wait_module_t`, which a task of the application's drives; on a
 * chip no link runs a task of its own. Each link in turn asks the peer (`cpp/bench/burst_peer.py`)
 * for `CLIENT_BURST_BURSTS` bursts of `CLIENT_BURST_FRAMES` frames of 64 B, one second apart,
 * and the example prints one line per link:
 *
 *     client-burst <link>: bursts B, frames R/S, doorbell wakes W, wakes/burst X.YY, stalls N
 *
 * `bursts` is the bursts that delivered any frame, `frames` received out of sent, `doorbell wakes`
 * the module's `doorbell_wakes()` across the link's run (the driving task's wakes; 0 on the
 * `linux` target, whose epoll adapter does not count them), and `stalls` the bursts that did
 * not deliver every frame. Then `thread stacks: ...` reports the library's own task stacks (0 B
 * peak: no link owns a task), and `client_burst: OK|FAILED`.
 *
 * Board steps: the board joins the Wi-Fi network whose station config its NVS already holds.
 * Set `CLIENT_BURST_HOST_IP`, run `python3 cpp/bench/burst_peer.py --bind 0.0.0.0` on that host,
 * then flash (`idf.py flash`, which leaves NVS as it is) and monitor.
 */

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/core/mem_source.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "sdkconfig.h"
#if !CONFIG_IDF_TARGET_LINUX
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#endif

namespace {

using namespace std::chrono_literals;

constexpr unsigned kBursts = CONFIG_CLIENT_BURST_BURSTS;
constexpr unsigned kFrames = CONFIG_CLIENT_BURST_FRAMES;
constexpr std::string_view kHost = CONFIG_CLIENT_BURST_HOST_IP;

/**
 * @brief Join Wi-Fi and wait up to 30 s for an address; true at once on the `linux` target.
 *
 * The station config is the one already stored in the board's NVS (`WIFI_STORAGE_FLASH`): this
 * example never asks for credentials, never writes or erases NVS, and never prints the SSID or
 * password. ESP-IDF's own logs name networks, so every ESP-IDF log is turned off first.
 * `CLIENT_BURST_WIFI_SSID`, empty by default, overrides the stored config for one boot only
 * (`WIFI_STORAGE_RAM`), for a bench whose board stores none.
 */
bool network_up() {
#if CONFIG_IDF_TARGET_LINUX
    return true;
#else
    if (nvs_flash_init() != ESP_OK) {
        std::printf("client_burst: NVS did not open\n");
        return false;
    }
    if (esp_netif_init() != ESP_OK || esp_event_loop_create_default() != ESP_OK) return false;
    // ESP-IDF's own logs name networks: the `wifi` tag the one it joins (INFO) and any access
    // point it rejects (`Invalid AP ... SSID=`), and the supplicant its own. Every ESP-IDF log is
    // off from here; this example reports through its own lines, which name no network.
    esp_log_level_set("*", ESP_LOG_NONE);
    esp_netif_t* const sta = esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    // The driver loads the stored config at init (WIFI_STORAGE_FLASH, its default); it is read
    // there, and storage moves to RAM before any set, so nothing this boot does reaches NVS.
    if (esp_wifi_init(&init) != ESP_OK || esp_wifi_set_storage(WIFI_STORAGE_FLASH) != ESP_OK)
        return false;
    wifi_config_t cfg = {};
    if constexpr (CONFIG_CLIENT_BURST_WIFI_SSID[0] == '\0') {
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK || cfg.sta.ssid[0] == 0) {
            std::printf("client_burst: no stored Wi-Fi config in NVS\n");
            return false;
        }
    } else {
        std::snprintf(reinterpret_cast<char*>(cfg.sta.ssid), sizeof(cfg.sta.ssid), "%s",
                      CONFIG_CLIENT_BURST_WIFI_SSID);
        std::snprintf(reinterpret_cast<char*>(cfg.sta.password), sizeof(cfg.sta.password), "%s",
                      CONFIG_CLIENT_BURST_WIFI_PASSWORD);
    }
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK)
        return false;
    if (esp_wifi_start() != ESP_OK || esp_wifi_connect() != ESP_OK) return false;
    for (int i = 0; i < 300; ++i) {
        esp_netif_ip_info_t ip{};
        if (esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0) {
            std::printf("client_burst: joined Wi-Fi, address " IPSTR "\n", IP2STR(&ip.ip));
            return true;
        }
        std::this_thread::sleep_for(100ms);
    }
    std::printf("client_burst: no address from Wi-Fi within 30 s\n");
    return false;
#endif
}

/** @brief One link's run: frames counted per burst, from the peer's frames, which carry their
 *         burst index in bytes 0-1 (little-endian) and their frame index in byte 2. */
struct tally_t {
    std::array<std::atomic<std::uint16_t>, kBursts> per_burst{};
    std::atomic<unsigned> frames{0};

    void operator()(std::span<const std::byte> f) noexcept {
        if (f.size() < 3) return;
        const unsigned b = static_cast<unsigned>(f[0]) | (static_cast<unsigned>(f[1]) << 8U);
        if (b < kBursts) per_burst[b].fetch_add(1);
        frames.fetch_add(1);
    }
};

/** @brief Wait up to @p limit for @p done. */
template <class Pred>
bool wait_for(Pred done, std::chrono::milliseconds limit) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(20ms);
    }
    return true;
}

/** @brief Run one link: wait until it is up, ask the peer for the bursts, count what arrives and
 *         the module's doorbell wakes across it, and print the link's line. */
bool run_link(const char* name, tr::net::transport_t& link, tr::net::wait_module_t& wait,
              tally_t& tally) {
    if (!wait_for([&] { return link.link_up(); }, 10s)) {
        std::printf("client-burst %s: FAILED, the link did not come up\n", name);
        return false;
    }
    std::this_thread::sleep_for(200ms);  // the dial's own wakes are not the bursts'
    const std::uint32_t before = wait.doorbell_wakes();
    static constexpr std::array<std::byte, 2> kGo{std::byte{'g'}, std::byte{'o'}};
    link.send(std::span<const std::byte>(kGo));
    const unsigned total = kBursts * kFrames;
    (void)wait_for([&] { return tally.frames.load() >= total; },
                   std::chrono::milliseconds(1000 * kBursts + 5000));
    std::this_thread::sleep_for(300ms);  // a late frame of the last burst is still counted
    const std::uint32_t wakes = wait.doorbell_wakes() - before;
    unsigned bursts = 0;
    unsigned stalls = 0;
    for (const auto& b : tally.per_burst) {
        const unsigned n = b.load();
        bursts += n != 0 ? 1U : 0U;
        stalls += n < kFrames ? 1U : 0U;
    }
    const unsigned per100 = wakes * 100U / kBursts;
    std::printf(
        "client-burst %s: bursts %u, frames %u/%u, doorbell wakes %u, wakes/burst %u.%02u, "
        "stalls %u\n",
        name, bursts, tally.frames.load(), total, static_cast<unsigned>(wakes), per100 / 100U,
        per100 % 100U, stalls);
    return tally.frames.load() == total && stalls == 0;
}

}  // namespace

extern "C" void app_main(void) {
    std::printf("client_burst: %u bursts of %u frames per link, peer %.*s (#2148)\n", kBursts,
                kFrames, static_cast<int>(kHost.size()), kHost.data());
    if (!network_up()) {
        std::printf("client_burst: FAILED\n");
#if CONFIG_IDF_TARGET_LINUX
        std::exit(1);
#endif
        return;
    }
    bool ok = true;

    // The node's wait module, driven by a task of the application's: every link reads there.
    tr::net::wait_module_t wait;
    std::thread wait_task([&wait] { wait.run(); });

    {
        tally_t t;
        tr::net::udp_transport_t udp(0, kHost, CONFIG_CLIENT_BURST_UDP_PORT,
                                     tr::net::udp_config_t{.wait = &wait});
        udp.set_receiver(t);
        ok = udp.ok() && run_link("udp", udp, wait, t) && ok;
    }
    if (ok) {
        tally_t t;
        tr::net::tcp_transport_t tcp(kHost, CONFIG_CLIENT_BURST_TCP_PORT,
                                     tr::net::tcp_config_t{.wait = &wait});
        tcp.set_receiver(t);
        ok = tcp.ok() && tcp.start_receiving() && run_link("tcp", tcp, wait, t) && ok;
    }
    if (ok) {
        tally_t t;
        tr::net::ws_client_transport_t ws(kHost, CONFIG_CLIENT_BURST_WS_PORT,
                                          tr::net::ws_client_config_t{.wait = &wait});
        ws.set_receiver(t);
        ok = ws.ok() && ws.start_receiving() && run_link("ws", ws, wait, t) && ok;
    }

    const tr::mem::source_stats_t stacks = tr::mem::stack_source().stats();
    std::printf("thread stacks: %u/%u B peak, %u refused\n", static_cast<unsigned>(stacks.peak),
                static_cast<unsigned>(stacks.capacity), static_cast<unsigned>(stacks.refused));
    // On a chip the stacks have a region of their own, so its peak is the library tasks alone;
    // elsewhere it is the default root, which every value draws from too.
    ok = ok && (tr::mem::kThreadStackArenaBytes == 0 || stacks.peak == 0);
    wait.stop();
    wait_task.join();
    std::printf("client_burst: %s\n", ok ? "OK" : "FAILED");
#if CONFIG_IDF_TARGET_LINUX
    std::exit(ok ? 0 : 1);
#endif
}
