/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief The host twin of the control-loop example: the loop of control_loop.hpp on two threads,
 *        checked against a known second-order plant. Page: docs/examples/control-loop.md.
 *
 * A board paces the passes with a timer. Here nothing is real time, so the pass thread waits for
 * the drain instead, and a busy machine makes the run slower and never incomplete.
 *
 * Runs under ctest as `example_control_loop`; returns non-zero on any failed check.
 */

#include "control_loop.hpp"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <semaphore>
#include <thread>

#include "libtracer/core/graph.hpp"

namespace {

/** @brief Report expectation @p what and record a failure on @p ok. */
void check(bool& ok, bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    ok = ok && cond;
}

/** @brief A whole run with a drain thread beside it; true when it is complete and correct. */
bool run() {
    const auto loop = std::make_unique<control_loop::loop_t>(tr::mem::default_root());
    if (!loop->wire()) return false;
    control_loop::drain_t drain(*loop);
    control_loop::analysis_t analysis;

    // `room` is how many batches the pass thread may still write before the ring could wrap.
    constexpr int kRoom = control_loop::kDepth / control_loop::kBatch;
    constexpr std::uint32_t kBatches = control_loop::kPasses / control_loop::kBatch;
    static_assert(control_loop::kPasses % control_loop::kBatch != 0, "the tail is drained too");
    std::counting_semaphore<> room(kRoom);
    std::counting_semaphore<> filled(0);
    std::thread drainer([&] {
        for (std::uint32_t i = 0; i < kBatches; ++i) {
            filled.acquire();
            drain.drain(analysis);
            room.release();
        }
    });
    for (std::uint32_t k = 0; k < control_loop::kPasses; ++k) {
        if (k % control_loop::kBatch == 0) room.acquire();
        loop->pass();
        if ((k + 1) % control_loop::kBatch == 0) filled.release();
    }
    drainer.join();
    drain.drain(analysis);  // the records after the last whole batch

    bool ok = control_loop::report(*loop, drain, analysis);
    for (const tr::graph::vertex_handle_t v : loop->loop_vertices())
        check(ok, !loop->graph().read(v), "a loop vertex retains nothing");
    check(ok, loop->capture_draws() > 0, "the source does count: the capture's records draw");
    return ok;
}

/** @brief A drain that comes too late: the run must say that it is not valid. */
bool late_drain_is_caught() {
    const auto loop = std::make_unique<control_loop::loop_t>(tr::mem::default_root());
    if (!loop->wire()) return false;
    control_loop::drain_t drain(*loop);
    control_loop::analysis_t analysis;
    for (std::uint32_t k = 0; k < control_loop::kDepth + 5; ++k) loop->pass();
    drain.drain(analysis);

    bool ok = true;
    std::printf("a drain five passes too late:\n");
    check(ok, loop->refused() == 0, "no write was refused: the ring dropped its oldest records");
    check(ok, drain.lost() == 5, "seq shows the five that are missing");
    check(ok, !control_loop::complete(*loop, drain), "so the run is not valid");
    return ok;
}

}  // namespace

int main() {
    const bool ok = run() & late_drain_is_caught();
    std::printf("control_loop: %s\n", ok ? "all checks passed" : "FAILED");
    return ok ? 0 : 1;
}
