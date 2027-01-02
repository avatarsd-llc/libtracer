/**
 * @file
 * @brief A PAIR-spelled hop is authorized where the NAME spelling of the same hop is.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * RFC-0029 slice S1 gives a forwarded operation one more way to name the hop it crosses: a
 * PAIR element inside its `PATH` `dst`. The mount it crosses decides its authorization, not
 * the spelling, so this file drives every spelling of one crossing at the wire seam, against
 * the production `fwd_router_t`, over in-memory links, on one call stack:
 *
 * - the NAME spelling, through a bus mount (`<mount>/<peer>`) and a point-to-point mount;
 * - the PAIR HOP: a PAIR naming the point-to-point connection vertex, then a NAME tail;
 * - the PAIR naming a bus session's ANCHOR as the last element (the bound delivery into a
 *   session). The anchor sits outside the path tree, so no ancestor `:acl` reaches it; the
 *   delivery is authorized at the mount it crosses, as `<mount>/<peer>` is.
 *
 * Both connection vertices carry one `:acl`: `admin` holds every right, `p0` holds WRITE, `p1`
 * holds nothing. A frame from a bus session is evaluated under that session's peer name, so
 * every refusal from `p1` is paired with the identical frame from `p0` landing — the control
 * that makes each refusal the ACL's, and the proof that an allowed PAIR forwards.
 *
 * A link cannot exist without its connection vertex (#1940): registering a mount whose vertex
 * does not exist is refused, so no spelling reaches it, enforcing or not. Once the vertex
 * exists the same registration succeeds and the same frame forwards (the control).
 *
 * One case pins ONE GATE rather than one `:acl` (#1939, RFC-0029 §6.4: the verdict is a
 * function of the vertex, the subject and the right alone). Two gates that read the same
 * `:acl` agree on every ACE, and still disagree where their own rules differ: an opcode this
 * build names no right for. The NAME hop forwarded it on a graph that enforces no ACL and the
 * PAIR hop refused it; one gate gives both spellings one answer, forward when nothing is
 * enforced and refuse when something is.
 *
 * A last case separates receiving over a connection from forwarding through it (RFC-0014
 * Amendment 6, #3139 receive right over a connection vertex): a session holding READ on the bus
 * connection vertex subscribes and receives deliveries, and its write through the same vertex is
 * refused; a session holding WRITE alone forwards that write and cannot subscribe; a session
 * holding neither does neither and receives nothing.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/packed_path.hpp"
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
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
using tr::net::peer_handle_t;
using tr::testing::check;
using tr::testing::make_value;
using tr::wire::opt_t;
using tr::wire::path_pair_t;
using tr::wire::type_t;
using bytes_t = std::vector<std::byte>;

/** @brief The bus mount the two sessions are accepted under. */
constexpr std::string_view kBus = "net/srv/bus";
/** @brief The point-to-point mount a hop crosses. */
constexpr std::string_view kP2p = "net/tcp/x";

/** @brief The test resolver (ADR-0018): the caller context IS the subject token. */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view caller,
                                                       tr::mem::bytes_t& out, std::uint64_t&) {
    const auto* p = reinterpret_cast<const std::byte*>(caller.data());
    return tr::testing::subject_into(out, std::vector<std::byte>(p, p + caller.size()));
}

/** @brief One inheritable ALLOW ACE for @p subject over @p mask. */
tr::graph::ace_t allow(std::string_view subject, std::uint32_t mask) {
    const auto* p = reinterpret_cast<const std::byte*>(subject.data());
    return tr::graph::ace_t{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = tr::graph::kAceInherit,
        .subject = std::span<const std::byte>(p, subject.size()),
        .access_mask = mask,
        .expires_ns = 0,
    };
}

/** @brief `admin` holds every right, `p0` holds WRITE, everyone else nothing. */
bytes_t mount_acl() {
    const tr::graph::ace_t aces[2] = {
        allow("admin", tr::graph::kAceRights),
        allow("p0", static_cast<std::uint32_t>(acl_right_t::WRITE)),
    };
    return tr::graph::encode_acl(std::span<const tr::graph::ace_t>(aces, 2));
}

/** @brief A `VALUE` TLV carrying one byte. */
bytes_t b_value_u8(std::uint8_t v) {
    const std::byte b{v};
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::span<const std::byte>(&b, 1));
    return out;
}

