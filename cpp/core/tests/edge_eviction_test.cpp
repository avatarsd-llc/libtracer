/**
 * @file
 * @brief RFC-0009 §D extended to peer departure — subscriber-edge eviction on link
 *        teardown, and edge-slot reuse.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * What ships without this: nothing evicts a departed link's subscriber edges, so every
 * browser session leaves its remote edges ACTIVE in every write fan-out forever
 * (~27 KB/session measured on the C6), and `add_edge` grows `subs_` without bound
 * because a freed slot is never reused. Assertions:
 *
 *   - `graph_t::evict_link_edges(link)` deactivates every subscriber edge stored
 *     against that link — deliveries to it STOP — while local edges, other links'
 *     edges, and the RFC-0005 subtree-listener bookkeeping survive intact;
 *   - slot indices of surviving edges never renumber (§D.2), a re-subscribe REUSES
 *     the freed slots before `subs_` grows, and the reused slot delivers;
 *   - `fwd_router_t::link_down` evicts the departed link's edges and leaves every other
 *     link's alone;
 *   - an edge admitted through `graph_t::field_write` (the RFC-0009 §D.1
 *     `:subscribers[N]` replace, which stores the inbound link only as the gate
 *     context) is reclaimed by that link's teardown too (#943);
 *   - the `add_child`-installed departure notifiers (point-to-point down, bus
 *     peer-down) reach the same hook — the seam every transport teardown fires;
 *   - eviction racing a writer thread is crash/TSan-clean (the concurrency gate);
 *   - plain subscribe/deliver still works after eviction (regression);
 *   - the `subscription_t` handle is OPAQUE (#867) — neither half of the `{producer vertex,
 *     slot}` pair is readable, and the pair cannot be forged and fed to `unsubscribe` —
 *     asserted at compile time, which is the only place a visibility change is observable.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/tracer.hpp"
#include "peer_link_by_name.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::subscription_t;
using tr::graph::vertex_handle_t;
using tr::net::bus_link_t;
using tr::net::fwd_router_t;
using tr::net::peer_handle_t;
using tr::net::transport_t;
using tr::view::rope_t;
using tr::view::view_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::make_value;

/** @brief Concatenate pre-encoded TLV byte runs. */
void append(std::vector<std::byte>& dst, const std::vector<std::byte>& src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

/** @brief A NAME TLV. */
std::vector<std::byte> b_name(std::string_view s) {
    std::vector<std::byte> out;
    tr::wire::emit_name(out, s);
    return out;
}

/** @brief A PATH TLV over the given segments. */
std::vector<std::byte> b_path(std::initializer_list<std::string_view> segs) {
    std::vector<std::byte> body;
    for (std::string_view s : segs) (void)tr::wire::emit_path_segment(body, s);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/** @brief A VALUE TLV over one byte (index_mode / op / marker payloads). */
std::vector<std::byte> b_value_u8(std::uint8_t v) {
    const std::byte b{v};
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::span<const std::byte>(&b, 1));
    return out;
}

/** @brief A VALUE TLV over a little-endian u32 (the FIELD `[N]` index child). */
std::vector<std::byte> b_value_u32(std::uint32_t v) {
    std::byte b[4];
    for (std::size_t i = 0; i < 4; ++i) b[i] = static_cast<std::byte>((v >> (8 * i)) & 0xFFU);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::span<const std::byte>(b, 4));
    return out;
}

/**
 * @brief A SUBSCRIBER TLV that names no target, so it means its writer (RFC-0021 Amendment 2
 *        rule 2), with a NAME child carrying @p marker — byte-distinguishable per edge, so an
 *        indexed `:subscribers[N]` read identifies WHICH edge occupies a slot (the §D.2
 *        stability / reuse oracle).
 */
std::vector<std::byte> b_subscriber(std::string_view marker) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, b_name(marker));
    return out;
}

/** @brief A SUBSCRIBER TLV whose PATH names the producer's own vertex @p target. */
std::vector<std::byte> b_subscriber_to(std::string_view target) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({target}));
    return out;
}

/**
 * @brief SUBSCRIBER{ PATH @p marker, SETTINGS qos{ NAME "delivery_compact" VALUE u8 1 } } —
 *        the retired RFC-0004 §E.1 opt-in, which an older peer may still send. It forced a
 *        cold half onto the slot until #1951; it is an unknown member now.
 */
std::vector<std::byte> b_subscriber_compact(std::string_view marker) {
    std::vector<std::byte> body = b_path({marker});
    std::vector<std::byte> qos;
    append(qos, b_name("delivery_compact"));
    append(qos, b_value_u8(1));
    std::vector<std::byte> settings;
    tr::wire::emit_tlv(settings, type_t::SETTINGS, opt_t{.pl = true}, qos);
    append(body, settings);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, body);
    return out;
}

/** @brief FIELD{ NAME "subscribers", VALUE u8 ELEMENT } — the ":subscribers[]" append. */
std::vector<std::byte> b_field_subscribers_append() {
    std::vector<std::byte> body;
    append(body, b_name("subscribers"));
    append(body, b_value_u8(1));  // index_mode = ELEMENT (append)
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

/**
 * @brief FIELD{ NAME "subscribers", VALUE u32 @p n, VALUE u8 ELEMENT } — the
 *        ":subscribers[N]" indexed selector (RFC-0004 §C: index then index_mode).
 */
std::vector<std::byte> b_field_subscribers_index(std::uint32_t n) {
    std::vector<std::byte> body;
    append(body, b_name("subscribers"));
    append(body, b_value_u32(n));
    append(body, b_value_u8(1));  // index_mode = ELEMENT, with an index ⇒ "[N]"
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

using tr::testing::b_fwd;

/** @brief Bind one wire subscriber at @p v arriving over @p link, tagged @p marker. */
bool wire_sub(graph_t& g, vertex_handle_t v, std::string_view link, std::string_view marker) {
    return g
        .subscribe_wire(v, make_value(b_subscriber(marker)), make_value(b_path({link, marker})),
                        std::string(link), {}, {}, {}, tr::testing::test_link(g, std::string(link)))
        .has_value();
}

/** @brief The flat bytes of a delivered value (test-side compare; frames here are small). */
std::vector<std::byte> rope_bytes(const tr::graph::value_t& r) {
    std::vector<std::byte> out;
    for (const view_t& l : r.links()) out.insert(out.end(), l.bytes().begin(), l.bytes().end());
    return out;
}

/**
 * @brief An in-memory point-to-point transport recording every send; `die()` fires the
 *        `add_child`-installed down notifier exactly as a real transport's teardown does.
 */
class fake_link_t : public transport_t {
   public:
    /** @brief Record one outbound frame. */
    void send(std::span<const std::byte> frame) override {
        const std::lock_guard lock(m_);
        sent_.emplace_back(frame.begin(), frame.end());
    }
    /** @brief Record one outbound frame, gathered. */
    void send(std::span<const std::span<const std::byte>> iov) override {
        const std::lock_guard lock(m_);
        std::vector<std::byte>& f = sent_.emplace_back();
        for (const std::span<const std::byte>& s : iov) f.insert(f.end(), s.begin(), s.end());
    }
    /** @brief Poke one inbound frame into the router-installed receiver. */
    void inject(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }
    /** @brief Simulate the transport observing its one connection dead. */
    void die() { notify_down(); }
    /** @brief Simulate the transport's one connection coming up (#2147). */
    void come_up() { notify_up(); }
    /** @brief Drain the recorded sends. */
    std::vector<std::vector<std::byte>> drain() {
        const std::lock_guard lock(m_);
        return std::exchange(sent_, {});
    }
    /** @brief The recorded send count. */
    std::size_t count() {
        const std::lock_guard lock(m_);
        return sent_.size();
    }

   private:
    std::mutex m_;                             /**< @brief Guards @ref sent_. */
    std::vector<std::vector<std::byte>> sent_; /**< @brief Recorded outbound frames. */
};

/**
 * @brief An in-memory BUS transport (ADR-0044 facet): frames arrive tagged with a peer
 *        name, replies/deliveries route to a per-peer recording endpoint, and
 *        `peer_die()` fires the peer-departure notifier as a bus adapter's session
 *        teardown does.
 */
class fake_bus_t : public transport_t, public bus_link_t {
   public:
    /** @brief One peer's directed recording endpoint. */
    class peer_ep_t : public transport_t {
       public:
        /** @brief Record one outbound frame to this peer. */
        void send(std::span<const std::byte> frame) override {
            const std::lock_guard lock(m_);
            sent_.emplace_back(frame.begin(), frame.end());
        }
        /** @brief Record one outbound frame to this peer, gathered. */
        void send(std::span<const std::span<const std::byte>> iov) override {
            const std::lock_guard lock(m_);
            std::vector<std::byte>& f = sent_.emplace_back();
            for (const std::span<const std::byte>& s : iov) f.insert(f.end(), s.begin(), s.end());
        }
        /** @brief The recorded send count. */
        std::size_t count() {
            const std::lock_guard lock(m_);
            return sent_.size();
        }
        /** @brief Drain the recorded sends. */
        std::vector<std::vector<std::byte>> drain() {
            const std::lock_guard lock(m_);
            return std::exchange(sent_, {});
        }

       private:
        std::mutex m_;                             /**< @brief Guards @ref sent_. */
        std::vector<std::vector<std::byte>> sent_; /**< @brief Recorded frames. */
    };

    /** @brief Undirected sends are not part of this facet's contract; drop. */
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    /** @brief Expose the bus facet, like every multi-peer link. */
    bus_link_t* bus() override { return this; }
    /** @brief Visit the peers that ever appeared (test-static census). */
    void enumerate_peers(const peer_visitor_t& visit) const override {
        for (const auto& [name, ep] : peers_) visit(name);
    }
    /** @brief Resolve a peer NAME to its directed recording endpoint. */
    transport_t* peer_link_of(tr::net::peer_handle_t p) override {
        return tr::testing::peer_link_by_name(*this, p);
    }
    transport_t* peer_link(std::string_view peer) override {
        const auto it = peers_.find(std::string(peer));
        return it == peers_.end() ? nullptr : it->second.get();
    }

    /** @brief A handle names the session that arrived at it, else its slot's name (#1294). */
    [[nodiscard]] std::string_view peer_name(peer_handle_t peer, std::span<char>) const override {
        const auto slot = names_.find(peer.index);
        if (!peer.valid() || slot == names_.end()) return {};
        const auto it = tenancies_.find({peer.index, peer.generation});
        return it == tenancies_.end() ? std::string_view(slot->second) : it->second;
    }

    /** @brief The (created-on-first-use) endpoint for @p peer. */
    peer_ep_t& peer(std::string_view name) {
        std::unique_ptr<peer_ep_t>& ep = peers_[std::string(name)];
        if (!ep) ep = std::make_unique<peer_ep_t>();
        return *ep;
    }
    /** @brief The handle for @p name, minting one on first sight (#1294). Indexed by the
     *         name's slot part, at the generation it arrived with (1 when it never did). */
    peer_handle_t mint(std::string_view name) {
        const std::string_view slot = tr::net::session_slot_of(name);
        std::uint32_t gen = 1;
        for (const auto& [key, held] : tenancies_)
            if (held == name) gen = key.second;
        for (const auto& [i, held] : names_)
            if (held == slot) return {i, gen};
        // A `p<n>` slot sits at index n, as a slot server names it; any other name from 1000 up.
        const std::uint32_t index = tr::net::session_slot_index(slot).value_or(
            1000 + static_cast<std::uint32_t>(names_.size()));
        names_.emplace(index, slot);
        return {index, gen};
    }
    /** @brief Poke one inbound frame tagged with the sending peer's HANDLE (#1294). */
    void inject_peer(std::string_view peer_name, std::span<const std::byte> frame) {
        (void)peer(peer_name);  // a peer that speaks exists
        peer_rx_.deliver_borrowed(mint(peer_name), frame);
    }
    /** @brief Simulate the bus observing @p peer_name's session dead. */
    void peer_die(std::string_view peer_name) { notify_peer_down(mint(peer_name), peer_name); }
    /** @brief Simulate an ACCEPTING listener admitting @p peer_name — endpoint first (a peer
     *         that arrives is resolvable), then the arrival notifier, the `slot_server_t`
     *         order (#1254: the notifier is what registers the session's identity anchor).
     *         @p gen is the claim generation the handle is minted at — a recycled slot's
     *         successor arrives at a higher one (#1609). */
    void peer_arrive(std::string_view peer_name, std::uint32_t gen = 1) {
        (void)peer(peer_name);
        const peer_handle_t h{mint(peer_name).index, gen};
        tenancies_[{h.index, gen}] = std::string(peer_name);
        notify_peer_up(h, peer_name);
    }
    /** @brief Simulate the session FULLY torn down: the endpoint gone (so `peer_link`
     *         answers null, the RFC-0020 reject precondition), then the notifier. */
    void peer_kill(std::string_view peer_name) {
        peers_.erase(std::string(peer_name));
        notify_peer_down(mint(peer_name), peer_name);
    }

   private:
    std::map<std::string, std::unique_ptr<peer_ep_t>> peers_; /**< @brief name → endpoint. */
    std::map<std::uint32_t, std::string> names_;              /**< @brief index → slot name. */
    /** @brief {index, generation} → the session name that arrived with that handle. */
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::string> tenancies_;
};

/**
 * @brief One half of an in-memory point-to-point link PAIR: `send()` delivers synchronously
 *        into the twin's router-installed receiver, so two `fwd_router_t` nodes exchange
 *        real frames on one call stack — the #1223 two-node harness shape.
 */
class pipe_link_t : public transport_t {
   public:
    /** @brief Wire this half to its twin (call on both halves, crosswise). */
    void set_peer(pipe_link_t& p) { peer_ = &p; }
    /** @brief Count and forward one outbound frame into the twin node's ingress. */
    void send(std::span<const std::byte> frame) override {
        ++sent_;
        log_.emplace_back(frame.begin(), frame.end());
        if (peer_ != nullptr) peer_->inject(frame);
    }
    /** @brief Count, record and forward one gathered outbound frame into the twin node. */
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte> f;
        for (const std::span<const std::byte>& s : iov) f.insert(f.end(), s.begin(), s.end());
        ++sent_;
        log_.push_back(f);
        if (peer_ != nullptr) peer_->inject(f);
    }
    /** @brief The recorded outbound frames (test oracle). */
    [[nodiscard]] const std::vector<std::vector<std::byte>>& log() const { return log_; }
    /** @brief Poke one inbound frame into the router-installed receiver. */
    void inject(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }
    /** @brief The number of frames this half has sent. */
    [[nodiscard]] std::size_t count() const { return sent_; }

   private:
    pipe_link_t* peer_ = nullptr; /**< @brief The twin half, registered on the other node. */
    std::size_t sent_ = 0;        /**< @brief Outbound frame count (single-thread harness). */
    std::vector<std::vector<std::byte>> log_; /**< @brief Recorded outbound frames. */
};

/** @brief A @ref pipe_link_t whose connections follow one another, recording each push's token. */
class epoch_pipe_t final : public pipe_link_t {
   public:
    using pipe_link_t::send_to;
    /** @brief Record @p to, then send as the base does. */
    void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                 const tr::graph::value_t& value, const tr::graph::delivery_lane_t& lane) override {
        tokens.push_back(to);
        pipe_link_t::send_to(to, head, value, lane);
    }
    [[nodiscard]] peer_handle_t link_epoch() const noexcept override { return epoch.handle(); }
    tr::net::link_epoch_t epoch;       /**< @brief Moved by the test. */
    std::vector<std::uint64_t> tokens; /**< @brief One per push, in order. */
};

