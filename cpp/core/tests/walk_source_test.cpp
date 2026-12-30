/**
 * @file
 * @brief A subtree walk's tables draw from the receiving link's source (#2872).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The composed read and the `:children[]` listing build tables whose size a peer chooses: the
 * collect stack, the node table and the reply chain. Receiver pays, so when a peer's request
 * drives the walk those tables come from the source of the link it arrived on, passed in as
 * `walk`; a local read passes none and draws the graph's table source.
 *
 * Every arm uses two counting sources: the graph's own table source and the walk's. A walk
 * given a source must draw from it and leave the graph's alone; a refusing walk source answers
 * `BACKPRESSURE`, with no fallback to the graph's. Each "draws the walk source" check is the
 * positive instrument: without the change the walk source is never consulted and it reddens.
 * The last arm drives the same read through `op_resolver_t` with the source carried on
 * `inbound_ref_t`, the way the router passes the receiving link's.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/tlv_view.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree: decodes the reply

namespace {

using tr::graph::field_path_t;
using tr::graph::field_step_t;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::op_resolver_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::testing::check;

/** @brief A block source over the process heap that counts its draws and can refuse them. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    explicit counting_source_t(const char* name) noexcept : block_source_t(name) {}

    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (refuse || serve == 0) {
            ++refusals;
            return nullptr;
        }
        if (serve > 0) --serve;
        ++draws;
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        tr::mem::heap_source().release(p, bytes, align);
    }

    bool refuse = false;      /**< @brief Refuse every draw while set. */
    long serve = -1;          /**< @brief Draws left before refusing; negative: no limit. */
    std::size_t draws = 0;    /**< @brief Draws served. */
    std::size_t refusals = 0; /**< @brief Draws refused. */
};

/** @brief `/w` with children `/w/a`, `/w/b` and grandchild `/w/a/x`, each holding a value. */
vertex_handle_t build(graph_t& g) {
    const vertex_handle_t root = g.register_vertex(path_t("/w"), role_t::STORED_VALUE);
    for (const char* p : {"/w/a", "/w/b", "/w/a/x"})
        (void)g.write(g.register_vertex(path_t(p), role_t::STORED_VALUE),
                      tr::testing::make_value({0x11}));
    (void)g.write(root, tr::testing::make_value({0x22}));
    return root;
}

/** @brief The `:children[]` field. */
field_path_t children_field() {
    field_path_t f;
    (void)f.steps.push_back(field_step_t{.name = "children", .indexed = true, .append = true});
    return f;
}

/**
 * @brief What one read draws: from the graph's own source, and from the walk source.
 *
 * The graph's source also backs its value backend, which the folded headers and the composed
 * value block draw from: payload, not walk tables, and out of scope here. So the checks compare
 * a read given a walk source against the same read without one: the tables move, exactly.
 */
struct split_t {
    std::size_t graph = 0; /**< @brief Draws from the graph's source. */
    std::size_t walk = 0;  /**< @brief Draws from the walk source. */
};

/** @brief Run @p read once and count its draws from @p tables and @p link. */
template <class Read>
split_t measure(counting_source_t& tables, counting_source_t& link, Read read) {
    const std::size_t g0 = tables.draws;
    const std::size_t w0 = link.draws;
    check(read(), "  (the read succeeds)");
    return {.graph = tables.draws - g0, .walk = link.draws - w0};
}

/** @brief The composed read and the `:children[]` listing, each with and without a source. */
void test_walks_draw_the_given_source() {
    std::printf("a walk given a source draws its tables from it, not from the graph's:\n");
    counting_source_t tables("test_graph_tables");
    graph_t g(tables);
    const vertex_handle_t root = build(g);
    counting_source_t link("test_link");

    const split_t local =
        measure(tables, link, [&] { return g.read_subtree_folded(root).has_value(); });
    const split_t peer =
        measure(tables, link, [&] { return g.read_subtree_folded(root, {}, &link).has_value(); });
    check(local.walk == 0 && peer.walk > 0, "  the composed read draws the walk source");
    check(peer.graph + peer.walk == local.graph,
          "  exactly the draws a local read takes from the graph's source move to it");

    const split_t local_list =
        measure(tables, link, [&] { return g.read(root, children_field()).has_value(); });
    const split_t peer_list = measure(
        tables, link, [&] { return g.read(root, children_field(), {}, &link).has_value(); });
    check(local_list.walk == 0 && peer_list.walk > 0,
          "  the :children[] listing draws the walk source through the field read");
    check(peer_list.graph + peer_list.walk == local_list.graph,
          "  exactly the draws a local listing takes from the graph's source move to it");

    const split_t value_read =
        measure(tables, link, [&] { return g.read(root, {}, &link).has_value(); });
    check(value_read.walk == peer.walk && value_read.graph == peer.graph,
          "  the value read of a branch reaches the composed read with the same source");
}