/** @brief A `PATH` TLV whose body is the PAIR @p head followed by the NAMEs @p tail. */
bytes_t b_pair_path(path_pair_t head, std::initializer_list<std::string_view> tail = {}) {
    bytes_t body;
    tr::testing::emit_path_pair(body, head);
    for (const std::string_view s : tail) (void)tr::wire::emit_path_segment(body, s);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/** @brief A WRITE of one byte at @p dst, with an empty `src`. */
bytes_t b_write(std::span<const std::byte> dst) {
    return tr::testing::b_fwd(fwd_op_t::WRITE, dst, tr::testing::b_path({}), {}, b_value_u8(0x5A));
}

/** @brief A counting point-to-point transport. */
struct recorder_t : tr::net::transport_t {
    std::size_t n = 0; /**< @brief Frames sent through this link. */
    void send(std::span<const std::byte>) override { ++n; }
    void send(std::span<const std::span<const std::byte>>) override { ++n; }
};

/**
 * @brief An in-memory BUS transport: a frame arrives tagged with its peer's handle, and a
 *        delivery to a peer lands on that peer's counting endpoint.
 */
struct fake_bus_t final : tr::net::transport_t, tr::net::bus_link_t {
    /** @brief Undirected sends are not part of this facet's contract; drop. */
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    tr::net::bus_link_t* bus() override { return this; }
    void enumerate_peers(const peer_visitor_t& visit) const override {
        for (const std::string& name : names_) visit(name);
    }
    tr::net::transport_t* peer_link_of(tr::net::peer_handle_t p) override {
        return tr::testing::peer_link_by_name(*this, p);
    }
    tr::net::transport_t* peer_link(std::string_view peer) override {
        const auto it = peers_.find(std::string(peer));
        return it == peers_.end() ? nullptr : it->second.get();
    }
    [[nodiscard]] std::string_view peer_name(peer_handle_t peer, std::span<char>) const override {
        return peer.valid() && peer.index < names_.size() ? std::string_view(names_[peer.index])
                                                          : std::string_view{};
    }
    /** @brief Admit @p name as an accepting listener does: endpoint first, then the arrival
     *         notifier (which registers the session's anchor). */
    void arrive(std::string_view name) {
        peers_[std::string(name)] = std::make_unique<recorder_t>();
        names_.emplace_back(name);
        notify_peer_up(handle(name), name);
    }
    /** @brief Deliver @p frame as one sent by session @p name. */
    void inject(std::string_view name, std::span<const std::byte> frame) {
        peer_rx_.deliver_borrowed(handle(name), frame);
    }
    /** @brief The frames delivered to session @p name. */
    std::size_t delivered(std::string_view name) const { return peers_.at(std::string(name))->n; }

   private:
    peer_handle_t handle(std::string_view name) const {
        for (std::size_t i = 0; i < names_.size(); ++i)
            if (names_[i] == name)
                return peer_handle_t{
                    tr::wire::pair_t{.index = static_cast<std::uint32_t>(i), .generation = 1}};
        return {};
    }
    std::map<std::string, std::unique_ptr<recorder_t>> peers_; /**< @brief name → endpoint. */
    std::vector<std::string> names_; /**< @brief handle index → peer name. */
};

/** @brief The node under test: a bus mount with sessions `p0` and `p1`, a point-to-point
 *         mount, and the one `:acl` on every connection vertex that exists. */
struct node_t {
    graph_t g;
    fwd_router_t router{g, tr::net::boot_epoch_t{1}};
    fake_bus_t bus;
    recorder_t p2p;

    /** @brief @p enforce installs the subject resolver; @p p2p mounts the point-to-point
     *         child (with its connection vertex) as well as the bus. */
    explicit node_t(bool enforce = true, bool p2p_mounted = true) {
        if (enforce) {
            g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
        }
        const bytes_t acl = mount_acl();
        check(router.attach_link(std::string(kBus), bus), "bus mounted with its vertex");
        check(g.write(path_t("/net/srv/bus:acl"), make_value(acl)).has_value(),
              ":acl written on the bus connection vertex");
        if (p2p_mounted) {
            check(router.attach_link(std::string(kP2p), p2p), "point-to-point child mounted");
            check(g.write(path_t("/net/tcp/x:acl"), make_value(acl)).has_value(),
                  ":acl written on the point-to-point connection vertex");
        }
        bus.arrive("p0");
        bus.arrive("p1");
    }
    ~node_t() {
        (void)router.remove_child(kBus);
        (void)router.remove_child(kP2p);
    }

    /** @brief The PAIR naming bus session @p peer's anchor. */
    path_pair_t anchor(std::string_view peer) const {
        const std::optional<vertex_handle_t> a =
            g.find_session_anchor(fwd_router_t::session_anchor_id(kBus, peer));
        const auto slot = a ? g.vertex_slot(*a) : std::nullopt;
        check(slot.has_value(), "the session anchor has a slot");
        return slot.value_or(path_pair_t{});
    }
    /** @brief The PAIR naming the point-to-point mount's connection vertex. */
    path_pair_t p2p_vertex() const {
        const std::optional<vertex_handle_t> v = g.find(path_t("/net/tcp/x").key());
        const auto slot = v ? g.vertex_slot(*v) : std::nullopt;
        check(slot.has_value(), "the point-to-point connection vertex has a slot");
        return slot.value_or(path_pair_t{});
    }
    /** @brief Does session @p from's WRITE at @p dst add one frame to @p seen()? */
    template <class Seen>
    bool lands(std::string_view from, std::span<const std::byte> dst, Seen&& seen) {
        return lands_frame(from, b_write(dst), seen);
    }
    /** @brief Does session @p from's @p frame add one frame to @p seen()? */
    template <class Seen>
    bool lands_frame(std::string_view from, std::span<const std::byte> frame, Seen&& seen) {
        const std::size_t before = seen();
        bus.inject(from, frame);
        return seen() > before;
    }
};

/** @brief 1 + 3: the one denied `:acl` refuses every spelling of the crossing, and the
 *         identical frame from an allowed caller lands — an allowed PAIR forwards. */
void one_acl_every_spelling() {
    std::printf("one :acl at the mount decides the NAME, PAIR-hop and PAIR-anchor spellings:\n");
    node_t n;
    const auto at_p0 = [&] { return n.bus.delivered("p0"); };
    const auto at_p1 = [&] { return n.bus.delivered("p1"); };
    const auto at_p2p = [&] { return n.p2p.n; };

    check(!n.lands("p1", tr::testing::b_path({"net", "srv", "bus", "p0"}), at_p0),
          "NAME, bus mount: p1's WRITE into p0's session is refused");
    check(n.lands("p0", tr::testing::b_path({"net", "srv", "bus", "p1"}), at_p1),
          "NAME, bus mount: p0's WRITE into p1's session lands (the control)");
    check(!n.lands("p1", tr::testing::b_path({"net", "tcp", "x", "foo"}), at_p2p),
          "NAME, point-to-point mount: p1's WRITE through it is refused");
    check(n.lands("p0", tr::testing::b_path({"net", "tcp", "x", "foo"}), at_p2p),
          "NAME, point-to-point mount: p0's WRITE through it lands (the control)");

    check(!n.lands("p1", b_pair_path(n.p2p_vertex(), {"foo"}), at_p2p),
          "PAIR hop: p1's WRITE through the point-to-point connection vertex is refused");
    check(n.lands("p0", b_pair_path(n.p2p_vertex(), {"foo"}), at_p2p),
          "PAIR hop: p0's WRITE through it forwards (the control)");

    check(!n.lands("p1", b_pair_path(n.anchor("p0")), at_p0),
          "PAIR anchor: p1's WRITE into p0's session is refused at the mount");
    check(n.lands("p0", b_pair_path(n.anchor("p1")), at_p1),
          "PAIR anchor: p0's WRITE into p1's session forwards (the control)");
}

/** @brief 2: a link cannot be registered without its connection vertex, so no spelling of
 *         the hop reaches it (#1940). */
void vertexless_mount_refused() {
    std::printf("a mount with no connection vertex is refused, and nothing crosses it:\n");
    // Not enforcing, so every refusal below is the registration's, never an ACL's.
    node_t n(false, false);
    const auto at_p2p = [&] { return n.p2p.n; };
    const bytes_t name_dst = tr::testing::b_path({"net", "tcp", "x", "foo"});
    check(!n.router.add_child(std::string(kP2p), n.p2p),
          "add_child refuses a mount whose connection vertex does not exist");
    check(!n.g.find(path_t("/net/tcp/x").key()).has_value(), "and registers no vertex");
    check(!n.lands("p0", name_dst, at_p2p), "the NAME hop has no link to cross");
    (void)n.g.register_vertex(path_t("/net/tcp/x"), role_t::STORED_VALUE);
    check(n.router.add_child(std::string(kP2p), n.p2p),
          "with the vertex in place the same add_child succeeds (the control)");
    check(n.lands("p0", name_dst, at_p2p), "and the NAME hop crosses it");
    check(n.lands("p0", b_pair_path(n.p2p_vertex(), {"foo"}), at_p2p), "and so does the PAIR hop");
    // A re-add after the vertex retires is refused the same way: the door went with it. The
    // removal restamped the vertex (RFC-0029 §8.2, #3569), so a handle from before it names
    // nothing; the vertex is found again by its path.
    (void)n.router.remove_child(kP2p);
    const std::optional<vertex_handle_t> v = n.g.find(path_t("/net/tcp/x").key());
    check(v && n.g.retire(*v).has_value(), "the connection vertex retires");
    check(!n.router.add_child(std::string(kP2p), n.p2p),
          "a re-add with the connection vertex retired is refused too");
    check(!n.lands("p0", name_dst, at_p2p), "and nothing crosses the removed mount");
}

/** @brief An opcode with no nameable right: both spellings of one hop get ONE answer. */
void rightless_op_one_answer() {
    std::printf("an opcode with no nameable right gets one answer from both spellings:\n");
    // Masked opcode 62: defined by no build, so `fwd_op_right` names no right for it.
    constexpr std::uint8_t kUnnamedOp = 62;
    const auto crosses = [kUnnamedOp](bool enforce, bool pair) {
        node_t n(enforce);
        const bytes_t dst = pair ? b_pair_path(n.p2p_vertex(), {"foo"})
                                 : tr::testing::b_path({"net", "tcp", "x", "foo"});
        const bytes_t frame =
            tr::testing::b_fwd_raw_op(kUnnamedOp, dst, tr::testing::b_path({}), {}, b_value_u8(1));
        return n.lands_frame("p0", frame, [&] { return n.p2p.n; });
    };
    check(crosses(false, false), "not enforcing: the NAME hop forwards it");
    check(crosses(false, true), "not enforcing: the PAIR hop forwards it too");
    check(!crosses(true, false), "enforcing: the NAME hop refuses it");
    check(!crosses(true, true), "enforcing: the PAIR hop refuses it too");
}

/** @brief A `:subscribers[]` append on `/x` from a bus session, its return route `ret`. */
bytes_t b_subscribe_x() {
    bytes_t field_body;
    tr::wire::emit_name(field_body, "subscribers");
    const std::byte mode[1] = {std::byte{1}};  // index_mode ELEMENT (append)
    tr::wire::emit_tlv(field_body, type_t::VALUE, opt_t{}, mode);
    bytes_t field;
    tr::wire::emit_tlv(field, type_t::FIELD, opt_t{.pl = true}, field_body);
    bytes_t sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, {});
    return tr::testing::b_fwd(fwd_op_t::WRITE, tr::testing::b_path({"x"}),
                              tr::testing::b_path({"ret"}), field, sub);
}

