/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief The ESP-IDF entry of every ladder program (docs/examples/first.md): the program is
 *        `example_main()`, the platform is this file. The Linux twin is
 *        cpp/core/examples/platform/linux/main.cpp.
 */

#include <cstdio>
#include <cstdlib>

#include "sdkconfig.h"

int example_main();

extern "C" void app_main(void) {
    const int rc = example_main();
    std::printf("RESULT %s\n", rc == 0 ? "ok" : "FAIL");
#if CONFIG_IDF_TARGET_LINUX
    std::exit(rc);  // on the linux target CI reads the exit status; on a chip an exit is a reset
#endif
}
