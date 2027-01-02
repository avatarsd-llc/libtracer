/**
 * @file
 * @brief A plane holding a CAN connection is torn down with no CAN thread anywhere (#3384).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A CAN link that read on a thread of its own could be inside a router frame when the plane
 * that owns it was destroyed. Under `reclaim_strict_t` the plane's destruction does not wait
 * for such a frame (that policy rules out a second thread), so the router freed the
 * receiver's context under the thread. Here the `can` factory is given the test's wait
 * module: the plane's CAN link reads only inside `run_once`, on the test's thread, and the
 * plane and its router are destroyed with frames still queued in the kernel, which no thread
 * can deliver. The sanitizer legs check that nothing touches freed memory.
 *
 * On a build without link threads (`%tr::net::kLinkThreads`, any build bound to
 * `reclaim_strict_t`), a SocketCAN link given no module, and a connection the factory builds
 * with none, are refused.
 *
 * Needs the kernel `vcan` module; ctest runs it through vcan_private_ns.sh, and it self-skips
 * where no vcan0 can be bound, as transport_can_vcan_test does.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "libtracer/can/transport_can.hpp"
#include "libtracer/common/conn_spec.hpp"
#include "libtracer/common/transport_vertex.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_poly_ptr.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/platform/router_release.hpp"
#include "libtracer/platform/wait.hpp"
#include "test_support.hpp"

namespace {

using tr::graph::path_t;
using tr::net::wait_module_t;
using tr::testing::check;

/** @brief Drive @p io on this thread until @p done holds. Each pass waits for a socket event
 *         and nothing else, so a step that never comes is caught by the test's ctest timeout,
 *         not by a clock of the test's own. */
template <class Done>
void pump(wait_module_t& io, Done done) {
    while (!done()) (void)io.run_once(wait_module_t::kWaitForever);
}

/** @brief What a @ref counted_link_t saw, held outside it so it can be read after it is gone. */
struct link_count_t {
    std::size_t delivered = 0; /**< @brief Frames its SocketCAN link handed up. */
    bool destroyed = false;    /**< @brief Its destructor ran, and its link with it. */
};

/** @brief A SocketCAN link on the test's module that counts what it hands up: the test's view
 *         of a plane-owned link, which the plane destroys at its own teardown. */
class counted_link_t final : public tr::net::can_link_t {
   public:
    /** @brief Wrap @p inner , counting into @p count . */
    counted_link_t(tr::mem::poly_ptr_t<tr::net::socketcan_link_t> inner, link_count_t& count)
        : inner_(std::move(inner)), count_(count) {}
    /** @brief Destroy the inner link (its detach from the module), then mark it. */
    ~counted_link_t() {
        inner_.reset();
        count_.destroyed = true;
    }
    counted_link_t(const counted_link_t&) = delete;
    counted_link_t& operator=(const counted_link_t&) = delete;

    void write_raw(const tr::net::can_frame_data_t& frame) override { inner_->write_raw(frame); }
    void on_receive(rx_fn_t rx) override {
        rx_ = std::move(rx);
        inner_->on_receive([this](const tr::net::can_frame_data_t& f) {
            ++count_.delivered;
            rx_(f);
        });
    }
    void start() override { inner_->start(); }
    /** @brief Whether the inner link opened. */
    [[nodiscard]] bool ok() const noexcept { return inner_->ok(); }

   private:
    tr::mem::poly_ptr_t<tr::net::socketcan_link_t> inner_;
    link_count_t& count_;
    rx_fn_t rx_;
};

/** @brief The `cancount` kind: node 3 on vcan0 over a @ref counted_link_t on @p io . */
tr::net::transport_factory_t counted_factory(wait_module_t& io, link_count_t& count) {
    return [&io, &count](
               const tr::net::conn_settings_t&, const tr::wire::tlv_node_t*,
               tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
        auto inner =
            tr::mem::make_poly<tr::net::socketcan_link_t>(src, "vcan0", std::size_t{0}, &io);
        if (!inner || !inner->ok()) return std::unexpected(tr::graph::status_t::TRANSPORT_DOWN);
        auto link = tr::mem::make_poly<counted_link_t>(src, std::move(inner), count);
        if (!link) return std::unexpected(tr::graph::status_t::BACKPRESSURE);
        auto t = tr::mem::make_poly<tr::net::can_transport_t>(
            src, tr::mem::poly_ptr_t<tr::net::can_link_t>(std::move(link)),
            tr::net::transport_can_config_t{0, 3, tr::net::can::can_frame_mode_t::CLASSIC, "c"});
        if (!t) return std::unexpected(tr::graph::status_t::BACKPRESSURE);
        return tr::net::transport_ptr_t(std::move(t));
    };
}

/** @brief A plane on @p g and @p router with the `can` kind, its factory given @p wait. */
std::unique_ptr<tr::net::transport_vertex_t> can_plane(tr::graph::graph_t& g,
                                                       tr::net::fwd_router_t& router,
                                                       wait_module_t* wait) {
    auto net = std::make_unique<tr::net::transport_vertex_t>(
        g, router, "/net", &tr::mem::net_backend(), tr::net::slim_net_t{});
    net->register_transport_type("can", tr::net::can_transport_factory(nullptr, nullptr, wait));
    check(net->register_module("can", "can", tr::net::conn_role_t::DIAL).has_value(),
          "the can module is declared");
    return net;
}

