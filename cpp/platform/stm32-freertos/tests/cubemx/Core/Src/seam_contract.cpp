/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/** @file @brief The seam contract suites on this chip: one task that runs both. */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/tcpip.h"
#include "main.h"

int seam_contract_main();  // cpp/platform/blocks/contract/tests/seam_contract_test.cpp
int thread_id_main();      // cpp/platform/blocks/contract/tests/thread_id_test.cpp

/** @brief Failed suites, 0 to 2, or -1 while they run: what a debugger reads. */
volatile int g_verdict = -1;

int main() {
    HAL_Init();
    tcpip_init(nullptr, nullptr);
    (void)xTaskCreate(
        [](void*) {
            const int contract = seam_contract_main();
            const int thread_id = thread_id_main();
            g_verdict = (contract != 0 ? 1 : 0) + (thread_id != 0 ? 1 : 0);
            vTaskDelete(nullptr);
        },
        "contract", 2048, nullptr, 5, nullptr);
    vTaskStartScheduler();
    for (;;) {
    }
}