/** @brief READ on a connection vertex receives over it; WRITE there forwards through it. */
void read_receives_write_forwards() {
    std::printf("READ on a connection vertex receives over it, WRITE forwards through it:\n");
    node_t n;
    n.bus.arrive("p2");
    const auto read = static_cast<std::uint32_t>(acl_right_t::READ);
    const auto write = static_cast<std::uint32_t>(acl_right_t::WRITE);
    const tr::graph::ace_t door[2] = {allow("p0", read), allow("p1", write)};
    check(n.g.write(path_t("/net/srv/bus:acl"),
                    make_value(tr::graph::encode_acl(std::span<const tr::graph::ace_t>(door, 2))))
              .has_value(),
          "the bus connection vertex grants p0 READ and p1 WRITE, and p2 nothing");
    const vertex_handle_t x = n.g.register_vertex(path_t("/x"), role_t::STORED_VALUE);
    const tr::graph::ace_t source[3] = {allow("p0", read), allow("p1", read), allow("p2", read)};
    check(n.g.write(path_t("/x:acl"),
                    make_value(tr::graph::encode_acl(std::span<const tr::graph::ace_t>(source, 3))))
              .has_value(),
          "/x grants READ to every session");

    for (const char* peer : {"p0", "p1", "p2"}) n.bus.inject(peer, b_subscribe_x());
    const auto received = [&](std::string_view peer) {
        const std::size_t before = n.bus.delivered(peer);
        (void)n.g.write(x, make_value(b_value_u8(7)));
        return n.bus.delivered(peer) > before;
    };
    check(received("p0"), "p0, READ on the source and on the connection vertex, receives");
    check(!received("p1"), "p1, WRITE alone on the connection vertex, receives nothing");
    check(!received("p2"), "p2, with neither right, receives nothing");

    const auto at_p1 = [&] { return n.bus.delivered("p1"); };
    const auto at_p0 = [&] { return n.bus.delivered("p0"); };
    check(!n.lands("p0", tr::testing::b_path({"net", "srv", "bus", "p1"}), at_p1),
          "p0's WRITE through the connection vertex it receives over is refused");
    check(!n.lands("p2", tr::testing::b_path({"net", "srv", "bus", "p1"}), at_p1),
          "p2's WRITE through it is refused too");
    check(n.lands("p1", tr::testing::b_path({"net", "srv", "bus", "p0"}), at_p0),
          "p1's WRITE through it forwards (the control)");
}

}  // namespace

int main() {
    if constexpr (!tr::net::kBusLinks)
        return tr::testing::skipped("pair_hop_acl",
                                    "this build closed the ADR-0044 bus module out "
                                    "(kBusLinks = false); no session anchor exists to name");
    one_acl_every_spelling();
    vertexless_mount_refused();
    rightless_op_one_answer();
    read_receives_write_forwards();
    return tr::testing::summary("pair_hop_acl");
}
