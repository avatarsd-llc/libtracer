/**
 * @file
 * @brief Test-side adapters that hand a CAPTURING lambda to `graph_t`'s `{fn, ctx}`
 *        configuration seams (#1049).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `graph_hooks_t::remote_delivery` / `graph_hooks_t::subscription_observer` take the ADR-0047 pair
 * — a bare function pointer plus an opaque context — because a `std::function` cannot be published
 * coherently to a racing reader: assigning one DESTROYS the old target, so a setter racing a
 * hot-path reader freed the captured state that reader was standing on (#1049). Production installs
 * a captureless thunk over a long-lived object (`fwd_router_t` passes `this`), which is exactly
 * what the shape is for.
 *
 * Tests, though, overwhelmingly want a lambda that captures a counter on the stack. These
 * guards are that: a named local that OWNS the callable, installs a captureless thunk over
 * itself, and lives to the end of the enclosing scope. The ownership is the point — it is the
 * lifetime obligation the seam states, made local and visible, rather than a `std::function`
 * smuggled back into the graph. Immovable and non-copyable on purpose: the installed context
 * is `this`, so a moved guard would leave the graph pointing at a dead object.
 *
 * Beside them: the subject-seam and core-array conveniences the graph tests share
 * (`subject_into`, `read_subscribers`, `drain_unflushed`).
 *
 * `tr::testing` is a tests-only namespace — it is not a layer in the L0..L5 model and nothing
 * under `cpp/core/src` or `cpp/core/include` may name it.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libtracer/core/graph.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/view.hpp"

namespace tr::testing {

/** @brief Write @p token into a subject seam's caller buffer — the one step every test subject
 *         seam ends in (@ref tr::graph::subject_lookup_fn_t). A refused append answers
 *         a code other than `ACCESS_DENIED`: the operation is refused all the same. */
inline std::expected<void, tr::wire::err_t> subject_into(tr::mem::bytes_t& out,
                                                         std::span<const std::byte> token) {
    if (!out.append(token.data(), token.size()))
        return std::unexpected(tr::wire::err_t::FLOW_BACKPRESSURE);
    return {};
}

/** @brief @ref subject_into over a text token. */
inline std::expected<void, tr::wire::err_t> subject_into(tr::mem::bytes_t& out,
                                                         std::string_view token) {
    return subject_into(out, std::as_bytes(std::span(token.data(), token.size())));
}

/** @brief The subject seam most tests install: the caller context IS the subject token. */
inline std::expected<void, tr::wire::err_t> caller_is_subject_into(void* /*ctx*/,
                                                                   std::string_view caller,
                                                                   tr::mem::bytes_t& out,
                                                                   std::uint64_t&) {
    return subject_into(out, caller);
}

/** @brief `g.read_subscribers` copied into a `std::vector` — a test convenience over the
 *         core-array form the library serves. */
inline tr::graph::result_t<std::vector<tr::view::view_t>> read_subscribers(
    const tr::graph::graph_t& g, tr::graph::vertex_handle_t v, std::string_view caller = {}) {
    tr::mem::block_array_t<tr::view::view_t> out(tr::mem::heap_source());
    const tr::graph::result_t<std::size_t> n = g.read_subscribers(v, out, caller);
    if (!n) return std::unexpected(n.error());
    return std::vector<tr::view::view_t>(out.begin(), out.end());
}

/** @brief `g.drain_unflushed` into a `std::vector` (overwritten on success) — a test
 *         convenience over the core-array form the library serves. */
inline tr::graph::result_t<std::size_t> drain_unflushed(tr::graph::graph_t& g,
                                                        tr::graph::vertex_handle_t v,
                                                        std::vector<tr::graph::value_ref_t>& out,
                                                        std::uint64_t* gap_before = nullptr) {
    tr::mem::block_array_t<tr::graph::value_ref_t> got(tr::mem::heap_source());
    const tr::graph::result_t<std::size_t> n = g.drain_unflushed(v, got, gap_before);
    if (n) out.assign(got.begin(), got.end());
    return n;
}

/**
 * @brief The FNV-1a hash (top bit clear) a test link @p name is known by: the name of its
 *        connection vertex (@ref test_link).
 */
constexpr std::uint32_t test_link_hash(std::string_view name) noexcept {
    std::uint32_t h = 2166136261u;
    for (const char c : name) h = (h ^ static_cast<unsigned char>(c)) * 16777619u;
    return h & 0x7FFFFFFFu;
}