// ---------------------------------------------------------------------------

/** @brief Eviction stops deliveries to the dead link only; RFC-0005 bookkeeping unwinds. */
void test_evict_scoped_to_link() {
    std::printf("evict_link_edges is scoped to the departed link:\n");
    graph_t g;
    vertex_handle_t a = g.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    vertex_handle_t ab = g.register_vertex(path_t("/a/b"), role_t::STORED_VALUE);
    vertex_handle_t x = g.register_vertex(path_t("/x"), role_t::STORED_VALUE);

    std::size_t cli = 0, other = 0;
    const tr::testing::remote_sink_guard_t sink_guard(
        g, [&](const tr::graph::remote_delivery_t& d, const tr::graph::value_t&) {
            (d.link == tr::testing::test_link(g, "cli") ? cli : other) += 1;
        });
    std::size_t local = 0;
    auto on_local = [&](const tr::graph::value_t&) { ++local; };

    check(wire_sub(g, a, "cli", "c0") && wire_sub(g, a, "cli", "c1") && wire_sub(g, x, "cli", "c2"),
          "three edges over 'cli' (/a x2, /x)");
    check(wire_sub(g, a, "other", "o0"), "one edge over 'other' at /a");
    check(g.subscribe(path_t("/a"), on_local).has_value(), "one LOCAL edge at /a");

    check(g.write(a, make_value({0x01})).has_value(), "write /a pre-evict");
    check(cli == 2 && other == 1 && local == 1, "pre-evict fan-out reaches every edge");

    cli = other = local = 0;
    check(g.evict_link_edges("cli", tr::testing::test_link(g, "cli")) == 3,
          "evict('cli') reports exactly its 3 edges");
    check(g.evict_link_edges("cli", tr::testing::test_link(g, "cli")) == 0,
          "second evict is a no-op (idempotent)");
    check(g.evict_link_edges("ghost", tr::testing::test_link(g, "ghost")) == 0,
          "evicting an unknown link is a no-op");

    check(g.write(a, make_value({0x02})).has_value(), "write /a post-evict");
    check(cli == 0, "the dead link gets NO delivery");
    check(other == 1 && local == 1, "the other link's and the local edge still deliver");

    // The RFC-0005 subtree counters unwound by exactly k: a descendant write still
    // bubbles to /a's SURVIVING edges (and only once each).
    cli = other = local = 0;
    check(g.write(ab, make_value({0x03})).has_value(), "descendant write /a/b post-evict");
    check(cli == 0 && other == 1 && local == 1, "bubbling intact for survivors only");

    cli = other = local = 0;
    check(g.write(x, make_value({0x04})).has_value(), "write /x post-evict");
    check(cli == 0 && other == 0, "/x's only (evicted) edge is silent");

    // Regression: a fresh subscribe on a NEW link session delivers again.
    check(wire_sub(g, x, "cli:2", "c3"), "re-subscribe /x from the redialed session");
    other = 0;
    check(g.write(x, make_value({0x05})).has_value(), "write /x after re-subscribe");
    check(other == 1, "the redialed session's edge delivers");
}

/**
 * @brief #1071: a departure costs the departing peer's OWN subscribed vertices, not the
 *        graph's whole subscribed set.
 *
 * The regression this pins is a LATENCY one, and latency is not directly assertable, so the
 * instrument is `graph_t::link_edge_candidates` — the count of vertices the eviction will
 * visit, which is exactly what the old whole-tree walk made proportional to the graph. The
 * test stages a deliberate imbalance: one vertex subscribed by the peer under test, many
 * subscribed by OTHER peers. Before the index the departing peer's cost was all of them.
 *
 * Asserting a RATIO rather than an absolute keeps this honest as the harness grows: the
 * property is that the bystanders contribute nothing, so the cost must not move when their
 * number does. It is measured twice, with a different bystander count each time.
 */
void test_departure_cost_is_scoped_to_the_peer() {
    std::printf("#1071 — a departure's cost tracks the departing peer, not the graph:\n");
    graph_t g;
    const tr::testing::remote_sink_guard_t sink_guard2(
        g, [](const tr::graph::remote_delivery_t&, const tr::graph::value_t&) {});

    vertex_handle_t mine = g.register_vertex(path_t("/mine"), role_t::STORED_VALUE);
    check(wire_sub(g, mine, "cli", "m0"), "the peer under test subscribes on ONE vertex");
    check(g.link_edge_candidates("cli") == 1, "its departure visits exactly that one vertex");

    // Twenty bystander vertices, each subscribed by a DIFFERENT peer. Under the old walk
    // every one of these became a candidate for 'cli' as well, because the predicate was
    // "this vertex has any subscriber", with the link tested only per edge afterwards.
    for (int i = 0; i < 20; ++i) {
        const std::string p = "/bystander" + std::to_string(i);
        vertex_handle_t b = g.register_vertex(path_t(p.c_str()), role_t::STORED_VALUE);
        check(wire_sub(g, b, "peer" + std::to_string(i), "b"), "a bystander peer subscribes");
    }
    check(g.link_edge_candidates("cli") == 1,
          "20 bystander subscriptions later, the cost is STILL one vertex");

    for (int i = 20; i < 60; ++i) {
        const std::string p = "/bystander" + std::to_string(i);
        vertex_handle_t b = g.register_vertex(path_t(p.c_str()), role_t::STORED_VALUE);
        check(wire_sub(g, b, "peer" + std::to_string(i), "b"), "another bystander peer");
    }
    check(g.link_edge_candidates("cli") == 1,
          "60 bystanders: the departing peer's cost has not moved at all");

    // And the cost that DOES track the peer tracks it exactly: its own second vertex counts.
    vertex_handle_t mine2 = g.register_vertex(path_t("/mine2"), role_t::STORED_VALUE);
    check(wire_sub(g, mine2, "cli", "m1"), "the peer subscribes on a second vertex of its own");
    check(g.link_edge_candidates("cli") == 2, "its own subscription DOES add to its cost");
    check(wire_sub(g, mine2, "cli", "m2"), "a SECOND edge on a vertex it already subscribed");
    check(g.link_edge_candidates("cli") == 2,
          "a repeat subscription on the same vertex does not grow the cost (dedup)");

    // The eviction itself is still exact — cheapness must not have cost correctness.
    check(g.evict_link_edges("cli", tr::testing::test_link(g, "cli")) == 3,
          "evict('cli') still reclaims all three of its edges");
    check(g.link_edge_candidates("cli") == 0, "and its index entry is gone with them");
    check(g.link_edge_candidates("peer0") == 1, "a bystander's own cost is untouched");
}

/**
 * @brief #1071: the index survives a full departure — a redialing peer that reuses the SAME
 *        link NAME is evictable again.
 *
 * The hazard is specific to indexing and invisible to the old walk, which rediscovered every
 * vertex from the tree each time and so could not go stale. A whole-link eviction REMOVES the
 * index entry (otherwise a departed link's list would be immortal); if the re-subscribe after
 * it failed to recreate the entry, the second departure would find no candidates and silently
 * leak the redialed session's edges — the same disclosure class #1223 spent five steps on.
 */
void test_index_recreated_after_a_full_eviction() {
    std::printf("#1071 — a same-NAME redial is indexed, and evictable, again:\n");
    graph_t g;
    std::size_t cli = 0;
    const tr::testing::remote_sink_guard_t sink_guard3(
        g, [&](const tr::graph::remote_delivery_t& d, const tr::graph::value_t&) {
            if (d.link == tr::testing::test_link(g, "cli")) ++cli;
        });
    vertex_handle_t v = g.register_vertex(path_t("/v"), role_t::STORED_VALUE);

    check(wire_sub(g, v, "cli", "first"), "the first session subscribes");
    check(g.evict_link_edges("cli", tr::testing::test_link(g, "cli")) == 1,
          "it departs and its edge is reclaimed");
    check(g.link_edge_candidates("cli") == 0, "the index entry went with it");

    check(wire_sub(g, v, "cli", "second"), "a redial reuses the SAME link name and subscribes");
    check(g.link_edge_candidates("cli") == 1, "the entry is RECREATED — not lost with the first");
    cli = 0;
    check(g.write(v, make_value({0x01})).has_value(), "write reaches the redialed session");
    check(cli == 1, "the redialed edge delivers");

    check(g.evict_link_edges("cli", tr::testing::test_link(g, "cli")) == 1,
          "the SECOND departure reclaims the redial's edge too");
    cli = 0;
    check(g.write(v, make_value({0x02})).has_value(), "write after the second departure");
    check(cli == 0, "and nothing is delivered to the dead session — no leaked edge");
}

/**
 * @brief #1266: the index insert is IDEMPOTENT, and many peers sharing a name prefix stay
 *        independent of one another across a departure.
 *
 * `index_link_vertex`'s declaration has always promised that "a vertex already listed for
 * `link` is not listed twice" — the promise the candidate list's bound rests on. The code did
 * not keep it: it appended unconditionally and squashed duplicates in a later amortized
 * compaction, so a peer renewing a subscription it already holds grew the list to 2D+8 and
 * paid a sort for it, repeatedly, forever. `link_edge_candidates` could not see the gap
 * because it compacts before reporting, which is exactly why the claim survived so long.
 *
 * This pins it where a caller CAN see it: a long run of repeat subscriptions must leave the
 * departure's cost where one subscription left it, and it must do so with the compaction
 * floor (8) crossed many times over, so a regression to append-then-compact shows up as a
 * count above the distinct set rather than as a silent slowdown.
 *
 * The bystander half uses the names the ESP link actually mints (`<ip>:<port>`, #1071's own
 * scenario), so the prefix-sharing case is covered by construction: 96 peers whose keys agree
 * for their first ten characters must each index exactly their own vertices, and one of them
 * departing must disturb no other.
 */
