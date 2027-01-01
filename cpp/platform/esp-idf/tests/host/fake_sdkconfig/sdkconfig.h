/**
 * @file
 * @brief Host stand-in for an ESP-IDF chip build's generated `sdkconfig.h` (#2416).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Empty on purpose: the `CONFIG_PTHREAD_TASK_*` defaults fall back to the values
 * `cpp/platform/blocks/freertos/src/static_thread.cpp` states. Its own directory, not
 * fake_idf/, so no other host suite starts seeing an sdkconfig.h it never had.
 */
#pragma once