/** @brief The path of the connection vertex a test link @p hash has on its graph. */
inline tr::graph::path_t test_conn_path(std::uint32_t hash) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "/test-link/l%08x", static_cast<unsigned>(hash));
    return tr::graph::path_t(std::string_view(buf));
}
/** @brief The slot of @p hash's connection vertex on @p g, if it has one. */
inline std::optional<std::uint32_t> test_conn_slot(const tr::graph::graph_t& g,
                                                   std::uint32_t hash) {
    const std::optional<tr::graph::vertex_handle_t> v = g.find(test_conn_path(hash).key());
    if (!v) return std::nullopt;
    const std::optional<tr::graph::vertex_slot_t> slot = g.vertex_slot(*v);
    if (!slot) return std::nullopt;
    return slot->index;
}

/**
 * @brief The pair of a REAL connection vertex for the test link @p name on @p g (#3564): a routed
 *        edge delivers by the send its connection vertex carries, so a test names its links
 *        by this.
 *
 * Registered on first use and hidden from listings, so its generation is a real one the
 * delivery re-checks. Call it outside any delivery: it may register a vertex.
 */
inline tr::graph::link_pair_t test_link(tr::graph::graph_t& g, std::string_view name) {
    const std::uint32_t hash = test_link_hash(name);
    std::optional<std::uint32_t> slot = test_conn_slot(g, hash);
    if (!slot) {
        const tr::graph::result_t<tr::graph::vertex_handle_t> v =
            g.try_register_vertex(test_conn_path(hash), tr::graph::role_t::STORED_VALUE);
        if (!v) return {};
        (void)g.hide_from_enumeration(*v);
        const std::optional<tr::graph::vertex_slot_t> s = g.vertex_slot(*v);
        if (!s) return {};
        slot = s->index;
    }
    return tr::graph::link_pair_t{.conn = *slot};
}

/** @brief The pair of @p name's connection vertex on @p g if it has one yet, else none: the
 *         lookup for a caller that may not register a vertex. */
inline tr::graph::link_pair_t test_link(const tr::graph::graph_t& g, std::string_view name) {
    const std::optional<std::uint32_t> slot = test_conn_slot(g, test_link_hash(name));
    return slot ? tr::graph::link_pair_t{.conn = *slot} : tr::graph::link_pair_t{};
}

/** @brief The graph and the names a @ref name_test_links install answers with. */
struct test_link_names_t {
    const tr::graph::graph_t* g;           /**< @brief The graph. */
    const std::vector<std::string>* names; /**< @brief The names. */
};

/**
 * @brief Install on @p g the link-name answer a transport plane would (#1941): each of
 *        @p names for its @ref test_link pair. Only a build with the session seam stores the
 *        hook; elsewhere the install stores nothing. @p names must outlive @p g's use of it.
 */
inline void name_test_links(tr::graph::graph_t& g, const std::vector<std::string>& names) {
    static std::vector<std::unique_ptr<test_link_names_t>> installed;  // one per install
    installed.push_back(std::make_unique<test_link_names_t>(test_link_names_t{&g, &names}));
    g.set_hook(&tr::graph::graph_hooks_t::link_name,
               {[](void* ctx, tr::graph::link_pair_t link, std::span<char>) -> std::string_view {
                    const auto& in = *static_cast<const test_link_names_t*>(ctx);
                    for (const std::string& n : *in.names)
                        if (link.valid() && test_link(*in.g, n) == link) return n;
                    return {};
                },
                installed.back().get()});
}

/** @brief `g.evict_link_edges(name, test_link(g, name))` — a departure in a router-less test. */
inline std::size_t evict_test_link(tr::graph::graph_t& g, std::string_view name) {
    return g.evict_link_edges(name, test_link(g, name));
}

/**
 * @brief Install on @p r the link supplier a transport plane would (#1941): every inbound link
 *        NAME answers its @ref test_link pairs on @p g, and no index token.
 *
 * A resolver with no supplier admits no remote subscriber, because the edge would have nowhere
 * to deliver; a router-less test that drives remote subscribes through the resolver installs
 * this instead of a router.
 */
inline void carry_test_links(tr::graph::op_resolver_t& r, tr::graph::graph_t& g) {
    r.on_link_id(
        [](void* ctx, const tr::graph::inbound_ref_t& inbound) {
            return tr::graph::carried_link_t{
                .link = test_link(*static_cast<tr::graph::graph_t*>(ctx), inbound.link)};
        },
        &g);
}