void test_index_insert_is_idempotent() {
    std::printf("#1266 — the index insert is idempotent, and peers stay independent:\n");
    graph_t g;
    const tr::testing::remote_sink_guard_t sink_guard_many(
        g, [](const tr::graph::remote_delivery_t&, const tr::graph::value_t&) {});

    constexpr int kLinks = 96;  // well past any node's live-link count, prefixes all shared
    std::vector<std::string> peers;
    std::vector<vertex_handle_t> vs;
    for (int i = 0; i < kLinks; ++i) {
        peers.push_back("192.168.4." + std::to_string(i % 250 + 1) + ":" +
                        std::to_string(40000 + i));
        vs.push_back(g.register_vertex(path_t("/v" + std::to_string(i)), role_t::STORED_VALUE));
    }
    // Each peer subscribes on its OWN vertex and on one it shares with its neighbour, so a
    // confusion between two records shows up as a candidate count of 1 or 3, not just as a
    // failed lookup.
    for (int i = 0; i < kLinks; ++i) {
        check(wire_sub(g, vs[i], peers[i], "own"), "the peer subscribes on its own vertex");
        check(wire_sub(g, vs[(i + 1) % kLinks], peers[i], "shared"), "and on its neighbour's");
    }
    bool all_two = true;
    for (int i = 0; i < kLinks; ++i) all_two &= g.link_edge_candidates(peers[i]) == 2;
    check(all_two, "every one of the 96 prefix-sharing peers indexes exactly its own 2 vertices");

    // The idempotence itself: 200 renewals over the two vertices this peer already holds.
    // That is 25x the compaction floor, so an append-then-compact insert reaches 2D+8 and
    // sorts repeatedly on the way; an idempotent one does nothing at all after the search.
    for (int rep = 0; rep < 200; ++rep)
        check(wire_sub(g, vs[0], peers[0], "again"), "peer 0 re-subscribes on a vertex it holds");
    check(g.link_edge_candidates(peers[0]) == 2,
          "200 renewals later its departure still visits exactly its 2 vertices");
    // And a genuinely NEW vertex still lands — idempotence must not have become inertness.
    check(wire_sub(g, vs[3], peers[0], "new"), "the same peer subscribes on a THIRD vertex");
    check(g.link_edge_candidates(peers[0]) == 3, "which does add to its departure's cost");

    // A departure in the middle of the live set disturbs exactly one peer.
    const int mid = kLinks / 2;
    check(g.evict_link_edges(peers[mid], tr::testing::test_link(g, peers[mid])) == 2,
          "a middle peer departs, taking both its edges");
    check(g.link_edge_candidates(peers[mid]) == 0, "its index entry is gone");
    bool rest_intact = true;
    for (int i = 1; i < kLinks; ++i)
        if (i != mid) rest_intact &= g.link_edge_candidates(peers[i]) == 2;
    check(rest_intact, "every other prefix-sharing peer still indexes exactly its own 2 vertices");

    // The departed name is free to come back, on its own fresh entry.
    check(wire_sub(g, vs[mid], peers[mid], "redial"), "the departed peer redials");
    check(g.link_edge_candidates(peers[mid]) == 1, "and is indexed on its own, one vertex");
}

/**
 * @brief #1071: the index is a SUPERSET, and a stale entry is a no-op rather than a fault.
 *
 * Individual removals — an explicit unsubscribe, a route-scoped reclaim — deliberately do
 * NOT un-index their vertex, because the cost of being wrong in that direction is a wasted
 * comparison while the other direction leaks an edge. This pins the tolerated asymmetry so a
 * later "optimization" that prunes on unsubscribe has to argue with a test rather than with a
 * comment.
 */
void test_stale_index_entries_are_harmless() {
    std::printf("#1071 — a stale index entry costs a no-op, never a wrong answer:\n");
    graph_t g;
    std::size_t cli = 0;
    const tr::testing::remote_sink_guard_t sink_guard4(
        g, [&](const tr::graph::remote_delivery_t& d, const tr::graph::value_t&) {
            if (d.link == tr::testing::test_link(g, "cli")) ++cli;
        });
    vertex_handle_t v = g.register_vertex(path_t("/v"), role_t::STORED_VALUE);
    vertex_handle_t w = g.register_vertex(path_t("/w"), role_t::STORED_VALUE);

    check(wire_sub(g, v, "cli", "a"), "the peer subscribes at /v");
    check(wire_sub(g, w, "cli", "a"), "and at /w, from the same route");
    check(g.link_edge_candidates("cli") == 2, "two candidate vertices");

    // The route-scoped reclaim takes BOTH edges: they were made from one route. That leaves the
    // link with no edges at all — and, by design, with both of its index entries still standing.
    const std::vector<std::byte> route = b_path({"cli", "a"});
    check(g.evict_route_edges("cli", tr::testing::test_link(g, "cli"), route) == 2,
          "the narrow route-scoped reclaim takes both edges");
    check(g.link_edge_candidates("cli") == 2,
          "both index entries are now STALE — the narrow path does not un-index");

    cli = 0;
    check(g.write(v, make_value({0x01})).has_value(), "write /v after the narrow reclaim");
    check(g.write(w, make_value({0x02})).has_value(), "write /w after the narrow reclaim");
    check(cli == 0, "the edges really are gone — the staleness is in the index, not the graph");

    // The whole-link eviction now runs against two vertices that hold nothing. The contract
    // is that this is a NO-OP reporting zero, not a miscount and not a fault.
    check(g.evict_link_edges("cli", tr::testing::test_link(g, "cli")) == 0,
          "the whole-link eviction over stale entries reports 0");
    check(g.link_edge_candidates("cli") == 0, "and clears them, so the staleness is not immortal");
}

/** @brief A resolver naming every caller as one principal, `fleet`: two links, one subject. */
std::expected<void, tr::wire::err_t> one_principal(void*, std::string_view, tr::mem::bytes_t& out,
                                                   std::uint64_t&) {
    constexpr std::string_view kFleet = "fleet";
    const auto* p = reinterpret_cast<const std::byte*>(kFleet.data());
    return tr::testing::subject_into(out, std::vector<std::byte>(p, p + kFleet.size()));
}

/**
 * @brief #1071: a `:subscribers[N]` replace that names its writer is indexed under the link it
 *        delivers over, whoever seeded the slot and whatever subject the writer resolved to.
 *
 * The seed comes over a DIFFERENT link, so the only thing that can put this vertex on 'cli's
 * candidate list is the replace itself.
 */
void test_slot_replace_is_indexed_under_its_link() {
    std::printf("#1071 — a slot replace that names its writer is indexed by its link:\n");
    graph_t g;
    // 'seed' and 'cli' are one principal; with no ACE anywhere every caller may replace any
    // slot (RFC-0036 Amendment 1), whoever made it.
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {one_principal, nullptr});
    fwd_router_t router(g);
    fake_link_t seed_link;
    fake_link_t cli;
    (void)router.attach_link("seed", seed_link);
    (void)router.attach_link("cli", cli);
    const vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);

    seed_link.inject(b_fwd(fwd_op_t::WRITE, b_path({"p"}), b_path({"seed"}),
                           b_field_subscribers_append(), b_subscriber("seedling")));
    check(g.link_edge_candidates("seed") == 1, "/p is a candidate for the SEEDING link");
    check(g.link_edge_candidates("cli") == 0, "and is NOT yet a candidate for 'cli'");
    cli.inject(b_fwd(fwd_op_t::WRITE, b_path({"p"}), b_path({"cli"}), b_field_subscribers_index(0),
                     b_subscriber("me")));
    seed_link.drain();
    cli.drain();

    check(g.write(path_t("/p"), rope_t{make_value(b_value_u8(0x51))}).has_value(),
          "write /p while the 'cli' session is up");
    check(cli.count() == 1 && seed_link.count() == 0, "the replacement IS delivering, over 'cli'");
    check(g.link_edge_candidates("cli") == 1, "the replace put /p on 'cli's candidate list");

    cli.die();  // the transport reports the connection dead → fwd_router_t::link_down
    cli.drain();
    check(g.write(path_t("/p"), rope_t{make_value(b_value_u8(0x52))}).has_value(),
          "write /p after the 'cli' session departed");
    check(cli.count() == 0 && g.own_subs(p) == 0,
          "the departed connection's edge was found and reclaimed");
}

/** @brief §D.2: surviving indices stable; freed slots reused before growth; reuse delivers. */
void test_slot_reuse_and_index_stability() {
    std::printf("slot reuse and index stability:\n");
    graph_t g;
    vertex_handle_t v = g.register_vertex(path_t("/v"), role_t::STORED_VALUE);
    // The sink first: a routed edge names its send from its admission on (#3564).
    std::size_t hits = 0;
    const tr::graph::link_pair_t cli2 = tr::testing::test_link(g, "cli:2");
    const tr::testing::remote_sink_guard_t sink_guard5(
        g, [&](const tr::graph::remote_delivery_t& d, const tr::graph::value_t&) {
            hits += d.link == cli2;
        });

    check(wire_sub(g, v, "cli", "A") && wire_sub(g, v, "keep", "B") && wire_sub(g, v, "cli", "C"),
          "slots 0/1/2 = A(cli), B(keep), C(cli)");

    /** @brief The stored SUBSCRIBER bytes at :subscribers[idx] (empty on error). */
    const auto slot = [&](std::size_t idx) -> std::vector<std::byte> {
        const auto r = g.read(path_t(("/v:subscribers[" + std::to_string(idx) + "]").c_str()));
        return r ? rope_bytes(**r) : std::vector<std::byte>{};
    };
    check(g.evict_link_edges("cli", tr::testing::test_link(g, "cli")) == 2,
          "evict('cli') frees slots 0 and 2");
    check(slot(1) == b_subscriber("B"), "survivor B still reads at index 1 (no renumber)");
    check(slot(0).empty() && slot(2).empty(), "freed slots read as cleared");

    check(wire_sub(g, v, "cli:2", "D"), "re-subscribe D");
    check(slot(0) == b_subscriber("D"), "D REUSED freed slot 0 (no growth)");
    check(wire_sub(g, v, "cli:2", "E"), "re-subscribe E");
    check(slot(2) == b_subscriber("E"), "E reused freed slot 2");
    check(wire_sub(g, v, "cli:2", "F"), "subscribe F with no free slot left");
    check(slot(3) == b_subscriber("F"), "F appended at slot 3 — growth only past reuse");
    check(slot(1) == b_subscriber("B"), "B undisturbed throughout");

    const auto subs = tr::testing::read_subscribers(g, v);
    check(subs.has_value() && subs->size() == 4, ":subscribers[] lists exactly the 4 active");

    // The reused slots DELIVER (the reclaimed shell became a real edge again).
    hits = 0;
    check(g.write(v, make_value({0x11})).has_value(), "write /v");
    check(hits == 3, "D, E and F (two reused slots + one appended) all deliver");
}

/** @brief fwd_router_t::link_down evicts the departed link's edges, and only that link's. */
void test_router_link_down() {
    std::printf("fwd_router_t::link_down (evict):\n");
    graph_t g;
    fwd_router_t router(g);
    fake_link_t cli, other;
    (void)router.attach_link("cli", cli);
    (void)router.attach_link("other", other);

    (void)g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    cli.inject(b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({"cli"}), b_field_subscribers_append(),
                     b_subscriber("c")));
    other.inject(b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({"other"}),
                       b_field_subscribers_append(), b_subscriber("o")));
    cli.drain();
    other.drain();

    check(g.write(path_t("/s"), rope_t{make_value(b_value_u8(0x21))}).has_value(),
          "write /s pre-departure");
    check(cli.count() == 1, "cli's subscription delivers before the departure");
    cli.drain();
    other.drain();

    router.link_down("cli");
    check(g.write(path_t("/s"), rope_t{make_value(b_value_u8(0x22))}).has_value(),
          "write /s post-departure");
    check(cli.count() == 0, "no delivery to the departed link");
    check(other.count() == 1, "the other link's delivery unaffected");
}

/** @brief The add_child-installed notifiers: transport down / bus peer-down reach link_down. */
void test_departure_notifier_seam() {
    std::printf("departure-notifier seam (p2p down + bus peer-down):\n");
    graph_t g;
    fwd_router_t router(g);
    fake_link_t p2p;
    fake_bus_t bus;
    (void)router.attach_link("p2p", p2p);
    (void)router.attach_link("bus", bus);

    (void)g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    p2p.inject(b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({"p2p"}), b_field_subscribers_append(),
                     b_subscriber("p")));
    bus.inject_peer("10.0.0.7:51001",
                    b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({"10.0.0.7:51001"}),
                          b_field_subscribers_append(), b_subscriber("q")));
    bus.inject_peer("10.0.0.8:51002",
                    b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({"10.0.0.8:51002"}),
                          b_field_subscribers_append(), b_subscriber("r")));
    p2p.drain();
    bus.peer("10.0.0.7:51001").drain();
    bus.peer("10.0.0.8:51002").drain();

    check(g.write(path_t("/s"), rope_t{make_value(b_value_u8(0x31))}).has_value(), "write /s");
    check(p2p.count() == 1 && bus.peer("10.0.0.7:51001").count() == 1 &&
              bus.peer("10.0.0.8:51002").count() == 1,
          "all three sessions deliver pre-departure");
    p2p.drain();
    bus.peer("10.0.0.7:51001").drain();
    bus.peer("10.0.0.8:51002").drain();

    p2p.come_up();  // an up through the same notifier evicts nothing (#2147)
    check(g.write(path_t("/s"), rope_t{make_value(b_value_u8(0x33))}).has_value(),
          "write /s after an up");
    check(p2p.count() == 1, "an up left the child's edges in place");
    p2p.drain();
    bus.peer("10.0.0.7:51001").drain();
    bus.peer("10.0.0.8:51002").drain();

    p2p.die();                       // the transport's one connection died
    bus.peer_die("10.0.0.7:51001");  // ONE bus peer hung up (a closed browser tab)
    check(g.write(path_t("/s"), rope_t{make_value(b_value_u8(0x32))}).has_value(),
          "write /s post-departure");
    check(p2p.count() == 0, "p2p down notifier evicted the child's edges");
    check(bus.peer("10.0.0.7:51001").count() == 0, "departed bus peer evicted");
    check(bus.peer("10.0.0.8:51002").count() == 1, "the OTHER bus peer still delivers");
}

