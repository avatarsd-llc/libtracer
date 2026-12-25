# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# tr_bench_delivery (#3185): the on-chip per-delivery bench as a linkable component. One entry,
# tr_bench_delivery_run() in include/tr_bench_delivery.h, writes the whole table into the
# caller's buffer. No app_main, no console. Arm sets are listed in bench_run.cpp.

idf_component_register(
    SRCS "bench_run.cpp" "bench_delivery_arms.cpp" "bench_spelling_arms.cpp"
         "bench_field_write_arms.cpp" "bench_plain_value_arms.cpp" "bench_noise_arms.cpp"
    INCLUDE_DIRS "include"
    # `libtracer` is the name the in-tree component directory (cpp/integrations/esp-idf/libtracer)
    # registers under; an image that vendors it under another name renames this requirement.
    REQUIRES libtracer
    PRIV_REQUIRES esp_hw_support esp_rom heap freertos esp_netif lwip mbedtls
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_23)
