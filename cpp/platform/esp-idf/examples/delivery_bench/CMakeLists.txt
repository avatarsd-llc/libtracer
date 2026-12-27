# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# delivery_bench (#3185): the per-delivery cost of a write on an ESP32-C6 at 160 MHz, read with
# the CPU cycle counter, and where those cycles go. The bench is the linkable component
# components/tr_bench_delivery (one call, tr_bench_delivery_run, text into the caller's buffer);
# main/ is a thin wrapper that calls it and prints the table on the console.

cmake_minimum_required(VERSION 3.16)

# The in-tree libtracer component, registered under its basename as `libtracer`.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../libtracer")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# The Noise arm (#2064): mbedTLS's PSA key-slot table is sized by the application, since every
# PSA user in the image shares it (CONFIG_LIBTRACER_NOISE_CRYPTO_PSA's help). The sizes live in
# main/psa_slots.h.
idf_build_set_property(COMPILE_DEFINITIONS
    "MBEDTLS_USER_CONFIG_FILE=\"${CMAKE_CURRENT_LIST_DIR}/main/psa_slots.h\"" APPEND)
project(delivery_bench)
