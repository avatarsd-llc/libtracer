# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

idf_component_register(
    SRCS "app_main.cpp"
    INCLUDE_DIRS "."
    REQUIRES libtracer
    PRIV_REQUIRES nvs_flash esp_wifi esp_netif esp_event esp_timer lwip
)
target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_23)

# Count every tcp_write lwIP makes, with its copy flag, in this example only: the wrapper in
# app_main.cpp forwards to the real one.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=tcp_write")
