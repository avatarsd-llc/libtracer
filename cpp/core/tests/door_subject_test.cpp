/**
 * @file
 * @brief #3347 — a forwarded hop's door gate judges the subject the terminus judges.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * One enforcing node with a point-to-point mount `net/tcp/x` and a local HANDLER `/sink`.
 * Both carry the same `:acl`: WRITE for the subject `user-a` and for the link name `net/up/a`,
 * nothing for anyone else. Two peers write from one shared link: one under the subject
 * `user-a`, the other under `user-b`. Each peer's WRITE is sent twice, once to `/sink` (the
 * terminus judges it) and once through the mount (the door gate judges it), and the two
 * verdicts must agree.
 *
 * - @ref bus_link_peers — a BUS link (`peer_named=true`) whose sessions `s0` and `s1` are
 *   verified as `user-a` and `user-b`. The frames arrive under the session names, so a gate
 *   that judged the inbound name would refuse both hops, while the terminus admits `s0`.
 * - @ref flat_link_peers — a FLAT link (`peer_named=false`) carrying two peers. Both frames
 *   arrive under the one link name; the subject comes from the link's in-flight peer.
 * - @ref plain_links_keep_the_link_name — two links that mint no per-peer subject. The gate
 *   still judges the inbound link name: `net/up/a` is admitted, `net/up/b` is refused.
 *
 * The NAME spelling and the PAIR spelling of the hop both run, so both call sites of the one
 * gate (`fwd_router_t::door_allows`) are covered.
 *
 * Ablation: passing the inbound name to the gate again (the pre-#3347 wiring) reddens the
 * admitted hop in the bus and flat cases, while the terminus checks and the plain-link case
 * stay green.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/transport.hpp"
#include "pair_body.hpp"
#include "peer_link_by_name.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using tr::graph::acl_right_t;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::handlers_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::write_ctx_t;
using tr::net::fwd_router_t;
using tr::net::peer_handle_t;
using tr::testing::check;
using tr::testing::make_value;
using tr::wire::opt_t;
using tr::wire::path_pair_t;
using tr::wire::type_t;
using bytes_t = std::vector<std::byte>;

/** @brief The point-to-point mount every hop crosses. */
constexpr std::string_view kMount = "net/tcp/x";

/** @brief A counting point-to-point transport: the mount's far side. */
struct recorder_t : tr::net::transport_t {
    std::size_t n = 0; /**< @brief Frames sent through the mount. */
    void send(std::span<const std::byte>) override { ++n; }
    void send(std::span<const std::span<const std::byte>>) override { ++n; }
};

/** @brief A link that mints no per-peer identity: every frame is judged under its name. */
struct plain_link_t : tr::net::transport_t {
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    /** @brief Drive an inbound frame up the link's own receiver. */
    void deliver(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }
};

/** @brief The census both multi-peer doubles share: index → (name, verified subject). */
struct census_t {
    std::vector<std::string> names;    /**< @brief The peer's session name. */
    std::vector<std::string> subjects; /**< @brief The subject its verifier gave it. */
    /** @brief The handle for @p name, appending it with @p subject if it is new. */
    peer_handle_t mint(std::string_view name, std::string_view subject) {
        for (std::size_t i = 0; i < names.size(); ++i)
            if (names[i] == name) return {static_cast<std::uint32_t>(i), 1};
        names.emplace_back(name);
        subjects.emplace_back(subject);
        return {static_cast<std::uint32_t>(names.size() - 1), 1};
    }
    /** @brief The subject @p peer was verified as, or empty for a handle it never minted. */
    [[nodiscard]] std::string_view subject(peer_handle_t peer) const {
        return peer.valid() && peer.index < subjects.size() ? std::string_view(subjects[peer.index])
                                                            : std::string_view{};
    }
};

/** @brief A BUS link (`peer_named=true`): frames arrive tagged with the session's handle, under
 *         its session name, and the link answers the session's verified subject. */
