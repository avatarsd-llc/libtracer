/**
 * @file
 * @brief #2911: a terminus reply on a link that carries several sessions goes to the session
 *        that sent the request.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A flat TCP or WS listener carries every session under one routing identity. A request is a
 * request/response exchange, so its reply belongs to the session that asked, and the other
 * sessions on the same listener do not receive it. Over real loopback sockets:
 *
 * - **READ.** Two sessions on one listener; a READ from A is answered to A, and B receives
 *   nothing;
 * - **retired AWAIT (#1946).** A remote AWAIT (op 2) from A is refused at once with a reply
 *   write carrying `tr::schema::type_mismatch`, to A alone; it arms nothing, so a later write
 *   answers nobody;
 * - **UDP listener.** A reply is sent to the datagram source that sent the request, even when
 *   another source sent a datagram in between.
 *
 * Subscription pushes are not replies and keep their fan-out; they are covered elsewhere.
 */

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

#if defined(LIBTRACER_TEST_HAS_TCP)
#include "libtracer/tcp/transport_tcp.hpp"
#endif
#if defined(LIBTRACER_TEST_HAS_WS)
#include "libtracer/ws/transport_ws.hpp"
#endif
#if defined(LIBTRACER_TEST_HAS_UDP)
#include "libtracer/udp/transport_udp.hpp"
#include "own_thread_links.hpp"
#endif

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::b_fwd;
using tr::testing::b_path;
using tr::testing::check;
using tr::testing::make_value;

using namespace std::chrono_literals;

/** @brief Records every frame a client receives. */
struct frame_sink_t {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::vector<std::byte>> frames;

    /** @brief The receiver callable (bound by address via set_receiver(F&)). */
    void operator()(std::span<const std::byte> f) {
        {
            const std::lock_guard lock(m);
            frames.emplace_back(f.begin(), f.end());
        }
        cv.notify_all();
    }
    /** @brief True once at least @p n frames arrived before @p timeout. */
    bool wait_count(std::size_t n, std::chrono::milliseconds timeout) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [&] { return frames.size() >= n; });
    }
    /** @brief True if any frame received so far contains @p bytes. */
    bool holds(std::span<const std::byte> bytes) {
        const std::lock_guard lock(m);
        for (const std::vector<std::byte>& f : frames)
            if (!std::ranges::search(f, bytes).empty()) return true;
        return false;
    }
    /** @brief Frames received so far. */
    std::size_t count() {
        const std::lock_guard lock(m);
        return frames.size();
    }
};