/**
 * @brief #2237 — the application's by-handle door evicts ONE bus peer's edges.
 *
 * Edges name their link by pair (#1941), so `link_down(name)` reaches a registered child's
 * edges and never a bus peer's. A bus that cannot see its peers leave (an announce-census CAN
 * bus fires no peer-down at all) needs the application to say so: `link_down(mount, handle)`
 * runs the same departure the bus's own peer-down seam runs. The door refuses an unknown
 * mount, a flat link and an invalid handle, and evicts nothing for any of them.
 *
 * #2591 pins what it returns: the count of edges the call reclaimed. n7 holds two edges (one
 * on `/s`, one on `/t`), so its departure returns 2, a second one returns 0, and every
 * refusal returns 0.
 */
void test_public_peer_door() {
    std::printf("#2237 public by-handle peer door:\n");
    graph_t g;
    fwd_router_t router(g);
    fake_link_t p2p;
    fake_bus_t bus;
    (void)router.attach_link("p2p", p2p);
    (void)router.attach_link("bus", bus);

    (void)g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    p2p.inject(b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({"p2p"}), b_field_subscribers_append(),
                     b_subscriber("p")));
    bus.inject_peer("n7", b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({"n7"}),
                                b_field_subscribers_append(), b_subscriber("q")));
    bus.inject_peer("n7", b_fwd(fwd_op_t::WRITE, b_path({"t"}), b_path({"n7"}),
                                b_field_subscribers_append(), b_subscriber("q2")));
    bus.inject_peer("n8", b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({"n8"}),
                                b_field_subscribers_append(), b_subscriber("r")));
    p2p.drain();
    bus.peer("n7").drain();
    bus.peer("n8").drain();

    const auto deliveries = [&](std::uint8_t v) {
        (void)g.write(path_t("/s"), rope_t{make_value(b_value_u8(v))});
        const std::size_t n[3] = {p2p.count(), bus.peer("n7").count(), bus.peer("n8").count()};
        p2p.drain();
        bus.peer("n7").drain();
        bus.peer("n8").drain();
        return std::array<std::size_t, 3>{n[0], n[1], n[2]};
    };
    check(deliveries(0x41) == std::array<std::size_t, 3>{1, 1, 1},
          "all three sessions deliver before any departure");

    const peer_handle_t n7 = bus.mint("n7");
    check(router.link_down("nope", n7) == 0, "an unknown mount is refused: 0 reclaimed");
    check(router.link_down("bus", peer_handle_t{}) == 0, "an invalid handle is refused: 0");
    check(router.link_down("p2p", n7) == 0, "a flat link has no peers to evict by handle: 0");
    check(deliveries(0x42) == std::array<std::size_t, 3>{1, 1, 1},
          "and none of those refusals evicted anything");

    check(router.link_down("bus", n7) == 2, "n7's departure reclaims exactly its two edges");
    check(deliveries(0x43) == std::array<std::size_t, 3>{1, 0, 1},
          "only n7's edge left; the other peer and the flat child still deliver");
    check(router.link_down("bus", n7) == 0, "a second departure of the same peer reclaims 0");
    check(deliveries(0x44) == std::array<std::size_t, 3>{1, 0, 1}, "and changes nothing");
}

/**
 * @brief A bus mount's own `link_down` takes the edges of the mount's name and no live peer's.
 *
 * The frame handed to `on_frame` by the mount's name is what files this vertex under that name,
 * so the departure does examine the vertex the peers' edges are on.
 */
void test_mount_down_leaves_bus_peers() {
    std::printf("link_down of a bus mount leaves its live peers' edges and holds:\n");
    std::map<tr::net::peer_handle_t, int,
             decltype([](auto a, auto b) { return a.bits() < b.bits(); })>
        held;  // outlives the graph
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::link_hold,
               {[](void* c, tr::graph::link_pair_t link, bool up) {
                    (*static_cast<decltype(held)*>(c))[link.peer] += up ? 1 : -1;
                },
                &held});
    fwd_router_t router(g);
    fake_bus_t bus;
    (void)router.attach_link("bus", bus);
    (void)g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    const auto sub = [](std::string_view route) {
        return b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({route}), b_field_subscribers_append(),
                     b_subscriber("q"));
    };
    bus.inject_peer("n7", sub("n7"));
    bus.inject_peer("n8", sub("n8"));
    const std::vector<std::byte> own = sub("bus");
    router.on_frame("bus", own);
    const peer_handle_t n7 = bus.mint("n7");
    const peer_handle_t n8 = bus.mint("n8");
    check(held[n7] == 1 && held[n8] == 1 && held[peer_handle_t{}] == 1,
          "two peers' edges and one of the mount's name hold their links");
    check(g.link_edge_candidates("bus") == 1, "and the mount's name is filed on that vertex");
    bus.peer("n7").drain();
    bus.peer("n8").drain();

    router.link_down("bus");
    check(held[peer_handle_t{}] == 0, "the mount's own edge gave its hold back");
    check(held[n7] == 1 && held[n8] == 1, "each peer's hold is intact");
    (void)g.write(path_t("/s"), rope_t{make_value(b_value_u8(0x51))});
    check(bus.peer("n7").count() == 1 && bus.peer("n8").count() == 1, "and each peer is delivered");

    check(router.link_down("bus", n7) == 1, "a peer's own departure still takes its edge");
    check(held[n7] == 0 && held[n8] == 1, "and gives back its hold alone");
}

/**
 * @brief #3512: on a bus that keeps the default `bus_link_t::peer_route` (CAN does), the
 *        owner's subscription toward a peer's vertex is refused with `INVALID_PATH`.
 *
 * Such a bus answers no session for a peer, so the edge's pair would name no peer: each
 * delivery would leave by the bus's undirected send, reaching every node, and the peer's
 * departure would not match the edge. The TCP and WebSocket servers, which answer a session,
 * take the same subscribe (`peer_push_tenancy_test`). `peer_link` resolves the peer here, so
 * the refusal is the missing session's and not an unknown name's.
 */
void test_default_route_bus_peer_hop_is_refused() {
    std::printf("a peer hop on a default-peer_route bus is refused (#3512):\n");
    graph_t g;
    fwd_router_t router(g);
    fake_bus_t bus;
    (void)router.attach_link("bus", bus);
    bus.peer_arrive("n5");
    bus.peer_arrive("n9");
    check(bus.peer_link("n5") != nullptr, "the bus resolves n5 to an endpoint");
    const vertex_handle_t v = g.register_vertex(path_t("/v"), role_t::STORED_VALUE);
    const auto bound = g.subscribe(path_t("/v"), path_t("/bus/n5/x"));
    check(!bound && bound.error() == status_t::INVALID_PATH,
          "the owner's subscribe toward /bus/n5/x answers INVALID_PATH");
    (void)g.write(v, make_value(b_value_u8(0x5a)));
    check(bus.peer("n5").count() == 0 && bus.peer("n9").count() == 0,
          "and a write to /v reaches no peer");
}

/**
 * @brief An edge into a vertex of this node outlives the connection that wrote it (RFC-0021
 *        Amendment 3 rule 5): no connection is in its target, so no teardown reclaims it.
 *
 * Driven through the PRODUCTION wiring (a `fwd_router_t` child fed real `FWD` frames). The
 * oracle is the re-dispatch TARGET's stored value, not a callback on it: delivery terminates at
 * the target (ADR-0051), so the target's own subscribers never fire.
 */
void test_local_edge_outlives_its_writer() {
    std::printf("an edge into this node outlives its writer's link:\n");
    graph_t g;
    fwd_router_t router(g);
    fake_link_t cli;
    (void)router.attach_link("cli", cli);

    (void)g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/t"), role_t::STORED_VALUE);

    /** @brief The flat stored bytes at @p p (empty on error). */
    const auto value_of = [&](const char* p) -> std::vector<std::byte> {
        const auto r = g.read(path_t(p));
        return r ? rope_bytes(**r) : std::vector<std::byte>{};
    };

    // A `[N]` replace needs slot N to EXIST (admit_subscriber refuses OUT_OF_RANGE), so seed
    // slot 0 with a wire `:subscribers[]` append that names its writer.
    cli.inject(b_fwd(fwd_op_t::WRITE, b_path({"p"}), b_path({"cli"}), b_field_subscribers_append(),
                     b_subscriber("seed")));
    cli.drain();

    // Then a REMOTE `:subscribers[0]` REPLACE bearing a SUBSCRIBER whose PATH names /t.
    cli.inject(b_fwd(fwd_op_t::WRITE, b_path({"p"}), b_path({"cli"}), b_field_subscribers_index(0),
                     b_subscriber_to("t")));
    cli.drain();

    check(g.write(path_t("/p"), rope_t{make_value(b_value_u8(0x51))}).has_value(),
          "write /p while the session is up");
    check(value_of("/t") == b_value_u8(0x51),
          "the edge IS delivering into /t (the test is not vacuous)");
    check(cli.count() == 0, "no phantom remote delivery for a local-target edge");

    cli.die();  // the transport observes its one connection dead → fwd_router_t::link_down

    check(g.write(path_t("/p"), rope_t{make_value(b_value_u8(0x52))}).has_value(),
          "write /p after the session departed");
    check(value_of("/p") == b_value_u8(0x52), "the producer itself still took the write");
    check(value_of("/t") == b_value_u8(0x52), "and so did /t: the edge stayed");
    check(g.evict_link_edges("cli", tr::testing::test_link(g, "cli")) == 0,
          "an eviction for 'cli' finds nothing of its");
}

/**
 * @brief #1056 — an eviction keyed on the EMPTY link name matches nothing.
 *
 * The predicate keys on the link an edge was ADMITTED over: `subscriber_remote_t::link` when
 * the cold half carries one, the stored `caller` gate context otherwise (#943). A LOCAL door
 * passes the empty context, so a local edge's admitting spelling is empty too — and an empty
 * PARAMETER compared equal to it, reclaiming the edge. The case was reachable because the
 * shared SUBSCRIBER parse called `ensure_remote()` for the `delivery_compact` opt-in at every
 * door, local ones included. That opt-in is an unknown member since #1951 and forces no cold
 * half any more, so the `/tc` arm is now a second plain edge carrying the retired member; the
 * empty-key rule is kept, and so is the arm, because it pins that the retired member admits
 * and delivers like any other.
 *
 * `graph_t::evict_link_edges` returns a count and has no error channel, so the empty key is a
 * no-op returning 0, not a new status.
 */
void test_empty_link_name_evicts_nothing() {
    std::printf("an eviction keyed on the EMPTY link name matches nothing (#1056):\n");
    graph_t g;
    vertex_handle_t p = g.register_vertex(path_t("/p"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/tc"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/tp"), role_t::STORED_VALUE);

    /** @brief The flat stored bytes at @p at (empty on error). */
    const auto value_of = [&](const char* at) -> std::vector<std::byte> {
        const auto r = g.read(path_t(at));
        return r ? rope_bytes(**r) : std::vector<std::byte>{};
    };

    // Both admitted through the LOCAL `:subscribers[]` field-write door — the 3-arg write, so
    // the caller context is empty. `/tc` carries the retired delivery_compact member (an
    // unknown member, #1951); `/tp` carries no settings at all.
    const auto append_fp = path_t::parse("/p:subscribers[]");
    check(append_fp.has_value(), "the :subscribers[] append field-path parses");
    check(append_fp.has_value() &&
              g.write(p, append_fp->field(), make_value(b_subscriber_compact("tc"))).has_value(),
          "admit a LOCAL subscriber carrying the retired delivery_compact member");
    check(append_fp.has_value() &&
              g.write(p, append_fp->field(), make_value(b_subscriber_to("tp"))).has_value(),
          "admit a plain LOCAL subscriber under an empty caller");

    check(g.write(path_t("/p"), rope_t{make_value(b_value_u8(0x61))}).has_value(), "write /p");
    check(value_of("/tc") == b_value_u8(0x61),
          "the retired-member local edge IS delivering (the test is not vacuous)");
    check(value_of("/tp") == b_value_u8(0x61), "the plain local edge IS delivering");

    check(g.evict_link_edges("", tr::testing::test_link(g, "")) == 0,
          "evict('') reclaims nothing and reports 0");

    check(g.write(path_t("/p"), rope_t{make_value(b_value_u8(0x62))}).has_value(),
          "write /p after the empty-key eviction");
    check(value_of("/tc") == b_value_u8(0x62),
          "the retired-member local edge STILL delivers after evict('')");
    check(value_of("/tp") == b_value_u8(0x62), "the plain local edge still delivers");

    // The listener bookkeeping must be untouched too: a DESCENDANT write still bubbles to /p's
    // edges (RFC-0005). A silent over-unwind here would strand the counters below zero.
    vertex_handle_t pd = g.register_vertex(path_t("/p/d"), role_t::STORED_VALUE);
    check(g.write(pd, make_value(b_value_u8(0x63))).has_value(), "descendant write /p/d");
    check(value_of("/tc") == b_value_u8(0x63) && value_of("/tp") == b_value_u8(0x63),
          "a descendant write still bubbles to both edges (RFC-0005 counters intact)");
}

