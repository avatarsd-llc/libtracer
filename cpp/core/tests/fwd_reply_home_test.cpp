/**
 * @file
 * @brief #2042 — the reply to a forwarded write reaches the originator behind node 0's link.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Nodes 0..H in a line, every link a connection vertex made by `transport_vertex_t` (the
 * `dn`/`up` modules), and an `app` link on node 0 that the originator injects through. Node H
 * holds `/sink`.
 *
 * The originator sends `FWD{WRITE, dst, src = /reply-ep, VALUE}`. Every hop grows the
 * non-empty `src` by its NAME run, so node H answers with a reply write (RFC-0030 §8.3) whose
 * `dst` is that grown route; it walks home hop by hop like any write, and at node 0 it
 * egresses over the `app` link with `dst = /reply-ep`. Its `PATH_REF_REVERSE` child starts as
 * node H's PAIR for `/sink` and every relay prepends its PAIR for the link the reply arrived on
 * (§8.4 rule 2), so the child the originator reads is exactly the PAIR chain that addresses the
 * sink from node 0. Asserted for H = 1 and 3, for both spellings of the request (a PAIR chain
 * and the canonical NAME runs).
 *
 * An EMPTY `src` is the no-reply marker: no hop grows it (§8.5), the write is still applied,
 * and nothing is answered on any link. (#2042's case, an empty seed grown into a reply route
 * that names node 0's mount exactly, can no longer arise.) The control: a REQUEST naming a
 * mount exactly still terminates at the connection vertex.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/common/transport_vertex.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "pair_body.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::net::transport_vertex_t;
using tr::testing::check;
using tr::testing::check_quiet;
using tr::wire::opt_t;
using tr::wire::type_t;

constexpr std::size_t kMaxNodes = 4;

/** @brief In-process link end: `send` counts the frame, keeps it, and hands it to the peer. */
struct wire_link_t : transport_t {
    wire_link_t* peer = nullptr;
    std::size_t frames = 0;
    std::vector<std::byte> last;
    void inject(std::span<const std::byte> f) { rx_.deliver_borrowed(f); }
    void send(std::span<const std::byte> f) override {
        ++frames;
        last.assign(f.begin(), f.end());
        if (peer != nullptr) peer->inject(last);
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte> flat;
        for (const auto& s : iov) flat.insert(flat.end(), s.begin(), s.end());
        send(std::span<const std::byte>(flat));
    }
};

/** @brief One node: a graph, its router, and the connection vertices over them. */
struct node_t {
    graph_t g;
    fwd_router_t r{g, tr::net::boot_epoch_t{1}};
    transport_vertex_t net{g, r};
};