struct bus_link_impl_t : tr::net::transport_t, tr::net::bus_link_t {
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    tr::net::bus_link_t* bus() override { return this; }
    tr::net::transport_t* peer_link_of(peer_handle_t p) override {
        return tr::testing::peer_link_by_name(*this, p);
    }
    tr::net::transport_t* peer_link(std::string_view) override { return nullptr; }
    void enumerate_peers(const tr::net::bus_link_t::peer_visitor_t&) const override {}
    [[nodiscard]] std::string_view peer_name(peer_handle_t peer, std::span<char>) const override {
        return peer.valid() && peer.index < census.names.size()
                   ? std::string_view(census.names[peer.index])
                   : std::string_view{};
    }
    [[nodiscard]] std::string_view peer_subject(peer_handle_t peer,
                                                std::span<char>) const override {
        return census.subject(peer);
    }
    /** @brief Drive @p frame up the peer-named slot from session @p name. */
    void deliver(std::string_view name, std::string_view subject,
                 std::span<const std::byte> frame) {
        peer_rx_.deliver_borrowed(census.mint(name, subject), frame);
    }
    census_t census; /**< @brief The sessions this bus carries. */
};

/** @brief A FLAT link (`peer_named=false`): frames arrive under the link's one name, and the
 *         link answers which peer it is delivering and that peer's subject. */
struct flat_link_impl_t : tr::net::transport_t {
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    [[nodiscard]] peer_handle_t inbound_peer() const noexcept override { return delivering; }
    [[nodiscard]] std::string_view peer_subject(peer_handle_t peer,
                                                std::span<char>) const override {
        return census.subject(peer);
    }
    /** @brief Drive @p frame up the link's receiver, stamping the sender first. */
    void deliver(std::string_view name, std::string_view subject,
                 std::span<const std::byte> frame) {
        delivering = census.mint(name, subject);
        rx_.deliver_borrowed(frame);
    }
    census_t census;          /**< @brief The peers this link carries. */
    peer_handle_t delivering; /**< @brief @ref inbound_peer's storage. */
};

/** @brief One inheritable ALLOW ACE for @p subject over WRITE. */
tr::graph::ace_t allow_write(std::string_view subject) {
    const auto* p = reinterpret_cast<const std::byte*>(subject.data());
    return tr::graph::ace_t{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = tr::graph::kAceInherit,
        .subject = std::span<const std::byte>(p, subject.size()),
        .access_mask = static_cast<std::uint32_t>(acl_right_t::WRITE),
        .expires_ns = 0,
    };
}

/** @brief A `VALUE` TLV carrying one byte. */
bytes_t b_value_u8(std::uint8_t v) {
    const std::byte b{v};
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::span<const std::byte>(&b, 1));
    return out;
}

/** @brief A WRITE of one byte at @p dst, with an empty `src`. */
bytes_t b_write(std::span<const std::byte> dst) {
    return tr::testing::b_fwd(fwd_op_t::WRITE, dst, tr::testing::b_path({}), {}, b_value_u8(0x5A));
}

