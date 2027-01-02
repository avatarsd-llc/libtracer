/**
 * @file
 * @brief ws_fan_bench (#3353): one strip served over the WebSocket server on Wi-Fi to followers
 *        that dial in, and per payload size what the fan-out costs the chip.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The board is the server and the followers dial in (tools/ws_fan_followers.py), so no
 * follower address is in the image. Each follower subscribes to `/strip`. The server is flat,
 * so every follower's subscribe names the same return route and installs one edge, and each
 * write reaches every session through one broadcast: one shared egress frame per write, the
 * case by-reference sending is for.
 *
 * The board sweeps 64 B, 1 KiB, 4 KiB and 16 KiB values, a phase of @ref kPhaseUs each,
 * round after round, writing back to back. `/strip` is a SAMPLE, so a session that falls
 * behind sheds older frames and keeps the newest. After each phase it prints one row:
 *
 * - `heap_min`: the lowest free heap seen during the phase, sampled after every write, and
 *   `heap_min_boot`, ESP-IDF's minimum since boot;
 * - `egress_peak`: the peak bytes the server's egress blocks held (its `memory.io` source);
 * - `lwip_held_peak`: the peak bytes lwIP held unacknowledged on the server's connections,
 *   summed across them (`snd_lbb - lastack`), sampled after every write;
 * - `copy_B/f` and `ref_B/f`: bytes lwIP's `tcp_write` took by copy and by reference on the
 *   server's connections, per write; with `LWIP_NETIF_TX_SINGLE_PBUF=1` every write copies;
 * - `chained_tx` and `out_errmem`: Wi-Fi transmits of a chained pbuf, which the driver flattens
 *   with one allocation and copy each, and transmits the driver refused with `ERR_MEM`;
 * - `writes/s` and `dropped_tx`: the board's own write rate and the server's counted sheds.
 *
 * The followers print what they received: frames per second and inter-arrival gaps.
 *
 * One task, `app_main`'s, publishes and drives the wait module, polling it between writes
 * (`run_once(0)`), as a single-core node runs (ADR-0087 §3). A publisher on a lower-priority
 * task than the module's driver can be preempted while it holds a session's writer role, and
 * the driver then refires that writable session on every pass and never yields back to it
 * (see README, "One task").
 *
 * Wi-Fi joins with the station config the board already stores in NVS. The image carries no
 * credential, never erases NVS and never writes the station config to it, and prints no network
 * name; with no stored config it says so and stops. The clock reads here are the
 * application's (`esp_timer_get_time`); the library reads none.
 */

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/view.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "lwip/netif.h"
#include "lwip/opt.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcp.h"
#include "lwip/tcpip.h"
#include "nvs_flash.h"

