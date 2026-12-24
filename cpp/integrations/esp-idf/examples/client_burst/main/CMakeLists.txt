# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# A chip target joins Wi-Fi through esp_netif and esp_wifi; the `linux` target has host sockets.
set(requires libtracer)
if(NOT IDF_TARGET STREQUAL "linux")
    list(APPEND requires esp_netif esp_wifi esp_event nvs_flash)
endif()
idf_component_register(SRCS "app_main.cpp" INCLUDE_DIRS "." REQUIRES ${requires})
target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_23)
