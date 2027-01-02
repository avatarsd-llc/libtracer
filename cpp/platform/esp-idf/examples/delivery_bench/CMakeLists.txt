# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# delivery_bench (#3185): the per-delivery cost of a write on an ESP32-C6 at 160 MHz, read with
# the CPU cycle counter, and where those cycles go. The bench is the component cpp/bench/tr_bench_arms
# (one call, tr_bench_delivery_run, text into the caller's buffer), the same arm sources the host
# bench_arms runs (#3560); main/ is a thin wrapper that calls it and prints the text on the console.

cmake_minimum_required(VERSION 3.16)

# The in-tree libtracer component and the bench component, registered under their basenames as
# `libtracer` and `tr_bench_arms`. A consuming project names the same two directories of its
# pinned libtracer checkout (cpp/bench/README.md).
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../libtracer"
    "${CMAKE_CURRENT_LIST_DIR}/../../../../bench/tr_bench_arms")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Build only main and what it requires (#3720). The images are flashed onto boards that carry
# other data, so the app must link no NVS code. With every IDF component in the build, two pull
# it in although the bench never opens NVS: mbedTLS backs PSA Internal Trusted Storage with NVS
# whenever nvs_flash is a build component (psa_its_* call nvs_open), and nvs_sec_provider
# force-links itself. Nothing main requires needs nvs_flash, so a minimal build drops both.
idf_build_set_property(MINIMAL_BUILD ON)

# The Noise arm (#2064): mbedTLS's PSA key-slot table is sized by the application, since every
# PSA user in the image shares it (CONFIG_LIBTRACER_NOISE_CRYPTO_PSA's help). The sizes live in
# main/psa_slots.h.
idf_build_set_property(COMPILE_DEFINITIONS
    "MBEDTLS_USER_CONFIG_FILE=\"${CMAKE_CURRENT_LIST_DIR}/main/psa_slots.h\"" APPEND)
project(delivery_bench)
