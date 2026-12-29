/**
 * @file
 * @brief A router's unset planes take its graph's net plane (#3486): on a graph built over an
 *        injected root, `fwd_router_t r(g)` draws every router allocation from that root.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Two nodes, each a graph over its own counting root, each with a router given NO planes, joined
 * by an in-process link. The test pins:
 *
 * 1. every plane the router resolved is the root (`link_src`, `rx`) or the graph's backend over
 *    it (`flat`, `egress`), so no router draw can land anywhere else;
 * 2. the root sees router draws: attaching a link, binding a remote subscription and delivering
 *    a write across the link each add draws, so (1) is not vacuous;
 * 3. on a build whose net pool keeps a census, the process net pool holds no more bytes while
 *    both routers are live than before they were built;
 * 4. both roots balance to zero once the nodes are gone;
 * 5. an explicitly injected plane is still the router's: the default only fills null members.
 *
 * @section ablation What goes RED if the fix is reverted
 *
 * Default the planes back to `mem::net_source()` / `mem::net_backend()` and (1) fails on every
 * plane, (2) fails at the attach (the registry and receive context leave the root) and (3)
 * fails on a slab-pool build.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <new>
#include <span>

#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/transport.hpp"
#include "test_support.hpp"

namespace {

using tr::graph::graph_t, tr::graph::path_t, tr::graph::role_t;
using tr::testing::check;

/** @brief A heap-backed root that counts every block it serves and every one it gets back. */
class counting_root_t final : public tr::mem::block_source_t {
   public:
    explicit counting_root_t(const char* name) noexcept : block_source_t(name) {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        void* const p = ::operator new(bytes, std::align_val_t{align}, std::nothrow);
        if (p != nullptr) {
            ++draws;
            ++out;
        }
        return p;
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        --out;
        ::operator delete(p, bytes, std::align_val_t{align});
    }
    std::size_t draws = 0; /**< @brief Blocks served in all. */
    long out = 0;          /**< @brief Blocks served and not yet returned. */
};

/** @brief A VALUE TLV holding the u32 @p v. */
constexpr std::array<std::byte, 8> value_of(std::uint8_t v) {
    return {std::byte{0x01}, std::byte{0}, std::byte{4}, std::byte{0},
            std::byte{v},    std::byte{0}, std::byte{0}, std::byte{0}};
}

/** @brief An in-process link: what one end sends, the other receives on the caller's thread. */
class wire_t final : public tr::net::transport_t {
   public:
    using tr::net::transport_t::send;
    wire_t* peer = nullptr;
    void send(std::span<const std::byte> frame) override { peer->rx_.deliver_borrowed(frame); }
};

/** @brief Bytes the process net pool holds, where its root keeps a census (else 0). */
std::size_t net_pool_in_use() noexcept {
    if constexpr (tr::mem::kSlabPool) return tr::mem::net_source().stats().in_use;
    return 0;
}

/** @brief Check (1): every plane @p r resolved is @p root or @p g's backend over it. */
void check_planes(const tr::net::fwd_router_t& r, const graph_t& g,
                  const tr::mem::block_source_t& root) {
    check(&g.net_source() == &root, "the graph's net source is its injected root");
    check(&r.link_source() == &root, "link_src defaults to the graph's root");
    check(&r.rx_source() == &root, "rx defaults to the graph's root");
    check(&r.flatten_backend() == &g.net_backend(), "flat defaults to the graph's backend");
    check(&r.egress_backend() == &g.net_backend(), "egress defaults to the graph's backend");
    check(&g.net_backend() == &g.value_backend(),
          "…which on an injected root is the graph's own backend over that root");
}

void unset_planes_draw_from_the_root() {
    std::printf("unset planes draw from the graph's root\n");
    counting_root_t root_a("root-a"), root_b("root-b");
    const std::size_t net_before = net_pool_in_use();
    {
        graph_t node_a(root_a), node_b(root_b);
        const auto temp = node_a.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
        const auto mirror = node_b.register_vertex(path_t("/mirror/temp"), role_t::STORED_VALUE);
        tr::net::fwd_router_t router_a(node_a), router_b(node_b);
        check_planes(router_a, node_a, root_a);
        check_planes(router_b, node_b, root_b);

        wire_t a_to_b, b_to_a;
        a_to_b.peer = &b_to_a;
        b_to_a.peer = &a_to_b;
        std::size_t before = root_a.draws;
        check(router_a.attach_link("b", a_to_b) && router_b.attach_link("a", b_to_a),
              "both links attach");
        check(root_a.draws > before, "attaching a link draws router state from the root");

        before = root_a.draws + root_b.draws;
        check(router_a.subscribe_toward(path_t("/sensor/temp"), path_t("/b/mirror/temp")),
              "the remote subscription binds");
        check(root_a.draws + root_b.draws > before, "binding it draws from the roots");

        before = root_b.draws;
        const auto v22 = tr::view::over_bytes(value_of(22), node_a.value_backend());
        check(v22 && node_a.write(temp, *v22), "node A writes");
        const auto seen = node_b.read(mirror);
        check(seen && (*seen)->only().bytes()[4] == std::byte{22}, "node B sees the write");
        check(root_b.draws > before, "the delivery draws from node B's root");

        check(net_pool_in_use() <= net_before,
              "the process net pool holds nothing more while both routers are live");
    }
    check(root_a.out == 0 && root_b.out == 0, "both roots balance once the nodes are gone");
}

void an_injected_plane_stays() {
    std::printf("an injected plane is kept\n");
    counting_root_t root("root"), links("links");
    {
        graph_t g(root);
        tr::net::fwd_router_t r(g, {.link_src = &links});
        check(&r.link_source() == &links, "the injected link_src is the router's");
        check(&r.rx_source() == &root, "…and the planes left null still take the root");
    }
    check(root.out == 0 && links.out == 0, "both sources balance");
}

}  // namespace

int main() {
    unset_planes_draw_from_the_root();
    an_injected_plane_stays();
    return tr::testing::summary("router_planes_default");
}
