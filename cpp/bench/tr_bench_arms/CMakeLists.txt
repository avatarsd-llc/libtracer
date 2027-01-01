# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# tr_bench_arms (#3185, #3560): the shared arm sets as an ESP-IDF component. One entry,
# tr_bench_delivery_run() in include/tr_bench_delivery.h, writes the tables and the TRB1 result
# lines into the caller's buffer. No app_main, no console, no network, no flash writes.
#
# A consuming project lists this directory and the libtracer component in EXTRA_COMPONENT_DIRS,
# straight from a pinned libtracer checkout; nothing here is copied, and every path below is
# inside this directory (README.md, "Running the arms on your own board"). The host builds the
# same sources from cpp/bench/CMakeLists.txt (bench_arms), which does not read this file.

if(NOT COMMAND idf_component_register)
    message(FATAL_ERROR "tr_bench_arms/CMakeLists.txt is the ESP-IDF component; the host bench "
                        "builds these sources from cpp/bench/CMakeLists.txt")
endif()

idf_component_register(
    SRCS "sets.cpp" "delivery_arms.cpp" "spelling_arms.cpp" "field_write_arms.cpp"
         "plain_value_arms.cpp" "control_arms.cpp" "esp-idf/run.cpp" "esp-idf/noise_arms.cpp"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "." "esp-idf"
    # `libtracer` is the name the libtracer component directory (cpp/platform/esp-idf/libtracer)
    # registers under; a project that vendors it under another name renames this requirement.
    REQUIRES libtracer
    PRIV_REQUIRES esp_hw_support esp_rom heap freertos esp_netif mbedtls
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_23)

# The libtracer revision every result line names: a preset `-D LIBTRACER_BENCH_REV=<sha>` on the
# idf.py line (what CI passes, since git refuses a checkout another user owns inside a
# container), else the checkout's commit, else `unknown` when the sources are not a git checkout.
set(tr_bench_rev "${LIBTRACER_BENCH_REV}")
if(tr_bench_rev STREQUAL "")
    execute_process(
        COMMAND git -C "${CMAKE_CURRENT_LIST_DIR}" rev-parse --short=12 HEAD
        OUTPUT_VARIABLE tr_bench_rev
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
endif()
if(tr_bench_rev STREQUAL "")
    set(tr_bench_rev "unknown")
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE LIBTRACER_BENCH_REV="${tr_bench_rev}")