/** @brief A `PATH` TLV whose body is the PAIR @p head followed by the NAME `foo`. */
bytes_t b_pair_hop(path_pair_t head) {
    bytes_t body;
    tr::testing::emit_path_pair(body, head);
    (void)tr::wire::emit_path_segment(body, "foo");
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/** @brief The enforcing node: the mount, the local HANDLER and their one `:acl`. */
struct node_t {
    graph_t g;
    fwd_router_t router{g, tr::net::boot_epoch_t{1}};
    recorder_t far;
    std::vector<std::string> sink_subjects; /**< @brief Each admitted `/sink` write's subject. */

    node_t() {
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
                   {&tr::testing::caller_is_subject_into, nullptr});
        handlers_t h;
        h.on_write = {[](void* c, const tr::graph::value_t&,
                         const write_ctx_t& ctx) -> tr::graph::result_t<void> {
                          static_cast<std::vector<std::string>*>(c)->emplace_back(ctx.subject);
                          return {};
                      },
                      &sink_subjects};
        (void)g.register_vertex(path_t("/sink"), role_t::HANDLER, h);
        (void)g.register_vertex(path_t("/net/tcp/x"), role_t::STORED_VALUE);
        const tr::graph::ace_t aces[2] = {allow_write("user-a"), allow_write("net/up/a")};
        const bytes_t acl = tr::graph::encode_acl(std::span<const tr::graph::ace_t>(aces, 2));
        check(g.write(path_t("/sink:acl"), make_value(acl)).has_value() &&
                  g.write(path_t("/net/tcp/x:acl"), make_value(acl)).has_value(),
              ":acl written on the HANDLER and on the mount's connection vertex");
        check(router.attach_link(kMount, far), "the point-to-point mount is attached");
    }
    ~node_t() { (void)router.remove_child(kMount); }

    /** @brief The PAIR naming the mount's connection vertex. */
    [[nodiscard]] path_pair_t mount_pair() const {
        const auto v = g.find(path_t("/net/tcp/x").key());
        const auto slot = v ? g.vertex_slot(*v) : std::nullopt;
        check(slot.has_value(), "the mount's connection vertex has a slot");
        return slot.value_or(path_pair_t{});
    }
    /** @brief Does @p send's WRITE to `/sink` land at the HANDLER? */
    template <class Send>
    bool terminus_admits(Send&& send) {
        const std::size_t before = sink_subjects.size();
        send(b_write(tr::testing::b_path({"sink"})));
        return sink_subjects.size() > before;
    }
    /** @brief Does @p send's WRITE through the mount, NAME- or PAIR-spelled, leave over it? */
    template <class Send>
    bool hop_admits(Send&& send, bool pair) {
        const std::size_t before = far.n;
        send(b_write(pair ? b_pair_hop(mount_pair())
                          : tr::testing::b_path({"net", "tcp", "x", "foo"})));
        return far.n > before;
    }
    /** @brief The four checks one peer pair makes: the terminus and both hop spellings agree,
     *         admitting @p a and refusing @p b. */
    template <class SendA, class SendB>
    void same_verdicts(SendA&& a, SendB&& b, std::string_view what) {
        std::printf("  %.*s\n", static_cast<int>(what.size()), what.data());
        check(terminus_admits(a), "terminus: the granted writer's WRITE lands");
        check(!terminus_admits(b), "terminus: the other writer's WRITE is refused");
        for (const bool pair : {false, true}) {
            check(hop_admits(a, pair), pair ? "PAIR hop: the granted writer crosses the mount"
                                            : "NAME hop: the granted writer crosses the mount");
            check(!hop_admits(b, pair), pair ? "PAIR hop: the other writer is refused at the door"
                                             : "NAME hop: the other writer is refused at the door");
        }
    }
};

void bus_link_peers() {
    std::printf("two verified sessions on one BUS link get the terminus's verdict at the door:\n");
    node_t n;
    bus_link_impl_t bus;
    check(n.router.attach_link("net/srv/bus", bus), "the bus is attached");
    n.same_verdicts([&](std::span<const std::byte> f) { bus.deliver("s0", "user-a", f); },
                    [&](std::span<const std::byte> f) { bus.deliver("s1", "user-b", f); },
                    "s0 is user-a, s1 is user-b");
    check(!n.sink_subjects.empty() && n.sink_subjects.front() == "user-a",
          "the terminus judged the verified subject, not the session name");
    (void)n.router.remove_child("net/srv/bus");
}

void flat_link_peers() {
    std::printf("two peers on one FLAT link get the terminus's verdict at the door:\n");
    node_t n;
    flat_link_impl_t flat;
    check(n.router.attach_link("net/flat/srv", flat), "the flat link is attached");
    n.same_verdicts([&](std::span<const std::byte> f) { flat.deliver("p0", "user-a", f); },
                    [&](std::span<const std::byte> f) { flat.deliver("p1", "user-b", f); },
                    "p0 is user-a, p1 is user-b");
    (void)n.router.remove_child("net/flat/srv");
}

void plain_links_keep_the_link_name() {
    std::printf("a link with no per-peer subject is still judged under its own name:\n");
    node_t n;
    plain_link_t a;
    plain_link_t b;
    check(n.router.attach_link("net/up/a", a) && n.router.attach_link("net/up/b", b),
          "both plain links are attached");
    n.same_verdicts([&](std::span<const std::byte> f) { a.deliver(f); },
                    [&](std::span<const std::byte> f) { b.deliver(f); },
                    "net/up/a is granted, net/up/b is not");
    (void)n.router.remove_child("net/up/a");
    (void)n.router.remove_child("net/up/b");
}

}  // namespace

int main() {
    flat_link_peers();
    plain_links_keep_the_link_name();
    if constexpr (tr::net::kBusLinks) bus_link_peers();
    return tr::testing::summary("door_subject");
}