namespace {

/** @brief The WebSocket port the followers dial. */
constexpr std::uint16_t kPort = 47380;
/** @brief The payload sizes swept, each one phase. */
constexpr std::size_t kSizes[] = {64, 1024, 4096, 16384};
/** @brief One phase, in the application's microseconds. */
constexpr std::int64_t kPhaseUs = 10'000'000;

/** @name counters the wrappers below bump, on whatever task lwIP runs */
std::atomic<std::uint32_t> g_copy_bytes{0}; /**< @brief `tcp_write` bytes taken by copy. */
std::atomic<std::uint32_t> g_ref_bytes{0};  /**< @brief `tcp_write` bytes taken by reference. */
std::atomic<std::uint32_t> g_chained_tx{0}; /**< @brief Wi-Fi transmits of a pbuf chain. */
std::atomic<std::uint32_t> g_out_errmem{0}; /**< @brief Wi-Fi transmits refused with ERR_MEM. */
std::atomic<bool> g_got_ip{false};          /**< @brief DHCP handed the station an address. */
std::atomic<int> g_disconnect_reason{0};    /**< @brief The last disconnect's reason code. */
netif_linkoutput_fn g_linkoutput = nullptr; /**< @brief The Wi-Fi driver's own output. */

/** @brief The Wi-Fi netif's output, counted: a chain is what the driver flattens. */
err_t counted_output(struct netif* n, struct pbuf* p) {
    if (p->next != nullptr) g_chained_tx.fetch_add(1, std::memory_order_relaxed);
    const err_t e = g_linkoutput(n, p);
    if (e == ERR_MEM) g_out_errmem.fetch_add(1, std::memory_order_relaxed);
    return e;
}

/** @brief A `block_source_t` that forwards to the process net source and keeps a peak. */
class peak_source_t final : public tr::mem::block_source_t {
   public:
    peak_source_t() noexcept : block_source_t("ws_fan_io") {}

    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        void* const p = tr::mem::net_source().try_alloc(bytes, align);
        if (p == nullptr) return nullptr;
        const std::size_t now = in_use_.fetch_add(bytes, std::memory_order_relaxed) + bytes;
        std::size_t peak = peak_.load(std::memory_order_relaxed);
        while (now > peak && !peak_.compare_exchange_weak(peak, now, std::memory_order_relaxed)) {
        }
        return p;
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        in_use_.fetch_sub(bytes, std::memory_order_relaxed);
        tr::mem::net_source().release(p, bytes, align);
    }
    /** @brief The peak since the last call, which starts the next from what is held now. */
    std::size_t take_peak() noexcept {
        return peak_.exchange(in_use_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }

   private:
    std::atomic<std::size_t> in_use_{0}; /**< @brief Bytes held. */
    std::atomic<std::size_t> peak_{0};   /**< @brief Peak of @ref in_use_ . */
};

/** @brief The bytes lwIP holds unacknowledged on the server's connections, summed. */
std::uint32_t lwip_held() {
    std::uint32_t held = 0;
    LOCK_TCPIP_CORE();
    for (const tcp_pcb* p = tcp_active_pcbs; p != nullptr; p = p->next)
        if (p->local_port == kPort) held += p->snd_lbb - p->lastack;
    UNLOCK_TCPIP_CORE();
    return held;
}

/** @brief Print the station's address once DHCP hands one out; names no network. */
void on_got_ip(void*, esp_event_base_t, int32_t, void* data) {
    const auto* ev = static_cast<const ip_event_got_ip_t*>(data);
    std::printf("ws_fan_bench: Wi-Fi joined, ip " IPSTR ", followers dial ws://" IPSTR ":%u/\n",
                IP2STR(&ev->ip_info.ip), IP2STR(&ev->ip_info.ip), static_cast<unsigned>(kPort));
    g_got_ip.store(true, std::memory_order_release);
}

/** @brief A station disconnect (a failed join included): record its reason code, which names
 *         no network, and try again. */
void on_disconnected(void*, esp_event_base_t, int32_t, void* data) {
    g_disconnect_reason.store(static_cast<const wifi_event_sta_disconnected_t*>(data)->reason);
    (void)esp_wifi_connect();
}

/** @brief How long the join waits before it prints a timeout line, and between such lines. */
constexpr int kJoinReportMs = 30'000;

/** @brief NVS, the netif and a station joined with the config stored in NVS: false when
 *         there is none, or bring-up failed. */
bool wifi_up() {
    // NVS is never erased: an NVS that does not open fails the run.
    const esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        std::printf("ws_fan_bench: NVS did not open (%s)\n", esp_err_to_name(err));
        return false;
    }
    if (esp_netif_init() != ESP_OK || esp_event_loop_create_default() != ESP_OK) return false;
    // ESP-IDF's own logs name networks; this example reports through its own lines.
    esp_log_level_set("*", ESP_LOG_NONE);
    esp_netif_t* const sta = esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&init) != ESP_OK) return false;
    wifi_config_t cfg = {};
    if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK || cfg.sta.ssid[0] == 0) {
        std::printf("ws_fan_bench: no stored Wi-Fi config in NVS; nothing to serve\n");
        return false;
    }
    // Storage moves to RAM before any set, so the station config is never written back.
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK ||
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_got_ip, nullptr) != ESP_OK ||
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &on_disconnected,
                                   nullptr) != ESP_OK ||
        esp_wifi_start() != ESP_OK) {
        std::printf("ws_fan_bench: ERROR Wi-Fi bring-up failed\n");
        return false;
    }
    std::printf("ws_fan_bench: joining Wi-Fi with the stored station config\n");
    (void)esp_wifi_connect();
    // A failed join retries from on_disconnected; every kJoinReportMs without an address prints
    // one named line with the last reason code, and the join goes on.
    for (int waited = 0; !g_got_ip.load(std::memory_order_acquire); waited += 100) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (waited != 0 && waited % kJoinReportMs == 0)
            std::printf(
                "ws_fan_bench: ERROR Wi-Fi join timed out after %d s (last disconnect "
                "reason %d), still retrying\n",
                waited / 1000, g_disconnect_reason.load());
    }
    // Count the driver's output from here: the netif exists once the station has an address.
    auto* const n = static_cast<struct netif*>(esp_netif_get_netif_impl(sta));
    LOCK_TCPIP_CORE();
    g_linkoutput = n->linkoutput;
    n->linkoutput = &counted_output;
    UNLOCK_TCPIP_CORE();
    return true;
}

/** @brief A VALUE of @p n payload bytes, in a block of its own. */
tr::view::view_t value_of(std::size_t n) {
    std::vector<std::byte> body(n, std::byte{0x5A});
    tr::mem::bytes_t out(tr::mem::heap_source());
    if (!tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{}, body)) return {};
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(out.size());
    std::memcpy(seg->bytes.data(), out.data(), out.size());
    return tr::view::view_t::over(std::move(seg));
}

}  // namespace