/** @brief Eviction concurrent with writes: no crash, no deadlock, coherent finish (TSan gate). */
void test_concurrent_evict_vs_writes() {
    std::printf("concurrent writer x evict/re-subscribe (TSan gate):\n");
    graph_t g;
    vertex_handle_t v = g.register_vertex(path_t("/v"), role_t::STORED_VALUE);
    vertex_handle_t u = g.register_vertex(path_t("/v/u"), role_t::STORED_VALUE);
    std::atomic<std::size_t> delivered{0};
    const tr::testing::remote_sink_guard_t sink_guard6(
        g, [&](const tr::graph::remote_delivery_t&, const tr::graph::value_t&) {
            delivered.fetch_add(1);
        });
    check(wire_sub(g, v, "cli", "s0") && wire_sub(g, v, "keep", "k0"), "seed edges");

    std::thread writer([&] {
        for (int i = 0; i < 400; ++i) {
            (void)g.write(v, make_value({0x41}));
            (void)g.write(u, make_value({0x42}));  // exercises the bubbling counters too
        }
    });
    std::thread evictor([&] {
        for (int i = 0; i < 100; ++i) {
            (void)g.evict_link_edges("cli", tr::testing::test_link(g, "cli"));
            (void)wire_sub(g, v, "cli", "sx");
        }
    });
    writer.join();
    evictor.join();

    (void)g.evict_link_edges("cli", tr::testing::test_link(g, "cli"));
    check(true, "no crash/deadlock under eviction x write");
    // Coherent end state: exactly the surviving 'keep' edge fires.
    delivered.store(0);
    check(g.write(v, make_value({0x43})).has_value(), "final write");
    check(delivered.load() == 1, "exactly the surviving edge delivers after the storm");
}

/**
 * @brief Clearing a wire edge RECLAIMS its retained state — it does not merely deactivate it.
 *
 * `clear_edge` used to flip `active` and nothing else, so a cleared edge kept its
 * `target_key` buffer, its `source_view` **segment pin** and the whole cold `remote` half
 * resident until an unrelated `add_edge` happened to reuse that index. On a node whose
 * subscribers come and go, that is a frame segment held alive indefinitely by a dead edge.
 *
 * Observed through the segment's own refcount, because that is the thing that actually
 * matters and a behavioural test cannot see it: a deactivated slot and a reclaimed slot route
 * identically. It must be a WIRE edge — the in-process `subscribe(path, callback)` sugar
 * retains no view, so the same assertion against it would pass no matter what `clear_edge`
 * did, which is a test that cannot fail.
 *
 * The 80-byte slot SHELL must survive: RFC-0009 §D.2 makes `:subscribers[]` indices stable.
 */
void test_clear_edge_releases_the_slot_pin() {
    std::printf("clear_edge reclaims retained slot state:\n");
    graph_t g;
    vertex_handle_t a = g.register_vertex(path_t("/a"), role_t::STORED_VALUE);

    // Build the SUBSCRIBER view over a segment this test also holds, so the slot's retained
    // pin is visible here as an extra reference.
    const std::vector<std::byte> sub_tlv = b_subscriber("cli:9");
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(sub_tlv.size());
    std::memcpy(seg->bytes.data(), sub_tlv.data(), sub_tlv.size());
    const auto refs = [&] { return seg->refcount.load_acquire(); };
    const std::uint_least32_t held = refs();

    check(g.subscribe_wire(a, view_t::over(tr::view::segment_ptr_t(seg)),
                           make_value(b_path({"cli:9"})), "cli:9", {}, {}, {},
                           tr::testing::test_link(g, "cli:9"))
              .has_value(),
          "wire subscriber bound");
    const std::uint_least32_t pinned = refs();
    check(pinned > held, "the slot PINS the SUBSCRIBER segment while the edge is live");

    // Clear it through the wire door (`:subscribers[0]` cleared), then require the pin gone.
    const auto clear_fp = path_t::parse("/a:subscribers[0]");
    check(clear_fp.has_value(), "the clear field-path parses");
    check(g.write(a, clear_fp->field(), make_value({0x09, 0x00, 0x00, 0x00})).has_value(),
          "clear the slot through the :subscribers[0] field-write door");
    check(refs() == held, "clearing RELEASES the pin — the segment is no longer retained");
}

/** @brief True iff `T` hands a caller the producer vertex under its pre-#867 member name. */
template <typename T>
concept reads_producer_vertex = requires(T& s) { s.vertex; };

/** @brief True iff `T` hands a caller the `:subscribers[]` index under its pre-#867 name. */
template <typename T>
concept reads_slot_index = requires(T& s) { s.slot; };

/** @brief True iff either half of the pair is reachable under its post-#867 name. */
template <typename T>
concept reads_renamed_pair = requires(T& s) { s.vertex_; } || requires(T& s) { s.slot_; };

/**
 * @brief The #867 encapsulation guard: `subscription_t` is opaque exactly as `vertex_handle_t`
 *        is — the producer `vertex_t*` and the slot index are `graph_t`'s state, not the API
 *        user's, and the compiler is what enforces that.
 *
 * Access checking happens during substitution, so an inaccessible member makes a
 * requires-expression FALSE rather than ill-formed: these assertions observe the visibility
 * itself, which no runtime test can. Before the change the handle was an aggregate of two PUBLIC
 * members, so `sub.vertex->store(...)` and `sub.vertex->mark_unregistered()` compiled for any
 * caller — lock-contract mutators the graph's own locking discipline owns — and a forged
 * `subscription_t{any_ptr, any_index}` could be fed to `unsubscribe()`. Reverting the header hunk
 * turns this TU into a compile error on all of these EXCEPT @ref reads_renamed_pair, which guards
 * the other direction: re-publishing the members under their current names.
 */
static_assert(!reads_producer_vertex<subscription_t>,
              "#867: the producer vertex must not be reachable through a subscription handle");
static_assert(!reads_slot_index<subscription_t>,
              "#867: the :subscribers[] slot index must not be readable from a handle");
static_assert(!reads_renamed_pair<subscription_t>,
              "#867: renaming the members does not make them public again");
static_assert(!std::is_constructible_v<subscription_t, tr::graph::vertex_t*, std::size_t>,
              "#867: a caller must not be able to forge a handle from a pointer and an index");
static_assert(!std::is_aggregate_v<subscription_t>,
              "#867: aggregate init is the forging route a public pair leaves open");

/** @brief What deliberately STAYS public: default-construct, pass by value, compare. */
static_assert(std::is_default_constructible_v<subscription_t>);
static_assert(std::is_trivially_copyable_v<subscription_t>);
static_assert(std::equality_comparable<subscription_t>);

}  // namespace

/** @brief Entry: run every eviction sub-test; exit nonzero on any failure. */
/**
 * @brief The in-process unsubscribe handle (graph_t::subscribe → subscription_t → unsubscribe):
 *        the edge goes silent AND the RFC-0005 bubbling counters unwind, and the freed slot reuses.
 */
void test_local_unsubscribe() {
    std::printf("in-process unsubscribe by subscription_t handle:\n");
    graph_t g;
    vertex_handle_t a = g.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    vertex_handle_t ab = g.register_vertex(path_t("/a/b"), role_t::STORED_VALUE);

    std::size_t local = 0;
    auto on_local = [&](const tr::graph::value_t&) { ++local; };

    const auto sub = g.subscribe(path_t("/a"), on_local);
    check(sub.has_value(), "subscribe returns a subscription_t handle");

    check(g.write(a, make_value({0x01})).has_value(), "write /a while subscribed");
    check(local == 1, "the callback fires while subscribed");

    // RFC-0005: a descendant write bubbles to /a's local edge while subscribed.
    local = 0;
    check(g.write(ab, make_value({0x02})).has_value(), "descendant write /a/b while subscribed");
    check(local == 1, "a descendant write bubbles to the local subscriber");

    // Unsubscribe by handle: the edge goes silent AND the bubbling counters unwind.
    check(sub.has_value() && g.unsubscribe(*sub).has_value(), "unsubscribe by handle succeeds");
    local = 0;
    check(g.write(a, make_value({0x03})).has_value(), "write /a post-unsubscribe");
    check(local == 0, "the callback does NOT fire after unsubscribe");
    check(g.write(ab, make_value({0x04})).has_value(), "descendant write /a/b post-unsubscribe");
    check(local == 0, "the descendant no longer bubbles (RFC-0005 counters unwound)");

    // Defensive: a second unsubscribe and a default-constructed handle are NOT_FOUND no-ops.
    check(sub.has_value() && !g.unsubscribe(*sub).has_value(),
          "a second unsubscribe is NOT_FOUND (slot already inactive)");
    check(!g.unsubscribe(subscription_t{}).has_value(), "a null handle unsubscribes to NOT_FOUND");

    // §D.2 slot reuse: a fresh subscribe reuses the freed slot and delivers; the old stays silent.
    std::size_t again = 0;
    auto on_again = [&](const tr::graph::value_t&) { ++again; };
    const auto sub2 = g.subscribe(path_t("/a"), on_again);
    // The reuse is observed through the entries: the same slot index under a new generation,
    // so the fresh handle names a different entry than the retired one (#3429).
    check(sub2.has_value() && sub.has_value() && sub2->entry().slot == sub->entry().slot &&
              sub2->entry().generation != sub->entry().generation && !(*sub2 == *sub),
          "re-subscribe reuses the freed slot (index stability §D.2) under a new generation");
    check(g.write(a, make_value({0x05})).has_value(), "write /a after re-subscribe");
    check(again == 1 && local == 0, "the new subscriber delivers; the old one stays silent");
}

/**
 * @brief The `FWD{REPLY, kind=ERROR, STATUS{ERROR{code}}}` refusal frame `reject_bus_name_hop`
 *        emits, hand-built so the test can vary the CODE — the reclaim's discriminator — and
 *        the op's width, which is one byte in every frame that is a refusal at all.
 */
std::vector<std::byte> refusal_frame(const std::vector<std::byte>& refused_route,
                                     std::uint16_t code, std::size_t op_width = 1) {
    std::vector<std::byte> code_v;
    const std::byte c[2] = {static_cast<std::byte>(code & 0xFFU),
                            static_cast<std::byte>(code >> 8)};
    tr::wire::emit_tlv(code_v, type_t::VALUE, opt_t{}, std::span<const std::byte>(c, 2));
    std::vector<std::byte> err;
    tr::wire::emit_tlv(err, type_t::ERROR, opt_t{.pl = true}, code_v);
    std::vector<std::byte> status;
    tr::wire::emit_tlv(status, type_t::STATUS, opt_t{.pl = true}, err);
    std::vector<std::byte> payload = b_value_u8(1);  // kind VALUE u8 = ERROR
    append(payload, status);
    if (op_width == 1) return b_fwd(fwd_op_t::REPLY, b_path({}), refused_route, {}, payload);
    // A REPLY op @p op_width bytes wide: malformed, since the op is a u8.
    std::vector<std::byte> op_body(op_width, std::byte{0});
    op_body[0] = std::byte{static_cast<std::uint8_t>(fwd_op_t::REPLY)};
    std::vector<std::byte> body;
    tr::wire::emit_tlv(body, type_t::VALUE, opt_t{}, op_body);
    append(body, b_path({}));
    append(body, refused_route);
    append(body, payload);
    return tr::testing::fwd_envelope(body);
}

