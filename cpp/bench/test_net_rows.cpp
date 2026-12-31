/**
 * @file
 * @brief Self-test for the two-process network benches' row rule (`bench_net.hpp`): every
 *        payload size prints exactly one `RESULT` row, whether or not its EOF markers arrived.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A UDP blast can overflow the receive buffer and drop all eight markers of a size. The next
 * size's first payload closes it then (#3424), and the end of the stream closes the last one
 * (#3601). Payloads are built in-process: no network, no subprocess. Not named bench_* for the
 * reason test_compose_record gives.
 *
 *     ./build/test_net_rows       # exit 0 = every expectation held
 */
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "bench_net.hpp"

using bench::net::Phase;

namespace {

/** @brief One size of a stream: its payload bytes, and whether an EOF marker survived. */
using size_run_t = std::pair<std::size_t, bool>;

/** @brief Feed @p sizes to one subscriber, end the stream, and return the sizes of its rows. */
[[nodiscard]] std::string rows(const std::vector<size_run_t>& sizes) {
    std::fflush(stdout);
    std::FILE* const cap = std::tmpfile();
    const int saved = ::dup(STDOUT_FILENO);
    ::dup2(::fileno(cap), STDOUT_FILENO);

    bench::net::SubState state("test", "net-udp");
    std::vector<std::uint8_t> buf;
    const auto feed = [&](std::size_t size, Phase phase) {
        bench::net::make_payload(buf, size, phase);
        state.on_payload(std::as_bytes(std::span<const std::uint8_t>(buf)));
    };
    for (const auto& [size, eof] : sizes) {
        for (int i = 0; i < 4; ++i) feed(size, bench::net::kLatency);
        for (int i = 0; i < 4; ++i) feed(size, bench::net::kThroughput);
        for (int i = 0; eof && i < 8; ++i) feed(16, bench::net::kEof);
    }
    state.finish();

    std::fflush(stdout);
    ::dup2(saved, STDOUT_FILENO);
    ::close(saved);
    std::rewind(cap);
    std::string out;
    char line[1024];
    while (std::fgets(line, sizeof line, cap) != nullptr) {
        std::size_t size = 0;
        if (std::sscanf(line, "RESULT\ttest\tnet-udp\t%zu\t", &size) == 1)
            out += std::to_string(size) + " ";
    }
    std::fclose(cap);
    return out;
}

}  // namespace

int main() {
    (void)bench::wire_stamp();  // calibrate (its TIMER line is not a row) before the first capture
    const std::pair<const char*, std::vector<size_run_t>> cases[] = {
        {"every EOF arrives", {{16, true}, {64, true}, {128, true}}},
        {"a middle size loses its EOFs", {{16, true}, {64, false}, {128, true}}},
        {"the last size loses its EOFs", {{16, true}, {64, true}, {128, false}}},
        {"every size loses its EOFs", {{16, false}, {64, false}, {128, false}}},
    };
    int failed = 0;
    for (const auto& [what, sizes] : cases) {
        const std::string got = rows(sizes);
        const bool ok = got == "16 64 128 ";
        std::printf("%s  %s: rows %s\n", ok ? "ok  " : "FAIL", what, got.c_str());
        failed += ok ? 0 : 1;
    }
    const bool idle = rows({}).empty();
    std::printf("%s  a stream with no payload prints no row\n", idle ? "ok  " : "FAIL");
    failed += idle ? 0 : 1;
    std::printf("test_net_rows: %s\n", failed == 0 ? "PASS" : "FAIL");
    return failed == 0 ? 0 : 1;
}