/** @brief lwIP's `tcp_write`, counted on the server's connections (`-Wl,--wrap=tcp_write`). */
extern "C" err_t __real_tcp_write(struct tcp_pcb* pcb, const void* data, u16_t len, u8_t flags);
/** @copydoc __real_tcp_write */
extern "C" err_t __wrap_tcp_write(struct tcp_pcb* pcb, const void* data, u16_t len, u8_t flags) {
    const err_t e = __real_tcp_write(pcb, data, len, flags);
    if (e == ERR_OK && pcb->local_port == kPort) {
        // With LWIP_NETIF_TX_SINGLE_PBUF set, tcp_write copies whatever flag it is given.
        const bool copy = LWIP_NETIF_TX_SINGLE_PBUF || (flags & TCP_WRITE_FLAG_COPY) != 0;
        (copy ? g_copy_bytes : g_ref_bytes).fetch_add(len, std::memory_order_relaxed);
    }
    return e;
}

extern "C" void app_main() {
    std::printf(
        "ws_fan_bench (#3353): LWIP_NETIF_TX_SINGLE_PBUF=%d, LIBTRACER_SEND_BY_REF_MIN=%s\n",
        LWIP_NETIF_TX_SINGLE_PBUF,
#ifdef LIBTRACER_SEND_BY_REF_MIN
        "set"
#else
        "unset"
#endif
    );
    if (!wifi_up()) return;

    static peak_source_t io;
    static tr::graph::graph_t graph;
    static tr::net::fwd_router_t router{graph, tr::net::boot_epoch_t{1}};
    static tr::net::wait_module_t wait;
    static tr::net::ws_server_transport_t web{
        kPort, tr::net::ws_server_config_t{.memory = {.io = &io}, .wait = &wait}};
    if (!web.ok() || !router.attach_link("client", web)) {
        std::printf("ws_fan_bench: the WebSocket server did not start\n");
        return;
    }
    const tr::graph::vertex_handle_t strip =
        graph.register_vertex(tr::graph::path_t("/strip"), tr::graph::role_t::STORED_VALUE);

    std::printf(
        "size,writes,writes/s,heap_min,heap_min_boot,egress_peak,lwip_held_peak,copy_B/f,ref_B/f,"
        "chained_tx,out_errmem,dropped_tx\n");
    const std::int64_t start = esp_timer_get_time();
    std::int64_t next_sweep = 0;
    for (std::uint32_t round = 0;; ++round) {
        for (const std::size_t size : kSizes) {
            const tr::view::view_t v = value_of(size);
            const std::uint32_t copy0 = g_copy_bytes.load(std::memory_order_relaxed);
            const std::uint32_t ref0 = g_ref_bytes.load(std::memory_order_relaxed);
            const std::uint32_t chained0 = g_chained_tx.load(std::memory_order_relaxed);
            const std::uint32_t errmem0 = g_out_errmem.load(std::memory_order_relaxed);
            const std::uint64_t dropped0 = web.drop_stats().dropped_tx;
            (void)io.take_peak();
            std::size_t heap_min = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
            std::uint32_t held_peak = 0;
            std::uint32_t writes = 0;
            const std::int64_t t0 = esp_timer_get_time();
            std::int64_t now = t0;
            for (; now - t0 < kPhaseUs; now = esp_timer_get_time()) {
                (void)graph.write(strip, v);
                // One task publishes and drives the wait module (ADR-0087 §3): the sockets are
                // serviced between writes, so the publisher never holds a session's writer
                // role while the module's driver runs (see README, "One task").
                (void)wait.run_once(0);
                ++writes;
                heap_min = std::min(heap_min, heap_caps_get_free_size(MALLOC_CAP_DEFAULT));
                held_peak = std::max(held_peak, lwip_held());
                if (now >= next_sweep) {
                    // The server's liveness check, on the application's clock: a session that
                    // owes bytes and moved none within the window is closed.
                    const auto ms = static_cast<std::uint64_t>((now - start) / 1000);
                    constexpr std::uint64_t kWindow = tr::net::kWsAuthWindow;
                    (void)web.sweep(ms, ms > kWindow ? ms - kWindow : 0);
                    next_sweep = now + 1'000'000;
                    // One tick a second for the idle task, whose watchdog stays on: the loop
                    // never blocks otherwise (run_once(0) polls).
                    vTaskDelay(1);
                }
            }
            const double secs = static_cast<double>(now - t0) / 1e6;
            const double per = writes != 0 ? 1.0 / writes : 0.0;
            std::printf("%u,%" PRIu32 ",%.0f,%u,%u,%u,%" PRIu32 ",%.0f,%.0f,%" PRIu32 ",%" PRIu32
                        ",%" PRIu64 "\n",
                        static_cast<unsigned>(size), writes, writes / secs,
                        static_cast<unsigned>(heap_min),
                        static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT)),
                        static_cast<unsigned>(io.take_peak()), held_peak,
                        (g_copy_bytes.load(std::memory_order_relaxed) - copy0) * per,
                        (g_ref_bytes.load(std::memory_order_relaxed) - ref0) * per,
                        g_chained_tx.load(std::memory_order_relaxed) - chained0,
                        g_out_errmem.load(std::memory_order_relaxed) - errmem0,
                        web.drop_stats().dropped_tx - dropped0);
            graph.collect();
        }
        std::printf("round %" PRIu32 " done\n", round);
    }
}