[[nodiscard]] std::vector<std::byte> path_tlv(const std::vector<std::string>& segs) {
    std::vector<std::byte> body;
    for (const std::string& s : segs) (void)tr::wire::emit_path_segment(body, s);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/** @brief Nodes 0..hops wired in a line through `transport_vertex_t`, `/sink` at the far end. */
struct chain_t {
    std::size_t hops;
    std::vector<std::unique_ptr<node_t>> nodes;
    std::array<wire_link_t, kMaxNodes> down{};
    std::array<wire_link_t, kMaxNodes> up{};
    wire_link_t origin;  // node 0's `app` link; its far end is the originator (no peer here)
    std::size_t delivered = 0;

    static void count(void* ctx, const tr::graph::value_t&) { ++*static_cast<std::size_t*>(ctx); }

    explicit chain_t(std::size_t h) : hops(h) {
        for (std::size_t i = 0; i <= hops; ++i) nodes.push_back(std::make_unique<node_t>());
        const auto bind = [&](std::size_t i, const char* mod, const std::string& name,
                              transport_t& link) {
            node_t& n = *nodes[i];
            n.net.provide_link(mod, name, link);
            (void)n.net.register_module(mod, mod, tr::net::conn_role_t::DIAL);
            const auto st = n.g.write(path_t(std::string("/net/") + mod + "/conn"),
                                      tr::net::conn_spec_t(name).view());
            check_quiet(st.has_value(), "connection vertex created");
        };
        for (std::size_t i = 0; i < hops; ++i) {
            down[i].peer = &up[i + 1];
            up[i + 1].peer = &down[i];
            bind(i, "dn", "n" + std::to_string(i + 1), down[i]);
            bind(i + 1, "up", "n" + std::to_string(i), up[i + 1]);
        }
        bind(0, "app", "o", origin);
        (void)nodes[hops]->g.register_vertex(*path_t::parse("/sink"), role_t::STREAM);
        (void)nodes[hops]->g.subscribe(*path_t::parse("/sink"), &chain_t::count, &delivered);
    }

    /** @brief `dst` as a PAIR chain: node i's `/net/dn/n<i+1>` slot, then the sink's. */
    [[nodiscard]] std::vector<std::byte> pair_dst() {
        std::vector<std::byte> body;
        const auto slot_of = [&](std::size_t i, const std::string& p) {
            graph_t& g = nodes[i]->g;
            const auto v = g.find(path_t(p).key());
            const auto slot = v ? g.vertex_slot(*v) : std::nullopt;
            check_quiet(slot.has_value(), "vertex slot found");
            if (slot) tr::testing::emit_path_pair(body, *slot);
        };
        for (std::size_t i = 0; i < hops; ++i) slot_of(i, "/net/dn/n" + std::to_string(i + 1));
        slot_of(hops, "/sink");
        std::vector<std::byte> out;
        tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
        return out;
    }

    /** @brief The same route spelled canonically: `net/dn/n<i+1>` per hop, then `sink`. */
    [[nodiscard]] std::vector<std::byte> name_dst() const {
        std::vector<std::string> segs;
        for (std::size_t i = 0; i < hops; ++i) {
            segs.push_back("net");
            segs.push_back("dn");
            segs.push_back("n" + std::to_string(i + 1));
        }
        segs.push_back("sink");
        return path_tlv(segs);
    }
};

void forwarded_write_reply_reaches_origin(std::size_t hops, bool pair) {
    std::printf("H=%zu, %s-spelled dst, src /reply-ep:\n", hops, pair ? "PAIR" : "NAME");
    chain_t ch(hops);
    const std::vector<std::byte> body(64, std::byte{0xAB});
    std::vector<std::byte> value;
    tr::wire::emit_tlv(value, type_t::VALUE, opt_t{}, body);
    const auto frame = tr::testing::b_fwd(fwd_op_t::WRITE, pair ? ch.pair_dst() : ch.name_dst(),
                                          path_tlv({"reply-ep"}), {}, value);
    ch.origin.inject(frame);
    check(ch.delivered == 1, "  the sink receives the write once");
    for (std::size_t i = 1; i <= hops; ++i)
        check(ch.up[i].frames == 1, "  one reply frame on every up link");
    check(ch.origin.frames == 1, "  the originator's link receives the reply");
    const auto rep = tr::testing::read_reply(ch.origin.last);
    // A `PATH` TLV this short has a 4-byte header: its body is what the reply's `dst` carries.
    const std::vector<std::byte> ep = path_tlv({"reply-ep"});
    check(rep.ok && std::ranges::equal(rep.dst, std::span(ep).subspan(4)),
          "  ... a reply write addressed to /reply-ep");
    check(rep.result() && rep.payload_type == type_t::STATUS && rep.payload_body.empty(),
          "  ... acknowledging the write with the empty STATUS");
    const std::vector<std::byte> chain = ch.pair_dst();
    check(std::ranges::equal(rep.reverse, std::span(chain).subspan(4)),
          "  ... its reverse child: every hop's PAIR for the arrival link, then the sink's");
}

void unacknowledged_write_answers_nothing(std::size_t hops) {
    std::printf("H=%zu, empty src: applied, never answered:\n", hops);
    chain_t ch(hops);
    std::vector<std::byte> value;
    tr::wire::emit_tlv(value, type_t::VALUE, opt_t{}, std::vector<std::byte>(4, std::byte{1}));
    ch.origin.inject(tr::testing::b_fwd(fwd_op_t::WRITE, ch.name_dst(), path_tlv({}), {}, value));
    check(ch.delivered == 1, "  the sink receives the write once");
    for (std::size_t i = 1; i <= hops; ++i)
        check(ch.up[i].frames == 0, "  no frame on any up link");
    check(ch.origin.frames == 0, "  and nothing reaches the originator");
    const auto seen = tr::wire::decode(ch.down[hops - 1].last);
    check(seen && seen->children.size() > 2 && seen->children[2].type == type_t::PATH &&
              seen->children[2].payload.empty(),
          "  the src arrived at the terminus still EMPTY");
}

void request_naming_a_mount_exactly_still_terminates() {
    std::printf("control: a REQUEST naming a mount exactly addresses its connection vertex\n");
    chain_t ch(1);
    ch.origin.inject(
        tr::testing::b_fwd(fwd_op_t::READ, path_tlv({"net", "dn", "n1"}), path_tlv({"reply-ep"})));
    check(ch.down[0].frames == 0, "  nothing egresses over the named link");
    check(ch.origin.frames == 1, "  the terminus answers the originator");
}

}  // namespace

int main() {
    std::printf("A forwarded write's reply reaches the originator\n\n");
    for (const std::size_t h : {std::size_t{1}, std::size_t{3}}) {
        for (const bool pair : {true, false}) forwarded_write_reply_reaches_origin(h, pair);
        unacknowledged_write_answers_nothing(h);
    }
    request_naming_a_mount_exactly_still_terminates();
    return tr::testing::summary("fwd_reply_home");
}
