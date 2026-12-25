/**
 * @file
 * @brief Platform seam, chip targets: NVS + esp_netif + a Wi-Fi station that joins
 *        with the config already stored in the board's NVS.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Nobody enters or sees a Wi-Fi credential. With FULL_NODE_WIFI_SSID empty (the
 * default) the station joins with the config the driver loaded from NVS at init;
 * with none stored the node prints so and runs on lwIP's loopback netif alone, the
 * self-proof needing no radio. A non-empty SSID (a developer's bench) overrides the
 * stored config for one boot. Either way the run never erases NVS, never writes the
 * station config to it and never prints the SSID or password; once joined, the
 * node's UDP listener is reachable by a real host peer (the on-silicon FWD e2e).
 *
 * Selected by the build system (main/CMakeLists.txt); the linux host target
 * links platform_linux.cpp instead.
 *
 * This TU also supplies the node's RX byte seam: `tr::mem::critical_pool_t`, the
 * interrupt-disable variant of the synchronised pool (ADR-0060 §2, #770). A receive
 * backend is shared across every endpoint's receive thread and reclaims on whichever
 * thread drops the last reference, so it must be thread-safe; on a single-core
 * priority-preemptive scheduler the critical section — not a spinlock, which a
 * higher-priority task would spin on while its lower-priority holder cannot run — is the
 * mechanism. The host TU wires the spinlock policy over the same slab.
 */

#include <cstdio>
#include <cstring>

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "libtracer/platform/critical_pool.hpp"
#include "nvs_flash.h"
#include "platform.hpp"
#include "sdkconfig.h"

namespace {

/** @brief Print the station's address once DHCP hands one out; names no network. */
void on_got_ip(void*, esp_event_base_t, int32_t, void* data) {
    const auto* ev = static_cast<const ip_event_got_ip_t*>(data);
    std::printf("full_node: Wi-Fi joined, ip " IPSTR "\n", IP2STR(&ev->ip_info.ip));
}

}  // namespace

bool platform_bring_up() {
    // NVS holds the Wi-Fi driver's stored station config. It is never erased here: an NVS
    // that does not open fails the run, and the board keeps what it stores.
    const esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        std::printf("full_node: NVS did not open (%s)\n", esp_err_to_name(err));
        return false;
    }

    if (esp_netif_init() != ESP_OK) return false;
    if (esp_event_loop_create_default() != ESP_OK) return false;

    // ESP-IDF's own logs name networks: the `wifi` tag the one it joins (INFO) and any access
    // point it rejects, and the supplicant its own. Every ESP-IDF log is off from here; this
    // example reports through its own lines, which name no network.
    esp_log_level_set("*", ESP_LOG_NONE);
    esp_netif_t* const sta = esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    // The driver loads the stored config at init (WIFI_STORAGE_FLASH, its default); it is read
    // there, and storage moves to RAM before any set, so the station config is never written
    // back. (ESP-IDF may still store PHY calibration data in NVS when the radio starts.)
    if (esp_wifi_init(&init) != ESP_OK) return false;

    wifi_config_t cfg = {};
    if constexpr (CONFIG_FULL_NODE_WIFI_SSID[0] == '\0') {
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK || cfg.sta.ssid[0] == 0) {
            // Nothing stored: a loopback-only node, as before. The driver is released.
            std::printf("full_node: no stored Wi-Fi config in NVS (no SSID), loopback only\n");
            (void)esp_wifi_deinit();
            esp_netif_destroy_default_wifi(sta);
            return true;
        }
    } else {
        std::strncpy(reinterpret_cast<char*>(cfg.sta.ssid), CONFIG_FULL_NODE_WIFI_SSID,
                     sizeof(cfg.sta.ssid) - 1);
        std::strncpy(reinterpret_cast<char*>(cfg.sta.password), CONFIG_FULL_NODE_WIFI_PASSWORD,
                     sizeof(cfg.sta.password) - 1);
    }
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK) return false;
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK) return false;
    if (esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK) return false;
    if (esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_got_ip, nullptr) != ESP_OK)
        return false;
    if (esp_wifi_start() != ESP_OK) return false;
    // Fire-and-forget connect: the node's self-proof runs on loopback and does
    // not gate on DHCP; the LAN listener becomes reachable once association
    // completes (esp_netif's default handlers drive DHCP).
    (void)esp_wifi_connect();
    return true;
}

bool platform_is_device() { return true; }

namespace {

/** @brief The one RX pool, constructed on first use from the caller's slab. */
tr::mem::critical_pool_t* g_rx_pool = nullptr;

}  // namespace

tr::mem::mem_backend_t& rx_backend(std::span<std::byte> slab, std::size_t slot_payload) {
    static tr::mem::critical_pool_t pool{slab, slot_payload};
    g_rx_pool = &pool;
    return pool;
}

std::size_t rx_backend_slots() { return g_rx_pool != nullptr ? g_rx_pool->capacity() : 0; }