/** @brief An opaque `VALUE` TLV holding a little-endian `u32`. */
std::vector<std::byte> b_value_u32(std::uint32_t v) {
    std::vector<std::byte> raw(4);
    tr::detail::store_le<std::uint32_t>(raw, v);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief `FWD{op=2, dst=/<target>, src=/cli}`: the retired remote AWAIT. */
std::vector<std::byte> b_await(std::string_view target) {
    return tr::testing::b_fwd_raw_op(tr::graph::kRetiredAwaitOp, b_path({target}), b_path({"cli"}));
}

/** @brief True if the last frame @p rx received is a reply write refusing `type_mismatch`. */
bool last_is_type_mismatch(frame_sink_t& rx) {
    const std::lock_guard lock(rx.m);
    if (rx.frames.empty()) return false;
    const tr::testing::reply_t r = tr::testing::read_reply(rx.frames.back());
    return r.ok && r.error == static_cast<std::uint16_t>(tr::wire::err_t::SCHEMA_TYPE_MISMATCH);
}

/** @brief `FWD{READ, dst=/<target>, src=/cli}`. */
std::vector<std::byte> b_read(std::string_view target) {
    return b_fwd(fwd_op_t::READ, b_path({target}), b_path({"cli"}));
}

/** @brief Poll until @p pred holds or @p limit passes. */
template <class Pred>
bool eventually(Pred pred, std::chrono::milliseconds limit) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

/** @brief One node: `/sink` and `/other`, and its router. */
struct node_t {
    graph_t graph;
    vertex_handle_t sink;
    vertex_handle_t other;
    fwd_router_t router;

    node_t()
        : sink(graph.register_vertex(*path_t::parse("/sink"), role_t::STORED_VALUE)),
          other(graph.register_vertex(*path_t::parse("/other"), role_t::STORED_VALUE)),
          router(graph, tr::net::boot_epoch_t{1}) {
        (void)graph.write(sink, make_value(b_value_u32(1)));
        (void)graph.write(other, make_value(b_value_u32(2)));
    }
};

/**
 * @brief Two sessions on one flat listener of kind @p Server, dialled by @p Client: replies
 *        go to the session that asked.
 */
template <class Server, class Client>
void replies_go_to_the_asking_session(const char* kind) {
    std::printf("%s listener, two sessions: each reply goes to the session that asked:\n", kind);
    node_t n;
    Server server(0);
    check(server.ok(), "  the listener is up");
    (void)n.router.attach_link("cli", server);
    const std::uint16_t port = server.local_port();

    frame_sink_t rx_a;
    frame_sink_t rx_b;
    auto a = std::make_unique<Client>("127.0.0.1", port);
    Client b("127.0.0.1", port);
    a->set_receiver(rx_a);
    b.set_receiver(rx_b);
    (void)a->start_receiving();
    (void)b.start_receiving();
    // A send before the dial completes is a counted drop (#2857): both sessions are up first.
    check(tr::testing::wait_until_up(*a) && tr::testing::wait_until_up(b), "  both dials are up");

    // Each session asks once first, so both are open before the cases below.
    check(eventually(
              [&] {
                  b.send(b_read("other"));
                  return rx_b.wait_count(1, 50ms);
              },
              3s),
          "  session B is open and answered");
    check(eventually(
              [&] {
                  a->send(b_read("other"));
                  return rx_a.wait_count(1, 50ms);
              },
              3s),
          "  session A is open and answered");
    std::this_thread::sleep_for(200ms);
    const std::size_t a0 = rx_a.count();
    const std::size_t b0 = rx_b.count();

    a->send(b_read("sink"));
    check(rx_a.wait_count(a0 + 1, 2s), "  A's READ is answered to A");
    std::this_thread::sleep_for(200ms);
    check(rx_b.count() == b0, "  and B receives nothing");

    a->send(b_await("sink"));
    check(rx_a.wait_count(a0 + 2, 2s) && last_is_type_mismatch(rx_a),
          "  A's retired AWAIT is refused type_mismatch, to A");
    std::this_thread::sleep_for(200ms);
    check(rx_b.count() == b0, "  and B receives nothing");
    (void)n.graph.write(n.sink, make_value(b_value_u32(3)));
    std::this_thread::sleep_for(300ms);
    check(rx_a.count() == a0 + 2 && rx_b.count() == b0,
          "  it armed nothing: a later write answers nobody");
}

#if defined(LIBTRACER_TEST_HAS_UDP)
/**
 * @brief A UDP listener answers a request to the source that sent it, even when another
 *        source sent a datagram in between.
 */
void udp_answers_the_requests_sender() {
    std::printf("udp listener: a reply is sent to its request's own sender:\n");
    node_t n;
    tr::net::udp_transport_t server(0, "", 0);
    check(server.ok(), "  the listener is up");
    (void)n.router.attach_link("cli", server);
    const std::uint16_t port = server.local_port();

    frame_sink_t rx_a;
    frame_sink_t rx_c;
    tr::net::udp_transport_t a(0, "127.0.0.1", port);
    tr::net::udp_transport_t c(0, "127.0.0.1", port);
    a.set_receiver(rx_a);
    c.set_receiver(rx_c);
    (void)a.start_receiving();
    (void)c.start_receiving();

    a.send(b_read("sink"));
    c.send(b_read("other"));
    check(rx_a.wait_count(1, 2s) && rx_a.holds(b_value_u32(1)), "  A's READ is answered to A");
    check(rx_c.wait_count(1, 2s) && rx_c.holds(b_value_u32(2)), "  C's READ is answered to C");
    a.send(b_await("sink"));
    check(rx_a.wait_count(2, 2s) && last_is_type_mismatch(rx_a),
          "  A's retired AWAIT is refused type_mismatch, to A");
    std::this_thread::sleep_for(200ms);
    check(rx_a.count() == 2 && rx_c.count() == 1 && !rx_c.holds(b_value_u32(1)),
          "  and each source receives only its own replies");
}
#endif

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
#if defined(LIBTRACER_TEST_HAS_TCP)
    replies_go_to_the_asking_session<tr::net::tcp_server_transport_t, tr::net::tcp_transport_t>(
        "tcp");
#endif
#if defined(LIBTRACER_TEST_HAS_WS)
    replies_go_to_the_asking_session<tr::net::ws_server_transport_t,
                                     tr::net::ws_client_transport_t>("ws");
#endif
#if defined(LIBTRACER_TEST_HAS_UDP)
    udp_answers_the_requests_sender();
#endif
    return tr::testing::summary("flat_server_reply");
}
