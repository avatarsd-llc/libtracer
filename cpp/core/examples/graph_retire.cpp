/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief ONE CONCEPT — retirement: leaving the graph is emptying a vertex, not erasing it.
 *
 * `retire` marks a vertex and its whole subtree logically absent (RFC-0009 §A.1/§B): the
 * path then reads `NOT_FOUND`, identical to never-existed — there is no distinct `retired`
 * status. The vertex OBJECT is not freed (ADR-0057, insert-only), and a later registration at
 * the path reuses it; an outstanding `vertex_handle_t` names the registration it was minted
 * for, so after the retirement it acts on nothing, the new registration included (#3428).
 *
 * Retirement delivers nothing and wakes no `await` (§B.5): a composite subscriber is never
 * told a child went away, so disappearance is observable only by re-reading
 * (`docs/reference/02-graph-model.md` §Retirement notification).
 *
 * Runs under ctest as `example_graph_retire`; returns non-zero on any failed check.
 */

#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>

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

}  // namespace

int main() {
    tr::graph::graph_t g;
    bool ok = true;

    const auto air = g.register_vertex(path_t("/zone/air"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/zone/air/humidity"), role_t::STORED_VALUE);
    (void)g.write(air, value_of("ok"));

    check(ok, g.retire(air).has_value(), "retire succeeds");
    check(ok, !g.find(path_t("/zone/air").key()), "the retired path no longer resolves");
    check(ok, !g.find(path_t("/zone/air/humidity").key()), "retirement takes the whole subtree");

    const auto r = g.read(path_t("/zone/air"));
    check(ok, !r && r.error() == status_t::NOT_FOUND,
          "a retired path reads NOT_FOUND, exactly like never-existed");
    const auto stale = g.write(air, value_of("late"));
    check(ok, !stale && stale.error() == status_t::NOT_FOUND,
          "the old handle names the retired registration: a write through it is NOT_FOUND");
    check(ok, g.retire(air).has_value(),
          "retiring an already-retired vertex is a no-op, not an error");

    // A write does not revive it: the retired address is missing, and a miss creates nothing
    // (RFC-0030 §7.1). A later registration does; the revived vertex inherits nothing (§B.6).
    const auto w = g.write(path_t("/zone/air"), value_of("fresh"));
    check(ok, !w && w.error() == status_t::NOT_FOUND,
          "a write to the retired address is NOT_FOUND");
    const auto revived = g.try_register_vertex(path_t("/zone/air"), role_t::STORED_VALUE);
    check(ok, revived.has_value(), "a registration revives a retired address");
    check(ok, g.write(*revived, value_of("fresh")).has_value(),
          "the new registration's handle writes it");
    const auto old = g.read(air);
    check(ok, !old && old.error() == status_t::NOT_FOUND,
          "the old handle still acts on nothing: it never reaches the new owner's vertex");
    return ok ? 0 : 1;
}
