/**
 * @file
 * @brief Self-test for the shared arm sets' result line (tr_bench_arms/sampler.hpp): one draw
 *        in a row's timed writes fails its hard limit (#3562).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Written from the failing direction. The per-write counts were once truncated (n * 100 / 2000),
 * so 1 to 19 allocations, frees, copies or heap draws in a row's 2000 timed writes printed 0.00
 * and passed `zero-alloc-copy` and `no-heap`. Here one event in 2000 operations must print 0.01
 * and fail each limit it counts against; zero events must pass.
 *
 *     ./build/test_result_line       # exit 0 = every expectation held
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "sampler.hpp"
#include "table.hpp"

namespace {

int g_failed = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++g_failed;
    }
}

/** @brief A row that ran, with every count 0 per 2000 operations, and the hard limits on. */
tr::bench::result_t clean_row() {
    tr::bench::result_t r;
    r.set = "test";
    r.row = "one-draw";
    r.best.ran = true;
    r.allocs_x100 = tr::bench::per_op_x100(0, 2000);
    r.frees_x100 = tr::bench::per_op_x100(0, 2000);
    r.copies_x100 = tr::bench::per_op_x100(0, 2000);
    r.heap_x100 = tr::bench::per_op_x100(0, 2000);
    r.limit = tr::bench::limit_t::ZERO_ALLOC_COPY;
    r.no_heap = true;
    return r;
}

/** @brief Print @p r's line and say whether it failed, by the table's count and the verdict. */
bool fails(const tr::bench::result_t& r, const char* field) {
    static char text[1024];
    tr::bench::table_t out(text, sizeof text);
    tr::bench::put_result(out, r);
    (void)out.finish();
    std::printf("%s", text);
    expect(std::strstr(text, field) != nullptr, "the count prints as 0.01, never 0.00");
    const bool failed = out.fails() == 1;
    expect(failed == (std::strstr(text, "verdict=fail") != nullptr),
           "the table's fail count agrees with the verdict");
    return failed;
}

}  // namespace

int main() {
    expect(tr::bench::per_op_x100(0, 2000) == 0, "0 in 2000 is 0.00");
    expect(tr::bench::per_op_x100(1, 2000) == 1, "1 in 2000 rounds up to 0.01");
    expect(tr::bench::per_op_x100(19, 2000) == 1, "19 in 2000 rounds up to 0.01");
    expect(tr::bench::per_op_x100(2000, 2000) == 100, "2000 in 2000 is 1.00");
    expect(tr::bench::per_op_x100(1, 0) == -1, "no operations is not measured");

    expect(!fails(clean_row(), "allocs=0.00"), "a row with no draw passes");
    tr::bench::result_t r = clean_row();
    r.allocs_x100 = tr::bench::per_op_x100(1, 2000);
    expect(fails(r, "allocs=0.01"), "one allocation fails zero-alloc-copy");
    r = clean_row();
    r.frees_x100 = tr::bench::per_op_x100(1, 2000);
    expect(fails(r, "frees=0.01"), "one free fails zero-alloc-copy");
    r = clean_row();
    r.copies_x100 = tr::bench::per_op_x100(1, 2000);
    expect(fails(r, "copies=0.01"), "one copy fails zero-alloc-copy");
    r = clean_row();
    r.limit = tr::bench::limit_t::REPORT;  // no-heap alone
    r.heap_x100 = tr::bench::per_op_x100(1, 2000);
    expect(fails(r, "heap=0.01"), "one platform-heap draw fails no-heap");

    std::printf("%s\n", g_failed == 0 ? "test_result_line: PASS" : "test_result_line: FAIL");
    return g_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
