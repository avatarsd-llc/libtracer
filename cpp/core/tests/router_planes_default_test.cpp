/**
 * @file
 * @brief A router's unset planes take its graph's net plane (#3486): on a graph built over an
 *        injected root, `fwd_router_t r(g, tr::net::boot_epoch_t{1})` draws every router allocation
 * from that root.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Two nodes, each a graph over its own counting root, each with a router given NO planes, joined
 * by an in-process link. The test pins:
 *
 * 1. every plane the router resolved is the root (`link_src`, `rx`) or the graph's backend over
 *    it (`flat`, `egress`), so no router draw can land anywhere else;
 * 2. the root sees router draws: attaching a link, binding a remote subscription, delivering
 *    a write across the link and taking an originated READ's reply each add draws, so (1) is
 *    not vacuous. The reply arm covers the borrowed-span reply copy, which drew from the
 *    process heap until it took `flat`;
 * 3. the complement: no block source but the roots reaches the platform heap while both nodes
 *    live (after one warm-up store, which pays a hazard_slot_t build's process-wide hazard node
 *    class its first slab: a graph draw, by design). Every library source that ends on the heap
 * draws through the NOTHROW `operator new` (the heap source, the slab pools' growth), which this
 * binary counts; the roots draw through the throwing form, so a nothrow count of zero says every
 * draw was a root's. On a build whose net pool keeps a census, it also holds no more bytes than
 * before;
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
#include <atomic>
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

/** @brief Global nothrow `operator new` calls: every heap-ending source's draws. */
std::atomic<std::size_t> g_nothrow_news{0};

/** @brief Counted, then the throwing form, so the default `operator delete` matches it. */
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    g_nothrow_news.fetch_add(1, std::memory_order_relaxed);
    try {
        return ::operator new(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

/** @brief The aligned twin of the form above. */
void* operator new(std::size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    g_nothrow_news.fetch_add(1, std::memory_order_relaxed);
    try {
        return ::operator new(size, align);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

namespace {

using tr::graph::graph_t, tr::graph::path_t, tr::graph::role_t;
using tr::testing::check;

/** @brief A heap-backed root that counts every block it serves and every one it gets back.
 *         It draws through the THROWING `operator new`, so the nothrow count stays the other
 *         sources' alone. */
class counting_root_t final : public tr::mem::block_source_t {
   public:
    explicit counting_root_t(const char* name) noexcept : block_source_t(name) {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        void* p = nullptr;
        try {
            p = ::operator new(bytes, std::align_val_t{align});
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
        ++draws;
        ++out;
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
    // Every path is parsed before the window: a path literal's block is the process table
    // source's, not a router draw.
    const path_t sensor("/sensor/temp"), mirror_path("/mirror/temp"), remote("/b/mirror/temp");
    // One value store before the window. On a hazard_slot_t build the first store takes a node
    // from the process-wide hazard node class, which cuts its first slab from the platform
    // heap (#1782, ADR-0083 D8): a graph draw, not a router draw, so it is paid here.
    {
        counting_root_t warm("warm");
        graph_t g(warm);
        const auto v = g.register_vertex(sensor, role_t::STORED_VALUE);
        const auto val = tr::view::over_bytes(value_of(1), g.value_backend());
        check(val && g.write(v, *val), "the warm-up store lands");
    }
    const std::size_t net_before = net_pool_in_use();
    const std::size_t heap_before = g_nothrow_news.load();
    std::size_t heap_mark = heap_before;
    // Names the step a heap-ending draw happened in, so a failure says where.
    const auto heap_step = [&heap_mark](const char* step) {
        const std::size_t now = g_nothrow_news.load();
        std::printf("  %zu heap-ending draw(s) in %s\n", now - heap_mark, step);
        heap_mark = now;
    };
    {
        graph_t node_a(root_a), node_b(root_b);
        heap_step("the graphs");
        const auto temp = node_a.register_vertex(sensor, role_t::STORED_VALUE);
        const auto mirror = node_b.register_vertex(mirror_path, role_t::STORED_VALUE);
        tr::net::fwd_router_t router_a(node_a, tr::net::boot_epoch_t{1}),
            router_b(node_b, tr::net::boot_epoch_t{1});
        check_planes(router_a, node_a, root_a);
        check_planes(router_b, node_b, root_b);
        heap_step("the routers");

        wire_t a_to_b, b_to_a;
        a_to_b.peer = &b_to_a;
        // A link's own egress store is the link's memory, not the router's (receiver pays):
        // each end's goes in its node's root, so the complement below is about the router.
        a_to_b.set_egress_source(root_a);
        b_to_a.set_egress_source(root_b);
        b_to_a.peer = &a_to_b;
        std::size_t before = root_a.draws;
        check(router_a.attach_link("b", a_to_b) && router_b.attach_link("a", b_to_a),
              "both links attach");
        check(root_a.draws > before, "attaching a link draws router state from the root");
        heap_step("the attach");

        before = root_a.draws + root_b.draws;
        check(node_a.subscribe(sensor, remote).has_value(), "the remote subscription binds");
        check(root_a.draws + root_b.draws > before, "binding it draws from the roots");
        heap_step("the bind");

        before = root_b.draws;
        const auto v22 = tr::view::over_bytes(value_of(22), node_a.value_backend());
        check(v22 && node_a.write(temp, *v22), "node A writes");
        const auto seen = node_b.read(mirror);
        check(seen && (*seen)->only().bytes()[4] == std::byte{22}, "node B sees the write");
        check(root_b.draws > before, "the delivery draws from node B's root");
        heap_step("the delivery");

        // A READ through the door: B's reply comes back over the in-process link as a BORROWED
        // span, so router A copies it into an owned segment before the sink sees it.
        struct reply_t {
            int replies = 0;
        } got;
        tr::graph::pending_t slot(
            [](void* c, const tr::graph::pending_outcome_t& out) {
                if (!out.error) ++static_cast<reply_t*>(c)->replies;
            },
            &got);
        const auto remote_obj = node_a.make_path(remote.key());
        check(remote_obj.has_value(), "node A names B's vertex by a path object");
        before = root_a.draws;
        const auto sent = node_a.read(*remote_obj, slot);
        check(sent.has_value() && !sent->has_value(), "node A reads B's vertex through the door");
        check(got.replies == 1, "…and its reply arrives");
        check(root_a.draws > before, "the request and the reply copy draw from node A's root");
        heap_step("the READ");

        check(g_nothrow_news.load() == heap_before,
              "no source but the roots reached the platform heap while both nodes lived");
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
        tr::net::fwd_router_t r(g, tr::net::boot_epoch_t{1}, {.link_src = &links});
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