/** @brief Ask the plane on @p g for CAN connection `bus` as node 1 on vcan0. */
tr::graph::result_t<void> create_bus(tr::graph::graph_t& g) {
    tr::net::conn_spec_t spec("bus");
    spec.kind("can").text("ifname", "vcan0").u16("node", 1);
    return g.write(path_t("/net/can/conn"), spec.view());
}

/** @brief Whether connection `bus` of @p net has heard peer @p name. */
bool heard(const tr::net::transport_vertex_t& net, std::string_view name) {
    struct ask_t {
        std::string_view name;
        bool found = false;
    } ask{name};
    (void)net.with_link(
        "net/can/bus",
        [](void* c, tr::net::transport_t& link) {
            auto* const a = static_cast<ask_t*>(c);
            if (tr::net::bus_link_t* const bus = link.bus())
                bus->enumerate_peers(
                    [a](std::string_view p) { a->found = a->found || p == a->name; });
        },
        &ask);
    return ask.found;
}

/**
 * @brief The plane's CAN links read on the test's thread, and the plane and the router go with
 *        frames still queued for them: no thread is left that could deliver them.
 *
 * Connection `bus` is the `can` factory's own, given the module; `counted` is a SocketCAN link
 * on the same module that counts what it hands up. After the teardown the counted link is
 * destroyed and, with more frames sent and a bystander on the module holding them, it handed
 * up nothing more: checked on every leg, not only under a sanitizer.
 */
void teardown_with_frames_queued(wait_module_t& io) {
    link_count_t counted;
    tr::graph::graph_t g;
    auto router = std::make_unique<tr::platform::released_router_t>(g);
    auto net = can_plane(g, *router, &io);
    net->register_transport_type("cancount", counted_factory(io, counted));
    check(net->register_module("cc", "cancount", tr::net::conn_role_t::DIAL).has_value(),
          "the counted module is declared");
    check(create_bus(g).has_value(), "the plane makes a CAN connection on the module");
    tr::net::conn_spec_t spec("counted");
    spec.kind("cancount");
    check(g.write(path_t("/net/cc/conn"), spec.view()).has_value(),
          "the plane makes the counted CAN connection on the module");

    // The bystander: a bare link on the module that marks when it has read the barrier frame
    // the test puts on the bus last, and a bare link that writes it.
    constexpr std::uint32_t kBarrierId = 0x1ABCDEu;
    bool barrier_seen = false;
    auto watch = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0",
                                                               std::size_t{0}, &io);
    watch->on_receive([&barrier_seen](const tr::net::can_frame_data_t& f) {
        barrier_seen = barrier_seen || f.id == kBarrierId;
    });
    watch->start();
    auto barrier = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0",
                                                                 std::size_t{0}, &io);
    check(watch->ok() && barrier->ok(), "the bystander and the barrier links bound to vcan0");

    auto link = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0",
                                                              std::size_t{0}, &io);
    tr::net::can_transport_t peer(std::move(link),
                                  {0, 2, tr::net::can::can_frame_mode_t::CLASSIC, "peer"});
    const std::vector<std::byte> frame(20, std::byte{0x5A});
    peer.send(frame);
    pump(io, [&] { return heard(*net, "n2") && counted.delivered != 0; });
    check(heard(*net, "n2"), "the plane's CAN link read the peer on the test's thread");

    // Queued in the kernel for the plane's sockets, and never read by them: nothing drives the
    // module until the plane and the router are gone.
    peer.send(frame);
    peer.send(frame);
    net.reset();
    router.reset();
    check(counted.destroyed, "the plane's teardown destroyed its CAN link");
    const std::size_t before = counted.delivered;
    // Two more groups, then the barrier. vcan delivers in send order, so once the bystander has
    // read the barrier, every frame before it was on the bus; the passes that read them would
    // also have served the plane's sockets had they still been on the module, which under the
    // sanitizer legs is a read of freed memory.
    peer.send(frame);
    peer.send(frame);
    tr::net::can_frame_data_t mark;
    mark.id = kBarrierId;
    mark.fd = false;
    mark.len = 1;
    barrier->write_raw(mark);
    pump(io, [&] { return barrier_seen; });
    check(counted.delivered == before,
          "no frame reached the plane's link after its teardown: it left the module");
}

/** @brief On a build without link threads a SocketCAN link needs the node's module. */
void no_module_is_refused() {
    if constexpr (!tr::net::kLinkThreads) {
        auto link = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0");
        check(!link->ok(), "a SocketCAN link given no wait module is refused (ok() false)");
        tr::graph::graph_t g;
        tr::platform::released_router_t router(g);
        auto net = can_plane(g, router, nullptr);
        const tr::graph::result_t<void> made = create_bus(g);
        check(!made.has_value() && made.error() == tr::graph::status_t::TRANSPORT_DOWN,
              "a CAN connection whose factory has no wait module is refused, TRANSPORT_DOWN");
    }
}

}  // namespace

int main() {
    std::printf("can_plane_teardown (#3384):\n");
    wait_module_t io;
    check(io.ok(), "the test's wait module opened");
    auto probe = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0",
                                                               std::size_t{0}, &io);
    if (!probe->ok()) {
        std::printf("  [SKIP] vcan0 unavailable (no kernel CAN here)\n");
        return 0;
    }
    probe.reset();
    teardown_with_frames_queued(io);
    no_module_is_refused();
    return tr::testing::summary("can_plane_teardown");
}
