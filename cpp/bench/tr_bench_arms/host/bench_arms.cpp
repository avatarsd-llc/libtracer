/**
 * @file
 * @brief bench_arms: the shared arm sets on the host, through the host shim (#3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Prints the same tables and `TRB1` result lines the ESP32-C6 image prints (sampler.hpp), timed
 * on PMU `cycles:u` where the kernel lets user space read it, on TSC ticks otherwise (the
 * `unit` field says which). Exits 1 when a row fails its limit, so a CI leg running it is a
 * check of the deterministic limits; its cycle figures are not gated.
 */
#include <cstdio>
#include <cstdlib>

#include "sampler.hpp"
#include "table.hpp"

int main() {
    // The whole run's text; sized in cpp/bench/README.md ("The text buffer").
    static char text[48 * 1024];
    tr::bench::table_t out(text, sizeof text);
    tr::bench::shared_arm_sets(out);
    tr::bench::put_end(out);
    const std::size_t need = out.finish();
    std::fwrite(text, 1, need < sizeof text ? need : sizeof text - 1, stdout);
    std::putchar('\n');
    return out.fails() == 0 && need < sizeof text ? EXIT_SUCCESS : EXIT_FAILURE;
}