/**
 * @brief #1223 step 5 — a delivery refused `tr::path::invalid` (RFC-0020) reclaims the ONE
 *        edge that stored the refused route, with zero new wire bytes and no link bounce.
 *
 * Two nodes on one call stack. A hosts client sessions on a bus mount; B is the producer one
 * hop away (A names B "b", B names A "a"). Session `p0` subscribes THROUGH A to B's
 * `/sensor`, so B holds a remote edge keyed by the arrival link `"a"` whose stored return
 * route ends at `p0` — the #1223 leak shape: `p0`'s death is visible only to A, and B's
 * `link_down("a")` never fires because the A<->B link stays healthy.
 *
 * The reclaim closes the loop on frames that ALREADY ship: A's RFC-0020 bus-residual reject
 * echoes the refused route back as the reply `src` ("so it can correlate"), and B now
 * correlates. Assertions:
 *   - positive control FIRST (the #1223 refutation rule): live sessions receive;
 *   - one bounced publish after `p0` dies reclaims exactly `p0`'s edge — the next publish
 *     emits nothing for it, while a second live session's edge on the SAME mount and link
 *     survives and keeps delivering;
 *   - the discriminator is the STATUS code, proven order-dependently: a refusal echoing the
 *     LIVE session's route with a non-`path::invalid` code evicts nothing, then the same
 *     route with `tr::path::invalid` evicts — so the hold was the code, not the route.
 */
void test_refused_route_reclaims_the_edge() {
    std::printf("refused-route reclaim (#1223 step 5, the RFC-0020 producer side):\n");
    graph_t ga, gb;
    fwd_router_t ra(ga), rb(gb);
    pipe_link_t a_to_b, b_to_a;
    a_to_b.set_peer(b_to_a);
    b_to_a.set_peer(a_to_b);
    fake_bus_t bus;
    (void)ra.attach_link("bus", bus);
    (void)ra.attach_link("b", a_to_b);
    (void)rb.attach_link("a", b_to_a);
    vertex_handle_t sensor = gb.register_vertex(path_t("/sensor"), role_t::STORED_VALUE);

    // Sessions p0 (doomed) and q1 (stays live) subscribe to /b/sensor through A.
    bus.inject_peer("p0", b_fwd(fwd_op_t::WRITE, b_path({"b", "sensor"}), b_path({}),
                                b_field_subscribers_append(), b_subscriber("doomed")));
    bus.inject_peer("q1", b_fwd(fwd_op_t::WRITE, b_path({"b", "sensor"}), b_path({}),
                                b_field_subscribers_append(), b_subscriber("alive")));
    const auto subs0 = tr::testing::read_subscribers(gb, sensor);
    check(subs0.has_value() && subs0->size() == 2, "B holds two remote edges");

    // Positive control FIRST (the #1223 refutation rule: no eviction claim without it).
    // Counts are read as DELTAS: the subscribes above already put one ack on each session.
    std::size_t p0_seen = bus.peer("p0").count();
    std::size_t q1_seen = bus.peer("q1").count();
    check(gb.write(sensor, make_value(b_value_u8(0x11))).has_value(), "publish 1");
    check(bus.peer("p0").count() == p0_seen + 1 && bus.peer("q1").count() == q1_seen + 1,
          "positive control: both live sessions receive publish 1");

    // p0 dies. A knows; B does not — the edge survives, and would forever (#1223).
    bus.peer_kill("p0");
    const auto subs1 = tr::testing::read_subscribers(gb, sensor);
    check(subs1.has_value() && subs1->size() == 2, "B still holds p0's edge (the leak shape)");

    // Publish 2: p0's delivery bounces off A (its residual names no current peer — the
    // RFC-0020 reject), and the addressed refusal reclaims exactly p0's edge on B.
    q1_seen = bus.peer("q1").count();
    check(gb.write(sensor, make_value(b_value_u8(0x22))).has_value(),
          "publish 2 (one delivery bounces)");
    const auto subs2 = tr::testing::read_subscribers(gb, sensor);
    check(subs2.has_value() && subs2->size() == 1, "the refused route's edge is reclaimed");
    check(bus.peer("q1").count() == q1_seen + 1, "the live session still received publish 2");

    // Publish 3: B emits exactly ONE delivery toward A — the reclaimed edge is gone from
    // the fan-out, and the A<->B link never went down.
    const std::size_t before = b_to_a.count();
    q1_seen = bus.peer("q1").count();
    check(gb.write(sensor, make_value(b_value_u8(0x33))).has_value(), "publish 3");
    check(b_to_a.count() == before + 1, "one delivery only: the dead edge left the fan-out");
    check(bus.peer("q1").count() == q1_seen + 1, "the live session received publish 3");

    // The discriminator is the STATUS code. A forged/other refusal echoing the LIVE route
    // with a non-path::invalid code must not evict (a TIMEOUT names a live route having a
    // bad day) — and the SAME route with path::invalid then does, which proves the first
    // frame was held back by its code, not by a route mismatch.
    const std::vector<std::byte> live_route = b_path({"bus", "q1"});
    b_to_a.inject(refusal_frame(live_route, 0x0041));  // some code that is not 0x0021
    check(tr::testing::read_subscribers(gb, sensor)->size() == 1,
          "a non-invalid status evicts nothing");
    // Nor does the right code under a malformed op: the op is a u8, and a REPLY op two bytes
    // wide is no refusal, whatever follows it (#2479).
    b_to_a.inject(refusal_frame(live_route, 0x0021, 2));
    check(tr::testing::read_subscribers(gb, sensor)->size() == 1,
          "a 2-byte REPLY op evicts nothing, even with tr::path::invalid");
    b_to_a.inject(refusal_frame(live_route, 0x0021));  // tr::path::invalid
    check(tr::testing::read_subscribers(gb, sensor)->empty(),
          "the same route with tr::path::invalid evicts — the discriminator is the code");
}

/**
 * @brief #1223 steps 3+4 (RFC-0024 §7.1 amendment 1): the reverse-direction mint closes the
 *        DISCLOSURE — a recycled session name no longer inherits the dead session's stream.
 *
 * Two nodes, real frames on one call stack. A holds the accepting bus (sessions get #1254
 * identity anchors via the arrival notifier); B is the producer. A subscribe
 * from session p0 makes the forwarding hop (A) contribute p0's anchor element, and B
 * completes + stores the reverse list with the edge. Every claim follows the #1223
 * refutation rule: the POSITIVE control (the legitimate session receives its own publish,
 * over the bound leg) is shown before any does-not-receive claim.
 */
void test_reverse_mint_closes_the_disclosure() {
    std::printf("reverse mint closes the disclosure (#1223 steps 3+4):\n");
    graph_t ga, gb;
    fwd_router_t ra(ga), rb(gb);
    pipe_link_t a_to_b, b_to_a;
    a_to_b.set_peer(b_to_a);
    b_to_a.set_peer(a_to_b);
    fake_bus_t bus;
    (void)ra.attach_link("srv", bus);
    (void)ra.attach_link("b", a_to_b);
    // B's connection vertex for its link to A MUST exist BEFORE add_child: the bound-path
    // join resolves `conn_slot` at registration, and it is what the responder's reverse
    // completion and the delivery-time element-0 consumption both dereference. Production
    // wiring gets this from the `/net/<module>/conn` SPEC door; the harness registers it bare.
    (void)gb.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    (void)rb.attach_link("a", b_to_a);
    vertex_handle_t sensor = gb.register_vertex(path_t("/sensor"), role_t::STORED_VALUE);

    // S1 arrives as p0 — the accepting listener fires the arrival notifier, so p0 holds a
    // #1254 identity anchor on A — and subscribes, with no flag (RFC-0029 §7.1: every hop
    // grows the list unconditionally, #2245). A (the forwarding hop) creates the reverse list
    // with p0's anchor element; B completes it with its own connection-vertex element and
    // stores both with the edge.
    bus.peer_arrive("p0");
    check(ga.find_session_anchor(fwd_router_t::session_anchor_id("srv", "p0")).has_value(),
          "p0's identity anchor exists on A");
    bus.inject_peer("p0", b_fwd(fwd_op_t::WRITE, b_path({"b", "sensor"}), b_path({}),
                                b_field_subscribers_append(), b_subscriber("s1")));
    // RFC-0024 §7.1 amendment 2, on the wire: A's forwarded request carries the reverse list
    // as a TRAILING CHILD OF ITS OWN TYPE — `PATH_REF_REVERSE` (0x15), not a positionally
    // identified `PATH_REF`. Asserted here rather than only through the behaviour below,
    // because the type byte IS the amendment; the positional shape would deliver identical
    // behaviour on this frame and is exactly what must not be relied on.
    {
        const auto& lg = a_to_b.log();
        const bool forwarded = !lg.empty();
        check(forwarded, "A forwarded the subscribe to B");
        // GUARDED, not assumed (#1438): every read below is off `lg.back()`, so on the one
        // build where the forward does not happen this block used to run straight off an
        // empty vector and SEGFAULT one line after the check that had already reported the
        // real fault. A failed precondition must leave a failure, never a crash.
        bool reverse_is_last = false;
        // The payload the WRITE actually carries is still a SUBSCRIBER — the reverse child
        // is additive, never a replacement for the closed RFC-0004 §B child list.
        bool has_subscriber = false;
        if (forwarded) {
            const auto dec = tr::wire::decode(lg.back());
            reverse_is_last = dec.has_value() && !dec->children.empty() &&
                              dec->children.back().type == tr::wire::type_t::PATH_REF_REVERSE &&
                              dec->children.back().payload.size() == tr::wire::kPathPairRecordBytes;
            if (dec.has_value())
                for (const auto& c : dec->children)
                    if (c.type == tr::wire::type_t::SUBSCRIBER) has_subscriber = true;
        }
        check(reverse_is_last,
              "the forwarded request's LAST child is a one-PAIR PATH_REF_REVERSE (0x15)");
        check(has_subscriber, "the forwarded request still carries its SUBSCRIBER payload");
    }
    const auto subs0 = tr::testing::read_subscribers(gb, sensor);
    check(subs0.has_value() && subs0->size() == 1, "B holds S1's remote edge");

    // POSITIVE CONTROL: S1 receives its own publish over the bound delivery leg, and the
    // frame it receives is the CANONICAL delivery shape — the origin never sees the bound
    // form (dst re-headed as a PATH, RFC-0024 §7.1 amendment 1's last-hop rule).
    std::size_t p0_seen = bus.peer("p0").count();
    const std::size_t wire_before = b_to_a.log().size();
    check(gb.write(sensor, make_value(b_value_u8(0x11))).has_value(), "publish 1");
    check(bus.peer("p0").count() == p0_seen + 1, "positive control: S1 receives publish 1");
    // The wire between B and A carries the BOUND form (dst = a `PATH` of one PAIR element,
    // RFC-0029 §4): the proof the positive control rode the reverse list, not the canonical
    // fallback.
    {
        const auto& lg = b_to_a.log();
        check(lg.size() == wire_before + 1, "exactly one B->A delivery frame");
        const auto dec = tr::wire::decode(lg.back());
        check(dec.has_value() && dec->children.size() >= 2 &&
                  dec->children[1].type == tr::wire::type_t::PATH &&
                  dec->children[1].payload.size() == tr::wire::kPathPairRecordBytes &&
                  tr::wire::path_pair_at(dec->children[1].payload, 0).has_value(),
              "the B->A delivery dst is a one-PAIR PATH (the bound leg engaged)");
    }
    {
        const std::vector<std::vector<std::byte>> got = bus.peer("p0").drain();
        check(!got.empty() && !got.back().empty() &&
                  static_cast<tr::wire::type_t>(got.back()[0]) == tr::wire::type_t::FWD,
              "the delivered frame is a FWD");
        const auto dec = tr::wire::decode(got.back());
        check(dec.has_value() && dec->children.size() >= 2 &&
                  dec->children[1].type == tr::wire::type_t::PATH,
              "the client-visible dst is a canonical PATH — the bound form never reaches an "
              "origin");
    }

    // S1 dies; the SAME name is recycled by a brand-new session that subscribed to NOTHING.
    // The kill retires the anchor (generation bump), the re-arrival revives it one higher.
    bus.peer_kill("p0");
    bus.peer_arrive("p0");
    const auto subs1 = tr::testing::read_subscribers(gb, sensor);
    check(subs1.has_value() && subs1->size() == 1, "B still holds the dead session's edge");

    // Publish 2 — THE DISCLOSURE PROBE. Pre-amendment, S2 (new socket, same name, no
    // subscription) received this byte-for-byte. Now the delivery's last element carries
    // the RETIRED generation, A's deref refuses (§5.1), S2 receives NOTHING — and §5.3's
    // NACK echo lets B's step-5 reclaim retire the stale edge on this very publish.
    p0_seen = bus.peer("p0").count();
    check(gb.write(sensor, make_value(b_value_u8(0x22))).has_value(),
          "publish 2 (the dead session's delivery must refuse)");
    check(bus.peer("p0").count() == p0_seen,
          "THE FIX: the recycled session does NOT inherit the dead session's delivery");
    const auto subs2 = tr::testing::read_subscribers(gb, sensor);
    check(subs2.has_value() && subs2->empty(),
          "the stale edge is reclaimed by the bound refusal (steps 4+5 compose)");

    // And the recycled session is a fully working session: its own subscribe
    // binds at the REVIVED generation and deliveries flow to it.
    bus.inject_peer("p0", b_fwd(fwd_op_t::WRITE, b_path({"b", "sensor"}), b_path({}),
                                b_field_subscribers_append(), b_subscriber("s2")));
    p0_seen = bus.peer("p0").count();
    check(gb.write(sensor, make_value(b_value_u8(0x33))).has_value(), "publish 3");
    check(bus.peer("p0").count() == p0_seen + 1,
          "the successor's OWN subscription delivers at the revived generation");
}