/** @brief A refusing walk source answers BACKPRESSURE, with no fallback to the graph's. */
void test_refused_walk_answers_backpressure() {
    std::printf("a refusing walk source answers BACKPRESSURE, with no fallback:\n");
    counting_source_t tables("test_graph_tables");
    graph_t g(tables);
    const vertex_handle_t root = build(g);
    counting_source_t link("test_link");
    link.refuse = true;

    // The collect stack is the composed read's first draw, so a refused walk source stops it
    // before anything else is drawn: a fallback would show here as a draw from the graph's.
    const std::size_t before = tables.draws;
    const auto composed = g.read_subtree_folded(root, {}, &link);
    check(!composed && composed.error() == status_t::BACKPRESSURE && link.refusals > 0,
          "  the composed read answers BACKPRESSURE");
    check(tables.draws == before, "  and draws nothing from the graph's source instead");
    const std::size_t refused = link.refusals;
    const auto listing = g.read_children_folded(root, &link);
    check(!listing && listing.error() == status_t::BACKPRESSURE && link.refusals > refused,
          "  the :children[] listing answers BACKPRESSURE");
    check(g.read_subtree_folded(root).has_value(), "  a local read still succeeds");
}

/**
 * @brief A walk refused at its LAST draw on the walk source, after its stack and node table
 *        were served: the reply chain's one reservation. Still BACKPRESSURE, and nothing moves
 *        to the graph's source to finish the walk.
 */
void test_refused_mid_walk() {
    std::printf("a walk refused at its last draw still answers BACKPRESSURE:\n");
    counting_source_t tables("test_graph_tables");
    graph_t g(tables);
    const vertex_handle_t root = build(g);
    counting_source_t link("test_link");
    const split_t whole =
        measure(tables, link, [&] { return g.read_subtree_folded(root, {}, &link).has_value(); });
    check(whole.walk > 1, "  (setup: the walk draws its source more than once)");

    link.serve = static_cast<long>(whole.walk) - 1;
    const std::size_t g0 = tables.draws;
    const std::size_t w0 = link.draws;
    const auto r = g.read_subtree_folded(root, {}, &link);
    check(!r && r.error() == status_t::BACKPRESSURE && link.refusals == 1 &&
              link.draws - w0 == whole.walk - 1,
          "  every draw but the last was served, and the walk answers BACKPRESSURE");
    check(tables.draws - g0 <= whole.graph,
          "  and the graph's source took no more than an unrefused walk would");
}

/** @brief The registered u16 error code of `STATUS{ ERROR{ VALUE u16 } }`, 0 on a mismatch. */
std::uint16_t status_code(const tr::wire::tlv_t& status) {
    if (status.type != tr::wire::type_t::STATUS || status.children.size() != 1) return 0;
    const tr::wire::tlv_t& err = status.children[0];
    if (err.children.empty() || err.children[0].payload.size() != 2) return 0;
    return tr::detail::load_le<std::uint16_t>(err.children[0].payload);
}

/** @brief Through the resolver: the source rides on `inbound_ref_t`, as the router sets it. */
void test_resolver_passes_the_inbound_source() {
    std::printf("the resolver hands the walk the inbound link's source:\n");
    counting_source_t tables("test_graph_tables");
    graph_t g(tables);
    (void)build(g);
    op_resolver_t resolver(g);
    counting_source_t link("test_link");
    const std::vector<std::string_view> dst{"w"};
    const std::vector<std::string_view> src{"reply-ep"};
    const auto fwd =
        tr::testing::b_fwd(fwd_op_t::READ, tr::testing::b_path(dst), tr::testing::b_path(src));
    const auto arena = tr::wire::decode_into(fwd, tr::mem::heap_source());
    check(arena.has_value(), "  (setup: the READ decodes)");
    if (!arena) return;
    const tr::graph::inbound_ref_t inbound{"peer", {}, nullptr, nullptr, &link};

    const split_t local =
        measure(tables, link, [&] { return resolver.resolve(*arena, "peer").has_value(); });
    const split_t peer =
        measure(tables, link, [&] { return resolver.resolve(*arena, inbound).has_value(); });
    check(local.walk == 0 && peer.walk > 0,
          "  a peer's composed read draws the inbound link's source");
    check(peer.graph + peer.walk == local.graph,
          "  exactly the walk's draws move off the graph's source");

    link.refuse = true;
    const auto reply = resolver.resolve(*arena, inbound);
    check(reply.has_value(), "  a refused walk is answered");
    if (!reply) return;
    const tr::view::view_t flat = reply->flatten();
    const auto dec = tr::wire::decode(flat.bytes());
    check(dec && dec->children.size() > 4 && status_code(dec->children[4]) == 0x0040,
          "  ... with STATUS tr::flow::backpressure");
}

