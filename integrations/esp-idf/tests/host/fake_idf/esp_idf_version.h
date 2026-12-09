/**
 * @file
 * @brief Host stand-in for ESP-IDF's `esp_idf_version.h`: the version macros the WS server TU
 *        checks its supported range against.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The host suites build as a supported version. Each component is a default, so the build
 * guard (`core/tests/cmake/httpd_ws_build_guard.cmake`) can compile the TU as another version
 * with `-D`, which the real header, defining them unconditionally, does not allow.
 */
#pragma once

#ifndef ESP_IDF_VERSION_MAJOR
#define ESP_IDF_VERSION_MAJOR 6 /**< @brief Major version. */
#endif
#ifndef ESP_IDF_VERSION_MINOR
#define ESP_IDF_VERSION_MINOR 0 /**< @brief Minor version. */
#endif
#ifndef ESP_IDF_VERSION_PATCH
#define ESP_IDF_VERSION_PATCH 3 /**< @brief Patch version. */
#endif

/** @brief One comparable number from a version triple, as ESP-IDF spells it. */
#define ESP_IDF_VERSION_VAL(major, minor, patch) (((major) << 16) | ((minor) << 8) | (patch))

/** @brief The version this build is. */
#define ESP_IDF_VERSION \
    ESP_IDF_VERSION_VAL(ESP_IDF_VERSION_MAJOR, ESP_IDF_VERSION_MINOR, ESP_IDF_VERSION_PATCH)