/**
 * @brief SUBSCRIBER{ NAME @p marker, SETTINGS{ NAME "delivery_policy" VALUE u16 @p policy } }.
 */
std::vector<std::byte> b_subscriber_policy(std::string_view marker, std::uint16_t policy) {
    std::vector<std::byte> body = b_name(marker);
    std::vector<std::byte> qos;
    append(qos, b_name("delivery_policy"));
    const std::array<std::byte, 2> word{std::byte(policy & 0xFF), std::byte(policy >> 8)};
    std::vector<std::byte> value;
    tr::wire::emit_tlv(value, type_t::VALUE, opt_t{}, word);
    append(qos, value);
    std::vector<std::byte> settings;
    tr::wire::emit_tlv(settings, type_t::SETTINGS, opt_t{.pl = true}, qos);
    append(body, settings);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, body);
    return out;
}

/** @brief What a write on B did after B's connection vertex was retired and registered again. */
struct stale_conn_t {
    bool admitted = false;     /**< @brief B held the remote edge. */
    bool live_by_pair = false; /**< @brief Before the retire, the delivery took the PAIR chain. */
    std::size_t sent = 0;      /**< @brief Deliveries that left after the re-register. */
    bool by_pair = false;      /**< @brief The last of them took the PAIR chain. */
    std::uint64_t dropped = 0; /**< @brief `no_target` drops the write counted. */
};

/**
 * @brief Subscribe A's client to B's `/sensor` with @p policy, retire B's connection vertex for
 *        the link and register it again, then publish once.
 */
stale_conn_t stale_connection_write(std::uint16_t policy) {
    graph_t ga, gb;
    fwd_router_t ra(ga), rb(gb);
    pipe_link_t a_to_b, b_to_a, client;
    a_to_b.set_peer(b_to_a);
    b_to_a.set_peer(a_to_b);
    (void)ga.register_vertex(path_t("/cli"), role_t::STORED_VALUE);
    (void)ra.attach_link("cli", client);
    (void)ra.attach_link("b", a_to_b);
    const vertex_handle_t conn = gb.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    (void)rb.attach_link("a", b_to_a);
    const vertex_handle_t sensor = gb.register_vertex(path_t("/sensor"), role_t::STORED_VALUE);
    ra.on_frame("cli", b_fwd(fwd_op_t::WRITE, b_path({"b", "sensor"}), b_path({}),
                             b_field_subscribers_append(), b_subscriber_policy("s1", policy)));
    stale_conn_t out;
    const auto subs = tr::testing::read_subscribers(gb, sensor);
    out.admitted = subs.has_value() && subs->size() == 1;
    // Is the last delivery B sent spelled with a PAIR at its head?
    const auto by_pair = [&] {
        const auto dec = tr::wire::decode(b_to_a.log().back());
        return dec.has_value() && dec->children.size() >= 2 &&
               tr::wire::path_pair_at(dec->children[1].payload, 0).has_value();
    };
    std::size_t sent = b_to_a.log().size();
    (void)gb.write(sensor, make_value(b_value_u8(0x11)));
    out.live_by_pair = b_to_a.log().size() == sent + 1 && by_pair();
    (void)gb.retire(conn);
    (void)gb.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    sent = b_to_a.log().size();
    const std::uint64_t dropped = gb.delivery_drops().no_target;
    (void)gb.write(sensor, make_value(b_value_u8(0x22)));
    out.sent = b_to_a.log().size() - sent;
    out.by_pair = out.sent != 0 && by_pair();
    out.dropped = gb.delivery_drops().no_target - dropped;
    return out;
}

/**
 * @brief A TEMPORARY edge ends with the connection its target routes through (RFC-0021 Amendment
 *        3, #3564): once that connection vertex is retired and registered again, a delivery finds
 *        the generation it was admitted under gone, sends nothing, and is counted as `no_target`.
 */
void test_stale_connection_ends_a_temporary_edge() {
    std::printf("a temporary edge through a stale connection sends nothing and counts it:\n");
    const stale_conn_t r = stale_connection_write(0);
    check(r.admitted, "B holds the remote edge");
    check(r.live_by_pair, "a live connection takes the PAIR chain");
    check(r.sent == 0, "a stale connection sends nothing for a temporary edge");
    check(r.dropped == 1, "and the lost delivery is counted once as no_target");
}

/**
 * @brief A PERMANENT edge resumes on the link's next connection (RFC-0021 Amendment 3, #3564): it
 *        keeps no reverse chain, so through a connection vertex retired and registered again it
 *        is still carried on the same link, by its canonical route.
 */
void test_stale_connection_keeps_a_permanent_edge_on_the_canonical_route() {
    std::printf("a permanent edge through a stale connection leaves on the canonical route:\n");
    const stale_conn_t r = stale_connection_write(tr::graph::delivery_policy_t::kPermanent);
    check(r.admitted, "B holds the permanent remote edge");
    check(r.sent == 1, "the delivery still leaves");
    check(!r.by_pair && r.dropped == 0, "by the canonical route, with nothing dropped");
}

/**
 * @brief A chain delivery on the edge's own link is for the connection the edge was made in: it
 *        carries that connection's token, as the canonical route does, also once the producer's
 *        link has another connection.
 *
 * The harness of the case above, with the producer's link one whose epoch the test moves.
 */
void test_chain_delivery_carries_the_edges_token() {
    std::printf("a chain delivery carries the token of the connection its edge was made in:\n");
    graph_t ga, gb;
    fwd_router_t ra(ga), rb(gb);
    pipe_link_t a_to_b;
    epoch_pipe_t b_to_a;
    a_to_b.set_peer(b_to_a);
    b_to_a.set_peer(a_to_b);
    fake_bus_t bus;
    (void)ra.attach_link("srv", bus);
    (void)ra.attach_link("b", a_to_b);
    (void)gb.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    (void)rb.attach_link("a", b_to_a);
    const vertex_handle_t sensor = gb.register_vertex(path_t("/sensor"), role_t::STORED_VALUE);
    const auto subscribe = [&](std::string_view peer) {
        bus.peer_arrive(peer);
        bus.inject_peer(peer, b_fwd(fwd_op_t::WRITE, b_path({"b", "sensor"}), b_path({}),
                                    b_field_subscribers_append(), b_subscriber("s")));
    };
    // Every frame of the last publish, as the chain form: `dst` a one-PAIR PATH.
    const auto chained = [&](std::size_t from) {
        bool all = b_to_a.log().size() > from;
        for (std::size_t i = from; i < b_to_a.log().size(); ++i) {
            const auto dec = tr::wire::decode(b_to_a.log()[i]);
            all = all && dec.has_value() && dec->children.size() >= 2 &&
                  dec->children[1].type == tr::wire::type_t::PATH &&
                  dec->children[1].payload.size() == tr::wire::kPathPairRecordBytes &&
                  tr::wire::path_pair_at(dec->children[1].payload, 0).has_value();
        }
        return all;
    };
    const std::uint64_t first = b_to_a.link_epoch().bits();
    subscribe("p0");
    std::size_t from = b_to_a.log().size();
    check(gb.write(sensor, make_value(b_value_u8(0x11))).has_value() && chained(from),
          "publish 1 leaves over the chain");
    check(bus.peer("p0").count() != 0 && b_to_a.tokens == std::vector<std::uint64_t>{first},
          "and carries the token of the connection the edge was made in");

    b_to_a.epoch.move();  // the producer's link has another connection
    const std::uint64_t second = b_to_a.link_epoch().bits();
    subscribe("p1");
    b_to_a.tokens.clear();
    from = b_to_a.log().size();
    check(gb.write(sensor, make_value(b_value_u8(0x22))).has_value() && chained(from),
          "publish 2 leaves over both edges' chains");
    check(first != second && b_to_a.tokens.size() == 2 &&
              std::ranges::count(b_to_a.tokens, first) == 1 &&
              std::ranges::count(b_to_a.tokens, second) == 1,
          "each with the token of its own edge's connection");
}

/**
 * @brief #2245: a TWO-hop subscribe learns its PAIR chain with no flag, and the next delivery
 *        is sent by PAIR at every hop — no NAME descent anywhere on the way back.
 *
 * Origin session p0 on A's bus, A — M — B, B the producer. The subscribe is canonical and
 * flagless: A prepends p0's anchor PAIR to the reverse list it creates (seeded with p0's
 * empty `src`), M prepends its PAIR for the link the request arrived on, and B stores the
 * chain behind its own PAIR. The descent count is the number of delivery hops whose `dst`
 * leads with a NAME record: each of those is a mount descent, and the claim is that there
 * are none. The positive control is p0 receiving the publish.
 */
void test_two_hop_subscribe_learns_its_chain() {
    std::printf("a two-hop subscribe learns its PAIR chain with no flag (#2245):\n");
    graph_t ga, gm, gb;
    fwd_router_t ra(ga), rm(gm), rb(gb);
    pipe_link_t a_to_m, m_to_a, m_to_b, b_to_m;
    a_to_m.set_peer(m_to_a);
    m_to_a.set_peer(a_to_m);
    m_to_b.set_peer(b_to_m);
    b_to_m.set_peer(m_to_b);
    fake_bus_t bus;
    // Each connection vertex exists before its link attaches (see the case above).
    (void)ga.register_vertex(path_t("/m"), role_t::STORED_VALUE);
    (void)gm.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    (void)gm.register_vertex(path_t("/b"), role_t::STORED_VALUE);
    (void)gb.register_vertex(path_t("/m"), role_t::STORED_VALUE);
    (void)ra.attach_link("srv", bus);
    (void)ra.attach_link("m", a_to_m);
    (void)rm.attach_link("a", m_to_a);
    (void)rm.attach_link("b", m_to_b);
    (void)rb.attach_link("m", b_to_m);
    const vertex_handle_t sensor = gb.register_vertex(path_t("/sensor"), role_t::STORED_VALUE);

    bus.peer_arrive("p0");
    bus.inject_peer("p0", b_fwd(fwd_op_t::WRITE, b_path({"m", "b", "sensor"}), b_path({}),
                                b_field_subscribers_append(), b_subscriber("s1")));
    // On the wire M -> B: the reverse list holds TWO PAIRs (M's, then A's), +3 B per element
    // over the RFC-0024 8-byte form (RFC-0029 §7.1).
    {
        const auto& lg = m_to_b.log();
        // An empty log decodes nothing, so the checks below fail rather than read past it.
        const auto dec =
            tr::wire::decode(lg.empty() ? std::span<const std::byte>{} : std::span(lg.back()));
        check(dec.has_value() && !dec->children.empty() &&
                  dec->children.back().type == tr::wire::type_t::PATH_REF_REVERSE &&
                  dec->children.back().payload.size() == 2 * tr::wire::kPathPairRecordBytes,
              "M forwards a two-PAIR reverse list, with no flag on the request");
        check(dec.has_value() && !dec->children.empty() &&
                  std::to_integer<std::uint8_t>(dec->children[0].payload[0]) ==
                      static_cast<std::uint8_t>(fwd_op_t::WRITE),
              "and the op byte is a bare WRITE — no bit 7 anywhere");
    }
    const auto subs = tr::testing::read_subscribers(gb, sensor);
    check(subs.has_value() && subs->size() == 1, "B holds the remote edge");

    const std::size_t p0_seen = bus.peer("p0").count();
    const std::size_t bm = b_to_m.log().size();
    const std::size_t ma = m_to_a.log().size();
    check(gb.write(sensor, make_value(b_value_u8(0x5A))).has_value(), "publish");
    check(bus.peer("p0").count() == p0_seen + 1, "positive control: p0 receives the publish");
    const auto pair_headed = [](const std::vector<std::byte>& frame, std::size_t pairs) {
        const auto dec = tr::wire::decode(frame);
        return dec.has_value() && dec->children.size() >= 2 &&
               dec->children[1].type == tr::wire::type_t::PATH &&
               dec->children[1].payload.size() == pairs * tr::wire::kPathPairRecordBytes &&
               tr::wire::path_pair_at(dec->children[1].payload, 0).has_value();
    };
    std::size_t descents = 0;
    if (b_to_m.log().size() != bm + 1 || !pair_headed(b_to_m.log().back(), 2)) ++descents;
    if (m_to_a.log().size() != ma + 1 || !pair_headed(m_to_a.log().back(), 1)) ++descents;
    check(descents == 0, "B -> M rides two PAIRs and M -> A one: zero NAME descents");
}