/**
 * @brief A rope-tier field write lends its payload as a subrope of the delivery (#3297). Split
 *        across more links than a rope holds inline, that chain spills into the receiving
 *        link's own source, never the process-wide table source: the peer that fragmented the
 *        payload pays from its own link's budget.
 */
void test_split_field_write_draws_the_inbound_source() {
    std::printf("a rope-tier field write split across links spills into the inbound source:\n");
    counting_source_t tables("test_graph_tables");
    graph_t g(tables);
    const vertex_handle_t v = g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    std::vector<tr::graph::app_field_t> table;
    table.push_back(tr::graph::app_field_t{.name = "kp", .access = tr::graph::app_access_t::RW});
    check(g.set_policy(v, {.app_fields = std::move(table)}).has_value(),
          "  (setup: /dev declares :settings.app.kp)");
    op_resolver_t resolver(g);
    counting_source_t link("test_link");
    const tr::graph::inbound_ref_t inbound{"peer", {}, nullptr, nullptr, &link};

    std::vector<std::byte> names;
    for (const char* n : {"settings", "app", "kp"}) tr::wire::emit_name(names, n);
    std::vector<std::byte> selector;
    tr::wire::emit_tlv(selector, tr::wire::type_t::FIELD, tr::wire::opt_t{.pl = true}, names);
    std::vector<std::byte> payload;
    tr::wire::emit_tlv(payload, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::vector<std::byte>(48, std::byte{0x5A}));
    const std::vector<std::string_view> dst{"dev"};
    const std::vector<std::string_view> src{"reply-ep"};
    const auto fwd = tr::testing::b_fwd(fwd_op_t::WRITE, tr::testing::b_path(dst),
                                        tr::testing::b_path(src), selector, payload);
    const std::size_t at = fwd.size() - payload.size();  // the payload ends the frame

    // The frame over one segment, its payload cut into `pieces` links of equal length.
    const auto write_in = [&](std::size_t pieces) {
        const tr::view::view_t whole = tr::view::view_t::over(tr::view::borrow_const(fwd));
        tr::view::rope_t frame(tr::mem::heap_source());
        frame.append(whole.subview(0, at));
        const std::size_t step = payload.size() / pieces;
        for (std::size_t i = 0; i < pieces; ++i) {
            const std::size_t off = at + i * step;
            frame.append(whole.subview(off, i + 1 == pieces ? fwd.size() - off : step));
        }
        const auto view = tr::wire::tlv_view_t::over(std::move(frame));
        const std::size_t w0 = link.draws;
        const bool ok = view.has_value() && resolver.resolve(*view, inbound).has_value();
        return ok ? link.draws - w0 : SIZE_MAX;
    };
    // The walk's copy of the frame and every subrope it carves draw from the inbound source
    // too, so the two-link payload is the yardstick: the four-link one draws more, there.
    const std::size_t two = write_in(2);
    const std::size_t four = write_in(4);
    check(two != SIZE_MAX && four != SIZE_MAX, "  (both writes resolve)");
    check(four > two, "  a payload in four links spills its chain into the inbound source");
    const auto kp = g.read(v, [] {
        field_path_t f;
        for (const char* n : {"settings", "app", "kp"})
            (void)f.steps.push_back(field_step_t{.name = n});
        return f;
    }());
    check(kp && std::ranges::equal((*kp)->only().bytes(), payload),
          "  and the field stores the payload whole");
}

}  // namespace

int main() {
    test_walks_draw_the_given_source();
    test_refused_walk_answers_backpressure();
    test_refused_mid_walk();
    test_resolver_passes_the_inbound_source();
    test_split_field_write_draws_the_inbound_source();
    return tr::testing::summary("walk_source");
}