/**
 * @brief Owns a capturing remote-delivery sink: every routed edge @p g admits while it lives
 *        delivers to it (#3564: the graph asks for a routed edge's send at its admission).
 *
 * Install it BEFORE the edges it should see: an edge admitted with no send never delivers.
 */
template <typename F>
class remote_sink_guard_t {
   public:
    /** @brief Answer @p g's routed admissions with a send into @p f until this guard dies. */
    remote_sink_guard_t(tr::graph::graph_t& g, F f) : g_(&g), fn_(std::move(f)) {
        g.set_hook(&tr::graph::graph_hooks_t::link_send,
                   {[](void* ctx, tr::graph::link_pair_t) -> const tr::graph::link_send_t* {
                        return &static_cast<remote_sink_guard_t*>(ctx)->send_;
                    },
                    this});
    }
    /** @brief Stop answering admissions. */
    ~remote_sink_guard_t() { g_->clear_hook(&tr::graph::graph_hooks_t::link_send, this); }
    remote_sink_guard_t(const remote_sink_guard_t&) = delete;            /**< @brief Immovable. */
    remote_sink_guard_t& operator=(const remote_sink_guard_t&) = delete; /**< @brief Immovable. */

   private:
    /** @brief The send, with the guard it forwards to. */
    struct send_t : tr::graph::link_send_t {
        remote_sink_guard_t* guard; /**< @brief Where the delivery goes. */
    };
    tr::graph::graph_t* g_; /**< @brief The graph whose admissions it answers. */
    F fn_;                  /**< @brief The owned callable the send forwards to. */
    /** @brief The send every routed edge admitted while this guard lives names. */
    const send_t send_{{.fn =
                            [](const tr::graph::link_send_t& self,
                               const tr::graph::remote_delivery_t& d, const tr::graph::value_t& v) {
                                static_cast<const send_t&>(self).guard->fn_(d, v);
                                return false;  // the test's sink ends no connection
                            }},
                       this};
};

template <typename F>
remote_sink_guard_t(tr::graph::graph_t&, F) -> remote_sink_guard_t<F>;

/** @brief Owns a capturing subscription observer and keeps it installed for its own lifetime. */
template <typename F>
class sub_observer_guard_t {
   public:
    /** @brief Install @p f on @p g; it stays installed until this guard dies. */
    sub_observer_guard_t(tr::graph::graph_t& g, F f) : fn_(std::move(f)) {
        g.set_hook(&tr::graph::graph_hooks_t::subscription_observer,
                   {[](void* ctx, const tr::graph::sub_event_t& e) {
                        static_cast<sub_observer_guard_t*>(ctx)->fn_(e);
                    },
                    this});
    }
    sub_observer_guard_t(const sub_observer_guard_t&) = delete;            /**< @brief Immovable. */
    sub_observer_guard_t& operator=(const sub_observer_guard_t&) = delete; /**< @brief Immovable. */

   private:
    F fn_; /**< @brief The owned callable the installed thunk forwards to. */
};

/** @brief CTAD so a call site spells `const sub_observer_guard_t obs(g, [&]{…});`. */
template <typename F>
sub_observer_guard_t(tr::graph::graph_t&, F) -> sub_observer_guard_t<F>;

/**
 * @brief A creation hook (RFC-0030 §7.2) that makes every missing child of its parent a plain
 *        `STORED_VALUE` vertex — what a test installs to keep "a write creates" below one
 *        parent. `ctx` is the graph.
 */
inline tr::graph::result_t<void> create_stored_value(void* ctx, tr::graph::vertex_handle_t,
                                                     std::span<const std::byte> child_key,
                                                     std::string_view, const tr::view::rope_t&) {
    auto& g = *static_cast<tr::graph::graph_t*>(ctx);
    const auto made =
        g.register_vertex_key(std::vector<std::byte>(child_key.begin(), child_key.end()),
                              tr::graph::role_t::STORED_VALUE);
    if (!made) return std::unexpected(made.error());
    return {};
}

/**
 * @brief Install @ref create_stored_value on @p parent.
 * @retval false The build has no creation-hook slot (`kCreationHooks` off), or the install
 *         was refused; a caller gates the assertions that need creation on it.
 */
inline bool allow_creation(tr::graph::graph_t& g, tr::graph::vertex_handle_t parent) {
    return g.set_creation_hook(parent, {&create_stored_value, &g}).has_value();
}

}  // namespace tr::testing