/**
 * @brief #1609: a recycled peer NAME is re-tenanted by its arrival — the predecessor's edges
 *        are reclaimed before the successor can subscribe, and only the predecessor's.
 *
 * The case `link_down` cannot cover: the predecessor's departure never reached the routing
 * plane (no notifier fired for it), so its edges are still filed under the name when slot 3
 * is claimed again. Before the fix the arrival was anchor-only, and a name-keyed eviction at
 * any later point had to choose between leaking gen-7's edges and destroying gen-8's.
 */
void test_arrival_retenants_a_recycled_name() {
    std::printf("#1609 — arrival re-tenants a recycled session slot:\n");
    graph_t g;
    fwd_router_t router(g);
    fake_bus_t bus;
    (void)router.attach_link("srv", bus);
    const vertex_handle_t s = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    const auto sub = [&](std::string_view peer, std::string_view marker) {
        bus.inject_peer(peer, b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({peer}),
                                    b_field_subscribers_append(), b_subscriber(marker)));
    };
    /** @brief The record @ref sub left: the PATH composed for its peer, then its marker. */
    const auto record = [](std::string_view peer, std::string_view marker) {
        std::vector<std::byte> body = b_path({"srv", peer, peer});
        append(body, b_name(marker));
        std::vector<std::byte> out;
        tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, body);
        return out;
    };
    /** @brief The SUBSCRIBER bytes `:subscribers[]` lists, in slot order. */
    const auto listed = [&] {
        std::vector<std::vector<std::byte>> out;
        if (const auto subs = tr::testing::read_subscribers(g, s))
            for (const view_t& e : *subs) out.emplace_back(e.bytes().begin(), e.bytes().end());
        return out;
    };
    const auto anchor = [&] {
        return g.find_session_anchor(fwd_router_t::session_anchor_id("srv", "p3"));
    };
    const auto anchor_gen = [&]() -> std::uint32_t {
        const auto a = anchor();
        const auto slot = a ? g.vertex_slot(*a) : std::nullopt;
        return slot ? slot->generation : 0;
    };

    bus.peer_arrive("p1~1");
    sub("p1~1", "bystander");
    bus.peer_arrive("p3~7", 7);
    sub("p3~7", "gen7");
    const std::uint32_t gen7_anchor = anchor_gen();
    check(listed().size() == 2, "p1~1 and p3~7 each hold an edge on /s");

    // Generation 7 drops and its departure never reaches the router; slot 3 is claimed again
    // under a fresh name. The arrival reclaims what the predecessor's name still holds.
    bus.peer_arrive("p3~8", 8);
    check(listed() == std::vector<std::vector<std::byte>>{record("p1~1", "bystander")},
          "the arrival reclaimed exactly gen-7's edge, before gen 8 said anything");
    check(g.link_edge_candidates("p3~7") == 0, "and released p3~7's link-index entry with it");
    check(anchor_gen() > gen7_anchor, "the anchor moved to a generation gen 7 never held");

    sub("p3~8", "gen8");
    const auto subs = listed();
    check(subs.size() == 2 && subs[0] == record("p1~1", "bystander") &&
              subs[1] == record("p3~8", "gen8"),
          ":subscribers[] shows the bystander and gen 8 (in gen 7's freed slot), and no ghost");
    bus.peer("p1~1").drain();
    bus.peer("p3~7").drain();
    bus.peer("p3~8").drain();
    check(g.write(s, make_value(b_value_u8(0x41))).has_value(), "write /s");
    check(bus.peer("p3~8").count() == 1, "gen 8 receives exactly its own one delivery");
    check(bus.peer("p3~7").count() == 0, "gen 7's endpoint receives nothing");
    check(bus.peer("p1~1").count() == 1, "the bystander is untouched");
}

void test_late_departure_leaves_the_successor_anchor() {
    std::printf("#1609 — a late departure leaves the slot's successor alone:\n");
    graph_t g;
    fwd_router_t router(g);
    fake_bus_t bus;
    (void)router.attach_link("srv", bus);
    const vertex_handle_t s = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    const auto anchor = [&] {
        return g.find_session_anchor(fwd_router_t::session_anchor_id("srv", "p3"));
    };

    bus.peer_arrive("p3~7", 7);
    bus.peer_arrive("p3~8", 8);
    const auto stamp = [&]() -> std::uint32_t {
        const auto a = anchor();
        const auto slot = a ? g.vertex_slot(*a) : std::nullopt;
        return slot ? slot->generation : 0;
    };
    const std::uint32_t revived = stamp();
    check(revived != 0, "gen 8 holds a live anchor for slot 3");
    bus.inject_peer("p3~8", b_fwd(fwd_op_t::WRITE, b_path({"s"}), b_path({"p3~8"}),
                                  b_field_subscribers_append(), b_subscriber("gen8")));
    // Gen 7's departure is reported only now, after its endpoint went and gen 8 arrived.
    bus.peer_kill("p3~7");
    check(stamp() == revived, "the late departure did not retire gen 8's anchor");
    bus.peer("p3~8").drain();
    check(g.write(s, make_value(b_value_u8(0x42))).has_value(), "write /s");
    check(bus.peer("p3~8").count() == 1, "gen 8 still receives its delivery");
}

/**
 * @brief #2234: a session anchor answers only for the tenancy it holds. A frame still in
 *        flight from a departed session gets no PAIR for its successor's anchor, and the
 *        successor's own frame does.
 */
void test_a_departed_tenancy_mints_no_successor_element() {
    std::printf("#2234 — a departed tenancy gets no PAIR for the slot's successor:\n");
    graph_t ga, gb;
    fwd_router_t ra(ga), rb(gb);
    pipe_link_t a_to_b, b_to_a;
    a_to_b.set_peer(b_to_a);
    b_to_a.set_peer(a_to_b);
    fake_bus_t bus;
    (void)ra.attach_link("srv", bus);
    (void)ra.attach_link("b", a_to_b);
    (void)gb.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    (void)rb.attach_link("a", b_to_a);
    (void)gb.register_vertex(path_t("/sensor"), role_t::STORED_VALUE);
    /**
     * @brief Whether A's last forwarded request's reverse list STARTS with a PAIR. Every hop
     *        builds the list (RFC-0029 §7.1), so it is always there; a hop with no PAIR to give
     *        starts it with its NAME run instead (§6.2).
     */
    const auto reverse_starts_with_pair = [&] {
        const auto& lg = a_to_b.log();
        if (lg.empty()) return false;
        const auto dec = tr::wire::decode(lg.back());
        if (!dec.has_value() || dec->children.empty() ||
            dec->children.back().type != tr::wire::type_t::PATH_REF_REVERSE)
            return false;
        const auto& body = dec->children.back().payload;
        return body.size() >= 2 && body[0] == std::byte{0x00} && body[1] == std::byte{0x16};
    };
    const auto subscribe = [&](std::string_view peer) {
        bus.inject_peer(peer, b_fwd(fwd_op_t::WRITE, b_path({"b", "sensor"}), b_path({}),
                                    b_field_subscribers_append(), b_subscriber("s")));
    };

    bus.peer_arrive("p3~7", 7);
    bus.peer_arrive("p3~8", 8);
    const std::size_t before = a_to_b.log().size();
    subscribe("p3~7");
    check(a_to_b.log().size() == before + 1, "A forwarded the departed tenancy's request");
    check(!reverse_starts_with_pair(),
          "and its reverse list starts with no PAIR: the anchor is gen 8's");
    subscribe("p3~8");
    check(reverse_starts_with_pair(), "positive control: gen 8's own request carries its PAIR");
}

/** @brief What the seam at a delivery's chain egress load runs, once: remove B's link to A and
 *         add it again under the same name, over @ref next. */
struct chain_readd_t {
    static inline fwd_router_t* router = nullptr; /**< @brief B's router. */
    static inline pipe_link_t* next = nullptr;    /**< @brief The link the re-add binds. */
    static inline bool fired = false;             /**< @brief The seam ran. */
    /** @brief The seam's body; it disarms itself, so the re-add's own frames pass. */
    static void run() noexcept {
        tr::detail::pair_egress_load_hook_t::hook = nullptr;
        fired = true;
        (void)router->remove_child("a");
        (void)router->attach_link("a", *next);
    }
};

/**
 * @brief A remote delivery checks its connection's generation after the final egress load,
 *        the chain arm's included (RFC-0029 §8.2, #3564): with the connection re-added between
 *        the arm's gate and its load, the temporary edge sends nothing on either link, and the
 *        delivery is counted as `no_target`.
 */
void test_chain_arm_checks_after_the_egress_load() {
    std::printf("a delivery's chain arm checks the generation after the egress load:\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seams\n");
        return;
    }
    graph_t ga, gb;
    fwd_router_t ra(ga), rb(gb);
    pipe_link_t a_to_b, b_to_a, b_to_a_next;
    a_to_b.set_peer(b_to_a);
    b_to_a.set_peer(a_to_b);
    fake_bus_t bus;
    (void)ra.attach_link("srv", bus);
    (void)ra.attach_link("b", a_to_b);
    (void)gb.register_vertex(path_t("/a"), role_t::STORED_VALUE);
    (void)rb.attach_link("a", b_to_a);
    const vertex_handle_t sensor = gb.register_vertex(path_t("/sensor"), role_t::STORED_VALUE);
    bus.peer_arrive("p0");
    bus.inject_peer("p0", b_fwd(fwd_op_t::WRITE, b_path({"b", "sensor"}), b_path({}),
                                b_field_subscribers_append(), b_subscriber("s1")));
    const std::size_t wire_before = b_to_a.log().size();
    check(gb.write(sensor, make_value(b_value_u8(0x11))).has_value() &&
              b_to_a.log().size() == wire_before + 1,
          "positive control: the delivery leaves on B's link to A");
    chain_readd_t::router = &rb;
    chain_readd_t::next = &b_to_a_next;
    tr::detail::pair_egress_load_hook_t::hook = chain_readd_t::run;
    const std::size_t old_before = b_to_a.log().size();
    const std::uint64_t lost = gb.delivery_drops().no_target;
    (void)gb.write(sensor, make_value(b_value_u8(0x22)));
    tr::detail::pair_egress_load_hook_t::hook = nullptr;
    check(chain_readd_t::fired, "the seam ran between the chain arm's gate and its egress load");
    check(b_to_a_next.log().empty(), "the bound leg sends nothing on the re-added link");
    check(b_to_a.log().size() == old_before, "nor does the canonical route on the removed link");
    check(gb.delivery_drops().no_target == lost + 1, "the delivery is counted as no_target");
    (void)rb.remove_child("a");
}

int main() {
    // #1438 — see tcp_test's twin of this guard. This suite's crash was NOT a null `bus()`:
    // with no bus module the router never registers a peer anchor, so the forwarding hop
    // emits nothing, and the reverse-mint case read `log().back()` on the empty log one line
    // past the `check` that had already failed. Both halves are fixed — the read below is
    // guarded, and the suite skips here, because peer-scoped eviction is a peer-named
    // artefact and there is nothing left for it to assert on this build.
    if constexpr (!tr::net::kBusLinks)
        return tr::testing::skipped("edge_eviction",
                                    "this build closed the ADR-0044 bus module out "
                                    "(kBusLinks = false); the per-peer eviction seam under "
                                    "test has no peer tier to fire from");
    std::printf("== edge_eviction_test ==\n");
    test_evict_scoped_to_link();
    test_departure_cost_is_scoped_to_the_peer();
    test_index_recreated_after_a_full_eviction();
    test_index_insert_is_idempotent();
    test_stale_index_entries_are_harmless();
    test_slot_replace_is_indexed_under_its_link();
    test_local_unsubscribe();
    test_clear_edge_releases_the_slot_pin();
    test_slot_reuse_and_index_stability();
    test_router_link_down();
    test_local_edge_outlives_its_writer();
    test_empty_link_name_evicts_nothing();
    test_departure_notifier_seam();
    test_public_peer_door();
    test_mount_down_leaves_bus_peers();
    test_default_route_bus_peer_hop_is_refused();
    test_refused_route_reclaims_the_edge();
    test_reverse_mint_closes_the_disclosure();
    test_chain_arm_checks_after_the_egress_load();
    test_stale_connection_ends_a_temporary_edge();
    test_stale_connection_keeps_a_permanent_edge_on_the_canonical_route();
    test_chain_delivery_carries_the_edges_token();
    test_two_hop_subscribe_learns_its_chain();
    test_arrival_retenants_a_recycled_name();
    test_late_departure_leaves_the_successor_anchor();
    test_a_departed_tenancy_mints_no_successor_element();
    test_concurrent_evict_vs_writes();
    return tr::testing::summary("edge_eviction");
}
