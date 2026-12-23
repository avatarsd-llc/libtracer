/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief ONE CONCEPT — `expires_ns` is evaluated against the CALLER's `now`, at check time.
 *
 * An ACE may carry an absolute deadline: `expires_ns`, nanoseconds on the application's clock,
 * with `0` meaning "never". It is not a timer and nothing sweeps it — the policy compares it to
 * the `now` its caller passed in, on every single check. At the `graph_t` door that `now` is
 * the application's: the subject-lookup hook writes it beside the subject token, and the
 * library reads no clock of its own (RFC-0037). That is why the graph caches the merged
 * effective-ACE list but never a verdict: a merge stays valid as the clock moves, so expiry
 * needs no invalidation mechanism at all (ADR-0050).
 *
 * The consequence to hold on to is the one that catches people out: an expired ACE grants
 * nothing AND still closes the vertex. Presence is what closes (see acl_open_by_default), and
 * an expired entry is present. A temporary grant that lapses therefore does not restore the
 * open state it replaced — it leaves the vertex shut to everyone.
 *
 * This runs against the PURE surface — `effective_acl_t` takes `now` as a parameter, so the
 * example can step the clock without sleeping — and then confirms the same rule at the real
 * `graph_t` door, where the hook hands in the application's `now`. A hook that hands in none
 * fails every lease closed.
 *
 * Runs under ctest as `example_acl_expiry`; returns non-zero on any failed check.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/security_acl.hpp"

namespace {

using tr::graph::ace_t;
using tr::graph::acl_right_t;
using tr::graph::effective_acl_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;

/** @brief Report expectation @p what and record a failure on @p ok. */
void check(bool& ok, bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    ok = ok && cond;
}

/** @brief @p s as opaque subject-token bytes. */
std::vector<std::byte> as_bytes(std::string_view s) {
    std::vector<std::byte> out(s.size());
    std::memcpy(out.data(), s.data(), s.size());
    return out;
}

/** @brief Append @p subject to the gate's buffer @p out. A refused append answers a code other
 *         than `ACCESS_DENIED`: the operation is refused, and the caller is still a subject. */
std::expected<void, tr::wire::err_t> put_subject(tr::mem::bytes_t& out, std::string_view subject) {
    if (!out.append(reinterpret_cast<const std::byte*>(subject.data()), subject.size()))
        return std::unexpected(tr::wire::err_t::FLOW_BACKPRESSURE);
    return {};
}

/** @brief The application's clock: here a number the example sets, never a clock read. */
struct app_clock_t {
    bool running = true;   /**< @brief False models an application with no clock. */
    std::uint64_t now = 0; /**< @brief The application's `now`, in its own ns. */
};

/** @brief The caller context IS the subject token, and the app's `now` rides beside it. */
std::expected<void, tr::wire::err_t> caller_is_subject(void* ctx, std::string_view caller,
                                                       tr::mem::bytes_t& out,
                                                       std::uint64_t& now_ns) {
    const auto& clock = *static_cast<const app_clock_t*>(ctx);
    if (clock.running) now_ns = clock.now;  // left alone, `now_ns` says "no now supplied"
    return put_subject(out, caller);
}

/** @brief @p right as the single `access_mask` bit it is. */
constexpr std::uint32_t bit(acl_right_t right) { return static_cast<std::uint32_t>(right); }

/** @brief A one-byte VALUE. */
tr::view::view_t some_value() {
    const std::byte one[1] = {std::byte{0x01}};
    return *tr::view::over_bytes(one);
}

/** @brief True iff @p r was refused by an ACL gate. */
template <class T>
bool denied(const tr::graph::result_t<T>& r) {
    return !r.has_value() && r.error() == status_t::PERMISSION_DENIED;
}

/** @brief A visitor's badge, valid until @ref kDeadline. */
constexpr std::uint64_t kDeadline = 1'800'000'000'000'000'000ULL;  // ~2027-01-15, in ns

}  // namespace

int main() {
    bool ok = true;

    // The pure surface: build one effective-ACE list ONCE, then ask it about several `now`s.
    // Nothing below rebuilds or invalidates it — that is the property being shown.
    const ace_t issued[] = {{.subject = tr::graph::subject_of("visitor"),
                             .access_mask = bit(acl_right_t::READ),
                             .expires_ns = kDeadline}};
    effective_acl_t merged;
    check(ok, merged.append_own(issued), "the merge copies the list into its table");
    const std::span<const std::byte> visitor_bytes = issued[0].subject;
    const std::vector<std::byte> other = as_bytes("resident");

    check(ok, merged.allows(visitor_bytes, bit(acl_right_t::READ), kDeadline - 1),
          "one nanosecond before the deadline, the badge works");
    check(ok, !merged.allows(visitor_bytes, bit(acl_right_t::READ), kDeadline),
          "AT the deadline it does not — expiry is `expires_ns <= now`, not `<`");
    check(ok, !merged.allows(visitor_bytes, bit(acl_right_t::READ), kDeadline + 1),
          "and after it, of course, it does not");
    check(ok, merged.allows(visitor_bytes, bit(acl_right_t::READ), kDeadline - 1),
          "the SAME list answers yes again for an earlier `now`: no state changed, nothing "
          "was invalidated, and nothing had to be");

    // The expired entry is still an entry, so the vertex it guards stays shut.
    check(ok, !merged.allows(other, bit(acl_right_t::READ), kDeadline - 1),
          "the resident was never granted anything, and a present ACE closes the vertex");
    check(ok, !merged.allows(other, bit(acl_right_t::READ), kDeadline + 1),
          "…and the badge lapsing does not reopen it — this is the trap worth remembering");

    // `0` is not a deadline in the distant past; it means the ACE never expires.
    const ace_t permanent[] = {
        {.subject = tr::graph::subject_of("resident"), .access_mask = bit(acl_right_t::READ)}};
    effective_acl_t forever;
    check(ok, forever.append_own(permanent), "the merge copies the list into its table");
    check(ok, forever.allows(other, bit(acl_right_t::READ), kDeadline + 1),
          "expires_ns == 0 means never expires, not expired at the epoch");

    // The same predicate at the real door, where `now` is whatever the application's hook says.
    app_clock_t clock{.now = kDeadline - 1};
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, &clock});
    const vertex_handle_t v = g.register_vertex(path_t("/room"), role_t::STORED_VALUE);
    (void)g.write(v, some_value());
    const ace_t both[] = {
        {.subject = tr::graph::subject_of("visitor"),
         .access_mask = bit(acl_right_t::READ),
         .expires_ns = kDeadline},
        {.subject = tr::graph::subject_of("resident"), .access_mask = bit(acl_right_t::READ)},
    };
    (void)g.write(path_t("/room:acl"), *tr::view::over_bytes(tr::graph::encode_acl(both)));
    check(ok, g.read(v, "visitor").has_value(), "the app's clock says before the deadline: reads");
    clock.now = kDeadline;
    check(ok, denied(g.read(v, "visitor")), "the app's clock reaches the deadline: refused");
    // An application with no clock supplies no `now`. A lease then cannot be proved live, so it
    // grants nothing; a standing grant is untouched, because it never asks.
    clock = {.running = false};
    check(ok, denied(g.read(v, "visitor")), "no now supplied: the lease fails closed");
    check(ok, g.read(v, "resident").has_value(), "no now supplied: the standing grant still reads");

    std::printf("one ACE list, four verdicts, zero invalidations — deadline %llu ns\n",
                static_cast<unsigned long long>(kDeadline));
    return ok ? 0 : 1;
}
