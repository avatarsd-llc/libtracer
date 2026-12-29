/**
 * @file
 * @brief The shared arm sets as ONE call an ESP-IDF application links in (#3185, #3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Link this component (`tr_bench_arms`) and the `libtracer` component into any ESP-IDF image,
 * call @ref tr_bench_delivery_run from a task, and send the text it writes wherever the image
 * sends text. It prints nothing, opens no console, needs no `app_main` and no network, and never
 * writes NVS or any flash partition. The text holds the Markdown tables and one `TRB1` result
 * line per row (cpp/bench/tr_bench_arms/sampler.hpp), ending with `TRB1-END`.
 */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Run every arm set and write the whole result, as Markdown text, into @p out_table.
 *
 * Blocking, a few seconds at 160 MHz; call it from a task, not from an ISR or a timer callback,
 * and not concurrently with itself (the bench keeps its graph and results in static storage).
 *
 * **Caller stack: 8 KiB.** The large objects stay off the caller's stack: each arm's
 * `graph_t` and the result table are static in the component, and the samples are on the heap.
 * What remains on the stack is the library's own write and delivery path plus small frames.
 * The `delivery_bench` example runs this call in an 8 KiB task and prints the bytes it used,
 * which is the measured figure. An arm set added later (table.hpp) must keep its own large
 * objects, such as a router or a graph, in static storage the same way, or restate this figure.
 *
 * It allocates while it runs (the graphs it measures draw from the platform heap and free
 * everything before it returns) but never for the output: the text goes only into the
 * caller's buffer, which is always NUL-terminated when @p cap > 0.
 *
 * The image should set `CONFIG_LIBTRACER_INSTRUMENT_COUNTERS=y`; without it the table says
 * the `tick_resolve` and `ancestor_walks` columns prove nothing.
 *
 * The buffer size the text needs, with its margin, is stated in cpp/bench/README.md. A smaller one
 * is filled as far as it goes, and then its last bytes (before the closing NUL) are overwritten
 * with a
 * `[TRUNCATED: buffer of N B, the table needs M B]` line, which may cut the table mid-line.
 *
 * @param out_table The caller's buffer.
 * @param cap       Its size in bytes, NUL included.
 * @return The length the whole text needs, NUL excluded. Less than @p cap means the buffer
 *         holds all of it; otherwise it holds a truncated copy, marked as such.
 */
size_t tr_bench_delivery_run(char* out_table, size_t cap);

#ifdef __cplusplus
}
#endif
