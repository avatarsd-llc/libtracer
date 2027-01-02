/**
 * @file
 * @brief inprocess_mirror — the libtracer P0 (in-process) profile on an
 *        ESP32-C6.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * This is the on-silicon build/smoke target for the cpp/platform/esp-idf
 * component. It links the libtracer reference core (L0/L1 substrate, L2/L3 wire
 * codec, L4 graph runtime) into a real ESP-IDF app and drives the in-process
 * mirror surface that migration Phase 1 (ADR-0071) of the originating
 * production firmware (an ESP32-C6 smart-agriculture node) needs:
 *
 *   register a path  ->  write a value  ->  read it back  ->  await the next write
 *
 * The data path bumps the L0 segment refcount (tr::view::segment_ptr_t, the
 * <atomic> ref_count_t in segment.hpp): every read()/fan-out is a refcount clone
 * of the same bytes, never a byte copy. Exercising it here proves that atomic
 * refcount path links and runs on single-core FreeRTOS.
 */

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <optional>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libtracer/tracer.hpp"

namespace {

constexpr const char* kTag = "inprocess_mirror";

using tr::graph::path_t;
using tr::graph::role_t;

/** @brief The shared in-process graph and the pinned vertex handle, resolved once. */
tr::graph::graph_t g_graph;
std::optional<tr::graph::vertex_handle_t> g_temp;

/** @brief Encode a little-endian u32 into a fresh heap segment, returned as a view. */
tr::view::view_t value_u32(std::uint32_t v) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(4);
    for (int i = 0; i < 4; ++i) {
        seg->bytes[static_cast<std::size_t>(i)] = static_cast<std::byte>((v >> (8 * i)) & 0xFFu);
    }
    return tr::view::view_t::over(std::move(seg));
}

std::uint32_t as_u32(const tr::view::view_t& view) {
    const auto b = view.bytes();
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < b.size() && i < 4; ++i) {
        v |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(b[i])) << (8 * i);
    }
    return v;
}

/** @brief The await's sink: the first write after the await ends it, on the writer's task. */
void on_await(void*, const tr::graph::pending_outcome_t& out) {
    if (out.error) {
        ESP_LOGW(kTag, "await: ended with no write");
        return;
    }
    ESP_LOGI(kTag, "await: ended with value = %" PRIu32, as_u32(out.payload.materialize()));
}

/** @brief The await: a one-shot subscription, armed before the write (RFC-0030 §10.4). */
tr::graph::await_t g_await{&on_await, nullptr};

}  // namespace

extern "C" void app_main(void) {
    ESP_LOGI(kTag, "libtracer P0 in-process mirror starting");

    // 1) Register a path (infallible on a literal — ADR-0056).
    g_temp = g_graph.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);

    // 2) Await the next write: it returns at once, and the write below ends it.
    const auto temp_path = g_graph.make_path("/sensor/temp");
    if (!temp_path || !g_graph.await(*temp_path, g_await)) {
        ESP_LOGE(kTag, "await failed");
        return;
    }

    // 3) Write a value.
    ESP_LOGI(kTag, "write: /sensor/temp = 23");
    if (auto w = g_graph.write(*g_temp, value_u32(23)); !w) {
        ESP_LOGE(kTag, "write failed");
        return;
    }

    // 4) Read it back (a refcount-clone of the stored last-known-value).
    if (auto rb = g_graph.read(*g_temp); rb) {
        ESP_LOGI(kTag, "read-back: /sensor/temp = %" PRIu32, as_u32((*rb)->only()));
    } else {
        ESP_LOGE(kTag, "read failed");
    }

    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_LOGI(kTag, "in-process mirror smoke complete");
}
