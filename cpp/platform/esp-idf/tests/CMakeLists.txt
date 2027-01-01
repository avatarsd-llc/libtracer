# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

# The esp-idf platform's host suites (#3256): its chip TUs compiled on the host against fakes of
# the IDF facilities they rest on (host/fake_idf, host/fake_sdkconfig). They carry the ctest label
# `esp_idf`; the twai module's own suites are in ../twai/tests.

# #2416 — static_thread_t as a chip spawns it: the FreeRTOS block's REAL
# src/static_thread.cpp compiled against
# the FreeRTOS block's `sync` seam, fake_idf's FreeRTOS declarations and an empty sdkconfig.h, so
# the static-task spawn (one block from the source, xTaskCreateStaticPinnedToCore) runs on a host.
# It links NO libtracer: here static_thread_t has its FreeRTOS layout, which the library's POSIX
# objects do not share. It takes the library's include directories and definitions only, after
# the FreeRTOS block's, whose `sync` seam header therefore answers ahead of the std block's.
add_executable(static_thread_freertos_test host/static_thread_freertos_test.cpp
                                           ${LIBTRACER_SOURCES_STATIC_THREAD_FREERTOS})
target_include_directories(static_thread_freertos_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/host/fake_sdkconfig"
    "${CMAKE_CURRENT_SOURCE_DIR}/host/fake_idf"
    "${LIBTRACER_BLOCKS_DIR}/freertos/include"
    $<TARGET_PROPERTY:libtracer,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(static_thread_freertos_test PRIVATE
    $<TARGET_PROPERTY:libtracer,INTERFACE_COMPILE_DEFINITIONS>)
target_link_libraries(static_thread_freertos_test PRIVATE Threads::Threads)
libtracer_test_warnings(static_thread_freertos_test)
add_test(NAME static_thread_freertos COMMAND static_thread_freertos_test)
set_tests_properties(static_thread_freertos PROPERTIES TIMEOUT 60)

libtracer_link_module_tests(esp_idf)
