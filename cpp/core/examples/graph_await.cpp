/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief ONE CONCEPT — `await` is a one-shot subscription: the next write here ends it, once.
 *
 * `await` arms a `graph::await_t` and returns at once (RFC-0030 §10.4): the first write after it
 * is delivered to the record's sink, and the edge is gone in the same step, so a second write
 * delivers nothing. libtracer waits for nothing and reads no clock. A synchronous await is the
 * application's own wait on that record, with its own deadline: `tr::platform::await_sync`
 * waits on a condition variable, and a deadline that passes first answers `TIMEOUT`, which is
 * how a consumer tells a quiet vertex from a delivered value.
 *
 * Runs under ctest as `example_graph_await`; returns non-zero on any failed check.
 */

#include <chrono>
#include <cstdio>
#include <span>
#include <string_view>

#include "libtracer/platform/waiter.hpp"
#include "libtracer/tracer.hpp"

namespace {

using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;

/** @brief An owned one-segment view over @p text. */
tr::view::view_t value_of(std::string_view text) {
    return *tr::view::over_bytes(std::as_bytes(std::span<const char>(text.data(), text.size())));
}

/** @brief Report expectation @p what and record a failure on @p ok. */
void check(bool& ok, bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    ok = ok && cond;
}

/** @brief What the await's sink saw. */
struct seen_t {
    int ends = 0;
    std::size_t bytes = 0;
};

/** @brief The await's sink: it runs once, on the writer's thread. */
void on_end(void* ctx, const tr::graph::pending_outcome_t& out) {
    auto& s = *static_cast<seen_t*>(ctx);
    ++s.ends;
    s.bytes = out.error ? 0 : out.payload.total_length();
}

}  // namespace

int main() {
    tr::graph::graph_t g;
    bool ok = true;

    const auto temp = g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    const auto p = g.make_path("/sensor/temp");
    if (!p) return 1;

    // Armed, then written twice: the first write ends the await, the second finds no edge.
    seen_t seen;
    tr::graph::await_t a{&on_end, &seen};
    check(ok, g.await(*p, a).has_value(), "await arms and returns at once");
    (void)g.write(temp, value_of("21.5C"));
    (void)g.write(temp, value_of("22.0C"));
    check(ok, seen.ends == 1 && seen.bytes != 0 && !a.armed(),
          "the first write ends it with the value, and only once");

    // The application's wait: nothing writes /sensor/temp again, so its deadline, 20 ms on the
    // application's own clock, passes first and the await ends as TIMEOUT.
    tr::platform::posix_waiter_t w;
    const auto quiet = tr::platform::await_sync(
        g, *p, w, tr::platform::posix_waiter_t::clock_t::now() + std::chrono::milliseconds(20));
    check(ok, !quiet && quiet.error() == status_t::TIMEOUT, "an expired deadline answers TIMEOUT");
    std::printf("await ended once and timed out once, as expected\n");
    return ok ? 0 : 1;
}
