/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/** @file @brief The seam contract suites on this chip, and one of its own: one task runs all. */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/qsbr.hpp"
#include "libtracer/platform/sync.hpp"
#include "lwip/tcpip.h"
#include "main.h"
#include "test_support.hpp"

int seam_contract_main();  // cpp/platform/blocks/contract/tests/seam_contract_test.cpp
int thread_id_main();      // cpp/platform/blocks/contract/tests/thread_id_test.cpp

/**
 * @brief A task that ended gives its per-thread cells back: twice as many tasks as there are QSBR
 *        cells, one after another, and each one finds a cell.
 */
static int task_exit_main() {
    unsigned claimed = 0;
    for (std::size_t i = 0; i < 2 * tr::graph::kQsbrParticipants; ++i) {
        tr::static_thread_t task;
        (void)task.start(
            [](void* count) {
                namespace qsbr = tr::graph::detail_qsbr;
                if (qsbr::claim(qsbr::rec()) != qsbr::kNoCell) ++*static_cast<unsigned*>(count);
            },
            &claimed, 0, "tr_exit", tr::mem::heap_source());
        task.join();
    }
    tr::testing::check(claimed == 2 * tr::graph::kQsbrParticipants,
                       "each of a line of tasks claims a QSBR cell the one before gave back");
    return tr::testing::summary("task_exit");
}

/** @brief Failed suites, 0 to 3, or -1 while they run: what a debugger reads. */
volatile int g_verdict = -1;

int main() {
    HAL_Init();
    tcpip_init(nullptr, nullptr);
    (void)xTaskCreate(
        [](void*) {
            const int contract = seam_contract_main();
            const int thread_id = thread_id_main();
            const int task_exit = task_exit_main();
            g_verdict =
                (contract != 0 ? 1 : 0) + (thread_id != 0 ? 1 : 0) + (task_exit != 0 ? 1 : 0);
            vTaskDelete(nullptr);
        },
        "contract", 2048, nullptr, 5, nullptr);
    vTaskStartScheduler();
    for (;;) {
    }
}
