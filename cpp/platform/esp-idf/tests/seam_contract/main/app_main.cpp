/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The seam contract suite on the esp-idf platform (#3256): runs the `sync`, `random`,
 *        `socket` and `wait` suite and the `thread_id` suite, and on the `linux` target exits
 *        with their verdict (0 when both pass), which is the CI gate.
 */

#include <cstdio>
#include <cstdlib>

#include "sdkconfig.h"

int seam_contract_main();  // cpp/platform/blocks/contract/tests/seam_contract_test.cpp
int thread_id_main();      // cpp/platform/blocks/contract/tests/thread_id_test.cpp

extern "C" void app_main(void) {
    const int contract = seam_contract_main();
    const int thread_id = thread_id_main();
    const int verdict = contract == 0 && thread_id == 0 ? 0 : 1;
    std::printf("seam contract on esp-idf: %s\n", verdict == 0 ? "PASS" : "FAIL");
    std::fflush(stdout);
#if defined(CONFIG_IDF_TARGET_LINUX)
    std::exit(verdict);
#endif
}
